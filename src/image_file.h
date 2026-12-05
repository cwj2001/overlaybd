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

#include <errno.h>
#include <fcntl.h>
#include <limits.h>
#include <list>
#include <map>
#include <string>
#include <sys/types.h>
#include <thread>
#include <unistd.h>
#include <sys/stat.h>
#include "image_service.h"
#include "bk_download.h"
#include "config.h"
#include "image_service.h"
#include "prefetch.h"
#include <photon/common/alog.h>
#include <photon/fs/filesystem.h>
#include <photon/fs/forwardfs.h>
#include <photon/thread/thread11.h>
#include "overlaybd/lsmt/file.h"

#include <functional>
#include <vector>

#ifndef SET_LOCAL_DIR
#define SET_LOCAL_DIR 118
#endif
#ifndef SET_SIZE
#define SET_SIZE 119
#endif

static std::string COMMIT_FILE_NAME = "overlaybd.commit";
static std::string SEALED_FILE_NAME = "overlaybd.sealed";
static std::string LEGACY_COMMIT_FILE_NAME = ".commit";

// Candidate local lower file paths in exact ImageFile::open_localfile() order.
static inline std::vector<std::string>
layer_local_file_candidates(ImageConfigNS::LayerConfig &layer) {
    std::vector<std::string> out;
    if (!layer.file().empty())
        out.push_back(layer.file());
    if (!layer.dir().empty()) {
        out.push_back(layer.dir() + "/" + COMMIT_FILE_NAME);
        out.push_back(layer.dir() + "/" + LEGACY_COMMIT_FILE_NAME);
        out.push_back(layer.dir() + "/" + SEALED_FILE_NAME);
    }
    return out;
}

struct UpperCreateOpts;

// Check whether resultFile in a parsed image config JSON (even an otherwise
// invalid one) collides with config_path, its snapshot journals, or any
// lower/upper layer path or inode so O_TRUNC status writes never clobber them.
bool image_config_result_file_collides(const rapidjson::Value &cfg,
                                       const std::string &config_path);
// Check whether a specific canonical candidate path aliases config_path, its
// snapshot journals, or any lower/upper layer path in cfg.
bool image_config_path_collides(const rapidjson::Value &cfg,
                                const std::string &config_path,
                                const std::string &candidate_path);
// Check whether an already-opened file's stat (st_dev, st_ino) aliases
// config_path, its snapshot journals, or any lower/upper layer in cfg.
bool image_config_inode_collides(const rapidjson::Value &cfg,
                                 const std::string &config_path,
                                 const struct stat &st);
// Compute the deterministic staging record path for an upper (data, index)
// pair without following final symlinks.
std::string image_upper_stage_record_path(const std::string &data_path,
                                          const std::string &idx_path);

class ImageFile : public photon::fs::ForwardFile {
public:
    ImageFile(ImageConfigNS::ImageConfig &_conf, ImageService &is, const std::string &dev_id,
              const char *_config_path,
              const ImageService::BeforeOpenUpperFn &before_open_upper = nullptr,
              const ImageService::PrevalidatedUndo *expected_undo = nullptr)
        : ForwardFile(nullptr), image_service(is), m_lower_file(nullptr), config_path(_config_path),
          m_before_open_upper(before_open_upper) {
        if (expected_undo != nullptr)
            m_expected_undo = *expected_undo;
        conf.CopyFrom(_conf, conf.GetAllocator());
        m_exception = "";
        if(image_service.register_image_file(dev_id, this) != 0) { // register itself
            set_failed("duplicated dev id: " + dev_id);
            return;
        }
        m_dev_id = dev_id;
        m_status = init_image_file();
        if (m_status == 1) {
            struct stat st;
            fstat(&st);
            LOG_INFO("new imageFile, bs: `, size: `", block_size, size);
        }
    }

    ~ImageFile() {
        m_status = -1;
        image_service.unregister_image_file(m_dev_id); // unregister itself
        if (dl_thread_jh != nullptr)
            photon::thread_join(dl_thread_jh);
        delete m_prefetcher;
        if (m_file) {
            m_file->close();
            delete m_file;
        }
        if (m_lower_file) delete m_lower_file;
        if (m_upper_file) delete m_upper_file;
        for (int fd : m_lower_lock_fds) {
            if (fd >= 0)
                ::close(fd);
        }
        m_lower_lock_fds.clear();
        if (m_config_inode_lock_fd >= 0) {
            ::close(m_config_inode_lock_fd);
            m_config_inode_lock_fd = -1;
        }
        for (auto &j : m_retained_journal_locks) {
            if (j.fd >= 0)
                ::close(j.fd);
        }
        m_retained_journal_locks.clear();
    }

    int fstat(struct stat *buf) override {
        int ret = m_file->fstat(buf);
        if (ret != 0)
            return ret;
        uint32_t bs = m_block4k ? 4096 : buf->st_blksize;
        if (bs == 0)
            bs = 512;
        block_size = bs;
        size = buf->st_size;
        num_lbas = size / bs;
        buf->st_blksize = bs;
        return 0;
    }

    ssize_t pread(void *buf, size_t count, off_t offset) override {
        return m_file->pread(buf, count, offset);
    }

    ssize_t pwrite(const void *buf, size_t count, off_t offset) override {
        if (read_only)
            LOG_ERROR_RETURN(EROFS, -1, "writing read only file");
        return m_file->pwrite(buf, count, offset);
    }

    ssize_t pwritev(const struct iovec *iov, int iovcnt, off_t offset) override {
        if (read_only)
            LOG_ERROR_RETURN(EROFS, -1, "writing read only file");
        return m_file->pwritev(iov, iovcnt, offset);
    }

