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

#include "snapshot_locks.h"

#include <atomic>
#include <cstdint>
#include <string>
#include <thread>
#include <vector>

// pidfiles (<dev_id>.pid, created by libublksrv) live here; `del` and `list`
// discover overlaybd-ublk daemons through this directory only.
// Host-level image config and layer OFD locks live under OVERLAYBD_UBLK_LOCK_DIR
// so all CLI and daemon processes coordinate regardless of --cache-dir.
#define OVERLAYBD_UBLK_RUN_DIR "/var/run/overlaybd-ublk"
#define OVERLAYBD_UBLK_LOCK_DIR OVERLAYBD_UBLK_RUN_DIR "/locks"
#define UBLK_CONTROL_DEV "/dev/ublk-control"

struct UblkDeviceOpts {
    std::string image_config_path;   // overlaybd image config (config.v1.json)
    std::string service_config_path; // global service config, empty = default
    // per-device log file; empty = shared log from the global service config.
    // With one process per device, daemons sharing one log file interleave
    // indistinguishable lines and race on rotation, so a dedicated path per
    // device is recommended when running multiple devices.
    std::string log_path;
    // base directory for this device's cache; empty = /opt/overlaybd/ublk_cache.
    // Cache isolation is always on: caches live in <base>/<image-key>/<instance>/
    // (key = hash of the image config's realpath) guarded by an exclusive
    // flock, because the file cache's locking is in-process only.
    std::string cache_dir;
    // explicit cache instance name; empty = auto slot (inst0, inst1, ...).
    // Lets callers with a stable identity (e.g. a future snapshotter) pin
    // an instance; only meaningful for read-only images.
    std::string instance_id;
    int dev_id = -1;                 // -1: let the kernel allocate
    int queue_depth = 128;
};

// Check /dev/ublk-control and report a clear error if unusable.
// Returns 0 on success, -1 (with message on stderr) otherwise.
int ublk_check_control_dev();

// Run one overlaybd-ublk device until SIGTERM/SIGINT (process == device).
// On readiness the block device path ("/dev/ublkbN\n") is
// written to ready_fd (the add command's sync-ready contract); ready_fd
// is closed afterwards unless it is stdout/stderr. Returns the process
// exit code.
int run_ublk_device(const UblkDeviceOpts &opts, int ready_fd);

// Daemon-side cache setup. All devices of a daemon share
// one cache tree <base>/daemon/{registry_cache,gzip_cache}: creates it,
// takes an exclusive flock on <base>/daemon/.lock (a second daemon on the
// same base is refused), and writes a service config copy patched to that
// tree (the cacheDir of the original service config is deliberately
// ignored -- single-valued rule, and the default keeps clear of tcmu's
// /opt/overlaybd/registry_cache). Returns 0 and the lock fd (held for the
// daemon's lifetime) or -1 with a message on stderr.
int ublk_daemon_setup_cache(const std::string &cache_base,
                            const std::string &service_config_path,
                            std::string &patched_config, int &lock_fd);

struct stat;

// Safely read a config file without blocking on FIFOs or exhausting memory on
// special files: opens O_RDONLY | O_NONBLOCK | O_CLOEXEC, checks S_ISREG and
// size <= 8 MiB, and reads full bytes into out.
// Returns 0 = ok, -3 = invalid/unreadable client config, -1 = I/O error.
int ublk_read_regular_config_file(const std::string &path, std::string &out,
                                  std::string &err, struct stat *st_out = nullptr);

// Host-level cross-process/in-process OFD locks shared across all daemons and
// CLI processes regardless of --cache-dir: locks the canonical config path,
// journal directory entries (path_* + parent-dir dentry_*), and opened config
// inode BEFORE reading authoritative JSON bytes (F_RDLCK for RO; F_WRLCK +
// legacy inst0 flock BEFORE authoritative re-read for RW), then acquires
// F_RDLCK on local lowers (including lower.dir candidates), F_WRLCK on
// writable upper paths/inodes and any pending .snapshot.undo recovery targets
// (recording the exact prevalidated undo plan), and fast-fail probes
// resultFile against active locks (live resultFile locks are acquired inside
// set_result_file() across create+write).
// Returns 0 = ok, -2 = already locked, -3 = invalid config file, -1 = error.
int ublk_acquire_rw_image_lock(const std::string &cache_base,
                               const std::string &image_config_path,
                               UblkRwLock &lock_out,
                               std::string *image_json_out = nullptr,
                               std::string *resolved_path_out = nullptr,
                               bool take_legacy_inst0_flock = true,
                               bool path_already_resolved = false);
// Retire recovery-only path_*/dentry_* keys and any pre-recovery upper ino_*
// keys not among the exact opened upper fds recorded in opened_upper_ino_keys
// (zero post-open stat() calls).
// Returns 0 = ok, -1 = error.
int ublk_finalize_rw_image_lock(const std::string &image_json,
                                UblkRwLock &lock_in_out,
                                const std::vector<std::string> &opened_upper_ino_keys);
