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

#include <sys/file.h>
#include <atomic>
#include <cstdint>
#include <functional>
#include <memory>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

// pidfiles (<dev_id>.pid, created by libublksrv) live here; `del` and `list`
// discover overlaybd-ublk daemons through this directory only.
#define OVERLAYBD_UBLK_RUN_DIR "/var/run/overlaybd-ublk"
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

// RAII holder for exclusive RW upper locks and shared RO lower locks of a
// mounted ublk image:
//   - config_lock_fd: <base>/<key(realpath(config))>/inst0/.lock (CLI compat)
//   - upper_path_fds: path locks covering canonical upper data/index/target
//   - upper_inode_fds: confirmed LOCK_EX inode flocks covering upper files
//   - lower_inode_fds: confirmed LOCK_SH inode flocks covering active lowers
//   - lower_guards: pre-commit LOCK_SH <base>/lower_guards/<dev>_<ino> barriers
//     that block same-cache-dir RW mounts by inode even if post-commit flock
//     downgrade fails
//   - retained_fds: fds held until teardown when lock downgrade did not
//     confirm LOCK_SH (excluded from confirmed-lock checks)
struct UblkRwLock {
    struct LowerGuard {
        dev_t dev = 0;
        ino_t ino = 0;
        int fd = -1;
    };

    int config_lock_fd = -1;
    std::vector<int> upper_path_fds;
    std::vector<int> upper_inode_fds;
    std::vector<int> lower_inode_fds;
    std::vector<LowerGuard> lower_guards;
    std::vector<int> retained_fds;
    std::vector<std::string> locked_upper_keys;

    UblkRwLock() = default;
    UblkRwLock(const UblkRwLock &) = delete;
    UblkRwLock &operator=(const UblkRwLock &) = delete;
    UblkRwLock(UblkRwLock &&other) noexcept;
    UblkRwLock &operator=(UblkRwLock &&other) noexcept;
    ~UblkRwLock();

    void reset();
    // After snapshot commit: transfer matching pre-commit inode lower guards
    // from next, downgrade sealed upper inode fds from LOCK_EX to LOCK_SH
    // (placing confirmed LOCK_SH fds into lower_inode_fds and unconfirmed fds
    // into retained_fds), and swap in next's upper locks.
    void handoff_after_snapshot(UblkRwLock &next, const std::string &new_cfg_json,
                                int (*flock_fn)(int, int) = ::flock);
};

// Acquire locks for an image config whose JSON bytes were already read:
//   - Writable configs: per-config lock (if lock_config) + upper path/inode LOCK_EX
//     + active lower LOCK_SH.
//   - Read-only configs: active lower LOCK_SH only.
// Returns 0 on success, -3 on invalid non-regular file (errno = EINVAL),
// -2 on lock contention (EWOULDBLOCK/EAGAIN), or -1 on error.
int ublk_acquire_rw_lock(const std::string &image_config_path,
                         const std::string &image_json,
                         const std::string &cache_dir, UblkRwLock &lock,
                         bool lock_config = true);

// Acquire locks for any new upper paths introduced by preloaded snapshot JSON
// that are not already held in current_lock. Returns 0 on success (or when the
// JSON has no upper so create_snapshot reports 400), -3 on invalid upper path
// (non-regular file or aliasing an active/request lower, errno = EINVAL),
// -2 on lock contention, or -1 on other lock errors.
int ublk_acquire_snapshot_upper_locks(const std::string &new_cfg_json,
                                      const std::string &cache_dir,
                                      const UblkRwLock &current_lock,
                                      UblkRwLock &next_lock);

// Acquire LOCK_EX inode flocks on upper files declared in image_json that are
// not already locked in lock (e.g. just created via createIfMissing), and
// verify no active snapshot lower guard blocks those inodes in cache_dir.
// When require_all is true, every declared upper file must exist as a regular
// file and be locked exclusively. Returns 0 on success, -3 on invalid
// non-regular file (errno = EINVAL), -2 on contention, or -1 on error.
int ublk_lock_existing_upper_inodes(const std::string &image_json,
                                    const std::string &cache_dir,
                                    UblkRwLock &lock, bool require_all = true);

