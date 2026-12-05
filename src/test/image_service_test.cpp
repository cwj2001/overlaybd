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

#include <gtest/gtest.h>
#include "photon/common/alog.h"
#include "photon/thread/thread.h"
#include "photon/net/http/server.h"
#include "photon/net/socket.h"
#include "photon/photon.h"
#include "photon/net/http/url.h"
#include "photon/net/socket.h"
#include "photon/io/fd-events.h"
#include "photon/net/curl.h"
#include "../version.h"
#include <photon/net/http/client.h>
#include <photon/fs/localfs.h>

#include <unistd.h>
#include <fcntl.h>
#include <dirent.h>
#include <sys/vfs.h>
#include <algorithm>
#include <fstream>
#include <memory>
#include <thread>
#include <photon/thread/thread11.h>

#include "../image_service.cpp"
#include "../image_service.h"
#include "../image_file.h"
#include "../switch_file.h"
#include "../tools/comm_func.h"
#include "../tools/sha256file.h"
#include "../overlaybd/lsmt/file.h"

char *test_ua = nullptr;

photon::net::ISocketServer *new_server(std::string ip, uint16_t port) {
    auto server = photon::net::new_tcp_socket_server();
    server->timeout(1000UL*1000);
    server->setsockopt<int>(SOL_SOCKET, SO_REUSEPORT, 1);
    server->bind(port, photon::net::IPAddr(ip.c_str()));
    server->listen();
    server->set_handler(nullptr);
    server->start_loop();
    return server;
}

TEST(ImageTest, AccelerateURL) {
    auto server = new_server("127.0.0.1", 64208);
    DEFER(delete server);

    EXPECT_EQ(check_accelerate_url("https://127.0.0.1:64208"), true);
    EXPECT_EQ(check_accelerate_url("https://localhost:64208/accelerate"), true);
    EXPECT_EQ(check_accelerate_url("https://127.0.0.1:64208/accelerate"), true);

    EXPECT_EQ(check_accelerate_url("aaa"), false);
    EXPECT_EQ(check_accelerate_url("https://localhost:64209/accelerate"), false);
    EXPECT_EQ(check_accelerate_url("https://127.0.0.1:64209/accelerate"), false);

}


int request_metrics() {
      auto request = new photon::net::cURL();
    DEFER({ delete request; });

    auto request_url = "localhost:9863/metrics";
    LOG_INFO("request url: `", request_url);
    photon::net::StringWriter writer;
    auto ret = request->GET(request_url, &writer, (int64_t)1000000);
    if (ret != 200) {
        LOG_ERRNO_RETURN(0, -1, "connect to exporter failed. http response code: `", ret);
    }
    LOG_INFO("response: `", writer.string);
    return 0;
}

TEST(ImageTest, failover) {
    system("mkdir -p /tmp/overlaybd /var/log");
    system("echo \'{\"enableAudit\":false,\"logPath\":\"\",\"p2pConfig\":{\"enable\":true,\"address\":\"localhost:64210\"}}\'>/tmp/overlaybd/config.json");
    ImageService *is = create_image_service("/tmp/overlaybd/config.json");
    is->enable_acceleration();
    EXPECT_EQ(is->global_fs.remote_fs, is->global_fs.cached_fs);
    EXPECT_NE(is->global_fs.remote_fs, is->global_fs.srcfs);

    auto server = new_server("127.0.0.1", 64210);
    is->enable_acceleration();
    EXPECT_NE(is->global_fs.remote_fs, is->global_fs.cached_fs);
    EXPECT_EQ(is->global_fs.remote_fs, is->global_fs.srcfs);

    delete server;
    is->enable_acceleration();
    EXPECT_EQ(is->global_fs.remote_fs, is->global_fs.cached_fs);
    EXPECT_NE(is->global_fs.remote_fs, is->global_fs.srcfs);
    EXPECT_NE(request_metrics(), 0);

    delete is;
}


TEST(ImageTest, enableMetrics) {
    system("mkdir -p /tmp/overlaybd /var/log");
    system("echo \'{\"enableAudit\":false,\"logPath\":\"\",\"p2pConfig\":{\"enable\":true,\"address\":\"localhost:64210\"}, \"exporterConfig\": {\"enable\": true}}\'>/tmp/overlaybd/config.json");
    ImageService *is = create_image_service("/tmp/overlaybd/config.json");
    is->enable_acceleration();
    EXPECT_EQ(is->global_fs.remote_fs, is->global_fs.cached_fs);
    EXPECT_NE(is->global_fs.remote_fs, is->global_fs.srcfs);
    EXPECT_EQ(request_metrics(), 0);

    auto server = new_server("127.0.0.1", 64210);
    is->enable_acceleration();
    EXPECT_NE(is->global_fs.remote_fs, is->global_fs.cached_fs);
    EXPECT_EQ(is->global_fs.remote_fs, is->global_fs.srcfs);
    EXPECT_EQ(request_metrics(), 0);

    delete server;
    delete is;
}


int ua_check_handler(void*, photon::net::http::Request &req, photon::net::http::Response &resp, std::string_view) {
    auto ua = req.headers["User-Agent"];
    LOG_DEBUG(VALUE(ua));
    EXPECT_EQ(ua, test_ua);
    resp.set_result(200);
    LOG_INFO("expected UA: `", test_ua);
    std::string str = "success";
    resp.headers.content_length(7);
    resp.write((void*)str.data(), str.size());
    return 0;
}


TEST(http_client, user_agent) {
    auto tcpserver = photon::net::new_tcp_socket_server();
    DEFER(delete tcpserver);
    tcpserver->bind(18731);
    tcpserver->listen();
    auto server = photon::net::http::new_http_server();
    DEFER(delete server);
    server->add_handler({nullptr, &ua_check_handler});
    tcpserver->set_handler(server->get_connection_handler());
    tcpserver->start_loop();

    test_ua = "mytestUA";

    std::string target_get = "http://localhost:18731/file";
    auto client = photon::net::http::new_http_client();
    client->set_user_agent(test_ua);
    DEFER(delete client);
    auto op = client->new_operation(photon::net::http::Verb::GET, target_get);
    DEFER(client->destroy_operation(op));
    op->req.headers.content_length(0);
    client->call(op);
    EXPECT_EQ(op->status_code, 200);
    std::string buf;
    buf.resize(op->resp.headers.content_length());
    op->resp.read((void*)buf.data(), op->resp.headers.content_length());
    LOG_DEBUG(VALUE(buf));
    EXPECT_EQ(true, buf == "success");
}

class DevIDGetTest : public ::testing::Test {
public:
    virtual void SetUp() override {}
    virtual void TearDown() override {}
};

TEST_F(DevIDGetTest, get_dev_id) {
    std::string config_path, dev_id;
    parse_config_and_dev_id("path/to/config.v1.json;123", config_path, dev_id);
    EXPECT_EQ(config_path, "path/to/config.v1.json");
    EXPECT_EQ(dev_id, "123");

    parse_config_and_dev_id("path/to/config.v1.json", config_path, dev_id);
    EXPECT_EQ(config_path, "path/to/config.v1.json");
    EXPECT_EQ(dev_id, "");
}

class DevIDRegisterTest : public DevIDGetTest {
public:
    ImageService *imgservice;
    const std::string test_dir = "/tmp/overlaybd";
    const std::string global_config_path = test_dir + "/global_config.json";
    const std::string image_config_path = test_dir + "/image_config.json";
    std::string global_config_content = R"delimiter({
    "enableAudit": false,
    "logPath": "",
    "p2pConfig": {
        "enable": false,
        "address": "localhost:64210"
    }
})delimiter";
    std::string image_config_content = R"delimiter({
    "lowers" : [
        {
            "file" : "/opt/overlaybd/baselayers/ext4_64"
        }
    ]
})delimiter";

    virtual void SetUp() override {
        system(("mkdir -p " + test_dir).c_str());

        system(("echo \'" + global_config_content + "\' > " + global_config_path).c_str());
        LOG_INFO("Global config file: ");
        system(("cat " + global_config_path).c_str());

        system(("echo \'" + image_config_content + "\' > " + image_config_path).c_str());
        LOG_INFO("Image config file: ");
        system(("cat " + image_config_path).c_str());

        imgservice = create_image_service(global_config_path.c_str());
        if(imgservice == nullptr) {
            LOG_ERROR("failed to create image service");
            exit(-1);
        }
    }
    virtual void TearDown() override {
        delete imgservice;
        system(("rm -rf " + test_dir).c_str());
    }
};

TEST_F(DevIDRegisterTest, register_dev_id) {
    ImageFile* imagefile0 = imgservice->create_image_file(image_config_path.c_str(), "");
    ImageFile* imagefile1 = imgservice->create_image_file(image_config_path.c_str(), "111");
    ImageFile* imagefile2 = imgservice->create_image_file(image_config_path.c_str(), "222");
    ImageFile* imagefile3 = imgservice->create_image_file(image_config_path.c_str(), "333");

    EXPECT_NE(imagefile0, nullptr);
    EXPECT_NE(imagefile1, nullptr);
    EXPECT_NE(imagefile2, nullptr);
    EXPECT_NE(imagefile3, nullptr);

    EXPECT_EQ(imgservice->find_image_file(""), nullptr);
    EXPECT_EQ(imgservice->find_image_file("111"), imagefile1);
    EXPECT_EQ(imgservice->find_image_file("222"), imagefile2);
    EXPECT_EQ(imgservice->find_image_file("333"), imagefile3);

    delete imagefile2;

    EXPECT_EQ(imgservice->find_image_file(""), nullptr);
    EXPECT_EQ(imgservice->find_image_file("111"), imagefile1);
    EXPECT_EQ(imgservice->find_image_file("222"), nullptr);
    EXPECT_EQ(imgservice->find_image_file("333"), imagefile3);

    ImageFile* dup = imgservice->create_image_file(image_config_path.c_str(), "111");

    EXPECT_EQ(dup, nullptr);
    EXPECT_EQ(imgservice->find_image_file("111"), imagefile1);

    delete imagefile0;
    delete imagefile1;
    delete imagefile3;
}

class HTTPServerTest : public DevIDRegisterTest {
public:
    virtual void SetUp() override {
        global_config_content = R"delimiter({
    "enableAudit": false,
    "logLevel": 1,
    "logPath": "",
    "p2pConfig": {
        "enable": false,
        "address": "localhost:64210"
    },
    "serviceConfig": {
        "enable": true
    }
})delimiter";

        DevIDRegisterTest::SetUp();
    }
    int request_snapshot(const char* request_url) {
        // auto request = new photon::net::cURL();
        // DEFER({ delete request; });

        // LOG_INFO("request url: `", request_url);
        // photon::net::StringWriter writer;
        // auto ret = request->POST(request_url, &writer, (int64_t)1000000);
        // LOG_INFO("response: `", writer.string);
        // return ret;

        auto client = photon::net::http::new_http_client();
        DEFER(delete client);
        auto op = client->new_operation(photon::net::http::Verb::GET, request_url);
        DEFER(client->destroy_operation(op));
        op->req.headers.content_length(0);
        // std::cout << "op->req.target(): " << op->req.target() << " op->req.query(): " << op->req.query() << std::endl;
        client->call(op);
        auto code = op->status_code;
        std::string buf;
        buf.resize(op->resp.headers.content_length());
        op->resp.read((void*)buf.data(), op->resp.headers.content_length());
        LOG_INFO(VALUE(buf));

        return code;
    }
};

TEST_F(HTTPServerTest, http_server) {
    ImageFile* imgfile = imgservice->create_image_file(image_config_path.c_str(), "123");
    EXPECT_NE(imgfile, nullptr);

    EXPECT_EQ(request_snapshot("http://localhost:9862/snapshot"), 400);
    EXPECT_EQ(request_snapshot("http://localhost:9862/snapshot?V#RNWQC&*@#"), 400);
    EXPECT_EQ(request_snapshot("http://localhost:9862/snapshot?dev_id=&config=/tmp/overlaybd/config.json"), 400);
    EXPECT_EQ(request_snapshot("http://localhost:9862/snapshot?dev_id=456&config=/tmp/overlaybd/config.json"), 404);
    EXPECT_EQ(request_snapshot("http://localhost:9862/snapshot?dev_id=123&config=/tmp/overlaybd/config.json"), 500);

    delete imgfile;
}

#define PREADV_SINGLE(file, buf, count, offset) ({ \
    struct iovec iov = { .iov_base = (void *)buf, .iov_len = count }; \
    (file)->preadv(&iov, 1, offset); \
})

#define PWRITEV_SINGLE(file, buf, count, offset) ({ \
    struct iovec iov = { .iov_base = (void *)buf, .iov_len = count }; \
    (file)->pwritev(&iov, 1, offset); \
})

class CreateSnapshotTest : public DevIDRegisterTest {
public:
    const std::string new_image_config_path = test_dir + "/new_image_config.json";
    std::string new_image_config_content = R"delimiter({
    "lowers" : [
        {
            "file" : "/opt/overlaybd/baselayers/ext4_64"
        },
        {
            "file" : "/tmp/overlaybd/data0.lsmt"
        }
    ],
    "upper": {
        "index": "/tmp/overlaybd/index1.lsmt",
        "data": "/tmp/overlaybd/data1.lsmt"
    }
})delimiter";
    virtual void SetUp() override {
        image_config_content = R"delimiter({
    "lowers" : [
        {
            "file" : "/opt/overlaybd/baselayers/ext4_64"
        }
    ],
    "upper": {
        "index": "/tmp/overlaybd/index0.lsmt",
        "data": "/tmp/overlaybd/data0.lsmt"
    }
})delimiter";

        DevIDRegisterTest::SetUp();

        system(("echo \'" + new_image_config_content + "\' > " + new_image_config_path).c_str());
        LOG_INFO("New image config file: ");
        system(("cat " + new_image_config_path).c_str());

        srand(154574045);
    }

    void create_file_rw(const char *data_name, const char *index_name, bool sparse = false) {
        auto fdata = photon::fs::open_localfile_adaptor(data_name, O_RDWR | O_CREAT | O_TRUNC, S_IRWXU);
        auto findex = photon::fs::open_localfile_adaptor(index_name, O_RDWR | O_CREAT | O_TRUNC, S_IRWXU);
        LSMT::LayerInfo args(fdata, findex);
        args.rw_type = sparse ? LSMT::RWType::Sparse : LSMT::RWType::Append;
        args.virtual_size = 64 << 20;
        auto file = LSMT::create_file_rw(args, true);
        delete file;
    }

    static off_t file_size(const std::string &path) {
        struct stat st;
        return ::stat(path.c_str(), &st) == 0 ? st.st_size : -1;
    }

    static void write_file(const std::string &path, const std::string &content) {
        int fd = ::open(path.c_str(), O_WRONLY | O_CREAT | O_TRUNC, 0644);
        ASSERT_GE(fd, 0) << path;
        EXPECT_EQ(::write(fd, content.data(), content.size()), (ssize_t)content.size());
        ::close(fd);
    }

    static void append_bytes(const std::string &path, size_t count) {
        int fd = ::open(path.c_str(), O_WRONLY | O_APPEND);
        ASSERT_GE(fd, 0) << path;
        std::string junk(count, 'x');
        EXPECT_EQ(::write(fd, junk.data(), count), (ssize_t)count);
        ::close(fd);
    }

    std::string move_record(const std::string &data_path, const std::string &move_to) {
        return data_path + "\n" + move_to + "\n";
    }
};

TEST_F(CreateSnapshotTest, create_snapshot) {
    // imagefile0->pwrite( buf, 0, 1MB)
    // imagefile0->restack(xxx) //s config.v1.json.new
    // imagefile1->pread(buf1, 0, 1MB) imagefile0->pread(buf0...)
    create_file_rw("/tmp/overlaybd/data0.lsmt", "/tmp/overlaybd/index0.lsmt");
    create_file_rw("/tmp/overlaybd/data1.lsmt", "/tmp/overlaybd/index1.lsmt");
    
    ImageFile* imgfile0 = imgservice->create_image_file(image_config_path.c_str(), "");
    EXPECT_NE(imgfile0, nullptr);

    auto len = 1 << 20;
    ssize_t ret;
    ALIGNED_MEM4K(buf, len);
    ALIGNED_MEM4K(buf0, len);
    ALIGNED_MEM4K(buf1, len);

    for (auto i = 0; i < len; i++) {
        auto j = rand() % 256;
        buf[i] = j;
    }
    ret = PWRITEV_SINGLE(imgfile0, buf, len, 0);
    EXPECT_EQ(ret, len);

    EXPECT_EQ(imgfile0->create_snapshot(new_image_config_path.c_str()), 0);

    ImageFile* imgfile1 = imgservice->create_image_file(image_config_path.c_str(), "");
    EXPECT_NE(imgfile1, nullptr);

    std::cout << "create_snapshot & verify" << std::endl;
    ret = PREADV_SINGLE(imgfile0, buf0, len, 0);
    EXPECT_EQ(ret, len);
    ret = PREADV_SINGLE(imgfile1, buf1, len, 0);
    EXPECT_EQ(ret, len);
    for(auto i = 0; i < len; i++) {
        EXPECT_EQ(buf0[i], buf1[i]);
        EXPECT_EQ(buf0[i], buf[i]);
    }

    for (auto i = 0; i < len / 2; i++) {
        auto j = rand() % 256;
        buf[i] = j;
    }
    ret = PWRITEV_SINGLE(imgfile0, buf, len / 2, len / 4);
    EXPECT_EQ(ret, len / 2);
    ret = PWRITEV_SINGLE(imgfile1, buf, len / 2, len / 4);
    EXPECT_EQ(ret, len / 2);

    std::cout << "verify file after pwrite" << std::endl;
    ret = PREADV_SINGLE(imgfile0, buf0, len, 0);
    EXPECT_EQ(ret, len);
    ret = PREADV_SINGLE(imgfile1, buf1, len, 0);
    EXPECT_EQ(ret, len);
    for(auto i = 0; i < len; i++) {
        EXPECT_EQ(buf0[i], buf1[i]);
        if(i >= len / 4 && i < len / 2 + len / 4)
            EXPECT_EQ(buf0[i], buf[i - len / 4]);
    }

    delete imgfile0;
    delete imgfile1;
}

TEST_F(CreateSnapshotTest, create_snapshot_sparse) {
    create_file_rw("/tmp/overlaybd/data0.lsmt", "/tmp/overlaybd/index0.lsmt", true);
    create_file_rw("/tmp/overlaybd/data1.lsmt", "/tmp/overlaybd/index1.lsmt", true);
    
    ImageFile* imgfile0 = imgservice->create_image_file(image_config_path.c_str(), "");
    EXPECT_NE(imgfile0, nullptr);

    auto len = 1 << 20;
    ssize_t ret;
    ALIGNED_MEM4K(buf, len);
    ALIGNED_MEM4K(buf0, len);
    ALIGNED_MEM4K(buf1, len);

    for (auto i = 0; i < len; i++) {
        auto j = rand() % 256;
        buf[i] = j;
    }
    ret = PWRITEV_SINGLE(imgfile0, buf, len, 0);
    EXPECT_EQ(ret, len);

    EXPECT_EQ(imgfile0->create_snapshot(new_image_config_path.c_str()), 0);

    ImageFile* imgfile1 = imgservice->create_image_file(image_config_path.c_str(), "");
    EXPECT_NE(imgfile1, nullptr);

    std::cout << "create_snapshot & verify" << std::endl;
    ret = PREADV_SINGLE(imgfile0, buf0, len, 0);
    EXPECT_EQ(ret, len);
    ret = PREADV_SINGLE(imgfile1, buf1, len, 0);
    EXPECT_EQ(ret, len);
    for(auto i = 0; i < len; i++) {
        EXPECT_EQ(buf0[i], buf1[i]);
        EXPECT_EQ(buf0[i], buf[i]);
    }

    for (auto i = 0; i < len / 2; i++) {
        auto j = rand() % 256;
        buf[i] = j;
    }
    ret = PWRITEV_SINGLE(imgfile0, buf, len / 2, len / 4);
    EXPECT_EQ(ret, len / 2);
    ret = PWRITEV_SINGLE(imgfile1, buf, len / 2, len / 4);
    EXPECT_EQ(ret, len / 2);

    std::cout << "verify file after pwrite" << std::endl;
    ret = PREADV_SINGLE(imgfile0, buf0, len, 0);
    EXPECT_EQ(ret, len);
    ret = PREADV_SINGLE(imgfile1, buf1, len, 0);
    EXPECT_EQ(ret, len);
    for(auto i = 0; i < len; i++) {
        EXPECT_EQ(buf0[i], buf1[i]);
        if(i >= len / 4 && i < len / 2 + len / 4)
            EXPECT_EQ(buf0[i], buf[i - len / 4]);
    }

    delete imgfile0;
    delete imgfile1;
}

TEST_F(CreateSnapshotTest, create_snapshot_failed) {
    create_file_rw("/tmp/overlaybd/data0.lsmt", "/tmp/overlaybd/index0.lsmt");
    ImageFile* imgfile = imgservice->create_image_file(image_config_path.c_str(), "");
    EXPECT_NE(imgfile, nullptr);

    std::cout << "set wrong new upper layer in config file" << std::endl;
    new_image_config_content = R"delimiter({
    "lowers" : [
        {
            "file" : "/opt/overlaybd/baselayers/ext4_64"
        },
        {
            "file" : "/tmp/overlaybd/data0.lsmt"
        }
    ],
    "upper": {
        "index": "/tmp/overlaybd/index1.lsmt",
        "data": "/tmp/overlaybd/data0.lsmt"
    }
})delimiter";
    system(("echo \'" + new_image_config_content + "\' > " + new_image_config_path).c_str());
    EXPECT_EQ(imgfile->create_snapshot(new_image_config_path.c_str()), -1);

    delete imgfile;

    std::cout << "create snapshot for imgfile with only RO layers" << std::endl;
    image_config_content = R"delimiter({
    "lowers" : [
        {
            "file" : "/opt/overlaybd/baselayers/ext4_64"
        }
    ]
})delimiter";
    system(("echo \'" + image_config_content + "\' > " + image_config_path).c_str());
    imgfile = imgservice->create_image_file(image_config_path.c_str(), "");
    EXPECT_NE(imgfile, nullptr);
    EXPECT_EQ(imgfile->create_snapshot(new_image_config_path.c_str()), -1);

    delete imgfile;
}

namespace {
std::string upper_test_directory() {
    const char *base = getenv("OBD_TEST_TMPDIR");
    std::string path = std::string(base ? base : "/tmp") + "/upper-engine-XXXXXX";
    std::vector<char> name(path.begin(), path.end());
    name.push_back(0);
    auto result = mkdtemp(name.data());
    return result ? result : "";
}

int upper_fd_flags(const std::string &path) {
    auto directory = opendir("/proc/self/fd");
    if (!directory) return -1;
    DEFER(closedir(directory));
    while (auto entry = readdir(directory)) {
        char *end;
        int fd = strtol(entry->d_name, &end, 10);
        if (*end || end == entry->d_name) continue;
        char name[PATH_MAX];
        auto link = std::string("/proc/self/fd/") + entry->d_name;
        auto length = readlink(link.c_str(), name, sizeof(name) - 1);
        if (length < 0) continue;
        name[length] = 0;
        if (path == name) return fcntl(fd, F_GETFL);
    }
    return -1;
}

void check_upper_engine(uint32_t engine, bool sparse, bool snapshot = false) {
    std::thread worker([=] {
        auto directory = upper_test_directory();
        ASSERT_FALSE(directory.empty());
        auto data = directory + "/data";
        auto index = directory + "/index";
        auto lower_data = directory + "/lower-data";
        auto lower_index = directory + "/lower-index";
        auto lower = directory + "/lower";
        auto service_path = directory + "/service.json";
        auto image_path = directory + "/image.json";
        {
            std::ofstream service(service_path);
            service << "{\"ioEngine\":" << engine
                    << ",\"enableAudit\":false,\"logPath\":\"\",\"logLevel\":2,"
                    << "\"cacheConfig\":{\"cacheType\":\"file\",\"cacheDir\":\""
                    << directory << "/cache\"},\"gzipCacheConfig\":{\"enable\":false}}";
            std::ofstream image(image_path);
            image << "{\"lowers\":[{\"file\":\"" << lower
                  << "\"}],\"upper\":{\"data\":\"" << data
                  << "\",\"index\":\"" << index << "\"}}";
        }
        bool use_iouring = ImageConfigNS::is_iouring_ioengine(engine);
        ASSERT_EQ(photon::init(use_iouring ? photon::INIT_EVENT_IOURING
                                           : photon::INIT_EVENT_EPOLL,
                               photon::INIT_IO_LIBCURL | photon::INIT_IO_LIBAIO), 0);
        DEFER(photon::fini());
        {
            std::unique_ptr<IFile> fdata(open_localfile_adaptor(data.c_str(), O_RDWR | O_CREAT | O_EXCL, 0600));
            std::unique_ptr<IFile> findex(open_localfile_adaptor(index.c_str(), O_RDWR | O_CREAT | O_EXCL, 0600));
            ASSERT_NE(fdata, nullptr);
            ASSERT_NE(findex, nullptr);
            LSMT::LayerInfo info(fdata.get(), findex.get());
            info.virtual_size = 1 << 20;
            info.rw_type = sparse ? LSMT::RWType::Sparse : LSMT::RWType::Hybrid;
            std::unique_ptr<LSMT::IFileRW> layer(LSMT::create_file_rw(info, false));
            ASSERT_NE(layer, nullptr);
        }
        auto snapshot_path = directory + "/snapshot.json";
        if (snapshot) {
            auto snapshot_data = directory + "/snapshot-data";
            auto snapshot_index = directory + "/snapshot-index";
            std::unique_ptr<IFile> fdata(open_localfile_adaptor(
                snapshot_data.c_str(), O_RDWR | O_CREAT | O_EXCL, 0600));
            std::unique_ptr<IFile> findex(open_localfile_adaptor(
                snapshot_index.c_str(), O_RDWR | O_CREAT | O_EXCL, 0600));
            ASSERT_NE(fdata, nullptr);
            ASSERT_NE(findex, nullptr);
            LSMT::LayerInfo info(fdata.get(), findex.get());
            info.virtual_size = 1 << 20;
            info.rw_type = sparse ? LSMT::RWType::Sparse : LSMT::RWType::Hybrid;
            std::unique_ptr<LSMT::IFileRW> layer(LSMT::create_file_rw(info, false));
            ASSERT_NE(layer, nullptr);
            std::ofstream config(snapshot_path);
            config << "{\"lowers\":[{\"file\":\"" << lower
                   << "\"},{\"file\":\"" << data
                   << "\"}],\"upper\":{\"data\":\"" << snapshot_data
                   << "\",\"index\":\"" << snapshot_index << "\"}}";
        }
        std::vector<char> lower_input(4097, 'L');
        {
            std::unique_ptr<IFile> fdata(open_localfile_adaptor(
                lower_data.c_str(), O_RDWR | O_CREAT | O_EXCL, 0600));
            std::unique_ptr<IFile> findex(open_localfile_adaptor(
                lower_index.c_str(), O_RDWR | O_CREAT | O_EXCL, 0600));
            ASSERT_NE(fdata, nullptr);
            ASSERT_NE(findex, nullptr);
            LSMT::LayerInfo info(fdata.get(), findex.get());
            info.virtual_size = 1 << 20;
            std::unique_ptr<LSMT::IFileRW> layer(LSMT::create_file_rw(info, false));
            ASSERT_NE(layer, nullptr);
            iovec lower_iov{lower_input.data() + 1, 4096};
            ASSERT_EQ(layer->pwritev(&lower_iov, 1, 32768), 4096);
            std::unique_ptr<IFile> sealed(open_localfile_adaptor(
                lower.c_str(), O_RDWR | O_CREAT | O_EXCL, 0600));
            ASSERT_NE(sealed, nullptr);
            ASSERT_EQ(layer->commit(LSMT::CommitArgs(sealed.get())), 0);
        }
        std::unique_ptr<ImageService> service(create_image_service(service_path.c_str()));
        ASSERT_NE(service, nullptr);
        std::unique_ptr<ImageFile> image(service->create_image_file(image_path.c_str(), ""));
        ASSERT_NE(image, nullptr);
        auto data_flags = upper_fd_flags(data);
        auto index_flags = upper_fd_flags(index);
        auto lower_flags = upper_fd_flags(lower);
        ASSERT_GE(data_flags, 0);
        ASSERT_GE(index_flags, 0);
        ASSERT_GE(lower_flags, 0);
        bool direct = engine == ioengine_libaio ||
                      engine == ImageConfigNS::IOENGINE_IOURING_DIRECT;
        EXPECT_EQ(bool(data_flags & O_DIRECT), direct);
        EXPECT_EQ(index_flags & O_DIRECT, 0);
        EXPECT_EQ(bool(lower_flags & O_DIRECT), direct);
        std::vector<char> input(8193, 'A'), output(8193, 0);
        iovec lower_read_iov{output.data() + 1, 4096};
        ASSERT_EQ(image->preadv(&lower_read_iov, 1, 32768), 4096);
        EXPECT_EQ(memcmp(lower_input.data() + 1, output.data() + 1, 4096), 0);
        iovec iov{input.data() + 1, 4096};
        iovec read_iov{output.data() + 1, 4096};
        ASSERT_EQ(image->pwritev(&iov, 1, 0), 4096);
        ASSERT_EQ(image->preadv(&read_iov, 1, 0), 4096);
        EXPECT_EQ(memcmp(input.data() + 1, output.data() + 1, 4096), 0);
        iov.iov_len = read_iov.iov_len = 4096;
        ASSERT_EQ(image->pwritev(&iov, 1, 0), 4096);
        ASSERT_EQ(image->preadv(&read_iov, 1, 0), 4096);
        EXPECT_EQ(memcmp(input.data() + 1, output.data() + 1, 4096), 0);
        iovec split[2]{{input.data() + 1, 4096}, {input.data() + 4097, 4096}};
        ASSERT_EQ(image->pwritev(split, 2, 4096), 8192);
        iovec read_split[2]{{output.data() + 1, 4096}, {output.data() + 4097, 4096}};
        ASSERT_EQ(image->preadv(read_split, 2, 4096), 8192);
        EXPECT_EQ(memcmp(input.data() + 1, output.data() + 1, 8192), 0);
        iov.iov_len = 4096;
        ASSERT_EQ(image->pwritev(&iov, 1, (1 << 20) - 4096), 4096);
        read_iov.iov_len = 4096;
        ASSERT_EQ(image->preadv(&read_iov, 1, (1 << 20) - 4096), 4096);
        EXPECT_EQ(memcmp(input.data() + 1, output.data() + 1, 4096), 0);
        std::vector<photon::join_handle *> writers;
        std::atomic<int> failures{0};
        size_t concurrent_size = 4096;
        for (int slot = 0; slot < 8; ++slot) {
            auto thread = photon::thread_create11([&, slot] {
                std::vector<char> buffer(concurrent_size + 1, 'a' + slot);
                iovec part{buffer.data() + 1, concurrent_size};
                auto offset = 65536 + slot * concurrent_size;
                for (int n = 0; n < 32; ++n)
                    if (image->pwritev(&part, 1, offset) != (ssize_t)concurrent_size)
                        ++failures;
            });
            writers.push_back(photon::thread_enable_join(thread));
        }
        for (auto thread : writers) photon::thread_join(thread);
        ASSERT_EQ(failures.load(), 0);
        if (snapshot)
            ASSERT_EQ(image->create_snapshot(snapshot_path.c_str()), 0);
        read_iov.iov_len = 4096;
        if (direct) {
            for (int slot = 0; slot < 8; ++slot) {
                ASSERT_EQ(image->preadv(&read_iov, 1, 65536 + slot * 4096), 4096);
                for (int byte = 0; byte < 4096; ++byte)
                    ASSERT_EQ(output[1 + byte], 'a' + slot);
            }
        } else {
            for (int slot = 0; slot < 8; ++slot) {
                ASSERT_EQ(image->preadv(&read_iov, 1, 65536 + slot * 4096), 4096);
                for (int byte = 0; byte < 4096; ++byte)
                    ASSERT_EQ(output[1 + byte], 'a' + slot);
            }
        }
        writers.clear();
        for (int writer = 0; writer < 2; ++writer) {
            auto thread = photon::thread_create11([&, writer] {
                std::vector<char> buffer(4097, writer ? 'D' : 'C');
                size_t size = 4096;
                iovec part{buffer.data() + 1, size};
                auto offset = direct ? 131072 + writer * 4096
                                     : (writer ? 32768 : 16384);
                for (int n = 0; n < 32; ++n)
                    if (image->pwritev(&part, 1, offset) != (ssize_t)part.iov_len)
                        ++failures;
            });
            writers.push_back(photon::thread_enable_join(thread));
        }
        for (auto thread : writers) photon::thread_join(thread);
        ASSERT_EQ(failures.load(), 0);
        for (int writer = 0; writer < 2; ++writer) {
            size_t size = 4096;
            auto offset = direct ? 131072 + writer * 4096
                                 : (writer ? 32768 : 16384);
            read_iov.iov_len = size;
            ASSERT_EQ(image->preadv(&read_iov, 1, offset), (ssize_t)size);
            for (size_t byte = 0; byte < size; ++byte)
                ASSERT_EQ(output[byte + 1], writer ? 'D' : 'C');
        }
        read_iov.iov_len = 4096;
        ASSERT_EQ(image->fdatasync(), 0);
        image.reset();
        image.reset(service->create_image_file(image_path.c_str(), ""));
        ASSERT_NE(image, nullptr);
        if (direct) {
            for (int slot = 0; slot < 8; ++slot) {
                ASSERT_EQ(image->preadv(&read_iov, 1, 65536 + slot * 4096), 4096);
                for (int byte = 0; byte < 4096; ++byte)
                    ASSERT_EQ(output[1 + byte], 'a' + slot);
            }
        } else {
            for (int slot = 0; slot < 8; ++slot) {
                ASSERT_EQ(image->preadv(&read_iov, 1, 65536 + slot * 4096), 4096);
                for (int byte = 0; byte < 4096; ++byte)
                    ASSERT_EQ(output[1 + byte], 'a' + slot);
            }
        }
        read_iov.iov_len = 4096;
        ASSERT_EQ(image->preadv(&read_iov, 1, (1 << 20) - 4096), 4096);
        EXPECT_EQ(memcmp(input.data() + 1, output.data() + 1, 4096), 0);
    });
    worker.join();
}
}

