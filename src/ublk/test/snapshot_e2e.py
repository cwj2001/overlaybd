#!/usr/bin/env python3
"""End-to-end live incremental snapshot test for overlaybd-ublkd.

Exercises POST /v1/snapshot over a live /dev/ublkbN device:
  1. Empty-upper snapshot with move-to-target and upper.createIfMissing
  2. Chained incremental snapshots (move + in-place) across writes/overwrites
  3. Point-in-time readback of each sealed snapshot chain via RO devices
  4. HTTP 400 / 404 / 409 error paths (including EXDEV -> 400 when slow_dir is set)
  5. Warm-pool exclusive RW write lock + snapshot on a pooled device (when pool is enabled)
  6. Deterministic in-flight write drain + concurrent 409 + snapshot boundary
     (when --dm-name and --slow-dir are provided)

Usage: snapshot_e2e.py <socket> <work_dir> <base_lower_file> [--dm-name NAME --slow-dir DIR]
"""
import argparse
import json
import mmap
import os
import socket
import subprocess
import sys
import threading
import time

SOCK = ""


def http(method, path, body=None, timeout=30):
    s = socket.socket(socket.AF_UNIX, socket.SOCK_STREAM)
    s.settimeout(timeout)
    s.connect(SOCK)
    data = json.dumps(body).encode() if body is not None else b""
    s.sendall(
        (
            f"{method} {path} HTTP/1.1\r\nHost: localhost\r\n"
            f"Content-Length: {len(data)}\r\nConnection: close\r\n\r\n"
        ).encode()
        + data
    )
    buf = b""
    while b"\r\n\r\n" not in buf:
        chunk = s.recv(65536)
        if not chunk:
            break
        buf += chunk
    head, _, payload = buf.partition(b"\r\n\r\n")
    clen = 0
    for line in head.split(b"\r\n")[1:]:
        if line.lower().startswith(b"content-length:"):
            clen = int(line.split(b":", 1)[1].strip())
    while len(payload) < clen:
        chunk = s.recv(65536)
        if not chunk:
            break
        payload += chunk
    s.close()
    parts = head.split(b"\r\n")[0].split()
    status = int(parts[1]) if len(parts) >= 2 else 0
    return status, payload[:clen].decode(errors="replace")


def write_json(path, obj):
    with open(path, "w", encoding="utf-8") as f:
        json.dump(obj, f)


def pwrite_sync(dev_path, offset, data):
    fd = os.open(dev_path, os.O_RDWR)
    try:
        assert os.pwrite(fd, data, offset) == len(data)
        os.fsync(fd)
    finally:
        os.close(fd)


def pwrite_direct(dev_path, offset, data):
    assert len(data) % 4096 == 0 and offset % 4096 == 0
    buf = mmap.mmap(-1, len(data))
    fd = os.open(dev_path, os.O_RDWR | os.O_DIRECT)
    try:
        buf[:] = data
        assert os.pwrite(fd, buf, offset) == len(data)
    finally:
        os.close(fd)
        buf.close()


def pread_exact(dev_path, offset, size):
    fd = os.open(dev_path, os.O_RDONLY)
    try:
        data = os.pread(fd, size, offset)
        assert len(data) == size, f"short read {len(data)}/{size}"
        return data
    finally:
        os.close(fd)


def pread_direct(dev_path, offset, size):
    assert size % 4096 == 0 and offset % 4096 == 0
    fd = os.open(dev_path, os.O_RDONLY | os.O_DIRECT)
    try:
        buf = mmap.mmap(-1, size)
        try:
            n = os.preadv(fd, [buf], offset)
            assert n == size, f"short direct read {n}/{size}"
            return bytes(buf[:size])
        finally:
            buf.close()
    finally:
        os.close(fd)


def expect_status(code, expected, body, label):
    if code != expected:
        raise AssertionError(f"{label}: expected HTTP {expected}, got {code}: {body}")


def dev_state(dev_id):
    code, body = http("GET", "/v1/list")
    expect_status(code, 200, body, "list")
    for d in json.loads(body).get("devices", []):
        if d.get("dev_id") == dev_id:
            return d.get("state")
    return None