// Acquire a host-level F_RDLCK on a local lower inode (used by ImageFile and
// SwitchFile on exact open fds). Returns an owned fd (>= 0) on success, or -1
// with errno == EBUSY on lock conflict.
int ublk_lock_local_inode_ro(uint64_t dev, uint64_t ino);
// Acquire a host-level F_WRLCK on a local inode (used by set_result_file and
// snapshot journal/config commits on exact open fds). Returns owned fd or -1.
int ublk_lock_local_inode_rw(uint64_t dev, uint64_t ino);
// Acquire host-level F_WRLCK locks on BOTH layer_locks/path_* (canonical path)
// and layer_locks/dentry_* (parent-dir (dev, ino) + basename) in deterministic
// sorted order (used by set_result_file before openat(O_CREAT) so neither
// uncreated parent dirs nor bind-mount aliases can bypass locking).
// Returns 0 with owned fds populated, or -1 with errno == EBUSY on conflict.
int ublk_lock_local_path_rw(const std::string &canon_path, uint64_t dir_dev,
                            uint64_t dir_ino, const std::string &base,
                            int &path_fd_out, int &dentry_fd_out);
// Lock the exact open upper fd inodes (F_WRLCK) into rw.upper_lock BEFORE
// LSMT::open_file_rw() / open_warpfile_rw() can probe or truncate them, and
// append their ino_* keys to opened_keys_out if provided.
// Returns 0 on success, or -1 with errno == EBUSY on lock conflict.
int ublk_lock_open_upper_inodes(UblkRwLock &rw, const struct stat &data_st,
                                const struct stat &idx_st,
                                std::vector<std::string> *opened_keys_out = nullptr);

// Kernel-view device access for del/list:
// STOP/DEL are per-dev_id control commands that any root process may send
// through /dev/ublk-control -- no owner process needed. Ops therefore work
// on orphans (owner killed -9) and never rely on pidfiles. Commands are
// sent ioctl-encoded first with a legacy-opcode retry (old backport
// kernels may predate UBLK_F_CMD_IOCTL_ENCODE).
struct UblkKernelDevInfo {
    int dev_id = -1;
    int owner_pid = -1;    // the serving process as the KERNEL sees it
    uint16_t state = 0;    // UBLK_S_DEV_DEAD/LIVE/...
    uint64_t flags = 0;
};
int ublk_kernel_get_dev_info(int dev_id, UblkKernelDevInfo &info); // -ENODEV: gone
int ublk_kernel_stop_dev(int dev_id);
int ublk_kernel_del_dev(int dev_id);

class ImageService;
class ImageFile;
class ImageFileTarget;

// Build the dispatch target wrapping an ImageFile: the adapter type
// lives in ublk_device.cpp, so hot-swap callers need this factory. Caller
// owns the result and hands it to UblkDevice::swap_image().
ImageFileTarget *ublk_make_image_target(ImageFile *file);
struct ublksrv_ctrl_dev;
struct ublksrv_dev;
namespace photon {
class semaphore;
}

// One ublk device: image open, ctrl dev lifecycle, queue event-loop thread.
// Two construction paths:
//  - CLI (default ctor + run()): owns its ImageService, with the mandatory
//    per-image cache isolation (image key + instance slots);
//  - daemon (inject a shared ImageService + start/wait/stop): cache patching
//    and instance slots are skipped -- all devices of the daemon share one
//    cache directory, whose concurrency is covered by in-process locks.
class UblkDevice {
public:
    UblkDevice() = default;
    explicit UblkDevice(ImageService *shared_service)
        : imgservice_(shared_service), owns_service_(false) {
    }
    ~UblkDevice();

    UblkDevice(const UblkDevice &) = delete;
    UblkDevice &operator=(const UblkDevice &) = delete;

    // CLI blocking path: init_service + start + readiness + wait + teardown.
    int run(const UblkDeviceOpts &opts, int ready_fd);

    // Daemon path. start() brings the device up (0 = ready, dev_id() valid;
    // -2 = image or layer already locked by another device/process;
    // -3 = invalid config file; -1 = error);
    // a partial device is cleaned up internally on failure (no leftovers in
    // the kernel). wait() blocks until the queue exits and releases the
    // queue/dev resources; teardown() deletes the ublk device and the image.
    int start(const UblkDeviceOpts &opts, bool path_already_resolved = false);
    void wait();
    void stop(); // request stop; safe from a photon signal coroutine
    void teardown();

    // Online grow: image layer (ImageFile::resize, optionally ext4)
    // + kernel layer (UBLK_U_CMD_UPDATE_SIZE). Writable images only; the
    // kernel must support UBLK_F_UPDATE_SIZE (mainline >= 6.11).
    // Returns 0 = ok; -1 = internal error; -2 = kernel lacks the feature;
    // -3 = invalid request (read-only device / shrink); -4 = busy (snapshot
    // in progress). err says why.
    int resize(uint64_t new_size_bytes, bool resize_fs, std::string &err);