TEST(UpperIOEngine, HybridPsync) { check_upper_engine(ioengine_psync, false); }
TEST(UpperIOEngine, SparsePsync) { check_upper_engine(ioengine_psync, true); }
TEST(UpperIOEngine, HybridLibaio) { check_upper_engine(ioengine_libaio, false); }
TEST(UpperIOEngine, SparseLibaio) { check_upper_engine(ioengine_libaio, true); }
TEST(UpperIOEngine, HybridSnapshotLibaio) {
    check_upper_engine(ioengine_libaio, false, true);
}
TEST(UpperIOEngine, SparseSnapshotLibaio) {
    check_upper_engine(ioengine_libaio, true, true);
}
TEST(UpperIOEngine, HybridIouring) {
    check_upper_engine(ImageConfigNS::IOENGINE_IOURING, false);
}
TEST(UpperIOEngine, SparseIouring) {
    check_upper_engine(ImageConfigNS::IOENGINE_IOURING, true);
}
TEST(UpperIOEngine, HybridIouringDirect) {
    check_upper_engine(ImageConfigNS::IOENGINE_IOURING_DIRECT, false);
}
TEST(UpperIOEngine, SparseIouringDirect) {
    check_upper_engine(ImageConfigNS::IOENGINE_IOURING_DIRECT, true);
}

namespace {
// Writes a range whose length follows the device block size, reopens the image,
// and checks what the untouched part of the same host-fs block reads back as.
void check_sparse_reload(bool block4k) {
    std::thread worker([=] {
        ASSERT_EQ(photon::init(photon::INIT_EVENT_EPOLL,
                               photon::INIT_IO_LIBCURL | photon::INIT_IO_LIBAIO),
                  0);
        DEFER(photon::fini());

        auto directory = upper_test_directory();
        ASSERT_FALSE(directory.empty());
        auto data = directory + "/data";
        auto index = directory + "/index";
        auto lower_data = directory + "/lower-data";
        auto lower_index = directory + "/lower-index";
        auto lower = directory + "/lower";
        auto service_path = directory + "/service.json";
        auto image_path = directory + "/image.json";
        const size_t BLOCK = 4096;
        const char LOWER_FILL = (char)0xa5;

        {
            std::ofstream service(service_path);
            service << "{\"ioEngine\":" << ioengine_psync
                    << ",\"enableAudit\":false,\"logPath\":\"\",\"logLevel\":2,"
                    << "\"cacheConfig\":{\"cacheType\":\"file\",\"cacheDir\":\""
                    << directory << "/cache\"},\"gzipCacheConfig\":{\"enable\":false}}";
        }
        {
            std::unique_ptr<IFile> fdata(
                open_localfile_adaptor(data.c_str(), O_RDWR | O_CREAT | O_EXCL, 0600));
            std::unique_ptr<IFile> findex(
                open_localfile_adaptor(index.c_str(), O_RDWR | O_CREAT | O_EXCL, 0600));
            ASSERT_NE(fdata, nullptr);
            ASSERT_NE(findex, nullptr);
            LSMT::LayerInfo info(fdata.get(), findex.get());
            info.virtual_size = 1 << 20;
            info.rw_type = LSMT::RWType::Sparse;
            std::unique_ptr<LSMT::IFileRW> layer(LSMT::create_file_rw(info, false));
            ASSERT_NE(layer, nullptr);
        }
        {
            std::unique_ptr<IFile> fdata(open_localfile_adaptor(
                lower_data.c_str(), O_RDWR | O_CREAT | O_EXCL, 0600));
            std::unique_ptr<IFile> findex(open_localfile_adaptor(
                lower_index.c_str(), O_RDWR | O_CREAT | O_EXCL, 0600));
            ASSERT_NE(fdata, nullptr);
            ASSERT_NE(findex, nullptr);
            LSMT::LayerInfo info(fdata.get(), findex.get());
            info.virtual_size = 1 << 20;
            std::unique_ptr<LSMT::IFileRW> layer(LSMT::create_file_rw(info, false));
            ASSERT_NE(layer, nullptr);
            std::vector<char> fill(BLOCK * 2, LOWER_FILL);
            ASSERT_EQ(layer->pwrite(fill.data(), fill.size(), 0), (ssize_t)fill.size());
            std::unique_ptr<IFile> sealed(
                open_localfile_adaptor(lower.c_str(), O_RDWR | O_CREAT | O_EXCL, 0600));
            ASSERT_NE(sealed, nullptr);
            ASSERT_EQ(layer->commit(LSMT::CommitArgs(sealed.get())), 0);
        }
        {
            std::ofstream image(image_path);
            image << "{\"lowers\":[{\"file\":\"" << lower
                  << "\"}],\"upper\":{\"data\":\"" << data
                  << "\",\"index\":\"" << index << "\"},\"block4k\":"
                  << (block4k ? "true" : "false") << "}";
        }

        std::unique_ptr<ImageService> service(create_image_service(service_path.c_str()));
        ASSERT_NE(service, nullptr);
        std::unique_ptr<ImageFile> image(service->create_image_file(image_path.c_str(), ""));
        ASSERT_NE(image, nullptr);
        ASSERT_EQ(image->block_size, block4k ? 4096u : 512u);

        const size_t write_len = block4k ? BLOCK : 512;
        std::vector<char> write_buf(write_len, 'A');
        ASSERT_EQ(image->pwrite(write_buf.data(), write_len, BLOCK), (ssize_t)write_len);

        image.reset();
        image.reset(service->create_image_file(image_path.c_str(), ""));
        ASSERT_NE(image, nullptr);
        ASSERT_EQ(image->block_size, block4k ? 4096u : 512u);

        struct statfs host;
        ASSERT_EQ(0, statfs(directory.c_str(), &host));
        size_t host_block = host.f_bsize;
        ASSERT_LE(host_block, BLOCK);

        std::vector<char> read_buf(BLOCK, 0);
        ASSERT_EQ(image->pread(read_buf.data(), BLOCK, BLOCK), (ssize_t)BLOCK);
        for (size_t i = 0; i < write_len; i++)
            ASSERT_EQ(read_buf[i], 'A');
        if (block4k) {
            for (size_t i = write_len; i < BLOCK; i++)
                ASSERT_EQ(read_buf[i], LOWER_FILL);
        } else {
            size_t zero_end = std::min(BLOCK, (write_len + host_block - 1) / host_block * host_block);
            for (size_t i = write_len; i < zero_end; i++)
                ASSERT_EQ(read_buf[i], 0);
            for (size_t i = zero_end; i < BLOCK; i++)
                ASSERT_EQ(read_buf[i], LOWER_FILL);
        }

        std::vector<char> lower_buf(BLOCK, 0);
        ASSERT_EQ(image->pread(lower_buf.data(), BLOCK, 0), (ssize_t)BLOCK);
        for (size_t i = 0; i < BLOCK; i++)
            ASSERT_EQ(lower_buf[i], LOWER_FILL);
    });
    worker.join();
}
}  // namespace

TEST(DeviceBlock, SparseReloadSafeWith4K) {
    check_sparse_reload(true);
}

TEST(DeviceBlock, SparseReloadUnsafeWith512) {
    check_sparse_reload(false);
}

TEST_F(CreateSnapshotTest, create_snapshot_idempotent) {
    const std::string data0 = "/tmp/overlaybd/data0.lsmt";
    create_file_rw(data0.c_str(), "/tmp/overlaybd/index0.lsmt");
    create_file_rw("/tmp/overlaybd/data1.lsmt", "/tmp/overlaybd/index1.lsmt");

    ImageFile *imgfile = imgservice->create_image_file(image_config_path.c_str(), "");
    EXPECT_NE(imgfile, nullptr);

    auto len = 1 << 20;
    ALIGNED_MEM4K(buf, len);
    for (auto i = 0; i < len; i++)
        buf[i] = rand() % 256;
    EXPECT_EQ(PWRITEV_SINGLE(imgfile, buf, len, 0), len);

    EXPECT_EQ(imgfile->create_snapshot(new_image_config_path.c_str()), 0);
    auto sealed_size = file_size(data0);
    EXPECT_GT(sealed_size, (off_t)len);

    EXPECT_EQ(imgfile->create_snapshot(new_image_config_path.c_str()), 0);
    EXPECT_EQ(file_size(data0), sealed_size);

    delete imgfile;
}

TEST_F(CreateSnapshotTest, create_snapshot_invalid_lowers) {
    const std::string data0 = "/tmp/overlaybd/data0.lsmt";
    create_file_rw(data0.c_str(), "/tmp/overlaybd/index0.lsmt");
    create_file_rw("/tmp/overlaybd/data1.lsmt", "/tmp/overlaybd/index1.lsmt");

    ImageFile *imgfile = imgservice->create_image_file(image_config_path.c_str(), "");
    EXPECT_NE(imgfile, nullptr);

    auto len = 1 << 20;
    ALIGNED_MEM4K(buf, len);
    for (auto i = 0; i < len; i++)
        buf[i] = rand() % 256;
    EXPECT_EQ(PWRITEV_SINGLE(imgfile, buf, len, 0), len);
    auto size0 = file_size(data0);

    write_file(new_image_config_path, R"delimiter({
    "lowers" : [ { "file" : "/opt/overlaybd/baselayers/ext4_64" } ],
    "upper": { "index": "/tmp/overlaybd/index1.lsmt", "data": "/tmp/overlaybd/data1.lsmt" }
})delimiter");
    EXPECT_EQ(imgfile->create_snapshot(new_image_config_path.c_str()), -1);

    write_file(new_image_config_path, R"delimiter({
    "lowers" : [
        { "file" : "/opt/overlaybd/baselayers/ext4_64" },
        { "file" : "/tmp/overlaybd/data1.lsmt" }
    ],
    "upper": { "index": "/tmp/overlaybd/index1.lsmt", "data": "/tmp/overlaybd/data1.lsmt" }
})delimiter");
    EXPECT_EQ(imgfile->create_snapshot(new_image_config_path.c_str()), -1);

    write_file(new_image_config_path, R"delimiter({
    "lowers" : [
        { "file" : "/opt/overlaybd/baselayers/ext4_64", "digest": "sha256:0" },
        { "file" : "/tmp/overlaybd/data0.lsmt" }
    ],
    "upper": { "index": "/tmp/overlaybd/index1.lsmt", "data": "/tmp/overlaybd/data1.lsmt" }
})delimiter");
    EXPECT_EQ(imgfile->create_snapshot(new_image_config_path.c_str()), -1);

    EXPECT_EQ(file_size(data0), size0);
    ALIGNED_MEM4K(buf0, len);
    EXPECT_EQ(PREADV_SINGLE(imgfile, buf0, len, 0), len);
    for (auto i = 0; i < len; i++)
        EXPECT_EQ(buf0[i], buf[i]);

    delete imgfile;
}

TEST_F(CreateSnapshotTest, create_snapshot_commit_failure) {
    const std::string data0 = "/tmp/overlaybd/data0.lsmt";
    create_file_rw(data0.c_str(), "/tmp/overlaybd/index0.lsmt");
    create_file_rw("/tmp/overlaybd/data1.lsmt", "/tmp/overlaybd/index1.lsmt");

    ImageFile *imgfile = imgservice->create_image_file(image_config_path.c_str(), "");
    EXPECT_NE(imgfile, nullptr);

    auto len = 1 << 20;
    ALIGNED_MEM4K(buf, len);
    for (auto i = 0; i < len; i++)
        buf[i] = rand() % 256;
    EXPECT_EQ(PWRITEV_SINGLE(imgfile, buf, len, 0), len);
    auto size0 = file_size(data0);

    // updating the config fails when its path is a directory
    ASSERT_EQ(::unlink(image_config_path.c_str()), 0);
    ASSERT_EQ(::mkdir(image_config_path.c_str(), 0755), 0);

    EXPECT_EQ(imgfile->create_snapshot(new_image_config_path.c_str()), -1);
    // the seal is not rolled back, its tail is unreachable for reads and writes
    EXPECT_GT(file_size(data0), size0);
    EXPECT_NE(::access((image_config_path + ".snapshot").c_str(), F_OK), 0);
    EXPECT_NE(::access((image_config_path + ".snapshot.undo").c_str(), F_OK), 0);

    ALIGNED_MEM4K(buf0, len);
    EXPECT_EQ(PREADV_SINGLE(imgfile, buf0, len, 0), len);
    for (auto i = 0; i < len; i++)
        EXPECT_EQ(buf0[i], buf[i]);
    EXPECT_EQ(PWRITEV_SINGLE(imgfile, buf0, 4096, len), 4096);

    // the same request succeeds once the config path is writable again
    ASSERT_EQ(::rmdir(image_config_path.c_str()), 0);
    write_file(image_config_path, image_config_content);
    EXPECT_EQ(imgfile->create_snapshot(new_image_config_path.c_str()), 0);
    EXPECT_EQ(PREADV_SINGLE(imgfile, buf0, len, 0), len);
    for (auto i = 0; i < len; i++)
        EXPECT_EQ(buf0[i], buf[i]);

    delete imgfile;
}

TEST_F(CreateSnapshotTest, create_snapshot_move_commit_failure) {
    const std::string data0 = "/tmp/overlaybd/data0.lsmt";
    const std::string moved = "/tmp/overlaybd/archive/data0.lsmt";
    create_file_rw(data0.c_str(), "/tmp/overlaybd/index0.lsmt");
    create_file_rw("/tmp/overlaybd/data1.lsmt", "/tmp/overlaybd/index1.lsmt");
    ::unlink(moved.c_str());

    write_file(new_image_config_path, R"delimiter({
    "lowers" : [
        { "file" : "/opt/overlaybd/baselayers/ext4_64" },
        { "file" : "/tmp/overlaybd/archive/data0.lsmt" }
    ],
    "upper": { "index" : "/tmp/overlaybd/index1.lsmt", "data" : "/tmp/overlaybd/data1.lsmt" }
})delimiter");

    ImageFile *imgfile = imgservice->create_image_file(image_config_path.c_str(), "");
    EXPECT_NE(imgfile, nullptr);

    auto len = 1 << 20;
    ALIGNED_MEM4K(buf, len);
    for (auto i = 0; i < len; i++)
        buf[i] = rand() % 256;
    EXPECT_EQ(PWRITEV_SINGLE(imgfile, buf, len, 0), len);

    // updating the config fails when its path is a directory
    ASSERT_EQ(::unlink(image_config_path.c_str()), 0);
    ASSERT_EQ(::mkdir(image_config_path.c_str(), 0755), 0);

    EXPECT_EQ(imgfile->create_snapshot(new_image_config_path.c_str()), -1);
    // the move is undone, and neither the target nor the records are left behind
    EXPECT_EQ(::access(data0.c_str(), F_OK), 0);
    EXPECT_NE(::access(moved.c_str(), F_OK), 0);
    EXPECT_NE(::access((image_config_path + ".snapshot").c_str(), F_OK), 0);
    EXPECT_NE(::access((image_config_path + ".snapshot.undo").c_str(), F_OK), 0);

    ALIGNED_MEM4K(buf0, len);
    EXPECT_EQ(PREADV_SINGLE(imgfile, buf0, len, 0), len);
    for (auto i = 0; i < len; i++)
        EXPECT_EQ(buf0[i], buf[i]);

    // the same request succeeds once the config path is writable again
    ASSERT_EQ(::rmdir(image_config_path.c_str()), 0);
    write_file(image_config_path, image_config_content);
    EXPECT_EQ(imgfile->create_snapshot(new_image_config_path.c_str()), 0);
    EXPECT_NE(::access(data0.c_str(), F_OK), 0);
    EXPECT_EQ(::access(moved.c_str(), F_OK), 0);

    delete imgfile;
}

TEST_F(CreateSnapshotTest, reject_request_bad_lowers) {
    create_file_rw("/tmp/overlaybd/data0.lsmt", "/tmp/overlaybd/index0.lsmt");

    ImageFile *imgfile = imgservice->create_image_file(image_config_path.c_str(), "");
    EXPECT_NE(imgfile, nullptr);

    // a request whose lowers is not an array is rejected instead of aborting the daemon
    write_file(new_image_config_path, R"delimiter({
    "lowers" : "invalid",
    "upper": { "index" : "/tmp/overlaybd/index1.lsmt", "data" : "/tmp/overlaybd/data1.lsmt" }
})delimiter");
    EXPECT_EQ(imgfile->create_snapshot(new_image_config_path.c_str()), -1);

    write_file(new_image_config_path, R"delimiter({
    "lowers" : { "file" : "/opt/overlaybd/baselayers/ext4_64" },
    "upper": { "index" : "/tmp/overlaybd/index1.lsmt", "data" : "/tmp/overlaybd/data1.lsmt" }
})delimiter");
    EXPECT_EQ(imgfile->create_snapshot(new_image_config_path.c_str()), -1);

    write_file(new_image_config_path, "[1, 2]");
    EXPECT_EQ(imgfile->create_snapshot(new_image_config_path.c_str()), -1);

    delete imgfile;
}

TEST_F(CreateSnapshotTest, reject_request_bad_fields) {
    create_file_rw("/tmp/overlaybd/data0.lsmt", "/tmp/overlaybd/index0.lsmt");

    ImageFile *imgfile = imgservice->create_image_file(image_config_path.c_str(), "");
    EXPECT_NE(imgfile, nullptr);

    // a mistyped field would abort the accessor, so the request must be rejected first
    write_file(new_image_config_path, R"delimiter({
    "lowers" : [
        { "file" : "/opt/overlaybd/baselayers/ext4_64" },
        { "file" : "/tmp/overlaybd/data0.lsmt", "size" : "0" }
    ],
    "upper": { "index" : "/tmp/overlaybd/index1.lsmt", "data" : "/tmp/overlaybd/data1.lsmt" }
})delimiter");
    EXPECT_EQ(imgfile->create_snapshot(new_image_config_path.c_str()), -1);

    write_file(new_image_config_path, R"delimiter({
    "lowers" : [ { "file" : 5 } ],
    "upper": { "index" : "/tmp/overlaybd/index1.lsmt", "data" : "/tmp/overlaybd/data1.lsmt" }
})delimiter");
    EXPECT_EQ(imgfile->create_snapshot(new_image_config_path.c_str()), -1);

    write_file(new_image_config_path, R"delimiter({
    "lowers" : [ { "file" : "/opt/overlaybd/baselayers/ext4_64" } ],
    "upper": { "index" : "/tmp/overlaybd/index1.lsmt", "data" : "/tmp/overlaybd/data1.lsmt" },
    "accelerationLayer" : "yes"
})delimiter");
    EXPECT_EQ(imgfile->create_snapshot(new_image_config_path.c_str()), -1);

    delete imgfile;
}

TEST_F(CreateSnapshotTest, create_snapshot_twice) {
    const std::string data0 = "/tmp/overlaybd/data0.lsmt";
    create_file_rw(data0.c_str(), "/tmp/overlaybd/index0.lsmt");
    create_file_rw("/tmp/overlaybd/data1.lsmt", "/tmp/overlaybd/index1.lsmt");
    create_file_rw("/tmp/overlaybd/data2.lsmt", "/tmp/overlaybd/index2.lsmt");

    auto len = 1 << 20;
    auto offset = 4 << 20;
    ALIGNED_MEM4K(buf0, len);
    ALIGNED_MEM4K(buf1, len);
    for (auto i = 0; i < len; i++) {
        buf0[i] = rand() % 256;
        buf1[i] = rand() % 256;
    }

    ImageFile *imgfile = imgservice->create_image_file(image_config_path.c_str(), "");
    EXPECT_NE(imgfile, nullptr);
    EXPECT_EQ(PWRITEV_SINGLE(imgfile, buf0, len, 0), len);
    EXPECT_EQ(imgfile->create_snapshot(new_image_config_path.c_str()), 0);
    EXPECT_EQ(PWRITEV_SINGLE(imgfile, buf1, len, offset), len);

    auto config2 = test_dir + "/image_config2.json";
    write_file(config2, R"delimiter({
    "lowers" : [
        { "file" : "/opt/overlaybd/baselayers/ext4_64" },
        { "file" : "/tmp/overlaybd/data0.lsmt" },
        { "file" : "/tmp/overlaybd/data1.lsmt" }
    ],
    "upper": { "index": "/tmp/overlaybd/index2.lsmt", "data": "/tmp/overlaybd/data2.lsmt" }
})delimiter");
    EXPECT_EQ(imgfile->create_snapshot(config2.c_str()), 0);

    ALIGNED_MEM4K(buf, len);
    EXPECT_EQ(PREADV_SINGLE(imgfile, buf, len, 0), len);
    for (auto i = 0; i < len; i++)
        EXPECT_EQ(buf[i], buf0[i]);
    EXPECT_EQ(PREADV_SINGLE(imgfile, buf, len, offset), len);
    for (auto i = 0; i < len; i++)
        EXPECT_EQ(buf[i], buf1[i]);
    delete imgfile;

    imgfile = imgservice->create_image_file(image_config_path.c_str(), "");
    EXPECT_NE(imgfile, nullptr);
    EXPECT_EQ(PREADV_SINGLE(imgfile, buf, len, 0), len);
    for (auto i = 0; i < len; i++)
        EXPECT_EQ(buf[i], buf0[i]);
    EXPECT_EQ(PREADV_SINGLE(imgfile, buf, len, offset), len);
    for (auto i = 0; i < len; i++)
        EXPECT_EQ(buf[i], buf1[i]);
    delete imgfile;
}

TEST_F(CreateSnapshotTest, recover_uncommitted_snapshot) {
    const std::string data0 = "/tmp/overlaybd/data0.lsmt";
    create_file_rw(data0.c_str(), "/tmp/overlaybd/index0.lsmt");

    auto len = 1 << 20;
    ALIGNED_MEM4K(buf, len);
    for (auto i = 0; i < len; i++)
        buf[i] = rand() % 256;

    ImageFile *imgfile = imgservice->create_image_file(image_config_path.c_str(), "");
    EXPECT_NE(imgfile, nullptr);
    EXPECT_EQ(PWRITEV_SINGLE(imgfile, buf, len, 0), len);
    auto orig_size = file_size(data0);
    delete imgfile;

    // a seal appended to the data file, then the process died
    append_bytes(data0, 4096);
    write_file(image_config_path + ".snapshot", "{}");

    imgfile = imgservice->create_image_file(image_config_path.c_str(), "");
    EXPECT_NE(imgfile, nullptr);
    // the tail stays in place, a reopened layer never looks at it
    EXPECT_EQ(file_size(data0), orig_size + 4096);
    EXPECT_NE(::access((image_config_path + ".snapshot").c_str(), F_OK), 0);

    ALIGNED_MEM4K(buf0, len);
    EXPECT_EQ(PREADV_SINGLE(imgfile, buf0, len, 0), len);
    for (auto i = 0; i < len; i++)
        EXPECT_EQ(buf0[i], buf[i]);
    delete imgfile;
}

TEST_F(CreateSnapshotTest, recover_committed_snapshot) {
    const std::string data0 = "/tmp/overlaybd/data0.lsmt";
    const std::string moved = "/tmp/overlaybd/archive/data0.lsmt";
    create_file_rw(data0.c_str(), "/tmp/overlaybd/index0.lsmt");
    create_file_rw("/tmp/overlaybd/data1.lsmt", "/tmp/overlaybd/index1.lsmt");
    ::unlink(moved.c_str());

    write_file(new_image_config_path, R"delimiter({
    "lowers" : [
        { "file" : "/opt/overlaybd/baselayers/ext4_64" },
        { "file" : "/tmp/overlaybd/archive/data0.lsmt" }
    ],
    "upper": { "index" : "/tmp/overlaybd/index1.lsmt", "data" : "/tmp/overlaybd/data1.lsmt" }
})delimiter");

    ImageFile *imgfile = imgservice->create_image_file(image_config_path.c_str(), "");
    EXPECT_NE(imgfile, nullptr);
    EXPECT_EQ(imgfile->create_snapshot(new_image_config_path.c_str()), 0);
    delete imgfile;

    // the snapshot committed and only the cleanup of the record was lost; the record
    // still names the previous upper, which the config no longer does
    write_file(image_config_path + ".snapshot.undo", move_record(data0, moved));

    imgfile = imgservice->create_image_file(image_config_path.c_str(), "");
    EXPECT_NE(imgfile, nullptr);
    EXPECT_NE(::access((image_config_path + ".snapshot.undo").c_str(), F_OK), 0);
    // the committed move is not undone
    EXPECT_NE(::access(data0.c_str(), F_OK), 0);
    EXPECT_EQ(::access(moved.c_str(), F_OK), 0);
    delete imgfile;
}

TEST_F(CreateSnapshotTest, create_snapshot_move) {
    const std::string data0 = "/tmp/overlaybd/data0.lsmt";
    const std::string moved = "/tmp/overlaybd/archive/2026/data0.lsmt";
    create_file_rw(data0.c_str(), "/tmp/overlaybd/index0.lsmt");
    create_file_rw("/tmp/overlaybd/data1.lsmt", "/tmp/overlaybd/index1.lsmt");
    ::unlink(moved.c_str());

    write_file(new_image_config_path, R"delimiter({
    "lowers" : [
        { "file" : "/opt/overlaybd/baselayers/ext4_64" },
        { "file" : "/tmp/overlaybd/archive/2026/data0.lsmt" }
    ],
    "upper": { "index": "/tmp/overlaybd/index1.lsmt", "data": "/tmp/overlaybd/data1.lsmt" }
})delimiter");

    ImageFile *imgfile = imgservice->create_image_file(image_config_path.c_str(), "");
    EXPECT_NE(imgfile, nullptr);

    auto len = 1 << 20;
    ALIGNED_MEM4K(buf, len);
    for (auto i = 0; i < len; i++)
        buf[i] = rand() % 256;
    EXPECT_EQ(PWRITEV_SINGLE(imgfile, buf, len, 0), len);

    EXPECT_EQ(imgfile->create_snapshot(new_image_config_path.c_str()), 0);
    EXPECT_NE(::access(data0.c_str(), F_OK), 0);
    EXPECT_EQ(::access(moved.c_str(), F_OK), 0);

    // the same request describes the committed stack, so it is a no-op
    EXPECT_EQ(imgfile->create_snapshot(new_image_config_path.c_str()), 0);
    delete imgfile;

    imgfile = imgservice->create_image_file(image_config_path.c_str(), "");
    EXPECT_NE(imgfile, nullptr);
    ALIGNED_MEM4K(buf0, len);
    EXPECT_EQ(PREADV_SINGLE(imgfile, buf0, len, 0), len);
    for (auto i = 0; i < len; i++)
        EXPECT_EQ(buf0[i], buf[i]);
    delete imgfile;
}

TEST_F(CreateSnapshotTest, create_snapshot_move_target_exists) {
    create_file_rw("/tmp/overlaybd/data0.lsmt", "/tmp/overlaybd/index0.lsmt");
    create_file_rw("/tmp/overlaybd/data1.lsmt", "/tmp/overlaybd/index1.lsmt");
    create_file_rw("/tmp/overlaybd/data2.lsmt", "/tmp/overlaybd/index2.lsmt");

    // the last lower names a file which is not the old upper, so it is a move
    // onto an occupied path
    write_file(new_image_config_path, R"delimiter({
    "lowers" : [
        { "file" : "/opt/overlaybd/baselayers/ext4_64" },
        { "file" : "/tmp/overlaybd/data2.lsmt" }
    ],
    "upper": { "index": "/tmp/overlaybd/index1.lsmt", "data": "/tmp/overlaybd/data1.lsmt" }
})delimiter");

    ImageFile *imgfile = imgservice->create_image_file(image_config_path.c_str(), "");
    EXPECT_NE(imgfile, nullptr);

    auto len = 1 << 20;
    ALIGNED_MEM4K(buf, len);
    for (auto i = 0; i < len; i++)
        buf[i] = rand() % 256;
    EXPECT_EQ(PWRITEV_SINGLE(imgfile, buf, len, 0), len);

    EXPECT_EQ(imgfile->create_snapshot(new_image_config_path.c_str()), -1);
    EXPECT_NE(::access((image_config_path + ".snapshot").c_str(), F_OK), 0);
    EXPECT_NE(::access((image_config_path + ".snapshot.undo").c_str(), F_OK), 0);

    ALIGNED_MEM4K(buf0, len);
    EXPECT_EQ(PREADV_SINGLE(imgfile, buf0, len, 0), len);
    for (auto i = 0; i < len; i++)
        EXPECT_EQ(buf0[i], buf[i]);
    delete imgfile;
}

TEST_F(CreateSnapshotTest, create_snapshot_rejects_symlink_upper) {
    const std::string data0 = "/tmp/overlaybd/data0.lsmt";
    const std::string link = "/tmp/overlaybd/data0_link.lsmt";
    const std::string moved = "/tmp/overlaybd/archive/data0.lsmt";
    create_file_rw(data0.c_str(), "/tmp/overlaybd/index0.lsmt");
    create_file_rw("/tmp/overlaybd/data1.lsmt", "/tmp/overlaybd/index1.lsmt");
    ::unlink(link.c_str());
    ::unlink(moved.c_str());
    ASSERT_EQ(::symlink("data0.lsmt", link.c_str()), 0);

    // the device runs on a symlinked upper data file
    write_file(image_config_path, R"delimiter({
    "lowers" : [ { "file" : "/opt/overlaybd/baselayers/ext4_64" } ],
    "upper": { "index": "/tmp/overlaybd/index0.lsmt", "data": "/tmp/overlaybd/data0_link.lsmt" }
})delimiter");
    write_file(new_image_config_path, R"delimiter({
    "lowers" : [
        { "file" : "/opt/overlaybd/baselayers/ext4_64" },
        { "file" : "/tmp/overlaybd/archive/data0.lsmt" }
    ],
    "upper": { "index": "/tmp/overlaybd/index1.lsmt", "data": "/tmp/overlaybd/data1.lsmt" }
})delimiter");

    ImageFile *imgfile = imgservice->create_image_file(image_config_path.c_str(), "");
    ASSERT_NE(imgfile, nullptr);

    // a move would relocate the link itself and leave the new lower dangling
    EXPECT_EQ(imgfile->create_snapshot(new_image_config_path.c_str()), -1);
    EXPECT_EQ(::access(link.c_str(), F_OK), 0);
    EXPECT_EQ(::access(data0.c_str(), F_OK), 0);
    EXPECT_NE(::access(moved.c_str(), F_OK), 0);
    EXPECT_NE(::access((image_config_path + ".snapshot").c_str(), F_OK), 0);
    delete imgfile;
}

