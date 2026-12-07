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
#include "ublk_device.h"
#include "config_patch.h"
#include "io_dispatch.h"

#include "../image_file.h"
#include "../image_service.h"

#include <photon/common/alog.h>
#include <photon/common/utility.h>
#include <photon/io/fd-events.h>
#include <photon/io/signal.h>
#include <photon/photon.h>
#include <photon/thread/thread.h>
#include <photon/thread/thread-pool.h>

#include <ublksrv.h>

#include <algorithm>
#include <atomic>
#include <cctype>
#include <cerrno>
#include <csignal>
#include <cstdint>
#include <cstring>
#include <fstream>
#include <string>
#include <thread>

#include <sys/file.h>
#include <sys/stat.h>
#include <sys/eventfd.h>
#include <fcntl.h>
#include <climits>
#include <unistd.h>

int ublk_check_control_dev() {
    if (access(UBLK_CONTROL_DEV, F_OK) == 0)
        return 0;
    fprintf(stderr,
            "overlaybd-ublk: %s not found.\n"
            "The ublk frontend requires the ublk_drv kernel driver "
            "(mainline kernel >= 6.0, or a distro kernel with ublk backported).\n"
            "Try: modprobe ublk_drv\n",
            UBLK_CONTROL_DEV);
    return -1;
}

// ImageFile adapter over the UblkIOTarget seam. Reads carry the same
// retry-forever semantics as the TCMU frontend's sure() helper; writes
// are single-shot (EROFS etc. must surface immediately).
class ImageFileTarget : public UblkIOTarget {
public:
    explicit ImageFileTarget(ImageFile *file) : m_file(file) {
    }

    ssize_t preadv(const struct iovec *iov, int iovcnt, off_t offset) override {
        auto time_st = photon::now;
        uint64_t try_cnt = 0, sleep_period = 20UL * 1000;
    again:
        int64_t elapsed = static_cast<int64_t>(photon::now - time_st);
        if (elapsed > 7LL * 24 * 60 * 60 * 1000 * 1000 /*7days*/) {
            LOG_ERROR_RETURN(EIO, -1, "sure request timeout, offset: `", offset);
        }
        ssize_t ret = m_file->preadv(iov, iovcnt, offset);
        if (ret >= 0) {
            return ret;
        }
        if (try_cnt % 10 == 0) {
            LOG_ERROR("io request failed, offset: `, ret: `, retry times: `, errno:`", offset,
                      ret, try_cnt, errno);
        }
        try_cnt++;
        photon::thread_usleep(sleep_period);
        sleep_period = std::min(sleep_period * 2, 30UL * 1000 * 1000);
        goto again;
    }

    ssize_t pwritev(const struct iovec *iov, int iovcnt, off_t offset) override {
        return m_file->pwritev(iov, iovcnt, offset);
    }

    int fdatasync() override {
        return m_file->fdatasync();
    }

    int fallocate(int mode, off_t offset, off_t len) override {
        return m_file->fallocate(mode, offset, len);
    }

private:
    ImageFile *m_file;
};

// ---------------------------------------------------------------------------
// UblkDevice small members (the class declaration lives in ublk_device.h;
// one instance == one device, N instances per process is the daemon mode)
// ---------------------------------------------------------------------------

ImageFileTarget *ublk_make_image_target(ImageFile *file) {
    return new ImageFileTarget(file);
}

void UblkDevice::stop() {
    stop_requested_ = true; // lifecycle stays ours: teardown may self-DEL
    if (ctrl_dev_ != nullptr)
        ublksrv_ctrl_stop_dev(ctrl_dev_);
}

uint64_t UblkDevice::image_size() const {
    return file_->num_lbas * (uint64_t)file_->block_size;
}

bool UblkDevice::writable() const {
    return file_ != nullptr && !file_->read_only;
}

UblkDevice::~UblkDevice() {
    // safety net for the daemon path; the normal orders are run(), or
    // stop() -> wait() -> teardown() -- every step below is idempotent
    stop();
    wait();
    teardown();
    if (cache_lock_fd_ >= 0)
        close(cache_lock_fd_);
    rw_lock_.reset();
    if (swap_efd_ >= 0)
        close(swap_efd_);
}

// ---------------------------------------------------------------------------
// data plane: per-queue photon-owned hybrid event loop
// ---------------------------------------------------------------------------

struct QueueCtx {
    const struct ublksrv_queue *q = nullptr;
    photon::ThreadPoolBase *pool = nullptr;
    UblkIOTarget *target = nullptr;
    uint32_t inflight = 0;
    photon::condition_variable drained_cv;
};

struct IOJob {
    const struct ublksrv_queue *q;
    const struct ublk_io_data *data;
};

static void *io_worker(void *arg) {
    IOJob *job = (IOJob *)arg;
    auto *ctx = (QueueCtx *)job->q->private_data;
    const struct ublksrv_io_desc *iod = job->data->iod;

    int res = ublk_dispatch_io(ctx->target, ublksrv_get_op(iod), iod->start_sector << 9,
                               iod->nr_sectors << 9,
                               ublksrv_queue_get_io_buf(job->q, job->data->tag));

    ublksrv_complete_io(job->q, job->data->tag, res);
    // Pitfall: complete_io only queues the COMMIT SQE; nobody else
    // submits it in this integration mode, so submit right here (same thread
    // as the queue loop, no eventfd needed).
    io_uring_submit(job->q->ring_ptr);

    if (--ctx->inflight == 0)
        ctx->drained_cv.notify_all();
    delete job;
    return nullptr;
}

static int obd_handle_io_async(const struct ublksrv_queue *q, const struct ublk_io_data *data) {
    auto *ctx = (QueueCtx *)q->private_data;
    ctx->inflight++;
    ctx->pool->thread_create(&io_worker, new IOJob{q, data});
    return 0;
}

static int obd_init_tgt(struct ublksrv_dev *dev, int type, int argc, char *argv[]) {
    const struct ublksrv_ctrl_dev *cdev = ublksrv_get_ctrl_dev(dev);
    const struct ublksrv_ctrl_dev_info *info = ublksrv_ctrl_get_dev_info(cdev);
    // the owning UblkDevice travels through the official priv-data slot
    auto *device = (UblkDevice *)ublksrv_ctrl_get_priv_data(cdev);
    dev->tgt.dev_size = device->image_size();
    dev->tgt.tgt_ring_depth = info->queue_depth;
    dev->tgt.nr_fds = 0;
    return 0;
}

static struct ublksrv_tgt_type obd_tgt_type = {
    .handle_io_async = obd_handle_io_async,
    .init_tgt = obd_init_tgt,
    .name = "overlaybd",
};

// Probe IORING_SETUP_COOP_TASKRUN (mainline 5.19+) support once per process
// with a private throwaway ring. Letting ublksrv_queue_init_flags fail and
// retrying without the flag looks harmless, but libublksrv's failure path
// runs ublksrv_queue_deinit on a zero-initialized queue whose epollfd/efd
// are 0 behind `>= 0` guards -- it closes fd 0. With one process per device
// the victim is just stdin (and the retried ring lands on fd 0, working by
// luck); in the daemon, fd 0 IS the previous device's queue ring, so every
// add silently wedged the device added before it. Never let the first
// attempt fail.
static unsigned probe_queue_ring_flags() {
    struct io_uring probe;
    int r = io_uring_queue_init(2, &probe, IORING_SETUP_COOP_TASKRUN);
    if (r == 0) {
        io_uring_queue_exit(&probe);
        return IORING_SETUP_COOP_TASKRUN;
    }
    LOG_WARN("IORING_SETUP_COOP_TASKRUN unsupported (`), queues run without it", r);
    return 0;
}

// The queue thread owns its own photon env and acts as the event-loop master:
// poll the io_uring ring fd via photon epoll, reap CQEs only when readable
// (never enter ublksrv_process_io's blocking wait), submit queued SQEs after
// each round. This is safe with ublksrv v1.7: ring_ptr is a public field,
// reap_events is a public zero-wait API, and submit_and_wait returns
// immediately when the CQ is non-empty.
//
// Runtime-verified on a 5.10 kernel with ublk backported (startup sequence,
// idle wakeup, full-queue fio pressure); a regression pass on mainline 6.x
// kernels is still pending.
// Hot-swap handshake: the control coroutine fills a request and waits;
// the queue thread applies it at inflight == 0. Only the queue thread writes
// ctx.target, and it is the only reader too, so the exchange needs no atomics
// beyond publishing the request pointer itself.
struct UblkDevice::SwapRequest {
    UblkIOTarget *new_target = nullptr; // ctx.target is the base type
    UblkIOTarget *old_target = nullptr;
    photon::semaphore done;
    bool applied = false;
};

struct UblkDevice::SnapshotRequest {
    std::string config_path;
    std::string config_bytes;
    std::function<int()> before_commit;
    photon::semaphore done;
    int ret = -1;
    int saved_errno = 0;
};

