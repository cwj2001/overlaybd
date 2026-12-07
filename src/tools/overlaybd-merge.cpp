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
#include <photon/fs/localfs.h>
#include <photon/fs/virtual-file.h>
#include <photon/fs/extfs/extfs.h>
#include <photon/photon.h>
#include "../overlaybd/zfile/zfile.h"
#include <fcntl.h>
#include <inttypes.h>
#include <string>
#include <stdio.h>
#include <stdlib.h>
#include <sys/stat.h>
#include <sys/types.h>
#include <unistd.h>
#include "../image_service.h"
#include "../image_file.h"
#include "../overlaybd/registryfs/registryfs.h"
#include "../overlaybd/tar/tar_file.h"
#include "CLI11.hpp"
#include "comm_func.h"
#include "sha256file.h"

using namespace std;
using namespace photon::fs;

std::string image_config_path, input_path, output, config_path, sha256_checksum;
int upload_bs = 65536;
bool zfile = false, verbose = false, tar = false;
std::string upload_url, cred_file_path, tls_key_path, tls_cert_path;

IFile *upload_builder = nullptr, *rst = nullptr;


class FIFOFile : public VirtualReadOnlyFile {
public:
    IFile *m_fifo;

    FIFOFile(IFile *fifo): m_fifo(fifo) { }
    ~FIFOFile() { delete m_fifo; }

    ssize_t read(void *buf, size_t count) override {
        size_t left = count;
        char *pos = (char *) buf;
        LOG_DEBUG(VALUE(count));
        while (left > 0) {
            ssize_t readn = m_fifo->read(pos, left);
            if (readn < 0 || readn > (ssize_t) left) {
                LOG_ERRNO_RETURN(0, -1, "failed to read fifo", VALUE(left), VALUE(readn));
            }
            left -= (size_t) readn;
            pos += readn;
            LOG_DEBUG("fifo read", VALUE(readn));
        }
        LOG_DEBUG(VALUE(left));
        return count - left;
    }

    int fstat(struct stat *buf) override {
        return m_fifo->fstat(buf);
    }

    UNIMPLEMENTED_POINTER(IFileSystem *filesystem() override);
    UNIMPLEMENTED(off_t lseek(off_t offset, int whence) override);
    UNIMPLEMENTED(ssize_t readv(const struct iovec *iov, int iovcnt) override);
    UNIMPLEMENTED(ssize_t preadv(const struct iovec *iov, int iovcnt, off_t offset) override);
};

int main(int argc, char **argv) {

    CLI::App app{"this is overlaybd-merge, merge multiple overlaybd layers into a single."};

    app.add_flag("--verbose", verbose, "output debug info")->default_val(false);
    app.add_option("--service_config_path", config_path, "overlaybd image service config path")->type_name("FILEPATH")->check(CLI::ExistingFile)->default_val("/etc/overlaybd/overlaybd.json");
    app.add_flag("--compress", zfile, "do zfile compression for the output layer")->run_callback_for_default()->default_val(true);
    app.add_flag("-t", tar, "wrapper with tar")->default_val(false);

    app.add_option("--upload", upload_url, "upload to remote registry URL while generating merged layer.");
    app.add_option("--upload_bs", upload_bs, "block size for upload, in KB")->default_val(262144);
    app.add_option("--cred_file_path", cred_file_path, "cred file path for registryfs")->type_name("FILEPATH")->check(CLI::ExistingFile);
    app.add_option("--tls_key_path", tls_key_path, "TLSKeyPairPath for private Registry")->type_name("FILEPATH")->check(CLI::ExistingFile);
    app.add_option("--tls_cert_path", tls_cert_path, "TLSCertPath for private Registry")->type_name("FILEPATH")->check(CLI::ExistingFile);


    app.add_option("image_config_path", image_config_path, "overlaybd image config path")->type_name("FILEPATH")->check(CLI::ExistingFile)->required();
    app.add_option("output", output, "compacted layer path")->type_name("FILEPATH");

    CLI11_PARSE(app, argc, argv);

    set_log_output_level(verbose ? 0 : 1);

    if (tar && (upload_url.empty() == false)) {
        rst = new_tar_file_adaptor(rst);
    }
    photon::init(photon_event_engine_from_config(config_path), photon::INIT_IO_DEFAULT);
    DEFER({photon::fini();});


    ImageService *imgservice = nullptr;
    photon::fs::IFile *imgfile = nullptr;
    create_overlaybd(config_path, image_config_path, imgservice, imgfile);
    if (imgfile == nullptr) {
        fprintf(stderr, "failed to create image file\n");
        exit(-1);
    }
     DEFER({
        delete imgfile;
        delete imgservice;
    });
    photon::fs::IFile *local_file = open_localfile_adaptor(output.c_str(), O_CREAT|O_TRUNC|O_RDWR, 0644);
    if (local_file == nullptr){
        fprintf(stderr, "failed to create output file\n");
        return -1;
    }
    rst = local_file;
    photon::fs::IFile *zfile_builder = nullptr;
    ZFile::CompressOptions opt;
    opt.verify = 1;
    ZFile::CompressArgs zfile_args(opt);
    DEFER({
        delete zfile_builder;
        delete upload_builder;
        delete local_file;
    });

    if (zfile) {
        if (!upload_url.empty()) {
            LOG_INFO("enable upload. URL: `, upload_bs: `, tls_key_path: `, tls_cert_path: `", upload_url, upload_bs, tls_key_path, tls_cert_path);
            upload_builder = create_uploader(&zfile_args, rst, upload_url, cred_file_path, 2, upload_bs, tls_key_path, tls_cert_path);
            if (upload_builder == nullptr) {
                return -1;
            }
            rst = upload_builder;
        }
        zfile_builder = ZFile::new_zfile_builder(rst, &zfile_args, false);
        if (zfile_builder == nullptr) {
            fprintf(stderr, "failed to create zfile\n");
            return -1;
        }
        rst = zfile_builder;
    }
    if (((ImageFile*)imgfile)->compact(rst)!=0){
        fprintf(stderr, "failed to compact\n");
        return -1;
    }
    if (rst->close() < 0) {
        fprintf(stderr, "failed to close output file\n");
        return -1;
    }
    delete zfile_builder;
    zfile_builder = nullptr;
    string digest = "";
    if (upload_builder != nullptr) {
        if (local_file->fsync() < 0) {
            fprintf(stderr, "failed to sync output file before upload finalize\n");
            return -1;
        }
        if (registry_uploader_fini(upload_builder, digest) != 0) {
            fprintf(stderr, "failed to upload\n");
            return -1;
        }
    }
    delete upload_builder;
    upload_builder = nullptr;
    if (rst != local_file && local_file->close() < 0) {
        fprintf(stderr, "failed to close local output file\n");
        if (!digest.empty()) {
            fprintf(stderr, "remote blob '%s' was uploaded before local close failed\n",
                    digest.c_str());
        }
        return -1;
    }
    fprintf(stderr, "%s\n", digest.c_str());
    return 0;
}