def wait_ublk_write_inflight(dev_id, timeout=5.0):
    inflight_path = f"/sys/block/ublkb{dev_id}/inflight"
    deadline = time.monotonic() + timeout
    while time.monotonic() < deadline:
        try:
            with open(inflight_path, "r", encoding="utf-8") as f:
                parts = f.read().split()
            if len(parts) >= 2 and int(parts[1]) > 0:
                return True
        except OSError:
            pass
        time.sleep(0.01)
    return False


def test_warm_pool_rw_lock(work, base_lower):
    code, body = http("GET", "/v1/pool")
    expect_status(code, 200, body, "get pool")
    pool = json.loads(body)
    if pool.get("low", 0) <= 0:
        return
    hits_before = pool.get("hits", 0)

    pool_dir = os.path.join(work, "pool_rw")
    os.makedirs(pool_dir, exist_ok=True)
    pool_cfg = os.path.join(pool_dir, "active.json")
    pool_req = os.path.join(pool_dir, "req.json")
    u0_data = os.path.join(pool_dir, "u0.data")
    u0_idx = os.path.join(pool_dir, "u0.index")
    u1_data = os.path.join(pool_dir, "u1.data")
    u1_idx = os.path.join(pool_dir, "u1.index")
    s0 = os.path.join(pool_dir, "s0.lsmt")

    write_json(
        pool_cfg,
        {
            "lowers": [{"file": base_lower}],
            "upper": {
                "data": u0_data,
                "index": u0_idx,
                "createIfMissing": True,
                "vsize": 1,
            },
        },
    )

    leased_id = None
    extra_leases = []
    try:
        code, body = http("POST", "/v1/acquire", {"config": pool_cfg, "mode": "exclusive"})
        expect_status(code, 200, body, "pool acquire 1")
        info = json.loads(body)
        leased_id = info["dev_id"]
        dev_path = info["dev"]

        code, body = http("GET", "/v1/pool")
        expect_status(code, 200, body, "get pool after acquire")
        assert json.loads(body).get("hits", 0) > hits_before, f"expected warm pool hit: {body}"

        # Second exclusive acquire of the same writable image must be rejected (409).
        code, body = http("POST", "/v1/acquire", {"config": pool_cfg, "mode": "exclusive"})
        expect_status(code, 409, body, "duplicate warm-pool exclusive acquire")

        # Direct /v1/add of the same writable image must also return 409.
        code, body = http("POST", "/v1/add", {"config": pool_cfg})
        expect_status(code, 409, body, "duplicate /v1/add while pooled lease active")

        # Live snapshot on the warm-pool leased device succeeds cleanly.
        pat_p = b"P" * 4096
        pwrite_sync(dev_path, 0, pat_p)
        write_json(
            pool_req,
            {
                "lowers": [{"file": base_lower}, {"file": s0}],
                "upper": {
                    "data": u1_data,
                    "index": u1_idx,
                    "createIfMissing": True,
                },
            },
        )
        code, body = http("POST", "/v1/snapshot", {"dev_id": leased_id, "config": pool_req})
        expect_status(code, 200, body, "snapshot on pooled device")
        assert pread_exact(dev_path, 0, 4096) == pat_p

        # Idempotent retry of the committed snapshot request must still succeed (200).
        code, body = http("POST", "/v1/snapshot", {"dev_id": leased_id, "config": pool_req})
        expect_status(code, 200, body, "idempotent snapshot retry on pooled device")

        # After commit, pool_cfg and pool_req are two different config files pointing
        # at the same active upper (u1); acquiring or adding pool_req must return 409.
        code, body = http("POST", "/v1/acquire", {"config": pool_req, "mode": "exclusive"})
        expect_status(code, 409, body, "cross-config acquire of active snapshot upper")
        code, body = http("POST", "/v1/add", {"config": pool_req})
        expect_status(code, 409, body, "cross-config add of active snapshot upper")

        # Exhaust remaining idle warm-pool slots so duplicate acquire hits dev->start(),
        # and verify the pool-exhausted fallback also returns 409 (not 500).
        exhausted_verified = False
        for attempt in range(4):
            code, body = http("GET", "/v1/pool")
            expect_status(code, 200, body, "get pool before exhaust")
            cur_pool = json.loads(body)
            while cur_pool.get("idle", 0) > 0:
                idx = len(extra_leases)
                ecfg = os.path.join(pool_dir, f"filler_{idx}.json")
                write_json(
                    ecfg,
                    {
                        "lowers": [{"file": base_lower}],
                        "upper": {
                            "data": os.path.join(pool_dir, f"filler_{idx}.data"),
                            "index": os.path.join(pool_dir, f"filler_{idx}.index"),
                            "createIfMissing": True,
                            "vsize": 1,
                        },
                    },
                )
                code, body = http("POST", "/v1/acquire", {"config": ecfg, "mode": "exclusive"})
                expect_status(code, 200, body, f"acquire pool filler {idx}")
                extra_leases.append(json.loads(body)["dev_id"])
                code, body = http("GET", "/v1/pool")
                expect_status(code, 200, body, "get pool during exhaust")
                cur_pool = json.loads(body)
            misses_before = cur_pool.get("misses", 0)
            code, body = http("POST", "/v1/acquire", {"config": pool_req, "mode": "exclusive"})
            expect_status(code, 409, body, "pool-exhausted duplicate acquire")
            code, body = http("GET", "/v1/pool")
            expect_status(code, 200, body, "get pool after exhausted acquire")
            if json.loads(body).get("misses", 0) > misses_before:
                exhausted_verified = True
                break
        assert exhausted_verified, "failed to observe pool-exhausted miss path"

        for did in reversed(extra_leases):
            code, body = http("POST", "/v1/release", {"dev_id": did})
            expect_status(code, 200, body, "release pool filler")
        extra_leases.clear()

        code, body = http("POST", "/v1/release", {"dev_id": leased_id})
        expect_status(code, 200, body, "pool release 1")
        leased_id = None

        # After release, the swapped upper locks must be freed so acquiring via pool_req succeeds.
        code, body = http("POST", "/v1/acquire", {"config": pool_req, "mode": "exclusive"})
        expect_status(code, 200, body, "pool re-acquire via snapshot request config after release")
        leased_id = json.loads(body)["dev_id"]
        assert pread_exact(json.loads(body)["dev"], 0, 4096) == pat_p
    finally:
        for did in reversed(extra_leases):
            http("POST", "/v1/release", {"dev_id": did})
        if leased_id is not None:
            http("POST", "/v1/release", {"dev_id": leased_id})