    // Live snapshot (restack): seals the active writable upper layer into a
    // read-only lower and opens a fresh upper according to new_config_path.
    // Executed on the queue thread while inflight == 0 (with new CQE reaping
    // paused during drain), so no concurrent I/O can race hybrid/sparse writes
    // or LSMT restack.
    // Returns 0 = ok; -1 = internal error; -3 = invalid request (read-only
    // device / invalid config); -4 = busy/conflict (in-flight I/O drain timed
    // out, upper already locked, or previous snapshot record unresolved).
    int snapshot(const std::string &new_config_path, std::string &err);
    bool snapshot_in_progress() const {
        return snapshot_active_.load(std::memory_order_acquire);
    }

    // Attach/detach tenant RW lock across warm-pool lease lifecycle while
    // preserving the underlying placeholder lock in base_lock_.
    void attach_tenant_lock(UblkRwLock &&lock);
    void detach_tenant_lock();
    // Guard reopening the placeholder config and upper layer when returning a
    // pooled device to idle so a recreated/replaced placeholder cannot leak a
    // stale config inode lock or truncate an active layer.
    int reopen_placeholder_config(const std::string &ph_config, std::string &ph_json);
    int lock_base_upper_inodes(const struct stat &data_st, const struct stat &idx_st,
                               std::vector<std::string> *opened_keys_out = nullptr);
    void finalize_base_upper_locks(const std::string &image_json,
                                   const std::vector<std::string> &opened_upper_ino_keys);

    // Hot-swap the backing image (warm pool). The queue thread is the
    // only reader of the dispatch target and runs on a single photon vcpu,
    // so the swap is performed by the queue thread itself at a moment when
    // inflight == 0 -- no atomics, no reader/writer race. Callers (the
    // daemon's control coroutine) block until the queue thread acknowledges,
    // with a bounded wait. The device keeps its ublk identity (dev_id,
    // block size, RO/RW attrs, capacity), so only images matching the
    // pool key may be swapped in. Takes ownership of both objects and
    // returns the previous ImageFile/target through the out params for the
    // caller to release. Returns 0, or -1 on timeout/teardown.
    int swap_image(ImageFile *new_file, ImageFileTarget *new_target,
                   ImageFile **old_file, ImageFileTarget **old_target);

    // Pool key components: what the kernel fixed at creation time and thus
    // constrains which images may be swapped in.
    uint64_t dev_sectors() const;
    uint32_t block_size() const;

    int dev_id() const {
        return dev_id_;
    }
    bool writable() const;
    uint64_t image_size() const; // needed by the init_tgt callback

private:
    int init_service(const UblkDeviceOpts &opts); // CLI path only
    void cleanup_failed_start(bool dev_added);    // no half-created device stays
    int setup_cache_root(const UblkDeviceOpts &opts, std::string &cache_root);
    int claim_instance(const std::string &image_root, const std::string &inst,
                       std::string &cache_root);
    int set_dev_parameters();
    void ctrl_del_and_deinit();
    void queue_loop(const struct ublksrv_dev *dev, photon::semaphore *started,
                    int *init_ret);

    ImageService *imgservice_ = nullptr;
    ImageFile *file_ = nullptr;
    ImageFileTarget *target_ = nullptr;
    // hot-swap handshake with the queue thread; owned by the caller
    // of swap_image, published to the queue thread through swap_pending_
    struct SwapRequest;
    std::atomic<SwapRequest *> swap_pending_{nullptr};
    // live-snapshot handshake with the queue thread; heap-allocated and
    // refcounted between snapshot() and queue_loop(), published via snapshot_pending_
    struct SnapshotRequest;
    std::atomic<SnapshotRequest *> snapshot_pending_{nullptr};
    // Wakes the queue loop when a swap or live snapshot is posted: the loop
    // otherwise sleeps up to a second on the ring fd. Cross-thread signalling
    // goes through the eventfd only; the interrupt itself happens inside the
    // queue thread's own vcpu (this photon build has no cross-vcpu
    // safe_thread_interrupt).
    int swap_efd_ = -1;
    struct ublksrv_ctrl_dev *ctrl_dev_ = nullptr;
    const struct ublksrv_dev *dev_ = nullptr;
    std::thread queue_thread_;
    std::atomic<bool> queue_exited_{false};
    std::atomic<bool> snapshot_active_{false};
    bool stop_requested_ = false; // stop() was called (signal/daemon del)
    unsigned ring_flags_ = 0; // queue io_uring flags, probed in start()
    int cache_lock_fd_ = -1; // CLI instance slot lock
    UblkRwLock base_lock_;
    UblkRwLock tenant_lock_;
    bool has_tenant_lock_ = false;
    bool preacquired_base_lock_ = false;
    std::string preacquired_json_;
    std::string preacquired_config_path_;
    UblkRwLock &active_rw_lock() {
        return has_tenant_lock_ ? tenant_lock_ : base_lock_;
    }
    // human-readable reason of a failed bring-up; relayed to the add
    // command's console through the ready pipe (daemonized childs lose
    // stderr, and alog is not yet redirected during early setup)
    std::string last_error_;
    // CLI path: patched service config path, kept alive until teardown
    // (create_image_file re-parses it for the global download defaults)
    std::string patched_config_path_;
    int dev_id_ = -1;
    bool owns_service_ = true;
    bool torn_down_ = false;
};
