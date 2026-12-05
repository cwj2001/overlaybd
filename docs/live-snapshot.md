# Live Snapshot

[简体中文](live-snapshot_zh.md)

Overlaybd supports creating live snapshots without stopping the device. This feature allows you to capture the current state of a writable layer and stack a new writable layer on top.

## Device ID

To use the live snapshot feature, you need to specify a device ID when creating the overlaybd device. The device ID is appended to the config path with a semicolon separator:

```bash
echo -n dev_config=overlaybd//root/config.v1.json;123 > /sys/kernel/config/target/core/user_1/vol1/control
```

## Enable API Service

Add the following to your `overlaybd.json`:

```json
"serviceConfig": {
    "enable": true,
    "address": "http://127.0.0.1:9862"
}
```

## Create Snapshot

Send an HTTP POST request to the `/snapshot` endpoint:

```bash
curl -X POST "http://127.0.0.1:9862/snapshot?dev_id=123&config=/path/to/new_config.json"
```

The response will be in JSON format:

```json
{
    "success": true,
    "message": "Snapshot created successfully"
}
```

## Create Snapshot (overlaybd-ublkd)

For devices managed by `overlaybd-ublkd`, send a JSON `POST /v1/snapshot` request over the daemon's Unix domain socket:

```bash
curl --unix-socket /var/run/overlaybd-ublk/ublkd.sock \
  -X POST http://localhost/v1/snapshot \
  -d '{"dev_id": 0, "config": "/path/to/new_config.json"}'
```

`overlaybd-ublkd` returns `{"ok":true}` on HTTP `200`, or `{"ok":false,"error":"..."}` on error (`400` invalid config / read-only device, `404` unknown `dev_id`, `409` shared / busy / existing target conflict, `500` internal storage error).

`overlaybd-ublkd` pauses new CQE reaping while draining in-flight block I/O to zero on the device's queue thread before invoking the underlying `ImageFile::create_snapshot`. Only exclusive writable devices may be snapshotted. If a filesystem is mounted on top of `/dev/ublkbN`, the caller is still responsible for freezing and flushing the filesystem to obtain a filesystem-consistent point.

## New Config Format

The new config file should include the current upper layer as the last lower layer:

```json
{
    "lowers": [
        {
            "file": "/opt/overlaybd/layer0"
        },
        {
            "file": "/path/to/current_upper_data.lsmt"
        }
    ],
    "upper": {
        "index": "/path/to/new_upper_index.lsmt",
        "data": "/path/to/new_upper_data.lsmt"
    }
}
```

**Note**: The new upper layer must be fresh (empty), match the running device's virtual size and `rwType` family (`sparse` vs `append`/`hybrid`), and be distinct from all lower, old upper, and config/journal paths. Top-level attributes (`block4k`, `repoBlobUrl`, `download`, `resultFile`, `recordTracePath`) omitted in the request are inherited from the active config; changing `block4k` or `repoBlobUrl` is rejected.

`lowers` is the old list plus one entry (up to 255 lowers): the (N+1)-th lower is the old upper data file, sealed. Where that layer ends up is decided by its `file`: the current `upper.data` keeps it in place, while any other absolute path moves it there as part of the snapshot. A move requires the target to be absent and on the same file system as the data file; missing parent directories are created.

The first N entries must match the old lowers exactly. The old upper's `upper.index` is not referenced after the snapshot and can be deleted by the caller.

## Failure Semantics and Crash Recovery

Updating the config is the commit point. A failure before it returns -1, removes the transaction files and leaves the layers untouched, so the request can be retried right away — except when a move rollback fails or hits an ambiguous filesystem state (see below), in which case the transaction files are intentionally preserved. After the commit point, only in-memory layer swap remains (plus, on `overlaybd-ublkd`, an atomic exclusive-to-shared lock downgrade on the newly sealed lower). If that post-commit lock downgrade fails transiently, `overlaybd-ublkd` returns HTTP 500 while keeping the exclusive lock held; retrying the same idempotent request finishes the downgrade and returns HTTP 200. A request that describes the stack already committed returns success, and the caller's config file is left as is.

Two transaction files live next to the config: `.snapshot` holds the new config bytes, so its presence means the snapshot is uncommitted; `.snapshot.undo` exists only for a move and records three newline-separated lines (`<data_path>\n<move_to>\n<st_dev>:<st_ino>\n`; legacy two-line records without `<st_dev>:<st_ino>` are also accepted during recovery). If the snapshot is uncommitted, recovery checks the recorded identity and moves the sealed layer back to `<data_path>`, then cleans up both transaction files; if the snapshot is already committed, only a stale `.snapshot.undo` is removed. When recovery encounters an ambiguous state — for example both `<data_path>` and `<move_to>` exist, either path is a symlink, or the file at `<move_to>` does not match the recorded `<st_dev>:<st_ino>` — startup intentionally refuses to open the device and preserves `.snapshot` and `.snapshot.undo`. Operators must inspect the files and verify their inodes before resolving the conflict rather than deleting the transaction files blindly. Recovery covers process crashes only; a host power loss is out of scope.

A failed seal needs no rollback: it only appends, leaving an unreachable index and trailer at the end of the data file, and since the header is untouched the device still opens after a restart. Sparse writable layers are the exception: their mappings are rebuilt by scanning the data file, so the file is truncated to `virtual_size` when opened.

## Limitations

- Live snapshots require at least one read-only lower layer alongside the writable upper layer; upper-only writable devices (without `lowers`) are not supported and return `EINVAL` (HTTP 400 on `overlaybd-ublkd`).
- Snapshots are not supported with a warpfile upper layer (`upper.target`).
- On the TCMU `/snapshot` path with a hybrid or sparse upper, writes do not take the snapshot's write lock, so the caller must pause writes while a snapshot runs. On `overlaybd-ublkd` (`POST /v1/snapshot`), block I/O is drained automatically on the queue thread before restacking.
- Snapshots on one device are serialized; a running snapshot holds the device's write path.
