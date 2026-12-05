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
#include "../path_resolve.h"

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

void UblkDevice::attach_tenant_lock(UblkRwLock &&lock) {
    tenant_lock_ = std::move(lock);
    has_tenant_lock_ = true;
}

void UblkDevice::detach_tenant_lock() {
    tenant_lock_.reset();
    has_tenant_lock_ = false;
}

int UblkDevice::lock_base_upper_inodes(const struct stat &data_st, const struct stat &idx_st,
                                       std::vector<std::string> *opened_keys_out) {
    return ublk_lock_open_upper_inodes(base_lock_, data_st, idx_st, opened_keys_out);
}

void UblkDevice::finalize_base_upper_locks(const std::string &image_json,
                                           const std::vector<std::string> &opened_upper_ino_keys) {
    ublk_finalize_rw_image_lock(image_json, base_lock_, opened_upper_ino_keys);
}

UblkDevice::~UblkDevice() {
    // safety net for the daemon path; the normal orders are run(), or
    // stop() -> wait() -> teardown() -- every step below is idempotent
    stop();
    wait();
    teardown();
    tenant_lock_.reset();
    base_lock_.reset();
    if (cache_lock_fd_ >= 0)
        close(cache_lock_fd_);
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
    photon::thread *loop_th = nullptr;
    bool wakeup_on_drain = false;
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

    ctx->inflight--;
    if (ctx->inflight == 0 && ctx->wakeup_on_drain && ctx->loop_th != nullptr) {
        ctx->wakeup_on_drain = false;
        photon::thread_interrupt(ctx->loop_th, EINTR);
    }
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
    std::atomic<int> refcount{2}; // 1 for swap_image(), 1 for queue_loop()
    std::atomic<bool> finished{false};
    bool applied = false;

    void release() {
        if (refcount.fetch_sub(1, std::memory_order_acq_rel) == 1)
            delete this;
    }
};

struct UblkDevice::SnapshotRequest {
    std::string req_json;
    photon::semaphore done;
    std::atomic<int> refcount{2}; // 1 for snapshot(), 1 for queue_loop()
    std::atomic<bool> finished{false};
    UblkLockGroup pending_upper_lock;
    UblkLockGroup pending_lower_lock;
    UblkHandoverScratch handover_scratch;
    int ret = -1;
    int err_no = 0;
    bool downgrade_failed = false;
    bool commit_phase = false;

    void release() {
        if (refcount.fetch_sub(1, std::memory_order_acq_rel) == 1)
            delete this;
    }
};

static int lock_dir_ofd(const std::string &dir, short lock_type, int &fd_out);
static std::string resolve_lock_root();