void UblkDevice::queue_loop(const struct ublksrv_dev *dev, photon::semaphore *started,
                            int *init_ret) {
    auto ioengine = imgservice_->global_conf.ioEngine();
    auto event_engine = ImageConfigNS::is_iouring_ioengine(ioengine)
                            ? photon::INIT_EVENT_IOURING
                            : photon::INIT_EVENT_EPOLL;
    photon::init(event_engine, photon::INIT_IO_LIBCURL | photon::INIT_IO_LIBAIO);
    DEFER(photon::fini());

    uint32_t pool_size = imgservice_->global_conf.ublkThreadPoolSize();
    if (pool_size == 0) {
        LOG_WARN("ublkThreadPoolSize 0 is invalid, use 64");
        pool_size = 64;
    }
    LOG_INFO("ublk queue thread pool size: `", pool_size);
    auto *pool = photon::new_thread_pool(pool_size);
    DEFER(photon::delete_thread_pool(pool));
    QueueCtx ctx;
    ctx.pool = pool;
    ctx.target = target_;

    const struct ublksrv_queue *q =
        ublksrv_queue_init_flags(dev, 0, &ctx, ring_flags_);
    if (q == nullptr) {
        // no blind retry: every failed init runs the library's broken
        // cleanup path (closes fd 0), see probe_queue_ring_flags()
        LOG_ERROR("ublksrv_queue_init failed (see syslog for libublksrv details)");
        *init_ret = -1;
        queue_exited_.store(true);
        started->signal(1);
        return;
    }
    ctx.q = q;

    // flush the initial FETCH SQEs prepared by ublksrv_queue_init, otherwise
    // the kernel never sees them and the loop below waits forever
    io_uring_submit(q->ring_ptr);

    *init_ret = 0;
    started->signal(1);

    // waker coroutine: turns a cross-thread eventfd write into an in-vcpu
    // interrupt of this loop, so a posted swap/snapshot is picked up immediately
    // instead of after the next ring-fd timeout (see swap_efd_ in the header).
    // Only interrupt while loop_th is parked in wait_for_fd_readable so we never
    // inject a spurious EINTR into create_snapshot() or queue draining.
    photon::thread *loop_th = photon::CURRENT;
    bool waker_stop = false;
    bool in_ring_wait = false;
    photon::semaphore waker_done;
    photon::thread_create11([&] {
        while (!waker_stop) {
            if (photon::wait_for_fd_readable(swap_efd_, 200UL * 1000) == 0) {
                uint64_t v = 0;
                ssize_t n = read(swap_efd_, &v, sizeof(v));
                (void)n;
                if (!waker_stop && in_ring_wait)
                    photon::thread_interrupt(loop_th, EINTR); // same vcpu
            }
        }
        waker_done.signal(1);
    });

    auto has_pending_snapshot = [&]() -> bool {
        std::lock_guard<std::mutex> g(snapshot_mtx_);
        return snapshot_pending_ != nullptr;
    };
    auto take_pending_snapshot = [&]() -> std::shared_ptr<SnapshotRequest> {
        std::lock_guard<std::mutex> g(snapshot_mtx_);
        return std::move(snapshot_pending_);
    };

    while (true) {
        // Snapshot drain point: pause new CQE reaping while a snapshot is
        // queued so sustained guest I/O cannot starve inflight == 0. In-flight
        // io_worker coroutines complete on this vcpu and signal drained_cv.
        if (has_pending_snapshot()) {
            while (ctx.inflight > 0) {
                ctx.drained_cv.wait_no_lock(200UL * 1000);
                if ((ublksrv_queue_state(q) & UBLKSRV_QUEUE_STOPPING) ||
                    !has_pending_snapshot())
                    break;
            }
            if (ctx.inflight == 0 && !(ublksrv_queue_state(q) & UBLKSRV_QUEUE_STOPPING)) {
                auto snap = take_pending_snapshot();
                if (snap != nullptr) {
                    errno = 0;
                    snap->ret = file_->create_snapshot(snap->config_path.c_str(),
                                                       &snap->config_bytes,
                                                       snap->before_commit);
                    snap->saved_errno = (snap->ret == 0) ? 0 : errno;
                    snap->done.signal(1);
                    continue;
                }
            }
            if ((ublksrv_queue_state(q) & UBLKSRV_QUEUE_STOPPING) && ctx.inflight == 0)
                break;
        }

        in_ring_wait = true;
        int ret = photon::wait_for_fd_readable(q->ring_ptr->ring_fd, 1000UL * 1000);
        in_ring_wait = false;
        if (ret == 0) {
            // CQEs pending: reap without waiting; this drives handle_io_async
            // and the internal queue state machine (STOPPING etc.)
            ublksrv_queue_reap_events(q);
        } else if (errno != ETIMEDOUT && errno != EINTR) {
            // EINTR is the waker telling us a swap/snapshot is pending
            LOG_ERROR("wait on ring fd failed: `", strerror(errno));
            break;
        }
        // submit FETCH/COMMIT SQEs queued during the reap round
        io_uring_submit(q->ring_ptr);

        // hot-swap point: applied by this thread only, and only while
        // no IO is in flight -- the dispatch target has no other reader
        SwapRequest *swap = swap_pending_.load(std::memory_order_acquire);
        if (swap != nullptr && ctx.inflight == 0) {
            swap->old_target = ctx.target;
            ctx.target = swap->new_target;
            swap->applied = true;
            swap_pending_.store(nullptr, std::memory_order_release);
            swap->done.signal(1);
            LOG_INFO("ublk dev ` image hot-swapped", dev_id_);
        }

        if ((ublksrv_queue_state(q) & UBLKSRV_QUEUE_STOPPING) && ctx.inflight == 0)
            break;
    }

    // Fail any pending snapshot now that the queue loop is exiting.
    std::shared_ptr<SnapshotRequest> canceled_snap;
    {
        std::lock_guard<std::mutex> g(snapshot_mtx_);
        snapshot_closed_ = true;
        canceled_snap = std::move(snapshot_pending_);
    }
    if (canceled_snap != nullptr) {
        canceled_snap->ret = -1;
        canceled_snap->saved_errno = ESHUTDOWN;
        canceled_snap->done.signal(1);
    }

    // Drain phase: official daemons only deinit after ublksrv_process_io()
    // returns -ENODEV, i.e. every io command (FETCH) has been completed or
    // canceled by the kernel (cmd_inflight == 0, tracked inside libublksrv).
    // Closing the ring with uring_cmds still inflight leaks ublk device
    // references on kernels lacking uring_cmd cancel-on-exit (observed on the
    // 5.10 backport), which makes the later UBLK_CMD_DEL_DEV wait forever in
    // ublk_ctrl_del_dev. Blocking here is fine: all target IO has finished,
    // only cancellation CQEs remain.
    while (ublksrv_process_io(q) >= 0)
        ;

    // stop the waker before this thread's photon env goes away
    waker_stop = true;
    uint64_t one = 1;
    ssize_t nw = write(swap_efd_, &one, sizeof(one));
    (void)nw;
    waker_done.wait(1, 2UL * 1000 * 1000);

    LOG_INFO("ublk queue exited");
    ublksrv_queue_deinit(q);
    queue_exited_.store(true);
}

// ---------------------------------------------------------------------------
// control plane: ctrl dev lifecycle, owned by the main thread
// ---------------------------------------------------------------------------

int UblkDevice::set_dev_parameters() {
    const struct ublksrv_ctrl_dev_info *info = ublksrv_ctrl_get_dev_info(ctrl_dev_);
    uint8_t bs_shift = (uint8_t)__builtin_ctz(file_->block_size);

    struct ublk_params p;
    memset(&p, 0, sizeof(p));
    p.types = UBLK_PARAM_TYPE_BASIC | UBLK_PARAM_TYPE_DISCARD;
    // honest cache declaration: writable images have a volatile
    // cache (FLUSH -> ImageFile::fdatasync); read-only images have nothing
    // volatile to flush, and advertising a cache would make the kernel send
    // FLUSH that fdatasync() on a RO ImageFile fails with (dmesg:
    // "lost sync page write"), so declare no cache for them
    if (file_->read_only)
        p.basic.attrs = UBLK_ATTR_READ_ONLY;
    else
        p.basic.attrs = UBLK_ATTR_VOLATILE_CACHE;
    p.basic.logical_bs_shift = bs_shift;
    p.basic.physical_bs_shift = 12;
    p.basic.io_opt_shift = 12;
    p.basic.io_min_shift = bs_shift;
    p.basic.max_sectors = info->max_io_buf_bytes >> 9;
    p.basic.dev_sectors = image_size() >> 9;
    // TCMU equivalent: tcmu_dev_set_unmap_enabled(true)
    p.discard.discard_granularity = file_->block_size;
    p.discard.max_discard_sectors = info->max_io_buf_bytes >> 9;
    p.discard.max_write_zeroes_sectors = info->max_io_buf_bytes >> 9;
    p.discard.max_discard_segments = 1;

    int ret = ublksrv_ctrl_set_params(ctrl_dev_, &p);
    if (ret) {
        LOG_ERROR("ublk dev ` set params failed: `", info->dev_id, ret);
        return -1;
    }
    return 0;
}

static void notify_ready(int ready_fd, int dev_id) {
    if (ready_fd < 0)
        return;
    char buf[64];
    int len = snprintf(buf, sizeof(buf), "/dev/ublkb%d\n", dev_id);
    ssize_t nwritten = write(ready_fd, buf, len);
    if (nwritten != len)
        LOG_ERROR("failed to notify readiness: `", strerror(errno));
    if (ready_fd > 2)
        close(ready_fd);
}

