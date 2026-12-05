#!/usr/bin/env python3
#   Copyright The Overlaybd Authors
#
#   Licensed under the Apache License, Version 2.0 (the "License");
#   you may not use this file except in compliance with the License.
#   You may obtain a copy of the License at
#
#       http://www.apache.org/licenses/LICENSE-2.0
#
#   Unless required by applicable law or agreed to in writing, software
#   distributed under the License is distributed on an "AS IS" BASIS,
#   WITHOUT WARRANTIES OR CONDITIONS OF ANY KIND, either express or implied.
#   See the License for the specific language governing permissions and
#   limitations under the License.
"""End-to-end live snapshot test for overlaybd-ublkd POST /v1/snapshot.

Exercises:
  1. Acquire an exclusive hybrid writable ublk device via a symlinked config,
     verify warm-pool mutual exclusion against the real target path (409).
  2. Write pattern A, fsync, call POST /v1/snapshot (S1 -> sealed_1 + new upper_1).
  3. Overwrite a subset of A with pattern B, append pattern C, and run concurrent
     uncached O_DIRECT writers + O_DIRECT reader across POST /v1/snapshot (S2 ->
     sealed_2 + new upper_2), verifying both sealed_2 and new upper_2 contents.
  4. Verify symlink was preserved while real config was updated, idempotent retry,
     and HTTP error mappings (409 EEXIST/busy, 400 invalid/mistyped/NUL JSON,
     non-regular FIFO//dev/zero/socket configs, bad lowers / ENOENT / ENOTDIR /
     EXDEV / RO device, 404 unknown dev_id).
  5. Release device, reopen real config directly, commit sealed_1 & sealed_2 with
     overlaybd-commit --commit_sealed, verify S1/S2 RO mounts, lower.dir LOCK_SH
     protection, and a sparse-upper live snapshot end-to-end.

Usage: snapshot_e2e.py <socket> <workdir> <overlaybd-create-bin> <overlaybd-commit-bin>
"""
import fcntl
import hashlib
import json
import mmap
import os
import select
import signal
import socket
import struct
import subprocess
import sys
import threading
import time

from ublkd_http import ublkd_http

SOCK = sys.argv[1]
WORK = sys.argv[2]
CREATE_BIN = sys.argv[3]
COMMIT_BIN = sys.argv[4]

BLK = 4096
BLKFLSBUF = 0x1261
STAMP_MAGIC = b"OBDSNAP1"


def http(method, path, body=None, timeout=15):
    return ublkd_http(SOCK, method, path, body=body, timeout=timeout)


def write_json(path, obj):
    with open(path, "w", encoding="utf-8") as f:
        json.dump(obj, f)


def pwrite_sync(dev_path, offset, data):
    fd = os.open(dev_path, os.O_RDWR | os.O_SYNC)
    try:
        os.pwrite(fd, data, offset)
        os.fsync(fd)
    finally:
        os.close(fd)


def pread_direct(dev_path, offset, length):
    fd = os.open(dev_path, os.O_RDONLY)
    try:
        fcntl.ioctl(fd, BLKFLSBUF)
        return os.pread(fd, length, offset)
    finally:
        os.close(fd)


def make_stamped_block(writer_id, seq):
    """Build a 4 KiB self-verifying block stamped with (writer_id, seq)."""
    hdr = struct.pack("<8sII", STAMP_MAGIC, writer_id, seq)
    fill_byte = ((writer_id * 31) + seq) & 0xFF
    body = bytes([fill_byte]) * (BLK - len(hdr) - 8)
    trl = struct.pack("<II", writer_id, seq)
    return hdr + body + trl


def parse_stamped_block(raw, expected_writer_id):
    """Return seq if stamped, 0 if all-zero unwritten, or None if torn/corrupt."""
    if raw == bytes(BLK):
        return 0
    if len(raw) != BLK:
        return None
    magic, wid, seq = struct.unpack("<8sII", raw[:16])
    trl_wid, trl_seq = struct.unpack("<II", raw[-8:])
    if magic != STAMP_MAGIC or wid != expected_writer_id or trl_wid != wid or trl_seq != seq:
        return None
    fill_byte = ((wid * 31) + seq) & 0xFF
    if raw[16:-8] != bytes([fill_byte]) * (BLK - 24):
        return None
    return seq


def must(cond, msg):
    if not cond:
        print(f"FAIL: {msg}", file=sys.stderr)
        sys.exit(1)


