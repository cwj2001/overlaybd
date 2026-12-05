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

#include <cstdint>
#include <functional>
#include <string>
#include "config.h"
#include "exporter_server.h"
#include "overlaybd/gzip_cache/cached_fs.h"
#include <photon/fs/filesystem.h>
#include <photon/common/io-alloc.h>
#include <unordered_map>

using namespace photon::fs;


struct GlobalFs {
    IFileSystem *underlay_registryfs = nullptr;
    IFileSystem *remote_fs = nullptr;
    IFileSystem *srcfs = nullptr;
    IFileSystem *cached_fs = nullptr;
    Cache::GzipCachedFs *gzcache_fs = nullptr;

    // ocf cache only
    IFile *media_file = nullptr;
    IFileSystem *namespace_fs = nullptr;
    IOAlloc *io_alloc = nullptr;
};

struct ImageAuthResponse : public ConfigUtils::Config {
    APPCFG_CLASS

    APPCFG_PARA(traceId, std::string, "");
	APPCFG_PARA(success, bool, false);
	APPCFG_PARA(data, ImageConfigNS::AuthConfig);
};

struct stat;
struct ImageFile;
struct ApiServer;

class ImageService {
public:
    ImageService(const char *config_path = nullptr);
    ~ImageService();
    int init();
    ImageFile *create_image_file(const char *image_config_path, const std::string &dev_id);
    using BeforeOpenUpperFn =
        std::function<int(const struct stat &data_st, const struct stat &idx_st)>;
    // Snapshot of pending/undo recovery state validated during pre-locking so
    // ImageFile::recover_pending_snapshot() refuses if the undo record was
    // introduced or swapped after pre-lock acquisition.
    struct PrevalidatedUndo {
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
    ImageFile *create_image_file_from_bytes(const char *image_config_path,
                                            const std::string &config_bytes,
                                            const std::string &dev_id,
                                            const BeforeOpenUpperFn &before_open_upper = nullptr,
                                            const PrevalidatedUndo *expected_undo = nullptr);
    // bool enable_acceleration(GlobalFs *global_fs, ImageConfigNS::P2PConfig conf);
    bool enable_acceleration();
    int register_image_file(const std::string& dev_id, ImageFile* file);
    int unregister_image_file(const std::string& dev_id);
    ImageFile* find_image_file(const std::string& dev_id);


    ImageConfigNS::GlobalConfig global_conf;
    struct GlobalFs global_fs;
    std::unique_ptr<OverlayBDMetric> metrics;
    ExporterServer *exporter = nullptr;
    ApiServer *api_server = nullptr;
    // Optional callback invoked when opening or switching to a local lower
    // file: receives (st_dev, st_ino) and returns an owned shared-lock fd
    // (>= 0) held until the file closes, or < 0 (errno = EBUSY) on conflict.
    std::function<int(uint64_t, uint64_t)> on_switch_local_inode;
    // Optional callback invoked inside set_result_file() on the actual opened
    // resultFile fd BEFORE ftruncate(0): receives (st_dev, st_ino) and returns
    // an owned exclusive-lock fd (>= 0) held across the write, or < 0 to
    // refuse truncating a file locked by an active device.
    std::function<int(uint64_t, uint64_t)> on_lock_result_inode;
    // Optional callback invoked inside set_result_file() on the dirfd-pinned
    // target directory entry BEFORE openat(O_CREAT): receives (canonical path,
    // parent dir st_dev, parent dir st_ino, entry basename) and populates owned
    // exclusive-lock fds (path_lock_fd_out and dentry_lock_fd_out) held across
    // create+write; returns 0 on success or < 0 to refuse creating/opening a
    // directory entry claimed by an active device.
    std::function<int(const std::string &, uint64_t, uint64_t, const std::string &,
                      int &, int &)>
        on_lock_result_path;

private:
    ImageFile *create_image_file_parsed(const char *image_config_path,
                                        ImageConfigNS::ImageConfig &cfg,
                                        const std::string &dev_id,
                                        const BeforeOpenUpperFn &before_open_upper = nullptr,
                                        const PrevalidatedUndo *expected_undo = nullptr);
    int read_global_config_and_set();
    std::pair<std::string, std::string> reload_auth(const char *remote_path);
    void set_result_file(std::string &filename, std::string &data,
                         const rapidjson::Value *cfg = nullptr,
                         const char *config_path = nullptr);
    std::string m_config_path;
    std::unordered_map<std::string, ImageFile*> m_image_files; // dev_id -> ImageFile*
};

ImageService *create_image_service(const char *config_path = nullptr);

int load_cred_from_file(const std::string path, const std::string &remote_path,
                        std::string &username, std::string &password);

void destroy();
