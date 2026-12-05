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
#include "bk_download.h"
#include <atomic>
#include <errno.h>
#include <fcntl.h>
#include <list>
#include <set>
#include <stdio.h>
#include <string>
#include <thread>
#include <sys/file.h>
#include <photon/common/alog.h>
#include <photon/common/alog-stdstring.h>
#include <photon/common/alog-audit.h>
#include <photon/fs/localfs.h>
#include <photon/fs/throttled-file.h>
#include <photon/thread/thread.h>
#include <openssl/sha.h>
#include <sys/stat.h>
#include <unistd.h>
#include "switch_file.h"
#include "image_file.h"
#include "tools/sha256file.h"

using namespace photon::fs;

static constexpr size_t ALIGNMENT = 4096;

namespace BKDL {

bool check_downloaded(const std::string &dir) {
    std::string fn = dir + "/" + COMMIT_FILE_NAME;
    auto lfs = photon::fs::new_localfs_adaptor();
    if (!lfs) {
        LOG_ERROR("new_localfs_adaptor() return NULL");
        return false;
    }
    DEFER({ delete lfs; });

    if (lfs->access(fn.c_str(), 0) == 0)
        return true;
    return false;
}

static std::set<std::string> lock_files;
static photon::mutex lock_files_mutex;

#ifndef O_TMPFILE
#define O_TMPFILE (020000000 | O_DIRECTORY)
#endif

static void bk_unlinkat_if_same_inode(int dirfd, const std::string &name,
                                      const struct stat &expected) {
    if (dirfd < 0 || name.empty())
        return;
    struct stat cur = {};
    if (::fstatat(dirfd, name.c_str(), &cur, AT_SYMLINK_NOFOLLOW) == 0 &&
        !S_ISLNK(cur.st_mode) && cur.st_dev == expected.st_dev &&
        cur.st_ino == expected.st_ino) {
        ::unlinkat(dirfd, name.c_str(), 0);
    }
}

void BkDownload::cleanup_tmp() {
    if (tmp_dirfd >= 0 && !tmp_fallback_name.empty()) {
        bk_unlinkat_if_same_inode(tmp_dirfd, tmp_fallback_name, tmp_fallback_st);
        tmp_fallback_name.clear();
        tmp_fallback_st = {};
    }
    if (tmp_fd >= 0) {
        ::close(tmp_fd);
        tmp_fd = -1;
    }
    if (tmp_dirfd >= 0) {
        ::close(tmp_dirfd);
        tmp_dirfd = -1;
    }
}

BkDownload::~BkDownload() {
    cleanup_tmp();
    delete src_file;
}

bool verify_fd_sha256(int fd, const std::string &expected_digest, std::string *computed_out) {
    photon::semaphore done;
    std::string computed;
    bool io_ok = false;
    std::thread verify_thread([&]() {
        SHA256_CTX ctx;
        SHA256_Init(&ctx);
        char buf[65536];
        off_t off = 0;
        io_ok = true;
        while (true) {
            ssize_t n = ::pread(fd, buf, sizeof(buf), off);
            if (n < 0 && errno == EINTR)
                continue;
            if (n < 0) {
                io_ok = false;
                break;
            }
            if (n == 0)
                break;
            if (SHA256_Update(&ctx, buf, static_cast<size_t>(n)) != 1) {
                io_ok = false;
                break;
            }
            off += n;
        }
        if (io_ok) {
            unsigned char sha[SHA256_DIGEST_LENGTH];
            SHA256_Final(sha, &ctx);
            char hex[SHA256_DIGEST_LENGTH * 2 + 1];
            for (int i = 0; i < SHA256_DIGEST_LENGTH; i++)
                snprintf(hex + i * 2, 3, "%02x", sha[i]);
            computed = "sha256:" + std::string(hex, SHA256_DIGEST_LENGTH * 2);
        }
        done.signal(1);
    });
    // Yield the photon coroutine while hashing, and always join before
    // returning so verify_thread never accesses destroyed stack state or a
    // closed fd even if done.wait() returns early (e.g. ESHUTDOWN).
    int wret = done.wait(1);
    verify_thread.join();
    if (computed_out != nullptr)
        *computed_out = computed;
    return wret == 0 && io_ok && computed == expected_digest;
}

// Verify S_ISREG on an already-open fd, acquire the shared local-inode lock
// BEFORE hashing so no writer can modify the inode between verification and
// switch, and compute SHA-256 directly from that exact fd.
static bool lock_and_verify_open_fd(int fd,
                                    const std::string &label,
                                    const std::string &expected_digest,
                                    ISwitchFile *sw_file,
                                    struct stat &st_out,
                                    int &lock_fd_out) {
    st_out = {};
    lock_fd_out = -1;
    struct stat st = {};
    if (::fstat(fd, &st) != 0 || !S_ISREG(st.st_mode))
        return false;
    int lock_fd = -1;
    if (sw_file != nullptr &&
        sw_file->acquire_local_inode_lock(static_cast<uint64_t>(st.st_dev),
                                          static_cast<uint64_t>(st.st_ino),
                                          lock_fd) != 0) {
        LOG_WARN("refusing to verify/switch local commit file `: inode lock unavailable", label);
        return false;
    }
    std::string computed;
    if (!verify_fd_sha256(fd, expected_digest, &computed)) {
        LOG_ERROR("verify local file ` failed (expect: `, got: `)",
                  label, expected_digest, computed);
        if (lock_fd >= 0)
            ::close(lock_fd);
        return false;
    }
    if (::lseek(fd, 0, SEEK_SET) != 0) {
        if (lock_fd >= 0)
            ::close(lock_fd);
        return false;
    }
    st_out = st;
    lock_fd_out = lock_fd;
    return true;
}

static IFile *open_and_verify_local_file_at(int dirfd,
                                            const std::string &name,
                                            const std::string &label,
                                            const std::string &expected_digest,
                                            ISwitchFile *sw_file,
                                            int &lock_fd_out) {
    lock_fd_out = -1;
    int fd = ::openat(dirfd, name.c_str(), O_RDONLY | O_NOFOLLOW | O_NONBLOCK | O_CLOEXEC);
    if (fd < 0)
        return nullptr;
    struct stat st = {};
    if (!lock_and_verify_open_fd(fd, label, expected_digest, sw_file, st, lock_fd_out)) {
        ::close(fd);
        return nullptr;
    }
    IFile *f = photon::fs::new_localfile_adaptor(fd, 0);
    if (f == nullptr) {
        if (lock_fd_out >= 0) {
            ::close(lock_fd_out);
            lock_fd_out = -1;
        }
        ::close(fd);
        return nullptr;
    }
    return f;
}

static IFile *open_and_verify_local_file(const std::string &path,
                                         const std::string &expected_digest,
                                         ISwitchFile *sw_file,
                                         int &lock_fd_out) {
    return open_and_verify_local_file_at(AT_FDCWD, path, path, expected_digest, sw_file,
                                         lock_fd_out);
}

void BkDownload::switch_to_local_file(photon::fs::IFile *verified_file, int lock_fd) {
    std::string path = dir + "/" + COMMIT_FILE_NAME;
    ((ISwitchFile *)sw_file)->set_switch_file(verified_file, path.c_str(), lock_fd);
    LOG_DEBUG("set switch done. (localpath: `)", path);
}

bool BkDownload::download_done(photon::fs::IFile *&verified_out, int &lock_fd_out) {
    verified_out = nullptr;
    lock_fd_out = -1;
    if (tmp_fd < 0 || tmp_dirfd < 0)
        return false;

    int dirfd = tmp_dirfd;
    int fd = tmp_fd;
    std::string fb_name = std::move(tmp_fallback_name);
    struct stat fb_st = tmp_fallback_st;
    tmp_dirfd = -1;
    tmp_fd = -1;
    tmp_fallback_name.clear();
    tmp_fallback_st = {};
    DEFER({
        if (!fb_name.empty())
            bk_unlinkat_if_same_inode(dirfd, fb_name, fb_st);
        if (fd >= 0)
            ::close(fd);
        if (dirfd >= 0)
            ::close(dirfd);
    });

    std::string new_name = dir + "/" + COMMIT_FILE_NAME;
    struct stat verified_st = {};
    int tmp_lock_fd = -1;
    if (!lock_and_verify_open_fd(fd, new_name, digest, sw_file, verified_st, tmp_lock_fd)) {
        force_download = true; // force redownload next time
        return false;
    }

    // Publish the EXACT verified inode directly into the pinned dirfd via
    // /proc/self/fd linkat (never overwrites an existing overlaybd.commit,
    // and with O_TMPFILE there is no temporary directory entry to race/unlink).
    std::string proc_fd = "/proc/self/fd/" + std::to_string(fd);
    int ret = ::linkat(AT_FDCWD, proc_fd.c_str(), dirfd, COMMIT_FILE_NAME.c_str(),
                       AT_SYMLINK_FOLLOW);
    int saved = (ret != 0) ? errno : 0;
    if (ret != 0) {
        if (tmp_lock_fd >= 0)
            ::close(tmp_lock_fd);
        if (saved == EEXIST) {
            int existing_lock_fd = -1;
            IFile *existing = open_and_verify_local_file_at(
                dirfd, COMMIT_FILE_NAME, new_name, digest, sw_file, existing_lock_fd);
            if (existing == nullptr) {
                // Do not retry into a blind switch when an unverified file
                // already occupies new_name: keep serving from remote.
                try_cnt = 0;
                return false;
            }
            verified_out = existing;
            lock_fd_out = existing_lock_fd;
            LOG_INFO("download target ` already exists and verified, switching to verified fd",
                     new_name);
            return true;
        }
        errno = saved;
        LOG_ERRNO_RETURN(0, false, "linkat(`) failed", new_name);
    }

    // Reopen the exact published inode read-only before handing it to SwitchFile.
    int ro_fd = ::open(proc_fd.c_str(), O_RDONLY | O_CLOEXEC);
    if (ro_fd < 0) {
        int ro_err = errno;
        if (tmp_lock_fd >= 0)
            ::close(tmp_lock_fd);
        errno = ro_err;
        LOG_ERRNO_RETURN(0, false, "reopen verified fd read-only for ` failed", new_name);
    }
    IFile *verified = photon::fs::new_localfile_adaptor(ro_fd, 0);
    if (verified == nullptr) {
        ::close(ro_fd);
        if (tmp_lock_fd >= 0)
            ::close(tmp_lock_fd);
        return false;
    }
    verified_out = verified;
    lock_fd_out = tmp_lock_fd;
    LOG_INFO("download verify done. publish(`) success", new_name);
    return true;
}

bool BkDownload::download() {
    std::string new_name = dir + "/" + COMMIT_FILE_NAME;
    if (check_downloaded(dir)) {
        int existing_lock_fd = -1;
        IFile *verified =
            open_and_verify_local_file(new_name, digest, sw_file, existing_lock_fd);
        if (verified != nullptr) {
            switch_to_local_file(verified, existing_lock_fd);
            return true;
        }
        try_cnt = 0;
        return false;
    }

    if (download_blob()) {
        IFile *verified = nullptr;
        int lock_fd = -1;
        if (!download_done(verified, lock_fd))
            return false;
        switch_to_local_file(verified, lock_fd);
        return true;
    }
    return false;
}

bool BkDownload::lock_file() {
    photon::scoped_lock lock(lock_files_mutex);
    if (lock_files.find(dir) != lock_files.end()) {
        LOG_WARN("failed to lock download path:`", dir);
        return false;
    }
    lock_files.insert(dir);
    return true;
}

void BkDownload::unlock_file() {
    photon::scoped_lock lock(lock_files_mutex);
    lock_files.erase(dir);
}

bool BkDownload::download_blob() {
    cleanup_tmp();
    try_cnt--;
    IFile *src = src_file;
    if (limit_MB_ps > 0) {
        ThrottleLimits limits;
        limits.R.throughput = limit_MB_ps * 1024UL * 1024; // MB
        limits.R.block_size = 1024UL * 1024;
        limits.time_window = 1UL;
        src = new_throttled_file(src, limits);
    }
    DEFER({
        if (limit_MB_ps > 0)
            delete src;
    });

    int dirfd = ::open(dir.c_str(), O_PATH | O_DIRECTORY | O_CLOEXEC);
    if (dirfd < 0) {
        LOG_ERRNO_RETURN(0, false, "failed to open download dir `", dir.c_str());
    }

    // Prefer an unnamed O_TMPFILE inside the pinned dirfd so there is no
    // named temporary directory entry to swap or unlink on cleanup/publish.
    // Fall back to a dirfd-pinned O_EXCL temp file only on filesystems that
    // lack O_TMPFILE support.
    std::string fb_name;
    int fd = ::openat(dirfd, ".", O_TMPFILE | O_RDWR | O_CLOEXEC, 0644);
    if (fd < 0 && (errno == EOPNOTSUPP || errno == ENOTSUP || errno == EISDIR ||
                   errno == EINVAL || errno == ENOSYS)) {
        static std::atomic<uint64_t> dl_seq{0};
        fb_name = DOWNLOAD_TMP_NAME + "." + std::to_string(::getpid()) + "." +
                  std::to_string(dl_seq.fetch_add(1, std::memory_order_relaxed));
        fd = ::openat(dirfd, fb_name.c_str(),
                      O_RDWR | O_CREAT | O_EXCL | O_NOFOLLOW | O_CLOEXEC, 0644);
    }
    if (fd < 0) {
        int saved = errno;
        ::close(dirfd);
        errno = saved;
        LOG_ERRNO_RETURN(0, false, "failed to create temp file in `", dir.c_str());
    }
    struct stat dst_st = {};
    if (::fstat(fd, &dst_st) != 0) {
        int saved = errno;
        ::close(fd);
        ::close(dirfd);
        errno = saved;
        LOG_ERRNO_RETURN(0, false, "fstat temp file in ` failed", dir.c_str());
    }
    int wr_fd = ::fcntl(fd, F_DUPFD_CLOEXEC, 0);
    if (wr_fd < 0) {
        int saved = errno;
        if (!fb_name.empty())
            bk_unlinkat_if_same_inode(dirfd, fb_name, dst_st);
        ::close(fd);
        ::close(dirfd);
        errno = saved;
        LOG_ERRNO_RETURN(0, false, "dup temp fd failed");
    }
    auto dst = photon::fs::new_localfile_adaptor(wr_fd, 0);
    if (dst == nullptr) {
        ::close(wr_fd);
        if (!fb_name.empty())
            bk_unlinkat_if_same_inode(dirfd, fb_name, dst_st);
        ::close(fd);
        ::close(dirfd);
        LOG_ERROR_RETURN(ENOMEM, false, "new_localfile_adaptor failed");
    }
    bool ok = false;
    DEFER({
        delete dst;
        if (!ok) {
            if (!fb_name.empty())
                bk_unlinkat_if_same_inode(dirfd, fb_name, dst_st);
            ::close(fd);
            ::close(dirfd);
        }
    });
    if (dst->ftruncate(file_size) != 0) {
        LOG_ERRNO_RETURN(0, false, "failed to size temp file in `", dir.c_str());
    }

    size_t bs = block_size;
    off_t offset = 0;
    void *buff = nullptr;
    // buffer allocate, with 4K alignment
    ::posix_memalign(&buff, ALIGNMENT, bs);
    if (buff == nullptr)
        LOG_ERRNO_RETURN(0, false, "failed to allocate buffer with ", VALUE(bs));
    DEFER(free(buff));

    LOG_INFO("download blob start. (`)", url);
    while (offset < (ssize_t)file_size) {
        if (running != 1) {
            LOG_INFO("image file exit when background downloading");
            return false;
        }
        if (!force_download) {
            // check aleady downloaded.
            auto hole_pos = dst->lseek(offset, SEEK_HOLE);
            if (hole_pos >= offset + (ssize_t)bs) {
                // alread downloaded
                offset += bs;
                continue;
            }
        }

        int retry = 2;
        auto count = bs;
        if (offset + count > file_size)
            count = file_size - offset;
    again_read:
        if (!(retry--))
            LOG_ERROR_RETURN(EIO, false, "failed to read at ", VALUE(offset), VALUE(count));
        ssize_t rlen;
        {
            SCOPE_AUDIT("bk_download", AU_FILEOP(url, offset, rlen));
            rlen = src->pread(buff, bs, offset);
        }
        if (rlen < 0) {
            LOG_WARN("failed to read at ", VALUE(offset), VALUE(count), VALUE(errno), " retry...");
            goto again_read;
        }
        retry = 2;
    again_write:
        if (!(retry--))
            LOG_ERROR_RETURN(EIO, false, "failed to write at ", VALUE(offset), VALUE(count));
        auto wlen = dst->pwrite(buff, count, offset);
        // but once write lenth larger than read length treats as OK
        if (wlen < rlen) {
            LOG_WARN("failed to write at ", VALUE(offset), VALUE(count), VALUE(errno), " retry...");
            goto again_write;
        }
        offset += count;
    }
    ok = true;
    tmp_dirfd = dirfd;
    tmp_fd = fd;
    if (!fb_name.empty()) {
        tmp_fallback_name = std::move(fb_name);
        tmp_fallback_st = dst_st;
    }
    LOG_INFO("download blob done. (`)", dir);
    return true;
}

void bk_download_proc(std::list<BKDL::BkDownload *> &dl_list, uint64_t delay_sec, int &running) {
    LOG_INFO("BACKGROUND DOWNLOAD THREAD STARTED.");
    uint64_t time_st = photon::now;
    while (photon::now - time_st < delay_sec * 1000000) {
        photon::thread_usleep(200 * 1000);
        if (running != 1)
            break;
    }

    while (!dl_list.empty()) {
        if (running != 1) {
            LOG_WARN("image exited, background download exit...");
            break;
        }
        photon::thread_usleep(200 * 1000);

        BKDL::BkDownload *dl_item = dl_list.front();
        dl_list.pop_front();

        LOG_INFO("start downloading for dir `", dl_item->dir);

        bool succ;
        {
            if (!dl_item->lock_file()) {
                dl_list.push_back(dl_item);
                continue;
            }
            DEFER(dl_item->unlock_file());
            succ = dl_item->download();
        }

        if (running != 1) {
            LOG_WARN("image exited, background download exit...");
            delete dl_item;
            break;
        }

        if (!succ && dl_item->try_cnt > 0) {
            dl_list.push_back(dl_item);
            LOG_WARN("download failed, push back to download queue and retry `", dl_item->dir);
            continue;
        }
        LOG_DEBUG("finish downloading or no retry any more: `, retry_cnt: `", dl_item->dir,
                  dl_item->try_cnt);
        delete dl_item;
    }

    if (!dl_list.empty()) {
        LOG_INFO("DOWNLOAD THREAD EXITED in advance, delete dl_list.");
        while (!dl_list.empty()) {
            BKDL::BkDownload *dl_item = dl_list.front();
            dl_list.pop_front();
            delete dl_item;
        }
    }
    LOG_INFO("BACKGROUND DOWNLOAD THREAD EXIT.");
}

} // namespace BKDL