TEST_F(CreateSnapshotTest, create_snapshot_rejects_newline_target) {
    create_file_rw("/tmp/overlaybd/data0.lsmt", "/tmp/overlaybd/index0.lsmt");
    create_file_rw("/tmp/overlaybd/data1.lsmt", "/tmp/overlaybd/index1.lsmt");

    // the last lower names a path holding a newline, which the undo record cannot store
    write_file(new_image_config_path, R"delimiter({
    "lowers" : [
        { "file" : "/opt/overlaybd/baselayers/ext4_64" },
        { "file" : "/tmp/overlaybd/archive/data\n0.lsmt" }
    ],
    "upper": { "index": "/tmp/overlaybd/index1.lsmt", "data": "/tmp/overlaybd/data1.lsmt" }
})delimiter");

    ImageFile *imgfile = imgservice->create_image_file(image_config_path.c_str(), "");
    ASSERT_NE(imgfile, nullptr);

    EXPECT_EQ(imgfile->create_snapshot(new_image_config_path.c_str()), -1);
    EXPECT_NE(::access((image_config_path + ".snapshot").c_str(), F_OK), 0);
    EXPECT_NE(::access((image_config_path + ".snapshot.undo").c_str(), F_OK), 0);
    delete imgfile;
}

TEST_F(CreateSnapshotTest, reject_layer_named_as_journal) {
    create_file_rw("/tmp/overlaybd/data0.lsmt", "/tmp/overlaybd/index0.lsmt");
    // the upper data occupies a journal name and its content is not a snapshot record
    const std::string clash = image_config_path + ".snapshot";
    write_file(clash, "layer");

    std::string cfg = R"delimiter({
    "lowers" : [ { "file" : "/opt/overlaybd/baselayers/ext4_64" } ],
    "upper": { "index": "/tmp/overlaybd/index0.lsmt", "data" : ")"delimiter";
    cfg += clash + R"delimiter(" }
})delimiter";
    write_file(image_config_path, cfg);

    EXPECT_EQ(imgservice->create_image_file(image_config_path.c_str(), ""), nullptr);
    // the recovery refuses instead of deleting a file which is not a snapshot record
    EXPECT_EQ(::access(clash.c_str(), F_OK), 0);
    ::unlink(clash.c_str());
}

TEST_F(CreateSnapshotTest, reject_symlinked_journal) {
    create_file_rw("/tmp/overlaybd/data0.lsmt", "/tmp/overlaybd/index0.lsmt");
    // a layer which is a symlink to a journal file must not be deleted either
    const std::string clash = image_config_path + ".snapshot";
    const std::string link = "/tmp/overlaybd/data_link.lsmt";
    write_file(clash, "layer");
    ::unlink(link.c_str());
    ASSERT_EQ(::symlink(clash.c_str(), link.c_str()), 0);

    std::string cfg = R"delimiter({
    "lowers" : [ { "file" : "/opt/overlaybd/baselayers/ext4_64" } ],
    "upper": { "index": "/tmp/overlaybd/index0.lsmt", "data" : ")"delimiter";
    cfg += link + R"delimiter(" }
})delimiter";
    write_file(image_config_path, cfg);

    EXPECT_EQ(imgservice->create_image_file(image_config_path.c_str(), ""), nullptr);
    EXPECT_EQ(::access(clash.c_str(), F_OK), 0);
    EXPECT_EQ(::access(link.c_str(), F_OK), 0);
    ::unlink(link.c_str());
    ::unlink(clash.c_str());
}

TEST_F(CreateSnapshotTest, reject_dangling_journal) {
    create_file_rw("/tmp/overlaybd/data0.lsmt", "/tmp/overlaybd/index0.lsmt");
    // a dangling symlink occupies the name and is not a record, so it stays
    const std::string clash = image_config_path + ".snapshot";
    ::unlink(clash.c_str());
    ASSERT_EQ(::symlink("/tmp/overlaybd/nowhere", clash.c_str()), 0);

    EXPECT_EQ(imgservice->create_image_file(image_config_path.c_str(), ""), nullptr);
    struct stat st;
    EXPECT_EQ(::lstat(clash.c_str(), &st), 0);
    ::unlink(clash.c_str());
}

TEST_F(CreateSnapshotTest, reject_request_named_as_journal) {
    create_file_rw("/tmp/overlaybd/data0.lsmt", "/tmp/overlaybd/index0.lsmt");
    create_file_rw("/tmp/overlaybd/data1.lsmt", "/tmp/overlaybd/index1.lsmt");

    ImageFile *imgfile = imgservice->create_image_file(image_config_path.c_str(), "");
    EXPECT_NE(imgfile, nullptr);

    // the request sits on the pending record name, and the cleanup must not unlink it
    const std::string record = image_config_path + ".snapshot";
    write_file(record, new_image_config_content);
    EXPECT_EQ(imgfile->create_snapshot(record.c_str()), -1);
    EXPECT_EQ(::access(record.c_str(), F_OK), 0);

    // a symlink to the record is refused as well
    const std::string link = "/tmp/overlaybd/request_link.json";
    ::unlink(link.c_str());
    ASSERT_EQ(::symlink(record.c_str(), link.c_str()), 0);
    EXPECT_EQ(imgfile->create_snapshot(link.c_str()), -1);
    EXPECT_EQ(::access(record.c_str(), F_OK), 0);
    ::unlink(link.c_str());
    ::unlink(record.c_str());

    // the same request from its own path goes through
    write_file(new_image_config_path, new_image_config_content);
    EXPECT_EQ(imgfile->create_snapshot(new_image_config_path.c_str()), 0);

    delete imgfile;
}

TEST_F(CreateSnapshotTest, reject_lower_target_named_as_journal) {
    // a lower target file which occupies a journal name is refused as well
    const std::string clash = image_config_path + ".snapshot";
    write_file(clash, "layer");

    std::string cfg = R"delimiter({
    "lowers" : [
        { "file" : "/opt/overlaybd/baselayers/ext4_64", "targetFile" : ")"delimiter";
    cfg += clash + R"delimiter(" }
    ],
    "upper": { "index": "/tmp/overlaybd/index0.lsmt", "data" : "/tmp/overlaybd/data0.lsmt" }
})delimiter";
    write_file(image_config_path, cfg);

    EXPECT_EQ(imgservice->create_image_file(image_config_path.c_str(), ""), nullptr);
    EXPECT_EQ(::access(clash.c_str(), F_OK), 0);
    ::unlink(clash.c_str());
}

TEST_F(CreateSnapshotTest, recover_uncommitted_move) {
    const std::string data0 = "/tmp/overlaybd/data0.lsmt";
    const std::string moved = data0 + ".moved";
    create_file_rw(data0.c_str(), "/tmp/overlaybd/index0.lsmt");

    auto len = 1 << 20;
    ALIGNED_MEM4K(buf, len);
    for (auto i = 0; i < len; i++)
        buf[i] = rand() % 256;

    ImageFile *imgfile = imgservice->create_image_file(image_config_path.c_str(), "");
    EXPECT_NE(imgfile, nullptr);
    EXPECT_EQ(PWRITEV_SINGLE(imgfile, buf, len, 0), len);
    delete imgfile;

    // the layer was moved and sealed, then the process died before updating the config
    ::unlink(moved.c_str());
    ASSERT_EQ(::rename(data0.c_str(), moved.c_str()), 0);
    append_bytes(moved, 4096);
    write_file(image_config_path + ".snapshot", "{}");
    write_file(image_config_path + ".snapshot.undo", move_record(data0, moved));

    imgfile = imgservice->create_image_file(image_config_path.c_str(), "");
    EXPECT_NE(imgfile, nullptr);
    EXPECT_EQ(::access(data0.c_str(), F_OK), 0);
    EXPECT_NE(::access(moved.c_str(), F_OK), 0);
    EXPECT_NE(::access((image_config_path + ".snapshot").c_str(), F_OK), 0);
    EXPECT_NE(::access((image_config_path + ".snapshot.undo").c_str(), F_OK), 0);

    ALIGNED_MEM4K(buf0, len);
    EXPECT_EQ(PREADV_SINGLE(imgfile, buf0, len, 0), len);
    for (auto i = 0; i < len; i++)
        EXPECT_EQ(buf0[i], buf[i]);
    delete imgfile;
}

TEST_F(CreateSnapshotTest, recover_uncommitted_seal_of_sparse_upper) {
    const std::string data0 = "/tmp/overlaybd/data0.lsmt";
    create_file_rw(data0.c_str(), "/tmp/overlaybd/index0.lsmt", true);

    auto len = 1 << 20;
    ALIGNED_MEM4K(buf, len);
    for (auto i = 0; i < len; i++)
        buf[i] = rand() % 256;

    ImageFile *imgfile = imgservice->create_image_file(image_config_path.c_str(), "");
    EXPECT_NE(imgfile, nullptr);
    EXPECT_EQ(PWRITEV_SINGLE(imgfile, buf, len, 0), len);
    auto sparse_size = file_size(data0);
    delete imgfile;

    // a seal which was never committed appended an index and a trailer
    append_bytes(data0, 4096);
    write_file(image_config_path + ".snapshot", "{}");
    ASSERT_GT(file_size(data0), sparse_size);

    imgfile = imgservice->create_image_file(image_config_path.c_str(), "");
    EXPECT_NE(imgfile, nullptr);
    // a sparse layer is cut back to its vsize when it is opened
    EXPECT_EQ(file_size(data0), sparse_size);

    ALIGNED_MEM4K(buf0, len);
    EXPECT_EQ(PREADV_SINGLE(imgfile, buf0, len, 0), len);
    for (auto i = 0; i < len; i++)
        EXPECT_EQ(buf0[i], buf[i]);
    delete imgfile;
}

TEST_F(CreateSnapshotTest, auto_create_upper_hybrid_and_reopen) {
    const std::string data_path = "/tmp/overlaybd/auto_hybrid_data.lsmt";
    const std::string index_path = "/tmp/overlaybd/auto_hybrid_index.lsmt";
    const std::string cfg_path = "/tmp/overlaybd/auto_hybrid_cfg.json";
    ::unlink(data_path.c_str());
    ::unlink(index_path.c_str());

    std::string cfg = R"({
    "lowers": [
        { "file": "/opt/overlaybd/baselayers/ext4_64" }
    ],
    "upper": {
        "data": "/tmp/overlaybd/auto_hybrid_data.lsmt",
        "index": "/tmp/overlaybd/auto_hybrid_index.lsmt",
        "createIfMissing": true,
        "vsize": 1,
        "rwType": "hybrid"
    }
})";
    write_file(cfg_path, cfg);

    ImageFile *imgfile = imgservice->create_image_file(cfg_path.c_str(), "");
    ASSERT_NE(imgfile, nullptr);
    EXPECT_EQ(::access(data_path.c_str(), F_OK), 0);
    EXPECT_EQ(::access(index_path.c_str(), F_OK), 0);

    const size_t len = 64 * 1024;
    ALIGNED_MEM4K(buf, len);
    for (size_t i = 0; i < len; i++)
        buf[i] = static_cast<char>((i * 31 + 7) & 0xff);
    EXPECT_EQ(PWRITEV_SINGLE(imgfile, buf, len, 0), (ssize_t)len);
    delete imgfile;

    // Reopening with createIfMissing=true must preserve the existing upper data.
    imgfile = imgservice->create_image_file(cfg_path.c_str(), "");
    ASSERT_NE(imgfile, nullptr);
    ALIGNED_MEM4K(buf0, len);
    EXPECT_EQ(PREADV_SINGLE(imgfile, buf0, len, 0), (ssize_t)len);
    for (size_t i = 0; i < len; i++)
        EXPECT_EQ(buf0[i], buf[i]);
    delete imgfile;

    ::unlink(data_path.c_str());
    ::unlink(index_path.c_str());
    ::unlink(cfg_path.c_str());
}

TEST_F(CreateSnapshotTest, auto_create_upper_validation_and_half_state) {
    const std::string data_path = "/tmp/overlaybd/auto_bad_data.lsmt";
    const std::string index_path = "/tmp/overlaybd/auto_bad_index.lsmt";
    const std::string cfg_path = "/tmp/overlaybd/auto_bad_cfg.json";
    ::unlink(data_path.c_str());
    ::unlink(index_path.c_str());

    // Missing vsize when createIfMissing=true must fail.
    write_file(cfg_path, R"({
    "lowers": [{ "file": "/opt/overlaybd/baselayers/ext4_64" }],
    "upper": {
        "data": "/tmp/overlaybd/auto_bad_data.lsmt",
        "index": "/tmp/overlaybd/auto_bad_index.lsmt",
        "createIfMissing": true,
        "rwType": "hybrid"
    }
})");
    EXPECT_EQ(imgservice->create_image_file(cfg_path.c_str(), ""), nullptr);

    // Invalid rwType must fail.
    write_file(cfg_path, R"({
    "lowers": [{ "file": "/opt/overlaybd/baselayers/ext4_64" }],
    "upper": {
        "data": "/tmp/overlaybd/auto_bad_data.lsmt",
        "index": "/tmp/overlaybd/auto_bad_index.lsmt",
        "createIfMissing": true,
        "vsize": 1,
        "rwType": "unknown"
    }
})");
    EXPECT_EQ(imgservice->create_image_file(cfg_path.c_str(), ""), nullptr);

    // Mistyped upper fields must be rejected cleanly without aborting the daemon.
    for (const char *bad_upper : {
             R"({"data":"/tmp/overlaybd/auto_bad_data.lsmt","index":"/tmp/overlaybd/auto_bad_index.lsmt","createIfMissing":"true","vsize":1})",
             R"({"data":"/tmp/overlaybd/auto_bad_data.lsmt","index":"/tmp/overlaybd/auto_bad_index.lsmt","createIfMissing":true,"vsize":-1})",
             R"({"data":"/tmp/overlaybd/auto_bad_data.lsmt","index":"/tmp/overlaybd/auto_bad_index.lsmt","createIfMissing":true,"vsize":"1"})",
             R"({"data":"/tmp/overlaybd/auto_bad_data.lsmt","index":"/tmp/overlaybd/auto_bad_index.lsmt","createIfMissing":true,"vsize":1,"rwType":1})"}) {
        std::string bad_cfg =
            std::string(R"({"lowers":[{"file":"/opt/overlaybd/baselayers/ext4_64"}],"upper":)") +
            bad_upper + "}";
        write_file(cfg_path, bad_cfg);
        EXPECT_EQ(imgservice->create_image_file(cfg_path.c_str(), ""), nullptr);
    }

    // vsize exceeding LSMT's 50-bit sector offset limit (512 PiB) must fail.
    write_file(cfg_path, R"({
    "lowers": [{ "file": "/opt/overlaybd/baselayers/ext4_64" }],
    "upper": {
        "data": "/tmp/overlaybd/auto_bad_data.lsmt",
        "index": "/tmp/overlaybd/auto_bad_index.lsmt",
        "createIfMissing": true,
        "vsize": 536870912,
        "rwType": "hybrid"
    }
})");
    EXPECT_EQ(imgservice->create_image_file(cfg_path.c_str(), ""), nullptr);

    // Mistyped top-level / download / upper fields and empty paths with createIfMissing=true
    // must be rejected cleanly with EINVAL without aborting or silently falling back to RO.
    for (const char *bad_cfg_json : {
             R"([1, 2, 3])",
             R"({"lowers":[{"file":"/opt/overlaybd/baselayers/ext4_64"}],"resultFile":123})",
             R"({"lowers":[{"file":"/opt/overlaybd/baselayers/ext4_64"}],"recordTracePath":42})",
             R"({"lowers":[{"file":"/opt/overlaybd/baselayers/ext4_64"}],"download":{"enable":"yes"}})",
             R"({"lowers":[{"file":"/opt/overlaybd/baselayers/ext4_64"}],"upper":{"data":"","index":"/tmp/overlaybd/auto_bad_index.lsmt","createIfMissing":true,"vsize":1}})",
             R"({"lowers":[{"file":"/opt/overlaybd/baselayers/ext4_64"}],"upper":{"data":"/tmp/overlaybd/auto_bad_data.lsmt","createIfMissing":true,"vsize":1}})"}) {
        write_file(cfg_path, bad_cfg_json);
        EXPECT_EQ(imgservice->create_image_file(cfg_path.c_str(), ""), nullptr);
        EXPECT_EQ(errno, EINVAL);
    }

    // Half-present state (data exists, index absent) must fail with EEXIST without clobbering data,
    // preserve errno even when resultFile cannot be opened, and populate resultFile when writable.
    const std::string res_path = "/tmp/overlaybd/auto_bad_result.txt";
    ::unlink(res_path.c_str());
    write_file(data_path, "existing");
    write_file(cfg_path, R"({
    "lowers": [{ "file": "/opt/overlaybd/baselayers/ext4_64" }],
    "resultFile": "/tmp/overlaybd/nonexistent_dir/result.txt",
    "upper": {
        "data": "/tmp/overlaybd/auto_bad_data.lsmt",
        "index": "/tmp/overlaybd/auto_bad_index.lsmt",
        "createIfMissing": true,
        "vsize": 1,
        "rwType": "hybrid"
    }
})");
    EXPECT_EQ(imgservice->create_image_file(cfg_path.c_str(), ""), nullptr);
    EXPECT_EQ(errno, EEXIST);
    EXPECT_EQ(::access(data_path.c_str(), F_OK), 0);
    EXPECT_NE(::access(index_path.c_str(), F_OK), 0);

    write_file(cfg_path, R"({
    "lowers": [{ "file": "/opt/overlaybd/baselayers/ext4_64" }],
    "resultFile": "/tmp/overlaybd/auto_bad_result.txt",
    "upper": {
        "data": "/tmp/overlaybd/auto_bad_data.lsmt",
        "index": "/tmp/overlaybd/auto_bad_index.lsmt",
        "createIfMissing": true,
        "vsize": 1,
        "rwType": "hybrid"
    }
})");
    EXPECT_EQ(imgservice->create_image_file(cfg_path.c_str(), ""), nullptr);
    EXPECT_EQ(errno, EEXIST);
    {
        std::ifstream rf(res_path);
        std::string res_content;
        std::getline(rf, res_content);
        EXPECT_NE(res_content.find("half-present"), std::string::npos) << res_content;
    }

    ::unlink(res_path.c_str());
    ::unlink(data_path.c_str());
    ::unlink(index_path.c_str());
    ::unlink(cfg_path.c_str());
}

TEST_F(CreateSnapshotTest, auto_create_upper_snapshot_guards) {
    const std::string data0 = "/tmp/overlaybd/snap_auto_data0.lsmt";
    const std::string index0 = "/tmp/overlaybd/snap_auto_index0.lsmt";
    const std::string data1 = "/tmp/overlaybd/snap_auto_data1.lsmt";
    const std::string index1 = "/tmp/overlaybd/snap_auto_index1.lsmt";
    const std::string cfg_path = "/tmp/overlaybd/snap_auto_cfg.json";
    const std::string new_cfg_path = "/tmp/overlaybd/snap_auto_new_cfg.json";
    const std::string dir_link = "/tmp/overlaybd/snap_auto_dir_link";
    for (const auto &p : {data0, index0, data1, index1, cfg_path, new_cfg_path,
                          cfg_path + ".snapshot", cfg_path + ".snapshot.undo", dir_link}) {
        ::unlink(p.c_str());
    }

    // Start from a 64 MiB sparse upper layer.
    create_file_rw(data0.c_str(), index0.c_str(), true);
    write_file(cfg_path, R"({
    "lowers": [{ "file": "/opt/overlaybd/baselayers/ext4_64" }],
    "upper": {
        "data": "/tmp/overlaybd/snap_auto_data0.lsmt",
        "index": "/tmp/overlaybd/snap_auto_index0.lsmt"
    }
})");
    ImageFile *imgfile = imgservice->create_image_file(cfg_path.c_str(), "");
    ASSERT_NE(imgfile, nullptr);

    // 1. Snapshot switching sparse -> append must fail without creating files.
    write_file(new_cfg_path, R"({
    "lowers": [
        { "file": "/opt/overlaybd/baselayers/ext4_64" },
        { "file": "/tmp/overlaybd/snap_auto_data0.lsmt" }
    ],
    "upper": {
        "data": "/tmp/overlaybd/snap_auto_data1.lsmt",
        "index": "/tmp/overlaybd/snap_auto_index1.lsmt",
        "createIfMissing": true,
        "rwType": "append"
    }
})");
    EXPECT_EQ(imgfile->create_snapshot(new_cfg_path.c_str()), -1);
    EXPECT_EQ(errno, EINVAL);
    EXPECT_NE(::access(data1.c_str(), F_OK), 0);
    EXPECT_NE(::access(index1.c_str(), F_OK), 0);

    // 2. Snapshot with mismatched vsize (1 GiB vs running 64 MiB) must fail without creating files.
    write_file(new_cfg_path, R"({
    "lowers": [
        { "file": "/opt/overlaybd/baselayers/ext4_64" },
        { "file": "/tmp/overlaybd/snap_auto_data0.lsmt" }
    ],
    "upper": {
        "data": "/tmp/overlaybd/snap_auto_data1.lsmt",
        "index": "/tmp/overlaybd/snap_auto_index1.lsmt",
        "createIfMissing": true,
        "vsize": 1
    }
})");
    EXPECT_EQ(imgfile->create_snapshot(new_cfg_path.c_str()), -1);
    EXPECT_EQ(errno, EINVAL);
    EXPECT_NE(::access(data1.c_str(), F_OK), 0);

    // 3. Reserved journal path collisions (direct and via symlinked parent dir) must fail.
    ASSERT_EQ(::symlink("/tmp/overlaybd", dir_link.c_str()), 0);
    for (const std::string &bad_data :
         {cfg_path + ".snapshot", cfg_path + ".snapshot.undo",
          dir_link + "/snap_auto_cfg.json.snapshot.undo"}) {
        std::string bad_snap = std::string(R"({
    "lowers": [
        { "file": "/opt/overlaybd/baselayers/ext4_64" },
        { "file": "/tmp/overlaybd/snap_auto_data0.lsmt" }
    ],
    "upper": {
        "data": ")") + bad_data + R"(",
        "index": "/tmp/overlaybd/snap_auto_index1.lsmt",
        "createIfMissing": true
    }
})";
        write_file(new_cfg_path, bad_snap);
        EXPECT_EQ(imgfile->create_snapshot(new_cfg_path.c_str()), -1);
        EXPECT_EQ(errno, EINVAL);
        EXPECT_NE(::access((cfg_path + ".snapshot").c_str(), F_OK), 0);
        EXPECT_NE(::access((cfg_path + ".snapshot.undo").c_str(), F_OK), 0);
        EXPECT_NE(::access(index1.c_str(), F_OK), 0);
    }

    // 4. Snapshot omitting rwType and vsize inherits sparse mode and exact 64 MiB size;
    //    subsequent writes survive reopen.
    write_file(new_cfg_path, R"({
    "lowers": [
        { "file": "/opt/overlaybd/baselayers/ext4_64" },
        { "file": "/tmp/overlaybd/snap_auto_data0.lsmt" }
    ],
    "upper": {
        "data": "/tmp/overlaybd/snap_auto_data1.lsmt",
        "index": "/tmp/overlaybd/snap_auto_index1.lsmt",
        "createIfMissing": true
    }
})");
    ASSERT_EQ(imgfile->create_snapshot(new_cfg_path.c_str()), 0);
    struct stat st = {};
    ASSERT_EQ(imgfile->fstat(&st), 0);
    EXPECT_EQ(st.st_size, 64 << 20);

    const size_t len = 64 * 1024;
    ALIGNED_MEM4K(buf, len);
    for (size_t i = 0; i < len; i++)
        buf[i] = static_cast<char>((i * 17 + 3) & 0xff);
    EXPECT_EQ(PWRITEV_SINGLE(imgfile, buf, len, 0), (ssize_t)len);
    delete imgfile;

    imgfile = imgservice->create_image_file(cfg_path.c_str(), "");
    ASSERT_NE(imgfile, nullptr);
    ALIGNED_MEM4K(buf0, len);
    EXPECT_EQ(PREADV_SINGLE(imgfile, buf0, len, 0), (ssize_t)len);
    for (size_t i = 0; i < len; i++)
        EXPECT_EQ(buf0[i], buf[i]);
    delete imgfile;

    for (const auto &p : {data0, index0, data1, index1, cfg_path, new_cfg_path,
                          cfg_path + ".snapshot", cfg_path + ".snapshot.undo", dir_link}) {
        ::unlink(p.c_str());
    }
}

TEST_F(CreateSnapshotTest, reject_mismatched_hybrid_upper_size) {
    const std::string data0 = "/tmp/overlaybd/snap_sz_data0.lsmt";
    const std::string index0 = "/tmp/overlaybd/snap_sz_index0.lsmt";
    const std::string data1 = "/tmp/overlaybd/snap_sz_data1.lsmt";
    const std::string index1 = "/tmp/overlaybd/snap_sz_index1.lsmt";
    const std::string cfg_path = "/tmp/overlaybd/snap_sz_cfg.json";
    const std::string new_cfg_path = "/tmp/overlaybd/snap_sz_new_cfg.json";
    for (const auto &p : {data0, index0, data1, index1, cfg_path, new_cfg_path,
                          cfg_path + ".snapshot", cfg_path + ".snapshot.undo"}) {
        ::unlink(p.c_str());
    }

    // Running image has 64 MiB virtual size with hybrid upper.
    {
        auto fdata = photon::fs::open_localfile_adaptor(data0.c_str(), O_RDWR | O_CREAT | O_TRUNC, 0600);
        auto findex = photon::fs::open_localfile_adaptor(index0.c_str(), O_RDWR | O_CREAT | O_TRUNC, 0600);
        LSMT::LayerInfo args(fdata, findex);
        args.rw_type = LSMT::RWType::Hybrid;
        args.virtual_size = 64 << 20;
        delete LSMT::create_file_rw(args, true);
    }
    // Pre-create a smaller (32 MiB) hybrid upper to trigger capacity mismatch.
    {
        auto fdata = photon::fs::open_localfile_adaptor(data1.c_str(), O_RDWR | O_CREAT | O_TRUNC, 0600);
        auto findex = photon::fs::open_localfile_adaptor(index1.c_str(), O_RDWR | O_CREAT | O_TRUNC, 0600);
        LSMT::LayerInfo args(fdata, findex);
        args.rw_type = LSMT::RWType::Hybrid;
        args.virtual_size = 32 << 20;
        delete LSMT::create_file_rw(args, true);
    }
    write_file(cfg_path, R"({
    "lowers": [{ "file": "/opt/overlaybd/baselayers/ext4_64" }],
    "upper": {
        "data": "/tmp/overlaybd/snap_sz_data0.lsmt",
        "index": "/tmp/overlaybd/snap_sz_index0.lsmt"
    }
})");
    write_file(new_cfg_path, R"({
    "lowers": [
        { "file": "/opt/overlaybd/baselayers/ext4_64" },
        { "file": "/tmp/overlaybd/snap_sz_data0.lsmt" }
    ],
    "upper": {
        "data": "/tmp/overlaybd/snap_sz_data1.lsmt",
        "index": "/tmp/overlaybd/snap_sz_index1.lsmt"
    }
})");

    ImageFile *imgfile = imgservice->create_image_file(cfg_path.c_str(), "");
    ASSERT_NE(imgfile, nullptr);
    const size_t len = 4096;
    ALIGNED_MEM4K(wbuf, len);
    memset(wbuf, 0x5A, len);
    ASSERT_EQ(PWRITEV_SINGLE(imgfile, wbuf, len, 0), (ssize_t)len);

    EXPECT_EQ(imgfile->create_snapshot(new_cfg_path.c_str()), -1);
    EXPECT_EQ(errno, EINVAL);
    EXPECT_NE(::access((cfg_path + ".snapshot").c_str(), F_OK), 0);

    // Original image size and contents must remain intact.
    struct stat st = {};
    ASSERT_EQ(imgfile->fstat(&st), 0);
    EXPECT_EQ(st.st_size, 64 << 20);
    ALIGNED_MEM4K(rbuf, len);
    ASSERT_EQ(PREADV_SINGLE(imgfile, rbuf, len, 0), (ssize_t)len);
    EXPECT_EQ(memcmp(wbuf, rbuf, len), 0);
    delete imgfile;

    for (const auto &p : {data0, index0, data1, index1, cfg_path, new_cfg_path,
                          cfg_path + ".snapshot", cfg_path + ".snapshot.undo"}) {
        ::unlink(p.c_str());
    }
}

TEST_F(CreateSnapshotTest, reject_snapshot_exceeding_max_layers) {
    const std::string data0 = "/tmp/overlaybd/snap_max_data0.lsmt";
    const std::string index0 = "/tmp/overlaybd/snap_max_index0.lsmt";
    const std::string data1 = "/tmp/overlaybd/snap_max_data1.lsmt";
    const std::string index1 = "/tmp/overlaybd/snap_max_index1.lsmt";
    const std::string cfg_path = "/tmp/overlaybd/snap_max_cfg.json";
    const std::string new_cfg_path = "/tmp/overlaybd/snap_max_new_cfg.json";
    for (const auto &p : {data0, index0, data1, index1, cfg_path, new_cfg_path,
                          cfg_path + ".snapshot", cfg_path + ".snapshot.undo"}) {
        ::unlink(p.c_str());
    }

    create_file_rw(data0.c_str(), index0.c_str());
    std::string lowers_255;
    for (int i = 0; i < LSMT::MAX_STACK_LAYERS; i++) {
        if (i > 0) lowers_255 += ",";
        lowers_255 += R"({"file":"/opt/overlaybd/baselayers/ext4_64"})";
    }
    write_file(cfg_path, "{\"lowers\":[" + lowers_255 +
                             "],\"upper\":{\"data\":\"" + data0 + "\",\"index\":\"" + index0 + "\"}}");
    write_file(new_cfg_path, "{\"lowers\":[" + lowers_255 + ",{\"file\":\"" + data0 +
                                 "\"}],\"upper\":{\"data\":\"" + data1 + "\",\"index\":\"" + index1 +
                                 "\",\"createIfMissing\":true}}");

    ImageFile *imgfile = imgservice->create_image_file(cfg_path.c_str(), "");
    ASSERT_NE(imgfile, nullptr);
    EXPECT_EQ(imgfile->create_snapshot(new_cfg_path.c_str()), -1);
    EXPECT_EQ(errno, EINVAL);
    EXPECT_NE(::access((cfg_path + ".snapshot").c_str(), F_OK), 0);
    EXPECT_NE(::access(data1.c_str(), F_OK), 0);
    delete imgfile;

    // Reopening the original 255-lower config must still succeed.
    imgfile = imgservice->create_image_file(cfg_path.c_str(), "");
    ASSERT_NE(imgfile, nullptr);
    delete imgfile;

    for (const auto &p : {data0, index0, data1, index1, cfg_path, new_cfg_path,
                          cfg_path + ".snapshot", cfg_path + ".snapshot.undo"}) {
        ::unlink(p.c_str());
    }
}

namespace {
class FailCreateIOFile : public photon::fs::ForwardFile_Ownership {
public:
    bool fail_write = false;
    bool short_write = false;
    bool fail_truncate = false;
    off_t fail_truncate_above = -1;

    explicit FailCreateIOFile(photon::fs::IFile *file)
        : photon::fs::ForwardFile_Ownership(file, true) {}

    ssize_t write(const void *buf, size_t count) override {
        if (fail_write) {
            errno = ENOSPC;
            return -1;
        }
        if (short_write) {
            return count > 1 ? static_cast<ssize_t>(count / 2) : 0;
        }
        return m_file->write(buf, count);
    }