static int acquire_snapshot_commit_locks(UblkRwLock &rw,
                                         const ImageFile::SnapshotCommitInfo &info,
                                         UblkLockGroup &pending_upper,
                                         UblkLockGroup &pending_lower,
                                         std::vector<std::string> &final_upper_keys,
                                         std::vector<std::string> &final_lower_keys);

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
    // interrupt of this loop, so a posted swap or snapshot is picked up
    // immediately instead of after the next ring-fd timeout (see swap_efd_)
    photon::thread *loop_th = photon::CURRENT;
    ctx.loop_th = loop_th;
    bool waker_stop = false;
    bool in_control_op = false;
    photon::semaphore waker_done;
    photon::thread_create11([&] {
        while (!waker_stop) {
            if (photon::wait_for_fd_readable(swap_efd_, 200UL * 1000) == 0) {
                uint64_t v = 0;
                ssize_t n = read(swap_efd_, &v, sizeof(v));
                (void)n;
                if (!waker_stop && !in_control_op)
                    photon::thread_interrupt(loop_th, EINTR); // same vcpu
            }
        }
        waker_done.signal(1);
    });

    while (true) {
        // Pause reaping new CQEs while a live snapshot is waiting to drain
        // existing inflight I/O, so concurrent writes cannot starve restack.
        if (snapshot_pending_.load(std::memory_order_acquire) != nullptr) {
            if (ctx.inflight > 0) {
                ctx.wakeup_on_drain = true;
                photon::thread_usleep(100UL * 1000);
                ctx.wakeup_on_drain = false;
            }
        } else {
            int ret = photon::wait_for_fd_readable(q->ring_ptr->ring_fd, 1000UL * 1000);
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
        }

        // hot-swap point: atomically claimed by this thread only while
        // no IO is in flight -- the dispatch target has no other reader
        if (ctx.inflight == 0 &&
            swap_pending_.load(std::memory_order_acquire) != nullptr) {
            SwapRequest *swap =
                swap_pending_.exchange(nullptr, std::memory_order_seq_cst);
            if (swap != nullptr) {
                swap->old_target = ctx.target;
                ctx.target = swap->new_target;
                swap->applied = true;
                swap->finished.store(true, std::memory_order_release);
                swap->done.signal(1);
                swap->release();
                LOG_INFO("ublk dev ` image hot-swapped", dev_id_);
            }
        }

        // live-snapshot point: executed on this thread only while inflight == 0
        // and no new CQEs are being reaped, guaranteeing zero concurrent I/O
        // against hybrid/sparse writes or LSMT restack. New upper inodes are
        // locked inside before_open_upper on the exact open fds BEFORE probing
        // or LSMT::open_file_rw(); remaining commit locks and handover scratch
        // buffers are prepared in before_commit BEFORE sealing/publishing, and
        // allocation-free lock handover runs right here independent of the
        // HTTP waiter's lifetime.
        if (ctx.inflight == 0 &&
            snapshot_pending_.load(std::memory_order_acquire) != nullptr) {
            SnapshotRequest *snap =
                snapshot_pending_.exchange(nullptr, std::memory_order_seq_cst);
            if (snap != nullptr) {
                in_control_op = true;
                errno = 0;
                bool did_commit = false;
                bool in_commit_phase = false;
                std::vector<std::string> final_upper_keys;
                std::vector<std::string> final_lower_keys;
                auto before_open_upper = [&](const struct stat &data_st,
                                             const struct stat &idx_st) -> int {
                    std::string lock_root = resolve_lock_root();
                    std::string keys[2] = {
                        lock_root + "/layer_locks/ino_" +
                            std::to_string(static_cast<uint64_t>(data_st.st_dev)) + "_" +
                            std::to_string(static_cast<uint64_t>(data_st.st_ino)),
                        lock_root + "/layer_locks/ino_" +
                            std::to_string(static_cast<uint64_t>(idx_st.st_dev)) + "_" +
                            std::to_string(static_cast<uint64_t>(idx_st.st_ino))
                    };
                    for (const auto &k : keys) {
                        // A snapshot's new upper must be distinct from the active
                        // old upper (active_rw_lock().upper_lock) and all lowers;
                        // only skip keys already locked by this snapshot request.
                        if (snap->pending_upper_lock.contains(k))
                            continue;
                        int fd = -1;
                        int r = lock_dir_ofd(k, F_WRLCK, fd);
                        if (r != 0) {
                            errno = (r == -2) ? EBUSY : (errno != 0 ? errno : EIO);
                            return -1;
                        }
                        snap->pending_upper_lock.add(k, fd, F_WRLCK);
                    }
                    return 0;
                };
                auto before_commit = [&](const ImageFile::SnapshotCommitInfo &info) -> int {
                    int lr = acquire_snapshot_commit_locks(
                        active_rw_lock(), info,
                        snap->pending_upper_lock, snap->pending_lower_lock,
                        final_upper_keys, final_lower_keys);
                    if (lr == 0) {
                        ublk_prepare_handover_scratch(
                            active_rw_lock(), snap->pending_upper_lock,
                            snap->pending_lower_lock, snap->handover_scratch);
                        in_commit_phase = true;
                    }
                    return lr;
                };
                snap->ret = file_->create_snapshot_from_bytes(
                    snap->req_json, before_commit, &did_commit, before_open_upper);
                snap->err_no = (snap->ret != 0) ? errno : 0;
                snap->commit_phase = in_commit_phase;
                if (snap->ret == 0 && did_commit) {
                    // ImageFile now owns the live F_WRLCK on the newly committed
                    // config inode; release the initial config inode lock so
                    // filesystem inode reuse across subsequent snapshots cannot
                    // self-conflict.
                    active_rw_lock().config_inode_lock.reset();
                    if (ublk_handover_snapshot_locks(
                            active_rw_lock(), final_upper_keys, final_lower_keys,
                            snap->pending_upper_lock, snap->pending_lower_lock,
                            snap->handover_scratch) != 0) {
                        int err_no = (errno != 0) ? errno : EIO;
                        LOG_ERROR("ublk dev ` snapshot committed, but failed to downgrade "
                                  "sealed lower lock to F_RDLCK: `",
                                  dev_id_, strerror(err_no));
                        snap->ret = -1;
                        snap->err_no = err_no;
                        snap->downgrade_failed = true;
                    }
                } else if (snap->ret == 0 && !did_commit) {
                    if (ublk_retry_pending_lower_downgrades(active_rw_lock()) != 0) {
                        int err_no = (errno != 0) ? errno : EIO;
                        LOG_ERROR("ublk dev ` retry downgrade of sealed lower lock failed: `",
                                  dev_id_, strerror(err_no));
                        snap->ret = -1;
                        snap->err_no = err_no;
                        snap->downgrade_failed = true;
                    }
                }
                in_control_op = false;
                snapshot_active_.store(false, std::memory_order_release);
                snap->finished.store(true, std::memory_order_release);
                snap->done.signal(1);
                snap->release();
            }
        }

        if ((ublksrv_queue_state(q) & UBLKSRV_QUEUE_STOPPING) && ctx.inflight == 0)
            break;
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
    // Dekker pair with swap_image() and snapshot(): publish queue_exited_
    // before draining pending requests using seq_cst so racing callers either
    // observe queue_exited_ == true after publishing or get signaled here.
    queue_exited_.store(true, std::memory_order_seq_cst);
    SwapRequest *swap =
        swap_pending_.exchange(nullptr, std::memory_order_seq_cst);
    if (swap != nullptr) {
        swap->applied = false;
        swap->finished.store(true, std::memory_order_release);
        swap->done.signal(1);
        swap->release();
    }
    SnapshotRequest *snap =
        snapshot_pending_.exchange(nullptr, std::memory_order_seq_cst);
    if (snap != nullptr) {
        snap->ret = -1;
        snap->err_no = ESHUTDOWN;
        snapshot_active_.store(false, std::memory_order_release);
        snap->finished.store(true, std::memory_order_release);
        snap->done.signal(1);
        snap->release();
    }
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

static std::string resolve_cache_base(const std::string &cache_base) {
    return cache_base.empty() ? "/opt/overlaybd/ublk_cache" : cache_base;
}

static std::string resolve_lock_root() {
    return OVERLAYBD_UBLK_LOCK_DIR;
}

// lock <dir>/.lock with flock_op (used strictly for per-cache-tree isolation):
// 0 = locked, -2 = busy (EWOULDBLOCK/EAGAIN), -1 = hard error
static int lock_dir_mode(const std::string &dir, int flock_op, int &fd_out) {
    if (mkdir_p(dir, 0755) != 0) {
        int saved = errno;
        fprintf(stderr, "overlaybd-ublk: cannot create %s: %s\n", dir.c_str(),
                strerror(saved));
        errno = saved;
        return -1;
    }
    std::string lock_path = dir + "/.lock";
    int fd = open(lock_path.c_str(), O_CREAT | O_RDWR | O_CLOEXEC, 0644);
    if (fd < 0) {
        int saved = errno;
        fprintf(stderr, "overlaybd-ublk: cannot open %s: %s\n", lock_path.c_str(),
                strerror(saved));
        errno = saved;
        return -1;
    }
    int fr;
    do {
        fr = flock(fd, flock_op | LOCK_NB);
    } while (fr != 0 && errno == EINTR);
    if (fr != 0) {
        int saved = errno;
        close(fd);
        errno = saved;
        return (saved == EWOULDBLOCK || saved == EAGAIN) ? -2 : -1;
    }
    fd_out = fd;
    return 0;
}

static int lock_dir(const std::string &dir, int &fd_out) {
    return lock_dir_mode(dir, LOCK_EX, fd_out);
}

// lock <dir>/.lock with Linux OFD lock (F_RDLCK or F_WRLCK) under the host-level
// lock root so all CLI and daemon processes coordinate regardless of --cache-dir
// and F_WRLCK -> F_RDLCK downgrades are atomic in the kernel.
// Returns 0 = locked, -2 = busy (EAGAIN/EWOULDBLOCK/EACCES), -1 = hard error.
static int lock_dir_ofd(const std::string &dir, short lock_type, int &fd_out) {
    if (mkdir_p(dir, 0755) != 0) {
        int saved = errno;
        fprintf(stderr, "overlaybd-ublk: cannot create %s: %s\n", dir.c_str(),
                strerror(saved));
        errno = saved;
        return -1;
    }
    std::string lock_path = dir + "/.lock";
    int fd = open(lock_path.c_str(), O_CREAT | O_RDWR | O_CLOEXEC, 0644);
    if (fd < 0) {
        int saved = errno;
        fprintf(stderr, "overlaybd-ublk: cannot open %s: %s\n", lock_path.c_str(),
                strerror(saved));
        errno = saved;
        return -1;
    }
    if (ublk_ofd_lock(fd, lock_type) != 0) {
        int saved = errno;
        close(fd);
        errno = saved;
        return (saved == EWOULDBLOCK || saved == EAGAIN || saved == EACCES) ? -2 : -1;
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
    // CLI run() has already resolved the canonical config path ONCE and
    // acquired base_lock_ (including legacy inst0 flock for RW images) before
    // reading preacquired_json_, so cache slot selection and start() share the
    // exact same canonical path and locked config snapshot.
    const std::string &resolved = preacquired_config_path_;
    if (resolved.empty() || !preacquired_base_lock_) {
        last_error_ = "internal error: CLI cache setup requires pre-acquired image lock";
        fprintf(stderr, "overlaybd-ublk: %s\n", last_error_.c_str());
        return -1;
    }
    bool writable = ublk_config_has_upper(preacquired_json_);

    std::string base = resolve_cache_base(opts.cache_dir);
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
        return r == 0 ? 0 : -1;
    }

    if (writable) {
        // base_lock_.legacy_config_lock already holds the exclusive flock on
        // <image_root>/inst0/.lock; create the cache subdirectories directly.
        std::string root = image_root + "/inst0";
        if (mkdir_p(root + "/registry_cache", 0755) != 0 ||
            mkdir_p(root + "/gzip_cache", 0755) != 0) {
            last_error_ = "cannot create cache directories under " + image_root;
            fprintf(stderr, "overlaybd-ublk: cannot create cache dir %s: %s\n",
                    root.c_str(), strerror(errno));
            return -1;
        }
        cache_root = root;
        return 0;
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
    imgservice_->on_switch_local_inode = &ublk_lock_local_inode_ro;
    imgservice_->on_lock_result_inode = &ublk_lock_local_inode_rw;
    imgservice_->on_lock_result_path = &ublk_lock_local_path_rw;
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
    tenant_lock_.reset();
    base_lock_.reset();
    preacquired_base_lock_ = false;
    preacquired_json_.clear();
    preacquired_config_path_.clear();
    dev_id_ = -1;
}

static int read_regular_file_internal(const std::string &path, std::string &out,
                                      std::string &err, struct stat *st_out,
                                      bool nofollow) {
    out.clear();
    int flags = O_RDONLY | O_NONBLOCK | O_CLOEXEC | (nofollow ? O_NOFOLLOW : 0);
    int fd = ::open(path.c_str(), flags);
    if (fd < 0) {
        int e = errno;
        if (nofollow && e == ELOOP) {
            err = "invalid config: symlink not allowed";
            return -3;
        }
        if (ublk_is_client_snapshot_errno(e)) {
            err = "invalid config: ";
            err += strerror(e);
            return -3;
        }
        err = "cannot open config: ";
        err += strerror(e);
        return -1;
    }
    struct stat st = {};
    if (::fstat(fd, &st) != 0) {
        int e = errno;
        ::close(fd);
        err = "cannot stat config: ";
        err += strerror(e);
        return -1;
    }
    if (!S_ISREG(st.st_mode) || st.st_size < 0 ||
        (uint64_t)st.st_size > (8UL << 20)) {
        ::close(fd);
        err = "invalid config: must be a regular file <= 8 MiB";
        return -3;
    }
    if (st_out != nullptr)
        *st_out = st;
    out.resize((size_t)st.st_size);
    size_t off = 0;
    while (off < out.size()) {
        ssize_t n = ::read(fd, &out[off], out.size() - off);
        if (n < 0 && errno == EINTR)
            continue;
        if (n <= 0) {
            ::close(fd);
            out.clear();
            err = "failed to read config";
            return -1;
        }
        off += (size_t)n;
    }
    ::close(fd);
    if (::memchr(out.data(), '\0', out.size()) != nullptr) {
        out.clear();
        err = "invalid config: contains embedded NUL byte";
        return -3;
    }
    return 0;
}

int ublk_read_regular_config_file(const std::string &path, std::string &out,
                                  std::string &err, struct stat *st_out) {
    return read_regular_file_internal(path, out, err, st_out, false);
}

int ublk_daemon_setup_cache(const std::string &cache_base,
                            const std::string &service_config_path,
                            std::string &patched_config, int &lock_fd) {
    std::string base = resolve_cache_base(cache_base);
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

static std::string make_dentry_lock_dir(const std::string &lock_root,
                                        uint64_t dir_dev, uint64_t dir_ino,
                                        const std::string &base) {
    std::string raw = std::to_string(dir_dev) + ":" + std::to_string(dir_ino) + "/" + base;
    return lock_root + "/layer_locks/dentry_" + ublk_image_cache_key(raw);
}

static std::string resolve_dentry_lock_dir(const std::string &lock_root,
                                           const std::string &path) {
    if (path.empty())
        return "";
    auto slash = path.find_last_of('/');
    std::string parent = (slash == std::string::npos)
                             ? std::string(".")
                             : (slash == 0 ? std::string("/") : path.substr(0, slash));
    std::string base = (slash == std::string::npos) ? path : path.substr(slash + 1);
    if (base.empty() || base == "." || base == "..")
        return "";
    struct stat dst = {};
    if (::stat(parent.c_str(), &dst) != 0 || !S_ISDIR(dst.st_mode))
        return "";
    return make_dentry_lock_dir(lock_root, static_cast<uint64_t>(dst.st_dev),
                                static_cast<uint64_t>(dst.st_ino), base);
}

static void append_dentry_lock_key(const std::string &lock_root,
                                   const std::string &path,
                                   std::vector<std::string> &dirs_out) {
    std::string key = resolve_dentry_lock_dir(lock_root, path);
    if (!key.empty())
        dirs_out.push_back(std::move(key));
}

static void append_layer_lock_keys(const std::string &base,
                                   const std::string &raw_path,
                                   std::vector<std::string> &dirs_out) {
    if (raw_path.empty())
        return;
    std::string canon = overlaybd_path::resolve_target_path(raw_path);
    if (!canon.empty()) {
        dirs_out.push_back(base + "/layer_locks/path_" + ublk_image_cache_key(canon));
        append_dentry_lock_key(base, canon, dirs_out);
    }
    struct stat st;
    if (stat(raw_path.c_str(), &st) == 0) {
        dirs_out.push_back(base + "/layer_locks/ino_" +
                           std::to_string(st.st_dev) + "_" +
                           std::to_string(st.st_ino));
    }
}

static void sort_unique_dirs(std::vector<std::string> &dirs) {
    std::sort(dirs.begin(), dirs.end());
    dirs.erase(std::unique(dirs.begin(), dirs.end()), dirs.end());
}

// Collect sorted, deduplicated host-level lock directories for a validated
// config's writable upper layer (F_WRLCK) and local lower layers (F_RDLCK).
// Always validates ImageConfig::is_valid() before calling RapidJSON typed
// getters so mistyped fields cannot abort the daemon.
static bool collect_upper_lock_dirs(const std::string &image_json,
                                    std::vector<std::string> &dirs_out) {
    dirs_out.clear();
    if (!ublk_config_has_upper(image_json))
        return false;
    ImageConfigNS::ImageConfig cfg;
    if (!cfg.ParseJSONStream(image_json) || !cfg.is_valid() ||
        !cfg.HasMember("upper"))
        return false;
    std::string lock_root = resolve_lock_root();
    auto upper = cfg.upper();
    for (const std::string &raw : {upper.data(), upper.index(), upper.target(), upper.gzipIndex()})
        append_layer_lock_keys(lock_root, raw, dirs_out);
    if (!upper.data().empty() && !upper.index().empty()) {
        append_layer_lock_keys(lock_root,
                               image_upper_stage_record_path(upper.data(), upper.index()),
                               dirs_out);
    }
    sort_unique_dirs(dirs_out);
    return !dirs_out.empty();
}

static bool collect_upper_path_lock_dirs(const std::string &image_json,
                                         std::vector<std::string> &dirs_out) {
    dirs_out.clear();
    if (!ublk_config_has_upper(image_json))
        return false;
    ImageConfigNS::ImageConfig cfg;
    if (!cfg.ParseJSONStream(image_json) || !cfg.is_valid() ||
        !cfg.HasMember("upper"))
        return false;
    std::string lock_root = resolve_lock_root();
    auto upper = cfg.upper();
    for (const std::string &raw : {upper.data(), upper.index(), upper.target(), upper.gzipIndex()}) {
        if (raw.empty())
            continue;
        std::string canon = overlaybd_path::resolve_target_path(raw);
        if (!canon.empty()) {
            dirs_out.push_back(lock_root + "/layer_locks/path_" + ublk_image_cache_key(canon));
            append_dentry_lock_key(lock_root, canon, dirs_out);
        }
    }
    if (!upper.data().empty() && !upper.index().empty()) {
        std::string stage = image_upper_stage_record_path(upper.data(), upper.index());
        std::string canon = overlaybd_path::resolve_target_path(stage);
        if (!canon.empty()) {
            dirs_out.push_back(lock_root + "/layer_locks/path_" + ublk_image_cache_key(canon));
            append_dentry_lock_key(lock_root, canon, dirs_out);
        }
    }
    sort_unique_dirs(dirs_out);
    return !dirs_out.empty();
}

static bool collect_lower_lock_dirs(const std::string &image_json,
                                    std::vector<std::string> &dirs_out) {
    dirs_out.clear();
    ImageConfigNS::ImageConfig cfg;
    if (!cfg.ParseJSONStream(image_json) || !cfg.is_valid() ||
        !cfg.HasMember("lowers"))
        return false;
    std::string lock_root = resolve_lock_root();
    for (auto &l : cfg.lowers()) {
        // Lock both the exact local file ImageFile::open_localfile() selects
        // (including lower.dir/overlaybd.commit, .commit, overlaybd.sealed)
        // and all candidate paths for lower.dir so active lowers cannot be
        // opened as a writable upper by another device. Background downloads
        // stage into unnamed O_TMPFILE (or O_EXCL fallback) and publish via
        // /proc/self/fd linkat.
        for (const std::string &cand : layer_local_file_candidates(l))
            append_layer_lock_keys(lock_root, cand, dirs_out);
        for (const std::string &raw : {l.targetFile(), l.gzipIndex()})
            append_layer_lock_keys(lock_root, raw, dirs_out);
    }
    sort_unique_dirs(dirs_out);
    return !dirs_out.empty();
}

static bool parse_u64_strict_ublk(const std::string &s, uint64_t &out) {
    if (s.empty())
        return false;
    uint64_t val = 0;
    for (char c : s) {
        if (c < '0' || c > '9')
            return false;
        uint64_t d = static_cast<uint64_t>(c - '0');
        if (val > (UINT64_MAX - d) / 10)
            return false;
        val = val * 10 + d;
    }
    out = val;
    return true;
}

static bool parse_undo_move_record(const std::string &record,
                                   std::string &data_path,
                                   std::string &move_to,
                                   bool *has_id = nullptr,
                                   uint64_t *dev_out = nullptr,
                                   uint64_t *ino_out = nullptr) {
    if (has_id)
        *has_id = false;
    auto path_end = record.find('\n');
    if (path_end == std::string::npos || path_end == 0)
        return false;
    auto move_end = record.find('\n', path_end + 1);
    if (move_end == std::string::npos)
        return false;
    data_path = record.substr(0, path_end);
    move_to = record.substr(path_end + 1, move_end - path_end - 1);
    if (data_path[0] != '/' || move_to.empty() || move_to[0] != '/')
        return false;
    if (move_end + 1 == record.size())
        return true; // legacy 2-line format
    auto id_end = record.find('\n', move_end + 1);
    if (id_end == std::string::npos || id_end + 1 != record.size())
        return false;
    std::string id_line = record.substr(move_end + 1, id_end - move_end - 1);
    auto colon = id_line.find(':');
    if (colon == std::string::npos)
        return false;
    uint64_t dev = 0, ino = 0;
    if (!parse_u64_strict_ublk(id_line.substr(0, colon), dev) ||
        !parse_u64_strict_ublk(id_line.substr(colon + 1), ino))
        return false;
    if (has_id)
        *has_id = true;
    if (dev_out)
        *dev_out = dev;
    if (ino_out)
        *ino_out = ino;
    return true;
}

int UblkDevice::reopen_placeholder_config(const std::string &ph_config,
                                          std::string &ph_json) {
    ph_json.clear();
    int fd = ::open(ph_config.c_str(), O_RDONLY | O_NONBLOCK | O_CLOEXEC);
    if (fd < 0)
        return -1;
    DEFER(::close(fd));
    struct stat st = {};
    if (::fstat(fd, &st) != 0 || !S_ISREG(st.st_mode) || st.st_size < 0 ||
        static_cast<uint64_t>(st.st_size) > (8UL << 20))
        return -1;
    std::string ino_dir =
        resolve_lock_root() + "/layer_locks/ino_" +
        std::to_string(static_cast<uint64_t>(st.st_dev)) + "_" +
        std::to_string(static_cast<uint64_t>(st.st_ino));
    if (base_lock_.config_inode_lock.entries.empty() ||
        base_lock_.config_inode_lock.entries[0].key != ino_dir) {
        int new_fd = -1;
        if (lock_dir_ofd(ino_dir, F_WRLCK, new_fd) != 0)
            return -1;
        base_lock_.config_inode_lock.reset();
        base_lock_.config_inode_lock.add(ino_dir, new_fd, F_WRLCK);
    }
    ph_json.resize(static_cast<size_t>(st.st_size));
    size_t off = 0;
    while (off < ph_json.size()) {
        ssize_t n = ::read(fd, &ph_json[off], ph_json.size() - off);
        if (n < 0 && errno == EINTR)
            continue;
        if (n <= 0) {
            ph_json.clear();
            return -1;
        }
        off += static_cast<size_t>(n);
    }
    if (::memchr(ph_json.data(), '\0', ph_json.size()) != nullptr) {
        ph_json.clear();
        return -1;
    }
    return 0;
}

int ublk_lock_local_inode_ro(uint64_t dev, uint64_t ino) {
    std::string dir = resolve_lock_root() + "/layer_locks/ino_" +
                      std::to_string(dev) + "_" + std::to_string(ino);
    int fd = -1;
    int r = lock_dir_ofd(dir, F_RDLCK, fd);
    if (r != 0) {
        errno = (r == -2) ? EBUSY : (errno != 0 ? errno : EIO);
        return -1;
    }
    return fd;
}

int ublk_lock_local_inode_rw(uint64_t dev, uint64_t ino) {
    std::string dir = resolve_lock_root() + "/layer_locks/ino_" +
                      std::to_string(dev) + "_" + std::to_string(ino);
    int fd = -1;
    int r = lock_dir_ofd(dir, F_WRLCK, fd);
    if (r != 0) {
        errno = (r == -2) ? EBUSY : (errno != 0 ? errno : EIO);
        return -1;
    }
    return fd;
}

int ublk_lock_local_path_rw(const std::string &canon_path, uint64_t dir_dev,
                            uint64_t dir_ino, const std::string &base,
                            int &path_fd_out, int &dentry_fd_out) {
    path_fd_out = -1;
    dentry_fd_out = -1;
    if (canon_path.empty() || base.empty()) {
        errno = EINVAL;
        return -1;
    }
    std::string lock_root = resolve_lock_root();
    std::string path_dir = lock_root + "/layer_locks/path_" + ublk_image_cache_key(canon_path);
    std::string dentry_dir = make_dentry_lock_dir(lock_root, dir_dev, dir_ino, base);
    // Lock in deterministic sorted order to prevent cross-process AB/BA deadlocks.
    const bool path_first = (path_dir <= dentry_dir);
    const std::string &first_dir = path_first ? path_dir : dentry_dir;
    const std::string &second_dir = path_first ? dentry_dir : path_dir;
    int first_fd = -1;
    int r1 = lock_dir_ofd(first_dir, F_WRLCK, first_fd);
    if (r1 != 0) {
        errno = (r1 == -2) ? EBUSY : (errno != 0 ? errno : EIO);
        return -1;
    }
    int second_fd = -1;
    int r2 = lock_dir_ofd(second_dir, F_WRLCK, second_fd);
    if (r2 != 0) {
        int saved = (r2 == -2) ? EBUSY : (errno != 0 ? errno : EIO);
        ::close(first_fd);
        errno = saved;
        return -1;
    }
    path_fd_out = path_first ? first_fd : second_fd;
    dentry_fd_out = path_first ? second_fd : first_fd;
    return 0;
}

int ublk_lock_open_upper_inodes(UblkRwLock &rw, const struct stat &data_st,
                                const struct stat &idx_st,
                                std::vector<std::string> *opened_keys_out) {
    std::string lock_root = resolve_lock_root();
    std::string keys[2] = {
        lock_root + "/layer_locks/ino_" +
            std::to_string(static_cast<uint64_t>(data_st.st_dev)) + "_" +
            std::to_string(static_cast<uint64_t>(data_st.st_ino)),
        lock_root + "/layer_locks/ino_" +
            std::to_string(static_cast<uint64_t>(idx_st.st_dev)) + "_" +
            std::to_string(static_cast<uint64_t>(idx_st.st_ino))
    };
    for (const auto &k : keys) {
        if (!rw.upper_lock.contains(k)) {
            int fd = -1;
            int r = lock_dir_ofd(k, F_WRLCK, fd);
            if (r != 0) {
                errno = (r == -2) ? EBUSY : (errno != 0 ? errno : EIO);
                return -1;
            }
            rw.upper_lock.add(k, fd, F_WRLCK);
        }
        if (opened_keys_out != nullptr && !ublk_lock_key_in_list(*opened_keys_out, k))
            opened_keys_out->push_back(k);
    }
    return 0;
}

static int acquire_missing_lock_dirs(const std::vector<std::string> &desired,
                                     const UblkLockGroup &already_held,
                                     short lock_type,
                                     UblkLockGroup &out_group) {
    for (const auto &dir : desired) {
        if (already_held.contains(dir) || out_group.contains(dir))
            continue;
        int fd = -1;
        int r = lock_dir_ofd(dir, lock_type, fd);
        if (r != 0) {
            out_group.reset();
            return r;
        }
        out_group.add(dir, fd, lock_type);
    }
    return 0;
}

// Host-level cross-process/in-process exclusion for writable images, pending
// snapshot recovery targets, resultFile protection, and shared lower protection.
// Locks the canonical config path BEFORE reading JSON so a concurrent snapshot
// cannot cause a stale config version to be opened as an old upper.
int ublk_acquire_rw_image_lock(const std::string &cache_base,
                               const std::string &image_config_path,
                               UblkRwLock &lock_out,
                               std::string *image_json_out,
                               std::string *resolved_path_out,
                               bool take_legacy_inst0_flock,
                               bool path_already_resolved) {
    lock_out.reset();
    if (image_json_out != nullptr)
        image_json_out->clear();
    if (resolved_path_out != nullptr)
        resolved_path_out->clear();
    std::string resolved;
    if (path_already_resolved) {
        if (image_config_path.empty() || image_config_path[0] != '/') {
            LOG_ERROR("invalid pre-resolved config path `", image_config_path.c_str());
            return -3;
        }
        resolved = image_config_path;
    } else {
        char buf[PATH_MAX];
        if (realpath(image_config_path.c_str(), buf) == nullptr) {
            int e = errno;
            LOG_ERROR("realpath(`) failed: `", image_config_path.c_str(),
                      strerror(e));
            return ublk_is_client_snapshot_errno(e) ? -3 : -1;
        }
        resolved = buf;
    }
    std::string lock_root = resolve_lock_root();
    std::string cfg_key = ublk_image_cache_key(resolved);

    // 1. Lock the canonical config path AND its layer_locks config/journal path
    //    keys (F_RDLCK first so concurrent RO opens succeed in parallel, while
    //    any active RW opener/snapshotter or resultFile path holder immediately
    //    blocks with -2 / HTTP 409).
    {
        std::vector<std::string> cfg_dirs;
        cfg_dirs.push_back(lock_root + "/config_locks/" + cfg_key);
        cfg_dirs.push_back(lock_root + "/layer_locks/path_" + cfg_key);
        std::string cfg_dentry = resolve_dentry_lock_dir(lock_root, resolved);
        if (cfg_dentry.empty()) {
            LOG_ERROR("cannot stat parent dir of config ` for dentry lock",
                      resolved.c_str());
            lock_out.reset();
            return -1;
        }
        cfg_dirs.push_back(std::move(cfg_dentry));
        // Reserve the real directory entries <resolved>.snapshot and
        // <resolved>.snapshot.undo directly (both path_* and parent-dir
        // (dev, ino) + basename dentry_*) without following a final symlink so
        // they match set_result_file() even across bind mounts without locking
        // unrelated symlink targets.
        for (const std::string &jpath :
             {resolved + ".snapshot", resolved + ".snapshot.undo"}) {
            cfg_dirs.push_back(lock_root + "/layer_locks/path_" +
                               ublk_image_cache_key(jpath));
            std::string jdentry = resolve_dentry_lock_dir(lock_root, jpath);
            if (jdentry.empty()) {
                LOG_ERROR("cannot stat parent dir of journal ` for dentry lock",
                          jpath.c_str());
                lock_out.reset();
                return -1;
            }
            cfg_dirs.push_back(std::move(jdentry));
        }
        sort_unique_dirs(cfg_dirs);
        int cr = acquire_missing_lock_dirs(cfg_dirs, UblkLockGroup{}, F_RDLCK,
                                           lock_out.config_lock);
        if (cr != 0) {
            if (cr == -2)
                LOG_ERROR("image ` (or its journal path) is currently locked for writing",
                          resolved.c_str());
            lock_out.reset();
            return cr == -2 ? -2 : -1;
        }
    }

    // Open resolved ONCE, lock the exact opened config inode in
    // config_inode_lock at `mode` BEFORE reading bytes from that same fd,
    // then read and validate the JSON bytes.
    auto read_and_lock_cfg = [&](short mode, std::string &json_out,
                                 ImageConfigNS::ImageConfig &cfg_out) -> int {
        json_out.clear();
        int fd = ::open(resolved.c_str(), O_RDONLY | O_NONBLOCK | O_CLOEXEC);
        if (fd < 0) {
            int e = errno;
            LOG_ERROR("open config ` failed: `", resolved.c_str(), strerror(e));
            return ublk_is_client_snapshot_errno(e) ? -3 : -1;
        }
        DEFER(::close(fd));
        struct stat st = {};
        if (::fstat(fd, &st) != 0) {
            LOG_ERROR("fstat config ` failed: `", resolved.c_str(), strerror(errno));
            return -1;
        }
        if (!S_ISREG(st.st_mode) || st.st_size < 0 ||
            (uint64_t)st.st_size > (8UL << 20)) {
            LOG_ERROR("invalid config `: must be a regular file <= 8 MiB", resolved.c_str());
            return -3;
        }
        std::string ino_dir =
            lock_root + "/layer_locks/ino_" +
            std::to_string(static_cast<uint64_t>(st.st_dev)) + "_" +
            std::to_string(static_cast<uint64_t>(st.st_ino));
        if (!lock_out.config_inode_lock.entries.empty() &&
            lock_out.config_inode_lock.entries[0].key == ino_dir) {
            if (lock_out.config_inode_lock.entries[0].mode != mode) {
                if (ublk_ofd_lock(lock_out.config_inode_lock.entries[0].fd, mode) != 0) {
                    int saved = errno;
                    if (saved == EWOULDBLOCK || saved == EAGAIN || saved == EACCES) {
                        LOG_ERROR("image config ` inode is locked by another device",
                                  resolved.c_str());
                        return -2;
                    }
                    return -1;
                }
                lock_out.config_inode_lock.entries[0].mode = mode;
            }
        } else {
            lock_out.config_inode_lock.reset();
            int ino_fd = -1;
            int cir = lock_dir_ofd(ino_dir, mode, ino_fd);
            if (cir != 0) {
                if (cir == -2)
                    LOG_ERROR("image config ` inode is locked by another device",
                              resolved.c_str());
                return cir == -2 ? -2 : -1;
            }
            lock_out.config_inode_lock.add(ino_dir, ino_fd, mode);
        }
        json_out.resize((size_t)st.st_size);
        size_t off = 0;
        while (off < json_out.size()) {
            ssize_t n = ::read(fd, &json_out[off], json_out.size() - off);
            if (n < 0 && errno == EINTR)
                continue;
            if (n <= 0) {
                json_out.clear();
                LOG_ERROR("failed to read config `", resolved.c_str());
                return -1;
            }
            off += (size_t)n;
        }
        if (::memchr(json_out.data(), '\0', json_out.size()) != nullptr) {
            json_out.clear();
            LOG_ERROR("invalid config `: contains embedded NUL byte", resolved.c_str());
            return -3;
        }
        if (!cfg_out.ParseJSONStream(json_out) || !cfg_out.is_valid() ||
            !cfg_out.has_layers()) {
            LOG_ERROR("invalid image config `", resolved.c_str());
            return -3;
        }
        return 0;
    };

    std::string image_json;
    ImageConfigNS::ImageConfig cfg;
    int rr = read_and_lock_cfg(F_RDLCK, image_json, cfg);
    if (rr != 0) {
        lock_out.reset();
        return rr;
    }

    bool writable = ublk_config_has_upper(image_json);
    if (writable) {
        // Upgrade ALL config_lock entries (config_locks + layer_locks path_*
        // for config/journals) from F_RDLCK -> F_WRLCK and (for mixed-version
        // compatibility) acquire legacy inst0 flock BEFORE the authoritative
        // locked re-read so neither a concurrent writer nor a legacy CLI can
        // race ahead of the final JSON bytes we open.
        for (auto &e : lock_out.config_lock.entries) {
            if (ublk_ofd_lock(e.fd, F_WRLCK) != 0) {
                int saved = errno;
                std::string busy_key = e.key;
                lock_out.reset();
                if (saved == EWOULDBLOCK || saved == EAGAIN || saved == EACCES) {
                    LOG_ERROR("writable image ` already mounted (holds `/.lock)",
                              resolved.c_str(), busy_key.c_str());
                    return -2;
                }
                return -1;
            }
            e.mode = F_WRLCK;
        }

        if (take_legacy_inst0_flock) {
            std::string inst0 = resolve_cache_base(cache_base) + "/" + cfg_key + "/inst0";
            int legacy_fd = -1;
            int lr = lock_dir(inst0, legacy_fd);
            if (lr != 0) {
                if (lr == -2)
                    LOG_ERROR("writable image ` already mounted by legacy CLI (holds `/.lock)",
                              resolved.c_str(), inst0.c_str());
                lock_out.reset();
                return lr == -2 ? -2 : -1;
            }
            lock_out.legacy_config_lock.add(inst0, legacy_fd, F_WRLCK);
        }

        ImageConfigNS::ImageConfig fresh_cfg;
        rr = read_and_lock_cfg(F_WRLCK, image_json, fresh_cfg);
        if (rr != 0) {
            lock_out.reset();
            return rr;
        }
        cfg.Swap(fresh_cfg);
        writable = ublk_config_has_upper(image_json);
        if (!writable) {
            // Config switched to RO before exclusive locks; release legacy
            // flock and downgrade config_lock + config_inode_lock to F_RDLCK.
            lock_out.legacy_config_lock.reset();
            for (auto &e : lock_out.config_lock.entries) {
                if (ublk_ofd_lock(e.fd, F_RDLCK) != 0) {
                    lock_out.reset();
                    return -1;
                }
                e.mode = F_RDLCK;
            }
            for (auto &e : lock_out.config_inode_lock.entries) {
                if (ublk_ofd_lock(e.fd, F_RDLCK) != 0) {
                    lock_out.reset();
                    return -1;
                }
                e.mode = F_RDLCK;
            }
        }
    }

    // 2. Reject resultFile self-aliasing with config/journals/layers (400).
    if (image_config_result_file_collides(cfg, resolved)) {
        LOG_ERROR("image config ` resultFile collides with config/journal or layer path",
                  resolved.c_str());
        lock_out.reset();
        return -3;
    }

    // 3. Acquire shared locks on local lowers (both RO and RW images) so no other
    //    device can open an active lower as a writable upper.
    std::vector<std::string> lower_dirs;
    if (collect_lower_lock_dirs(image_json, lower_dirs)) {
        int lr = acquire_missing_lock_dirs(lower_dirs, UblkLockGroup{}, F_RDLCK,
                                           lock_out.lower_lock);
        if (lr != 0) {
            if (lr == -2)
                LOG_ERROR("lower layer of ` is currently locked for writing", resolved.c_str());
            lock_out.reset();
            return lr == -2 ? -2 : -1;
        }
    }

    lock_out.prevalidated_undo = {};
    lock_out.prevalidated_undo.enforced = true;

    // 4. Sample snapshot journal presence and identity for BOTH RO and RW
    //    configs so recover_pending_snapshot() only ever cleans or recovers
    //    pre-validated journals. For RO configs with a pre-existing stale
    //    single journal, temporarily upgrade config_lock to F_WRLCK (and
    //    downgrade back to F_RDLCK in ublk_finalize_rw_image_lock) so cleanup
    //    is serialized against concurrent RO openers.
    std::string pending_path = resolved + ".snapshot";
    std::string undo_path = resolved + ".snapshot.undo";
    struct stat pst = {}, ust = {};
    bool pending_exists = false;
    bool undo_exists = false;
    auto sample_journals = [&]() -> int {
        pending_exists = false;
        undo_exists = false;
        pst = {};
        ust = {};
        if (::lstat(pending_path.c_str(), &pst) == 0) {
            pending_exists = true;
        } else if (errno != ENOENT) {
            int e = errno;
            LOG_ERROR("lstat(`) failed during pre-lock: `",
                      pending_path.c_str(), strerror(e));
            return -1;
        }
        if (::lstat(undo_path.c_str(), &ust) == 0) {
            undo_exists = true;
        } else if (errno != ENOENT) {
            int e = errno;
            LOG_ERROR("lstat(`) failed during pre-lock: `",
                      undo_path.c_str(), strerror(e));
            return -1;
        }
        if ((pending_exists && !S_ISREG(pst.st_mode)) ||
            (undo_exists && !S_ISREG(ust.st_mode))) {
            LOG_ERROR("snapshot journal of ` is not a regular file",
                      resolved.c_str());
            return -3;
        }
        return 0;
    };

    int sr = sample_journals();
    if (sr != 0) {
        lock_out.reset();
        return sr;
    }
    if (!writable && (pending_exists || undo_exists)) {
        if (pending_exists && undo_exists) {
            LOG_ERROR("read-only image ` has an uncommitted snapshot journal pair",
                      resolved.c_str());
            lock_out.reset();
            return -3;
        }
        // Upgrade BOTH config_lock and config_inode_lock to F_WRLCK (so
        // casefold path aliases share the exact config inode lock), re-sample,
        // and ALSO acquire F_WRLCK on the actual journal (dev, ino) before
        // final re-sample so cleanup is strictly serialized across all aliases.
        for (auto &e : lock_out.config_lock.entries) {
            if (ublk_ofd_lock(e.fd, F_WRLCK) != 0) {
                int saved = errno;
                lock_out.reset();
                return (saved == EWOULDBLOCK || saved == EAGAIN || saved == EACCES) ? -2 : -1;
            }
            e.mode = F_WRLCK;
        }
        for (auto &e : lock_out.config_inode_lock.entries) {
            if (ublk_ofd_lock(e.fd, F_WRLCK) != 0) {
                int saved = errno;
                lock_out.reset();
                return (saved == EWOULDBLOCK || saved == EAGAIN || saved == EACCES) ? -2 : -1;
            }
            e.mode = F_WRLCK;
        }
        sr = sample_journals();
        if (sr != 0) {
            lock_out.reset();
            return sr;
        }
        if (pending_exists && undo_exists) {
            LOG_ERROR("read-only image ` has an uncommitted snapshot journal pair",
                      resolved.c_str());
            lock_out.reset();
            return -3;
        }
        if (pending_exists || undo_exists) {
            const struct stat &jst = pending_exists ? pst : ust;
            uint64_t jdev = static_cast<uint64_t>(jst.st_dev);
            uint64_t jino = static_cast<uint64_t>(jst.st_ino);
            std::string jino_dir = lock_root + "/layer_locks/ino_" +
                                   std::to_string(jdev) + "_" + std::to_string(jino);
            if (lock_out.config_inode_lock.contains(jino_dir) ||
                lock_out.lower_lock.contains(jino_dir)) {
                LOG_ERROR("stale journal of ` aliases active config or lower inode",
                          resolved.c_str());
                lock_out.reset();
                return -3;
            }
            int jfd = -1;
            int jr = lock_dir_ofd(jino_dir, F_WRLCK, jfd);
            if (jr != 0) {
                lock_out.reset();
                return jr == -2 ? -2 : -1;
            }
            lock_out.upper_lock.add(jino_dir, jfd, F_WRLCK);
            sr = sample_journals();
            if (sr != 0) {
                lock_out.reset();
                return sr;
            }
            if (pending_exists && undo_exists) {
                LOG_ERROR("read-only image ` has an uncommitted snapshot journal pair",
                          resolved.c_str());
                lock_out.reset();
                return -3;
            }
            if (pending_exists || undo_exists) {
                const struct stat &jst2 = pending_exists ? pst : ust;
                if (static_cast<uint64_t>(jst2.st_dev) != jdev ||
                    static_cast<uint64_t>(jst2.st_ino) != jino) {
                    LOG_ERROR("stale journal of ` changed while acquiring inode lock",
                              resolved.c_str());
                    lock_out.reset();
                    return -2;
                }
            }
        }
    }
    lock_out.prevalidated_undo.has_pending = pending_exists;
    lock_out.prevalidated_undo.has_undo = undo_exists;
    if (pending_exists) {
        lock_out.prevalidated_undo.pending_dev = static_cast<uint64_t>(pst.st_dev);
        lock_out.prevalidated_undo.pending_ino = static_cast<uint64_t>(pst.st_ino);
    }
    if (undo_exists) {
        lock_out.prevalidated_undo.undo_dev = static_cast<uint64_t>(ust.st_dev);
        lock_out.prevalidated_undo.undo_ino = static_cast<uint64_t>(ust.st_ino);
    }

    if (writable) {
        // Lock the actual (dev, ino) of any pre-existing .snapshot /
        // .snapshot.undo journal BEFORE reading undo_path or running
        // recover_pending_snapshot() so a concurrent resultFile via a hardlink
        // cannot truncate or modify either journal during RW recovery.
        UblkLockGroup journal_ino_group;
        if (pending_exists || undo_exists) {
            const bool had_pending = pending_exists;
            const bool had_undo = undo_exists;
            const uint64_t p_dev = static_cast<uint64_t>(pst.st_dev);
            const uint64_t p_ino = static_cast<uint64_t>(pst.st_ino);
            const uint64_t u_dev = static_cast<uint64_t>(ust.st_dev);
            const uint64_t u_ino = static_cast<uint64_t>(ust.st_ino);
            if (had_pending && had_undo && p_dev == u_dev && p_ino == u_ino) {
                LOG_ERROR("snapshot pending and undo journals of ` alias the same inode",
                          resolved.c_str());
                lock_out.reset();
                return -3;
            }
            std::vector<std::string> journal_ino_dirs;
            if (had_pending) {
                std::string p_dir = lock_root + "/layer_locks/ino_" +
                                    std::to_string(p_dev) + "_" + std::to_string(p_ino);
                if (lock_out.config_inode_lock.contains(p_dir) ||
                    lock_out.lower_lock.contains(p_dir)) {
                    LOG_ERROR("snapshot pending journal of ` aliases active config or lower inode",
                              resolved.c_str());
                    lock_out.reset();
                    return -3;
                }
                journal_ino_dirs.push_back(std::move(p_dir));
            }
            if (had_undo) {
                std::string u_dir = lock_root + "/layer_locks/ino_" +
                                    std::to_string(u_dev) + "_" + std::to_string(u_ino);
                if (lock_out.config_inode_lock.contains(u_dir) ||
                    lock_out.lower_lock.contains(u_dir)) {
                    LOG_ERROR("snapshot undo journal of ` aliases active config or lower inode",
                              resolved.c_str());
                    lock_out.reset();
                    return -3;
                }
                journal_ino_dirs.push_back(std::move(u_dir));
            }
            sort_unique_dirs(journal_ino_dirs);
            int jr = acquire_missing_lock_dirs(journal_ino_dirs, UblkLockGroup{}, F_WRLCK,
                                               journal_ino_group);
            if (jr != 0) {
                if (jr == -2)
                    LOG_ERROR("snapshot journal inode of ` is already locked by another device",
                              resolved.c_str());
                lock_out.reset();
                return jr == -2 ? -2 : -1;
            }
            sr = sample_journals();
            if (sr != 0) {
                lock_out.reset();
                return sr;
            }
            if (pending_exists != had_pending || undo_exists != had_undo ||
                (pending_exists && (static_cast<uint64_t>(pst.st_dev) != p_dev ||
                                    static_cast<uint64_t>(pst.st_ino) != p_ino)) ||
                (undo_exists && (static_cast<uint64_t>(ust.st_dev) != u_dev ||
                                 static_cast<uint64_t>(ust.st_ino) != u_ino))) {
                LOG_ERROR("snapshot journal of ` changed while acquiring inode lock",
                          resolved.c_str());
                lock_out.reset();
                return -2;
            }
        }

        std::vector<std::string> upper_dirs;
        collect_upper_lock_dirs(image_json, upper_dirs);

        // While holding the exclusive config and journal inode locks, inspect
        // any uncommitted .snapshot + .snapshot.undo pair and lock the original
        // data_path, move_to (path + live inode), and recorded inode identity
        // BEFORE ImageFile::recover_pending_snapshot() can rename move_to back
        // or open_file_rw() can truncate a sparse trailer.
        if (pending_exists && undo_exists) {
            std::string undo_bytes, undo_err;
            struct stat undo_fd_st = {};
            int urr = read_regular_file_internal(undo_path, undo_bytes, undo_err,
                                                 &undo_fd_st, true);
            if (urr != 0) {
                LOG_ERROR("cannot read pending snapshot undo record `: `",
                          undo_path.c_str(), undo_err.c_str());
                lock_out.reset();
                return urr;
            }
            if (static_cast<uint64_t>(undo_fd_st.st_dev) != static_cast<uint64_t>(ust.st_dev) ||
                static_cast<uint64_t>(undo_fd_st.st_ino) != static_cast<uint64_t>(ust.st_ino)) {
                LOG_ERROR("snapshot undo record ` changed identity while reading",
                          undo_path.c_str());
                lock_out.reset();
                return -2;
            }
            std::string recorded, move_to;
            bool has_id = false;
            uint64_t rec_dev = 0, rec_ino = 0;
            if (!parse_undo_move_record(undo_bytes, recorded, move_to, &has_id,
                                        &rec_dev, &rec_ino)) {
                LOG_ERROR("invalid pending snapshot undo record `", undo_path.c_str());
                lock_out.reset();
                return -3;
            }
            append_layer_lock_keys(lock_root, recorded, upper_dirs);
            append_layer_lock_keys(lock_root, move_to, upper_dirs);
            if (has_id) {
                upper_dirs.push_back(lock_root + "/layer_locks/ino_" +
                                     std::to_string(rec_dev) + "_" +
                                     std::to_string(rec_ino));
            }
            sort_unique_dirs(upper_dirs);
            lock_out.prevalidated_undo.has_pair = true;
            lock_out.prevalidated_undo.undo_dev = static_cast<uint64_t>(undo_fd_st.st_dev);
            lock_out.prevalidated_undo.undo_ino = static_cast<uint64_t>(undo_fd_st.st_ino);
            lock_out.prevalidated_undo.recorded = std::move(recorded);
            lock_out.prevalidated_undo.move_to = std::move(move_to);
            lock_out.prevalidated_undo.has_id = has_id;
            lock_out.prevalidated_undo.file_dev = rec_dev;
            lock_out.prevalidated_undo.file_ino = rec_ino;
        }

        for (const auto &d : upper_dirs) {
            if (journal_ino_group.contains(d)) {
                LOG_ERROR("snapshot journal of ` aliases upper/move layer inode",
                          resolved.c_str());
                lock_out.reset();
                return -3;
            }
        }
        lock_out.upper_lock.absorb(std::move(journal_ino_group));

        if (!upper_dirs.empty()) {
            UblkLockGroup upper_group;
            int ur = acquire_missing_lock_dirs(upper_dirs, UblkLockGroup{}, F_WRLCK,
                                               upper_group);
            if (ur != 0) {
                if (ur == -2)
                    LOG_ERROR("writable upper layer of ` is already in use by another device",
                              resolved.c_str());
                lock_out.reset();
                return ur == -2 ? -2 : -1;
            }
            lock_out.upper_lock.absorb(std::move(upper_group));
        }
    }

    // 5. Fast-fail probe resultFile against ALL active layer_locks (path_*,
    //    dentry_*, and ino_*) so an obvious cross-device collision returns
    //    -2 / HTTP 409 before opening the image. Probe fds are released
    //    immediately because set_result_file() pins the parent dirfd, acquires
    //    live path_* + dentry_* locks BEFORE openat(O_CREAT | O_NOFOLLOW), and
    //    acquires a live ino_* lock on the opened fd BEFORE ftruncate(0).
    if (!cfg.resultFile().empty()) {
        std::vector<std::string> res_dirs;
        append_layer_lock_keys(lock_root, cfg.resultFile(), res_dirs);
        sort_unique_dirs(res_dirs);
        if (!res_dirs.empty()) {
            UblkLockGroup res_probe;
            int res_r = acquire_missing_lock_dirs(res_dirs, UblkLockGroup{}, F_WRLCK,
                                                  res_probe);
            if (res_r != 0) {
                if (res_r == -2)
                    LOG_ERROR("resultFile ` of ` collides with an active config/journal/layer",
                              cfg.resultFile().c_str(), resolved.c_str());
                lock_out.reset();
                return res_r == -2 ? -2 : -1;
            }
        }
    }

    if (image_json_out != nullptr)
        *image_json_out = std::move(image_json);
    if (resolved_path_out != nullptr)
        *resolved_path_out = resolved;
    return 0;
}

int ublk_finalize_rw_image_lock(const std::string &image_json,
                                UblkRwLock &lock_in_out,
                                const std::vector<std::string> &opened_upper_ino_keys) {
    if (image_json.empty())
        return -1;
    if (!ublk_config_has_upper(image_json)) {
        // Release any temporary RO stale-journal inode F_WRLCK and downgrade
        // config_lock / config_inode_lock entries back to F_RDLCK.
        lock_in_out.upper_lock.reset();
        for (auto &e : lock_in_out.config_inode_lock.entries) {
            if (e.fd >= 0 && e.mode != F_RDLCK) {
                if (ublk_ofd_lock(e.fd, F_RDLCK) != 0)
                    return -1;
                e.mode = F_RDLCK;
            }
        }
        for (auto &e : lock_in_out.config_lock.entries) {
            if (e.fd >= 0 && e.mode != F_RDLCK) {
                if (ublk_ofd_lock(e.fd, F_RDLCK) != 0)
                    return -1;
                e.mode = F_RDLCK;
            }
        }
        return 0;
    }
    // Lower and upper inode locks were acquired on exact open fds. Always
    // retire any pre-recovery ino_* keys (e.g. a deleted staged half-pair) not
    // in opened_upper_ino_keys regardless of whether path canonicalization
    // succeeds; retire recovery-only path_* keys when canonical paths resolve.
    std::vector<std::string> expected_upper_paths;
    bool have_expected_paths = collect_upper_path_lock_dirs(image_json, expected_upper_paths);
    std::string lock_root = resolve_lock_root();
    std::string path_prefix = lock_root + "/layer_locks/path_";
    std::string dentry_prefix = lock_root + "/layer_locks/dentry_";
    UblkLockGroup kept;
    for (auto &e : lock_in_out.upper_lock.entries) {
        bool is_path_key =
            (e.key.compare(0, path_prefix.size(), path_prefix) == 0) ||
            (e.key.compare(0, dentry_prefix.size(), dentry_prefix) == 0);
        bool keep = is_path_key
                        ? (!have_expected_paths ||
                           ublk_lock_key_in_list(expected_upper_paths, e.key))
                        : ublk_lock_key_in_list(opened_upper_ino_keys, e.key);
        if (keep) {
            kept.add(std::move(e.key), e.fd, e.mode);
        } else if (e.fd >= 0) {
            ::close(e.fd);
        }
    }
    lock_in_out.upper_lock.entries.clear();
    lock_in_out.upper_lock = std::move(kept);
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
    if (snapshot_active_.load(std::memory_order_acquire)) {
        err = "cannot resize while a snapshot is in progress; retry";
        return -4;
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

static bool same_existing_inode(const struct stat &st, const std::string &other_path) {
    struct stat ost;
    return !other_path.empty() && ::stat(other_path.c_str(), &ost) == 0 &&
           st.st_dev == ost.st_dev && st.st_ino == ost.st_ino;
}

static bool append_layer_lock_keys_from_stat(const std::string &base,
                                             const std::string &raw_path,
                                             bool has_stat,
                                             uint64_t dev,
                                             uint64_t ino,
                                             std::vector<std::string> &dirs_out) {
    if (raw_path.empty() || !has_stat)
        return false;
    std::string canon = overlaybd_path::resolve_target_path(raw_path);
    if (canon.empty())
        return false;
    dirs_out.push_back(base + "/layer_locks/path_" + ublk_image_cache_key(canon));
    append_dentry_lock_key(base, canon, dirs_out);
    dirs_out.push_back(base + "/layer_locks/ino_" +
                       std::to_string(dev) + "_" +
                       std::to_string(ino));
    return true;
}

static int acquire_snapshot_commit_locks(UblkRwLock &rw,
                                         const ImageFile::SnapshotCommitInfo &info,
                                         UblkLockGroup &pending_upper,
                                         UblkLockGroup &pending_lower,
                                         std::vector<std::string> &final_upper_keys,
                                         std::vector<std::string> &final_lower_keys) {
    std::string lock_root = resolve_lock_root();

    final_upper_keys.clear();
    final_lower_keys.clear();
    if (!append_layer_lock_keys_from_stat(lock_root, info.new_upper_data,
                                          info.has_new_upper_data_stat,
                                          info.new_upper_data_dev,
                                          info.new_upper_data_ino,
                                          final_upper_keys) ||
        !append_layer_lock_keys_from_stat(lock_root, info.new_upper_index,
                                          info.has_new_upper_index_stat,
                                          info.new_upper_index_dev,
                                          info.new_upper_index_ino,
                                          final_upper_keys)) {
        errno = EIO;
        return -1;
    }
    std::string new_stage =
        image_upper_stage_record_path(info.new_upper_data, info.new_upper_index);
    if (!new_stage.empty()) {
        std::string stage_canon = overlaybd_path::resolve_target_path(new_stage);
        if (stage_canon.empty()) {
            errno = EIO;
            return -1;
        }
        std::string stage_dentry = resolve_dentry_lock_dir(lock_root, stage_canon);
        if (stage_dentry.empty()) {
            errno = EIO;
            return -1;
        }
        final_upper_keys.push_back(lock_root + "/layer_locks/path_" +
                                   ublk_image_cache_key(stage_canon));
        final_upper_keys.push_back(std::move(stage_dentry));
    }

    std::string move_dst_path_key;
    std::string move_dst_dentry_key;
    if (info.is_move) {
        if (!info.has_sealed_lower_stat || !info.has_move_dst_dir_stat ||
            info.move_dst_base.empty()) {
            errno = EIO;
            return -1;
        }
        std::string canon = overlaybd_path::resolve_target_path(info.sealed_lower_path);
        if (canon.empty()) {
            errno = EIO;
            return -1;
        }
        // Derive move_dst_dentry_key ONCE from the exact pinned move_dst_dirfd
        // fstat() so lock acquisition, final_lower_keys, and renameat2() all
        // refer to the exact same directory inode.
        move_dst_path_key = lock_root + "/layer_locks/path_" + ublk_image_cache_key(canon);
        move_dst_dentry_key = make_dentry_lock_dir(lock_root, info.move_dst_dir_dev,
                                                   info.move_dst_dir_ino, info.move_dst_base);
        final_lower_keys.push_back(move_dst_path_key);
        final_lower_keys.push_back(move_dst_dentry_key);
        final_lower_keys.push_back(lock_root + "/layer_locks/ino_" +
                                   std::to_string(info.sealed_lower_dev) + "_" +
                                   std::to_string(info.sealed_lower_ino));
    } else if (!append_layer_lock_keys_from_stat(lock_root, info.sealed_lower_path,
                                                 info.has_sealed_lower_stat,
                                                 info.sealed_lower_dev,
                                                 info.sealed_lower_ino,
                                                 final_lower_keys)) {
        errno = EIO;
        return -1;
    }
    sort_unique_dirs(final_upper_keys);
    sort_unique_dirs(final_lower_keys);

    for (const auto &dir : final_upper_keys) {
        if (pending_upper.contains(dir) || rw.upper_lock.contains(dir))
            continue;
        int fd = -1;
        int r = lock_dir_ofd(dir, F_WRLCK, fd);
        if (r != 0) {
            errno = (r == -2) ? EBUSY : (errno != 0 ? errno : EIO);
            return -1;
        }
        pending_upper.add(dir, fd, F_WRLCK);
    }

    for (const auto &dir : final_lower_keys) {
        if (pending_lower.contains(dir))
            continue;
        // Take F_WRLCK on a move destination path/dentry before commit so moving
        // onto another device's (or this device's own) active lower/upper entry
        // is rejected with 409; handover atomically downgrades it to F_RDLCK
        // right after commit.
        bool is_move_dst =
            info.is_move &&
            (dir == move_dst_path_key || dir == move_dst_dentry_key);
        if (is_move_dst) {
            if (rw.lower_lock.contains(dir) || rw.upper_lock.contains(dir)) {
                errno = EBUSY;
                return -1;
            }
        } else if (rw.lower_lock.contains(dir) || rw.upper_lock.contains(dir)) {
            continue;
        }
        short mode = is_move_dst ? F_WRLCK : F_RDLCK;
        int fd = -1;
        int r = lock_dir_ofd(dir, mode, fd);
        if (r != 0) {
            errno = (r == -2) ? EBUSY : (errno != 0 ? errno : EIO);
            return -1;
        }
        pending_lower.add(dir, fd, mode);
    }
    return 0;
}

int UblkDevice::snapshot(const std::string &new_config_path, std::string &err) {
    if (!writable()) {
        err = "device is read-only; snapshot applies to writable images only";
        return -3;
    }
    if (!file_->has_lowers()) {
        err = "snapshot requires at least one read-only lower layer; upper-only devices are not supported";
        return -3;
    }
    if (queue_exited_.load(std::memory_order_acquire) || !queue_thread_.joinable()) {
        err = "cannot snapshot a stopped device";
        return -1;
    }
    bool expected_active = false;
    if (!snapshot_active_.compare_exchange_strong(expected_active, true,
                                                  std::memory_order_acq_rel)) {
        err = "another snapshot is already in progress";
        return -4;
    }

    // Read new_config_path ONCE via O_NONBLOCK regular-file fd and pass the
    // bytes in memory to create_snapshot_from_bytes() (zero TOCTOU, zero temp
    // staging files).
    std::string req_json;
    {
        struct stat rst = {};
        int rr = ublk_read_regular_config_file(new_config_path, req_json, err, &rst);
        if (rr != 0) {
            snapshot_active_.store(false, std::memory_order_release);
            return rr;
        }
        const std::string &live_cfg = file_->get_config_path();
        if (same_existing_inode(rst, live_cfg) ||
            same_existing_inode(rst, live_cfg + ".snapshot") ||
            same_existing_inode(rst, live_cfg + ".snapshot.undo")) {
            snapshot_active_.store(false, std::memory_order_release);
            err = "invalid snapshot config: collides with active config or journal";
            return -3;
        }
    }

    // Fast-fail pre-lock on requested new upper layer BEFORE pausing the queue
    // thread. Any missing new-upper inode locks (e.g. createIfMissing) are
    // acquired inside before_open_upper BEFORE open_file_rw(), and new sealed
    // lower target locks are acquired inside before_commit BEFORE committing.
    UblkLockGroup next_upper_lock;
    {
        std::vector<std::string> desired_dirs;
        if (collect_upper_lock_dirs(req_json, desired_dirs)) {
            for (const auto &dir : desired_dirs) {
                if (active_rw_lock().upper_lock.contains(dir) ||
                    active_rw_lock().lower_lock.contains(dir) ||
                    next_upper_lock.contains(dir)) {
                    continue;
                }
                int fd = -1;
                int lr = lock_dir_ofd(dir, F_WRLCK, fd);
                if (lr != 0) {
                    next_upper_lock.reset();
                    snapshot_active_.store(false, std::memory_order_release);
                    if (lr == -2) {
                        err = "snapshot upper layer is already in use by another device";
                        return -4;
                    }
                    err = "cannot lock snapshot upper layer";
                    return -1;
                }
                next_upper_lock.add(dir, fd, F_WRLCK);
            }
        }
    }

    auto *req = new SnapshotRequest();
    req->req_json = std::move(req_json);
    req->pending_upper_lock = std::move(next_upper_lock);
    SnapshotRequest *expected = nullptr;
    if (!snapshot_pending_.compare_exchange_strong(expected, req,
                                                   std::memory_order_seq_cst)) {
        snapshot_active_.store(false, std::memory_order_release);
        delete req;
        err = "another snapshot is already pending";
        return -4;
    }
    if (queue_exited_.load(std::memory_order_seq_cst)) {
        SnapshotRequest *mine = req;
        if (snapshot_pending_.compare_exchange_strong(mine, nullptr,
                                                      std::memory_order_seq_cst)) {
            snapshot_active_.store(false, std::memory_order_release);
            delete req;
            err = "cannot snapshot a stopped device";
            return -1;
        }
    }
    if (swap_efd_ >= 0) {
        uint64_t one = 1;
        ssize_t n = write(swap_efd_, &one, sizeof(one));
        (void)n;
    }
    int wait_r = req->done.wait(1, 5UL * 1000 * 1000);
    int wait_errno = (wait_r != 0) ? errno : 0;
    if (wait_r != 0 && !req->finished.load(std::memory_order_acquire)) {
        SnapshotRequest *mine = req;
        if (snapshot_pending_.compare_exchange_strong(mine, nullptr,
                                                      std::memory_order_seq_cst)) {
            snapshot_active_.store(false, std::memory_order_release);
            delete req;
            if (wait_errno == ESHUTDOWN) {
                err = "snapshot interrupted before queue claimed request";
                return -1;
            }
            err = "timed out waiting for in-flight I/O to drain; retry";
            return -4;
        }
        while (!req->finished.load(std::memory_order_acquire)) {
            if (req->done.wait(1, 100UL * 1000) < 0 && errno == ESHUTDOWN)
                break;
        }
    }
    if (!req->finished.load(std::memory_order_acquire)) {
        req->release();
        err = "snapshot interrupted before completion";
        return -1;
    }
    // After queue_loop marks req->finished == true, access ONLY the standalone
    // SnapshotRequest object and never dereference `this`; success logging
    // lives in the HTTP handler which already holds dev_id.
    int ret = req->ret;
    int err_no = req->err_no;
    bool downgrade_failed = req->downgrade_failed;
    bool commit_phase = req->commit_phase;
    req->release();
    return ublk_format_snapshot_result(ret, err_no, downgrade_failed,
                                       commit_phase, err);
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
    if (queue_exited_.load(std::memory_order_acquire) || !queue_thread_.joinable()) {
        LOG_ERROR("cannot swap image on a stopped device");
        return -1;
    }
    if (snapshot_active_.load(std::memory_order_acquire)) {
        LOG_ERROR("cannot swap image while a snapshot is in progress");
        return -1;
    }
    auto *req = new SwapRequest();
    req->new_target = new_target;
    SwapRequest *expected = nullptr;
    if (!swap_pending_.compare_exchange_strong(expected, req,
                                               std::memory_order_seq_cst)) {
        delete req;
        LOG_ERROR("another image swap is already pending");
        return -1;
    }
    if (queue_exited_.load(std::memory_order_seq_cst)) {
        SwapRequest *mine = req;
        if (swap_pending_.compare_exchange_strong(mine, nullptr,
                                                  std::memory_order_seq_cst)) {
            delete req;
            LOG_ERROR("cannot swap image on a stopped device");
            return -1;
        }
    }
    // wake the queue loop now instead of waiting out its ring-fd timeout
    if (swap_efd_ >= 0) {
        uint64_t one = 1;
        ssize_t n = write(swap_efd_, &one, sizeof(one));
        (void)n;
    }
    // the queue loop wakes at least once per second even when idle
    int wait_r = req->done.wait(1, 3UL * 1000 * 1000);
    if (wait_r != 0 && !req->finished.load(std::memory_order_acquire)) {
        // retract: only safe while the queue thread has not claimed it
        SwapRequest *mine = req;
        if (swap_pending_.compare_exchange_strong(mine, nullptr,
                                                  std::memory_order_seq_cst)) {
            delete req;
            LOG_ERROR("image swap timed out, request retracted");
            return -1;
        }
        // Queue thread already claimed req (only 4 pointer stores remain);
        // wait until finished so req and new_target are never freed early.
        while (!req->finished.load(std::memory_order_acquire)) {
            if (req->done.wait(1, 100UL * 1000) < 0 && errno == ESHUTDOWN)
                std::this_thread::yield();
        }
    }
    bool applied = req->applied;
    UblkIOTarget *prev_target = req->old_target;
    req->release();
    if (!applied) {
        LOG_ERROR("image swap aborted before queue applied target");
        return -1;
    }
    *old_target = static_cast<ImageFileTarget *>(prev_target);
    *old_file = file_;
    file_ = new_file;
    target_ = new_target;
    return 0;
}

int UblkDevice::start(const UblkDeviceOpts &opts, bool path_already_resolved) {
    if (imgservice_ == nullptr) {
        LOG_ERROR("no ImageService bound (daemon must inject one)");
        return -1;
    }
    // Acquire host-level config, lower, upper, resultFile, and pending
    // .snapshot.undo locks (plus legacy inst0 flock for RW). On the CLI path,
    // run() already acquired base_lock_ ONCE before cache slot selection.
    std::string image_json, config_path;
    if (preacquired_base_lock_) {
        image_json = std::move(preacquired_json_);
        config_path = std::move(preacquired_config_path_);
        preacquired_base_lock_ = false;
    } else {
        int lock_r = ublk_acquire_rw_image_lock(opts.cache_dir, opts.image_config_path,
                                                base_lock_, &image_json, &config_path,
                                                true, path_already_resolved);
        if (lock_r != 0) {
            if (lock_r == -2)
                last_error_ = "image or layer is already locked by another daemon or CLI process";
            else if (lock_r == -3)
                last_error_ = "invalid image config file";
            else
                last_error_ = "failed to acquire host-level image/layer lock";
            return lock_r;
        }
    }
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
    // init_tgt, and a broken config must fail the add command, not the device.
    // Acquire F_WRLCK on the exact opened upper fd inodes BEFORE open_file_rw().
    std::vector<std::string> opened_upper_ino_keys;
    auto before_open_upper = [&](const struct stat &data_st,
                                 const struct stat &idx_st) -> int {
        return ublk_lock_open_upper_inodes(base_lock_, data_st, idx_st,
                                           &opened_upper_ino_keys);
    };
    ImageService::PrevalidatedUndo expected_undo;
    expected_undo.enforced = base_lock_.prevalidated_undo.enforced;
    expected_undo.has_pending = base_lock_.prevalidated_undo.has_pending;
    expected_undo.has_undo = base_lock_.prevalidated_undo.has_undo;
    expected_undo.has_pair = base_lock_.prevalidated_undo.has_pair;
    expected_undo.pending_dev = base_lock_.prevalidated_undo.pending_dev;
    expected_undo.pending_ino = base_lock_.prevalidated_undo.pending_ino;
    expected_undo.undo_dev = base_lock_.prevalidated_undo.undo_dev;
    expected_undo.undo_ino = base_lock_.prevalidated_undo.undo_ino;
    expected_undo.recorded = base_lock_.prevalidated_undo.recorded;
    expected_undo.move_to = base_lock_.prevalidated_undo.move_to;
    expected_undo.has_id = base_lock_.prevalidated_undo.has_id;
    expected_undo.file_dev = base_lock_.prevalidated_undo.file_dev;
    expected_undo.file_ino = base_lock_.prevalidated_undo.file_ino;
    errno = 0;
    file_ = imgservice_->create_image_file_from_bytes(config_path.c_str(),
                                                      image_json, dev_tag,
                                                      before_open_upper,
                                                      &expected_undo);
    if (file_ == nullptr) {
        int open_errno = errno;
        base_lock_.reset();
        last_error_ = "failed to open image " + config_path +
                      " (bad image config or unreachable layer files)";
        LOG_ERROR("failed to open image ` (errno=`)", config_path.c_str(), open_errno);
        if (open_errno == EINVAL)
            return -3;
        if (open_errno == EEXIST || open_errno == EBUSY)
            return -2;
        return -1;
    }
    int fin_r = ublk_finalize_rw_image_lock(image_json, base_lock_,
                                            opened_upper_ino_keys);
    if (fin_r != 0) {
        delete file_;
        file_ = nullptr;
        base_lock_.reset();
        last_error_ = "failed to finalize writable upper layer lock";
        return -1;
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
    tenant_lock_.reset();
    base_lock_.reset();
    preacquired_base_lock_ = false;
    preacquired_json_.clear();
    preacquired_config_path_.clear();
    if (!patched_config_path_.empty()) {
        unlink(patched_config_path_.c_str());
        patched_config_path_.clear();
    }
}

int UblkDevice::run(const UblkDeviceOpts &opts, int ready_fd) {
    if (ublk_check_control_dev() != 0)
        return 1;
    mkdir(OVERLAYBD_UBLK_RUN_DIR, 0755); // pidfile dir for libublksrv

    // Resolve the canonical config path ONCE inside ublk_acquire_rw_image_lock
    // and acquire all host-level locks (including legacy inst0 flock for RW)
    // BEFORE reading authoritative config bytes, so cache slot selection and
    // start() operate on one fixed canonical path and locked config snapshot.
    int lock_r = ublk_acquire_rw_image_lock(opts.cache_dir, opts.image_config_path,
                                            base_lock_, &preacquired_json_,
                                            &preacquired_config_path_, true, false);
    if (lock_r != 0) {
        if (lock_r == -2)
            last_error_ = "image or layer is already locked by another daemon or CLI process";
        else if (lock_r == -3)
            last_error_ = "invalid image config file";
        else
            last_error_ = "failed to acquire host-level image/layer lock";
        fprintf(stderr, "overlaybd-ublk: %s\n", last_error_.c_str());
        notify_error(ready_fd, last_error_);
        return 1;
    }
    preacquired_base_lock_ = true;
    UblkDeviceOpts canon_opts = opts;
    canon_opts.image_config_path = preacquired_config_path_;

    if (init_service(canon_opts) != 0) {
        notify_error(ready_fd, last_error_);
        teardown();
        return 1;
    }
    if (start(canon_opts, true) != 0) {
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
