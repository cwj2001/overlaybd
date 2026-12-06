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

#include <photon/common/alog.h>
#include <photon/common/alog-stdstring.h>
#include <photon/fs/forwardfs.h>
#include <photon/fs/localfs.h>
#include <photon/photon.h>
#include "../overlaybd/lsmt/file.h"
#include "../overlaybd/zfile/zfile.h"
#include "../overlaybd/tar/tar_file.h"
#include <errno.h>
#include <fcntl.h>
#include <inttypes.h>
#include <string>
#include <stdio.h>
#include <stdlib.h>
#include <sys/stat.h>
#include <sys/syscall.h>
#include <sys/types.h>
#include <unistd.h>
#include "CLI11.hpp"
#include "comm_func.h"
#include "../overlaybd/registryfs/registryfs.h"


using namespace std;
using namespace LSMT;
using namespace photon::fs;

string commit_msg;
string uuid, parent_uuid;
std::string algorithm;
int block_size = -1;
std::string data_file_path, index_file_path, commit_file_path, remote_mapping_file;
bool compress_zfile = false;
bool build_turboOCI = false;
bool build_fastoci = false;
bool tar = false, rm_old = false, seal = false, commit_sealed = false;
bool verbose = false;
int compress_threads = 1;
std::string upload_url, cred_file_path, tls_key_path, tls_cert_path;
ssize_t upload_bs = 262144;


IFile *open_file(IFileSystem *fs, const char *fn, int flags, mode_t mode = 0) {
    auto file = fs->open(fn, flags, mode);
    if (!file) {
        fprintf(stderr, "failed to open file '%s', %d: %s\n", fn, errno, strerror(errno));
        exit(-1);
    }
    return file;
}