    int ftruncate(off_t length) override {
        if (fail_truncate || (fail_truncate_above >= 0 && length > fail_truncate_above)) {
            errno = EFBIG;
            return -1;
        }
        return m_file->ftruncate(length);
    }
};
} // namespace

TEST_F(CreateSnapshotTest, create_file_rw_propagates_io_errors) {
    const std::string data_path = "/tmp/overlaybd/fail_io_data.lsmt";
    const std::string index_path = "/tmp/overlaybd/fail_io_index.lsmt";
    ::unlink(data_path.c_str());
    ::unlink(index_path.c_str());

    // Header write failure on fdata returns nullptr and preserves ENOSPC.
    {
        FailCreateIOFile fdata(photon::fs::open_localfile_adaptor(
            data_path.c_str(), O_RDWR | O_CREAT | O_TRUNC, 0600));
        FailCreateIOFile findex(photon::fs::open_localfile_adaptor(
            index_path.c_str(), O_RDWR | O_CREAT | O_TRUNC, 0600));
        fdata.fail_write = true;
        LSMT::LayerInfo args(&fdata, &findex);
        args.virtual_size = 1 << 20;
        args.rw_type = LSMT::RWType::Hybrid;
        auto *created = LSMT::create_file_rw(args, false);
        int saved = errno;
        EXPECT_EQ(created, nullptr);
        EXPECT_EQ(saved, ENOSPC);
    }

    // Short header write must report EIO instead of stale errno (e.g. ENOENT).
    {
        FailCreateIOFile fdata(photon::fs::open_localfile_adaptor(
            data_path.c_str(), O_RDWR | O_CREAT | O_TRUNC, 0600));
        FailCreateIOFile findex(photon::fs::open_localfile_adaptor(
            index_path.c_str(), O_RDWR | O_CREAT | O_TRUNC, 0600));
        fdata.short_write = true;
        errno = ENOENT;
        LSMT::LayerInfo args(&fdata, &findex);
        args.virtual_size = 1 << 20;
        args.rw_type = LSMT::RWType::Hybrid;
        auto *created = LSMT::create_file_rw(args, false);
        int saved = errno;
        EXPECT_EQ(created, nullptr);
        EXPECT_EQ(saved, EIO);
    }

    // Header write failure on findex returns nullptr and preserves ENOSPC.
    {
        FailCreateIOFile fdata(photon::fs::open_localfile_adaptor(
            data_path.c_str(), O_RDWR | O_CREAT | O_TRUNC, 0600));
        FailCreateIOFile findex(photon::fs::open_localfile_adaptor(
            index_path.c_str(), O_RDWR | O_CREAT | O_TRUNC, 0600));
        findex.fail_write = true;
        LSMT::LayerInfo args(&fdata, &findex);
        args.virtual_size = 1 << 20;
        args.rw_type = LSMT::RWType::Hybrid;
        auto *created = LSMT::create_file_rw(args, false);
        int saved = errno;
        EXPECT_EQ(created, nullptr);
        EXPECT_EQ(saved, ENOSPC);
    }

    // ftruncate failure on sparse layer returns nullptr and preserves EFBIG.
    {
        FailCreateIOFile fdata(photon::fs::open_localfile_adaptor(
            data_path.c_str(), O_RDWR | O_CREAT | O_TRUNC, 0600));
        FailCreateIOFile findex(photon::fs::open_localfile_adaptor(
            index_path.c_str(), O_RDWR | O_CREAT | O_TRUNC, 0600));
        fdata.fail_truncate = true;
        LSMT::LayerInfo args(&fdata, &findex);
        args.virtual_size = 1 << 20;
        args.rw_type = LSMT::RWType::Sparse;
        auto *created = LSMT::create_file_rw(args, false);
        int saved = errno;
        EXPECT_EQ(created, nullptr);
        EXPECT_EQ(saved, EFBIG);
    }

    ::unlink(data_path.c_str());
    ::unlink(index_path.c_str());
}

TEST_F(CreateSnapshotTest, reject_reusing_sealed_sparse_lower_as_upper) {
    const std::string data0 = "/tmp/overlaybd/sparse_s0.data";
    const std::string idx0 = "/tmp/overlaybd/sparse_s0.index";
    const std::string data1 = "/tmp/overlaybd/sparse_s1.data";
    const std::string idx1 = "/tmp/overlaybd/sparse_s1.index";
    const std::string link0 = "/tmp/overlaybd/sparse_s0_link.data";
    const std::string idx2 = "/tmp/overlaybd/sparse_s2.index";
    const std::string ro_cfg = "/tmp/overlaybd/sparse_ro_s1.json";
    for (const auto &p : {data0, idx0, data1, idx1, link0, idx2, ro_cfg})
        ::unlink(p.c_str());

    create_file_rw(data0.c_str(), idx0.c_str(), true);
    create_file_rw(data1.c_str(), idx1.c_str(), true);
    write_file(image_config_path, R"delimiter({
    "lowers": [
        { "file": "/opt/overlaybd/baselayers/ext4_64" }
    ],
    "upper": {
        "index": "/tmp/overlaybd/sparse_s0.index",
        "data": "/tmp/overlaybd/sparse_s0.data"
    }
})delimiter");

    ImageFile *imgfile = imgservice->create_image_file(image_config_path.c_str(), "");
    ASSERT_NE(imgfile, nullptr);

    const size_t len = 1 << 20;
    ALIGNED_MEM4K(buf, len);
    for (size_t i = 0; i < len; i++)
        buf[i] = static_cast<unsigned char>((i * 17 + 3) & 0xff);
    ASSERT_EQ(PWRITEV_SINGLE(imgfile, buf, len, 0), (ssize_t)len);

    // S1 seals sparse_s0.data in place and switches active upper to sparse_s1.
    write_file(new_image_config_path, R"delimiter({
    "lowers": [
        { "file": "/opt/overlaybd/baselayers/ext4_64" },
        { "file": "/tmp/overlaybd/sparse_s0.data" }
    ],
    "upper": {
        "index": "/tmp/overlaybd/sparse_s1.index",
        "data": "/tmp/overlaybd/sparse_s1.data"
    }
})delimiter");
    ASSERT_EQ(imgfile->create_snapshot(new_image_config_path.c_str()), 0);
    off_t sealed_size = file_size(data0);
    ASSERT_GT(sealed_size, (off_t)(64 << 20));

    // S2 mistakenly reuses sealed sparse_s0.data (directly and via symlink) as new upper.
    // Must fail with EINVAL BEFORE open_file_rw can truncate sparse_s0.data's trailer.
    write_file(new_image_config_path, R"delimiter({
    "lowers": [
        { "file": "/opt/overlaybd/baselayers/ext4_64" },
        { "file": "/tmp/overlaybd/sparse_s0.data" },
        { "file": "/tmp/overlaybd/sparse_s1.data" }
    ],
    "upper": {
        "index": "/tmp/overlaybd/sparse_s2.index",
        "data": "/tmp/overlaybd/sparse_s0.data"
    }
})delimiter");
    errno = 0;
    EXPECT_EQ(imgfile->create_snapshot(new_image_config_path.c_str()), -1);
    EXPECT_EQ(errno, EINVAL);
    EXPECT_EQ(file_size(data0), sealed_size);

    ASSERT_EQ(::symlink(data0.c_str(), link0.c_str()), 0);
    write_file(new_image_config_path, R"delimiter({
    "lowers": [
        { "file": "/opt/overlaybd/baselayers/ext4_64" },
        { "file": "/tmp/overlaybd/sparse_s0.data" },
        { "file": "/tmp/overlaybd/sparse_s1.data" }
    ],
    "upper": {
        "index": "/tmp/overlaybd/sparse_s2.index",
        "data": "/tmp/overlaybd/sparse_s0_link.data"
    }
})delimiter");
    errno = 0;
    EXPECT_EQ(imgfile->create_snapshot(new_image_config_path.c_str()), -1);
    EXPECT_EQ(errno, EINVAL);
    EXPECT_EQ(file_size(data0), sealed_size);

    delete imgfile;

    // Sealed S1 sparse layer must remain intact and reopenable read-only.
    write_file(ro_cfg, R"delimiter({
    "lowers": [
        { "file": "/opt/overlaybd/baselayers/ext4_64" },
        { "file": "/tmp/overlaybd/sparse_s0.data" }
    ]
})delimiter");
    ImageFile *ro_img = imgservice->create_image_file(ro_cfg.c_str(), "ro-s1");
    ASSERT_NE(ro_img, nullptr);
    ALIGNED_MEM4K(got, len);
    EXPECT_EQ(PREADV_SINGLE(ro_img, got, len, 0), (ssize_t)len);
    EXPECT_EQ(memcmp(got, buf, len), 0);
    delete ro_img;

    for (const auto &p : {data0, idx0, data1, idx1, link0, idx2, ro_cfg})
        ::unlink(p.c_str());
}

TEST_F(CreateSnapshotTest, inherit_and_validate_non_layer_config_fields) {
    const std::string data0 = "/tmp/overlaybd/attr_d0.lsmt";
    const std::string idx0 = "/tmp/overlaybd/attr_i0.lsmt";
    const std::string data1 = "/tmp/overlaybd/attr_d1.lsmt";
    const std::string idx1 = "/tmp/overlaybd/attr_i1.lsmt";
    for (const auto &p : {data0, idx0, data1, idx1})
        ::unlink(p.c_str());

    create_file_rw(data0.c_str(), idx0.c_str());
    create_file_rw(data1.c_str(), idx1.c_str());

    write_file(image_config_path, R"delimiter({
    "repoBlobUrl": "https://registry.example.com/v2/ns/repo/blobs/",
    "block4k": false,
    "lowers": [
        { "file": "/opt/overlaybd/baselayers/ext4_64", "digest": "sha256:1111" }
    ],
    "upper": {
        "index": "/tmp/overlaybd/attr_i0.lsmt",
        "data": "/tmp/overlaybd/attr_d0.lsmt"
    }
})delimiter");

    ImageFile *imgfile = imgservice->create_image_file(image_config_path.c_str(), "");
    ASSERT_NE(imgfile, nullptr);
    EXPECT_EQ(imgfile->block_size, 512U);

    // Changing block4k online must fail with EINVAL.
    write_file(new_image_config_path, R"delimiter({
    "block4k": true,
    "lowers": [
        { "file": "/opt/overlaybd/baselayers/ext4_64", "digest": "sha256:1111" },
        { "file": "/tmp/overlaybd/attr_d0.lsmt" }
    ],
    "upper": {
        "index": "/tmp/overlaybd/attr_i1.lsmt",
        "data": "/tmp/overlaybd/attr_d1.lsmt"
    }
})delimiter");
    errno = 0;
    EXPECT_EQ(imgfile->create_snapshot(new_image_config_path.c_str()), -1);
    EXPECT_EQ(errno, EINVAL);

    // Explicitly clearing repoBlobUrl when remote digest metadata exists must fail.
    write_file(new_image_config_path, R"delimiter({
    "repoBlobUrl": "",
    "lowers": [
        { "file": "/opt/overlaybd/baselayers/ext4_64", "digest": "sha256:1111" },
        { "file": "/tmp/overlaybd/attr_d0.lsmt" }
    ],
    "upper": {
        "index": "/tmp/overlaybd/attr_i1.lsmt",
        "data": "/tmp/overlaybd/attr_d1.lsmt"
    }
})delimiter");
    errno = 0;
    EXPECT_EQ(imgfile->create_snapshot(new_image_config_path.c_str()), -1);
    EXPECT_EQ(errno, EINVAL);

    // Minimal snapshot config omitting repoBlobUrl and block4k inherits both.
    write_file(new_image_config_path, R"delimiter({
    "lowers": [
        { "file": "/opt/overlaybd/baselayers/ext4_64", "digest": "sha256:1111" },
        { "file": "/tmp/overlaybd/attr_d0.lsmt" }
    ],
    "upper": {
        "index": "/tmp/overlaybd/attr_i1.lsmt",
        "data": "/tmp/overlaybd/attr_d1.lsmt"
    }
})delimiter");
    ASSERT_EQ(imgfile->create_snapshot(new_image_config_path.c_str()), 0);
    // Idempotent retry of the minimal config still succeeds.
    EXPECT_EQ(imgfile->create_snapshot(new_image_config_path.c_str()), 0);

    struct stat st = {};
    ASSERT_EQ(imgfile->fstat(&st), 0);
    EXPECT_EQ(imgfile->block_size, 512U);
    delete imgfile;

    // Reopen persisted config: block4k:false and repoBlobUrl must both survive.
    ImageConfigNS::ImageConfig persisted;
    ASSERT_TRUE(persisted.ParseJSON(image_config_path));
    EXPECT_FALSE(persisted.block4k());
    EXPECT_EQ(persisted.repoBlobUrl(), "https://registry.example.com/v2/ns/repo/blobs/");

    ImageFile *reopened = imgservice->create_image_file(image_config_path.c_str(), "reopen-attr");
    ASSERT_NE(reopened, nullptr);
    EXPECT_EQ(reopened->block_size, 512U);
    delete reopened;

    for (const auto &p : {data0, idx0, data1, idx1})
        ::unlink(p.c_str());
}

TEST_F(CreateSnapshotTest, reject_symlink_dotdot_journal_escape) {
    const std::string base_dir = "/tmp/overlaybd/sym_escape_a";
    const std::string sub_dir = base_dir + "/sub";
    const std::string sym_dir = "/tmp/overlaybd/sym_escape_link";
    const std::string cfg_path = base_dir + "/cfg.json";
    const std::string req_path = base_dir + "/req.json";
    const std::string d0 = base_dir + "/d0.lsmt";
    const std::string i0 = base_dir + "/i0.lsmt";
    system(("rm -rf " + base_dir + " " + sym_dir).c_str());
    ASSERT_EQ(::mkdir(base_dir.c_str(), 0755), 0);
    ASSERT_EQ(::mkdir(sub_dir.c_str(), 0755), 0);
    ASSERT_EQ(::symlink(sub_dir.c_str(), sym_dir.c_str()), 0);

    create_file_rw(d0.c_str(), i0.c_str());
    write_file(cfg_path, R"delimiter({
    "lowers": [{ "file": "/opt/overlaybd/baselayers/ext4_64" }],
    "upper": {
        "index": "/tmp/overlaybd/sym_escape_a/i0.lsmt",
        "data": "/tmp/overlaybd/sym_escape_a/d0.lsmt"
    }
})delimiter");

    ImageFile *imgfile = imgservice->create_image_file(cfg_path.c_str(), "sym-esc");
    ASSERT_NE(imgfile, nullptr);

    // "/tmp/overlaybd/sym_escape_link/../cfg.json.snapshot" resolves via POSIX
    // symlink-before-dotdot rules to "/tmp/overlaybd/sym_escape_a/cfg.json.snapshot".
    write_file(req_path, R"delimiter({
    "lowers": [
        { "file": "/opt/overlaybd/baselayers/ext4_64" },
        { "file": "/tmp/overlaybd/sym_escape_a/d0.lsmt" }
    ],
    "upper": {
        "index": "/tmp/overlaybd/sym_escape_a/i1.lsmt",
        "data": "/tmp/overlaybd/sym_escape_link/../cfg.json.snapshot",
        "createIfMissing": true
    }
})delimiter");
    errno = 0;
    EXPECT_EQ(imgfile->create_snapshot(req_path.c_str()), -1);
    EXPECT_EQ(errno, EINVAL);
    EXPECT_NE(::access((cfg_path + ".snapshot").c_str(), F_OK), 0);

    delete imgfile;
    system(("rm -rf " + base_dir + " " + sym_dir).c_str());
}

TEST_F(CreateSnapshotTest, sparse_aborted_snapshot_then_resize_stays_clean) {
    const std::string data0 = "/tmp/overlaybd/sp_rsz_d0.lsmt";
    const std::string idx0 = "/tmp/overlaybd/sp_rsz_i0.lsmt";
    const std::string data1 = "/tmp/overlaybd/sp_rsz_d1.lsmt";
    const std::string idx1 = "/tmp/overlaybd/sp_rsz_i1.lsmt";
    for (const auto &p : {data0, idx0, data1, idx1})
        ::unlink(p.c_str());

    create_file_rw(data0.c_str(), idx0.c_str(), true);
    create_file_rw(data1.c_str(), idx1.c_str(), true);
    write_file(image_config_path, R"delimiter({
    "lowers": [{ "file": "/opt/overlaybd/baselayers/ext4_64" }],
    "upper": {
        "index": "/tmp/overlaybd/sp_rsz_i0.lsmt",
        "data": "/tmp/overlaybd/sp_rsz_d0.lsmt"
    }
})delimiter");

    ImageFile *imgfile = imgservice->create_image_file(image_config_path.c_str(), "sp-rsz");
    ASSERT_NE(imgfile, nullptr);

    const size_t len = 64 * 1024;
    ALIGNED_MEM4K(wbuf, len);
    memset(wbuf, 0x5A, len);
    ASSERT_EQ(PWRITEV_SINGLE(imgfile, wbuf, len, 0), (ssize_t)len);

    // Force commit() rename to fail by replacing image_config_path with a directory
    // AFTER opening, leaving an aborted seal tail beyond 64 MiB + 4 KiB.
    write_file(new_image_config_path, R"delimiter({
    "lowers": [
        { "file": "/opt/overlaybd/baselayers/ext4_64" },
        { "file": "/tmp/overlaybd/sp_rsz_d0.lsmt" }
    ],
    "upper": {
        "index": "/tmp/overlaybd/sp_rsz_i1.lsmt",
        "data": "/tmp/overlaybd/sp_rsz_d1.lsmt"
    }
})delimiter");
    ASSERT_EQ(::unlink(image_config_path.c_str()), 0);
    ASSERT_EQ(::mkdir(image_config_path.c_str(), 0755), 0);
    EXPECT_EQ(imgfile->create_snapshot(new_image_config_path.c_str()), -1);
    EXPECT_GT(file_size(data0), (off_t)((64 << 20) + 4096));

    ASSERT_EQ(::rmdir(image_config_path.c_str()), 0);
    write_file(image_config_path, R"delimiter({
    "lowers": [{ "file": "/opt/overlaybd/baselayers/ext4_64" }],
    "upper": {
        "index": "/tmp/overlaybd/sp_rsz_i0.lsmt",
        "data": "/tmp/overlaybd/sp_rsz_d0.lsmt"
    }
})delimiter");

    // Grow sparse upper from 64 MiB to 128 MiB: stale seal tail at [64 MiB, ...)
    // must be stripped before extending EOF so reopen sees clean zeros there.
    ASSERT_EQ(imgfile->resize(128ULL << 20, false), 0);
    delete imgfile;

    ImageFile *reopened = imgservice->create_image_file(image_config_path.c_str(), "sp-rsz-2");
    ASSERT_NE(reopened, nullptr);
    ALIGNED_MEM4K(tail_buf, len);
    memset(tail_buf, 0xFF, len);
    ASSERT_EQ(PREADV_SINGLE(reopened, tail_buf, len, 64ULL << 20), (ssize_t)len);
    for (size_t i = 0; i < len; i++)
        ASSERT_EQ(tail_buf[i], 0) << "non-zero byte at grown offset +" << i;
    delete reopened;

    for (const auto &p : {data0, idx0, data1, idx1})
        ::unlink(p.c_str());
}

TEST_F(CreateSnapshotTest, reject_cross_type_sealed_sparse_upper_preserves_layer) {
    const std::string sp_data = "/tmp/overlaybd/xtype_sealed_sparse.data";
    const std::string sp_idx = "/tmp/overlaybd/xtype_sealed_sparse.index";
    const std::string app_data = "/tmp/overlaybd/xtype_app.data";
    const std::string app_idx = "/tmp/overlaybd/xtype_app.index";
    const std::string cand_idx = "/tmp/overlaybd/xtype_cand.index";
    const std::string ro_cfg = "/tmp/overlaybd/xtype_ro_sparse.json";
    for (const auto &p : {sp_data, sp_idx, app_data, app_idx, cand_idx, ro_cfg})
        ::unlink(p.c_str());

    // Build an external sealed 64 MiB sparse layer NOT in the running device's lowers.
    const size_t len = 1 << 20;
    ALIGNED_MEM4K(sp_buf, len);
    for (size_t i = 0; i < len; i++)
        sp_buf[i] = static_cast<unsigned char>((i * 29 + 7) & 0xff);
    {
        auto fdata = photon::fs::open_localfile_adaptor(
            sp_data.c_str(), O_RDWR | O_CREAT | O_TRUNC, S_IRWXU);
        auto findex = photon::fs::open_localfile_adaptor(
            sp_idx.c_str(), O_RDWR | O_CREAT | O_TRUNC, S_IRWXU);
        LSMT::LayerInfo args(fdata, findex);
        args.rw_type = LSMT::RWType::Sparse;
        args.virtual_size = 64 << 20;
        auto *rw = LSMT::create_file_rw(args, true);
        ASSERT_NE(rw, nullptr);
        ASSERT_EQ(PWRITEV_SINGLE(rw, sp_buf, len, 0), (ssize_t)len);
        ASSERT_EQ(rw->close_seal(), 0);
        delete rw;
    }
    off_t sealed_size = file_size(sp_data);
    ASSERT_GT(sealed_size, (off_t)((64 << 20) + 4096));

    // Open a running APPEND device and submit a snapshot naming the external
    // sealed sparse file as candidate upper.data (with an existing empty index
    // file so open_upper reaches header inspection). Must fail with EINVAL
    // WITHOUT truncating sp_data's sealed index/trailer.
    create_file_rw(app_data.c_str(), app_idx.c_str(), false);
    const std::string dummy_data = "/tmp/overlaybd/xtype_dummy.data";
    ::unlink(dummy_data.c_str());
    create_file_rw(dummy_data.c_str(), cand_idx.c_str(), false);
    ::unlink(dummy_data.c_str());
    write_file(image_config_path, R"delimiter({
    "lowers": [{ "file": "/opt/overlaybd/baselayers/ext4_64" }],
    "upper": {
        "index": "/tmp/overlaybd/xtype_app.index",
        "data": "/tmp/overlaybd/xtype_app.data"
    }
})delimiter");
    ImageFile *imgfile = imgservice->create_image_file(image_config_path.c_str(), "xtype-app");
    ASSERT_NE(imgfile, nullptr);

    write_file(new_image_config_path, R"delimiter({
    "lowers": [
        { "file": "/opt/overlaybd/baselayers/ext4_64" },
        { "file": "/tmp/overlaybd/xtype_app.data" }
    ],
    "upper": {
        "index": "/tmp/overlaybd/xtype_cand.index",
        "data": "/tmp/overlaybd/xtype_sealed_sparse.data"
    }
})delimiter");
    errno = 0;
    EXPECT_EQ(imgfile->create_snapshot(new_image_config_path.c_str()), -1);
    EXPECT_EQ(errno, EINVAL);
    EXPECT_EQ(file_size(sp_data), sealed_size);
    delete imgfile;

    // External sealed sparse layer must still reopen RO cleanly with original data.
    write_file(ro_cfg, R"delimiter({
    "lowers": [
        { "file": "/opt/overlaybd/baselayers/ext4_64" },
        { "file": "/tmp/overlaybd/xtype_sealed_sparse.data" }
    ]
})delimiter");
    ImageFile *ro_img = imgservice->create_image_file(ro_cfg.c_str(), "xtype-ro");
    ASSERT_NE(ro_img, nullptr);
    ALIGNED_MEM4K(got, len);
    EXPECT_EQ(PREADV_SINGLE(ro_img, got, len, 0), (ssize_t)len);
    EXPECT_EQ(memcmp(got, sp_buf, len), 0);
    delete ro_img;

    for (const auto &p : {sp_data, sp_idx, app_data, app_idx, cand_idx, ro_cfg})
        ::unlink(p.c_str());
}

TEST_F(CreateSnapshotTest, reject_reusing_lower_dir_sealed_file_as_upper) {
    const std::string ldir = "/tmp/overlaybd/dir_lower_case";
    const std::string sealed = ldir + "/overlaybd.sealed";
    const std::string sp_idx = "/tmp/overlaybd/dir_lower_sp.index";
    const std::string d0 = "/tmp/overlaybd/dir_lower_d0.lsmt";
    const std::string i0 = "/tmp/overlaybd/dir_lower_i0.lsmt";
    const std::string i1 = "/tmp/overlaybd/dir_lower_i1.lsmt";
    system(("rm -rf " + ldir).c_str());
    ASSERT_EQ(::mkdir(ldir.c_str(), 0755), 0);
    for (const auto &p : {sp_idx, d0, i0, i1})
        ::unlink(p.c_str());

    // Create a sealed sparse lower stored at ldir/overlaybd.sealed.
    {
        auto fdata = photon::fs::open_localfile_adaptor(
            sealed.c_str(), O_RDWR | O_CREAT | O_TRUNC, S_IRWXU);
        auto findex = photon::fs::open_localfile_adaptor(
            sp_idx.c_str(), O_RDWR | O_CREAT | O_TRUNC, S_IRWXU);
        LSMT::LayerInfo args(fdata, findex);
        args.rw_type = LSMT::RWType::Sparse;
        args.virtual_size = 64 << 20;
        auto *rw = LSMT::create_file_rw(args, true);
        ASSERT_NE(rw, nullptr);
        ASSERT_EQ(rw->close_seal(), 0);
        delete rw;
    }
    off_t sealed_size = file_size(sealed);

    create_file_rw(d0.c_str(), i0.c_str(), true);
    write_file(image_config_path, R"delimiter({
    "lowers": [
        { "file": "/opt/overlaybd/baselayers/ext4_64" },
        { "dir": "/tmp/overlaybd/dir_lower_case" }
    ],
    "upper": {
        "index": "/tmp/overlaybd/dir_lower_i0.lsmt",
        "data": "/tmp/overlaybd/dir_lower_d0.lsmt"
    }
})delimiter");
    ImageFile *imgfile = imgservice->create_image_file(image_config_path.c_str(), "dir-lower");
    ASSERT_NE(imgfile, nullptr);

    write_file(new_image_config_path, R"delimiter({
    "lowers": [
        { "file": "/opt/overlaybd/baselayers/ext4_64" },
        { "dir": "/tmp/overlaybd/dir_lower_case" },
        { "file": "/tmp/overlaybd/dir_lower_d0.lsmt" }
    ],
    "upper": {
        "index": "/tmp/overlaybd/dir_lower_i1.lsmt",
        "data": "/tmp/overlaybd/dir_lower_case/overlaybd.sealed"
    }
})delimiter");
    errno = 0;
    EXPECT_EQ(imgfile->create_snapshot(new_image_config_path.c_str()), -1);
    EXPECT_EQ(errno, EINVAL);
    EXPECT_EQ(file_size(sealed), sealed_size);
    delete imgfile;

    system(("rm -rf " + ldir).c_str());
    for (const auto &p : {sp_idx, d0, i0, i1})
        ::unlink(p.c_str());
}

TEST_F(CreateSnapshotTest, sparse_update_vsize_ftruncate_failure_preserves_header) {
    const std::string data_path = "/tmp/overlaybd/sp_trunc_fail.data";
    const std::string idx_path = "/tmp/overlaybd/sp_trunc_fail.index";
    ::unlink(data_path.c_str());
    ::unlink(idx_path.c_str());

    const uint64_t orig_vsize = 1ULL << 20;
    const uint64_t grow_vsize = 2ULL << 20;
    {
        auto *fdata = photon::fs::open_localfile_adaptor(
            data_path.c_str(), O_RDWR | O_CREAT | O_TRUNC, 0600);
        auto *findex = photon::fs::open_localfile_adaptor(
            idx_path.c_str(), O_RDWR | O_CREAT | O_TRUNC, 0600);
        LSMT::LayerInfo args(fdata, findex);
        args.virtual_size = orig_vsize;
        args.rw_type = LSMT::RWType::Sparse;
        auto *created = LSMT::create_file_rw(args, true);
        ASSERT_NE(created, nullptr);
        delete created;
    }

    // Fail the growing ftruncate (> orig_vsize + 4096) with EFBIG.
    {
        FailCreateIOFile fdata(photon::fs::open_localfile_adaptor(
            data_path.c_str(), O_RDWR, 0600));
        FailCreateIOFile findex(photon::fs::open_localfile_adaptor(
            idx_path.c_str(), O_RDWR, 0600));
        auto *rw = LSMT::open_file_rw(&fdata, &findex, false);
        ASSERT_NE(rw, nullptr);
        fdata.fail_truncate_above = static_cast<off_t>(orig_vsize + LSMT::ALIGNMENT4K);
        errno = 0;
        EXPECT_EQ(rw->update_vsize(grow_vsize), -1);
        EXPECT_EQ(errno, EFBIG);
        struct stat st = {};
        ASSERT_EQ(rw->fstat(&st), 0);
        EXPECT_EQ(static_cast<uint64_t>(st.st_size), orig_vsize);
        delete rw;
    }

    // Reopening from disk must still report the original virtual_size, not grow_vsize.
    {
        auto *fdata = photon::fs::open_localfile_adaptor(data_path.c_str(), O_RDWR, 0600);
        auto *findex = photon::fs::open_localfile_adaptor(idx_path.c_str(), O_RDWR, 0600);
        auto *rw = LSMT::open_file_rw(fdata, findex, true);
        ASSERT_NE(rw, nullptr);
        struct stat st = {};
        ASSERT_EQ(rw->fstat(&st), 0);
        EXPECT_EQ(static_cast<uint64_t>(st.st_size), orig_vsize);
        delete rw;
    }

    ::unlink(data_path.c_str());
    ::unlink(idx_path.c_str());
}

TEST_F(CreateSnapshotTest, reject_move_to_lower_dir_candidate) {
    const std::string ldir = "/tmp/overlaybd/dir_move_clash";
    const std::string sealed = ldir + "/overlaybd.sealed";
    const std::string commit_target = ldir + "/overlaybd.commit";
    const std::string dl_target = ldir + "/.download";
    const std::string sp_idx = "/tmp/overlaybd/dir_mv_sp.index";
    const std::string d0 = "/tmp/overlaybd/dir_mv_d0.lsmt";
    const std::string i0 = "/tmp/overlaybd/dir_mv_i0.lsmt";
    const std::string d1 = "/tmp/overlaybd/dir_mv_d1.lsmt";
    const std::string i1 = "/tmp/overlaybd/dir_mv_i1.lsmt";
    system(("rm -rf " + ldir).c_str());
    ASSERT_EQ(::mkdir(ldir.c_str(), 0755), 0);
    for (const auto &p : {sp_idx, d0, i0, d1, i1})
        ::unlink(p.c_str());

    // lower.dir resolves overlaybd.sealed; overlaybd.commit and .download do NOT
    // exist yet (e.g. pending background download). Moving the snapshot upper
    // into either path must be rejected with EINVAL.
    {
        auto fdata = photon::fs::open_localfile_adaptor(
            sealed.c_str(), O_RDWR | O_CREAT | O_TRUNC, S_IRWXU);
        auto findex = photon::fs::open_localfile_adaptor(
            sp_idx.c_str(), O_RDWR | O_CREAT | O_TRUNC, S_IRWXU);
        LSMT::LayerInfo args(fdata, findex);
        args.rw_type = LSMT::RWType::Sparse;
        args.virtual_size = 64 << 20;
        auto *rw = LSMT::create_file_rw(args, true);
        ASSERT_NE(rw, nullptr);
        ASSERT_EQ(rw->close_seal(), 0);
        delete rw;
    }

    create_file_rw(d0.c_str(), i0.c_str(), true);
    write_file(image_config_path, R"delimiter({
    "lowers": [
        { "file": "/opt/overlaybd/baselayers/ext4_64" },
        { "dir": "/tmp/overlaybd/dir_move_clash" }
    ],
    "upper": {
        "index": "/tmp/overlaybd/dir_mv_i0.lsmt",
        "data": "/tmp/overlaybd/dir_mv_d0.lsmt"
    }
})delimiter");
    ImageFile *imgfile = imgservice->create_image_file(image_config_path.c_str(), "dir-mv");
    ASSERT_NE(imgfile, nullptr);

    for (const std::string &bad_target : {commit_target, dl_target}) {
        std::string req = R"delimiter({
    "lowers": [
        { "file": "/opt/overlaybd/baselayers/ext4_64" },
        { "dir": "/tmp/overlaybd/dir_move_clash" },
        { "file": ")delimiter" + bad_target + R"delimiter(" }
    ],
    "upper": {
        "index": "/tmp/overlaybd/dir_mv_i1.lsmt",
        "data": "/tmp/overlaybd/dir_mv_d1.lsmt",
        "createIfMissing": true
    }
})delimiter";
        write_file(new_image_config_path, req);
        errno = 0;
        EXPECT_EQ(imgfile->create_snapshot(new_image_config_path.c_str()), -1);
        EXPECT_EQ(errno, EINVAL);
        EXPECT_NE(::access(bad_target.c_str(), F_OK), 0);
        EXPECT_NE(::access(d1.c_str(), F_OK), 0);
        EXPECT_NE(::access(i1.c_str(), F_OK), 0);
    }

    delete imgfile;
    system(("rm -rf " + ldir).c_str());
    for (const auto &p : {sp_idx, d0, i0, d1, i1})
        ::unlink(p.c_str());
}