    ssize_t preadv(const struct iovec *iov, int iovcnt, off_t offset) override {
        return m_file->preadv(iov, iovcnt, offset);
    }

    int fsync() override {
        return m_file->fsync();
    }

    int fdatasync() override {
        return m_file->fdatasync();
    }

    int sync_file_range(off_t offset, off_t nbytes, unsigned int flags) override {
        return m_file->sync_file_range(offset, nbytes, flags);
    }

    int fallocate(int mode, off_t offset, off_t len) override {
        return m_file->fallocate(mode, offset, len);
    }

    void set_auth_failed();
    int open_lower_layer(IFile *&file, ImageConfigNS::LayerConfig &layer, int index);

    std::string m_exception;
    int m_status = 0; // 0: not started, 1: running, -1 exit

    size_t size;
    uint64_t num_lbas;
    uint32_t block_size;
    bool read_only = false;

    // a merged view after stack all layers.
    IFile* get_base() {
        return m_file;
    }

    int compact(IFile *as);

    int create_snapshot(const char *new_config_path);

    // Metadata describing the open files participating in a snapshot commit,
    // captured via fstat() on the open file handles BEFORE commit so callers
    // can acquire and transfer inode locks without re-statting paths later.
    struct SnapshotCommitInfo {
        std::string new_upper_data;
        uint64_t new_upper_data_dev = 0;
        uint64_t new_upper_data_ino = 0;
        bool has_new_upper_data_stat = false;

        std::string new_upper_index;
        uint64_t new_upper_index_dev = 0;
        uint64_t new_upper_index_ino = 0;
        bool has_new_upper_index_stat = false;

        std::string sealed_lower_path;
        uint64_t sealed_lower_dev = 0;
        uint64_t sealed_lower_ino = 0;
        bool has_sealed_lower_stat = false;
        bool is_move = false;
        bool has_move_dst_dir_stat = false;
        uint64_t move_dst_dir_dev = 0;
        uint64_t move_dst_dir_ino = 0;
        std::string move_dst_base;
    };

    // Run live snapshot directly from in-memory JSON bytes (avoiding TOCTOU and
    // temp files). If before_open_upper is provided, it runs with the fstat()
    // results of the exact open new-upper data/index fds BEFORE probing or
    // calling LSMT::open_file_rw() (so inode locks are acquired before any
    // truncation/modification). If before_commit is provided, it runs after
    // open_upper() validation succeeds and BEFORE journals, sealing, or config
    // commit; returning non-zero aborts cleanly before publishing the snapshot.
    using SnapshotBeforeOpenUpperFn =
        std::function<int(const struct stat &data_st, const struct stat &idx_st)>;
    using SnapshotBeforeCommitFn = std::function<int(const SnapshotCommitInfo &info)>;
    int create_snapshot_from_bytes(const std::string &new_cfg_bytes,
                                   const SnapshotBeforeCommitFn &before_commit = nullptr,
                                   bool *committed_out = nullptr,
                                   const SnapshotBeforeOpenUpperFn &before_open_upper = nullptr);

    const std::string &get_config_path() const {
        return config_path;
    }

    bool has_lowers() const {
        return m_lower_file != nullptr;
    }

    // Resize the block device (and optionally the ext4 filesystem).
    // target_size: new block device size in bytes.
    // resize_fs: if true, also resize the ext4 filesystem to match.
    int resize(uint64_t target_size, bool resize_fs = false);

private:
    Prefetcher *m_prefetcher = nullptr;
    ImageConfigNS::ImageConfig conf;
    const std::string config_path;
    std::list<BKDL::BkDownload *> dl_list;
    photon::join_handle *dl_thread_jh = nullptr;
    ImageService &image_service;
    photon::fs::IFile *m_lower_file = nullptr;
    photon::fs::IFile *m_upper_file = nullptr;
    std::string m_dev_id = "";
    bool m_block4k = true;
    ImageService::BeforeOpenUpperFn m_before_open_upper;
    ImageService::PrevalidatedUndo m_expected_undo;
    struct RetainedJournalLock {
        std::string path;
        uint64_t dev = 0;
        uint64_t ino = 0;
        int fd = -1;
    };
    photon::mutex m_lower_lock_mtx;
    std::vector<int> m_lower_lock_fds;
    int m_config_inode_lock_fd = -1;
    std::vector<RetainedJournalLock> m_retained_journal_locks;
    bool m_has_upper_index_stat = false;
    struct stat m_upper_index_st = {};

    int unlink_owned_journal(const std::string &path, const struct stat &st, int &lock_fd);
    void retire_removed_journal_locks();

    int lock_open_ro_file(IFile *file);

    int init_image_file();
    template<typename...Ts> void set_failed(const Ts&...xs);
    LSMT::IFileRO *open_lowers(std::vector<ImageConfigNS::LayerConfig> &, bool &);
    LSMT::IFileRW *open_upper(ImageConfigNS::UpperConfig &,
                              const UpperCreateOpts *create_opts = nullptr);

    // discards an uncommitted snapshot, must run before any layer is opened
    int recover_pending_snapshot();
    // moves pointers only
    void swap_snapshot_layers(LSMT::IFileRW *upper_file);

    IFile *open_localfile(ImageConfigNS::LayerConfig &layer, std::string &opened,
                          bool *rejected_out = nullptr);
    IFile *__open_ro_file(const std::string &, const std::string &expected_digest = "");
    IFile *__open_ro_target_file(const std::string &);
    IFile *__open_ro_remote(const std::string &dir, const std::string &, const uint64_t, int);
    IFile *__open_ro_target_remote(const std::string &dir, const std::string &, const uint64_t, int);

    // size_t seek_data(off_t begin, off_t end);
    void start_bk_dl_thread();

    // serializes the snapshots of the same device
    photon::mutex m_snapshot_mtx;
};