// failure counterpart of the sync-ready contract: the daemonized child has
// no usable stderr and alog is not yet file-backed during early setup, so
// the reason travels to the add command's console through the same pipe
static void notify_error(int ready_fd, const std::string &reason) {
    if (ready_fd <= 2) // foreground mode already printed to a live stderr
        return;
    std::string msg =
        "ERR:" +
        (reason.empty() ? std::string("unknown error, check the overlaybd log")
                        : reason) +
        "\n";
    ssize_t nwritten = write(ready_fd, msg.data(), msg.size());
    (void)nwritten;
    close(ready_fd);
}

// Delete the ublk device and release the ctrl dev, without ever blocking
// this process forever. Sync DEL_DEV waits in-kernel until every device
// reference is dropped; on some kernels (observed: 5.10 backport) the last
// reference only goes away at process exit, turning the sync wait into a
// deadlock. So: prefer DEL_DEV_ASYNC (kernel 6.5+); otherwise run sync del
// on a helper thread with a bounded wait, and if it is still blocked just
// exit -- process teardown drops the references and the kernel completes
// the pending deletion (verified: a hung DEL finished exactly at process
// death and the dev id was reclaimed).
void UblkDevice::ctrl_del_and_deinit() {
    int ret = ublksrv_ctrl_del_dev_async(ctrl_dev_);
    if (ret < 0) {
        LOG_WARN("DEL_DEV_ASYNC unavailable (`), falling back to bounded sync del", ret);
        auto *done = new std::atomic<bool>(false);
        struct ublksrv_ctrl_dev *cdev = ctrl_dev_;
        std::thread del_thread([done, cdev] {
            ublksrv_ctrl_del_dev(cdev);
            done->store(true);
        });
        for (int i = 0; i < 20 && !done->load(); i++)
            photon::thread_usleep(100 * 1000); // up to 2s: healthy kernels finish in ms
        if (!done->load()) {
            // photon LOG macros print adjacent string literals with quotes, keep one literal
            LOG_WARN("DEL_DEV still blocked after 2s, exiting anyway; process teardown releases the last device references and the kernel finishes the deletion");
            del_thread.detach();
            // deliberately leak `done` and skip ctrl_deinit: the ctrl ring is
            // still in use by the blocked command, process exit reclaims both
            ctrl_dev_ = nullptr;
            return;
        }
        del_thread.join();
        delete done;
    }
    ublksrv_ctrl_deinit(ctrl_dev_);
    ctrl_dev_ = nullptr;
}

// mkdir -p: ImageService's create_dir only does single-level mkdir, so a
// fresh --cache-dir path must be created (with subdirs) before the service
// initializes.
static int mkdir_p(const std::string &path, mode_t mode) {
    for (size_t i = 1; i <= path.size(); i++) {
        if (i == path.size() || path[i] == '/') {
            std::string cur = path.substr(0, i);
            if (mkdir(cur.c_str(), mode) != 0 && errno != EEXIST)
                return -1;
        }
    }
    return 0;
}

// --cache-dir support: ImageService parses its cache directories deep inside
// init(), so the override is applied by writing a patched copy of the service
// config into the run dir and pointing create_image_service at it (keeps the
// shared image_service code untouched). The temp file is removed right after
// the service is created.
static int make_patched_service_config(const std::string &service_config_path,
                                       const std::string &cache_root,
                                       std::string &out_path) {
    const char *base_path = service_config_path.empty()
                                ? "/etc/overlaybd/overlaybd.json" // create_image_service default
                                : service_config_path.c_str();
    std::ifstream in(base_path);
    if (!in) {
        fprintf(stderr, "overlaybd-ublk: cannot read service config %s\n", base_path);
        return -1;
    }
    std::string base_json((std::istreambuf_iterator<char>(in)),
                          std::istreambuf_iterator<char>());

    std::string patched;
    if (ublk_patch_cache_dirs(base_json, cache_root, patched) != 0) {
        fprintf(stderr, "overlaybd-ublk: service config %s is not a valid JSON object\n",
                base_path);
        return -1;
    }

    char path[128];
    snprintf(path, sizeof(path), "%s/%d.service.json", OVERLAYBD_UBLK_RUN_DIR,
             (int)getpid());
    std::ofstream out(path, std::ios::trunc);
    if (!out || !(out << patched)) {
        fprintf(stderr, "overlaybd-ublk: cannot write %s\n", path);
        return -1;
    }
    out_path = path;
    return 0;
}

// Cache isolation is mandatory: the file cache's eviction/refill locking is
// in-process only, so two daemons sharing a directory can corrupt accounting
// or serve stale zeroes. Layout: <base>/<image-key>/<instance>/, where the
// image key follows the image identity (realpath of its config) so the same
// image reuses a warm cache, and the instance is claimed via flock -- the
// same read-only image mounted N times gets N isolated instances (inst0,
// inst1, ...), while writable images are restricted to inst0 (concurrent RW
// mounts would corrupt the upper layer).

static bool valid_instance_id(const std::string &s) {
    if (s.empty() || s.size() > 64)
        return false;
    for (char c : s)
        if (!isalnum((unsigned char)c) && c != '.' && c != '_' && c != '-')
            return false;
    return true;
}

// lock <dir>/.lock exclusively: 0 = locked (fd_out valid, keep for the
// holder's lifetime; kernel releases on any process exit), -2 = busy,
// -1 = hard error
static int lock_dir(const std::string &dir, int &fd_out) {
    if (mkdir_p(dir, 0755) != 0) {
        fprintf(stderr, "overlaybd-ublk: cannot create %s: %s\n", dir.c_str(),
                strerror(errno));
        return -1;
    }
    std::string lock_path = dir + "/.lock";
    int fd = open(lock_path.c_str(), O_CREAT | O_RDWR | O_CLOEXEC, 0644);
    if (fd < 0) {
        fprintf(stderr, "overlaybd-ublk: cannot open %s: %s\n", lock_path.c_str(),
                strerror(errno));
        return -1;
    }
    if (flock(fd, LOCK_EX | LOCK_NB) != 0) {
        int err = errno;
        close(fd);
        errno = err;
        return (err == EWOULDBLOCK || err == EAGAIN) ? -2 : -1;
    }
    fd_out = fd;
    return 0;
}

// claim <image_root>/<inst>: 0 = claimed, -2 = busy, -1 = hard error
int UblkDevice::claim_instance(const std::string &image_root, const std::string &inst,
                               std::string &cache_root) {
    std::string root = image_root + "/" + inst;
    if (mkdir_p(root + "/registry_cache", 0755) != 0 ||
        mkdir_p(root + "/gzip_cache", 0755) != 0) {
        fprintf(stderr, "overlaybd-ublk: cannot create cache dir %s: %s\n", root.c_str(),
                strerror(errno));
        return -1;
    }
    int r = lock_dir(root, cache_lock_fd_);
    if (r != 0)
        return r;
    cache_root = root;
    return 0;
}

int UblkDevice::setup_cache_root(const UblkDeviceOpts &opts, std::string &cache_root) {
    char resolved[PATH_MAX];
    if (realpath(opts.image_config_path.c_str(), resolved) == nullptr) {
        last_error_ = "image config " + opts.image_config_path + ": " + strerror(errno);
        fprintf(stderr, "overlaybd-ublk: %s\n", last_error_.c_str());
        return -1;
    }

    if (overlaybd_read_config_file(resolved, cli_image_json_) != 0) {
        last_error_ = "image config " + opts.image_config_path + ": " + strerror(errno);
        fprintf(stderr, "overlaybd-ublk: %s\n", last_error_.c_str());
        return -1;
    }
    const std::string &image_json = cli_image_json_;
    bool writable = ublk_config_has_upper(image_json);

    std::string base =
        opts.cache_dir.empty() ? "/opt/overlaybd/ublk_cache" : opts.cache_dir;
    std::string image_root = base + "/" + ublk_image_cache_key(resolved);
    if (mkdir_p(image_root, 0755) != 0) {
        fprintf(stderr, "overlaybd-ublk: cannot create %s: %s\n", image_root.c_str(),
                strerror(errno));
        return -1;
    }
    // best effort: record which image this cache belongs to
    std::ofstream src(image_root + "/source", std::ios::trunc);
    if (src)
        src << resolved << "\n";
    src.close();

    if (!opts.instance_id.empty()) {
        if (writable) {
            last_error_ = "--instance-id is not allowed for a writable image "
                          "(it can only be mounted once)";
            fprintf(stderr, "overlaybd-ublk: %s\n", last_error_.c_str());
            return -1;
        }
        if (!valid_instance_id(opts.instance_id)) {
            last_error_ = "invalid --instance-id (allowed: [A-Za-z0-9._-], "
                          "max 64 chars)";
            fprintf(stderr, "overlaybd-ublk: %s\n", last_error_.c_str());
            return -1;
        }
        int r = claim_instance(image_root, opts.instance_id, cache_root);
        if (r == -2) {
            last_error_ = "instance '" + opts.instance_id +
                          "' of this image is already running";
            fprintf(stderr, "overlaybd-ublk: %s\n", last_error_.c_str());
        } else if (r == -1) {
            last_error_ = "cannot create cache directories under " + image_root;
        }
        if (r == 0) {
            int lr = ublk_acquire_rw_lock(opts.image_config_path, image_json,
                                          opts.cache_dir, rw_lock_, false);
            if (lr != 0) {
                last_error_ = (lr == -2)
                                  ? "lower layer is currently locked for writing"
                                  : "cannot acquire lower layer lock";
                fprintf(stderr, "overlaybd-ublk: %s\n", last_error_.c_str());
                return -1;
            }
        }
        return r == 0 ? 0 : -1;
    }

    if (writable) {
        int r = claim_instance(image_root, "inst0", cache_root);
        if (r == -2) {
            last_error_ = "writable image already mounted by another daemon "
                          "or CLI process (concurrent RW mounts would corrupt "
                          "the upper layer)";
            fprintf(stderr, "overlaybd-ublk: %s\n", last_error_.c_str());
        } else if (r == -1) {
            last_error_ = "cannot create cache directories under " + image_root;
        }
        if (r != 0)
            return -1;
        int ur = ublk_acquire_rw_lock(opts.image_config_path, image_json,
                                      opts.cache_dir, rw_lock_, false);
        if (ur == -2) {
            last_error_ = "writable upper layer already mounted by another "
                          "daemon or CLI process";
            fprintf(stderr, "overlaybd-ublk: %s\n", last_error_.c_str());
            return -1;
        }
        if (ur != 0) {
            last_error_ = "cannot acquire writable upper lock under " + base;
            return -1;
        }
        return 0;
    }

    int lr = ublk_acquire_rw_lock(opts.image_config_path, image_json,
                                  opts.cache_dir, rw_lock_, false);
    if (lr != 0) {
        last_error_ = (lr == -2)
                          ? "lower layer is currently locked for writing"
                          : "cannot acquire lower layer lock";
        fprintf(stderr, "overlaybd-ublk: %s\n", last_error_.c_str());
        return -1;
    }

    for (int i = 0; i < 64; i++) {
        int r = claim_instance(image_root, "inst" + std::to_string(i), cache_root);
        if (r == 0)
            return 0;
        if (r == -1) {
            last_error_ = "cannot create cache directories under " + image_root;
            return -1;
        }
    }
    last_error_ = "all 64 cache instance slots of this image are busy";
    fprintf(stderr, "overlaybd-ublk: %s\n", last_error_.c_str());
    return -1;
}