TEST_F(CreateSnapshotTest, create_if_missing_unlinks_and_skips_orphan_dirs_on_failure) {
    const std::string d0 = "/tmp/overlaybd/orphan_d0.lsmt";
    const std::string i0 = "/tmp/overlaybd/orphan_i0.lsmt";
    const std::string d1 = "/tmp/overlaybd/orphan_d1.lsmt";
    const std::string i1 = "/tmp/overlaybd/orphan_i1.lsmt";
    const std::string orphan_dir = "/tmp/overlaybd/orphan_move_dir";
    const std::string orphan_sub = orphan_dir + "/nested";
    const std::string move_target = orphan_sub + "/sealed.lsmt";
    system(("rm -rf " + orphan_dir).c_str());
    for (const auto &p : {d0, i0, d1, i1})
        ::unlink(p.c_str());

    create_file_rw(d0.c_str(), i0.c_str());
    write_file(image_config_path, R"delimiter({
    "lowers": [{ "file": "/opt/overlaybd/baselayers/ext4_64" }],
    "upper": {
        "index": "/tmp/overlaybd/orphan_i0.lsmt",
        "data": "/tmp/overlaybd/orphan_d0.lsmt"
    }
})delimiter");
    ImageFile *imgfile = imgservice->create_image_file(image_config_path.c_str(), "orphan-chk");
    ASSERT_NE(imgfile, nullptr);

    // 1. Validation collision (upper == move_to) must NOT create orphan_move_dir.
    std::string bad_req = R"delimiter({
    "lowers": [
        { "file": "/opt/overlaybd/baselayers/ext4_64" },
        { "file": "/tmp/overlaybd/orphan_move_dir/nested/sealed.lsmt" }
    ],
    "upper": {
        "index": "/tmp/overlaybd/orphan_i1.lsmt",
        "data": "/tmp/overlaybd/orphan_move_dir/nested/sealed.lsmt",
        "createIfMissing": true
    }
})delimiter";
    errno = 0;
    EXPECT_EQ(imgfile->create_snapshot_from_bytes(bad_req), -1);
    EXPECT_EQ(errno, EINVAL);
    EXPECT_NE(::access(orphan_dir.c_str(), F_OK), 0);

    // 2. Post-open_upper failure (before_commit returns EBUSY) must roll back
    //    both newly created upper files AND the move parent dir created for
    //    dentry-key locking before commit.
    std::string good_req = R"delimiter({
    "lowers": [
        { "file": "/opt/overlaybd/baselayers/ext4_64" },
        { "file": "/tmp/overlaybd/orphan_move_dir/nested/sealed.lsmt" }
    ],
    "upper": {
        "index": "/tmp/overlaybd/orphan_i1.lsmt",
        "data": "/tmp/overlaybd/orphan_d1.lsmt",
        "createIfMissing": true
    }
})delimiter";
    bool hook_called = false;
    bool did_commit = true;
    errno = 0;
    EXPECT_EQ(imgfile->create_snapshot_from_bytes(
                  good_req,
                  [&](const ImageFile::SnapshotCommitInfo &info) -> int {
                      hook_called = true;
                      EXPECT_EQ(info.new_upper_data, d1);
                      EXPECT_EQ(info.new_upper_index, i1);
                      EXPECT_EQ(info.sealed_lower_path, move_target);
                      EXPECT_TRUE(info.has_new_upper_data_stat);
                      EXPECT_TRUE(info.has_new_upper_index_stat);
                      EXPECT_TRUE(info.has_sealed_lower_stat);
                      struct stat st0 = {}, std1 = {}, sti1 = {};
                      EXPECT_EQ(::stat(d0.c_str(), &st0), 0);
                      EXPECT_EQ(::stat(d1.c_str(), &std1), 0);
                      EXPECT_EQ(::stat(i1.c_str(), &sti1), 0);
                      EXPECT_EQ(info.sealed_lower_dev, static_cast<uint64_t>(st0.st_dev));
                      EXPECT_EQ(info.sealed_lower_ino, static_cast<uint64_t>(st0.st_ino));
                      EXPECT_EQ(info.new_upper_data_dev, static_cast<uint64_t>(std1.st_dev));
                      EXPECT_EQ(info.new_upper_data_ino, static_cast<uint64_t>(std1.st_ino));
                      EXPECT_EQ(info.new_upper_index_dev, static_cast<uint64_t>(sti1.st_dev));
                      EXPECT_EQ(info.new_upper_index_ino, static_cast<uint64_t>(sti1.st_ino));
                      // Move parent dir exists during before_commit so commit
                      // locks can resolve its (dev, ino) + basename dentry key;
                      // DEFER rolls it back when before_commit rejects.
                      EXPECT_EQ(::access(orphan_sub.c_str(), F_OK), 0);
                      errno = EBUSY;
                      return -1;
                  },
                  &did_commit),
              -1);
    EXPECT_EQ(errno, EBUSY);
    EXPECT_TRUE(hook_called);
    EXPECT_FALSE(did_commit);
    EXPECT_NE(::access(d1.c_str(), F_OK), 0);
    EXPECT_NE(::access(i1.c_str(), F_OK), 0);
    EXPECT_NE(::access(orphan_dir.c_str(), F_OK), 0);

    // 3. Failure AFTER mkdir_p_track (e.g. rename fails because config is a dir)
    //    must roll back both newly created upper files AND created move dirs.
    ASSERT_EQ(::unlink(image_config_path.c_str()), 0);
    ASSERT_EQ(::mkdir(image_config_path.c_str(), 0755), 0);
    EXPECT_EQ(imgfile->create_snapshot_from_bytes(good_req), -1);
    EXPECT_NE(::access(d1.c_str(), F_OK), 0);
    EXPECT_NE(::access(i1.c_str(), F_OK), 0);
    EXPECT_NE(::access(orphan_dir.c_str(), F_OK), 0);
    EXPECT_EQ(::access(d0.c_str(), F_OK), 0);
    ASSERT_EQ(::rmdir(image_config_path.c_str()), 0);

    delete imgfile;
    system(("rm -rf " + orphan_dir).c_str());
    for (const auto &p : {d0, i0, d1, i1})
        ::unlink(p.c_str());
}

TEST_F(CreateSnapshotTest, reject_non_empty_upper_and_non_empty_sparse_index) {
    // Part A: append device must reject pre-existing non-empty candidate upper.
    const std::string a_d0 = "/tmp/overlaybd/ne_a_d0.lsmt";
    const std::string a_i0 = "/tmp/overlaybd/ne_a_i0.lsmt";
    const std::string a_d1 = "/tmp/overlaybd/ne_a_d1.lsmt";
    const std::string a_i1 = "/tmp/overlaybd/ne_a_i1.lsmt";
    for (const auto &p : {a_d0, a_i0, a_d1, a_i1})
        ::unlink(p.c_str());

    create_file_rw(a_d0.c_str(), a_i0.c_str(), false);
    {
        auto fdata = photon::fs::open_localfile_adaptor(
            a_d1.c_str(), O_RDWR | O_CREAT | O_TRUNC, S_IRWXU);
        auto findex = photon::fs::open_localfile_adaptor(
            a_i1.c_str(), O_RDWR | O_CREAT | O_TRUNC, S_IRWXU);
        LSMT::LayerInfo args(fdata, findex);
        args.rw_type = LSMT::RWType::Append;
        args.virtual_size = 64 << 20;
        auto *rw = LSMT::create_file_rw(args, true);
        ASSERT_NE(rw, nullptr);
        ALIGNED_MEM4K(buf, 4096);
        memset(buf, 0x33, 4096);
        ASSERT_EQ(PWRITEV_SINGLE(rw, buf, 4096, 0), 4096);
        delete rw;
    }
    write_file(image_config_path, R"delimiter({
    "lowers": [{ "file": "/opt/overlaybd/baselayers/ext4_64" }],
    "upper": {
        "index": "/tmp/overlaybd/ne_a_i0.lsmt",
        "data": "/tmp/overlaybd/ne_a_d0.lsmt"
    }
})delimiter");
    ImageFile *app_img = imgservice->create_image_file(image_config_path.c_str(), "ne-app");
    ASSERT_NE(app_img, nullptr);
    write_file(new_image_config_path, R"delimiter({
    "lowers": [
        { "file": "/opt/overlaybd/baselayers/ext4_64" },
        { "file": "/tmp/overlaybd/ne_a_d0.lsmt" }
    ],
    "upper": {
        "index": "/tmp/overlaybd/ne_a_i1.lsmt",
        "data": "/tmp/overlaybd/ne_a_d1.lsmt"
    }
})delimiter");
    errno = 0;
    EXPECT_EQ(app_img->create_snapshot(new_image_config_path.c_str()), -1);
    EXPECT_EQ(errno, EINVAL);
    delete app_img;
    for (const auto &p : {a_d0, a_i0, a_d1, a_i1})
        ::unlink(p.c_str());

    // Part B: sparse device must reject a non-empty pre-existing upper.index
    // (e.g. an external file) without modifying it.
    const std::string s_d0 = "/tmp/overlaybd/ne_s_d0.lsmt";
    const std::string s_i0 = "/tmp/overlaybd/ne_s_i0.lsmt";
    const std::string s_d1 = "/tmp/overlaybd/ne_s_d1.lsmt";
    const std::string s_i1 = "/tmp/overlaybd/ne_s_i1.lsmt";
    for (const auto &p : {s_d0, s_i0, s_d1, s_i1})
        ::unlink(p.c_str());

    create_file_rw(s_d0.c_str(), s_i0.c_str(), true);
    create_file_rw(s_d1.c_str(), s_i1.c_str(), true);
    write_file(s_i1, "external-important-data");
    off_t orig_idx_size = file_size(s_i1);

    write_file(image_config_path, R"delimiter({
    "lowers": [{ "file": "/opt/overlaybd/baselayers/ext4_64" }],
    "upper": {
        "index": "/tmp/overlaybd/ne_s_i0.lsmt",
        "data": "/tmp/overlaybd/ne_s_d0.lsmt"
    }
})delimiter");
    ImageFile *sp_img = imgservice->create_image_file(image_config_path.c_str(), "ne-sp");
    ASSERT_NE(sp_img, nullptr);
    write_file(new_image_config_path, R"delimiter({
    "lowers": [
        { "file": "/opt/overlaybd/baselayers/ext4_64" },
        { "file": "/tmp/overlaybd/ne_s_d0.lsmt" }
    ],
    "upper": {
        "index": "/tmp/overlaybd/ne_s_i1.lsmt",
        "data": "/tmp/overlaybd/ne_s_d1.lsmt"
    }
})delimiter");
    errno = 0;
    EXPECT_EQ(sp_img->create_snapshot(new_image_config_path.c_str()), -1);
    EXPECT_EQ(errno, EINVAL);
    EXPECT_EQ(file_size(s_i1), orig_idx_size);
    delete sp_img;

    for (const auto &p : {s_d0, s_i0, s_d1, s_i1})
        ::unlink(p.c_str());
}

TEST_F(CreateSnapshotTest, reject_crafted_upper_index_and_non_empty_append_data) {
    const std::string d0 = "/tmp/overlaybd/craft_d0.lsmt";
    const std::string i0 = "/tmp/overlaybd/craft_i0.lsmt";
    const std::string d1 = "/tmp/overlaybd/craft_d1.lsmt";
    const std::string i1 = "/tmp/overlaybd/craft_i1.lsmt";
    const std::string sp_data = "/tmp/overlaybd/craft_sp.lsmt";
    const std::string sp_idx = "/tmp/overlaybd/craft_sp.idx";
    const std::string bad_idx = "/tmp/overlaybd/craft_bad.idx";
    const std::string huge_idx = "/tmp/overlaybd/craft_huge.idx";
    for (const auto &p : {d0, i0, d1, i1, sp_data, sp_idx, bad_idx, huge_idx})
        ::unlink(p.c_str());

    create_file_rw(d0.c_str(), i0.c_str(), false);
    create_file_rw(d1.c_str(), i1.c_str(), false);
    create_file_rw(sp_data.c_str(), sp_idx.c_str(), true);

    // 1. Direct LSMT::open_file_rw with a sparse data file as findex must
    //    return nullptr with EINVAL (never trigger assert() / SIGABRT).
    {
        auto *fd = photon::fs::open_localfile_adaptor(d1.c_str(), O_RDWR, 0600);
        auto *fi = photon::fs::open_localfile_adaptor(sp_data.c_str(), O_RDWR, 0600);
        ASSERT_NE(fd, nullptr);
        ASSERT_NE(fi, nullptr);
        errno = 0;
        EXPECT_EQ(LSMT::open_file_rw(fd, fi, false), nullptr);
        EXPECT_EQ(errno, EINVAL);
        delete fd;
        delete fi;
    }

    // 2. Direct LSMT::open_file_rw with a misaligned (4096 + 8 byte) index file
    //    must return nullptr with EINVAL (never heap-overflow posix_memalign).
    {
        create_file_rw(d1.c_str(), bad_idx.c_str(), false);
        append_bytes(bad_idx, 8);
        ASSERT_EQ(file_size(bad_idx), 4096 + 8);
        auto *fd = photon::fs::open_localfile_adaptor(d1.c_str(), O_RDWR, 0600);
        auto *fi = photon::fs::open_localfile_adaptor(bad_idx.c_str(), O_RDWR, 0600);
        ASSERT_NE(fd, nullptr);
        ASSERT_NE(fi, nullptr);
        errno = 0;
        EXPECT_EQ(LSMT::open_file_rw(fd, fi, false), nullptr);
        EXPECT_EQ(errno, EINVAL);
        delete fd;
        delete fi;
    }

    // 3. Snapshot pre-probe rejects sparse-as-index, misaligned index, huge
    //    sparse-truncated 2 GiB index (no OOM), and non-empty Append upper.data
    //    paired with an empty 4 KiB index.
    create_file_rw(d1.c_str(), huge_idx.c_str(), false);
    ASSERT_EQ(::truncate(huge_idx.c_str(), (2LL << 30) + 4096), 0);

    write_file(image_config_path, R"delimiter({
    "lowers": [{ "file": "/opt/overlaybd/baselayers/ext4_64" }],
    "upper": {
        "index": "/tmp/overlaybd/craft_i0.lsmt",
        "data": "/tmp/overlaybd/craft_d0.lsmt"
    }
})delimiter");
    ImageFile *imgfile = imgservice->create_image_file(image_config_path.c_str(), "craft-idx");
    ASSERT_NE(imgfile, nullptr);

    for (const std::string &cand_idx : {sp_data, bad_idx, huge_idx}) {
        std::string req = R"delimiter({
    "lowers": [
        { "file": "/opt/overlaybd/baselayers/ext4_64" },
        { "file": "/tmp/overlaybd/craft_d0.lsmt" }
    ],
    "upper": {
        "index": ")delimiter" + cand_idx + R"delimiter(",
        "data": "/tmp/overlaybd/craft_d1.lsmt"
    }
})delimiter";
        errno = 0;
        EXPECT_EQ(imgfile->create_snapshot_from_bytes(req), -1);
        EXPECT_EQ(errno, EINVAL);
    }

    // Non-empty Append upper.data (4096 + 4096 bytes) paired with empty 4 KiB i1.
    append_bytes(d1, 4096);
    off_t orig_d1_size = file_size(d1);
    std::string nonempty_data_req = R"delimiter({
    "lowers": [
        { "file": "/opt/overlaybd/baselayers/ext4_64" },
        { "file": "/tmp/overlaybd/craft_d0.lsmt" }
    ],
    "upper": {
        "index": "/tmp/overlaybd/craft_i1.lsmt",
        "data": "/tmp/overlaybd/craft_d1.lsmt"
    }
})delimiter";
    errno = 0;
    EXPECT_EQ(imgfile->create_snapshot_from_bytes(nonempty_data_req), -1);
    EXPECT_EQ(errno, EINVAL);
    EXPECT_EQ(file_size(d1), orig_d1_size);

    delete imgfile;
    for (const auto &p : {d0, i0, d1, i1, sp_data, sp_idx, bad_idx, huge_idx})
        ::unlink(p.c_str());
}

TEST_F(CreateSnapshotTest, reject_embedded_nul_and_malformed_move_targets) {
    const std::string d0 = "/tmp/overlaybd/nul_d0.lsmt";
    const std::string i0 = "/tmp/overlaybd/nul_i0.lsmt";
    const std::string d1 = "/tmp/overlaybd/nul_d1.lsmt";
    const std::string i1 = "/tmp/overlaybd/nul_i1.lsmt";
    const std::string ts_dir = "/tmp/overlaybd/ts_slash_dir";
    const std::string dd_dir = "/tmp/overlaybd/ts_dotdot_nonexistent";
    const std::string existing = "/tmp/overlaybd/ts_existing.lsmt";
    system(("rm -rf " + ts_dir + " " + dd_dir).c_str());
    for (const auto &p : {d0, i0, d1, i1, existing})
        ::unlink(p.c_str());

    create_file_rw(d0.c_str(), i0.c_str(), false);
    write_file(existing, "occupied");
    write_file(image_config_path, R"delimiter({
    "lowers": [{ "file": "/opt/overlaybd/baselayers/ext4_64" }],
    "upper": {
        "index": "/tmp/overlaybd/nul_i0.lsmt",
        "data": "/tmp/overlaybd/nul_d0.lsmt"
    }
})delimiter");
    ImageFile *imgfile = imgservice->create_image_file(image_config_path.c_str(), "nul-mv");
    ASSERT_NE(imgfile, nullptr);
    off_t orig_d0_size = file_size(d0);

    // 1. Embedded \u0000 trying to bypass .snapshot.undo reservation must fail
    //    with EINVAL and never create .snapshot.undo.
    std::string nul_req = R"delimiter({
    "lowers": [
        { "file": "/opt/overlaybd/baselayers/ext4_64" },
        { "file": "/tmp/overlaybd/nul_d0.lsmt" }
    ],
    "upper": {
        "index": "/tmp/overlaybd/nul_i1.lsmt",
        "data": ")delimiter" + image_config_path + R"delimiter(.snapshot.undo\u0000x",
        "createIfMissing": true
    }
})delimiter";
    errno = 0;
    EXPECT_EQ(imgfile->create_snapshot_from_bytes(nul_req), -1);
    EXPECT_EQ(errno, EINVAL);
    EXPECT_NE(::access((image_config_path + ".snapshot.undo").c_str(), F_OK), 0);

    // 2. Trailing slash in move_to must fail with EINVAL without creating dirs
    //    or sealing d0.
    std::string slash_req = R"delimiter({
    "lowers": [
        { "file": "/opt/overlaybd/baselayers/ext4_64" },
        { "file": "/tmp/overlaybd/ts_slash_dir/sealed.lsmt/" }
    ],
    "upper": {
        "index": "/tmp/overlaybd/nul_i1.lsmt",
        "data": "/tmp/overlaybd/nul_d1.lsmt",
        "createIfMissing": true
    }
})delimiter";
    errno = 0;
    EXPECT_EQ(imgfile->create_snapshot_from_bytes(slash_req), -1);
    EXPECT_EQ(errno, EINVAL);
    EXPECT_NE(::access(ts_dir.c_str(), F_OK), 0);
    EXPECT_EQ(file_size(d0), orig_d0_size);

    // 3. move_to traversing non-existent dir + ".." onto an existing file must
    //    fail early with EEXIST without creating dd_dir or sealing d0.
    std::string dotdot_req = R"delimiter({
    "lowers": [
        { "file": "/opt/overlaybd/baselayers/ext4_64" },
        { "file": "/tmp/overlaybd/ts_dotdot_nonexistent/../ts_existing.lsmt" }
    ],
    "upper": {
        "index": "/tmp/overlaybd/nul_i1.lsmt",
        "data": "/tmp/overlaybd/nul_d1.lsmt",
        "createIfMissing": true
    }
})delimiter";
    errno = 0;
    EXPECT_EQ(imgfile->create_snapshot_from_bytes(dotdot_req), -1);
    EXPECT_EQ(errno, EEXIST);
    EXPECT_NE(::access(dd_dir.c_str(), F_OK), 0);
    EXPECT_EQ(file_size(d0), orig_d0_size);

    // 4. move_to traversing non-existent dir + ".." onto an ABSENT target must
    //    fail with EINVAL without creating ghost dir or sealing d0.
    const std::string ghost_dir = "/tmp/overlaybd/ts_ghost_dir";
    system(("rm -rf " + ghost_dir).c_str());
    std::string ghost_dd_req = R"delimiter({
    "lowers": [
        { "file": "/opt/overlaybd/baselayers/ext4_64" },
        { "file": "/tmp/overlaybd/ts_ghost_dir/../ts_absent_target.lsmt" }
    ],
    "upper": {
        "index": "/tmp/overlaybd/nul_i1.lsmt",
        "data": "/tmp/overlaybd/nul_d1.lsmt",
        "createIfMissing": true
    }
})delimiter";
    errno = 0;
    EXPECT_EQ(imgfile->create_snapshot_from_bytes(ghost_dd_req), -1);
    EXPECT_EQ(errno, EINVAL);
    EXPECT_NE(::access(ghost_dir.c_str(), F_OK), 0);
    EXPECT_EQ(file_size(d0), orig_d0_size);

    // 5. move_to with basename "." must fail with EINVAL before sealing d0.
    std::string dot_base_req = R"delimiter({
    "lowers": [
        { "file": "/opt/overlaybd/baselayers/ext4_64" },
        { "file": "/tmp/overlaybd/ts_ghost_dir/." }
    ],
    "upper": {
        "index": "/tmp/overlaybd/nul_i1.lsmt",
        "data": "/tmp/overlaybd/nul_d1.lsmt",
        "createIfMissing": true
    }
})delimiter";
    errno = 0;
    EXPECT_EQ(imgfile->create_snapshot_from_bytes(dot_base_req), -1);
    EXPECT_EQ(errno, EINVAL);
    EXPECT_NE(::access(ghost_dir.c_str(), F_OK), 0);
    EXPECT_EQ(file_size(d0), orig_d0_size);

    // 6. move_to through a dangling symlink parent must fail up front with ENOTDIR.
    const std::string dang_sym = "/tmp/overlaybd/ts_dangling_sym";
    ::unlink(dang_sym.c_str());
    ASSERT_EQ(::symlink("/tmp/overlaybd/ts_never_created", dang_sym.c_str()), 0);
    std::string dang_req = R"delimiter({
    "lowers": [
        { "file": "/opt/overlaybd/baselayers/ext4_64" },
        { "file": "/tmp/overlaybd/ts_dangling_sym/sealed.lsmt" }
    ],
    "upper": {
        "index": "/tmp/overlaybd/nul_i1.lsmt",
        "data": "/tmp/overlaybd/nul_d1.lsmt",
        "createIfMissing": true
    }
})delimiter";
    bool dang_hook_called = false;
    errno = 0;
    EXPECT_EQ(imgfile->create_snapshot_from_bytes(
                  dang_req,
                  [&](const ImageFile::SnapshotCommitInfo &) -> int {
                      dang_hook_called = true;
                      return 0;
                  }),
              -1);
    EXPECT_EQ(errno, ENOTDIR);
    EXPECT_FALSE(dang_hook_called);
    EXPECT_EQ(file_size(d0), orig_d0_size);
    ::unlink(dang_sym.c_str());

    // 7. Raw NUL + trailing bytes after valid JSON must be rejected with EINVAL.
    std::string raw_nul_req = R"delimiter({
    "lowers": [
        { "file": "/opt/overlaybd/baselayers/ext4_64" },
        { "file": "/tmp/overlaybd/nul_d0.lsmt" }
    ],
    "upper": {
        "index": "/tmp/overlaybd/nul_i1.lsmt",
        "data": "/tmp/overlaybd/nul_d1.lsmt",
        "createIfMissing": true
    }
})delimiter";
    raw_nul_req.push_back('\0');
    raw_nul_req += "trailing-garbage";
    errno = 0;
    EXPECT_EQ(imgfile->create_snapshot_from_bytes(raw_nul_req), -1);
    EXPECT_EQ(errno, EINVAL);

    delete imgfile;

    // 8. Pre-existing non-empty UNSEALED sparse upper must be rejected with
    //    EINVAL BEFORE before_commit runs (no dirs created, no commit phase).
    const std::string sp_d0 = "/tmp/overlaybd/nesp_d0.lsmt";
    const std::string sp_i0 = "/tmp/overlaybd/nesp_i0.lsmt";
    const std::string sp_d1 = "/tmp/overlaybd/nesp_d1.lsmt";
    const std::string sp_i1 = "/tmp/overlaybd/nesp_i1.lsmt";
    for (const auto &p : {sp_d0, sp_i0, sp_d1, sp_i1})
        ::unlink(p.c_str());
    create_file_rw(sp_d0.c_str(), sp_i0.c_str(), true);
    {
        auto fdata = photon::fs::open_localfile_adaptor(
            sp_d1.c_str(), O_RDWR | O_CREAT | O_TRUNC, S_IRWXU);
        auto findex = photon::fs::open_localfile_adaptor(
            sp_i1.c_str(), O_RDWR | O_CREAT | O_TRUNC, S_IRWXU);
        LSMT::LayerInfo args(fdata, findex);
        args.rw_type = LSMT::RWType::Sparse;
        args.virtual_size = 64 << 20;
        auto *rw = LSMT::create_file_rw(args, true);
        ASSERT_NE(rw, nullptr);
        ALIGNED_MEM4K(buf, 4096);
        memset(buf, 0x77, 4096);
        ASSERT_EQ(PWRITEV_SINGLE(rw, buf, 4096, 0), 4096);
        delete rw;
    }
    write_file(image_config_path, R"delimiter({
    "lowers": [{ "file": "/opt/overlaybd/baselayers/ext4_64" }],
    "upper": {
        "index": "/tmp/overlaybd/nesp_i0.lsmt",
        "data": "/tmp/overlaybd/nesp_d0.lsmt"
    }
})delimiter");
    ImageFile *sp_img = imgservice->create_image_file(image_config_path.c_str(), "nesp");
    ASSERT_NE(sp_img, nullptr);
    std::string sp_ne_req = R"delimiter({
    "lowers": [
        { "file": "/opt/overlaybd/baselayers/ext4_64" },
        { "file": "/tmp/overlaybd/nesp_d0.lsmt" }
    ],
    "upper": {
        "index": "/tmp/overlaybd/nesp_i1.lsmt",
        "data": "/tmp/overlaybd/nesp_d1.lsmt"
    }
})delimiter";
    bool sp_hook_called = false;
    errno = 0;
    EXPECT_EQ(sp_img->create_snapshot_from_bytes(
                  sp_ne_req,
                  [&](const ImageFile::SnapshotCommitInfo &) -> int {
                      sp_hook_called = true;
                      return 0;
                  }),
              -1);
    EXPECT_EQ(errno, EINVAL);
    EXPECT_FALSE(sp_hook_called);
    delete sp_img;

    system(("rm -rf " + ts_dir + " " + dd_dir + " " + ghost_dir).c_str());
    for (const auto &p : {d0, i0, d1, i1, existing, sp_d0, sp_i0, sp_d1, sp_i1})
        ::unlink(p.c_str());
}

