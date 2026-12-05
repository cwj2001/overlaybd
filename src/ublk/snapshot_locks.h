/*
   Copyright The Overlaybd Authors

   Licensed under the Apache License, Version 2.0 (the "License");
   you may not use this file except in compliance with the License.
   You may obtain a copy of the License at

       http://www.apache.org/licenses/LICENSE-2.0

   Unless required by applicable law or agreed to in writing, software
   distributed under the License is distributed on an "AS IS" BASIS,
   WITHOUT WARRANTIES OR CONDITIONS OF ANY KIND, either express or implied.
   See the License for the specific language governing permissions and
   limitations under the License.
*/
#pragma once

#include <algorithm>
#include <cerrno>
#include <cstring>
#include <fcntl.h>
#include <string>
#include <unistd.h>
#include <utility>
#include <vector>

#ifndef F_OFD_GETLK
#define F_OFD_GETLK 36
#define F_OFD_SETLK 37
#define F_OFD_SETLKW 38
#endif

// Linux Open File Description (OFD) whole-file lock helper. Unlike flock(2),
// whole-file [0, EOF] F_WRLCK -> F_RDLCK conversion via F_OFD_SETLK is atomic
// in Linux VFS (the existing F_WRLCK stays intact on failure and no racing
// writer can slip in), while preserving per-open-file-description exclusion
// both within one process and across processes.
inline int ublk_ofd_lock(int fd, short lock_type) {
    struct flock fl;
    std::memset(&fl, 0, sizeof(fl));
    fl.l_type = lock_type; // F_RDLCK or F_WRLCK
    fl.l_whence = SEEK_SET;
    fl.l_start = 0;
    fl.l_len = 0;
    fl.l_pid = 0;
    int r;
    do {
        r = ::fcntl(fd, F_OFD_SETLK, &fl);
    } while (r != 0 && errno == EINTR);
    return r;
}

// RAII movable bundle of OFD-locked fds guarding image configs, lower layers
// (F_RDLCK), and writable upper layers (F_WRLCK). Each entry records the
// real lock mode currently held on its fd so a failed F_WRLCK -> F_RDLCK
// downgrade is never misaccounted as F_RDLCK.
struct UblkLockGroup {
    struct Entry {
        std::string key;
        int fd = -1;
        short mode = 0; // F_RDLCK or F_WRLCK
    };
    std::vector<Entry> entries;

    UblkLockGroup() = default;
    ~UblkLockGroup() {
        reset();
    }
    UblkLockGroup(const UblkLockGroup &) = delete;
    UblkLockGroup &operator=(const UblkLockGroup &) = delete;
    UblkLockGroup(UblkLockGroup &&o) noexcept : entries(std::move(o.entries)) {
    }
    UblkLockGroup &operator=(UblkLockGroup &&o) noexcept {
        if (this != &o) {
            reset();
            entries = std::move(o.entries);
        }
        return *this;
    }

    bool contains(const std::string &key) const {
        for (const auto &e : entries) {
            if (e.key == key)
                return true;
        }
        return false;
    }

    void add(std::string key, int fd, short mode) {
        if (fd < 0)
            return;
        if (contains(key)) {
            ::close(fd);
            return;
        }
        entries.push_back({std::move(key), fd, mode});
    }

    void absorb(UblkLockGroup &&other) {
        for (auto &e : other.entries)
            add(std::move(e.key), e.fd, e.mode);
        other.entries.clear();
    }

    void reset() {
        for (auto &e : entries) {
            if (e.fd >= 0)
                ::close(e.fd);
        }
        entries.clear();
    }
};

struct UblkPrevalidatedUndo {
    bool enforced = false;
    bool has_pending = false;
    bool has_undo = false;
    bool has_pair = false;
    uint64_t pending_dev = 0;
    uint64_t pending_ino = 0;
    uint64_t undo_dev = 0;
    uint64_t undo_ino = 0;
    std::string recorded;
    std::string move_to;
    bool has_id = false;
    uint64_t file_dev = 0;
    uint64_t file_ino = 0;
};

struct UblkRwLock {
    UblkLockGroup config_lock;        // F_RDLCK (RO) or F_WRLCK (RW) on config_locks/<cfg-key> and layer_locks {path_*,dentry_*} for active config/journals
    UblkLockGroup config_inode_lock;  // F_RDLCK (RO) or F_WRLCK (RW) on initial config inode (retired when ImageFile takes over on snapshot commit)
    UblkLockGroup legacy_config_lock; // legacy flock(LOCK_EX) on <cache_base>/<cfg-key>/inst0/.lock (mixed-version compat)
    UblkLockGroup lower_lock;         // F_RDLCK on host layer_locks/{path_*,dentry_*,ino_*}/.lock
    UblkLockGroup upper_lock;         // F_WRLCK on host layer_locks/{path_*,dentry_*,ino_*}/.lock
    UblkPrevalidatedUndo prevalidated_undo;

    void reset() {
        upper_lock.reset();
        lower_lock.reset();
        legacy_config_lock.reset();
        config_inode_lock.reset();
        config_lock.reset();
        prevalidated_undo = {};
    }
};

// Pre-reserved buffers populated BEFORE snapshot commit so post-commit lock
// handover cannot throw std::bad_alloc.
struct UblkHandoverScratch {
    UblkLockGroup merged_upper;
    std::vector<int> retire_fds;
};

using UblkLockFn = int (*)(int fd, short lock_type);

inline bool ublk_lock_key_in_list(const std::vector<std::string> &keys,
                                  const std::string &k) noexcept {
    return std::find(keys.begin(), keys.end(), k) != keys.end();
}