// CLI path only: mandatory cache isolation + own ImageService
int UblkDevice::init_service(const UblkDeviceOpts &opts) {
    std::string cache_root;
    if (setup_cache_root(opts, cache_root) != 0)
        return -1;
    std::string patched_config; // temp file, removed after service init
    if (make_patched_service_config(opts.service_config_path, cache_root,
                                    patched_config) != 0) {
        last_error_ = "cannot read or patch the service config";
        return -1;
    }

    imgservice_ = create_image_service(patched_config.c_str());
    if (imgservice_ == nullptr) {
        unlink(patched_config.c_str());
        last_error_ = "failed to create image service (bad service config?)";
        LOG_ERROR("failed to create image service");
        return -1;
    }
    // keep the patched copy until teardown: create_image_file re-parses the
    // service config path later (global default download section); deleting
    // it here silently drops those defaults (seen as "default download
    // config parse failed" warnings)
    patched_config_path_ = patched_config;
    owns_service_ = true;
    // per-device log: redirect after create_image_service (which applied the
    // shared logPath from the global config); reuse the global size/rotation
    if (!opts.log_path.empty()) {
        // APPCFG defaults (10MB x 3) also cover old-style configs without logConfig
        uint64_t log_size = 1024UL * 1024 * imgservice_->global_conf.logConfig().logSizeMB();
        int ret = log_output_file(opts.log_path.c_str(), log_size,
                                  imgservice_->global_conf.logConfig().logRotateNum());
        if (ret != 0)
            LOG_ERROR("failed to set per-device log path `, keep shared log",
                      opts.log_path.c_str());
        else
            LOG_INFO("per-device log: `", opts.log_path.c_str());
    }
    return 0;
}

// start() failed mid-way: remove whatever was created so that neither the
// kernel nor this object keeps a half-created device (hard rule)
void UblkDevice::cleanup_failed_start(bool dev_added) {
    if (ctrl_dev_ != nullptr) {
        if (dev_added) {
            ctrl_del_and_deinit();
        } else {
            ublksrv_ctrl_deinit(ctrl_dev_);
            ctrl_dev_ = nullptr;
        }
    }
    delete target_;
    target_ = nullptr;
    delete file_;
    file_ = nullptr;
    rw_lock_.reset();
    dev_id_ = -1;
}

int ublk_daemon_setup_cache(const std::string &cache_base,
                            const std::string &service_config_path,
                            std::string &patched_config, int &lock_fd) {
    std::string base =
        cache_base.empty() ? "/opt/overlaybd/ublk_cache" : cache_base;
    std::string daemon_root = base + "/daemon";
    // "daemon" can never collide with a CLI image key (16 hex chars)
    if (mkdir_p(daemon_root + "/registry_cache", 0755) != 0 ||
        mkdir_p(daemon_root + "/gzip_cache", 0755) != 0) {
        fprintf(stderr, "overlaybd-ublkd: cannot create cache dir %s: %s\n",
                daemon_root.c_str(), strerror(errno));
        return -1;
    }
    int r = lock_dir(daemon_root, lock_fd);
    if (r == -2) {
        fprintf(stderr,
                "overlaybd-ublkd: cache dir %s is held by another daemon; "
                "run a second instance with a different --cache-dir (and "
                "--socket-path)\n",
                daemon_root.c_str());
        return -1;
    }
    if (r != 0)
        return -1;
    return make_patched_service_config(service_config_path, daemon_root,
                                       patched_config);
}

UblkRwLock::UblkRwLock(UblkRwLock &&other) noexcept
    : config_lock_fd(other.config_lock_fd),
      upper_path_fds(std::move(other.upper_path_fds)),
      upper_inode_fds(std::move(other.upper_inode_fds)),
      lower_inode_fds(std::move(other.lower_inode_fds)),
      lower_guards(std::move(other.lower_guards)),
      retained_fds(std::move(other.retained_fds)),
      locked_upper_keys(std::move(other.locked_upper_keys)) {
    other.config_lock_fd = -1;
}

UblkRwLock &UblkRwLock::operator=(UblkRwLock &&other) noexcept {
    if (this != &other) {
        reset();
        config_lock_fd = other.config_lock_fd;
        other.config_lock_fd = -1;
        upper_path_fds = std::move(other.upper_path_fds);
        upper_inode_fds = std::move(other.upper_inode_fds);
        lower_inode_fds = std::move(other.lower_inode_fds);
        lower_guards = std::move(other.lower_guards);
        retained_fds = std::move(other.retained_fds);
        locked_upper_keys = std::move(other.locked_upper_keys);
    }
    return *this;
}

UblkRwLock::~UblkRwLock() {
    reset();
}

static void close_fds(std::vector<int> &fds) {
    for (int fd : fds) {
        if (fd >= 0)
            close(fd);
    }
    fds.clear();
}

void UblkRwLock::reset() {
    if (config_lock_fd >= 0) {
        close(config_lock_fd);
        config_lock_fd = -1;
    }
    close_fds(upper_path_fds);
    close_fds(upper_inode_fds);
    close_fds(lower_inode_fds);
    for (auto &g : lower_guards) {
        if (g.fd >= 0)
            close(g.fd);
    }
    lower_guards.clear();
    close_fds(retained_fds);
    locked_upper_keys.clear();
}

static std::string lower_guard_path(const std::string &base, dev_t dev, ino_t ino) {
    return base + "/lower_guards/" + std::to_string((unsigned long long)dev) + "_" +
           std::to_string((unsigned long long)ino);
}

// Acquire LOCK_SH on <base>/lower_guards/<dev>_<ino>. Returns 0 = locked,
// -2 = contention, -1 = error (errno preserved).
static int acquire_lower_guard_shared(const std::string &base, dev_t dev, ino_t ino,
                                      int &fd_out) {
    fd_out = -1;
    std::string dir = base + "/lower_guards";
    if (mkdir_p(dir, 0755) != 0)
        return -1;
    std::string gpath = lower_guard_path(base, dev, ino);
    int fd = open(gpath.c_str(), O_RDWR | O_CREAT | O_CLOEXEC, 0644);
    if (fd < 0)
        return -1;
    if (flock(fd, LOCK_SH | LOCK_NB) != 0) {
        int err = errno;
        close(fd);
        errno = err;
        return (err == EWOULDBLOCK || err == EAGAIN) ? -2 : -1;
    }
    fd_out = fd;
    return 0;
}

// Non-blocking writer barrier check for (dev, ino) inside base. Must be called
// AFTER acquiring LOCK_EX on the data inode fd. Returns 0 if unguarded (or no
// guard file exists), -2 on contention, -1 on error (errno preserved).
static int check_lower_guard_for_writer(const std::string &base, dev_t dev, ino_t ino) {
    if (base.empty())
        return 0;
    std::string gpath = lower_guard_path(base, dev, ino);
    int gfd = open(gpath.c_str(), O_RDONLY | O_CLOEXEC);
    if (gfd < 0) {
        int err = errno;
        if (err == ENOENT || err == ENOTDIR)
            return 0;
        errno = err;
        return -1;
    }
    if (flock(gfd, LOCK_EX | LOCK_NB) != 0) {
        int err = errno;
        close(gfd);
        errno = err;
        return (err == EWOULDBLOCK || err == EAGAIN) ? -2 : -1;
    }
    close(gfd);
    return 0;
}

static bool fds_hold_inode(const std::vector<int> &fds, dev_t dev, ino_t ino) {
    for (int fd : fds) {
        struct stat st;
        if (fd >= 0 && fstat(fd, &st) == 0 && st.st_dev == dev && st.st_ino == ino)
            return true;
    }
    return false;
}