TEST_F(CreateSnapshotTest, seal_short_write_and_config_hardening) {
    // 1. Short trailer pwrite in close_seal() must fail with EIO instead of
    //    succeeding with a truncated trailer, and the layer must still reopen.
    const std::string sd = "/tmp/overlaybd/short_seal_d0.lsmt";
    const std::string si = "/tmp/overlaybd/short_seal_i0.lsmt";
    for (const auto &p : {sd, si})
        ::unlink(p.c_str());
    create_file_rw(sd.c_str(), si.c_str(), false);

    ALIGNED_MEM4K(wbuf, 4096);
    memset(wbuf, 0x5a, 4096);
    {
        auto fdata = photon::fs::open_localfile_adaptor(sd.c_str(), O_RDWR, 0644);
        auto findex = photon::fs::open_localfile_adaptor(si.c_str(), O_RDWR, 0644);
        ASSERT_NE(fdata, nullptr);
        ASSERT_NE(findex, nullptr);
        auto *rw = LSMT::open_file_rw(fdata, findex, true);
        ASSERT_NE(rw, nullptr);
        ASSERT_EQ(PWRITEV_SINGLE(rw, wbuf, 4096, 0), 4096);
        delete rw;
    }

    class ShortTrailerFile : public photon::fs::ForwardFile_Ownership {
    public:
        bool inject_short = true;
        bool triggered = false;
        explicit ShortTrailerFile(photon::fs::IFile *f)
            : photon::fs::ForwardFile_Ownership(f, true) {}
        ssize_t pwrite(const void *buf, size_t count, off_t offset) override {
            // close_seal() writes index first, then a 4096-byte trailer at
            // offset > 4096; return a positive short write with errno == 0.
            if (inject_short && count == 4096 && offset > 4096) {
                triggered = true;
                errno = 0;
                return 2048;
            }
            return m_file->pwrite(buf, count, offset);
        }
    };
    {
        auto raw_data = photon::fs::open_localfile_adaptor(sd.c_str(), O_RDWR, 0644);
        auto raw_idx = photon::fs::open_localfile_adaptor(si.c_str(), O_RDWR, 0644);
        ASSERT_NE(raw_data, nullptr);
        ASSERT_NE(raw_idx, nullptr);
        auto *wrapped = new ShortTrailerFile(raw_data);
        auto *rw = LSMT::open_file_rw(wrapped, raw_idx, true);
        ASSERT_NE(rw, nullptr);
        errno = 0;
        EXPECT_EQ(rw->close_seal(), -1);
        EXPECT_EQ(errno, EIO);
        EXPECT_TRUE(wrapped->triggered);
        delete rw;
    }
    // Reopen unsealed layer cleanly and verify original data is intact.
    {
        auto fdata = photon::fs::open_localfile_adaptor(sd.c_str(), O_RDWR, 0644);
        auto findex = photon::fs::open_localfile_adaptor(si.c_str(), O_RDWR, 0644);
        ASSERT_NE(fdata, nullptr);
        ASSERT_NE(findex, nullptr);
        auto *rw = LSMT::open_file_rw(fdata, findex, true);
        ASSERT_NE(rw, nullptr);
        ALIGNED_MEM4K(rbuf, 4096);
        memset(rbuf, 0, 4096);
        ASSERT_EQ(rw->pread(rbuf, 4096, 0), 4096);
        EXPECT_EQ(memcmp(rbuf, wbuf, 4096), 0);
        delete rw;
    }

    // 2. Empty-layers configs must fail with EINVAL (never SIGSEGV on null m_file).
    for (const char *empty_cfg : {
             R"({})",
             R"({"lowers":[]})",
             R"({"lowers":[{"file":"/opt/overlaybd/baselayers/ext4_64"}],"accelerationLayer":true})",
             R"({"upper":{"data":"/tmp/overlaybd/short_seal_d0.lsmt"}})"}) {
        errno = 0;
        EXPECT_EQ(imgservice->create_image_file_from_bytes(image_config_path.c_str(),
                                                           empty_cfg, "empty_cfg_test"),
                  nullptr);
        EXPECT_EQ(errno, EINVAL);
    }

    // 3. create_image_file_from_bytes() must open exact in-memory bytes even if
    //    the on-disk path contains different/broken content (no TOCTOU re-read).
    write_file(image_config_path, "not valid json on disk");
    std::string valid_ro_bytes =
        R"({"lowers":[{"file":"/opt/overlaybd/baselayers/ext4_64"}]})";
    ImageFile *mem_img = imgservice->create_image_file_from_bytes(
        image_config_path.c_str(), valid_ro_bytes, "mem_bytes_ok");
    ASSERT_NE(mem_img, nullptr);
    delete mem_img;

    // 4. Snapshot resultFile aliasing layers, move_to, config, or journals must
    //    be rejected with EINVAL (including inherited resultFile colliding with
    //    the new upper layer), and overlong move_to components must fail with
    //    ENAMETOOLONG before before_commit.
    const std::string d1 = "/tmp/overlaybd/short_seal_d1.lsmt";
    const std::string i1 = "/tmp/overlaybd/short_seal_i1.lsmt";
    const std::string move_dst = "/tmp/overlaybd/short_seal_moved.lsmt";
    for (const auto &p : {d1, i1, move_dst})
        ::unlink(p.c_str());

    write_file(image_config_path, R"({
    "lowers": [{ "file": "/opt/overlaybd/baselayers/ext4_64" }],
    "upper": {
        "index": "/tmp/overlaybd/short_seal_i0.lsmt",
        "data": "/tmp/overlaybd/short_seal_d0.lsmt"
    }
})");
    ImageFile *img = imgservice->create_image_file(image_config_path.c_str(), "rf_alias");
    ASSERT_NE(img, nullptr);

    for (const std::string &bad_rf : {
             d1, i1, sd, si, move_dst,
             std::string("/opt/overlaybd/baselayers/ext4_64"),
             image_config_path, image_config_path + ".snapshot",
             image_config_path + ".snapshot.undo"}) {
        std::string req = std::string(R"({
    "lowers": [
        { "file": "/opt/overlaybd/baselayers/ext4_64" },
        { "file": "/tmp/overlaybd/short_seal_moved.lsmt" }
    ],
    "resultFile": ")") + bad_rf + R"(",
    "upper": {
        "index": "/tmp/overlaybd/short_seal_i1.lsmt",
        "data": "/tmp/overlaybd/short_seal_d1.lsmt",
        "createIfMissing": true
    }
})";
        bool hook_called = false;
        errno = 0;
        EXPECT_EQ(img->create_snapshot_from_bytes(
                      req,
                      [&](const ImageFile::SnapshotCommitInfo &) -> int {
                          hook_called = true;
                          return 0;
                      }),
                  -1)
            << "bad resultFile=" << bad_rf;
        EXPECT_EQ(errno, EINVAL) << "bad resultFile=" << bad_rf;
        EXPECT_FALSE(hook_called);
    }

    // Overlong move_to path component (> NAME_MAX) must fail with ENAMETOOLONG.
    std::string long_comp(NAME_MAX + 5, 'x');
    std::string long_req = std::string(R"({
    "lowers": [
        { "file": "/opt/overlaybd/baselayers/ext4_64" },
        { "file": "/tmp/overlaybd/enametoolong_dir/)") + long_comp + R"(/sealed.lsmt" }
    ],
    "upper": {
        "index": "/tmp/overlaybd/short_seal_i1.lsmt",
        "data": "/tmp/overlaybd/short_seal_d1.lsmt",
        "createIfMissing": true
    }
})";
    bool long_hook = false;
    errno = 0;
    EXPECT_EQ(img->create_snapshot_from_bytes(
                  long_req,
                  [&](const ImageFile::SnapshotCommitInfo &) -> int {
                      long_hook = true;
                      return 0;
                  }),
              -1);
    EXPECT_EQ(errno, ENAMETOOLONG);
    EXPECT_FALSE(long_hook);
    EXPECT_NE(::access("/tmp/overlaybd/enametoolong_dir", F_OK), 0);
    delete img;

    // 5. Inherited resultFile colliding with new upper must be rejected with EINVAL.
    write_file(image_config_path, R"({
    "lowers": [{ "file": "/opt/overlaybd/baselayers/ext4_64" }],
    "resultFile": "/tmp/overlaybd/short_seal_d1.lsmt",
    "upper": {
        "index": "/tmp/overlaybd/short_seal_i0.lsmt",
        "data": "/tmp/overlaybd/short_seal_d0.lsmt"
    }
})");
    img = imgservice->create_image_file(image_config_path.c_str(), "rf_inherit");
    ASSERT_NE(img, nullptr);
    ::unlink(d1.c_str()); // remove status file written during open
    std::string inherit_req = R"({
    "lowers": [
        { "file": "/opt/overlaybd/baselayers/ext4_64" },
        { "file": "/tmp/overlaybd/short_seal_d0.lsmt" }
    ],
    "upper": {
        "index": "/tmp/overlaybd/short_seal_i1.lsmt",
        "data": "/tmp/overlaybd/short_seal_d1.lsmt",
        "createIfMissing": true
    }
})";
    errno = 0;
    EXPECT_EQ(img->create_snapshot_from_bytes(inherit_req), -1);
    EXPECT_EQ(errno, EINVAL);
    EXPECT_NE(::access(d1.c_str(), F_OK), 0);
    delete img;

    // 6. Merged snapshot config exceeding MAX_CONFIG_BYTES (8 MiB) after
    //    inheriting top-level attributes must fail with EINVAL before creating
    //    upper files or writing journals.
    std::string big_trace = "/tmp/overlaybd/nonexistent_trace_" + std::string(5UL << 20, 'a');
    std::string big_active_cfg = std::string(R"({
    "lowers": [{ "file": "/opt/overlaybd/baselayers/ext4_64" }],
    "recordTracePath": ")") + big_trace + R"(",
    "upper": {
        "index": "/tmp/overlaybd/short_seal_i0.lsmt",
        "data": "/tmp/overlaybd/short_seal_d0.lsmt"
    }
})";
    write_file(image_config_path, big_active_cfg);
    img = imgservice->create_image_file(image_config_path.c_str(), "big_merge");
    ASSERT_NE(img, nullptr);
    std::string big_req = std::string(R"({
    "lowers": [
        { "file": "/opt/overlaybd/baselayers/ext4_64" },
        { "file": "/tmp/overlaybd/short_seal_d0.lsmt" }
    ],
    "resultFile": "/tmp/overlaybd/nonexistent_res_)") + std::string(4UL << 20, 'b') + R"(",
    "upper": {
        "index": "/tmp/overlaybd/short_seal_i1.lsmt",
        "data": "/tmp/overlaybd/short_seal_d1.lsmt",
        "createIfMissing": true
    }
})";
    ASSERT_LT(big_req.size(), (8UL << 20));
    errno = 0;
    EXPECT_EQ(img->create_snapshot_from_bytes(big_req), -1);
    EXPECT_EQ(errno, EINVAL);
    EXPECT_NE(::access(d1.c_str(), F_OK), 0);
    EXPECT_NE(::access((image_config_path + ".snapshot").c_str(), F_OK), 0);
    delete img;

    for (const auto &p : {sd, si, d1, i1, move_dst})
        ::unlink(p.c_str());
}

TEST_F(CreateSnapshotTest, open_upper_lock_before_probe_and_move_identity) {
    const std::string d0 = "/tmp/overlaybd/mvid_d0.lsmt";
    const std::string i0 = "/tmp/overlaybd/mvid_i0.lsmt";
    const std::string sp_sealed = "/tmp/overlaybd/mvid_sp_sealed.lsmt";
    const std::string sp_idx = "/tmp/overlaybd/mvid_sp_idx.lsmt";
    const std::string move_dst = "/tmp/overlaybd/mvid_moved.lsmt";
    const std::string d1 = "/tmp/overlaybd/mvid_d1.lsmt";
    const std::string i1 = "/tmp/overlaybd/mvid_i1.lsmt";
    for (const auto &p : {d0, i0, sp_sealed, sp_idx, move_dst, d1, i1,
                          image_config_path + ".snapshot",
                          image_config_path + ".snapshot.undo"})
        ::unlink(p.c_str());

    // 1. before_open_upper runs on the exact opened fds BEFORE probing or
    //    LSMT::open_file_rw(), so a conflicted sealed sparse candidate is
    //    rejected with EBUSY without truncating its sealed trailer.
    create_file_rw(sp_sealed.c_str(), sp_idx.c_str(), true);
    {
        auto fd = photon::fs::open_localfile_adaptor(sp_sealed.c_str(), O_RDWR, 0644);
        auto fi = photon::fs::open_localfile_adaptor(sp_idx.c_str(), O_RDWR, 0644);
        ASSERT_NE(fd, nullptr);
        ASSERT_NE(fi, nullptr);
        auto *rw = LSMT::open_file_rw(fd, fi, true);
        ASSERT_NE(rw, nullptr);
        ALIGNED_MEM4K(buf, 4096);
        memset(buf, 0x33, 4096);
        ASSERT_EQ(PWRITEV_SINGLE(rw, buf, 4096, 0), 4096);
        ASSERT_EQ(rw->close_seal(), 0);
        delete rw;
    }
    struct stat sealed_before = {};
    ASSERT_EQ(::stat(sp_sealed.c_str(), &sealed_before), 0);
    ASSERT_GT(sealed_before.st_size, (64LL << 20) + 4096);

    create_file_rw(d0.c_str(), i0.c_str(), true);
    write_file(image_config_path, R"({
    "lowers": [{ "file": "/opt/overlaybd/baselayers/ext4_64" }],
    "upper": {
        "index": "/tmp/overlaybd/mvid_i0.lsmt",
        "data": "/tmp/overlaybd/mvid_d0.lsmt"
    }
})");
    ImageFile *img = imgservice->create_image_file(image_config_path.c_str(), "mvid1");
    ASSERT_NE(img, nullptr);

    std::string conflict_req = R"({
    "lowers": [
        { "file": "/opt/overlaybd/baselayers/ext4_64" },
        { "file": "/tmp/overlaybd/mvid_d0.lsmt" }
    ],
    "upper": {
        "index": "/tmp/overlaybd/mvid_sp_idx.lsmt",
        "data": "/tmp/overlaybd/mvid_sp_sealed.lsmt"
    }
})";
    bool open_hook_saw_inode = false;
    bool commit_hook_called = false;
    errno = 0;
    EXPECT_EQ(img->create_snapshot_from_bytes(
                  conflict_req,
                  [&](const ImageFile::SnapshotCommitInfo &) -> int {
                      commit_hook_called = true;
                      return 0;
                  },
                  nullptr,
                  [&](const struct stat &dst, const struct stat &) -> int {
                      open_hook_saw_inode = (dst.st_dev == sealed_before.st_dev &&
                                             dst.st_ino == sealed_before.st_ino);
                      errno = EBUSY;
                      return -1;
                  }),
              -1);
    EXPECT_EQ(errno, EBUSY);
    EXPECT_TRUE(open_hook_saw_inode);
    EXPECT_FALSE(commit_hook_called);
    struct stat sealed_after = {};
    ASSERT_EQ(::stat(sp_sealed.c_str(), &sealed_after), 0);
    EXPECT_EQ(sealed_after.st_size, sealed_before.st_size);
    delete img;

    // 2. Normal create_image_file_from_bytes() rejects resultFile colliding
    //    with its own layer (even when other fields are invalid) without O_TRUNC.
    {
        struct stat d0_st_before = {};
        ASSERT_EQ(::stat(d0.c_str(), &d0_st_before), 0);
        for (const char *bad_open_cfg : {
                 R"({"lowers":[{"file":"/opt/overlaybd/baselayers/ext4_64"}],"resultFile":"/tmp/overlaybd/mvid_d0.lsmt","upper":{"data":"/tmp/overlaybd/mvid_d0.lsmt","index":"/tmp/overlaybd/mvid_i0.lsmt"}})",
                 R"({"lowers":[{"file":"/opt/overlaybd/baselayers/ext4_64"}],"block4k":"bad","resultFile":"/tmp/overlaybd/mvid_d0.lsmt","upper":{"data":"/tmp/overlaybd/mvid_d0.lsmt","index":"/tmp/overlaybd/mvid_i0.lsmt"}})"}) {
            errno = 0;
            EXPECT_EQ(imgservice->create_image_file_from_bytes(
                          image_config_path.c_str(), bad_open_cfg, "rf_open_guard"),
                      nullptr);
            EXPECT_EQ(errno, EINVAL);
            struct stat d0_st_after = {};
            ASSERT_EQ(::stat(d0.c_str(), &d0_st_after), 0);
            EXPECT_EQ(d0_st_after.st_size, d0_st_before.st_size);
        }
    }

    // 3. Move recovery with 3-line <data>\n<move_to>\n<dev>:<ino>\n refuses
    //    ambiguous states (both paths present, or wrong inode at data_path)
    //    and preserves journals until the real sealed inode is recovered.
    struct stat real_st = {};
    ASSERT_EQ(::stat(d0.c_str(), &real_st), 0);
    ASSERT_EQ(::rename(d0.c_str(), move_dst.c_str()), 0);
    std::string pending_j = image_config_path + ".snapshot";
    std::string undo_j = image_config_path + ".snapshot.undo";
    write_file(pending_j, R"({"lowers":[{"file":"/opt/overlaybd/baselayers/ext4_64"},{"file":"/tmp/overlaybd/mvid_moved.lsmt"}],"upper":{"data":"/tmp/overlaybd/mvid_d1.lsmt","index":"/tmp/overlaybd/mvid_i1.lsmt"}})");
    write_file(undo_j, d0 + "\n" + move_dst + "\n" +
                           std::to_string(static_cast<uint64_t>(real_st.st_dev)) + ":" +
                           std::to_string(static_cast<uint64_t>(real_st.st_ino)) + "\n");

    // 3a. Foreign file at d0 while move_dst also exists -> refused, journals kept.
    write_file(d0, "foreign occupant");
    EXPECT_EQ(imgservice->create_image_file(image_config_path.c_str(), "mvid_both"), nullptr);
    EXPECT_EQ(::access(pending_j.c_str(), F_OK), 0);
    EXPECT_EQ(::access(undo_j.c_str(), F_OK), 0);
    EXPECT_EQ(::access(move_dst.c_str(), F_OK), 0);

    // 3b. Foreign file at d0 and move_dst temporarily hidden -> wrong inode refused, journals kept.
    const std::string hidden = "/tmp/overlaybd/mvid_hidden.lsmt";
    ::unlink(hidden.c_str());
    ASSERT_EQ(::rename(move_dst.c_str(), hidden.c_str()), 0);
    EXPECT_EQ(imgservice->create_image_file(image_config_path.c_str(), "mvid_wrong_ino"), nullptr);
    EXPECT_EQ(::access(pending_j.c_str(), F_OK), 0);
    EXPECT_EQ(::access(undo_j.c_str(), F_OK), 0);

    // 3c. Remove foreign d0 and restore move_dst -> recovery moves real inode back cleanly.
    ASSERT_EQ(::unlink(d0.c_str()), 0);
    ASSERT_EQ(::rename(hidden.c_str(), move_dst.c_str()), 0);
    ImageFile *recovered = imgservice->create_image_file(image_config_path.c_str(), "mvid_ok");
    ASSERT_NE(recovered, nullptr);
    EXPECT_NE(::access(pending_j.c_str(), F_OK), 0);
    EXPECT_NE(::access(undo_j.c_str(), F_OK), 0);
    EXPECT_NE(::access(move_dst.c_str(), F_OK), 0);
    struct stat rec_st = {};
    ASSERT_EQ(::stat(d0.c_str(), &rec_st), 0);
    EXPECT_EQ(rec_st.st_ino, real_st.st_ino);
    delete recovered;

    // 4. Upper-only writable image rejects live snapshot cleanly with EINVAL.
    write_file(image_config_path, R"({
    "upper": {
        "index": "/tmp/overlaybd/mvid_i0.lsmt",
        "data": "/tmp/overlaybd/mvid_d0.lsmt"
    }
})");
    ImageFile *upper_only = imgservice->create_image_file(image_config_path.c_str(), "mvid_uo");
    ASSERT_NE(upper_only, nullptr);
    errno = 0;
    EXPECT_EQ(upper_only->create_snapshot_from_bytes(conflict_req), -1);
    EXPECT_EQ(errno, EINVAL);
    delete upper_only;

    // 5. MAX_SEAL_RO_INDEX_SIZE (999,936) boundary: 999,937 fails close_seal()
    //    with EFBIG; 999,936 seals, commits (--commit_sealed path), and reopens.
    const std::string lim_d = "/tmp/overlaybd/mvid_lim_d.lsmt";
    const std::string lim_i = "/tmp/overlaybd/mvid_lim_i.lsmt";
    const std::string lim_c = "/tmp/overlaybd/mvid_lim_commit.lsmt";
    for (const auto &p : {lim_d, lim_i, lim_c})
        ::unlink(p.c_str());
    {
        auto fd = photon::fs::open_localfile_adaptor(
            lim_d.c_str(), O_RDWR | O_CREAT | O_TRUNC, 0644);
        auto fi = photon::fs::open_localfile_adaptor(
            lim_i.c_str(), O_RDWR | O_CREAT | O_TRUNC, 0644);
        ASSERT_NE(fd, nullptr);
        ASSERT_NE(fi, nullptr);
        LSMT::LayerInfo args(fd, fi);
        args.rw_type = LSMT::RWType::Append;
        args.virtual_size = 1ULL << 30; // 1 GiB (2,097,152 512B sectors)
        auto *rw = LSMT::create_file_rw(args, true);
        ASSERT_NE(rw, nullptr);
        ALIGNED_MEM4K(one_blk, 4096);
        memset(one_blk, 0x42, 4096);
        // Write 8 MiB (16,384 sectors > SegmentMapping::MAX_LENGTH = 16,383) so
        // entry[0] can carry an exact MAX_LENGTH non-zero mapping.
        for (size_t off = 0; off < (8ULL << 20); off += 4096) {
            ASSERT_EQ(PWRITEV_SINGLE(rw, one_blk, 4096, static_cast<off_t>(off)), 4096);
        }
        delete rw;
    }
    const size_t max_seal = 999936; // (1,000,000 / 256) * 256
    {
        // Build 999,937 non-contiguous mappings where entry[0] has exact
        // SegmentMapping::MAX_LENGTH (16,383 sectors) and the rest are 1-sector
        // mappings spaced by 2 sectors (all within 1 GiB = 2,097,152 sectors).
        std::vector<LSMT::SegmentMapping> entries(max_seal + 1);
        entries[0].offset = 0;
        entries[0].length = LSMT::SegmentMapping::MAX_LENGTH;
        entries[0].moffset = 8;
        entries[0].tag = 0;
        entries[0].zeroed = 0;
        for (size_t k = 1; k < entries.size(); ++k) {
            entries[k].offset = 16384 + (k - 1) * 2;
            entries[k].length = 1;
            entries[k].moffset = 8;
            entries[k].tag = 0;
            entries[k].zeroed = 0;
        }
        int ifd = ::open(lim_i.c_str(), O_RDWR);
        ASSERT_GE(ifd, 0);
        ASSERT_EQ(::ftruncate(ifd, 4096), 0);
        const char *ptr = reinterpret_cast<const char *>(entries.data());
        size_t total = entries.size() * sizeof(LSMT::SegmentMapping);
        for (size_t off = 0; off < total;) {
            ssize_t w = ::pwrite(ifd, ptr + off, total - off, 4096 + off);
            ASSERT_GT(w, 0);
            off += static_cast<size_t>(w);
        }
        ::close(ifd);
    }
    // 999,937 mappings -> close_seal() must fail with EFBIG.
    {
        auto fd = photon::fs::open_localfile_adaptor(lim_d.c_str(), O_RDWR, 0644);
        auto fi = photon::fs::open_localfile_adaptor(lim_i.c_str(), O_RDWR, 0644);
        ASSERT_NE(fd, nullptr);
        ASSERT_NE(fi, nullptr);
        auto *rw = LSMT::open_file_rw(fd, fi, true);
        ASSERT_NE(rw, nullptr);
        errno = 0;
        EXPECT_EQ(rw->close_seal(), -1);
        EXPECT_EQ(errno, EFBIG);
        delete rw;
    }
    // Truncate by 1 entry to exactly 999,936 -> close_seal() + open_file_ro() +
    // commit() + reopen must all succeed cleanly.
    ASSERT_EQ(::truncate(lim_i.c_str(),
                         4096 + static_cast<off_t>(max_seal * sizeof(LSMT::SegmentMapping))),
              0);
    {
        auto fd = photon::fs::open_localfile_adaptor(lim_d.c_str(), O_RDWR, 0644);
        auto fi = photon::fs::open_localfile_adaptor(lim_i.c_str(), O_RDWR, 0644);
        ASSERT_NE(fd, nullptr);
        ASSERT_NE(fi, nullptr);
        auto *rw = LSMT::open_file_rw(fd, fi, true);
        ASSERT_NE(rw, nullptr);
        ASSERT_EQ(rw->close_seal(), 0);
        delete rw;
    }
    {
        auto sfd = photon::fs::open_localfile_adaptor(lim_d.c_str(), O_RDONLY, 0644);
        ASSERT_NE(sfd, nullptr);
        auto *ro = (LSMT::IFileRW *)LSMT::open_file_ro(sfd, true);
        ASSERT_NE(ro, nullptr);
        auto cfd = photon::fs::open_localfile_adaptor(
            lim_c.c_str(), O_RDWR | O_CREAT | O_TRUNC, 0644);
        ASSERT_NE(cfd, nullptr);
        LSMT::CommitArgs cargs(cfd);
        ASSERT_EQ(ro->commit(cargs), 0);
        delete cfd;
        delete ro;
    }
    {
        auto cfd = photon::fs::open_localfile_adaptor(lim_c.c_str(), O_RDONLY, 0644);
        ASSERT_NE(cfd, nullptr);
        auto *reopened = LSMT::open_file_ro(cfd, true);
        ASSERT_NE(reopened, nullptr);
        ALIGNED_MEM4K(chk, 4096);
        memset(chk, 0, 4096);
        ASSERT_EQ(reopened->pread(chk, 512, 0), 512);
        EXPECT_EQ(static_cast<unsigned char>(chk[0]), 0x42);
        delete reopened;
    }

    for (const auto &p : {d0, i0, sp_sealed, sp_idx, move_dst, d1, i1,
                          hidden, lim_d, lim_i, lim_c, pending_j, undo_j})
        ::unlink(p.c_str());
}

