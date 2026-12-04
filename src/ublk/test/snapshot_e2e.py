#!/usr/bin/env python3
"""End-to-end live snapshot test for overlaybd-ublkd POST /v1/snapshot.

Exercises:
  1. Acquire an exclusive hybrid writable ublk device.
  2. Write pattern A, fsync, call POST /v1/snapshot (S1 -> sealed_1 + new upper_1).
  3. Overwrite a subset of A with pattern B and append pattern C, fsync,
     call POST /v1/snapshot (S2 -> sealed_2 + new upper_2).
  4. Verify live device reflects B/A/C and rejects invalid/unknown requests.
  5. Release device, verify sealed_1 and sealed_2 individually as read-only
     images through ublkd (S1 still has original A, S2 has B/A/C) and that
     overlaybd-commit --commit_sealed succeeds on each sealed delta layer.

Usage: snapshot_e2e.py <socket> <workdir> <overlaybd-create-bin> <overlaybd-commit-bin>
"""
import fcntl
import json
import mmap
import os
import socket
import subprocess
import sys
import threading
import time

SOCK = sys.argv[1]
WORK = sys.argv[2]
CREATE_BIN = sys.argv[3]
COMMIT_BIN = sys.argv[4]

BLK = 4096
BLKFLSBUF = 0x1261


def http(method, path, body=None, timeout=15):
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

    code, body = http("POST", "/v1/acquire", {"config": live_cfg, "mode": "exclusive"})
    must(code == 200, f"acquire live -> {code}: {body}")
    resp = json.loads(body)
    dev_id = resp["dev_id"]
    dev_path = resp["dev"]

    try:
        # Warm-pool mutual exclusion: a second exclusive acquire of the same
        # writable config must be rejected with 409 while held.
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

        # Overwrite blocks 0..7 with B and write blocks 16..23 with C in u1, then S2
        # while a background O_DIRECT reader continuously exercises real uncached
        # block I/O through ublkd's queue_loop (bypassing Linux page cache).
        pwrite_sync(dev_path, 0, pat_b)
        pwrite_sync(dev_path, 16 * BLK, pat_c)

        reader_stop = threading.Event()
        reader_ready = threading.Event()
        reader_errors = []
        reader_count = [0]

        def bg_reader():
            try:
                buf = mmap.mmap(-1, BLK)
                fd = os.open(dev_path, os.O_RDONLY | os.O_DIRECT)
                f = os.fdopen(fd, "rb", buffering=0)
                try:
                    blk_idx = 0
                    while not reader_stop.is_set():
                        # Rotate across blocks 8..15 (unchanged A tail) with O_DIRECT.
                        off = (8 + (blk_idx % 8)) * BLK
                        f.seek(off)
                        n = f.readinto(buf)
                        if n != BLK or buf[:BLK] != pat_a[off : off + BLK]:
                            reader_errors.append(f"unexpected O_DIRECT data at off={off} n={n}")
                            return
                        blk_idx += 1
                        reader_count[0] = blk_idx
                        if blk_idx >= 10:
                            reader_ready.set()
                finally:
                    f.close()
                    buf.close()
            except Exception as exc:  # noqa: BLE001
                reader_errors.append(str(exc))
                reader_ready.set()

        reader = threading.Thread(target=bg_reader, daemon=True)
        reader.start()
        try:
            must(reader_ready.wait(timeout=5), "O_DIRECT background reader did not start in time")
            must(not reader_errors, f"concurrent O_DIRECT reader failed before S2: {reader_errors}")
            reads_before = reader_count[0]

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

            # Confirm O_DIRECT reads continue advancing cleanly after restack.
            deadline = time.monotonic() + 5.0
            while reader_count[0] < reads_before + 10 and time.monotonic() < deadline:
                time.sleep(0.01)
            must(reader_count[0] >= reads_before + 10,
                 f"O_DIRECT reads stalled after S2 ({reads_before} -> {reader_count[0]})")
        finally:
            reader_stop.set()
            reader.join(timeout=5)
            must(not reader.is_alive(), "concurrent O_DIRECT reader did not exit cleanly")
        must(not reader_errors, f"concurrent O_DIRECT reader failed: {reader_errors}")

        # Idempotent retry of already-committed S2 request must succeed cleanly.
        code, body = http("POST", "/v1/snapshot", {"dev_id": dev_id, "config": s2_req_cfg})
        must(code == 200, f"idempotent snapshot S2 -> {code}: {body}")

        # Snapshot move target already existing must map EEXIST to HTTP 409 Conflict.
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

        # Verify live device sees B (0..7), A tail (8..15), C (16..23).
        got_live = pread_direct(dev_path, 0, 24 * BLK)
        must(got_live == pat_b + pat_a[8 * BLK :] + pat_c, "live device mismatch after S2")

        # Negative checks on control API.
        code, body = http("POST", "/v1/snapshot", {"dev_id": 999999, "config": s2_req_cfg})
        must(code == 404, f"unknown dev_id expected 404, got {code}: {body}")
        code, body = http("POST", "/v1/snapshot", {"dev_id": dev_id, "config": ""})
        must(code == 400, f"empty config expected 400, got {code}: {body}")
    finally:
        code, body = http("POST", "/v1/release", {"dev_id": dev_id})
        must(code == 200, f"release live -> {code}: {body}")

    # Reopen the updated live_cfg directly to verify on-disk config persistence.
    code, body = http("POST", "/v1/acquire", {"config": live_cfg, "mode": "exclusive"})
    must(code == 200, f"re-acquire updated live_cfg -> {code}: {body}")
    re_id = json.loads(body)["dev_id"]
    re_dev = json.loads(body)["dev"]
    try:
        got_reopen = pread_direct(re_dev, 0, 24 * BLK)
        must(got_reopen == pat_b + pat_a[8 * BLK :] + pat_c, "reopened live_cfg mismatch")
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
    # and reject /v1/snapshot on read-only device with 400.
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

    # Mount S2 (read-only): stacked [base, z1, z2] must contain B/A/C.
    ro_s2_cfg = os.path.join(WORK, "ro_s2.json")
    write_json(ro_s2_cfg, {"lowers": [{"file": base_data}, {"file": z1}, {"file": z2}]})
    code, body = http("POST", "/v1/acquire", {"config": ro_s2_cfg, "mode": "exclusive"})
    must(code == 200, f"acquire ro_s2 -> {code}: {body}")
    ro_id = json.loads(body)["dev_id"]
    ro_dev = json.loads(body)["dev"]
    try:
        got_s2 = pread_direct(ro_dev, 0, 24 * BLK)
        must(got_s2 == pat_b + pat_a[8 * BLK :] + pat_c, "S2 stacked data mismatch")
    finally:
        code, body = http("POST", "/v1/release", {"dev_id": ro_id})
        must(code == 200, f"release ro_s2 -> {code}: {body}")

    print(f"OK: live snapshot S1 ({os.path.getsize(z1)} B) + S2 delta ({os.path.getsize(z2)} B)")


if __name__ == "__main__":
    main()