// Only checks confirmed-locked inode fds matching lock_op (never retained_fds,
// and never skips LOCK_EX just because lower_inode_fds holds LOCK_SH).
static bool lock_holds_inode(const UblkRwLock &lock, int lock_op, dev_t dev, ino_t ino) {
    if (lock_op == LOCK_EX)
        return fds_hold_inode(lock.upper_inode_fds, dev, ino);
    return fds_hold_inode(lock.lower_inode_fds, dev, ino);
}

// Acquire LOCK_EX or LOCK_SH on a regular file inode without ever blocking on
// FIFOs or device nodes. When lock_op == LOCK_EX and guard_base is non-empty,
// also verifies no pre-commit lower_guard holds LOCK_SH for (dev, ino).
// Returns: 0 = locked (fd_out >= 0), 1 = skipped (missing when allowed, or
// inode already in seen_inodes / skip_lock), -3 = non-regular file
// (errno = EINVAL), -2 = contention, -1 = error.
static int acquire_inode_lock(const std::string &path, int lock_op,
                              bool require_exists,
                              const std::string &guard_base,
                              const UblkRwLock *skip_lock,
                              std::vector<std::pair<dev_t, ino_t>> &seen_inodes,
                              int &fd_out,
                              int (*flock_fn)(int, int) = ::flock) {
    if (flock_fn == nullptr)
        flock_fn = ::flock;
    fd_out = -1;
    int fd = open(path.c_str(), O_RDONLY | O_NONBLOCK | O_CLOEXEC);
    if (fd < 0) {
        int err = errno;
        if (!require_exists && (err == ENOENT || err == ENOTDIR))
            return 1;
        if (err == ENXIO || err == ENODEV) {
            struct stat st;
            if (stat(path.c_str(), &st) == 0 && !S_ISREG(st.st_mode)) {
                errno = EINVAL;
                return -3;
            }
        }
        errno = err;
        return -1;
    }
    struct stat st;
    if (fstat(fd, &st) != 0) {
        int err = errno;
        close(fd);
        errno = err;
        return -1;
    }
    if (!S_ISREG(st.st_mode)) {
        close(fd);
        errno = EINVAL;
        return -3;
    }
    std::pair<dev_t, ino_t> id(st.st_dev, st.st_ino);
    if ((skip_lock != nullptr && lock_holds_inode(*skip_lock, lock_op, st.st_dev, st.st_ino)) ||
        std::find(seen_inodes.begin(), seen_inodes.end(), id) != seen_inodes.end()) {
        close(fd);
        return 1;
    }
    if (flock_fn(fd, lock_op | LOCK_NB) != 0) {
        int err = errno;
        close(fd);
        errno = err;
        return (err == EWOULDBLOCK || err == EAGAIN) ? -2 : -1;
    }
    if (lock_op == LOCK_EX && !guard_base.empty()) {
        int gr = check_lower_guard_for_writer(guard_base, st.st_dev, st.st_ino);
        if (gr != 0) {
            int err = errno;
            close(fd);
            errno = err;
            return gr;
        }
    }
    seen_inodes.push_back(id);
    fd_out = fd;
    return 0;
}

static std::vector<std::string> canonical_sorted_paths(const std::vector<std::string> &raw) {
    std::vector<std::string> out;
    out.reserve(raw.size());
    for (const auto &p : raw) {
        std::string cp = overlaybd_canonicalize_path(p);
        if (!cp.empty())
            out.push_back(std::move(cp));
    }
    std::sort(out.begin(), out.end());
    out.erase(std::unique(out.begin(), out.end()), out.end());
    return out;
}

void UblkRwLock::handoff_after_snapshot(UblkRwLock &next,
                                        const std::string &new_cfg_json,
                                        int (*flock_fn)(int, int)) {
    if (flock_fn == nullptr)
        flock_fn = ::flock;
    auto lower_paths = canonical_sorted_paths(ublk_config_lower_paths(new_cfg_json));
    std::vector<std::pair<dev_t, ino_t>> lower_inodes;
    bool lower_stat_failed = false;
    for (const auto &lp : lower_paths) {
        struct stat st;
        if (stat(lp.c_str(), &st) == 0) {
            if (S_ISREG(st.st_mode))
                lower_inodes.emplace_back(st.st_dev, st.st_ino);
        } else if (errno != ENOENT && errno != ENOTDIR) {
            LOG_ERROR("stat(`) failed during snapshot lock handoff (`); retaining pre-commit guards",
                      lp.c_str(), strerror(errno));
            lower_stat_failed = true;
        }
    }
    // Transfer pre-commit inode lower guards (already holding confirmed
    // LOCK_SH before commit) for the sealed lower before downgrading data fds.
    for (auto &g : next.lower_guards) {
        if (g.fd < 0)
            continue;
        std::pair<dev_t, ino_t> gid(g.dev, g.ino);
        if (lower_stat_failed ||
            std::find(lower_inodes.begin(), lower_inodes.end(), gid) != lower_inodes.end()) {
            lower_guards.push_back(g);
            g.fd = -1;
        }
    }
    // Downgrade the old upper data inode fd from LOCK_EX to LOCK_SH while its
    // path lock is still held. Confirmed LOCK_SH fds move to lower_inode_fds;
    // unconfirmed fds move to retained_fds so lock_holds_inode() never mistakes
    // them for confirmed LOCK_SH.
    for (int &fd : upper_inode_fds) {
        if (fd < 0)
            continue;
        if (lower_stat_failed) {
            retained_fds.push_back(fd);
            fd = -1;
            continue;
        }
        struct stat st;
        if (fstat(fd, &st) != 0) {
            LOG_ERROR("fstat failed during snapshot lock handoff (`); retaining fd",
                      strerror(errno));
            retained_fds.push_back(fd);
            fd = -1;
            continue;
        }
        std::pair<dev_t, ino_t> id(st.st_dev, st.st_ino);
        if (std::find(lower_inodes.begin(), lower_inodes.end(), id) != lower_inodes.end()) {
            if (flock_fn(fd, LOCK_SH | LOCK_NB) == 0) {
                lower_inode_fds.push_back(fd);
                fd = -1;
            } else {
                LOG_ERROR("failed to downgrade sealed upper inode lock to LOCK_SH (`); pre-commit inode guard remains active",
                          strerror(errno));
                retained_fds.push_back(fd);
                fd = -1;
            }
        }
    }
    // Swap soon-to-be-discarded upper inode fds into next before the defensive
    // loop so lock_holds_inode(*this, ...) only sees confirmed locks.
    upper_inode_fds.swap(next.upper_inode_fds);
    // Defensive: ensure any newly-referenced lower without a confirmed LOCK_SH
    // data fd acquires one before releasing old upper path locks.
    std::vector<std::pair<dev_t, ino_t>> seen;
    for (const auto &lp : lower_paths) {
        int lfd = -1;
        int ir = acquire_inode_lock(lp, LOCK_SH, false, "", this, seen, lfd, flock_fn);
        if (ir == 0 && lfd >= 0) {
            lower_inode_fds.push_back(lfd);
        } else if (ir < 0) {
            LOG_ERROR("failed to acquire shared lock on lower ` after snapshot: `",
                      lp.c_str(), strerror(errno));
        }
    }
    upper_path_fds.swap(next.upper_path_fds);
    locked_upper_keys.swap(next.locked_upper_keys);
}

static int acquire_upper_path_locks(const std::vector<std::string> &canonical_paths,
                                    const std::string &base,
                                    const UblkRwLock *skip_held,
                                    UblkRwLock &out_lock) {
    std::vector<std::pair<dev_t, ino_t>> seen_inodes;
    for (const auto &cp : canonical_paths) {
        if (skip_held != nullptr &&
            std::find(skip_held->locked_upper_keys.begin(),
                      skip_held->locked_upper_keys.end(),
                      cp) != skip_held->locked_upper_keys.end())
            continue;
        std::string ldir = base + "/upper_locks/" + ublk_image_cache_key(cp);
        int pfd = -1;
        int r = lock_dir(ldir, pfd);
        if (r != 0) {
            if (r == -2) {
                LOG_ERROR("writable upper file ` already locked (`/.lock)",
                          cp.c_str(), ldir.c_str());
            }
            out_lock.reset();
            return r;
        }
        out_lock.upper_path_fds.push_back(pfd);
        out_lock.locked_upper_keys.push_back(cp);

        // If the backing file already exists, also lock its inode directly so
        // mounts referencing it via hardlinks or other cache dirs are excluded.
        int ifd = -1;
        int ir = acquire_inode_lock(cp, LOCK_EX, false, base, skip_held, seen_inodes, ifd);
        if (ir < 0) {
            int saved_errno = errno;
            if (ir == -2) {
                LOG_ERROR("writable upper file ` inode is already locked", cp.c_str());
            } else if (ir == -3) {
                LOG_ERROR("writable upper path ` is not a regular file", cp.c_str());
            } else {
                LOG_ERROR("failed locking upper inode `: `", cp.c_str(), strerror(saved_errno));
            }
            out_lock.reset();
            errno = saved_errno;
            return ir;
        }
        if (ir == 0 && ifd >= 0)
            out_lock.upper_inode_fds.push_back(ifd);
    }
    return 0;
}