// Pre-reserve all destination vectors before commit so post-commit handover
// performs zero heap allocations.
inline void ublk_prepare_handover_scratch(UblkRwLock &rw,
                                          const UblkLockGroup &pending_upper,
                                          const UblkLockGroup &pending_lower,
                                          UblkHandoverScratch &scratch) {
    const size_t total = rw.upper_lock.entries.size() +
                         pending_upper.entries.size() +
                         pending_lower.entries.size();
    scratch.merged_upper.reset();
    scratch.merged_upper.entries.reserve(total);
    scratch.retire_fds.clear();
    scratch.retire_fds.reserve(total);
    rw.lower_lock.entries.reserve(rw.lower_lock.entries.size() + total);
}

// Retry any F_WRLCK -> F_RDLCK downgrades still pending in rw.lower_lock
// (e.g. on an idempotent retry after a transient ENOMEM during handover).
inline int ublk_retry_pending_lower_downgrades(UblkRwLock &rw,
                                               UblkLockFn lock_fn = nullptr) noexcept {
    UblkLockFn do_lock = lock_fn ? lock_fn : &ublk_ofd_lock;
    int first_errno = 0;
    for (auto &e : rw.lower_lock.entries) {
        if (e.fd < 0 || e.mode == F_RDLCK)
            continue;
        int r;
        do {
            r = do_lock(e.fd, F_RDLCK);
        } while (r != 0 && errno == EINTR);
        if (r == 0) {
            e.mode = F_RDLCK;
        } else if (first_errno == 0) {
            first_errno = (errno != 0) ? errno : EIO;
        }
    }
    if (first_errno != 0) {
        errno = first_errno;
        return -1;
    }
    return 0;
}

// Pure allocation-free post-commit lock handover: transfers pre-acquired FDs
// into rw using final_upper_keys/final_lower_keys computed BEFORE commit from
// open-fd fstat() and pre-reserved scratch buffers (zero post-commit path
// resolution, stat(), or heap allocations).
// Atomically downgrades all F_WRLCK entries in rw.lower_lock (promoted old
// upper + any move-destination F_WRLCK + any prior pending downgrade) to
// F_RDLCK via lock_fn (default: Linux F_OFD_SETLK).
// If any downgrade fails (e.g. ENOMEM), the existing F_WRLCK remains held in
// the kernel and in rw.lower_lock with mode == F_WRLCK (never closed and never
// misaccounted as F_RDLCK), and this function returns -1 with errno set so the
// caller does not return 200.
inline int ublk_handover_snapshot_locks(
    UblkRwLock &rw, const std::vector<std::string> &final_upper_keys,
    const std::vector<std::string> &final_lower_keys,
    UblkLockGroup &pending_upper, UblkLockGroup &pending_lower,
    UblkHandoverScratch &scratch,
    UblkLockFn lock_fn = nullptr) noexcept {
    UblkLockFn do_lock = lock_fn ? lock_fn : &ublk_ofd_lock;
    scratch.merged_upper.reset();
    scratch.retire_fds.clear();

    for (auto &e : rw.upper_lock.entries) {
        if (ublk_lock_key_in_list(final_upper_keys, e.key)) {
            scratch.merged_upper.add(std::move(e.key), e.fd, e.mode);
        } else if (ublk_lock_key_in_list(final_lower_keys, e.key)) {
            if (rw.lower_lock.contains(e.key)) {
                scratch.retire_fds.push_back(e.fd);
            } else {
                rw.lower_lock.add(std::move(e.key), e.fd, e.mode);
            }
        } else {
            scratch.retire_fds.push_back(e.fd);
        }
    }
    rw.upper_lock.entries.clear();

    for (auto &e : pending_upper.entries) {
        if (ublk_lock_key_in_list(final_upper_keys, e.key) &&
            !scratch.merged_upper.contains(e.key)) {
            scratch.merged_upper.add(std::move(e.key), e.fd, e.mode);
        } else {
            scratch.retire_fds.push_back(e.fd);
        }
    }
    pending_upper.entries.clear();

    rw.lower_lock.absorb(std::move(pending_lower));
    rw.upper_lock = std::move(scratch.merged_upper);
    for (int fd : scratch.retire_fds) {
        if (fd >= 0)
            ::close(fd);
    }
    scratch.retire_fds.clear();
    return ublk_retry_pending_lower_downgrades(rw, do_lock);
}

inline bool ublk_is_client_snapshot_errno(int err_no) {
    return err_no == EINVAL || err_no == ENOENT || err_no == EXDEV ||
           err_no == ENOTDIR || err_no == EISDIR || err_no == ELOOP ||
           err_no == ENAMETOOLONG || err_no == ENOTSUP || err_no == ENXIO;
}

// Map completed SnapshotRequest fields into UblkDevice::snapshot() return code
// and error message without touching any UblkDevice member.
inline int ublk_format_snapshot_result(int ret, int err_no,
                                       bool downgrade_failed,
                                       bool commit_phase,
                                       std::string &err) {
    if (ret == 0)
        return 0;
    if (downgrade_failed) {
        err = "snapshot committed, but failed to downgrade sealed lower lock to shared";
        if (err_no != 0) {
            err += ": ";
            err += ::strerror(err_no);
        }
        return -1;
    }
    if (!commit_phase && ublk_is_client_snapshot_errno(err_no)) {
        err = "invalid snapshot config: ";
        err += ::strerror(err_no);
        return -3;
    }
    if (err_no == EEXIST) {
        err = "snapshot path conflict: target already exists";
        return -4;
    }
    if (err_no == EBUSY) {
        err = "snapshot conflict or pending recovery; retry after recovery";
        return -4;
    }
    err = "image snapshot failed";
    if (err_no != 0) {
        err += ": ";
        err += ::strerror(err_no);
    }
    return -1;
}