def test_inflight_drain_and_concurrency(work, base_lower, dm_name, slow_dir):
    drain_dir = os.path.join(work, "drain")
    os.makedirs(drain_dir, exist_ok=True)
    slow_u0_data = os.path.join(slow_dir, "drain_u0.data")
    slow_u0_idx = os.path.join(drain_dir, "drain_u0.index")
    u1_data = os.path.join(drain_dir, "drain_u1.data")
    u1_idx = os.path.join(drain_dir, "drain_u1.index")
    active_cfg = os.path.join(drain_dir, "active.json")
    req_cfg = os.path.join(drain_dir, "req.json")
    ro_cfg = os.path.join(drain_dir, "ro_sealed.json")

    write_json(
        active_cfg,
        {
            "lowers": [{"file": base_lower}],
            "upper": {
                "data": slow_u0_data,
                "index": slow_u0_idx,
                "createIfMissing": True,
                "vsize": 1,
                "rwType": "sparse",
            },
        },
    )

    opened = []
    suspended = False
    try:
        code, body = http("POST", "/v1/add", {"config": active_cfg})
        expect_status(code, 200, body, "add drain rw device")
        info = json.loads(body)
        dev_id = info["dev_id"]
        dev_path = info["dev"]
        opened.append(dev_id)

        pat_init = b"I" * 4096
        pat_inflight = b"W" * 4096
        pat_after = b"N" * 4096
        zero_4k = b"\x00" * 4096

        # Pre-allocate block 0 on slow_dir and commit its ext4 metadata so the
        # O_DIRECT overwrite below performs pure data I/O while dm is suspended.
        pwrite_direct(dev_path, 0, pat_init)
        sfd = os.open(slow_u0_data, os.O_RDONLY)
        try:
            os.fsync(sfd)
        finally:
            os.close(sfd)
        assert pread_direct(dev_path, 0, 4096) == pat_init

        write_json(
            req_cfg,
            {
                "lowers": [{"file": base_lower}, {"file": slow_u0_data}],
                "upper": {
                    "data": u1_data,
                    "index": u1_idx,
                    "createIfMissing": True,
                    "rwType": "sparse",
                },
            },
        )

        writer_err = []
        snap_res = []

        def run_writer():
            try:
                pwrite_direct(dev_path, 0, pat_inflight)
            except Exception as exc:  # noqa: BLE001
                writer_err.append(exc)

        def run_snapshot():
            try:
                snap_res.append(
                    http("POST", "/v1/snapshot", {"dev_id": dev_id, "config": req_cfg}, timeout=30)
                )
            except Exception as exc:  # noqa: BLE001
                snap_res.append((-1, str(exc)))

        subprocess.run(["dmsetup", "suspend", "--nolockfs", dm_name], check=True)
        suspended = True

        writer_t = threading.Thread(target=run_writer, daemon=True)
        writer_t.start()
        assert wait_ublk_write_inflight(dev_id, timeout=5.0), "write never entered ublk queue"
        # Give io_worker time to submit the O_DIRECT libaio write into the suspended dm device.
        time.sleep(0.2)
        assert writer_t.is_alive(), "expected in-flight write to stay blocked while dm is suspended"

        snap_t = threading.Thread(target=run_snapshot, daemon=True)
        snap_t.start()

        deadline = time.monotonic() + 5.0
        while time.monotonic() < deadline and dev_state(dev_id) != "snapshotting":
            time.sleep(0.02)
        assert dev_state(dev_id) == "snapshotting", "device did not enter snapshotting state"

        # Snapshot must remain blocked while the in-flight write has not completed,
        # and create_snapshot() must NOT have entered yet (otherwise it would have
        # already created u1_data/u1_idx and active.json.snapshot on the unsuspended work fs).
        time.sleep(0.3)
        assert snap_t.is_alive(), "snapshot returned before in-flight write drained"
        assert writer_t.is_alive(), "in-flight write completed unexpectedly while suspended"
        assert not os.path.exists(u1_data), "create_snapshot entered before in-flight write drained (u1_data created)"
        assert not os.path.exists(u1_idx), "create_snapshot entered before in-flight write drained (u1_idx created)"
        assert not os.path.exists(active_cfg + ".snapshot"), "create_snapshot wrote journal before drain"

        # Concurrent control operations on the snapshotting device must fail with 409.
        code, body = http("POST", "/v1/resize", {"dev_id": dev_id, "size_gb": 2})
        expect_status(code, 409, body, "concurrent resize during snapshot")
        code, body = http("POST", "/v1/del", {"dev_id": dev_id})
        expect_status(code, 409, body, "concurrent del during snapshot")
        code, body = http("POST", "/v1/snapshot", {"dev_id": dev_id, "config": req_cfg})
        expect_status(code, 409, body, "concurrent snapshot during snapshot")
        assert snap_t.is_alive(), "snapshot exited early before dm resume"
        assert not os.path.exists(u1_data), "create_snapshot started before dm resume"
        assert not os.path.exists(active_cfg + ".snapshot"), "journal written before dm resume"

        # Release the paused write; snapshot must drain it, seal it, and return 200.
        subprocess.run(["dmsetup", "resume", dm_name], check=True)
        suspended = False

        writer_t.join(timeout=15)
        snap_t.join(timeout=15)
        assert not writer_t.is_alive(), "in-flight writer hung after dm resume"
        assert not writer_err, f"in-flight write failed: {writer_err}"
        assert not snap_t.is_alive(), "snapshot hung after dm resume"
        assert snap_res, "missing snapshot result"
        expect_status(snap_res[0][0], 200, snap_res[0][1], "drained snapshot")
        assert os.path.exists(u1_data), "new upper missing after drained snapshot"

        # Post-snapshot write must land only in the new upper, never in the sealed layer.
        pwrite_direct(dev_path, 4096, pat_after)
        assert pread_direct(dev_path, 0, 4096) == pat_inflight
        assert pread_direct(dev_path, 4096, 4096) == pat_after

        # Stale RW config pointing at the in-place sealed sparse lower must be blocked
        # (409 via lower LOCK_SH while live, and refused without truncating even after del).
        sealed_size = os.path.getsize(slow_u0_data)
        stale_cfg = os.path.join(drain_dir, "stale_sparse.json")
        write_json(
            stale_cfg,
            {
                "lowers": [{"file": base_lower}],
                "upper": {"data": slow_u0_data, "index": slow_u0_idx},
            },
        )
        code, body = http("POST", "/v1/add", {"config": stale_cfg})
        expect_status(code, 409, body, "stale RW add of active sealed sparse lower")
        assert os.path.getsize(slow_u0_data) == sealed_size, "sealed sparse lower was truncated"

        write_json(ro_cfg, {"lowers": [{"file": base_lower}, {"file": slow_u0_data}]})
        code, body = http("POST", "/v1/add", {"config": ro_cfg})
        expect_status(code, 200, body, "add sealed drain ro")
        ro_info = json.loads(body)
        opened.append(ro_info["dev_id"])
        assert pread_direct(ro_info["dev"], 0, 4096) == pat_inflight, "sealed layer missed drained write"
        assert pread_direct(ro_info["dev"], 4096, 4096) == zero_4k, "sealed layer leaked post-snapshot write"

        # Tear down active RW + RO devices and verify stale RW open still cannot truncate
        # the sealed sparse layer, and RO readback remains intact.
        for did in reversed(opened):
            code, body = http("POST", "/v1/del", {"dev_id": did})
            expect_status(code, 200, body, "del drain device")
        opened.clear()

        code, body = http("POST", "/v1/add", {"config": stale_cfg})
        assert code != 200, f"expected stale RW open of sealed sparse layer to fail: {body}"
        assert os.path.getsize(slow_u0_data) == sealed_size, "sealed sparse lower truncated after del"

        code, body = http("POST", "/v1/add", {"config": ro_cfg})
        expect_status(code, 200, body, "re-add sealed drain ro after stale RW attempt")
        ro_info2 = json.loads(body)
        opened.append(ro_info2["dev_id"])
        assert pread_direct(ro_info2["dev"], 0, 4096) == pat_inflight
    finally:
        if suspended:
            subprocess.run(["dmsetup", "resume", dm_name], check=False)
        for did in reversed(opened):
            http("POST", "/v1/del", {"dev_id": did})