static int acquire_lower_shared_locks(const std::string &image_json, UblkRwLock &lock) {
    auto lower_paths = canonical_sorted_paths(ublk_config_lower_paths(image_json));
    std::vector<std::pair<dev_t, ino_t>> seen_inodes;
    for (const auto &lp : lower_paths) {
        int lfd = -1;
        int ir = acquire_inode_lock(lp, LOCK_SH, false, "", nullptr, seen_inodes, lfd);
        if (ir < 0) {
            int saved_errno = errno;
            if (ir == -2) {
                LOG_ERROR("lower file ` is locked exclusively by another writer", lp.c_str());
            } else if (ir == -3) {
                LOG_ERROR("lower path ` is not a regular file", lp.c_str());
            } else {
                LOG_ERROR("failed locking lower file `: `", lp.c_str(), strerror(saved_errno));
            }
            errno = saved_errno;
            return ir;
        }
        if (ir == 0 && lfd >= 0)
            lock.lower_inode_fds.push_back(lfd);
    }
    return 0;
}

int ublk_acquire_rw_lock(const std::string &image_config_path,
                         const std::string &image_json,
                         const std::string &cache_dir, UblkRwLock &lock,
                         bool lock_config) {
    lock.reset();
    auto upper_paths = canonical_sorted_paths(ublk_config_upper_paths(image_json));
    if (!upper_paths.empty()) {
        std::string base =
            cache_dir.empty() ? "/opt/overlaybd/ublk_cache" : cache_dir;
        if (lock_config) {
            char resolved[PATH_MAX];
            if (realpath(image_config_path.c_str(), resolved) == nullptr) {
                LOG_ERROR("realpath(`) failed: `", image_config_path.c_str(),
                          strerror(errno));
                return -1;
            }
            std::string inst0 = base + "/" + ublk_image_cache_key(resolved) + "/inst0";
            int r = lock_dir(inst0, lock.config_lock_fd);
            if (r == -2) {
                LOG_ERROR("writable image ` already mounted (another daemon or CLI "
                          "process holds `/.lock)",
                          resolved, inst0.c_str());
                return -2;
            }
            if (r != 0)
                return -1;
        }
        int ur = acquire_upper_path_locks(upper_paths, base, nullptr, lock);
        if (ur != 0)
            return ur;
    }
    int lr = acquire_lower_shared_locks(image_json, lock);
    if (lr != 0) {
        lock.reset();
        return lr;
    }
    return 0;
}

int ublk_acquire_snapshot_upper_locks(const std::string &new_cfg_json,
                                      const std::string &cache_dir,
                                      const UblkRwLock &current_lock,
                                      UblkRwLock &next_lock) {
    next_lock.reset();
    auto upper_paths = canonical_sorted_paths(ublk_config_upper_paths(new_cfg_json));
    if (upper_paths.empty())
        return 0; // let create_snapshot() report 400 for invalid/RO configs
    // Reject snapshot configs whose new upper aliases an active lower of this
    // device (or a lower in the request itself) as invalid config (-3 / 400)
    // rather than external lock contention (-2 / 409).
    auto lower_paths = canonical_sorted_paths(ublk_config_lower_paths(new_cfg_json));
    for (const auto &up : upper_paths) {
        if (std::find(lower_paths.begin(), lower_paths.end(), up) != lower_paths.end()) {
            LOG_ERROR("snapshot upper path ` aliases a lower layer", up.c_str());
            errno = EINVAL;
            return -3;
        }
        struct stat st;
        if (stat(up.c_str(), &st) == 0 && S_ISREG(st.st_mode)) {
            bool aliases_own_lower =
                fds_hold_inode(current_lock.lower_inode_fds, st.st_dev, st.st_ino);
            for (const auto &g : current_lock.lower_guards) {
                if (g.fd >= 0 && g.dev == st.st_dev && g.ino == st.st_ino) {
                    aliases_own_lower = true;
                    break;
                }
            }
            if (aliases_own_lower) {
                LOG_ERROR("snapshot upper file ` aliases an active lower inode", up.c_str());
                errno = EINVAL;
                return -3;
            }
        }
    }
    std::string base =
        cache_dir.empty() ? "/opt/overlaybd/ublk_cache" : cache_dir;
    return acquire_upper_path_locks(upper_paths, base, &current_lock, next_lock);
}

int ublk_lock_existing_upper_inodes(const std::string &image_json,
                                    const std::string &cache_dir,
                                    UblkRwLock &lock, bool require_all) {
    auto upper_paths = canonical_sorted_paths(ublk_config_upper_paths(image_json));
    std::string base =
        cache_dir.empty() ? "/opt/overlaybd/ublk_cache" : cache_dir;
    std::vector<std::pair<dev_t, ino_t>> seen_inodes;
    for (const auto &cp : upper_paths) {
        int ifd = -1;
        int ir = acquire_inode_lock(cp, LOCK_EX, require_all, base, &lock, seen_inodes, ifd);
        if (ir < 0) {
            int saved_errno = errno;
            if (ir == -2) {
                LOG_ERROR("writable upper file ` inode is already locked", cp.c_str());
            } else if (ir == -3) {
                LOG_ERROR("writable upper path ` is not a regular file", cp.c_str());
            } else {
                LOG_ERROR("failed locking upper inode `: `", cp.c_str(), strerror(saved_errno));
            }
            errno = saved_errno;
            return ir;
        }
        if (ir == 0 && ifd >= 0)
            lock.upper_inode_fds.push_back(ifd);
    }
    return 0;
}

int ublk_prepare_snapshot_lower_guards(const UblkRwLock &current_lock,
                                       const std::string &cache_dir,
                                       UblkRwLock &next_lock) {
    std::string base =
        cache_dir.empty() ? "/opt/overlaybd/ublk_cache" : cache_dir;
    std::vector<std::pair<dev_t, ino_t>> seen;
    std::vector<UblkRwLock::LowerGuard> staged;
    auto close_staged = [&]() {
        for (auto &g : staged) {
            if (g.fd >= 0)
                close(g.fd);
        }
        staged.clear();
    };
    for (int fd : current_lock.upper_inode_fds) {
        if (fd < 0)
            continue;
        struct stat st;
        if (fstat(fd, &st) != 0) {
            int saved = errno;
            LOG_ERROR("fstat failed preparing snapshot lower guard: `", strerror(saved));
            close_staged();
            errno = saved;
            return -1;
        }
        std::pair<dev_t, ino_t> id(st.st_dev, st.st_ino);
        if (std::find(seen.begin(), seen.end(), id) != seen.end())
            continue;
        seen.push_back(id);
        int gfd = -1;
        int gr = acquire_lower_guard_shared(base, st.st_dev, st.st_ino, gfd);
        if (gr != 0) {
            int saved = errno;
            LOG_ERROR("failed acquiring pre-commit lower guard for inode `:`: `",
                      (unsigned long long)st.st_dev, (unsigned long long)st.st_ino,
                      strerror(saved));
            close_staged();
            errno = saved;
            return gr;
        }
        staged.push_back({st.st_dev, st.st_ino, gfd});
    }
    for (const auto &g : staged)
        next_lock.lower_guards.push_back(g);
    return 0;
}

// ---------------------------------------------------------------------------
// raw ublk control commands
// ---------------------------------------------------------------------------
// libublksrv v1.7 wraps GET_FEATURES but not UPDATE_SIZE, and its generic
// sender is private -- so send the uring_cmd ourselves on a throwaway ring
// against /dev/ublk-control, assembled exactly like ublksrv_ctrl_init_cmd
// (SQE128, payload at sqe->addr3, cmd op at sqe->off). Resize is rare, the
// per-call ring setup cost is irrelevant.
static int ublk_raw_ctrl(uint32_t cmd_op, int dev_id, uint64_t data0, void *buf,
                         uint16_t len) {
    int cfd = open(UBLK_CONTROL_DEV, O_RDWR);
    if (cfd < 0)
        return -errno;
    struct io_uring ring;
    struct io_uring_params p;
    memset(&p, 0, sizeof(p));
    p.flags = IORING_SETUP_SQE128;
    int ret = io_uring_queue_init_params(4, &ring, &p);
    if (ret < 0) {
        close(cfd);
        return ret;
    }
    struct io_uring_sqe *sqe = io_uring_get_sqe(&ring);
    memset(sqe, 0, 128); // SQE128 slot
    sqe->fd = cfd;
    sqe->opcode = IORING_OP_URING_CMD;
    *(uint32_t *)&sqe->off = cmd_op; // ublksrv_set_sqe_cmd_op equivalent
    struct ublksrv_ctrl_cmd *cmd = (struct ublksrv_ctrl_cmd *)&sqe->addr3;
    cmd->dev_id = dev_id;
    cmd->queue_id = (uint16_t)-1;
    cmd->data[0] = data0;
    cmd->addr = (uint64_t)buf;
    cmd->len = len;
    do {
        ret = io_uring_submit_and_wait(&ring, 1);
    } while (ret == -EINTR);
    if (ret >= 0) {
        struct io_uring_cqe *cqe = nullptr;
        ret = io_uring_peek_cqe(&ring, &cqe);
        if (ret == 0) {
            ret = cqe->res;
            io_uring_cqe_seen(&ring, cqe);
        }
    }
    io_uring_queue_exit(&ring);
    close(cfd);
    return ret;
}