// Prepare pre-commit LOCK_SH inode barriers in next_lock.lower_guards for
// current_lock's upper inodes before snapshot commit. Must be called while
// current_lock still holds LOCK_EX on those inodes. Returns 0 on success,
// -2 on contention, or -1 on error (errno preserved).
int ublk_prepare_snapshot_lower_guards(const UblkRwLock &current_lock,
                                       const std::string &cache_dir,
                                       UblkRwLock &next_lock);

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

    // Daemon path. start() brings the device up (0 = ready, dev_id() valid);
    // a partial device is cleaned up internally on failure (no leftovers in
    // the kernel). wait() blocks until the queue exits and releases the
    // queue/dev resources; teardown() deletes the ublk device and the image.
    int start(const UblkDeviceOpts &opts);
    void wait();
    void stop(); // request stop; safe from a photon signal coroutine
    void teardown();

    // Online grow: image layer (ImageFile::resize, optionally ext4)
    // + kernel layer (UBLK_U_CMD_UPDATE_SIZE). Writable images only; the
    // kernel must support UBLK_F_UPDATE_SIZE (mainline >= 6.11).
    // Returns 0 = ok; -1 = internal error; -2 = kernel lacks the feature;
    // -3 = invalid request (read-only device / shrink). err says why.
    int resize(uint64_t new_size_bytes, bool resize_fs, std::string &err);

    // Online live snapshot: pauses new CQE reaping and drains in-flight I/O to
    // zero on the queue thread before calling ImageFile::create_snapshot().
    // Uses preloaded new_config_bytes so lock acquisition and commit observe the
    // exact same config; optional before_commit runs after upper creation and
    // before journaling/restack. Writable images only.
    // Returns 0 = ok; -1 = internal/storage error or timeout;
    // -3 = invalid request / read-only device; -4 = conflict (EEXIST/EBUSY).
    int snapshot(const std::string &new_config_path,
                 const std::string &new_config_bytes,
                 const std::function<int()> &before_commit,
                 std::string &err);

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
    UblkRwLock &rw_lock() {
        return rw_lock_;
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
    // Live snapshot handshake with the queue thread; shared_ptr ensures safe
    // lifetime across caller timeouts and queue teardown.
    struct SnapshotRequest;
    std::mutex snapshot_mtx_;
    std::shared_ptr<SnapshotRequest> snapshot_pending_;
    bool snapshot_closed_ = false;
    // Wakes the queue loop when a swap is posted: the loop otherwise sleeps up
    // to a second on the ring fd, which would make a hot swap slower than
    // creating a device from scratch. Cross-thread signalling goes through the
    // eventfd only; the interrupt itself happens inside the queue thread's own
    // vcpu (this photon build has no cross-vcpu safe_thread_interrupt).
    int swap_efd_ = -1;
    struct ublksrv_ctrl_dev *ctrl_dev_ = nullptr;
    const struct ublksrv_dev *dev_ = nullptr;
    std::thread queue_thread_;
    std::atomic<bool> queue_exited_{false};
    bool stop_requested_ = false; // stop() was called (signal/daemon del)
    unsigned ring_flags_ = 0; // queue io_uring flags, probed in start()
    int cache_lock_fd_ = -1; // CLI path: held for the device's lifetime
    UblkRwLock rw_lock_;     // writable upper exclusion locks
    // human-readable reason of a failed bring-up; relayed to the add
    // command's console through the ready pipe (daemonized childs lose
    // stderr, and alog is not yet redirected during early setup)
    std::string last_error_;
    // CLI path: patched service config path, kept alive until teardown
    // (create_image_file re-parses it for the global download defaults)
    std::string patched_config_path_;
    std::string cli_image_json_; // CLI path: single preloaded image config JSON
    int dev_id_ = -1;
    bool owns_service_ = true;
    bool torn_down_ = false;
};