TEST_F(CreateSnapshotTest, open_upper_lock_commit_checks_and_recovery) {
    const std::string sp_sealed = "/tmp/overlaybd/ouc_sp_sealed.lsmt";
    const std::string sp_idx = "/tmp/overlaybd/ouc_sp_idx.lsmt";
    const std::string res_target = "/tmp/overlaybd/ouc_res_target.txt";
    const std::string d0 = "/tmp/overlaybd/ouc_d0.lsmt";
    const std::string i0 = "/tmp/overlaybd/ouc_i0.lsmt";
    const std::string d1 = "/tmp/overlaybd/ouc_d1.lsmt";
    const std::string i1 = "/tmp/overlaybd/ouc_i1.lsmt";
    const std::string d2 = "/tmp/overlaybd/ouc_d2.lsmt";
    const std::string i2 = "/tmp/overlaybd/ouc_i2.lsmt";
    const std::string d0_away = "/tmp/overlaybd/ouc_d0_away.lsmt";
    const std::string dst_race = "/tmp/overlaybd/ouc_dst_race.lsmt";
    const std::string dst_ok = "/tmp/overlaybd/ouc_dst_ok.lsmt";
    const std::string st_d = "/tmp/overlaybd/ouc_stage_d.lsmt";
    const std::string st_i = "/tmp/overlaybd/ouc_stage_i.lsmt";
    const std::string st_tmp_i = "/tmp/overlaybd/ouc_stage_tmp_i.tmp";
    const std::string pending_j = image_config_path + ".snapshot";
    const std::string undo_j = image_config_path + ".snapshot.undo";
    for (const auto &p : {sp_sealed, sp_idx, res_target, d0, i0, d1, i1, d2, i2,
                          d0_away, dst_race, dst_ok, st_d, st_i, st_tmp_i, pending_j, undo_j})
        ::unlink(p.c_str());

    // 1. Normal open before_open_upper rejects a locked sealed sparse upper
    //    BEFORE LSMT::open_file_rw() can truncate its sealed trailer.
    {
        auto fd = photon::fs::open_localfile_adaptor(
            sp_sealed.c_str(), O_RDWR | O_CREAT | O_TRUNC, 0644);
        auto fi = photon::fs::open_localfile_adaptor(
            sp_idx.c_str(), O_RDWR | O_CREAT | O_TRUNC, 0644);
        ASSERT_NE(fd, nullptr);
        ASSERT_NE(fi, nullptr);
        LSMT::LayerInfo args(fd, fi);
        args.rw_type = LSMT::RWType::Sparse;
        args.virtual_size = 64ULL << 20;
        auto *rw = LSMT::create_file_rw(args, true);
        ASSERT_NE(rw, nullptr);
        ALIGNED_MEM4K(blk, 4096);
        memset(blk, 0x3c, 4096);
        ASSERT_EQ(PWRITEV_SINGLE(rw, blk, 4096, 0), 4096);
        ASSERT_EQ(rw->close_seal(), 0);
        delete rw;
    }
    struct stat sealed_before = {};
    ASSERT_EQ(::stat(sp_sealed.c_str(), &sealed_before), 0);
    ASSERT_GT(static_cast<uint64_t>(sealed_before.st_size), (64ULL << 20) + 4096);
    {
        std::string normal_cfg = R"({
            "lowers": [{"file": "/opt/overlaybd/baselayers/ext4_64"}],
            "upper": {"data": "/tmp/overlaybd/ouc_sp_sealed.lsmt", "index": "/tmp/overlaybd/ouc_sp_idx.lsmt"}
        })";
        bool saw_sealed = false;
        errno = 0;
        ImageFile *img = imgservice->create_image_file_from_bytes(
            image_config_path.c_str(), normal_cfg, "ouc_norm_conflict",
            [&](const struct stat &dst, const struct stat &) -> int {
                saw_sealed = (dst.st_dev == sealed_before.st_dev &&
                              dst.st_ino == sealed_before.st_ino);
                errno = EBUSY;
                return -1;
            });
        EXPECT_EQ(img, nullptr);
        EXPECT_EQ(errno, EBUSY);
        EXPECT_TRUE(saw_sealed);
        struct stat sealed_after = {};
        ASSERT_EQ(::stat(sp_sealed.c_str(), &sealed_after), 0);
        EXPECT_EQ(sealed_after.st_size, sealed_before.st_size);
    }

    // 2. on_lock_result_inode prevents set_result_file() from truncating a locked inode.
    write_file(res_target, "keep-me-intact");
    struct stat res_st = {};
    ASSERT_EQ(::stat(res_target.c_str(), &res_st), 0);
    static uint64_t g_blocked_res_dev = 0;
    static uint64_t g_blocked_res_ino = 0;
    g_blocked_res_dev = static_cast<uint64_t>(res_st.st_dev);
    g_blocked_res_ino = static_cast<uint64_t>(res_st.st_ino);
    auto saved_res_hook = imgservice->on_lock_result_inode;
    imgservice->on_lock_result_inode = [](uint64_t dev, uint64_t ino) -> int {
        if (dev == g_blocked_res_dev && ino == g_blocked_res_ino) {
            errno = EAGAIN;
            return -1;
        }
        return ::open("/dev/null", O_RDONLY | O_CLOEXEC);
    };
    {
        std::string ro_cfg = R"({
            "lowers": [{"file": "/opt/overlaybd/baselayers/ext4_64"}],
            "resultFile": "/tmp/overlaybd/ouc_res_target.txt"
        })";
        ImageFile *ro = imgservice->create_image_file_from_bytes(
            image_config_path.c_str(), ro_cfg, "ouc_res_guard");
        ASSERT_NE(ro, nullptr);
        delete ro;
    }
    imgservice->on_lock_result_inode = saved_res_hook;
    {
        std::ifstream in(res_target);
        std::string got((std::istreambuf_iterator<char>(in)), std::istreambuf_iterator<char>());
        EXPECT_EQ(got, "keep-me-intact");
    }

    // 3. Commit-time re-verification catches renamed in-place upper and replaced
    //    new upper; failed move rename_noreplace (EEXIST) cleans journals so retry works.
    create_file_rw(d0.c_str(), i0.c_str());
    std::string base_cfg = R"({
        "lowers": [{"file": "/opt/overlaybd/baselayers/ext4_64"}],
        "upper": {"data": "/tmp/overlaybd/ouc_d0.lsmt", "index": "/tmp/overlaybd/ouc_i0.lsmt"}
    })";
    write_file(image_config_path, base_cfg);
    ImageFile *img = imgservice->create_image_file(image_config_path.c_str(), "ouc_snap");
    ASSERT_NE(img, nullptr);

    // 3a. In-place snapshot rejects commit if d0 was renamed away before commit.
    std::string inplace_req = R"({
        "lowers": [
            {"file": "/opt/overlaybd/baselayers/ext4_64"},
            {"file": "/tmp/overlaybd/ouc_d0.lsmt"}
        ],
        "upper": {"data": "/tmp/overlaybd/ouc_d1.lsmt", "index": "/tmp/overlaybd/ouc_i1.lsmt", "createIfMissing": true}
    })";
    errno = 0;
    EXPECT_EQ(img->create_snapshot_from_bytes(
                  inplace_req,
                  [&](const ImageFile::SnapshotCommitInfo &) -> int {
                      return ::rename(d0.c_str(), d0_away.c_str());
                  }),
              -1);
    EXPECT_EQ(errno, ESTALE);
    EXPECT_NE(::access(pending_j.c_str(), F_OK), 0);
    EXPECT_NE(::access(undo_j.c_str(), F_OK), 0);
    ASSERT_EQ(::rename(d0_away.c_str(), d0.c_str()), 0);

    // 3b. Snapshot rejects commit if new upper data path was replaced before commit.
    errno = 0;
    EXPECT_EQ(img->create_snapshot_from_bytes(
                  inplace_req,
                  [&](const ImageFile::SnapshotCommitInfo &) -> int {
                      ::unlink(d1.c_str());
                      write_file(d1, "replaced-upper");
                      return 0;
                  }),
              -1);
    EXPECT_EQ(errno, ESTALE);
    EXPECT_NE(::access(pending_j.c_str(), F_OK), 0);
    EXPECT_EQ(::access(d1.c_str(), F_OK), 0); // foreign replacement preserved!
    ::unlink(d1.c_str());
    ::unlink(i1.c_str());

    // 3c. Move target appears after validation (EEXIST during rename_noreplace):
    //     must preserve foreign target, keep d0, AND clean journals so immediate
    //     retry with a fresh target succeeds.
    std::string move_race_req = R"({
        "lowers": [
            {"file": "/opt/overlaybd/baselayers/ext4_64"},
            {"file": "/tmp/overlaybd/ouc_dst_race.lsmt"}
        ],
        "upper": {"data": "/tmp/overlaybd/ouc_d1.lsmt", "index": "/tmp/overlaybd/ouc_i1.lsmt", "createIfMissing": true}
    })";
    errno = 0;
    EXPECT_EQ(img->create_snapshot_from_bytes(
                  move_race_req,
                  [&](const ImageFile::SnapshotCommitInfo &) -> int {
                      write_file(dst_race, "foreign-target");
                      return 0;
                  }),
              -1);
    EXPECT_EQ(errno, EEXIST);
    EXPECT_EQ(::access(d0.c_str(), F_OK), 0);
    EXPECT_NE(::access(pending_j.c_str(), F_OK), 0);
    EXPECT_NE(::access(undo_j.c_str(), F_OK), 0);
    {
        std::ifstream in(dst_race);
        std::string got((std::istreambuf_iterator<char>(in)), std::istreambuf_iterator<char>());
        EXPECT_EQ(got, "foreign-target");
    }

    std::string move_ok_req = R"({
        "lowers": [
            {"file": "/opt/overlaybd/baselayers/ext4_64"},
            {"file": "/tmp/overlaybd/ouc_dst_ok.lsmt"}
        ],
        "upper": {"data": "/tmp/overlaybd/ouc_d2.lsmt", "index": "/tmp/overlaybd/ouc_i2.lsmt", "createIfMissing": true}
    })";
    EXPECT_EQ(img->create_snapshot_from_bytes(move_ok_req), 0);
    EXPECT_EQ(::access(dst_ok.c_str(), F_OK), 0);
    EXPECT_NE(::access(d0.c_str(), F_OK), 0);
    delete img;

    // 4. Interrupted createIfMissing half-pair recovery: own matching inode is
    //    cleaned up and recreated, while a foreign half-pair still returns EEXIST.
    auto stage_hash = [](const std::string &d, const std::string &i) -> std::string {
        std::string key_src = d + "\n" + i;
        uint64_t h = 14695981039346656037ULL;
        for (unsigned char c : key_src) {
            h ^= c;
            h *= 1099511628211ULL;
        }
        char hex[17];
        snprintf(hex, sizeof(hex), "%016llx", (unsigned long long)h);
        return std::string("/tmp/overlaybd/.obd_stage_") + std::string(hex) + ".tmp";
    };
    const std::string stage_rec = stage_hash(st_d, st_i);
    ::unlink(stage_rec.c_str());

    // 4a. Simulate crash after data rename, before index rename (matching inodes
    //     and valid .obd_new_<pid>_<seq>_{d,i}.tmp staged temp names).
    const std::string valid_tmp_d = "/tmp/overlaybd/.obd_new_12345_0_d.tmp";
    const std::string valid_tmp_i = "/tmp/overlaybd/.obd_new_12345_0_i.tmp";
    ::unlink(valid_tmp_d.c_str());
    ::unlink(valid_tmp_i.c_str());
    write_file(st_d, "own-staged-data");
    write_file(valid_tmp_i, "own-staged-index");
    struct stat sd_st = {}, si_st = {};
    ASSERT_EQ(::stat(st_d.c_str(), &sd_st), 0);
    ASSERT_EQ(::stat(valid_tmp_i.c_str(), &si_st), 0);
    write_file(stage_rec,
               valid_tmp_d + "\n" + valid_tmp_i + "\n" +
                   std::to_string(static_cast<uint64_t>(sd_st.st_dev)) + ":" +
                   std::to_string(static_cast<uint64_t>(sd_st.st_ino)) + "\n" +
                   std::to_string(static_cast<uint64_t>(si_st.st_dev)) + ":" +
                   std::to_string(static_cast<uint64_t>(si_st.st_ino)) + "\n");
    std::string stage_cfg = R"({
        "lowers": [{"file": "/opt/overlaybd/baselayers/ext4_64"}],
        "upper": {"data": "/tmp/overlaybd/ouc_stage_d.lsmt", "index": "/tmp/overlaybd/ouc_stage_i.lsmt", "vsize": 1, "createIfMissing": true}
    })";
    ImageFile *recovered_stage = imgservice->create_image_file_from_bytes(
        image_config_path.c_str(), stage_cfg, "ouc_stage_ok");
    ASSERT_NE(recovered_stage, nullptr);
    EXPECT_NE(::access(stage_rec.c_str(), F_OK), 0);
    EXPECT_NE(::access(valid_tmp_i.c_str(), F_OK), 0);
    delete recovered_stage;

    // 4b. Foreign file at st_d with mismatched stage_rec must still fail with EEXIST
    //     and preserve both the foreign file and stage_rec.
    ::unlink(st_d.c_str());
    ::unlink(st_i.c_str());
    write_file(st_d, "foreign-half-pair");
    write_file(stage_rec,
               valid_tmp_d + "\n" + valid_tmp_i + "\n"
               "0:0\n0:0\n");
    errno = 0;
    EXPECT_EQ(imgservice->create_image_file_from_bytes(
                  image_config_path.c_str(), stage_cfg, "ouc_stage_foreign"),
              nullptr);
    EXPECT_EQ(errno, EEXIST);
    EXPECT_EQ(::access(stage_rec.c_str(), F_OK), 0);
    {
        std::ifstream in(st_d);
        std::string got((std::istreambuf_iterator<char>(in)), std::istreambuf_iterator<char>());
        EXPECT_EQ(got, "foreign-half-pair");
    }

    // 4c. Own staged data + foreign index (both paths present, index mismatch)
    //     must refuse with EEXIST and preserve stage_rec + foreign index.
    ::unlink(st_d.c_str());
    ::unlink(st_i.c_str());
    ::unlink(stage_rec.c_str());
    write_file(st_d, "own-data-side");
    write_file(st_i, "foreign-index-side");
    struct stat sd2 = {};
    ASSERT_EQ(::stat(st_d.c_str(), &sd2), 0);
    write_file(stage_rec,
               valid_tmp_d + "\n" + valid_tmp_i + "\n" +
                   std::to_string(static_cast<uint64_t>(sd2.st_dev)) + ":" +
                   std::to_string(static_cast<uint64_t>(sd2.st_ino)) + "\n0:0\n");
    errno = 0;
    EXPECT_EQ(imgservice->create_image_file_from_bytes(
                  image_config_path.c_str(), stage_cfg, "ouc_stage_mixed"),
              nullptr);
    EXPECT_EQ(errno, EEXIST);
    EXPECT_EQ(::access(stage_rec.c_str(), F_OK), 0);
    {
        std::ifstream in(st_i);
        std::string got((std::istreambuf_iterator<char>(in)), std::istreambuf_iterator<char>());
        EXPECT_EQ(got, "foreign-index-side");
    }

    // 4d. Unparseable stage_rec (or temp path outside .obd_new_<pid>_<seq>)
    //     must refuse with EINVAL and preserve stage_rec + target file.
    ::unlink(st_d.c_str());
    ::unlink(st_i.c_str());
    write_file(stage_rec, "corrupt-stage-record");
    errno = 0;
    EXPECT_EQ(imgservice->create_image_file_from_bytes(
                  image_config_path.c_str(), stage_cfg, "ouc_stage_corrupt"),
              nullptr);
    EXPECT_EQ(errno, EINVAL);
    EXPECT_EQ(::access(stage_rec.c_str(), F_OK), 0);

    // Temp path outside .obd_new_<pid>_<seq>_{d,i}.tmp must be rejected even if
    // its (dev, ino) matches, preserving both stage_rec and the foreign file:
    // (1) invalid basename in the same parent dir
    write_file(st_tmp_i, "foreign-outside-pattern");
    struct stat foreign_tmp_st = {};
    ASSERT_EQ(::stat(st_tmp_i.c_str(), &foreign_tmp_st), 0);
    write_file(stage_rec,
               valid_tmp_d + "\n" + st_tmp_i + "\n0:0\n" +
                   std::to_string(static_cast<uint64_t>(foreign_tmp_st.st_dev)) + ":" +
                   std::to_string(static_cast<uint64_t>(foreign_tmp_st.st_ino)) + "\n");
    errno = 0;
    EXPECT_EQ(imgservice->create_image_file_from_bytes(
                  image_config_path.c_str(), stage_cfg, "ouc_stage_bad_tmp_path"),
              nullptr);
    EXPECT_EQ(errno, EINVAL);
    EXPECT_EQ(::access(stage_rec.c_str(), F_OK), 0);
    EXPECT_EQ(::access(st_tmp_i.c_str(), F_OK), 0);
    ::unlink(st_tmp_i.c_str());

    // (2) valid basename in the WRONG parent dir -> EINVAL, preserves both
    const std::string other_dir = "/tmp/overlaybd/ouc_other_stage_dir";
    const std::string wrong_dir_tmp = other_dir + "/.obd_new_12345_0_i.tmp";
    ::mkdir(other_dir.c_str(), 0755);
    write_file(wrong_dir_tmp, "foreign-wrong-dir");
    struct stat wrong_dir_st = {};
    ASSERT_EQ(::stat(wrong_dir_tmp.c_str(), &wrong_dir_st), 0);
    write_file(stage_rec,
               valid_tmp_d + "\n" + wrong_dir_tmp + "\n0:0\n" +
                   std::to_string(static_cast<uint64_t>(wrong_dir_st.st_dev)) + ":" +
                   std::to_string(static_cast<uint64_t>(wrong_dir_st.st_ino)) + "\n");
    errno = 0;
    EXPECT_EQ(imgservice->create_image_file_from_bytes(
                  image_config_path.c_str(), stage_cfg, "ouc_stage_wrong_dir"),
              nullptr);
    EXPECT_EQ(errno, EINVAL);
    EXPECT_EQ(::access(stage_rec.c_str(), F_OK), 0);
    EXPECT_EQ(::access(wrong_dir_tmp.c_str(), F_OK), 0);
    ::unlink(wrong_dir_tmp.c_str());
    ::rmdir(other_dir.c_str());

    // (3) mismatched pid_seq between tmp_data and tmp_index -> EINVAL
    write_file(stage_rec,
               valid_tmp_d + "\n/tmp/overlaybd/.obd_new_12345_1_i.tmp\n0:0\n0:0\n");
    errno = 0;
    EXPECT_EQ(imgservice->create_image_file_from_bytes(
                  image_config_path.c_str(), stage_cfg, "ouc_stage_pidseq_mismatch"),
              nullptr);
    EXPECT_EQ(errno, EINVAL);
    EXPECT_EQ(::access(stage_rec.c_str(), F_OK), 0);

    // (4) valid basename + parent dir + matching pid_seq, but DIFFERENT inode
    //     occupies valid_tmp_i -> EEXIST, preserving BOTH stage_rec and file
    write_file(valid_tmp_i, "foreign-same-name-diff-ino");
    write_file(stage_rec, valid_tmp_d + "\n" + valid_tmp_i + "\n0:0\n0:0\n");
    errno = 0;
    EXPECT_EQ(imgservice->create_image_file_from_bytes(
                  image_config_path.c_str(), stage_cfg, "ouc_stage_tmp_foreign_ino"),
              nullptr);
    EXPECT_EQ(errno, EEXIST);
    EXPECT_EQ(::access(stage_rec.c_str(), F_OK), 0);
    EXPECT_EQ(::access(valid_tmp_i.c_str(), F_OK), 0);
    ::unlink(valid_tmp_i.c_str());
    ::unlink(stage_rec.c_str());

    // (5) both st_d and st_i match stage_rec AND a lingering temp entry still
    //     sits at valid_tmp_i (impossible after rename_noreplace, could also be
    //     a casefold alias) -> recovery must treat as ambiguous (EEXIST) and
    //     preserve stage_rec, st_d, st_i, and valid_tmp_i untouched.
    create_file_rw(st_d.c_str(), st_i.c_str());
    struct stat ok_d_st = {}, ok_i_st = {};
    ASSERT_EQ(::stat(st_d.c_str(), &ok_d_st), 0);
    ASSERT_EQ(::stat(st_i.c_str(), &ok_i_st), 0);
    ::unlink(valid_tmp_i.c_str());
    ASSERT_EQ(::link(st_i.c_str(), valid_tmp_i.c_str()), 0);
    write_file(stage_rec,
               valid_tmp_d + "\n" + valid_tmp_i + "\n" +
                   std::to_string(static_cast<uint64_t>(ok_d_st.st_dev)) + ":" +
                   std::to_string(static_cast<uint64_t>(ok_d_st.st_ino)) + "\n" +
                   std::to_string(static_cast<uint64_t>(ok_i_st.st_dev)) + ":" +
                   std::to_string(static_cast<uint64_t>(ok_i_st.st_ino)) + "\n");
    errno = 0;
    EXPECT_EQ(imgservice->create_image_file_from_bytes(
                  image_config_path.c_str(), stage_cfg, "ouc_stage_both_with_tmp_link"),
              nullptr);
    EXPECT_EQ(errno, EEXIST);
    EXPECT_EQ(::access(stage_rec.c_str(), F_OK), 0);
    EXPECT_EQ(::access(valid_tmp_i.c_str(), F_OK), 0);
    EXPECT_EQ(::access(st_d.c_str(), F_OK), 0);
    EXPECT_EQ(::access(st_i.c_str(), F_OK), 0);
    // resultFile pointing at stage_rec must be rejected with EINVAL and must
    // NOT truncate stage_rec on failure writeback.
    {
        std::string res_stage_cfg =
            std::string(R"({"lowers":[{"file":"/opt/overlaybd/baselayers/ext4_64"}],"upper":{"data":")") +
            st_d + R"(","index":")" + st_i +
            R"(","createIfMissing":true,"vsize":1},"resultFile":")" + stage_rec + R"("})";
        errno = 0;
        EXPECT_EQ(imgservice->create_image_file_from_bytes(
                      image_config_path.c_str(), res_stage_cfg, "ouc_res_stage_clash"),
                  nullptr);
        EXPECT_EQ(errno, EINVAL);
        struct stat st_after = {};
        ASSERT_EQ(::stat(stage_rec.c_str(), &st_after), 0);
        EXPECT_GT(st_after.st_size, 0);
    }
    // Once the lingering temp name is absent (normal post-rename crash),
    // recovery removes stage_rec cleanly and opens the upper pair.
    ::unlink(valid_tmp_i.c_str());
    {
        ImageFile *ok_both = imgservice->create_image_file_from_bytes(
            image_config_path.c_str(), stage_cfg, "ouc_stage_both_clean");
        ASSERT_NE(ok_both, nullptr);
        delete ok_both;
    }
    EXPECT_NE(::access(stage_rec.c_str(), F_OK), 0);
    EXPECT_EQ(::access(st_d.c_str(), F_OK), 0);
    EXPECT_EQ(::access(st_i.c_str(), F_OK), 0);
    ::unlink(st_d.c_str());
    ::unlink(st_i.c_str());

    // (6) if an upper target itself matches the .obd_new_* naming pattern and
    //     stage_rec names that same directory entry as tmp_index, recovery must
    //     reject with EINVAL and preserve BOTH the upper target and stage_rec.
    {
        const std::string self_named_i = "/tmp/overlaybd/.obd_new_77777_0_i.tmp";
        const std::string self_tmp_d = "/tmp/overlaybd/.obd_new_77777_0_d.tmp";
        const std::string self_stage = stage_hash(st_d, self_named_i);
        ::unlink(self_named_i.c_str());
        ::unlink(self_tmp_d.c_str());
        ::unlink(self_stage.c_str());
        create_file_rw(st_d.c_str(), self_named_i.c_str());
        struct stat sd_self = {}, si_self = {};
        ASSERT_EQ(::stat(st_d.c_str(), &sd_self), 0);
        ASSERT_EQ(::stat(self_named_i.c_str(), &si_self), 0);
        write_file(self_stage,
                   self_tmp_d + "\n" + self_named_i + "\n" +
                       std::to_string(static_cast<uint64_t>(sd_self.st_dev)) + ":" +
                       std::to_string(static_cast<uint64_t>(sd_self.st_ino)) + "\n" +
                       std::to_string(static_cast<uint64_t>(si_self.st_dev)) + ":" +
                       std::to_string(static_cast<uint64_t>(si_self.st_ino)) + "\n");
        std::string self_cfg =
            std::string(R"({"lowers":[{"file":"/opt/overlaybd/baselayers/ext4_64"}],"upper":{"data":")") +
            st_d + R"(","index":")" + self_named_i + R"(","createIfMissing":true,"vsize":1}})";
        errno = 0;
        EXPECT_EQ(imgservice->create_image_file_from_bytes(
                      image_config_path.c_str(), self_cfg, "ouc_stage_self_entry"),
                  nullptr);
        EXPECT_EQ(errno, EINVAL);
        EXPECT_EQ(::access(self_stage.c_str(), F_OK), 0);
        EXPECT_EQ(::access(self_named_i.c_str(), F_OK), 0);
        EXPECT_EQ(::access(st_d.c_str(), F_OK), 0);
        ::unlink(self_stage.c_str());
        ::unlink(self_named_i.c_str());
        ::unlink(st_d.c_str());
    }

    // 4e. Symlink occupying st_i after staged crash must NOT drift stage_rec
    //     key; recovery must find stage_rec, reject with EEXIST, and preserve it.
    const std::string sym_target = "/tmp/overlaybd/ouc_stage_sym_target.lsmt";
    ::unlink(sym_target.c_str());
    write_file(st_d, "own-staged-data-sym");
    write_file(sym_target, "foreign-symlink-target");
    struct stat sd_sym = {};
    ASSERT_EQ(::stat(st_d.c_str(), &sd_sym), 0);
    ASSERT_EQ(::symlink(sym_target.c_str(), st_i.c_str()), 0);
    write_file(stage_rec,
               valid_tmp_d + "\n" + valid_tmp_i + "\n" +
                   std::to_string(static_cast<uint64_t>(sd_sym.st_dev)) + ":" +
                   std::to_string(static_cast<uint64_t>(sd_sym.st_ino)) + "\n0:0\n");
    errno = 0;
    EXPECT_EQ(imgservice->create_image_file_from_bytes(
                  image_config_path.c_str(), stage_cfg, "ouc_stage_sym_idx"),
              nullptr);
    EXPECT_EQ(errno, EEXIST);
    EXPECT_EQ(::access(stage_rec.c_str(), F_OK), 0);
    ::unlink(st_d.c_str());
    ::unlink(st_i.c_str());
    ::unlink(sym_target.c_str());
    ::unlink(stage_rec.c_str());

    // 4f. on_lock_result_path locks BOTH path and parent-dir (dev, ino) +
    //     basename BEFORE openat(O_CREAT): contend on a real OFD lock keyed
    //     only by (dir_dev, dir_ino, basename) across an aliased directory path
    //     and confirm the file is never created on disk.
    const std::string res_real_dir = "/tmp/overlaybd/ouc_dentry_real_dir";
    const std::string res_alias_dir = "/tmp/overlaybd/ouc_dentry_alias_dir";
    const std::string res_lock_dir = "/tmp/overlaybd/ouc_dentry_lock_store";
    const std::string blocked_new_res = res_real_dir + "/ouc_blocked_new_res.txt";
    ::unlink(blocked_new_res.c_str());
    ::unlink(res_alias_dir.c_str());
    ::mkdir(res_real_dir.c_str(), 0755);
    ::mkdir(res_lock_dir.c_str(), 0755);
    ASSERT_EQ(::symlink(res_real_dir.c_str(), res_alias_dir.c_str()), 0);
    struct stat real_dir_st = {};
    ASSERT_EQ(::stat(res_real_dir.c_str(), &real_dir_st), 0);
    auto dentry_ofd_lock = [&](uint64_t dir_dev, uint64_t dir_ino,
                               const std::string &base) -> int {
#ifndef F_OFD_SETLK
        constexpr int kOfdSetLk = 37;
#else
        constexpr int kOfdSetLk = F_OFD_SETLK;
#endif
        std::string lf = res_lock_dir + "/" + std::to_string(dir_dev) + "_" +
                         std::to_string(dir_ino) + "_" + base + ".lock";
        int fd = ::open(lf.c_str(), O_RDWR | O_CREAT | O_CLOEXEC, 0600);
        if (fd < 0)
            return -1;
        struct flock fl = {};
        fl.l_type = F_WRLCK;
        fl.l_whence = SEEK_SET;
        if (::fcntl(fd, kOfdSetLk, &fl) != 0) {
            int saved = errno;
            ::close(fd);
            errno = (saved == EAGAIN || saved == EACCES) ? EBUSY : saved;
            return -1;
        }
        return fd;
    };
    int held_dentry_fd =
        dentry_ofd_lock(static_cast<uint64_t>(real_dir_st.st_dev),
                        static_cast<uint64_t>(real_dir_st.st_ino), "ouc_blocked_new_res.txt");
    ASSERT_GE(held_dentry_fd, 0);
    auto saved_path_hook = imgservice->on_lock_result_path;
    uint64_t seen_dir_dev = 0, seen_dir_ino = 0;
    std::string seen_base;
    imgservice->on_lock_result_path = [&](const std::string &,
                                          uint64_t dir_dev, uint64_t dir_ino,
                                          const std::string &base,
                                          int &path_fd_out, int &dentry_fd_out) -> int {
        seen_dir_dev = dir_dev;
        seen_dir_ino = dir_ino;
        seen_base = base;
        int dfd = dentry_ofd_lock(dir_dev, dir_ino, base);
        if (dfd < 0)
            return -1;
        path_fd_out = ::open("/dev/null", O_RDONLY | O_CLOEXEC);
        dentry_fd_out = dfd;
        return 0;
    };
    {
        std::string alias_cfg =
            std::string(R"({"lowers":[{"file":"/opt/overlaybd/baselayers/ext4_64"}],"resultFile":")") +
            res_alias_dir + R"(/ouc_blocked_new_res.txt"})";
        ImageFile *ro = imgservice->create_image_file_from_bytes(
            image_config_path.c_str(), alias_cfg, "ouc_res_path_block");
        ASSERT_NE(ro, nullptr);
        delete ro;
    }
    imgservice->on_lock_result_path = saved_path_hook;
    ::close(held_dentry_fd);
    EXPECT_EQ(seen_dir_dev, static_cast<uint64_t>(real_dir_st.st_dev));
    EXPECT_EQ(seen_dir_ino, static_cast<uint64_t>(real_dir_st.st_ino));
    EXPECT_EQ(seen_base, "ouc_blocked_new_res.txt");
    EXPECT_NE(::access(blocked_new_res.c_str(), F_OK), 0);
    {
        std::string lf = res_lock_dir + "/" +
                         std::to_string(static_cast<uint64_t>(real_dir_st.st_dev)) + "_" +
                         std::to_string(static_cast<uint64_t>(real_dir_st.st_ino)) +
                         "_ouc_blocked_new_res.txt.lock";
        ::unlink(lf.c_str());
    }
    ::unlink(res_alias_dir.c_str());
    ::rmdir(res_real_dir.c_str());
    ::rmdir(res_lock_dir.c_str());

    // 4g. write_upper_stage_record and write_journal acquire
    //     on_lock_result_inode BEFORE linkat() for the stage record,
    //     undo_path, and pending_path: verify each file is absent inside its
    //     lock callback, let stage and undo succeed so pending is reached, then
    //     reject pending lock and confirm undo is cleaned up cleanly.
    create_file_rw(d0.c_str(), i0.c_str());
    write_file(image_config_path, base_cfg);
    {
        ImageFile *jimg = imgservice->create_image_file(image_config_path.c_str(), "ouc_jlock");
        ASSERT_NE(jimg, nullptr);
        auto saved_ino_hook = imgservice->on_lock_result_inode;
        const std::string d2_stage = image_upper_stage_record_path(d2, i2);
        int call_count = 0;
        bool stage_absent_at_lock = false;
        bool undo_absent_at_lock = false;
        bool pending_absent_at_lock = false;
        bool undo_present_at_pending_lock = false;
        imgservice->on_lock_result_inode = [&](uint64_t, uint64_t) -> int {
            ++call_count;
            if (call_count == 1) {
                stage_absent_at_lock = (::access(d2_stage.c_str(), F_OK) != 0);
                return ::open("/dev/null", O_RDONLY | O_CLOEXEC);
            }
            if (call_count == 2) {
                undo_absent_at_lock = (::access(undo_j.c_str(), F_OK) != 0);
                return ::open("/dev/null", O_RDONLY | O_CLOEXEC);
            }
            undo_present_at_pending_lock = (::access(undo_j.c_str(), F_OK) == 0);
            pending_absent_at_lock = (::access(pending_j.c_str(), F_OK) != 0);
            errno = EBUSY;
            return -1;
        };
        ::unlink(dst_ok.c_str());
        ::unlink(d2.c_str());
        ::unlink(i2.c_str());
        errno = 0;
        EXPECT_EQ(jimg->create_snapshot_from_bytes(move_ok_req), -1);
        EXPECT_EQ(errno, EBUSY);
        EXPECT_EQ(call_count, 3);
        EXPECT_TRUE(stage_absent_at_lock);
        EXPECT_TRUE(undo_absent_at_lock);
        EXPECT_TRUE(undo_present_at_pending_lock);
        EXPECT_TRUE(pending_absent_at_lock);
        EXPECT_NE(::access(pending_j.c_str(), F_OK), 0);
        EXPECT_NE(::access(undo_j.c_str(), F_OK), 0);
        imgservice->on_lock_result_inode = saved_ino_hook;
        delete jimg;
    }

    // 4h. BkDownload acquires shared inode lock BEFORE hashing, rejects
    //     unverified pre-existing or EEXIST commit files persistently across
    //     retries, and hands the exact verified open fd + lock_fd directly to
    //     ISwitchFile::set_switch_file(IFile*, const char*, int).
    {
        const std::string dl_dir = "/tmp/overlaybd/ouc_bkdl_dir";
        const std::string dl_commit = dl_dir + "/overlaybd.commit";
        ::mkdir(dl_dir.c_str(), 0755);
        ::unlink(dl_commit.c_str());
        write_file(dl_commit, "wrong-commit-bytes");

        class MockSwitchFile : public ISwitchFile {
        public:
            bool switched_by_path = false;
            bool switched_by_open_fd = false;
            ino_t received_ino = 0;
            int received_lock_fd = -1;
            int expected_lock_fd = -1;
            uint64_t locked_dev = 0;
            uint64_t locked_ino = 0;
            int lock_calls = 0;
            bool deny_lock = false;
            std::function<void(uint64_t, uint64_t)> on_lock;

            void reset_obs() {
                switched_by_path = false;
                switched_by_open_fd = false;
                received_ino = 0;
                received_lock_fd = -1;
                expected_lock_fd = -1;
                locked_dev = 0;
                locked_ino = 0;
                lock_calls = 0;
                on_lock = nullptr;
            }
            int acquire_local_inode_lock(uint64_t dev, uint64_t ino, int &lock_fd_out) override {
                lock_calls++;
                locked_dev = dev;
                locked_ino = ino;
                if (on_lock)
                    on_lock(dev, ino);
                if (deny_lock) {
                    lock_fd_out = -1;
                    return -1;
                }
                lock_fd_out = ::open("/dev/null", O_RDONLY | O_CLOEXEC);
                expected_lock_fd = lock_fd_out;
                return (lock_fd_out >= 0) ? 0 : -1;
            }
            void set_switch_file(const char *) override {
                switched_by_path = true;
            }
            void set_switch_file(photon::fs::IFile *f, const char *, int lock_fd) override {
                switched_by_open_fd = (f != nullptr);
                received_lock_fd = lock_fd;
                if (f != nullptr) {
                    struct stat st = {};
                    if (f->fstat(&st) == 0)
                        received_ino = st.st_ino;
                    delete f;
                }
                if (lock_fd >= 0)
                    ::close(lock_fd);
            }
            photon::fs::IFileSystem *filesystem() override { return nullptr; }
            int close() override { return 0; }
            ssize_t read(void *, size_t) override { return -1; }
            ssize_t readv(const struct iovec *, int) override { return -1; }
            ssize_t write(const void *, size_t) override { return -1; }
            ssize_t writev(const struct iovec *, int) override { return -1; }
            ssize_t pread(void *, size_t, off_t) override { return -1; }
            ssize_t pwrite(const void *, size_t, off_t) override { return -1; }
            ssize_t preadv(const struct iovec *, int, off_t) override { return -1; }
            ssize_t pwritev(const struct iovec *, int, off_t) override { return -1; }
            off_t lseek(off_t, int) override { return -1; }
            int fstat(struct stat *) override { return -1; }
            int fsync() override { return 0; }
            int fdatasync() override { return 0; }
            int sync_file_range(off_t, off_t, unsigned int) override { return 0; }
            int fchmod(mode_t) override { return 0; }
            int fchown(uid_t, gid_t) override { return 0; }
            int ftruncate(off_t) override { return 0; }
            int fallocate(int, off_t, off_t) override { return 0; }
        };

        class RacingSrcFile : public photon::fs::IFile {
        public:
            std::string payload;
            std::function<void()> on_pread;
            RacingSrcFile(std::string data, std::function<void()> cb)
                : payload(std::move(data)), on_pread(std::move(cb)) {}
            photon::fs::IFileSystem *filesystem() override { return nullptr; }
            int close() override { return 0; }
            ssize_t read(void *, size_t) override { return -1; }
            ssize_t readv(const struct iovec *, int) override { return -1; }
            ssize_t write(const void *, size_t) override { return -1; }
            ssize_t writev(const struct iovec *, int) override { return -1; }
            ssize_t pread(void *buf, size_t count, off_t offset) override {
                if (on_pread) {
                    auto cb = std::move(on_pread);
                    on_pread = nullptr;
                    cb();
                }
                if (offset < 0 || static_cast<size_t>(offset) >= payload.size())
                    return 0;
                size_t n = std::min(count, payload.size() - static_cast<size_t>(offset));
                memcpy(buf, payload.data() + offset, n);
                return static_cast<ssize_t>(n);
            }
            ssize_t pwrite(const void *, size_t, off_t) override { return -1; }
            ssize_t preadv(const struct iovec *, int, off_t) override { return -1; }
            ssize_t pwritev(const struct iovec *, int, off_t) override { return -1; }
            off_t lseek(off_t, int) override { return -1; }
            int fstat(struct stat *) override { return -1; }
            int fsync() override { return 0; }
            int fdatasync() override { return 0; }
            int sync_file_range(off_t, off_t, unsigned int) override { return 0; }
            int fchmod(mode_t) override { return 0; }
            int fchown(uid_t, gid_t) override { return 0; }
            int ftruncate(off_t) override { return 0; }
            int fallocate(int, off_t, off_t) override { return 0; }
        };

        MockSwitchFile sw;
        int running = 1;
        // SHA-256 of "" is e3b0c442..., so "wrong-commit-bytes" must mismatch.
        const std::string empty_sha =
            "sha256:e3b0c44298fc1c149afbf4c8996fb92427ae41e4649b934ca495991b7852b855";
        BKDL::BkDownload dl_bad(&sw, nullptr, 0, dl_dir, empty_sha,
                                "http://invalid", running, 0, 2, 4096);
        EXPECT_FALSE(dl_bad.download());
        EXPECT_EQ(dl_bad.try_cnt, 0U);
        EXPECT_FALSE(sw.switched_by_path);
        EXPECT_FALSE(sw.switched_by_open_fd);
        // Even if re-invoked manually, must still reject without switching.
        EXPECT_FALSE(dl_bad.download());
        EXPECT_FALSE(sw.switched_by_path);
        EXPECT_FALSE(sw.switched_by_open_fd);

        // Prove acquire_local_inode_lock runs BEFORE SHA-256 hashing: start
        // with wrong bytes on dl_commit, then truncate the SAME inode in-place
        // to "" inside acquire_local_inode_lock(). Hashing only passes if the
        // lock ran BEFORE hashing; also verify exact inode and lock_fd handoff.
        sw.reset_obs();
        write_file(dl_commit, "stale-bytes-before-lock");
        struct stat commit_st = {};
        ASSERT_EQ(::stat(dl_commit.c_str(), &commit_st), 0);
        sw.on_lock = [&](uint64_t dev, uint64_t ino) {
            EXPECT_EQ(dev, static_cast<uint64_t>(commit_st.st_dev));
            EXPECT_EQ(ino, static_cast<uint64_t>(commit_st.st_ino));
            int wfd = ::open(dl_commit.c_str(), O_WRONLY | O_TRUNC);
            ASSERT_GE(wfd, 0);
            ::close(wfd);
        };
        BKDL::BkDownload dl_ok(&sw, nullptr, 0, dl_dir, empty_sha,
                               "http://invalid", running, 0, 2, 4096);
        EXPECT_TRUE(dl_ok.download());
        EXPECT_FALSE(sw.switched_by_path);
        EXPECT_TRUE(sw.switched_by_open_fd);
        EXPECT_EQ(sw.received_ino, commit_st.st_ino);
        EXPECT_GE(sw.received_lock_fd, 0);
        EXPECT_EQ(sw.received_lock_fd, sw.expected_lock_fd);

        // Normal download publish via /proc/self/fd linkat publishes the exact
        // verified inode to overlaybd.commit and hands its fd + lock_fd over.
        const std::string valid_payload(4096, 'Z');
        write_file(dl_commit, valid_payload);
        std::string payload_sha = sha256sum(dl_commit.c_str());
        ASSERT_FALSE(payload_sha.empty());
        ::unlink(dl_commit.c_str());

        sw.reset_obs();
        BKDL::BkDownload dl_fresh(
            &sw, new RacingSrcFile(valid_payload, nullptr),
            valid_payload.size(), dl_dir, payload_sha, "http://invalid", running, 0, 2, 4096);
        EXPECT_TRUE(dl_fresh.download());
        struct stat published_st = {};
        ASSERT_EQ(::stat(dl_commit.c_str(), &published_st), 0);
        EXPECT_EQ(sw.received_ino, published_st.st_ino);
        EXPECT_EQ(sw.locked_ino, static_cast<uint64_t>(published_st.st_ino));
        EXPECT_EQ(sw.received_lock_fd, sw.expected_lock_fd);

        // Trigger linkat EEXIST during download_blob:
        // (1) racing foreign file with wrong digest -> rejected, try_cnt==0.
        ::unlink(dl_commit.c_str());
        sw.reset_obs();
        BKDL::BkDownload dl_eexist_bad(
            &sw,
            new RacingSrcFile(valid_payload, [&]() { write_file(dl_commit, "raced-wrong"); }),
            valid_payload.size(), dl_dir, payload_sha, "http://invalid", running, 0, 2, 4096);
        EXPECT_FALSE(dl_eexist_bad.download());
        EXPECT_EQ(dl_eexist_bad.try_cnt, 0U);
        EXPECT_FALSE(sw.switched_by_path);
        EXPECT_FALSE(sw.switched_by_open_fd);

        // (2) racing valid file with matching digest -> EEXIST verifies existing
        //     file under shared lock and switches to THAT exact inode fd + lock_fd.
        ::unlink(dl_commit.c_str());
        sw.reset_obs();
        struct stat raced_ok_st = {};
        BKDL::BkDownload dl_eexist_ok(
            &sw,
            new RacingSrcFile(valid_payload, [&]() {
                write_file(dl_commit, valid_payload);
                ::stat(dl_commit.c_str(), &raced_ok_st);
            }),
            valid_payload.size(), dl_dir, payload_sha, "http://invalid", running, 0, 2, 4096);
        EXPECT_TRUE(dl_eexist_ok.download());
        EXPECT_FALSE(sw.switched_by_path);
        EXPECT_TRUE(sw.switched_by_open_fd);
        EXPECT_EQ(sw.received_ino, raced_ok_st.st_ino);
        EXPECT_EQ(sw.locked_ino, static_cast<uint64_t>(raced_ok_st.st_ino));
        EXPECT_EQ(sw.received_lock_fd, sw.expected_lock_fd);

        // (3) Reopening an image with dir + digest + repoBlobUrl (including
        //     when layer.file is set to a missing path and falls through to
        //     dir/overlaybd.commit) must verify overlaybd.commit against digest,
        //     reject bad/symlink occupants, skip SET_LOCAL_DIR on fallback, and
        //     successfully serve authentic bytes from remote_fs.
        ::unlink(dl_commit.c_str());
        {
            std::ifstream src_in("/opt/overlaybd/baselayers/ext4_64", std::ios::binary);
            std::ofstream dst_out(dl_commit, std::ios::binary | std::ios::trunc);
            ASSERT_TRUE(src_in.good() && dst_out.good());
            dst_out << src_in.rdbuf();
            dst_out.close();
        }
        std::string real_ext4_sha = sha256sum(dl_commit.c_str());
        ASSERT_FALSE(real_ext4_sha.empty());
        ASSERT_NE(real_ext4_sha, payload_sha);
        std::string bad_reopen_cfg =
            std::string(R"({"repoBlobUrl":"http://127.0.0.1:1/blobs","lowers":[{"file":"/tmp/overlaybd/ouc_missing_file_fallback.lsmt","dir":")") +
            dl_dir + R"(","digest":")" + payload_sha + R"(","size":4096}]})";
        EXPECT_EQ(imgservice->create_image_file_from_bytes(
                      image_config_path.c_str(), bad_reopen_cfg, "ouc_reopen_bad_digest"),
                  nullptr);
        // Verify fallback actually reads authentic remote data without passing
        // the tainted dir to SET_LOCAL_DIR when overlaybd.commit mismatches,
        // plus positive control confirming SET_LOCAL_DIR IS observed on a
        // clean remote open and suppressed when cacheType=download + locks.
        struct MockRemoteFile : public photon::fs::ForwardFile_Ownership {
            int *set_local_dir_calls;
            MockRemoteFile(photon::fs::IFile *f, int *sld)
                : photon::fs::ForwardFile_Ownership(f, true), set_local_dir_calls(sld) {}
            int vioctl(int request, va_list) override {
                if (request == SET_LOCAL_DIR)
                    (*set_local_dir_calls)++;
                return 0;
            }
        };
        struct MockRemoteFS : public photon::fs::ForwardFS {
            int open_calls = 0;
            int set_local_dir_calls = 0;
            MockRemoteFS() : photon::fs::ForwardFS(nullptr) {}
            photon::fs::IFile *open(const char *, int) override {
                open_calls++;
                auto *f = photon::fs::open_localfile_adaptor("/opt/overlaybd/baselayers/ext4_64",
                                                             O_RDONLY, 0644);
                return f ? new MockRemoteFile(f, &set_local_dir_calls) : nullptr;
            }
            photon::fs::IFile *open(const char *p, int flags, mode_t) override {
                return open(p, flags);
            }
        };
        {
            struct stat ext4_st = {};
            ASSERT_EQ(::stat("/opt/overlaybd/baselayers/ext4_64", &ext4_st), 0);
            std::string fb_cfg =
                std::string(R"({"repoBlobUrl":"http://mock.invalid/blobs","lowers":[{"file":"/tmp/overlaybd/ouc_missing_file_fallback.lsmt","dir":")") +
                dl_dir + R"(","digest":")" + real_ext4_sha + R"(","size":)" +
                std::to_string(ext4_st.st_size) + R"(}]})";
            auto *saved_cached_fs = imgservice->global_fs.cached_fs;

            // (a) Corrupt overlaybd.commit -> rejected -> remote fallback reads
            //     authentic bytes and suppresses SET_LOCAL_DIR (== 0).
            write_file(dl_commit, "corrupt-local-commit");
            MockRemoteFS mock_rejected;
            imgservice->global_fs.cached_fs = &mock_rejected;
            ImageFile *fb_img = imgservice->create_image_file_from_bytes(
                image_config_path.c_str(), fb_cfg, "ouc_reopen_remote_fb");
            imgservice->global_fs.cached_fs = saved_cached_fs;
            ASSERT_NE(fb_img, nullptr);
            EXPECT_EQ(mock_rejected.open_calls, 1);
            EXPECT_EQ(mock_rejected.set_local_dir_calls, 0);
            ALIGNED_MEM4K(fb_buf, 4096);
            EXPECT_EQ(PREADV_SINGLE(fb_img, fb_buf, 4096, 0), 4096);
            delete fb_img;

            // (b) Positive control: empty dl_dir on default cacheType="file"
            //     DOES send SET_LOCAL_DIR (== 1), proving the mock observes it.
            ::unlink(dl_commit.c_str());
            MockRemoteFS mock_clean;
            imgservice->global_fs.cached_fs = &mock_clean;
            ImageFile *clean_img = imgservice->create_image_file_from_bytes(
                image_config_path.c_str(), fb_cfg, "ouc_reopen_remote_clean");
            imgservice->global_fs.cached_fs = saved_cached_fs;
            ASSERT_NE(clean_img, nullptr);
            EXPECT_EQ(mock_clean.open_calls, 1);
            EXPECT_EQ(mock_clean.set_local_dir_calls, 1);
            delete clean_img;

            // (c) Legacy top-level cacheType="download" with lock hook active
            //     must suppress SET_LOCAL_DIR (== 0) so PersistentCache never
            //     truncates or reads an unlocked dir/.download.
            auto saved_sw_hook = imgservice->on_switch_local_inode;
            ImageConfigNS::GlobalConfig saved_gconf;
            saved_gconf.CopyFrom(imgservice->global_conf, saved_gconf.GetAllocator());
            imgservice->on_switch_local_inode = [](uint64_t, uint64_t) -> int {
                return ::open("/dev/null", O_RDONLY | O_CLOEXEC);
            };
            ASSERT_TRUE(imgservice->global_conf.ParseJSONStream(R"({"cacheType":"download"})"));
            MockRemoteFS mock_dl_locked;
            imgservice->global_fs.cached_fs = &mock_dl_locked;
            ImageFile *dl_locked_img = imgservice->create_image_file_from_bytes(
                image_config_path.c_str(), fb_cfg, "ouc_reopen_dl_cache_locked");
            imgservice->global_fs.cached_fs = saved_cached_fs;
            imgservice->global_conf.CopyFrom(saved_gconf, imgservice->global_conf.GetAllocator());
            imgservice->on_switch_local_inode = saved_sw_hook;
            ASSERT_NE(dl_locked_img, nullptr);
            EXPECT_EQ(mock_dl_locked.open_calls, 1);
            EXPECT_EQ(mock_dl_locked.set_local_dir_calls, 0);
            delete dl_locked_img;
        }
        // Matching regular file opens locally without hitting remote.
        {
            std::ifstream src_in("/opt/overlaybd/baselayers/ext4_64", std::ios::binary);
            std::ofstream dst_out(dl_commit, std::ios::binary | std::ios::trunc);
            ASSERT_TRUE(src_in.good() && dst_out.good());
            dst_out << src_in.rdbuf();
            dst_out.close();
        }
        std::string ok_reopen_cfg =
            std::string(R"({"repoBlobUrl":"http://127.0.0.1:1/blobs","lowers":[{"dir":")") +
            dl_dir + R"(","digest":")" + real_ext4_sha + R"(","size":4096}]})";
        ImageFile *ok_reopen = imgservice->create_image_file_from_bytes(
            image_config_path.c_str(), ok_reopen_cfg, "ouc_reopen_ok_digest");
        ASSERT_NE(ok_reopen, nullptr);
        delete ok_reopen;
        // Symlink at overlaybd.commit must be rejected by O_NOFOLLOW even when
        // target digest matches.
        ::unlink(dl_commit.c_str());
        ASSERT_EQ(::symlink("/opt/overlaybd/baselayers/ext4_64", dl_commit.c_str()), 0);
        EXPECT_EQ(imgservice->create_image_file_from_bytes(
                      image_config_path.c_str(), ok_reopen_cfg, "ouc_reopen_sym_commit"),
                  nullptr);

        ::unlink(dl_commit.c_str());
        ::rmdir(dl_dir.c_str());
    }

    // 4i. Startup recovery must NOT follow a symlink journal, treat arbitrary
    //     JSON or RO config with empty upper as a snapshot record, or execute
    //     an undo record swapped after pre-lock; open_warpfile_rw() with a
    //     corrupt RW index must return nullptr safely.
    {
        const std::string foreign_json = "/tmp/overlaybd/ouc_foreign_journal_target.json";
        write_file(foreign_json, "{}");
        ::unlink(pending_j.c_str());
        ::unlink(undo_j.c_str());
        ASSERT_EQ(::symlink(foreign_json.c_str(), pending_j.c_str()), 0);
        errno = 0;
        EXPECT_EQ(imgservice->create_image_file(image_config_path.c_str(), "ouc_sym_journal"),
                  nullptr);
        EXPECT_EQ(errno, EINVAL);
        struct stat ljs = {};
        EXPECT_EQ(::lstat(pending_j.c_str(), &ljs), 0);
        EXPECT_TRUE(S_ISLNK(ljs.st_mode));
        ::unlink(pending_j.c_str());

        write_file(pending_j, R"({"unrelated":"json"})");
        errno = 0;
        EXPECT_EQ(imgservice->create_image_file(image_config_path.c_str(), "ouc_foreign_json"),
                  nullptr);
        EXPECT_EQ(errno, EINVAL);
        EXPECT_EQ(::access(pending_j.c_str(), F_OK), 0);
        ::unlink(pending_j.c_str());

        // RO config with empty "upper":{} must NOT be mistaken for a snapshot record.
        write_file(pending_j,
                   R"({"lowers":[{"file":"/opt/overlaybd/baselayers/ext4_64"}],"upper":{}})");
        errno = 0;
        EXPECT_EQ(imgservice->create_image_file(image_config_path.c_str(), "ouc_ro_empty_upper_j"),
                  nullptr);
        EXPECT_EQ(errno, EINVAL);
        EXPECT_EQ(::access(pending_j.c_str(), F_OK), 0);
        ::unlink(pending_j.c_str());
        ::unlink(foreign_json.c_str());

        // PrevalidatedUndo mismatch:
        // (1) Same content, DIFFERENT inode after pre-lock (actual file swap)
        //     must fail with EBUSY solely on inode identity, preserving files.
        const std::string swapped_move_src = "/tmp/overlaybd/ouc_swapped_undo_src.lsmt";
        const std::string undo_replacement = "/tmp/overlaybd/ouc_undo_replacement.tmp";
        write_file(swapped_move_src, "untouched-unprelocked-file");
        write_file(pending_j, "{}");
        std::string same_undo_body = d0 + "\n" + swapped_move_src + "\n";
        write_file(undo_j, same_undo_body);
        struct stat pj_st = {}, old_uj_st = {}, new_uj_st = {};
        ASSERT_EQ(::lstat(pending_j.c_str(), &pj_st), 0);
        ASSERT_EQ(::lstat(undo_j.c_str(), &old_uj_st), 0);
        // Keep old inode pinned so replacement gets a distinct st_ino.
        int pin_old_undo = ::open(undo_j.c_str(), O_RDONLY | O_CLOEXEC);
        ASSERT_GE(pin_old_undo, 0);
        write_file(undo_replacement, same_undo_body);
        ASSERT_EQ(::rename(undo_replacement.c_str(), undo_j.c_str()), 0);
        ASSERT_EQ(::lstat(undo_j.c_str(), &new_uj_st), 0);
        ASSERT_NE(new_uj_st.st_ino, old_uj_st.st_ino);
        ImageService::PrevalidatedUndo stale_prelock;
        stale_prelock.enforced = true;
        stale_prelock.has_pending = true;
        stale_prelock.has_undo = true;
        stale_prelock.has_pair = true;
        stale_prelock.pending_dev = static_cast<uint64_t>(pj_st.st_dev);
        stale_prelock.pending_ino = static_cast<uint64_t>(pj_st.st_ino);
        stale_prelock.undo_dev = static_cast<uint64_t>(old_uj_st.st_dev);
        stale_prelock.undo_ino = static_cast<uint64_t>(old_uj_st.st_ino);
        stale_prelock.recorded = d0;
        stale_prelock.move_to = swapped_move_src;
        errno = 0;
        EXPECT_EQ(imgservice->create_image_file_from_bytes(
                      image_config_path.c_str(), base_cfg, "ouc_swapped_undo_ino",
                      nullptr, &stale_prelock),
                  nullptr);
        EXPECT_EQ(errno, EBUSY);
        EXPECT_EQ(::access(swapped_move_src.c_str(), F_OK), 0);
        EXPECT_EQ(::access(pending_j.c_str(), F_OK), 0);
        EXPECT_EQ(::access(undo_j.c_str(), F_OK), 0);
        ::close(pin_old_undo);
        ::unlink(pending_j.c_str());

        // (2) Single undo appearing after pre-lock observed no journals must
        //     be rejected with EBUSY and NOT deleted.
        ImageService::PrevalidatedUndo empty_prelock;
        empty_prelock.enforced = true;
        empty_prelock.has_pending = false;
        empty_prelock.has_undo = false;
        empty_prelock.has_pair = false;
        errno = 0;
        EXPECT_EQ(imgservice->create_image_file_from_bytes(
                      image_config_path.c_str(), base_cfg, "ouc_new_single_undo",
                      nullptr, &empty_prelock),
                  nullptr);
        EXPECT_EQ(errno, EBUSY);
        EXPECT_EQ(::access(undo_j.c_str(), F_OK), 0);
        ::unlink(swapped_move_src.c_str());
        ::unlink(undo_j.c_str());

        const std::string bad_warp_idx = "/tmp/overlaybd/ouc_bad_warp.idx";
        const std::string bad_warp_dat = "/tmp/overlaybd/ouc_bad_warp.dat";
        write_file(bad_warp_idx, "short-corrupt-index");
        write_file(bad_warp_dat, "dummy");
        auto *widx = photon::fs::open_localfile_adaptor(bad_warp_idx.c_str(), O_RDWR, 0644);
        auto *wdat = photon::fs::open_localfile_adaptor(bad_warp_dat.c_str(), O_RDWR, 0644);
        ASSERT_NE(widx, nullptr);
        ASSERT_NE(wdat, nullptr);
        EXPECT_EQ(LSMT::open_warpfile_rw(widx, wdat, nullptr, false), nullptr);
        delete widx;
        delete wdat;
        ::unlink(bad_warp_idx.c_str());
        ::unlink(bad_warp_dat.c_str());
    }

    // 5. Lower RO lock hook returning EAGAIN must normalize to EBUSY and abort
    //    both plain lower open and gzipIndex lower open cleanly.
    const std::string fake_gz_idx = "/tmp/overlaybd/ouc_fake_gz.idx";
    write_file(fake_gz_idx, "not-a-real-gz-idx");
    struct stat gz_st = {};
    ASSERT_EQ(::stat(fake_gz_idx.c_str(), &gz_st), 0);
    static uint64_t g_blocked_ro_dev = 0;
    static uint64_t g_blocked_ro_ino = 0;
    auto saved_ro_hook = imgservice->on_switch_local_inode;

    // 5a. Plain local lower locked (hook returns -1 with EAGAIN -> EBUSY).
    struct stat base_st = {};
    ASSERT_EQ(::stat("/opt/overlaybd/baselayers/ext4_64", &base_st), 0);
    g_blocked_ro_dev = static_cast<uint64_t>(base_st.st_dev);
    g_blocked_ro_ino = static_cast<uint64_t>(base_st.st_ino);
    imgservice->on_switch_local_inode = [](uint64_t dev, uint64_t ino) -> int {
        if (dev == g_blocked_ro_dev && ino == g_blocked_ro_ino) {
            errno = EAGAIN;
            return -1;
        }
        return ::open("/dev/null", O_RDONLY | O_CLOEXEC);
    };
    errno = 0;
    EXPECT_EQ(imgservice->create_image_file_from_bytes(
                  image_config_path.c_str(),
                  R"({"lowers":[{"file":"/opt/overlaybd/baselayers/ext4_64"}]})",
                  "ouc_ro_locked"),
              nullptr);
    EXPECT_EQ(errno, EBUSY);

    // 5b. gzipIndex locked -> open_lowers must fail with EBUSY (not treat file!=null as ok).
    g_blocked_ro_dev = static_cast<uint64_t>(gz_st.st_dev);
    g_blocked_ro_ino = static_cast<uint64_t>(gz_st.st_ino);
    errno = 0;
    EXPECT_EQ(imgservice->create_image_file_from_bytes(
                  image_config_path.c_str(),
                  R"({"lowers":[{"file":"/opt/overlaybd/baselayers/ext4_64","gzipIndex":"/tmp/overlaybd/ouc_fake_gz.idx"}]})",
                  "ouc_gz_locked"),
              nullptr);
    EXPECT_EQ(errno, EBUSY);
    imgservice->on_switch_local_inode = saved_ro_hook;
    ::unlink(fake_gz_idx.c_str());

    // 5c. Rollback ESTALE preservation with pre-existing empty upper
    //     (created_upper == false): rename common ancestor dir inside
    //     before_commit so dirfd reverse rename succeeds while old data_path
    //     verification fails -> rollback must run once, preserve both journals,
    //     and return exact errno == ESTALE (never overwritten by ENOENT or
    //     upper_guard destructor).
    {
        const std::string anc_dir = "/tmp/overlaybd/ouc_anc_estale";
        const std::string anc_moved = "/tmp/overlaybd/ouc_anc_estale_moved";
        const std::string anc_src = anc_dir + "/src";
        const std::string anc_dst = anc_dir + "/dst";
        const std::string anc_u0_d = anc_src + "/u0.data";
        const std::string anc_u0_i = anc_src + "/u0.index";
        const std::string anc_u1_d = "/tmp/overlaybd/ouc_anc_u1.data";
        const std::string anc_u1_i = "/tmp/overlaybd/ouc_anc_u1.index";
        const std::string anc_move = anc_dst + "/sealed.lsmt";
        const std::string anc_cfg_path = "/tmp/overlaybd/ouc_anc_cfg.json";
        const std::string anc_pending = anc_cfg_path + ".snapshot";
        const std::string anc_undo = anc_cfg_path + ".snapshot.undo";
        for (const auto &p : {anc_u0_d, anc_u0_i, anc_u1_d, anc_u1_i, anc_move,
                              anc_moved + "/src/u0.data", anc_moved + "/src/u0.index",
                              anc_moved + "/dst/sealed.lsmt", anc_cfg_path, anc_pending,
                              anc_undo})
            ::unlink(p.c_str());
        ::rmdir((anc_moved + "/src").c_str());
        ::rmdir((anc_moved + "/dst").c_str());
        ::rmdir(anc_moved.c_str());
        ::rmdir(anc_src.c_str());
        ::rmdir(anc_dst.c_str());
        ::rmdir(anc_dir.c_str());
        ASSERT_EQ(::mkdir(anc_dir.c_str(), 0755), 0);
        ASSERT_EQ(::mkdir(anc_src.c_str(), 0755), 0);
        ASSERT_EQ(::mkdir(anc_dst.c_str(), 0755), 0);
        create_file_rw(anc_u0_d.c_str(), anc_u0_i.c_str());
        // Pre-create empty new upper so created_upper == false during snapshot.
        create_file_rw(anc_u1_d.c_str(), anc_u1_i.c_str());
        std::string anc_base_cfg =
            std::string(R"({"lowers":[{"file":"/opt/overlaybd/baselayers/ext4_64"}],"upper":{"data":")") +
            anc_u0_d + R"(","index":")" + anc_u0_i + R"("}})";
        write_file(anc_cfg_path, anc_base_cfg);
        ImageFile *anc_img = imgservice->create_image_file(anc_cfg_path.c_str(), "ouc_anc_estale");
        ASSERT_NE(anc_img, nullptr);
        std::string anc_snap_req =
            std::string(R"({"lowers":[{"file":"/opt/overlaybd/baselayers/ext4_64"},{"file":")") +
            anc_move + R"("}],"upper":{"data":")" + anc_u1_d + R"(","index":")" + anc_u1_i +
            R"("}})";
        bool anc_renamed = false;
        errno = 0;
        int sr = anc_img->create_snapshot_from_bytes(
            anc_snap_req, [&](const ImageFile::SnapshotCommitInfo &) -> int {
                anc_renamed = (::rename(anc_dir.c_str(), anc_moved.c_str()) == 0);
                return anc_renamed ? 0 : -1;
            });
        int snap_errno = errno;
        EXPECT_TRUE(anc_renamed);
        EXPECT_EQ(sr, -1);
        EXPECT_EQ(snap_errno, ESTALE);
        EXPECT_EQ(::access(anc_pending.c_str(), F_OK), 0);
        EXPECT_EQ(::access(anc_undo.c_str(), F_OK), 0);
        EXPECT_EQ(::access((anc_moved + "/src/u0.data").c_str(), F_OK), 0);
        EXPECT_NE(::access((anc_moved + "/dst/sealed.lsmt").c_str(), F_OK), 0);
        delete anc_img;
        for (const auto &p : {anc_moved + "/src/u0.data", anc_moved + "/src/u0.index",
                              anc_moved + "/dst/sealed.lsmt", anc_u1_d, anc_u1_i,
                              anc_cfg_path, anc_pending, anc_undo})
            ::unlink(p.c_str());
        ::rmdir((anc_moved + "/src").c_str());
        ::rmdir((anc_moved + "/dst").c_str());
        ::rmdir(anc_moved.c_str());
        ::rmdir(anc_src.c_str());
        ::rmdir(anc_dst.c_str());
        ::rmdir(anc_dir.c_str());
    }

    // 5d. Newly published upper stage record acquires on_lock_result_inode
    //     BEFORE linkat() publishes it, and refuses creation with EBUSY if
    //     the lock hook denies it; also verify nonexistent stage_path alias
    //     via a symlinked parent dir is rejected with EINVAL without creating
    //     an empty file on disk, and move_to == new_stage is rejected BEFORE
    //     creating the new upper.
    {
        const std::string st_lock_d = "/tmp/overlaybd/ouc_st_lock.data";
        const std::string st_lock_i = "/tmp/overlaybd/ouc_st_lock.index";
        const std::string st_lock_rec = image_upper_stage_record_path(st_lock_d, st_lock_i);
        ::unlink(st_lock_d.c_str());
        ::unlink(st_lock_i.c_str());
        ::unlink(st_lock_rec.c_str());
        std::string st_lock_cfg =
            std::string(R"({"lowers":[{"file":"/opt/overlaybd/baselayers/ext4_64"}],"upper":{"data":")") +
            st_lock_d + R"(","index":")" + st_lock_i +
            R"(","createIfMissing":true,"vsize":1}})";
        auto saved_ino_hook = imgservice->on_lock_result_inode;
        bool stage_absent_at_lock = false;
        int stage_lock_calls = 0;
        imgservice->on_lock_result_inode = [&](uint64_t, uint64_t) -> int {
            ++stage_lock_calls;
            stage_absent_at_lock = (::access(st_lock_rec.c_str(), F_OK) != 0);
            errno = EBUSY;
            return -1;
        };
        errno = 0;
        EXPECT_EQ(imgservice->create_image_file_from_bytes(
                      image_config_path.c_str(), st_lock_cfg, "ouc_stage_lock_deny"),
                  nullptr);
        EXPECT_EQ(errno, EBUSY);
        EXPECT_EQ(stage_lock_calls, 1);
        EXPECT_TRUE(stage_absent_at_lock);
        EXPECT_NE(::access(st_lock_rec.c_str(), F_OK), 0);
        EXPECT_NE(::access(st_lock_d.c_str(), F_OK), 0);
        EXPECT_NE(::access(st_lock_i.c_str(), F_OK), 0);

        // Allow lock: must lock BEFORE publish and release after unlink.
        stage_lock_calls = 0;
        stage_absent_at_lock = false;
        imgservice->on_lock_result_inode = [&](uint64_t, uint64_t) -> int {
            ++stage_lock_calls;
            stage_absent_at_lock = (::access(st_lock_rec.c_str(), F_OK) != 0);
            return ::open("/dev/null", O_RDONLY | O_CLOEXEC);
        };
        ImageFile *st_ok = imgservice->create_image_file_from_bytes(
            image_config_path.c_str(), st_lock_cfg, "ouc_stage_lock_ok");
        ASSERT_NE(st_ok, nullptr);
        EXPECT_EQ(stage_lock_calls, 1);
        EXPECT_TRUE(stage_absent_at_lock);
        EXPECT_NE(::access(st_lock_rec.c_str(), F_OK), 0);
        imgservice->on_lock_result_inode = saved_ino_hook;

        // move_to colliding with new upper's stage_path must be rejected with
        // EINVAL before creating the new upper files.
        const std::string mv_new_d = "/tmp/overlaybd/ouc_mv_new.data";
        const std::string mv_new_i = "/tmp/overlaybd/ouc_mv_new.index";
        const std::string mv_new_stage = image_upper_stage_record_path(mv_new_d, mv_new_i);
        ::unlink(mv_new_d.c_str());
        ::unlink(mv_new_i.c_str());
        ::unlink(mv_new_stage.c_str());
        std::string mv_stage_req =
            std::string(R"({"lowers":[{"file":"/opt/overlaybd/baselayers/ext4_64"},{"file":")") +
            mv_new_stage + R"("}],"upper":{"data":")" + mv_new_d + R"(","index":")" + mv_new_i +
            R"(","createIfMissing":true}})";
        errno = 0;
        EXPECT_EQ(st_ok->create_snapshot_from_bytes(mv_stage_req), -1);
        EXPECT_EQ(errno, EINVAL);
        EXPECT_NE(::access(mv_new_d.c_str(), F_OK), 0);
        EXPECT_NE(::access(mv_new_i.c_str(), F_OK), 0);
        EXPECT_NE(::access(mv_new_stage.c_str(), F_OK), 0);
        delete st_ok;
        ::unlink(st_lock_d.c_str());
        ::unlink(st_lock_i.c_str());

        // Non-existent stage_path aliased through a symlinked parent dir must
        // be caught BEFORE openat(O_CREAT) leaves an empty stage record behind.
        const std::string al_real = "/tmp/overlaybd/ouc_stage_al_real";
        const std::string al_sym = "/tmp/overlaybd/ouc_stage_al_sym";
        ::unlink(al_sym.c_str());
        ::rmdir(al_real.c_str());
        ASSERT_EQ(::mkdir(al_real.c_str(), 0755), 0);
        ASSERT_EQ(::symlink(al_real.c_str(), al_sym.c_str()), 0);
        const std::string al_d = al_real + "/u.data";
        const std::string al_i = al_real + "/u.index";
        const std::string al_stage = image_upper_stage_record_path(al_d, al_i);
        const std::string al_stage_base = al_stage.substr(al_stage.find_last_of('/') + 1);
        const std::string al_res_via_sym = al_sym + "/" + al_stage_base;
        std::string al_cfg =
            std::string(R"({"lowers":[{"file":"/opt/overlaybd/baselayers/ext4_64"}],"upper":{"data":")") +
            al_d + R"(","index":")" + al_i +
            R"(","createIfMissing":true,"vsize":1},"resultFile":")" + al_res_via_sym + R"("})";
        errno = 0;
        EXPECT_EQ(imgservice->create_image_file_from_bytes(
                      image_config_path.c_str(), al_cfg, "ouc_stage_alias_nonexist"),
                  nullptr);
        EXPECT_EQ(errno, EINVAL);
        EXPECT_NE(::access(al_stage.c_str(), F_OK), 0);
        ::unlink(al_sym.c_str());
        ::rmdir(al_real.c_str());
    }

    // 5e. Pure ImageService RW journal recovery locks existing .snapshot and
    //     .snapshot.undo inodes via on_lock_result_inode when expected_undo is
    //     not pre-enforced, refusing with EBUSY and preserving journals on lock
    //     contention.
    {
        create_file_rw(d0.c_str(), i0.c_str());
        write_file(image_config_path, base_cfg);
        write_file(pending_j, "{}");
        struct stat pj_st = {};
        ASSERT_EQ(::lstat(pending_j.c_str(), &pj_st), 0);
        auto saved_ino_hook = imgservice->on_lock_result_inode;
        uint64_t seen_dev = 0, seen_ino = 0;
        imgservice->on_lock_result_inode = [&](uint64_t dev, uint64_t ino) -> int {
            seen_dev = dev;
            seen_ino = ino;
            errno = EBUSY;
            return -1;
        };
        errno = 0;
        EXPECT_EQ(imgservice->create_image_file(image_config_path.c_str(), "ouc_rw_jlock_busy"),
                  nullptr);
        EXPECT_EQ(errno, EBUSY);
        EXPECT_EQ(seen_dev, static_cast<uint64_t>(pj_st.st_dev));
        EXPECT_EQ(seen_ino, static_cast<uint64_t>(pj_st.st_ino));
        EXPECT_EQ(::access(pending_j.c_str(), F_OK), 0);
        imgservice->on_lock_result_inode = saved_ino_hook;
        ::unlink(pending_j.c_str());
    }

    for (const auto &p : {sp_sealed, sp_idx, res_target, d0, i0, d1, i1, d2, i2,
                          d0_away, dst_race, dst_ok, st_d, st_i, st_tmp_i, valid_tmp_d,
                          valid_tmp_i, stage_rec, pending_j, undo_j})
        ::unlink(p.c_str());
}

int main(int argc, char** argv) {
    photon::init(photon::INIT_EVENT_DEFAULT, photon::INIT_IO_DEFAULT);
    DEFER(photon::fini(););
    ::testing::InitGoogleTest(&argc, argv);
    auto ret = RUN_ALL_TESTS();
    return ret;
}