static int ublk_raw_ctrl_cmd(uint32_t cmd_op, int dev_id, uint64_t data0) {
    return ublk_raw_ctrl(cmd_op, dev_id, data0, nullptr, 0);
}

static int ublk_raw_ctrl_cmd_buf(uint32_t cmd_op, int dev_id, void *buf, uint16_t len) {
    return ublk_raw_ctrl(cmd_op, dev_id, 0, buf, len);
}

// ioctl-encoded op first, legacy numeric opcode as fallback: backport
// kernels may predate UBLK_F_CMD_IOCTL_ENCODE and reject _IO*-encoded ops
static int ublk_ctrl_compat(uint32_t ioctl_op, uint32_t legacy_op, int dev_id,
                            uint64_t data0, void *buf, uint16_t len) {
    int r = ublk_raw_ctrl(ioctl_op, dev_id, data0, buf, len);
    if (r == -EOPNOTSUPP || r == -EINVAL || r == -ENOTTY)
        r = ublk_raw_ctrl(legacy_op, dev_id, data0, buf, len);
    return r;
}

int ublk_kernel_get_dev_info(int dev_id, UblkKernelDevInfo &info) {
    struct ublksrv_ctrl_dev_info raw;
    memset(&raw, 0, sizeof(raw));
    int r = ublk_ctrl_compat(UBLK_U_CMD_GET_DEV_INFO, UBLK_CMD_GET_DEV_INFO, dev_id,
                             0, &raw, sizeof(raw));
    if (r < 0)
        return r;
    info.dev_id = raw.dev_id;
    info.owner_pid = raw.ublksrv_pid;
    info.state = raw.state;
    info.flags = raw.flags;
    return 0;
}

int ublk_kernel_stop_dev(int dev_id) {
    return ublk_ctrl_compat(UBLK_U_CMD_STOP_DEV, UBLK_CMD_STOP_DEV, dev_id, 0,
                            nullptr, 0);
}

int ublk_kernel_del_dev(int dev_id) {
    return ublk_ctrl_compat(UBLK_U_CMD_DEL_DEV, UBLK_CMD_DEL_DEV, dev_id, 0,
                            nullptr, 0);
}

// UBLK_F_UPDATE_SIZE support, probed once per process (GET_FEATURES itself
// is 6.5+; on kernels without it the probe fails -> no support)
static bool kernel_supports_update_size() {
    static int cached = -1;
    if (cached < 0) {
        uint64_t features = 0;
        int r = ublk_raw_ctrl_cmd_buf(UBLK_U_CMD_GET_FEATURES, -1, &features,
                                      sizeof(features));
        cached = (r >= 0 && (features & UBLK_F_UPDATE_SIZE)) ? 1 : 0;
        if (!cached)
            LOG_WARN("UBLK_F_UPDATE_SIZE unavailable (probe `), online resize disabled", r);
    }
    return cached == 1;
}

int UblkDevice::resize(uint64_t new_size_bytes, bool resize_fs, std::string &err) {
    if (!writable()) {
        err = "device is read-only; resize applies to writable images only";
        return -3;
    }
    struct stat st;
    if (file_->get_base()->fstat(&st) != 0) {
        err = "cannot read the current image size";
        return -1;
    }
    uint64_t current = (uint64_t)st.st_size;
    if (new_size_bytes < current ||
        (new_size_bytes == current && new_size_bytes <= image_size())) {
        err = "new size must be larger than the current " +
              std::to_string(current >> 30) + " GiB (only growing is supported)";
        return -3;
    }
    if (!kernel_supports_update_size()) {
        err = "kernel lacks UBLK_F_UPDATE_SIZE (mainline >= 6.11 required)";
        return -2;
    }
    // image layer first (and ext4 if asked): on failure nothing changed
    if (file_->resize(new_size_bytes, resize_fs) != 0) {
        err = "image resize failed (see the overlaybd log)";
        return -1;
    }
    // then tell the kernel; sectors of 512
    int r = ublk_raw_ctrl_cmd(UBLK_U_CMD_UPDATE_SIZE, dev_id_, new_size_bytes >> 9);
    if (r < 0) {
        err = "UBLK_U_CMD_UPDATE_SIZE failed (" + std::to_string(r) +
              "); image already grown, kernel size unchanged";
        return -1;
    }
    file_->num_lbas = new_size_bytes / file_->block_size;
    LOG_INFO("resized /dev/ublkb` to ` bytes (resize_fs=`)", dev_id_, new_size_bytes,
             resize_fs);
    return 0;
}

int UblkDevice::snapshot(const std::string &new_config_path,
                         const std::string &new_config_bytes,
                         const std::function<int()> &before_commit,
                         std::string &err) {
    if (!writable()) {
        err = "device is read-only; snapshot applies to writable images only";
        return -3;
    }
    if (queue_exited_.load() || !queue_thread_.joinable()) {
        err = "device is not running";
        return -1;
    }
    auto req = std::make_shared<SnapshotRequest>();
    req->config_path = new_config_path;
    req->config_bytes = new_config_bytes;
    req->before_commit = before_commit;
    {
        std::lock_guard<std::mutex> g(snapshot_mtx_);
        if (snapshot_closed_ || queue_exited_.load()) {
            err = "device is not running";
            return -1;
        }
        if (snapshot_pending_ != nullptr) {
            err = "another snapshot is already pending";
            return -4;
        }
        snapshot_pending_ = req;
    }
    if (swap_efd_ >= 0) {
        uint64_t one = 1;
        ssize_t n = write(swap_efd_, &one, sizeof(one));
        (void)n;
    }
    if (req->done.wait(1, 30UL * 1000 * 1000) != 0) {
        bool retracted = false;
        {
            std::lock_guard<std::mutex> g(snapshot_mtx_);
            if (snapshot_pending_ == req) {
                snapshot_pending_.reset();
                retracted = true;
            }
        }
        if (retracted) {
            err = "snapshot timed out waiting for in-flight I/O to drain";
            return -1;
        }
        // Queue thread already claimed req and is running create_snapshot();
        // wait until completion so the caller does not clear DevState early.
        req->done.wait(1);
    }
    if (req->ret == 0) {
        LOG_INFO("snapshotted /dev/ublkb` with config `", dev_id_,
                 new_config_path.c_str());
        return 0;
    }
    int e = req->saved_errno;
    err = "snapshot failed";
    if (e != 0) {
        err += " (";
        err += strerror(e);
        err += ")";
    }
    if (e == EINVAL || e == ENOENT || e == ENOTDIR || e == EISDIR ||
        e == ENOTSUP || e == EROFS || e == EXDEV)
        return -3;
    if (e == EEXIST || e == EBUSY)
        return -4;
    return -1;
}

uint64_t UblkDevice::dev_sectors() const {
    return image_size() >> 9;
}

uint32_t UblkDevice::block_size() const {
    return file_ != nullptr ? file_->block_size : 0;
}

// See the header for the concurrency argument. The wait is bounded because a
// wedged queue thread must not hang a control request; on timeout the request
// is retracted and the caller keeps its new objects (and should drop the
// device instead of reusing it).
int UblkDevice::swap_image(ImageFile *new_file, ImageFileTarget *new_target,
                           ImageFile **old_file, ImageFileTarget **old_target) {
    if (queue_exited_.load() || !queue_thread_.joinable()) {
        LOG_ERROR("cannot swap image on a stopped device");
        return -1;
    }
    SwapRequest req;
    req.new_target = new_target;
    SwapRequest *expected = nullptr;
    if (!swap_pending_.compare_exchange_strong(expected, &req)) {
        LOG_ERROR("another image swap is already pending");
        return -1;
    }
    // wake the queue loop now instead of waiting out its ring-fd timeout
    if (swap_efd_ >= 0) {
        uint64_t one = 1;
        ssize_t n = write(swap_efd_, &one, sizeof(one));
        (void)n;
    }
    // the queue loop wakes at least once per second even when idle
    if (req.done.wait(1, 3UL * 1000 * 1000) != 0 || !req.applied) {
        // retract: only safe while the queue thread has not taken it
        SwapRequest *mine = &req;
        if (swap_pending_.compare_exchange_strong(mine, nullptr)) {
            LOG_ERROR("image swap timed out, request retracted");
            return -1;
        }
        // raced with the queue thread applying it: wait a little more
        if (req.done.wait(1, 1UL * 1000 * 1000) != 0 || !req.applied) {
            LOG_ERROR("image swap timed out after retraction race");
            return -1;
        }
    }
    *old_target = static_cast<ImageFileTarget *>(req.old_target);
    *old_file = file_;
    file_ = new_file;
    target_ = new_target;
    return 0;
}