def main():
    os.makedirs(WORK, exist_ok=True)
    # Create a sealed 1 GiB base lower (matches real template + writable upper topology).
    base_data = os.path.join(WORK, "base.data")
    base_idx = os.path.join(WORK, "base.index")
    subprocess.run([CREATE_BIN, base_data, base_idx, "1"], check=True)
    subprocess.run([COMMIT_BIN, "--seal", base_data, base_idx], check=True)

    live_cfg = os.path.join(WORK, "live.config.v1.json")
    live_link = os.path.join(WORK, "live.symlink.json")
    u0_data = os.path.join(WORK, "u0.data")
    u0_idx = os.path.join(WORK, "u0.index")
    s1_sealed = os.path.join(WORK, "sealed_1.lsmt")
    u1_data = os.path.join(WORK, "u1.data")
    u1_idx = os.path.join(WORK, "u1.index")
    s2_sealed = os.path.join(WORK, "sealed_2.lsmt")
    u2_data = os.path.join(WORK, "u2.data")
    u2_idx = os.path.join(WORK, "u2.index")

    write_json(
        live_cfg,
        {
            "lowers": [{"file": base_data}],
            "upper": {
                "data": u0_data,
                "index": u0_idx,
                "vsize": 1,
                "createIfMissing": True,
                "rwType": "hybrid",
            },
        },
    )
    if os.path.lexists(live_link):
        os.unlink(live_link)
    os.symlink(live_cfg, live_link)

    # Acquire through the symlink; daemon must canonicalize to live_cfg.
    code, body = http("POST", "/v1/acquire", {"config": live_link, "mode": "exclusive"})
    must(code == 200, f"acquire via symlink -> {code}: {body}")
    resp = json.loads(body)
    dev_id = resp["dev_id"]
    dev_path = resp["dev"]

    # Track concurrent O_DIRECT writer milestones around S2.
    # Two writers operate on distinct 16-block regions: writer 0 -> [32..47], writer 1 -> [48..63].
    num_writers = 2
    writer_base_blk = [32, 48]
    writer_slots = 16
    pre_s2_completed = [0] * num_writers
    post_s2_started = [0] * num_writers
    final_written = [{} for _ in range(num_writers)]

    try:
        # Warm-pool mutual exclusion: acquiring the same writable image via its
        # real target path must be rejected with 409 while held via symlink.
        code, body = http("POST", "/v1/acquire", {"config": live_cfg, "mode": "exclusive"})
        must(code == 409, f"duplicate exclusive acquire expected 409, got {code}: {body}")

        pat_a = bytes([0xA1]) * (16 * BLK)
        pat_b = bytes([0xB2]) * (8 * BLK)
        pat_c = bytes([0xC3]) * (8 * BLK)

        # Write A into u0 (blocks 0..15), then take live snapshot S1.
        pwrite_sync(dev_path, 0, pat_a)

        s1_req_cfg = os.path.join(WORK, "req_s1.json")
        write_json(
            s1_req_cfg,
            {
                "lowers": [{"file": base_data}, {"file": s1_sealed}],
                "upper": {
                    "data": u1_data,
                    "index": u1_idx,
                    "createIfMissing": True,
                },
            },
        )
        code, body = http("POST", "/v1/snapshot", {"dev_id": dev_id, "config": s1_req_cfg})
        must(code == 200, f"snapshot S1 -> {code}: {body}")
        must(os.path.exists(s1_sealed), "sealed_1.lsmt missing after S1")
        must(os.path.islink(live_link) and os.readlink(live_link) == live_cfg,
             "symlink was replaced instead of updating real config on S1")

        # Writable-upper exclusion across distinct config files: s1_req_cfg is a
        # different file from live_cfg, yet references the now-active upper u1.
        # Acquiring s1_req_cfg (or snapshotting a second device onto u1) must be
        # rejected with 409 Conflict.
        code, body = http("POST", "/v1/acquire", {"config": s1_req_cfg, "mode": "exclusive"})
        must(code == 409, f"acquire distinct config sharing active upper u1 expected 409, got {code}: {body}")

        other_cfg = os.path.join(WORK, "other_live.json")
        write_json(
            other_cfg,
            {
                "lowers": [{"file": base_data}],
                "upper": {
                    "data": os.path.join(WORK, "other_u0.data"),
                    "index": os.path.join(WORK, "other_u0.index"),
                    "vsize": 1,
                    "createIfMissing": True,
                    "rwType": "hybrid",
                },
            },
        )
        code, body = http("POST", "/v1/acquire", {"config": other_cfg, "mode": "exclusive"})
        must(code == 200, f"acquire other_cfg -> {code}: {body}")
        other_id = json.loads(body)["dev_id"]
        try:
            steal_u1_cfg = os.path.join(WORK, "req_steal_u1.json")
            write_json(
                steal_u1_cfg,
                {
                    "lowers": [
                        {"file": base_data},
                        {"file": os.path.join(WORK, "other_sealed.lsmt")},
                    ],
                    "upper": {"data": u1_data, "index": u1_idx},
                },
            )
            code, body = http("POST", "/v1/snapshot", {"dev_id": other_id, "config": steal_u1_cfg})
            must(code == 409, f"snapshot onto another device's active upper expected 409, got {code}: {body}")
        finally:
            code, body = http("POST", "/v1/release", {"dev_id": other_id})
            must(code == 200, f"release other_cfg -> {code}: {body}")

        # Cross-device sealed-layer protection: while dev_id holds s1_sealed as
        # an active lower (LOCK_SH), another config attempting to open s1_sealed
        # (either directly OR via a fresh hardlink to the downgraded u0 inode!)
        # as a writable upper (LOCK_EX) must be rejected with 409 Conflict,
        # while a second RO consumer can still acquire it (proving the lock was
        # downgraded to LOCK_SH rather than dropped or left LOCK_EX).
        sealed_as_upper_cfg = os.path.join(WORK, "sealed_as_upper.json")
        write_json(
            sealed_as_upper_cfg,
            {
                "lowers": [{"file": base_data}],
                "upper": {"data": s1_sealed, "index": u0_idx},
            },
        )
        code, body = http("POST", "/v1/acquire", {"config": sealed_as_upper_cfg, "mode": "exclusive"})
        must(code == 409, f"acquiring active sealed lower as upper expected 409, got {code}: {body}")

        s1_live_hl = os.path.join(WORK, "s1_live_hardlink.lsmt")
        if os.path.lexists(s1_live_hl):
            os.unlink(s1_live_hl)
        os.link(s1_sealed, s1_live_hl)
        hl_as_upper_cfg = os.path.join(WORK, "s1_hl_as_upper.json")
        write_json(
            hl_as_upper_cfg,
            {
                "lowers": [{"file": base_data}],
                "upper": {"data": s1_live_hl, "index": u0_idx},
            },
        )
        code, body = http("POST", "/v1/acquire", {"config": hl_as_upper_cfg, "mode": "exclusive"})
        must(code == 409, f"acquiring hardlink to active sealed lower as upper expected 409, got {code}: {body}")

        hl_as_ro_cfg = os.path.join(WORK, "s1_hl_as_ro.json")
        write_json(hl_as_ro_cfg, {"lowers": [{"file": base_data}, {"file": s1_live_hl}]})
        code, body = http("POST", "/v1/acquire", {"config": hl_as_ro_cfg, "mode": "exclusive"})
        must(code == 200, f"RO acquire on hardlink to downgraded sealed lower expected 200, got {code}: {body}")
        hl_ro_id = json.loads(body)["dev_id"]
        code, body = http("POST", "/v1/release", {"dev_id": hl_ro_id})
        must(code == 200, f"release hl_as_ro_cfg -> {code}: {body}")

        # Reusing an already-sealed lower (s1_sealed) as the new upper in a
        # subsequent snapshot must be rejected with 400 Bad Request.
        reuse_lower_cfg = os.path.join(WORK, "req_reuse_s1_lower.json")
        write_json(
            reuse_lower_cfg,
            {
                "lowers": [{"file": base_data}, {"file": s1_sealed}, {"file": s2_sealed}],
                "upper": {
                    "data": s1_sealed,
                    "index": os.path.join(WORK, "reuse_s1.index"),
                },
            },
        )
        code, body = http("POST", "/v1/snapshot", {"dev_id": dev_id, "config": reuse_lower_cfg})
        must(code == 400, f"snapshot reusing sealed lower as upper expected 400, got {code}: {body}")

        # Overwrite blocks 0..7 with B and write blocks 16..23 with C in u1, then S2
        # while concurrent O_DIRECT writers and an O_DIRECT reader actively hammer
        # the block device (bypassing Linux page cache) across the snapshot cut.
        pwrite_sync(dev_path, 0, pat_b)
        pwrite_sync(dev_path, 16 * BLK, pat_c)

        io_stop = threading.Event()
        reader_ready = threading.Event()
        writer_ready = [threading.Event() for _ in range(num_writers)]
        io_errors = []
        io_lock = threading.Lock()
        reader_count = [0]
        writer_completed = [0] * num_writers
        writer_next_seq = [1] * num_writers
        post_s2_cap = [0] * num_writers

        def bg_reader():
            try:
                buf = mmap.mmap(-1, BLK)
                fd = os.open(dev_path, os.O_RDONLY | os.O_DIRECT)
                f = os.fdopen(fd, "rb", buffering=0)
                try:
                    blk_idx = 0
                    while not io_stop.is_set():
                        off = (8 + (blk_idx % 8)) * BLK
                        f.seek(off)
                        n = f.readinto(buf)
                        if n != BLK or buf[:BLK] != pat_a[off : off + BLK]:
                            with io_lock:
                                io_errors.append(f"unexpected O_DIRECT read at off={off} n={n}")
                            return
                        blk_idx += 1
                        reader_count[0] = blk_idx
                        if blk_idx >= 10:
                            reader_ready.set()
                finally:
                    f.close()
                    buf.close()
            except Exception as exc:  # noqa: BLE001
                with io_lock:
                    io_errors.append(f"reader: {exc}")
                reader_ready.set()

        def bg_writer(wid):
            try:
                buf = mmap.mmap(-1, BLK)
                fd = os.open(dev_path, os.O_RDWR | os.O_DIRECT | os.O_SYNC)
                f = os.fdopen(fd, "r+b", buffering=0)
                try:
                    while not io_stop.is_set():
                        with io_lock:
                            cap = post_s2_cap[wid]
                            if cap > 0 and writer_next_seq[wid] > cap:
                                reached_cap = True
                            else:
                                reached_cap = False
                                seq = writer_next_seq[wid]
                                writer_next_seq[wid] = seq + 1
                        if reached_cap:
                            time.sleep(0.005)
                            continue
                        slot = (seq - 1) % writer_slots
                        off = (writer_base_blk[wid] + slot) * BLK
                        buf[:] = make_stamped_block(wid, seq)
                        f.seek(off)
                        n = f.write(buf)
                        if n != BLK:
                            with io_lock:
                                io_errors.append(f"writer {wid} short O_DIRECT write: {n}")
                            return
                        with io_lock:
                            writer_completed[wid] = seq
                            final_written[wid][slot] = seq
                        if seq >= 20:
                            writer_ready[wid].set()
                finally:
                    f.close()
                    buf.close()
            except Exception as exc:  # noqa: BLE001
                with io_lock:
                    io_errors.append(f"writer {wid}: {exc}")
                writer_ready[wid].set()

        reader = threading.Thread(target=bg_reader, daemon=True)
        writers = [
            threading.Thread(target=bg_writer, args=(wid,), daemon=True)
            for wid in range(num_writers)
        ]
        reader.start()
        for w in writers:
            w.start()
        try:
            must(reader_ready.wait(timeout=5), "O_DIRECT background reader did not start in time")
            for wid in range(num_writers):
                must(writer_ready[wid].wait(timeout=5), f"O_DIRECT writer {wid} did not start")
            must(not io_errors, f"concurrent O_DIRECT workers failed before S2: {io_errors}")

            with io_lock:
                reads_before = reader_count[0]
                for wid in range(num_writers):
                    pre_s2_completed[wid] = writer_completed[wid]

            s2_req_cfg = os.path.join(WORK, "req_s2.json")
            write_json(
                s2_req_cfg,
                {
                    "lowers": [{"file": base_data}, {"file": s1_sealed}, {"file": s2_sealed}],
                    "upper": {
                        "data": u2_data,
                        "index": u2_idx,
                        "createIfMissing": True,
                    },
                },
            )
            code, body = http("POST", "/v1/snapshot", {"dev_id": dev_id, "config": s2_req_cfg})
            must(code == 200, f"snapshot S2 -> {code}: {body}")
            must(os.path.exists(s2_sealed), "sealed_2.lsmt missing after S2")

            # Any write whose sequence number starts strictly after S2 returned
            # must land in new upper u2 and never appear in sealed_2. Cap post-S2
            # writes to 8 slots (half of 16) so 8 slots come from u2 while the
            # other 8 slots test live ComboIndex fallthrough to sealed_2!
            with io_lock:
                for wid in range(num_writers):
                    post_s2_started[wid] = writer_next_seq[wid]
                    post_s2_cap[wid] = post_s2_started[wid] + 7

            # Confirm O_DIRECT reads and writes continue advancing cleanly after restack.
            deadline = time.monotonic() + 5.0
            while time.monotonic() < deadline:
                with io_lock:
                    writers_ok = all(
                        writer_completed[wid] >= post_s2_cap[wid]
                        for wid in range(num_writers)
                    )
                    reads_ok = reader_count[0] >= reads_before + 10
                if writers_ok and reads_ok:
                    break
                time.sleep(0.01)
            must(reader_count[0] >= reads_before + 10,
                 f"O_DIRECT reads stalled after S2 ({reads_before} -> {reader_count[0]})")
            for wid in range(num_writers):
                must(writer_completed[wid] >= post_s2_cap[wid],
                     f"O_DIRECT writer {wid} stalled after S2")
        finally:
            io_stop.set()
            reader.join(timeout=5)
            must(not reader.is_alive(), "concurrent O_DIRECT reader did not exit cleanly")
            for wid, w in enumerate(writers):
                w.join(timeout=5)
                must(not w.is_alive(), f"concurrent O_DIRECT writer {wid} did not exit cleanly")
        must(not io_errors, f"concurrent O_DIRECT workers failed: {io_errors}")

        # Verify symlink is still intact and real config was updated on disk.
        must(os.path.islink(live_link) and os.readlink(live_link) == live_cfg,
             "symlink was replaced instead of updating real config on S2")
        with open(live_cfg, "r", encoding="utf-8") as f:
            committed = json.load(f)
        must(committed["upper"]["data"] == u2_data,
             f"real live_cfg upper not updated: {committed}")

        # Idempotent retry of already-committed S2 request must succeed cleanly.
        code, body = http("POST", "/v1/snapshot", {"dev_id": dev_id, "config": s2_req_cfg})
        must(code == 200, f"idempotent snapshot S2 -> {code}: {body}")

        # HTTP error mapping checks:
        # 1. Existing move target (EEXIST) -> 409 Conflict.
        conflict_target = os.path.join(WORK, "already_exists.lsmt")
        with open(conflict_target, "wb") as f:
            f.write(b"occupied")
        conflict_req_cfg = os.path.join(WORK, "req_conflict.json")
        write_json(
            conflict_req_cfg,
            {
                "lowers": [
                    {"file": base_data},
                    {"file": s1_sealed},
                    {"file": s2_sealed},
                    {"file": conflict_target},
                ],
                "upper": {
                    "data": os.path.join(WORK, "u3.data"),
                    "index": os.path.join(WORK, "u3.index"),
                    "createIfMissing": True,
                },
            },
        )
        code, body = http("POST", "/v1/snapshot", {"dev_id": dev_id, "config": conflict_req_cfg})
        must(code == 409, f"existing target expected 409, got {code}: {body}")
        must(not os.path.exists(os.path.join(WORK, "u3.data")),
             "u3.data must not be created/left behind after 409 conflict")
        must(not os.path.exists(os.path.join(WORK, "u3.index")),
             "u3.index must not be created/left behind after 409 conflict")

        # 1b. Non-regular config files (FIFO without writer, /dev/zero, unix
        #     socket) must return 400 immediately on add/acquire/snapshot
        #     without blocking or OOM-crashing the shared daemon.
        fifo_cfg = os.path.join(WORK, "bad_config.fifo")
        if os.path.lexists(fifo_cfg):
            os.unlink(fifo_cfg)
        os.mkfifo(fifo_cfg)
        for bad_cfg in (fifo_cfg, "/dev/zero", SOCK):
            code, body = http("POST", "/v1/add", {"config": bad_cfg}, timeout=5)
            must(code == 400, f"/v1/add with {bad_cfg} expected 400, got {code}: {body}")
            code, body = http("POST", "/v1/acquire", {"config": bad_cfg, "mode": "exclusive"}, timeout=5)
            must(code == 400, f"/v1/acquire with {bad_cfg} expected 400, got {code}: {body}")
            code, body = http("POST", "/v1/snapshot", {"dev_id": dev_id, "config": bad_cfg}, timeout=5)
            must(code == 400, f"/v1/snapshot with {bad_cfg} expected 400, got {code}: {body}")
        code, body = http("GET", "/v1/ping", timeout=5)
        must(code == 200, f"daemon health after non-regular configs expected 200, got {code}: {body}")

        # 2. Invalid JSON and mistyped JSON fields (must not crash daemon -> 400).
        bad_json_cfg = os.path.join(WORK, "req_bad_json.json")
        with open(bad_json_cfg, "w", encoding="utf-8") as f:
            f.write("{not valid json")
        code, body = http("POST", "/v1/snapshot", {"dev_id": dev_id, "config": bad_json_cfg})
        must(code == 400, f"invalid json expected 400, got {code}: {body}")

        mistyped_cfg = os.path.join(WORK, "req_mistyped.json")
        write_json(mistyped_cfg, {"lowers": [{"file": 123}], "upper": {"data": 456}})
        code, body = http("POST", "/v1/snapshot", {"dev_id": dev_id, "config": mistyped_cfg})
        must(code == 400, f"mistyped snapshot config expected 400, got {code}: {body}")
        code, body = http("POST", "/v1/acquire", {"config": mistyped_cfg, "mode": "exclusive"})
        must(code == 400, f"mistyped acquire config expected 400, got {code}: {body}")
        raw_nul_cfg = os.path.join(WORK, "req_raw_nul.json")
        with open(raw_nul_cfg, "wb") as f:
            f.write(b'{"lowers":[],"upper":{}}\x00trailing')
        code, body = http("POST", "/v1/snapshot", {"dev_id": dev_id, "config": raw_nul_cfg})
        must(code == 400, f"raw NUL snapshot config expected 400, got {code}: {body}")
        code, body = http("GET", "/v1/ping")
        must(code == 200, f"daemon health after mistyped JSON expected 200, got {code}: {body}")

        # 3. Altered existing lower (EINVAL) -> 400 Bad Request.
        bad_lower_cfg = os.path.join(WORK, "req_bad_lower.json")
        write_json(
            bad_lower_cfg,
            {
                "lowers": [
                    {"file": base_data},
                    {"file": s2_sealed},  # swapped order
                    {"file": s1_sealed},
                    {"file": os.path.join(WORK, "sealed_3.lsmt")},
                ],
                "upper": {
                    "data": os.path.join(WORK, "u3.data"),
                    "index": os.path.join(WORK, "u3.index"),
                    "createIfMissing": True,
                },
            },
        )
        code, body = http("POST", "/v1/snapshot", {"dev_id": dev_id, "config": bad_lower_cfg})
        must(code == 400, f"altered lower expected 400, got {code}: {body}")

        # 4. Missing request config file (ENOENT) -> 400 Bad Request.
        code, body = http(
            "POST",
            "/v1/snapshot",
            {"dev_id": dev_id, "config": os.path.join(WORK, "does_not_exist.json")},
        )
        must(code == 400, f"missing config expected 400, got {code}: {body}")

        # 5. Parent directory of move target is a regular file (ENOTDIR) -> 400.
        notdir_cfg = os.path.join(WORK, "req_notdir.json")
        write_json(
            notdir_cfg,
            {
                "lowers": [
                    {"file": base_data},
                    {"file": s1_sealed},
                    {"file": s2_sealed},
                    {"file": os.path.join(conflict_target, "child.lsmt")},
                ],
                "upper": {
                    "data": os.path.join(WORK, "u3.data"),
                    "index": os.path.join(WORK, "u3.index"),
                    "createIfMissing": True,
                },
            },
        )
        code, body = http("POST", "/v1/snapshot", {"dev_id": dev_id, "config": notdir_cfg})
        must(code == 400, f"ENOTDIR target expected 400, got {code}: {body}")

        # 6. Cross-filesystem move target (EXDEV) -> 400 Bad Request (check
        #    /tmp and /dev/shm so this runs on both local KVM and CI runners).
        cross_dir = None
        work_dev = os.stat(WORK).st_dev
        for cand in ("/tmp", "/dev/shm"):
            if os.path.isdir(cand) and os.stat(cand).st_dev != work_dev:
                cross_dir = cand
                break
        if cross_dir is not None:
            cross_subdir = os.path.join(cross_dir, f"ublkd_exdev_dir_{os.getpid()}")
            cross_target = os.path.join(cross_subdir, "sealed.lsmt")
            if os.path.exists(cross_target):
                os.unlink(cross_target)
            if os.path.isdir(cross_subdir):
                os.rmdir(cross_subdir)
            exdev_cfg = os.path.join(WORK, "req_exdev.json")
            write_json(
                exdev_cfg,
                {
                    "lowers": [
                        {"file": base_data},
                        {"file": s1_sealed},
                        {"file": s2_sealed},
                        {"file": cross_target},
                    ],
                    "upper": {
                        "data": os.path.join(WORK, "u3.data"),
                        "index": os.path.join(WORK, "u3.index"),
                        "createIfMissing": True,
                    },
                },
            )
            code, body = http("POST", "/v1/snapshot", {"dev_id": dev_id, "config": exdev_cfg})
            must(code == 400, f"EXDEV cross-fs target expected 400, got {code}: {body}")
            must(not os.path.exists(cross_subdir),
                 f"EXDEV rejected snapshot must not create orphan dir {cross_subdir}")

        # 7. Verify live device sees B (0..7), A tail (8..15), C (16..23) AND
        #    all 16 concurrent-writer slots (8 in u2 + 8 falling through ComboIndex
        #    to sealed_2).
        got_live = pread_direct(dev_path, 0, 24 * BLK)
        must(got_live == pat_b + pat_a[8 * BLK :] + pat_c, "live device mismatch after S2")
        for wid in range(num_writers):
            region = pread_direct(dev_path, writer_base_blk[wid] * BLK, writer_slots * BLK)
            for slot, expected_seq in final_written[wid].items():
                got_seq = parse_stamped_block(region[slot * BLK : (slot + 1) * BLK], wid)
                must(got_seq == expected_seq,
                     f"live ComboIndex writer {wid} slot {slot}: expected {expected_seq}, got {got_seq}")

        # 8. Negative checks on control API (including passing live_cfg itself -> 400,
        #    and verifying rejected u3 upper locks were cleanly released).
        code, body = http("POST", "/v1/snapshot", {"dev_id": dev_id, "config": live_cfg})
        must(code == 400, f"passing active live_cfg expected 400, got {code}: {body}")
        code, body = http("POST", "/v1/snapshot", {"dev_id": dev_id, "config": live_link})
        must(code == 400, f"passing symlink to active live_cfg expected 400, got {code}: {body}")
        code, body = http("POST", "/v1/snapshot", {"dev_id": 999999, "config": s2_req_cfg})
        must(code == 404, f"unknown dev_id expected 404, got {code}: {body}")
        code, body = http("POST", "/v1/snapshot", {"dev_id": dev_id, "config": ""})
        must(code == 400, f"empty config expected 400, got {code}: {body}")
        code, body = http("POST", "/v1/snapshot", {"dev_id": dev_id, "config": live_cfg + "\x00x"})
        must(code == 400, f"embedded NUL config expected 400, got {code}: {body}")

        # Verify u3 upper from rejected requests above is NOT leaked locked.
        u3_probe_cfg = os.path.join(WORK, "u3_probe.json")
        write_json(
            u3_probe_cfg,
            {
                "lowers": [{"file": base_data}],
                "upper": {
                    "data": os.path.join(WORK, "u3.data"),
                    "index": os.path.join(WORK, "u3.index"),
                    "vsize": 1,
                    "createIfMissing": True,
                    "rwType": "hybrid",
                },
            },
        )
        code, body = http("POST", "/v1/acquire", {"config": u3_probe_cfg, "mode": "exclusive"})
        must(code == 200, f"u3 upper lock leaked after rejected snapshots -> {code}: {body}")
        u3_id = json.loads(body)["dev_id"]
        code, body = http("POST", "/v1/release", {"dev_id": u3_id})
        must(code == 200, f"release u3_probe -> {code}: {body}")
    finally:
        code, body = http("POST", "/v1/release", {"dev_id": dev_id})
        must(code == 200, f"release live -> {code}: {body}")

    # Reopen the real live_cfg directly to verify on-disk config persistence and
    # that all post-S2 concurrent O_DIRECT writes landed in new upper u2.
    code, body = http("POST", "/v1/acquire", {"config": live_cfg, "mode": "exclusive"})
    must(code == 200, f"re-acquire updated live_cfg -> {code}: {body}")
    re_id = json.loads(body)["dev_id"]
    re_dev = json.loads(body)["dev"]
    try:
        got_reopen = pread_direct(re_dev, 0, 24 * BLK)
        must(got_reopen == pat_b + pat_a[8 * BLK :] + pat_c, "reopened live_cfg mismatch")
        for wid in range(num_writers):
            region = pread_direct(re_dev, writer_base_blk[wid] * BLK, writer_slots * BLK)
            for slot, expected_seq in final_written[wid].items():
                got_seq = parse_stamped_block(region[slot * BLK : (slot + 1) * BLK], wid)
                must(got_seq == expected_seq,
                     f"reopened u2 writer {wid} slot {slot}: expected seq {expected_seq}, got {got_seq}")
    finally:
        code, body = http("POST", "/v1/release", {"dev_id": re_id})
        must(code == 200, f"release reopened live_cfg -> {code}: {body}")

    # Verify both sealed delta layers can be committed independently.
    z1 = os.path.join(WORK, "s1.zfile")
    z2 = os.path.join(WORK, "s2.zfile")
    subprocess.run([COMMIT_BIN, "-f", "-z", "--commit_sealed", s1_sealed, z1], check=True)
    subprocess.run([COMMIT_BIN, "-f", "-z", "--commit_sealed", s2_sealed, z2], check=True)
    must(os.path.getsize(z1) > 0 and os.path.getsize(z2) > 0, "committed zfiles empty")

    # Mount S1 (read-only): must contain original A (0..15) and zeros (16..23),
    # and reject /v1/snapshot on read-only device with 400 (and shared RO with 409
    # when shared leases are enabled).
    ro_s1_cfg = os.path.join(WORK, "ro_s1.json")
    write_json(ro_s1_cfg, {"lowers": [{"file": base_data}, {"file": z1}]})
    code, body = http("POST", "/v1/acquire", {"config": ro_s1_cfg, "mode": "exclusive"})
    must(code == 200, f"acquire ro_s1 -> {code}: {body}")
    ro_id = json.loads(body)["dev_id"]
    ro_dev = json.loads(body)["dev"]
    try:
        got_s1 = pread_direct(ro_dev, 0, 24 * BLK)
        must(got_s1 == pat_a + bytes(8 * BLK), "S1 data corrupted by S2 overwrite!")
        code, body = http("POST", "/v1/snapshot", {"dev_id": ro_id, "config": ro_s1_cfg})
        must(code == 400, f"RO snapshot expected 400, got {code}: {body}")
    finally:
        code, body = http("POST", "/v1/release", {"dev_id": ro_id})
        must(code == 200, f"release ro_s1 -> {code}: {body}")

    # Shared lease check: if daemon has shared leases enabled, /v1/snapshot must
    # return 409 (otherwise it degrades to exclusive RO and returns 400).
    code, body = http("POST", "/v1/acquire", {"config": ro_s1_cfg, "mode": "shared"})
    must(code == 200, f"acquire ro_s1 shared -> {code}: {body}")
    sh_resp = json.loads(body)
    sh_id = sh_resp["dev_id"]
    try:
        code, body = http("POST", "/v1/snapshot", {"dev_id": sh_id, "config": ro_s1_cfg})
        expected_code = 409 if sh_resp.get("mode") == "shared" else 400
        must(code == expected_code,
             f"shared RO snapshot expected {expected_code}, got {code}: {body}")
    finally:
        code, body = http("POST", "/v1/release", {"dev_id": sh_id})
        must(code == 200, f"release ro_s1 shared -> {code}: {body}")

    # Verify lower.dir sealed layer is protected by LOCK_SH across devices:
    # while an RO device opens dir_lower/overlaybd.sealed via lower.dir,
    # acquiring a writable device using that file as upper must fail with 409.
    dir_lower = os.path.join(WORK, "dir_lower")
    os.makedirs(dir_lower, exist_ok=True)
    dir_sealed = os.path.join(dir_lower, "overlaybd.sealed")
    if os.path.lexists(dir_sealed):
        os.unlink(dir_sealed)
    os.link(s1_sealed, dir_sealed)
    ro_dir_cfg = os.path.join(WORK, "ro_dir_lower.json")
    write_json(ro_dir_cfg, {"lowers": [{"file": base_data}, {"dir": dir_lower}]})
    code, body = http("POST", "/v1/acquire", {"config": ro_dir_cfg, "mode": "exclusive"})
    must(code == 200, f"acquire ro_dir_cfg -> {code}: {body}")
    dir_ro_id = json.loads(body)["dev_id"]
    try:
        dir_upper_conflict_cfg = os.path.join(WORK, "dir_upper_conflict.json")
        write_json(
            dir_upper_conflict_cfg,
            {
                "lowers": [{"file": base_data}],
                "upper": {"data": dir_sealed, "index": u0_idx},
            },
        )
        code, body = http("POST", "/v1/acquire", {"config": dir_upper_conflict_cfg, "mode": "exclusive"})
        must(code == 409, f"writable acquire of active lower.dir sealed file expected 409, got {code}: {body}")
    finally:
        code, body = http("POST", "/v1/release", {"dev_id": dir_ro_id})
        must(code == 200, f"release ro_dir_cfg -> {code}: {body}")

    # Mount S2 (read-only): stacked [base, z1, z2] must contain B/A/C and a clean
    # point-in-time cut of the concurrent O_DIRECT writers (all pre-S2 writes
    # included, zero torn blocks, and zero post-S2 writes leaked into sealed_2).
    ro_s2_cfg = os.path.join(WORK, "ro_s2.json")
    write_json(ro_s2_cfg, {"lowers": [{"file": base_data}, {"file": z1}, {"file": z2}]})
    code, body = http("POST", "/v1/acquire", {"config": ro_s2_cfg, "mode": "exclusive"})
    must(code == 200, f"acquire ro_s2 -> {code}: {body}")
    ro_id = json.loads(body)["dev_id"]
    ro_dev = json.loads(body)["dev"]
    try:
        got_s2 = pread_direct(ro_dev, 0, 24 * BLK)
        must(got_s2 == pat_b + pat_a[8 * BLK :] + pat_c, "S2 stacked data mismatch")
        for wid in range(num_writers):
            region = pread_direct(ro_dev, writer_base_blk[wid] * BLK, writer_slots * BLK)
            slot_seqs = []
            for slot in range(writer_slots):
                got_seq = parse_stamped_block(region[slot * BLK : (slot + 1) * BLK], wid)
                must(got_seq is not None,
                     f"S2 writer {wid} slot {slot} torn/corrupted block!")
                slot_seqs.append(got_seq)
            cutoff_seq = max(slot_seqs)
            must(cutoff_seq >= pre_s2_completed[wid],
                 f"S2 writer {wid} missing pre-S2 writes (cutoff={cutoff_seq} < {pre_s2_completed[wid]})")
            must(cutoff_seq < post_s2_started[wid],
                 f"S2 writer {wid} leaked post-S2 write ({cutoff_seq} >= {post_s2_started[wid]})")
            # Every writer writes 1..cutoff_seq strictly sequentially across the 16
            # slots (with cutoff_seq >= 20 > 16), so every single slot's exact
            # sequence number is uniquely determined and must match with zero gaps.
            for slot, got_seq in enumerate(slot_seqs):
                expected_slot_seq = cutoff_seq - ((cutoff_seq - 1 - slot) % writer_slots)
                must(got_seq == expected_slot_seq,
                     f"S2 writer {wid} slot {slot}: expected seq {expected_slot_seq} (cutoff={cutoff_seq}), got {got_seq}")
    finally:
        code, body = http("POST", "/v1/release", {"dev_id": ro_id})
        must(code == 200, f"release ro_s2 -> {code}: {body}")

    # Sparse-upper live snapshot E2E through overlaybd-ublkd: verifies sparse
    # createIfMissing, live restack, seal, commit, and RO readback.
    sp_cfg = os.path.join(WORK, "sparse_live.json")
    sp_u0_data = os.path.join(WORK, "sp_u0.data")
    sp_u0_idx = os.path.join(WORK, "sp_u0.index")
    sp_s1 = os.path.join(WORK, "sp_sealed_1.lsmt")
    sp_u1_data = os.path.join(WORK, "sp_u1.data")
    sp_u1_idx = os.path.join(WORK, "sp_u1.index")
    write_json(
        sp_cfg,
        {
            "lowers": [{"file": base_data}],
            "upper": {
                "data": sp_u0_data,
                "index": sp_u0_idx,
                "vsize": 1,
                "createIfMissing": True,
                "rwType": "sparse",
            },
        },
    )
    code, body = http("POST", "/v1/acquire", {"config": sp_cfg, "mode": "exclusive"})
    must(code == 200, f"acquire sparse device -> {code}: {body}")
    sp_resp = json.loads(body)
    sp_id = sp_resp["dev_id"]
    sp_dev = sp_resp["dev"]
    sp_pat1 = bytes([0x55]) * (4 * BLK)
    sp_pat2 = bytes([0x66]) * (4 * BLK)
    try:
        pwrite_sync(sp_dev, 0, sp_pat1)
        sp_req = os.path.join(WORK, "req_sp_s1.json")
        write_json(
            sp_req,
            {
                "lowers": [{"file": base_data}, {"file": sp_s1}],
                "upper": {
                    "data": sp_u1_data,
                    "index": sp_u1_idx,
                    "createIfMissing": True,
                },
            },
        )
        code, body = http("POST", "/v1/snapshot", {"dev_id": sp_id, "config": sp_req})
        must(code == 200, f"sparse snapshot S1 -> {code}: {body}")
        pwrite_sync(sp_dev, 0, sp_pat2)
        must(pread_direct(sp_dev, 0, 4 * BLK) == sp_pat2, "sparse post-S1 live write mismatch")
    finally:
        code, body = http("POST", "/v1/release", {"dev_id": sp_id})
        must(code == 200, f"release sparse device -> {code}: {body}")

    sp_z1 = os.path.join(WORK, "sp_s1.zfile")
    subprocess.run([COMMIT_BIN, "-f", "-z", "--commit_sealed", sp_s1, sp_z1], check=True)
    sp_ro_cfg = os.path.join(WORK, "sp_ro_s1.json")
    write_json(sp_ro_cfg, {"lowers": [{"file": base_data}, {"file": sp_z1}]})
    code, body = http("POST", "/v1/acquire", {"config": sp_ro_cfg, "mode": "exclusive"})
    must(code == 200, f"acquire sp_ro_s1 -> {code}: {body}")
    sp_ro_id = json.loads(body)["dev_id"]
    sp_ro_dev = json.loads(body)["dev"]
    try:
        must(pread_direct(sp_ro_dev, 0, 4 * BLK) == sp_pat1,
             "sparse S1 RO readback corrupted by post-S1 overwrite!")
    finally:
        code, body = http("POST", "/v1/release", {"dev_id": sp_ro_id})
        must(code == 200, f"release sp_ro_s1 -> {code}: {body}")

    # Empty-layers configs and invalid createIfMissing.rwType must return HTTP 400
    # (never crash the daemon or fold into 500).
    for name, cfg_obj in [
        ("empty_obj.json", {}),
        ("empty_lowers.json", {"lowers": []}),
        (
            "bad_rwtype.json",
            {
                "lowers": [{"file": base_data}],
                "upper": {
                    "data": os.path.join(WORK, "bad_rw.data"),
                    "index": os.path.join(WORK, "bad_rw.index"),
                    "createIfMissing": True,
                    "vsize": 1,
                    "rwType": "unknown",
                },
            },
        ),
    ]:
        p = os.path.join(WORK, name)
        write_json(p, cfg_obj)
        code, body = http("POST", "/v1/add", {"config": p})
        must(code == 400, f"/v1/add {name} expected 400, got {code}: {body}")
        code, body = http("POST", "/v1/acquire", {"config": p, "mode": "exclusive"})
        must(code == 400, f"/v1/acquire {name} expected 400, got {code}: {body}")
    code, body = http("GET", "/v1/ping")
    must(code == 200, f"ping after invalid configs failed: {code}: {body}")

    # Crash-recovery lock protection: simulate a process crash right after
    # sealing and moving a sparse upper (sp_s1) to move_to, BEFORE renaming
    # .snapshot -> active config. While another device holds move_to as a
    # read-only lower, acquiring the crashed RW config must return 409 WITHOUT
    # moving move_to back, truncating its sparse trailer, or touching journals.
    rec_cfg = os.path.join(WORK, "rec_sparse.json")
    rec_u0_data = os.path.join(WORK, "rec_u0.data")
    rec_u0_idx = os.path.join(WORK, "rec_u0.index")
    rec_move_to = os.path.join(WORK, "rec_moved_sealed.lsmt")
    rec_u1_data = os.path.join(WORK, "rec_u1.data")
    rec_u1_idx = os.path.join(WORK, "rec_u1.index")
    for p in (
        rec_cfg,
        rec_cfg + ".snapshot",
        rec_cfg + ".snapshot.undo",
        rec_u0_data,
        rec_u0_idx,
        rec_move_to,
        rec_u1_data,
        rec_u1_idx,
    ):
        if os.path.lexists(p):
            os.unlink(p)
    # Copy sp_s1 (a genuine 1 GiB sealed sparse layer containing sp_pat1 at
    # offset 0) sparsely to rec_move_to, create an empty matching sparse index
    # rec_u0_idx, and write uncommitted .snapshot + .snapshot.undo records.
    subprocess.run(["cp", "--sparse=always", sp_s1, rec_move_to], check=True)
    open(rec_u0_idx, "wb").close()
    write_json(
        rec_cfg,
        {
            "lowers": [{"file": base_data}],
            "upper": {"data": rec_u0_data, "index": rec_u0_idx},
        },
    )
    write_json(
        rec_cfg + ".snapshot",
        {
            "lowers": [{"file": base_data}, {"file": rec_move_to}],
            "upper": {"data": rec_u1_data, "index": rec_u1_idx, "createIfMissing": True},
        },
    )
    with open(rec_cfg + ".snapshot.undo", "w", encoding="utf-8") as f:
        f.write(f"{rec_u0_data}\n{rec_move_to}\n")

    def head_tail_digest(path):
        st = os.stat(path)
        h = hashlib.sha256()
        with open(path, "rb") as f:
            h.update(f.read(65536))
            if st.st_size > 65536:
                f.seek(max(0, st.st_size - 65536))
                h.update(f.read(65536))
        return st, h.hexdigest()

    before_st, before_sha = head_tail_digest(rec_move_to)

    rec_ro_cfg = os.path.join(WORK, "rec_ro_holder.json")
    write_json(rec_ro_cfg, {"lowers": [{"file": base_data}, {"file": rec_move_to}]})
    code, body = http("POST", "/v1/acquire", {"config": rec_ro_cfg, "mode": "exclusive"})
    must(code == 200, f"acquire rec_ro_holder -> {code}: {body}")
    rec_ro_id = json.loads(body)["dev_id"]
    try:
        code, body = http("POST", "/v1/acquire", {"config": rec_cfg, "mode": "exclusive"})
        must(code == 409, f"acquire crashed config while move_to held RO expected 409, got {code}: {body}")
        after_st, after_sha = head_tail_digest(rec_move_to)
        must(after_st.st_ino == before_st.st_ino and after_st.st_size == before_st.st_size,
             "conflict recovery modified move_to inode or truncated sparse trailer!")
        must(after_sha == before_sha, "conflict recovery mutated move_to header/trailer!")
        must(not os.path.exists(rec_u0_data), "conflict recovery moved rec_u0_data prematurely!")
        must(os.path.exists(rec_cfg + ".snapshot") and os.path.exists(rec_cfg + ".snapshot.undo"),
             "conflict recovery deleted journals prematurely!")
    finally:
        code, body = http("POST", "/v1/release", {"dev_id": rec_ro_id})
        must(code == 200, f"release rec_ro_holder -> {code}: {body}")

    # Once the RO holder releases move_to, acquiring rec_cfg recovers cleanly.
    code, body = http("POST", "/v1/acquire", {"config": rec_cfg, "mode": "exclusive"})
    must(code == 200, f"acquire crashed config after RO release -> {code}: {body}")
    rec_rw_id = json.loads(body)["dev_id"]
    rec_rw_dev = json.loads(body)["dev"]
    try:
        must(not os.path.exists(rec_move_to), "recovery did not move rec_move_to back")
        must(os.path.exists(rec_u0_data), "recovery did not restore rec_u0_data")
        must(not os.path.exists(rec_cfg + ".snapshot") and not os.path.exists(rec_cfg + ".snapshot.undo"),
             "recovery did not clean up journals")
        must(pread_direct(rec_rw_dev, 0, 4 * BLK) == sp_pat1,
             "recovered sparse device readback mismatch")
    finally:
        code, body = http("POST", "/v1/release", {"dev_id": rec_rw_id})
        must(code == 200, f"release recovered sparse device -> {code}: {body}")

    # Overlapping POST /v1/snapshot and POST /v1/release (and /v1/del) must
    # serialize cleanly (200 / 404 / 409) with zero crash or UAF.
    for round_idx in range(4):
        ov_cfg = os.path.join(WORK, f"ov_{round_idx}.json")
        ov_u0_d = os.path.join(WORK, f"ov_{round_idx}_u0.data")
        ov_u0_i = os.path.join(WORK, f"ov_{round_idx}_u0.index")
        ov_u1_d = os.path.join(WORK, f"ov_{round_idx}_u1.data")
        ov_u1_i = os.path.join(WORK, f"ov_{round_idx}_u1.index")
        ov_req = os.path.join(WORK, f"ov_{round_idx}_req.json")
        write_json(
            ov_cfg,
            {
                "lowers": [{"file": base_data}],
                "upper": {
                    "data": ov_u0_d,
                    "index": ov_u0_i,
                    "vsize": 1,
                    "createIfMissing": True,
                    "rwType": "hybrid",
                },
            },
        )
        write_json(
            ov_req,
            {
                "lowers": [{"file": base_data}, {"file": ov_u0_d}],
                "upper": {"data": ov_u1_d, "index": ov_u1_i, "createIfMissing": True},
            },
        )
        use_add = (round_idx % 2 == 1)
        if use_add:
            code, body = http("POST", "/v1/add", {"config": ov_cfg})
        else:
            code, body = http("POST", "/v1/acquire", {"config": ov_cfg, "mode": "exclusive"})
        must(code == 200, f"overlap round {round_idx} open -> {code}: {body}")
        ov_id = json.loads(body)["dev_id"]
        ov_dev = json.loads(body)["dev"]
        pwrite_sync(ov_dev, 0, bytes([0x30 + round_idx]) * BLK)
        results = {}
        barrier = threading.Barrier(2)

        def do_snap():
            barrier.wait()
            results["snap"] = http("POST", "/v1/snapshot", {"dev_id": ov_id, "config": ov_req})

        def do_close():
            barrier.wait()
            time.sleep(0.001 * round_idx)
            ep = "/v1/del" if use_add else "/v1/release"
            results["close"] = http("POST", ep, {"dev_id": ov_id})

        t1 = threading.Thread(target=do_snap)
        t2 = threading.Thread(target=do_close)
        t1.start()
        t2.start()
        t1.join(timeout=20)
        t2.join(timeout=20)
        must(not t1.is_alive() and not t2.is_alive(), f"overlap round {round_idx} hung")
        sc, sb = results["snap"]
        cc, cb = results["close"]
        must(sc in (200, 404, 409), f"overlap round {round_idx} unexpected snap {sc}: {sb}")
        must(cc in (200, 409), f"overlap round {round_idx} unexpected close {cc}: {cb}")
        if cc == 409:
            ep = "/v1/del" if use_add else "/v1/release"
            rc2, rb2 = http("POST", ep, {"dev_id": ov_id})
            must(rc2 == 200, f"overlap round {round_idx} cleanup {ep} -> {rc2}: {rb2}")
    code, body = http("GET", "/v1/ping")
    must(code == 200, f"ping after overlap tests failed: {code}: {body}")

    # Cross-daemon host-level lock test + legacy serviceConfig.enable disable:
    # start a second overlaybd-ublkd with a DIFFERENT --cache-dir and a service
    # config that enables legacy serviceConfig.enable=true. Verify:
    #  1) legacy serviceConfig HTTP port is NOT opened;
    #  2) Daemon 2 sees Daemon 1's host-level OFD locks across different --cache-dir.
    ublkd_bin = os.path.join(os.path.dirname(os.path.abspath(CREATE_BIN)), "overlaybd-ublkd")
    if not (os.path.isfile(ublkd_bin) and os.access(ublkd_bin, os.X_OK)):
        ublkd_bin = "/opt/overlaybd/bin/overlaybd-ublkd"
    if os.path.isfile(ublkd_bin) and os.access(ublkd_bin, os.X_OK):
        sock2 = os.path.join(WORK, "ublkd2.sock")
        cache2 = os.path.join(WORK, "cache2")
        svc2 = os.path.join(WORK, "svc2.json")
        log2 = os.path.join(WORK, "ublkd2.log")
        legacy_port = 19862
        write_json(
            svc2,
            {
                "registryCacheDir": os.path.join(cache2, "unused"),
                "ioEngine": 0,
                "logLevel": 1,
                "logPath": log2,
                "serviceConfig": {
                    "enable": True,
                    "address": f"http://127.0.0.1:{legacy_port}",
                },
            },
        )
        d2 = subprocess.Popen(
            [
                ublkd_bin,
                "--socket-path",
                sock2,
                "--service-config",
                svc2,
                "--cache-dir",
                cache2,
            ],
            stdout=subprocess.DEVNULL,
            stderr=subprocess.DEVNULL,
        )
        try:
            for _ in range(100):
                if os.path.exists(sock2):
                    break
                must(d2.poll() is None, f"second ublkd exited early: {d2.returncode}")
                time.sleep(0.05)
            must(os.path.exists(sock2), "second ublkd socket did not appear")

            # Legacy TCMU /snapshot server must NOT be listening on legacy_port.
            probe = socket.socket(socket.AF_INET, socket.SOCK_STREAM)
            try:
                probe.settimeout(0.5)
                must(
                    probe.connect_ex(("127.0.0.1", legacy_port)) != 0,
                    f"legacy serviceConfig API unexpectedly listening on port {legacy_port}!",
                )
            finally:
                probe.close()

            xd_cfg = os.path.join(WORK, "xdaemon.json")
            xd_u0_d = os.path.join(WORK, "xd_u0.data")
            xd_u0_i = os.path.join(WORK, "xd_u0.index")
            xd_u1_d = os.path.join(WORK, "xd_u1.data")
            xd_u1_i = os.path.join(WORK, "xd_u1.index")
            xd_req = os.path.join(WORK, "xd_snap.json")
            write_json(
                xd_cfg,
                {
                    "lowers": [{"file": base_data}],
                    "upper": {
                        "data": xd_u0_d,
                        "index": xd_u0_i,
                        "vsize": 1,
                        "createIfMissing": True,
                        "rwType": "hybrid",
                    },
                },
            )
            code, body = http("POST", "/v1/add", {"config": xd_cfg})
            must(code == 200, f"daemon1 add xd_cfg -> {code}: {body}")
            xd_id = json.loads(body)["dev_id"]
            try:
                # Daemon 2 with a different --cache-dir must get 409 on the same RW image.
                c2, b2 = ublkd_http(sock2, "POST", "/v1/add", {"config": xd_cfg})
                must(c2 == 409, f"daemon2 same RW image expected 409, got {c2}: {b2}")

                # Snapshot on Daemon 1 seals xd_u0_d and atomically downgrades to F_RDLCK.
                write_json(
                    xd_req,
                    {
                        "lowers": [{"file": base_data}, {"file": xd_u0_d}],
                        "upper": {"data": xd_u1_d, "index": xd_u1_i, "createIfMissing": True},
                    },
                )
                code, body = http("POST", "/v1/snapshot", {"dev_id": xd_id, "config": xd_req})
                must(code == 200, f"daemon1 snapshot xd -> {code}: {body}")

                # Post-snapshot replaced config inode must stay locked against
                # cross-daemon resultFile (even via a hardlink to the new inode).
                xd_cfg_link = os.path.join(WORK, "xd_cfg_hardlink.json")
                if os.path.lexists(xd_cfg_link):
                    os.unlink(xd_cfg_link)
                os.link(xd_cfg, xd_cfg_link)
                xd_cfg_bytes = open(xd_cfg, "rb").read()
                xd_rf_cfg = os.path.join(WORK, "xd_rf_xdev.json")
                write_json(xd_rf_cfg, {"lowers": [{"file": base_data}], "resultFile": xd_cfg_link})
                c_rf, b_rf = ublkd_http(sock2, "POST", "/v1/add", {"config": xd_rf_cfg})
                must(c_rf == 409,
                     f"daemon2 resultFile hardlink to post-snapshot active config expected 409, got {c_rf}: {b_rf}")
                must(open(xd_cfg, "rb").read() == xd_cfg_bytes,
                     "post-snapshot active config xd_cfg was truncated via hardlink resultFile!")
                os.unlink(xd_cfg_link)

                # Daemon 2 can now mount sealed xd_u0_d RO (200), but still gets 409
                # trying to open xd_u0_d or xd_u1_d as RW!
                xd_ro = os.path.join(WORK, "xd_ro.json")
                write_json(xd_ro, {"lowers": [{"file": base_data}, {"file": xd_u0_d}]})
                c2, b2 = ublkd_http(sock2, "POST", "/v1/add", {"config": xd_ro})
                must(c2 == 200, f"daemon2 RO mount sealed xd_u0_d expected 200, got {c2}: {b2}")
                xd_ro_id = json.loads(b2)["dev_id"]
                try:
                    xd_rw2 = os.path.join(WORK, "xd_rw2.json")
                    write_json(
                        xd_rw2,
                        {
                            "lowers": [{"file": base_data}],
                            "upper": {"data": xd_u1_d, "index": xd_u1_i},
                        },
                    )
                    c3, b3 = ublkd_http(sock2, "POST", "/v1/add", {"config": xd_rw2})
                    must(c3 == 409, f"daemon2 RW mount new upper expected 409, got {c3}: {b3}")
                finally:
                    cd, bd = ublkd_http(sock2, "POST", "/v1/del", {"dev_id": xd_ro_id})
                    must(cd == 200, f"daemon2 del xd_ro -> {cd}: {bd}")
            finally:
                code, body = http("POST", "/v1/del", {"dev_id": xd_id})
                must(code == 200, f"daemon1 del xd -> {code}: {body}")
        finally:
            d2.send_signal(signal.SIGTERM)
            try:
                d2.wait(timeout=15)
            except subprocess.TimeoutExpired:
                d2.kill()
                d2.wait()

    # resultFile protection: self-layer alias (400) and cross-device active
    # layer alias (409) must NEVER truncate the target layer on /v1/add or /v1/acquire.
    rf_holder_cfg = os.path.join(WORK, "rf_holder.json")
    write_json(rf_holder_cfg, {"lowers": [{"file": base_data}, {"file": z1}]})
    z1_size_before = os.path.getsize(z1)
    code, body = http("POST", "/v1/add", {"config": rf_holder_cfg})
    must(code == 200, f"add rf_holder -> {code}: {body}")
    rf_holder_id = json.loads(body)["dev_id"]
    try:
        rf_self_cfg = os.path.join(WORK, "rf_self.json")
        write_json(rf_self_cfg, {"lowers": [{"file": base_data}], "resultFile": base_data})
        code, body = http("POST", "/v1/add", {"config": rf_self_cfg})
        must(code == 400, f"self-colliding resultFile expected 400, got {code}: {body}")

        rf_xdev_cfg = os.path.join(WORK, "rf_xdev.json")
        write_json(rf_xdev_cfg, {"lowers": [{"file": base_data}], "resultFile": z1})
        code, body = http("POST", "/v1/add", {"config": rf_xdev_cfg})
        must(code == 409, f"cross-device resultFile on active lower expected 409, got {code}: {body}")
        code, body = http("POST", "/v1/acquire", {"config": rf_xdev_cfg, "mode": "exclusive"})
        must(code == 409, f"acquire cross-device resultFile expected 409, got {code}: {body}")
        must(os.path.getsize(z1) == z1_size_before, "active lower z1 was truncated by resultFile!")

        # Cross-device resultFile targeting another device's active config.v1.json
        # must also return 409 without truncating that config.
        rf_holder_bytes = open(rf_holder_cfg, "rb").read()
        rf_xcfg = os.path.join(WORK, "rf_xcfg.json")
        write_json(rf_xcfg, {"lowers": [{"file": base_data}], "resultFile": rf_holder_cfg})
        code, body = http("POST", "/v1/add", {"config": rf_xcfg})
        must(code == 409, f"cross-device resultFile on active config expected 409, got {code}: {body}")
        code, body = http("POST", "/v1/acquire", {"config": rf_xcfg, "mode": "exclusive"})
        must(code == 409, f"acquire cross-device resultFile on active config expected 409, got {code}: {body}")
        must(open(rf_holder_cfg, "rb").read() == rf_holder_bytes,
             "active config rf_holder_cfg was truncated by cross-device resultFile!")
    finally:
        code, body = http("POST", "/v1/del", {"dev_id": rf_holder_id})
        must(code == 200, f"del rf_holder -> {code}: {body}")

    # Half-present createIfMissing state must return HTTP 409 (not 500).
    hp_data = os.path.join(WORK, "half_present.data")
    hp_idx = os.path.join(WORK, "half_present.index")
    hp_cfg = os.path.join(WORK, "half_present.json")
    for p in (hp_data, hp_idx):
        if os.path.lexists(p):
            os.unlink(p)
    with open(hp_data, "wb") as f:
        f.write(b"preexisting-foreign")
    write_json(
        hp_cfg,
        {
            "lowers": [{"file": base_data}],
            "upper": {
                "data": hp_data,
                "index": hp_idx,
                "vsize": 1,
                "createIfMissing": True,
                "rwType": "hybrid",
            },
        },
    )
    code, body = http("POST", "/v1/add", {"config": hp_cfg})
    must(code == 409, f"half-present /v1/add expected 409, got {code}: {body}")
    code, body = http("POST", "/v1/acquire", {"config": hp_cfg, "mode": "exclusive"})
    must(code == 409, f"half-present /v1/acquire expected 409, got {code}: {body}")

    # Upper-only writable device must reject /v1/snapshot cleanly with HTTP 400.
    uo_cfg = os.path.join(WORK, "upper_only.json")
    uo_d = os.path.join(WORK, "uo_0.data")
    uo_i = os.path.join(WORK, "uo_0.index")
    write_json(
        uo_cfg,
        {
            "upper": {
                "data": uo_d,
                "index": uo_i,
                "vsize": 1,
                "createIfMissing": True,
                "rwType": "hybrid",
            }
        },
    )
    code, body = http("POST", "/v1/add", {"config": uo_cfg})
    must(code == 200, f"add upper-only -> {code}: {body}")
    uo_id = json.loads(body)["dev_id"]
    try:
        uo_req = os.path.join(WORK, "uo_snap_req.json")
        write_json(
            uo_req,
            {
                "lowers": [{"file": uo_d}],
                "upper": {
                    "data": os.path.join(WORK, "uo_1.data"),
                    "index": os.path.join(WORK, "uo_1.index"),
                    "createIfMissing": True,
                },
            },
        )
        code, body = http("POST", "/v1/snapshot", {"dev_id": uo_id, "config": uo_req})
        must(code == 400 and "lower" in body.lower(),
             f"upper-only snapshot expected 400 explaining lower requirement, got {code}: {body}")
    finally:
        code, body = http("POST", "/v1/del", {"dev_id": uo_id})
        must(code == 200, f"del upper-only -> {code}: {body}")

    # Bidirectional snapshot + resize interleaving with a barrier: both endpoints
    # must serialize cleanly (200 / 409 / 501) without crashing or corrupting data.
    rs_cfg = os.path.join(WORK, "snap_resize.json")
    rs_u0_d = os.path.join(WORK, "rs_u0.data")
    rs_u0_i = os.path.join(WORK, "rs_u0.index")
    rs_u1_d = os.path.join(WORK, "rs_u1.data")
    rs_u1_i = os.path.join(WORK, "rs_u1.index")
    rs_req = os.path.join(WORK, "rs_snap_req.json")
    write_json(
        rs_cfg,
        {
            "lowers": [{"file": base_data}],
            "upper": {
                "data": rs_u0_d,
                "index": rs_u0_i,
                "vsize": 1,
                "createIfMissing": True,
                "rwType": "hybrid",
            },
        },
    )
    write_json(
        rs_req,
        {
            "lowers": [{"file": base_data}, {"file": rs_u0_d}],
            "upper": {"data": rs_u1_d, "index": rs_u1_i, "createIfMissing": True},
        },
    )
    code, body = http("POST", "/v1/add", {"config": rs_cfg})
    must(code == 200, f"add snap_resize -> {code}: {body}")
    rs_id = json.loads(body)["dev_id"]
    try:
        sr_res = {}
        sr_bar = threading.Barrier(2)

        def run_snap():
            sr_bar.wait()
            sr_res["snap"] = http("POST", "/v1/snapshot", {"dev_id": rs_id, "config": rs_req})

        def run_resize():
            sr_bar.wait()
            sr_res["resize"] = http("POST", "/v1/resize", {"dev_id": rs_id, "size_gb": 2})

        t_s = threading.Thread(target=run_snap)
        t_r = threading.Thread(target=run_resize)
        t_s.start()
        t_r.start()
        t_s.join(timeout=20)
        t_r.join(timeout=20)
        must(not t_s.is_alive() and not t_r.is_alive(), "snapshot+resize interleave hung")
        sc, sb = sr_res["snap"]
        rc_rs, rb_rs = sr_res["resize"]
        must(sc in (200, 409), f"snapshot+resize unexpected snap {sc}: {sb}")
        must(rc_rs in (200, 409, 501), f"snapshot+resize unexpected resize {rc_rs}: {rb_rs}")
    finally:
        code, body = http("POST", "/v1/del", {"dev_id": rs_id})
        must(code == 200, f"del snap_resize -> {code}: {body}")

    # Real CLI (overlaybd-ublk) vs daemon (overlaybd-ublkd) lock exclusion across
    # DIFFERENT --cache-dir directories.
    ublk_cli_bin = os.path.join(os.path.dirname(os.path.abspath(CREATE_BIN)), "overlaybd-ublk")
    if not (os.path.isfile(ublk_cli_bin) and os.access(ublk_cli_bin, os.X_OK)):
        ublk_cli_bin = "/opt/overlaybd/bin/overlaybd-ublk"
    if os.path.isfile(ublk_cli_bin) and os.access(ublk_cli_bin, os.X_OK):
        cli_cache = os.path.join(WORK, "cli_cache")
        cli_svc = os.path.join(WORK, "cli_svc.json")
        cli_log = os.path.join(WORK, "cli.log")
        cli_cfg = os.path.join(WORK, "cli_img.json")
        cli_d = os.path.join(WORK, "cli_u0.data")
        cli_i = os.path.join(WORK, "cli_u0.index")
        write_json(
            cli_svc,
            {
                "registryCacheDir": os.path.join(cli_cache, "unused"),
                "ioEngine": 0,
                "logLevel": 1,
                "logPath": cli_log,
            },
        )
        write_json(
            cli_cfg,
            {
                "lowers": [{"file": base_data}],
                "upper": {
                    "data": cli_d,
                    "index": cli_i,
                    "vsize": 1,
                    "createIfMissing": True,
                    "rwType": "hybrid",
                },
            },
        )
        cli_proc = subprocess.Popen(
            [
                ublk_cli_bin,
                "add",
                "--foreground",
                "--config",
                cli_cfg,
                "--service-config",
                cli_svc,
                "--cache-dir",
                cli_cache,
            ],
            stdout=subprocess.PIPE,
            stderr=subprocess.PIPE,
            text=True,
        )
        try:
            ready_line = ""
            stdout_fd = cli_proc.stdout.fileno()
            buf = b""
            deadline = time.monotonic() + 15.0
            while time.monotonic() < deadline:
                remaining = max(0.0, deadline - time.monotonic())
                rlist, _, _ = select.select([stdout_fd], [], [], min(0.25, remaining))
                if not rlist:
                    if cli_proc.poll() is not None:
                        break
                    continue
                chunk = os.read(stdout_fd, 4096)
                if not chunk:
                    break
                buf += chunk
                while b"\n" in buf:
                    raw_line, buf = buf.split(b"\n", 1)
                    line = raw_line.decode("utf-8", errors="replace").strip()
                    if line.startswith("/dev/ublkb"):
                        ready_line = line
                        break
                if ready_line:
                    break
            must(ready_line.startswith("/dev/ublkb"),
                 f"overlaybd-ublk CLI failed to start within 15s: out={ready_line!r}")
            # Daemon (different --cache-dir) must be rejected with 409 while CLI holds it.
            code, body = http("POST", "/v1/add", {"config": cli_cfg})
            must(code == 409, f"daemon add while CLI holds RW image expected 409, got {code}: {body}")
        finally:
            cli_proc.send_signal(signal.SIGTERM)
            try:
                cli_proc.wait(timeout=15)
            except subprocess.TimeoutExpired:
                cli_proc.kill()
                cli_proc.wait()
        # After CLI exits, daemon opens the same config cleanly (200).
        code, body = http("POST", "/v1/add", {"config": cli_cfg})
        must(code == 200, f"daemon add after CLI exit expected 200, got {code}: {body}")
        cli_dev_id = json.loads(body)["dev_id"]
        code, body = http("POST", "/v1/del", {"dev_id": cli_dev_id})
        must(code == 200, f"daemon del cli_cfg -> {code}: {body}")

    # Verify active upper's stage_path remains locked AFTER normal open
    # finalize AND AFTER live snapshot handover (including through a real
    # bind-mount alias), AND verify RW restart recovery locks pre-existing
    # .snapshot / .snapshot.undo journal inodes against concurrent writers.
    def stage_record_path(data_p, idx_p):
        def norm_nofollow(p):
            ab = os.path.abspath(p)
            d, b = os.path.split(ab)
            return os.path.join(os.path.realpath(d), b)

        key = (norm_nofollow(data_p) + "\n" + norm_nofollow(idx_p)).encode("utf-8")
        h = 14695981039346656037
        for byte in key:
            h ^= byte
            h = (h * 1099511628211) & 0xFFFFFFFFFFFFFFFF
        return os.path.join(os.path.dirname(data_p), f".obd_stage_{h:016x}.tmp")

    stg_dir = os.path.join(WORK, "stg_real_dir")
    stg_bind = os.path.join(WORK, "stg_bind_dir")
    os.makedirs(stg_dir, exist_ok=True)
    os.makedirs(stg_bind, exist_ok=True)
    bind_mounted = False
    try:
        subprocess.run(["mount", "--bind", stg_dir, stg_bind], check=True)
        bind_mounted = True
    except Exception:
        bind_mounted = False

    stg_cfg = os.path.join(WORK, "stg_img.json")
    stg_u0_d = os.path.join(stg_dir, "u0.data")
    stg_u0_i = os.path.join(stg_dir, "u0.index")
    stg_u1_d = os.path.join(stg_dir, "u1.data")
    stg_u1_i = os.path.join(stg_dir, "u1.index")
    stg_u0_stage = stage_record_path(stg_u0_d, stg_u0_i)
    stg_u1_stage = stage_record_path(stg_u1_d, stg_u1_i)
    write_json(
        stg_cfg,
        {
            "lowers": [{"file": base_data}],
            "upper": {
                "data": stg_u0_d,
                "index": stg_u0_i,
                "vsize": 1,
                "createIfMissing": True,
                "rwType": "hybrid",
            },
        },
    )
    try:
        # 1. Non-existent stage_path aliased via real bind mount in resultFile
        #    of the SAME config -> rejected 400 without creating stage file.
        if bind_mounted:
            bind_same_cfg = os.path.join(WORK, "stg_bind_same.json")
            bind_u0_stage = os.path.join(stg_bind, os.path.basename(stg_u0_stage))
            write_json(
                bind_same_cfg,
                {
                    "lowers": [{"file": base_data}],
                    "upper": {
                        "data": stg_u0_d,
                        "index": stg_u0_i,
                        "vsize": 1,
                        "createIfMissing": True,
                        "rwType": "hybrid",
                    },
                    "resultFile": bind_u0_stage,
                },
            )
            code, body = http("POST", "/v1/add", {"config": bind_same_cfg})
            must(code == 400, f"bind-mount resultFile==stage expected 400, got {code}: {body}")
            must(not os.path.exists(stg_u0_stage),
                 "bind-mount resultFile==stage created empty stage file")

        # 2. Open RW device A, then verify Device B's resultFile targeting A's
        #    active upper stage_path (direct AND via bind mount) gets 409 and
        #    never creates the stage file.
        code, body = http("POST", "/v1/add", {"config": stg_cfg})
        must(code == 200, f"add stg_cfg -> {code}: {body}")
        stg_id = json.loads(body)["dev_id"]
        try:
            probe_targets = [stg_u0_stage]
            if bind_mounted:
                probe_targets.append(os.path.join(stg_bind, os.path.basename(stg_u0_stage)))
            for idx_p, res_target in enumerate(probe_targets):
                peer_cfg = os.path.join(WORK, f"stg_peer_open_{idx_p}.json")
                write_json(
                    peer_cfg,
                    {"lowers": [{"file": base_data}], "resultFile": res_target},
                )
                code, body = http("POST", "/v1/add", {"config": peer_cfg})
                must(code == 409,
                     f"peer resultFile==active u0 stage ({res_target}) expected 409, got {code}: {body}")
                must(not os.path.exists(stg_u0_stage),
                     f"peer resultFile created active u0 stage file ({res_target})")

            # 3. Live snapshot A from u0 -> u1, then verify u1's stage_path is
            #    retained locked AFTER handover (direct AND via bind mount).
            stg_snap_req = os.path.join(WORK, "stg_snap_req.json")
            write_json(
                stg_snap_req,
                {
                    "lowers": [{"file": base_data}, {"file": stg_u0_d}],
                    "upper": {
                        "data": stg_u1_d,
                        "index": stg_u1_i,
                        "createIfMissing": True,
                    },
                },
            )
            code, body = http("POST", "/v1/snapshot", {"dev_id": stg_id, "config": stg_snap_req})
            must(code == 200, f"snapshot stg_cfg u0->u1 -> {code}: {body}")

            u1_targets = [stg_u1_stage]
            if bind_mounted:
                u1_targets.append(os.path.join(stg_bind, os.path.basename(stg_u1_stage)))
            for idx_p, res_target in enumerate(u1_targets):
                peer_cfg = os.path.join(WORK, f"stg_peer_handover_{idx_p}.json")
                write_json(
                    peer_cfg,
                    {"lowers": [{"file": base_data}], "resultFile": res_target},
                )
                code, body = http("POST", "/v1/add", {"config": peer_cfg})
                must(code == 409,
                     f"peer resultFile==post-handover u1 stage ({res_target}) expected 409, got {code}: {body}")
                must(not os.path.exists(stg_u1_stage),
                     f"peer resultFile created post-handover u1 stage file ({res_target})")
        finally:
            code, body = http("POST", "/v1/del", {"dev_id": stg_id})
            must(code == 200, f"del stg_cfg -> {code}: {body}")

        # 4. RW restart recovery must acquire F_WRLCK on existing .snapshot
        #    journal inode: hold an OFD F_WRLCK on its layer_locks/ino_* entry
        #    and verify /v1/add returns 409 preserving the journal, then release
        #    and verify /v1/add recovers cleanly (200).
        stg_pending = stg_cfg + ".snapshot"
        with open(stg_pending, "w", encoding="utf-8") as f:
            f.write("{}")
        jst = os.lstat(stg_pending)
        lock_root = os.environ.get("OVERLAYBD_UBLK_LOCK_DIR", "/var/run/overlaybd-ublk/locks")
        jino_dir = os.path.join(lock_root, "layer_locks", f"ino_{jst.st_dev}_{jst.st_ino}")
        os.makedirs(jino_dir, exist_ok=True)
        jlock_fd = os.open(os.path.join(jino_dir, ".lock"), os.O_RDWR | os.O_CREAT, 0o600)
        F_OFD_SETLK = 37
        fl_wr = struct.pack("hhqqi4x", fcntl.F_WRLCK, os.SEEK_SET, 0, 0, 0)
        try:
            fcntl.fcntl(jlock_fd, F_OFD_SETLK, fl_wr)
            code, body = http("POST", "/v1/add", {"config": stg_cfg})
            must(code == 409,
                 f"RW restart with locked .snapshot inode expected 409, got {code}: {body}")
            must(os.path.exists(stg_pending),
                 "RW restart removed .snapshot while its inode lock was held")
        finally:
            os.close(jlock_fd)
        code, body = http("POST", "/v1/add", {"config": stg_cfg})
        must(code == 200, f"RW restart after releasing .snapshot inode lock -> {code}: {body}")
        rec_id = json.loads(body)["dev_id"]
        must(not os.path.exists(stg_pending), "RW restart did not clean .snapshot after recovery")
        code, body = http("POST", "/v1/del", {"dev_id": rec_id})
        must(code == 200, f"del recovered stg_cfg -> {code}: {body}")

        # 5. RW restart recovery with BOTH .snapshot and .snapshot.undo must
        #    also lock .snapshot.undo's inode BEFORE reading/unlinking it.
        stg_undo = stg_cfg + ".snapshot.undo"
        stg_fake_move = os.path.join(WORK, "stg_fake_move.lsmt")
        if os.path.exists(stg_fake_move):
            os.unlink(stg_fake_move)
        u1_st = os.stat(stg_u1_d)
        os.rename(stg_u1_d, stg_fake_move)
        with open(stg_pending, "w", encoding="utf-8") as f:
            f.write("{}")
        with open(stg_undo, "w", encoding="utf-8") as f:
            f.write(f"{os.path.abspath(stg_u1_d)}\n{os.path.abspath(stg_fake_move)}\n"
                    f"{u1_st.st_dev}:{u1_st.st_ino}\n")
        ust = os.lstat(stg_undo)
        uino_dir = os.path.join(lock_root, "layer_locks", f"ino_{ust.st_dev}_{ust.st_ino}")
        os.makedirs(uino_dir, exist_ok=True)
        ulock_fd = os.open(os.path.join(uino_dir, ".lock"), os.O_RDWR | os.O_CREAT, 0o600)
        try:
            fcntl.fcntl(ulock_fd, F_OFD_SETLK, fl_wr)
            code, body = http("POST", "/v1/add", {"config": stg_cfg})
            must(code == 409,
                 f"RW restart with locked .snapshot.undo inode expected 409, got {code}: {body}")
            must(os.path.exists(stg_pending) and os.path.exists(stg_undo),
                 "RW restart touched journals while .snapshot.undo inode lock was held")
            must(os.path.exists(stg_fake_move) and not os.path.exists(stg_u1_d),
                 "RW restart moved layer while .snapshot.undo inode lock was held")
        finally:
            os.close(ulock_fd)
        code, body = http("POST", "/v1/add", {"config": stg_cfg})
        must(code == 200, f"RW restart after releasing .snapshot.undo inode lock -> {code}: {body}")
        rec2_id = json.loads(body)["dev_id"]
        must(not os.path.exists(stg_pending) and not os.path.exists(stg_undo),
             "RW restart did not clean .snapshot + .snapshot.undo after recovery")
        must(os.path.exists(stg_u1_d) and not os.path.exists(stg_fake_move),
             "RW restart did not move layer back from stg_fake_move")
        code, body = http("POST", "/v1/del", {"dev_id": rec2_id})
        must(code == 200, f"del recovered pair stg_cfg -> {code}: {body}")
    finally:
        if bind_mounted:
            subprocess.run(["umount", stg_bind], check=False)

    print(
        f"OK: live snapshot S1 ({os.path.getsize(z1)} B) + S2 delta ({os.path.getsize(z2)} B), "
        f"sparse S1 ({os.path.getsize(sp_z1)} B), "
        f"writers pre={pre_s2_completed} post={post_s2_started}"
    )


if __name__ == "__main__":
    main()