def main():
    global SOCK
    parser = argparse.ArgumentParser()
    parser.add_argument("socket")
    parser.add_argument("work_dir")
    parser.add_argument("base_lower")
    parser.add_argument("--dm-name", default="")
    parser.add_argument("--slow-dir", default="")
    args = parser.parse_args()

    SOCK = args.socket
    work = os.path.abspath(args.work_dir)
    base_lower = os.path.abspath(args.base_lower)
    slow_dir = os.path.abspath(args.slow_dir) if args.slow_dir else ""

    os.makedirs(work, exist_ok=True)
    snaps_dir = os.path.join(work, "snaps")
    os.makedirs(snaps_dir, exist_ok=True)

    active_cfg = os.path.join(work, "active.json")
    req_cfg = os.path.join(work, "req.json")
    u = lambda i, kind: os.path.join(work, f"upper{i}.{kind}")

    write_json(
        active_cfg,
        {
            "lowers": [{"file": base_lower}],
            "upper": {
                "data": u(0, "data"),
                "index": u(0, "index"),
                "createIfMissing": True,
                "vsize": 1,
            },
        },
    )

    opened_devs = []
    try:
        # Add exclusive RW device.
        code, body = http("POST", "/v1/add", {"config": active_cfg})
        expect_status(code, 200, body, "add rw")
        info = json.loads(body)
        dev_id = info["dev_id"]
        dev_path = info["dev"]
        opened_devs.append(dev_id)

        # 1. Empty upper layer snapshot (0 writes) with move to snaps/s0.lsmt.
        s0 = os.path.join(snaps_dir, "s0.lsmt")
        write_json(
            req_cfg,
            {
                "lowers": [{"file": base_lower}, {"file": s0}],
                "upper": {
                    "data": u(1, "data"),
                    "index": u(1, "index"),
                    "createIfMissing": True,
                },
            },
        )
        code, body = http("POST", "/v1/snapshot", {"dev_id": dev_id, "config": req_cfg})
        expect_status(code, 200, body, "snapshot 0 (empty upper)")
        assert os.path.isfile(s0), "sealed s0 missing"

        # 2. Write pattern A at offset 0 and take snapshot 1 (move to snaps/s1.lsmt).
        pat_a = b"A" * 4096
        pat_b = b"B" * 4096
        pat_c = b"C" * 4096
        zero_4k = b"\x00" * 4096
        pwrite_sync(dev_path, 0, pat_a)

        s1 = os.path.join(snaps_dir, "s1.lsmt")
        write_json(
            req_cfg,
            {
                "lowers": [{"file": base_lower}, {"file": s0}, {"file": s1}],
                "upper": {
                    "data": u(2, "data"),
                    "index": u(2, "index"),
                    "createIfMissing": True,
                },
            },
        )
        code, body = http("POST", "/v1/snapshot", {"dev_id": dev_id, "config": req_cfg})
        expect_status(code, 200, body, "snapshot 1 (move)")
        assert os.path.isfile(s1), "sealed s1 missing"

        # 3. Overwrite offset 0 with B, write C at 64 KiB, take in-place snapshot 2.
        pwrite_sync(dev_path, 0, pat_b)
        pwrite_sync(dev_path, 65536, pat_c)

        write_json(
            req_cfg,
            {
                "lowers": [
                    {"file": base_lower},
                    {"file": s0},
                    {"file": s1},
                    {"file": u(2, "data")},
                ],
                "upper": {
                    "data": u(3, "data"),
                    "index": u(3, "index"),
                    "createIfMissing": True,
                },
            },
        )
        code, body = http("POST", "/v1/snapshot", {"dev_id": dev_id, "config": req_cfg})
        expect_status(code, 200, body, "snapshot 2 (in-place)")

        assert pread_exact(dev_path, 0, 4096) == pat_b
        assert pread_exact(dev_path, 65536, 4096) == pat_c

        # 4. Error handling: 404 unknown dev_id, 400 malformed / missing / alias / EXDEV, 409 EEXIST.
        code, body = http("POST", "/v1/snapshot", {"dev_id": 9999, "config": req_cfg})
        expect_status(code, 404, body, "unknown dev_id")

        code, body = http("POST", "/v1/snapshot", {"dev_id": dev_id})
        expect_status(code, 400, body, "missing config field")

        code, body = http(
            "POST", "/v1/snapshot", {"dev_id": dev_id, "config": os.path.join(work, "nope.json")}
        )
        expect_status(code, 400, body, "nonexistent config")

        # Non-regular FIFO config must fail fast with 400 and never block the daemon.
        fifo_cfg = os.path.join(work, "block.fifo")
        if os.path.exists(fifo_cfg):
            os.unlink(fifo_cfg)
        os.mkfifo(fifo_cfg)
        code, body = http("POST", "/v1/snapshot", {"dev_id": dev_id, "config": fifo_cfg}, timeout=5)
        expect_status(code, 400, body, "fifo snapshot config")
        code, body = http("POST", "/v1/add", {"config": fifo_cfg}, timeout=5)
        expect_status(code, 400, body, "fifo add config")
        code, body = http("POST", "/v1/acquire", {"config": fifo_cfg, "mode": "exclusive"}, timeout=5)
        expect_status(code, 400, body, "fifo acquire config")
        fifo_lower_cfg = os.path.join(work, "fifo_lower.json")
        write_json(fifo_lower_cfg, {"lowers": [{"file": fifo_cfg}]})
        code, body = http("POST", "/v1/add", {"config": fifo_lower_cfg}, timeout=5)
        expect_status(code, 400, body, "fifo lower.file add")

        # Alias new upper onto existing lower -> 400.
        write_json(
            req_cfg,
            {
                "lowers": [
                    {"file": base_lower},
                    {"file": s0},
                    {"file": s1},
                    {"file": u(2, "data")},
                    {"file": u(3, "data")},
                ],
                "upper": {
                    "data": s1,
                    "index": u(4, "index"),
                    "createIfMissing": True,
                },
            },
        )
        code, body = http("POST", "/v1/snapshot", {"dev_id": dev_id, "config": req_cfg})
        expect_status(code, 400, body, "upper aliases lower")

        # Cross-filesystem move target (EXDEV) -> 400.
        if slow_dir:
            cross_target = os.path.join(slow_dir, "cross_fs_move.lsmt")
            write_json(
                req_cfg,
                {
                    "lowers": [
                        {"file": base_lower},
                        {"file": s0},
                        {"file": s1},
                        {"file": u(2, "data")},
                        {"file": cross_target},
                    ],
                    "upper": {
                        "data": u(4, "data"),
                        "index": u(4, "index"),
                        "createIfMissing": True,
                    },
                },
            )
            code, body = http("POST", "/v1/snapshot", {"dev_id": dev_id, "config": req_cfg})
            expect_status(code, 400, body, "cross-filesystem move target (EXDEV)")

        # Existing move target -> 409.
        existing = os.path.join(snaps_dir, "occupied.lsmt")
        with open(existing, "wb") as f:
            f.write(b"occupied")
        write_json(
            req_cfg,
            {
                "lowers": [
                    {"file": base_lower},
                    {"file": s0},
                    {"file": s1},
                    {"file": u(2, "data")},
                    {"file": existing},
                ],
                "upper": {
                    "data": u(4, "data"),
                    "index": u(4, "index"),
                    "createIfMissing": True,
                },
            },
        )
        code, body = http("POST", "/v1/snapshot", {"dev_id": dev_id, "config": req_cfg})
        expect_status(code, 409, body, "existing move target")

        # Live device remains intact and writable after failed snapshot attempts.
        pat_d = b"D" * 4096
        pwrite_sync(dev_path, 131072, pat_d)
        assert pread_exact(dev_path, 0, 4096) == pat_b
        assert pread_exact(dev_path, 131072, 4096) == pat_d

        # 5. Historical point-in-time readback via RO devices (+ verify RO rejects snapshot 400).
        ro0_cfg = os.path.join(work, "ro0.json")
        write_json(ro0_cfg, {"lowers": [{"file": base_lower}, {"file": s0}]})
        code, body = http("POST", "/v1/add", {"config": ro0_cfg})
        expect_status(code, 200, body, "add ro0")
        ro0 = json.loads(body)
        opened_devs.append(ro0["dev_id"])
        assert pread_exact(ro0["dev"], 0, 4096) == zero_4k

        code, body = http("POST", "/v1/snapshot", {"dev_id": ro0["dev_id"], "config": req_cfg})
        expect_status(code, 400, body, "snapshot on read-only device")

        ro1_cfg = os.path.join(work, "ro1.json")
        write_json(ro1_cfg, {"lowers": [{"file": base_lower}, {"file": s0}, {"file": s1}]})
        code, body = http("POST", "/v1/add", {"config": ro1_cfg})
        expect_status(code, 200, body, "add ro1")
        ro1 = json.loads(body)
        opened_devs.append(ro1["dev_id"])
        assert pread_exact(ro1["dev"], 0, 4096) == pat_a
        assert pread_exact(ro1["dev"], 65536, 4096) == zero_4k
    finally:
        for did in reversed(opened_devs):
            http("POST", "/v1/del", {"dev_id": did})

    # 6. Warm-pool exclusive write lock & live snapshot on pooled device.
    test_warm_pool_rw_lock(work, base_lower)

    # 7. Deterministic in-flight write drain & concurrent 409 verification.
    if args.dm_name and slow_dir:
        test_inflight_drain_and_concurrency(work, base_lower, args.dm_name, slow_dir)

    code, body = http("GET", "/v1/list")
    expect_status(code, 200, body, "final list")
    devs = json.loads(body).get("devices", [])
    assert not devs, f"leftover devices after cleanup: {devs}"
    print("OK: ublk live incremental snapshot E2E passed")


if __name__ == "__main__":
    main()