int UblkDevice::start(const UblkDeviceOpts &opts) {
    if (imgservice_ == nullptr) {
        LOG_ERROR("no ImageService bound (daemon must inject one)");
        return -1;
    }
    std::string daemon_cfg_json;
    if (!owns_service_) {
        if (overlaybd_read_config_file(opts.image_config_path, daemon_cfg_json) != 0) {
            int e = errno;
            last_error_ = "cannot read image config " + opts.image_config_path + ": " +
                          strerror(e);
            LOG_ERROR("`", last_error_.c_str());
            return (e == EINVAL || e == ENOENT || e == ENOTDIR || e == EISDIR) ? -3 : -1;
        }
        int lr = ublk_acquire_rw_lock(opts.image_config_path, daemon_cfg_json,
                                      opts.cache_dir, rw_lock_, true);
        if (lr != 0)
            return lr; // -2 on contention, -1 on error
    }
    const std::string &cfg_json = owns_service_ ? cli_image_json_ : daemon_cfg_json;
    // registration tag: ImageService keys its device table by this string,
    // so it must be unique. CLI: pid alone (one device per process, matches
    // the log tag). Daemon: many devices share the pid, append a sequence --
    // a colliding tag fails the second create_image_file outright
    // (register_image_file: "dev id exists").
    std::string dev_tag = "ublk-" + std::to_string(getpid());
    if (!owns_service_) {
        static std::atomic<int> seq{0};
        dev_tag += "-" + std::to_string(seq.fetch_add(1));
    }
    // open the image before anything ublk-related: dev_size is needed by
    // init_tgt, and a broken config must fail the add command, not the device
    file_ = imgservice_->create_image_file(opts.image_config_path.c_str(), dev_tag,
                                           &cfg_json);
    if (file_ == nullptr) {
        rw_lock_.reset();
        last_error_ = "failed to open image " + opts.image_config_path +
                      " (bad image config or unreachable layer files)";
        LOG_ERROR("failed to open image `", opts.image_config_path.c_str());
        return -1;
    }
    int ir = ublk_lock_existing_upper_inodes(cfg_json, opts.cache_dir, rw_lock_, true);
    if (ir != 0) {
        delete file_;
        file_ = nullptr;
        rw_lock_.reset();
        last_error_ = (ir == -2) ? "writable upper layer is already locked"
                                 : "failed to lock upper layer files";
        return ir;
    }
    target_ = new ImageFileTarget(file_);

    // probe once, main-thread serialized, before any queue thread exists
    ring_flags_ = probe_queue_ring_flags();
    // swap wakeup channel; harmless if the device is never hot-swapped
    if (swap_efd_ < 0) {
        swap_efd_ = eventfd(0, EFD_CLOEXEC);
        if (swap_efd_ < 0)
            LOG_WARN("eventfd for hot-swap wakeup unavailable: `", strerror(errno));
    }

    struct ublksrv_dev_data data;
    memset(&data, 0, sizeof(data));
    data.dev_id = opts.dev_id;
    data.max_io_buf_bytes = 512 * 1024;
    data.nr_hw_queues = 1; // v1: single queue, one event-loop thread
    data.queue_depth = (unsigned short)opts.queue_depth;
    data.tgt_type = "overlaybd";
    data.tgt_ops = &obd_tgt_type;
    data.run_dir = OVERLAYBD_UBLK_RUN_DIR;
    // request online-resize capability when the kernel has it (the
    // UPDATE_SIZE command only works on devices created with the flag)
    data.flags = kernel_supports_update_size() ? UBLK_F_UPDATE_SIZE : 0;

    ctrl_dev_ = ublksrv_ctrl_init(&data);
    if (ctrl_dev_ == nullptr) {
        LOG_ERROR("ublksrv_ctrl_init failed");
        cleanup_failed_start(false);
        return -1;
    }
    // route the owning device into libublksrv callbacks (obd_init_tgt)
    ublksrv_ctrl_set_priv_data(ctrl_dev_, this);

    int ret = ublksrv_ctrl_add_dev(ctrl_dev_);
    if (ret < 0) {
        LOG_ERROR("ublksrv_ctrl_add_dev failed: `", ret);
        last_error_ = "UBLK ADD_DEV failed (" + std::to_string(ret) +
                      "); requested dev id busy or kernel refused";
        cleanup_failed_start(false);
        return -1;
    }
    dev_id_ = ublksrv_ctrl_get_dev_info(ctrl_dev_)->dev_id;

    ret = ublksrv_ctrl_get_affinity(ctrl_dev_);
    if (ret < 0)
        LOG_WARN("ublksrv_ctrl_get_affinity failed: `", ret);

    dev_ = ublksrv_dev_init(ctrl_dev_);
    if (dev_ == nullptr) {
        LOG_ERROR("ublksrv_dev_init failed");
        cleanup_failed_start(true);
        return -1;
    }

    {
        std::lock_guard<std::mutex> g(snapshot_mtx_);
        snapshot_closed_ = false;
    }
    photon::semaphore queue_started;
    int queue_init_ret = -1;
    queue_thread_ = std::thread(&UblkDevice::queue_loop, this, dev_, &queue_started,
                                &queue_init_ret);
    queue_started.wait(1);
    if (queue_init_ret != 0) {
        queue_thread_.join();
        ublksrv_dev_deinit(dev_);
        dev_ = nullptr;
        last_error_ = "queue ring init failed (see overlaybd log / syslog)";
        cleanup_failed_start(true);
        return -1;
    }

    if (set_dev_parameters() != 0) {
        last_error_ = "setting device parameters failed (see overlaybd log)";
        ublksrv_ctrl_stop_dev(ctrl_dev_); // unblock the queue thread
        while (!queue_exited_.load())
            photon::thread_usleep(10 * 1000);
        queue_thread_.join();
        ublksrv_dev_deinit(dev_);
        dev_ = nullptr;
        cleanup_failed_start(true);
        return -1;
    }

    ret = ublksrv_ctrl_start_dev(ctrl_dev_, getpid());
    if (ret < 0) {
        LOG_ERROR("ublksrv_ctrl_start_dev failed: `", ret);
        ublksrv_ctrl_stop_dev(ctrl_dev_); // unblock the queue thread
        while (!queue_exited_.load())
            photon::thread_usleep(10 * 1000);
        queue_thread_.join();
        ublksrv_dev_deinit(dev_);
        dev_ = nullptr;
        cleanup_failed_start(true);
        return -1;
    }

    LOG_INFO("overlaybd-ublk device /dev/ublkb` ready, image: `", dev_id_,
             opts.image_config_path.c_str());
    return 0;
}

void UblkDevice::wait() {
    if (!queue_thread_.joinable())
        return;
    // photon-sleep instead of a bare join: photon coroutines of this thread
    // (signal handlers, daemon control requests) must keep getting scheduled
    while (!queue_exited_.load())
        photon::thread_usleep(200 * 1000);
    queue_thread_.join();
    if (dev_ != nullptr) {
        ublksrv_dev_deinit(dev_);
        dev_ = nullptr;
    }
}

void UblkDevice::teardown() {
    if (torn_down_)
        return;
    torn_down_ = true;
    if (ctrl_dev_ != nullptr) {
        if (stop_requested_ || !queue_exited_.load()) {
            ctrl_del_and_deinit();
        } else {
            // The queue died without stop() being called: an external actor
            // (the new `del`) stopped the device through /dev/ublk-control
            // and owns the DEL -- doing it here too would race. Just
            // release our ctrl handle and exit fast.
            LOG_INFO("externally stopped, leaving DEL_DEV to the external actor");
            ublksrv_ctrl_deinit(ctrl_dev_);
            ctrl_dev_ = nullptr;
        }
    }
    delete target_;
    target_ = nullptr;
    delete file_;
    file_ = nullptr;
    if (owns_service_)
        delete imgservice_;
    imgservice_ = nullptr;
    if (!patched_config_path_.empty()) {
        unlink(patched_config_path_.c_str());
        patched_config_path_.clear();
    }
    rw_lock_.reset();
}

int UblkDevice::run(const UblkDeviceOpts &opts, int ready_fd) {
    if (ublk_check_control_dev() != 0)
        return 1;
    mkdir(OVERLAYBD_UBLK_RUN_DIR, 0755); // pidfile dir for libublksrv

    if (init_service(opts) != 0) {
        notify_error(ready_fd, last_error_);
        return 1;
    }
    if (start(opts) != 0) {
        notify_error(ready_fd, last_error_);
        teardown();
        return 1;
    }
    notify_ready(ready_fd, dev_id_);
    wait();
    teardown();
    LOG_INFO("overlaybd-ublk exited");
    return 0;
}

// ---------------------------------------------------------------------------
// standalone-binary entry layer
// ---------------------------------------------------------------------------

// Signal routing for the one-device-per-process binary: POSIX handlers can't
// carry a closure, so the current device is parked in a file-scope pointer.
// This is entry-layer plumbing, not device state -- the daemon binary
// installs its own handler that walks its device table instead.
static UblkDevice *g_signal_device = nullptr;

static void stop_device_handler(int signal) {
    LOG_INFO("signal ` received, stopping ublk device", signal);
    if (g_signal_device != nullptr)
        g_signal_device->stop();
}

int run_ublk_device(const UblkDeviceOpts &opts, int ready_fd) {
    ImageConfigNS::GlobalConfig conf;
    conf.ParseJSON(opts.service_config_path.empty() ? "/etc/overlaybd/overlaybd.json"
                                                    : opts.service_config_path.c_str());
    auto ioengine = conf.ioEngine();
    if (ImageConfigNS::is_iouring_ioengine(ioengine))
        photon::init(photon::INIT_EVENT_IOURING | photon::INIT_EVENT_SIGNAL,
                     photon::INIT_IO_DEFAULT);
    else
        photon::init(photon::INIT_EVENT_DEFAULT, photon::INIT_IO_DEFAULT);
    photon::block_all_signal();
    photon::sync_signal(SIGTERM, &stop_device_handler);
    photon::sync_signal(SIGINT, &stop_device_handler);

    UblkDevice device;
    g_signal_device = &device;
    int ret = device.run(opts, ready_fd);
    g_signal_device = nullptr;
    return ret;
}