int main(int argc, char **argv) {

    CLI::App app{"this is overlaybd-commit"};
    app.add_option("-m", commit_msg, "add some custom message if needed");
    app.add_option("--uuid", uuid, "uuid");
    app.add_option("-p,--parent-uuid", parent_uuid, "parent uuid");
    app.add_flag("-z", compress_zfile, "compress to zfile")->default_val(false);
    app.add_flag("-t", tar, "wrapper with tar")->default_val(false);
    app.add_flag("-f", rm_old, "force compress. unlink exist")->default_val(false);
    app.add_option("--algorithm", algorithm, "compress algorithm, [lz4|zstd](default lz4)");
    app.add_option(
           "--bs", block_size,
           "The size of a data block in KB. Must be a power of two between 4K~64K [4/8/16/32/64](default 4)");
    app.add_flag("--turboOCI", build_turboOCI, "commit using turboOCIv1 format")->default_val(false);
    app.add_flag("--fastoci", build_fastoci, "commit using turboOCIv1 format (depracated)")->default_val(false);
    app.add_option("data_file", data_file_path, "data file path")->type_name("FILEPATH")->check(CLI::ExistingFile)->required();
    app.add_option("index_file", index_file_path, "index file path")->type_name("FILEPATH");
    app.add_option("commit_file", commit_file_path, "commit file path")->type_name("FILEPATH");
    app.add_flag("--seal", seal, "seal only, data_file is output itself")->default_val(false);
    app.add_flag("--commit_sealed", commit_sealed, "commit sealed, index_file is output")->default_val(false);
    app.add_option("--compress_threads", compress_threads, "compress threads")->default_val(1);
    app.add_flag("--verbose", verbose, "output debug info")->default_val(false);
    app.add_option("--upload", upload_url, "registry upload url");
    app.add_option("--upload_bs", upload_bs, "block size for upload, in KB");
    app.add_option("--cred_file_path", cred_file_path, "cred file path for registryfs")->type_name("FILEPATH")->check(CLI::ExistingFile);
    app.add_option("--tls_key_path", tls_key_path, "TLSKeyPairPath for private Registry")->type_name("FILEPATH")->check(CLI::ExistingFile);
    app.add_option("--tls_cert_path", tls_cert_path, "TLSCertPath for private Registry")->type_name("FILEPATH")->check(CLI::ExistingFile);



    CLI11_PARSE(app, argc, argv);
    build_turboOCI = build_turboOCI || build_fastoci;
    set_log_output_level(verbose ? 0 : 1);
    if (tar && (upload_url.empty() == false)){
        fprintf(stderr, "unsupport option with '-t' and '--upload' at the same time.");
        exit(-1);
    }
    photon::init(photon::INIT_EVENT_DEFAULT, photon::INIT_IO_DEFAULT);
    DEFER({photon::fini();});

    IFileSystem *lfs = new_localfs_adaptor();

    IFile* fdata = open_file(lfs, data_file_path.c_str(), O_RDWR, 0);
    IFileRW* fin = nullptr;
    if (build_turboOCI) {
        LOG_INFO("commit LSMTWarpFile with args: {index_file: `, fsmeta: `}",
            index_file_path, data_file_path);
        IFile* findex = open_file(lfs, index_file_path.c_str(), O_RDONLY, 0);
        fin = open_warpfile_rw(findex, fdata, nullptr, true);
    } else if (commit_sealed) {
        fin = (IFileRW*)open_file_ro(fdata, true);
        commit_file_path = index_file_path; // the second param is for commit path
    } else {
        IFile* findex = open_file(lfs, index_file_path.c_str(), O_RDONLY, 0);
        fin = open_file_rw(fdata, findex, true);
    }
    if (!fin) {
        if (errno != 0)
            fprintf(stderr, "failed to open input layer, %d: %s\n", errno, strerror(errno));
        else
            fprintf(stderr, "failed to open input layer\n");
        return -1;
    }

    if (seal) {
        if (fin->close_seal() < 0) {
            fprintf(stderr, "failed to perform seal, %d: %s\n", errno, strerror(errno));
            return -1;
        }
        delete fin;
        return 0;
    }

    if (commit_file_path.empty()) {
        fprintf(stderr, "commit file path is required\n");
        delete fin;
        return -1;
    }
    if (!rm_old) {
        struct stat st = {};
        if (lfs->lstat(commit_file_path.c_str(), &st) == 0) {
            fprintf(stderr, "output file '%s' already exists\n", commit_file_path.c_str());
            delete fin;
            return -1;
        }
    }
    std::string staging_dir;
    auto slash = commit_file_path.find_last_of('/');
    if (slash != std::string::npos) {
        staging_dir = commit_file_path.substr(0, slash + 1);
    }
    class OpenedFileFS : public photon::fs::ForwardFS {
        IFile *m_file;
    public:
        OpenedFileFS(IFileSystem *fs, IFile *f) : ForwardFS(fs), m_file(f) {}
        ~OpenedFileFS() override {
            delete m_file;
        }
        IFile *open(const char *, int, mode_t) override {
            IFile *f = m_file;
            m_file = nullptr;
            return f;
        }
        IFile *open(const char *, int) override {
            IFile *f = m_file;
            m_file = nullptr;
            return f;
        }
    };
    std::string staging_path;
    auto open_staging_file = [&](bool use_tar) -> IFile * {
        const pid_t pid = ::getpid();
        for (int attempt = 0; attempt < 1000; ++attempt) {
            staging_path = staging_dir + ".overlaybd-commit.tmp." + std::to_string(pid) + "." +
                           std::to_string(attempt);
            IFile *f = lfs->open(staging_path.c_str(), O_RDWR | O_EXCL | O_CREAT,
                                 S_IRUSR | S_IWUSR | S_IRGRP | S_IROTH);
            if (!f) {
                if (errno == EEXIST) {
                    continue;
                }
                fprintf(stderr, "failed to open file '%s', %d: %s\n", staging_path.c_str(),
                        errno, strerror(errno));
                exit(-1);
            }
            if (!use_tar) {
                return f;
            }
            IFileSystem *tarfs = new_tar_fs_adaptor(new OpenedFileFS(lfs, f));
            IFile *tf = tarfs->open(staging_path.c_str(), O_RDWR,
                                    S_IRUSR | S_IWUSR | S_IRGRP | S_IROTH);
            int saved = errno;
            delete tarfs;
            if (!tf) {
                lfs->unlink(staging_path.c_str());
                fprintf(stderr, "failed to open tar staging file '%s', %d: %s\n",
                        staging_path.c_str(), saved, strerror(saved));
                exit(-1);
            }
            return tf;
        }
        fprintf(stderr, "failed to allocate staging file for '%s'\n", commit_file_path.c_str());
        exit(-1);
    };

    IFile *fout = nullptr;
    IFile *out = nullptr;

    IFile *zfile_builder = nullptr;
    IFile *upload_builder = nullptr;
    ZFile::CompressOptions opt;
    ZFile::CompressArgs *zfile_args = nullptr;
    opt.verify = 1;
    int ret = 0;
    if (compress_zfile) {
        if (algorithm == "") {
            algorithm = "lz4";
        }
        if (algorithm == "lz4") {
            opt.algo = ZFile::CompressOptions::LZ4;
        } else if (algorithm == "zstd") {
            opt.algo = ZFile::CompressOptions::ZSTD;
        } else {
            fprintf(stderr, "invalid '--algorithm' parameters.\n");
            exit(-1);
        }
        if (block_size == -1) {
            block_size = 4;
        }
        opt.block_size = block_size * 1024;
        if ((opt.block_size & (opt.block_size - 1)) != 0 || (block_size > 64 || block_size < 4)) {
            fprintf(stderr, "invalid '--bs' parameters.\n");
            exit(-1);
        }
        fout = open_staging_file(tar);
        out = fout;

        zfile_args = new ZFile::CompressArgs(opt);
        zfile_args->workers = compress_threads;
        zfile_args->overwrite_header = true;

        if (!upload_url.empty()) {
            LOG_INFO("enable upload. URL: `, upload_bs: `, tls_key_path: `, tls_cert_path: `", upload_url, upload_bs, tls_key_path, tls_cert_path);
            upload_builder = create_uploader(zfile_args, out, upload_url, cred_file_path, 2, upload_bs, tls_key_path, tls_cert_path);
            if (!upload_builder) {
                fprintf(stderr, "failed to initialize uploader\n");
                ret = -1;
            } else {
                out = upload_builder;
            }
        }
        if (ret == 0) {
            zfile_builder = ZFile::new_zfile_builder(out, zfile_args, false);
            if (!zfile_builder) {
                fprintf(stderr, "failed to initialize zfile builder, %d: %s\n", errno,
                        strerror(errno));
                ret = -1;
            } else {
                out = zfile_builder;
            }
        }
    } else {
        if (algorithm != "" || block_size != 0) {
            fprintf(stderr, "WARNING option '--bs' and '--algorithm' will be ignored without '-z'\n");
        }
        fout = open_staging_file(false);
        out = fout;
    }

    CommitArgs args(out);
    if (!uuid.empty()) {
        memset(args.uuid.data, 0, UUID::String::LEN);
        memcpy(args.uuid.data, uuid.c_str(), uuid.length());
        LOG_INFO("uuid: `", args.uuid);
    }
    if (!parent_uuid.empty()) {
        memset(args.parent_uuid.data, 0, UUID::String::LEN);
        memcpy(args.parent_uuid.data, parent_uuid.c_str(), parent_uuid.length());
        LOG_INFO("parent uuid: `", args.parent_uuid);
    }
    if (commit_msg != "") {
        args.user_tag = const_cast<char *>(commit_msg.c_str());
    }
    bool fout_closed = false;
    if (ret == 0) {
        ret = fin->commit(args);
        if (ret < 0) {
            fprintf(stderr, "failed to perform commit(), %d: %s\n", errno, strerror(errno));
        }
        int close_ret = out->close();
        if (out == fout) {
            fout_closed = true;
        }
        if (close_ret < 0) {
            fprintf(stderr, "failed to close output file, %d: %s\n", errno, strerror(errno));
            if (ret == 0) {
                ret = close_ret;
            }
        }
    }
    delete zfile_builder;
    if (zfile_args) {
        delete zfile_args;
    }
    string digest = "";
    // RegistryUploader reads fout until registry_uploader_fini() completes, so
    // remote blob finalization runs after fout->fsync() and before fout->close()
    // and local publish. If local close or publish fails afterward, this command
    // still exits non-zero even though the remote blob may already exist.
    if (ret == 0 && upload_builder != nullptr) {
        if (fout != nullptr && fout->fsync() < 0) {
            fprintf(stderr, "failed to sync output file before upload finalize, %d: %s\n", errno,
                    strerror(errno));
            ret = -1;
        } else if (registry_uploader_fini(upload_builder, digest) != 0) {
            fprintf(stderr, "failed to commit or upload\n");
            ret = -1;
        }
    }
    delete upload_builder;
    if (!fout_closed && fout != nullptr) {
        int fout_close_ret = fout->close();
        fout_closed = true;
        if (fout_close_ret < 0) {
            fprintf(stderr, "failed to finalize output file, %d: %s\n", errno, strerror(errno));
            if (ret == 0) {
                ret = fout_close_ret;
            }
        }
    }
    delete fout;
    delete fin;
    if (ret != 0) {
        if (!digest.empty()) {
            fprintf(stderr, "remote blob '%s' was uploaded before local finalization failed\n",
                    digest.c_str());
        }
        if (!staging_path.empty()) {
            lfs->unlink(staging_path.c_str());
        }
        return -1;
    }
    if (rm_old) {
        if (lfs->rename(staging_path.c_str(), commit_file_path.c_str()) != 0) {
            fprintf(stderr, "failed to publish '%s', %d: %s\n", commit_file_path.c_str(), errno,
                    strerror(errno));
            if (!digest.empty()) {
                fprintf(stderr, "remote blob '%s' was uploaded before local publish failed\n",
                        digest.c_str());
            }
            lfs->unlink(staging_path.c_str());
            return -1;
        }
    } else {
        int pub_ret = -1;
#ifdef SYS_renameat2
#ifndef RENAME_NOREPLACE
#define RENAME_NOREPLACE (1 << 0)
#endif
        pub_ret = static_cast<int>(::syscall(SYS_renameat2, AT_FDCWD, staging_path.c_str(),
                                             AT_FDCWD, commit_file_path.c_str(),
                                             RENAME_NOREPLACE));
#else
        errno = ENOSYS;
#endif
        if (pub_ret != 0 && (errno == ENOSYS || errno == EINVAL)) {
            if (lfs->link(staging_path.c_str(), commit_file_path.c_str()) == 0) {
                if (lfs->unlink(staging_path.c_str()) != 0) {
                    fprintf(stderr,
                            "published '%s', but failed to clean up staging file '%s', %d: %s\n",
                            commit_file_path.c_str(), staging_path.c_str(), errno,
                            strerror(errno));
                    if (!digest.empty()) {
                        fprintf(stderr, "remote blob '%s' was already uploaded\n", digest.c_str());
                    }
                    return -1;
                }
                pub_ret = 0;
            }
        }
        if (pub_ret != 0) {
            fprintf(stderr, "failed to publish '%s', %d: %s\n", commit_file_path.c_str(), errno,
                    strerror(errno));
            if (!digest.empty()) {
                fprintf(stderr, "remote blob '%s' was uploaded before local publish failed\n",
                        digest.c_str());
            }
            lfs->unlink(staging_path.c_str());
            return -1;
        }
    }
    fprintf(stderr, "%s\n", digest.c_str());
    printf("overlaybd-commit has committed files SUCCESSFULLY\n");
    return 0;
}
