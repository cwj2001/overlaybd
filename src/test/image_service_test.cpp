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
#include <photon/fs/forwardfs.h>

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
#include "../tools/comm_func.h"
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

namespace {
class FailCreateIOFile : public photon::fs::ForwardFile_Ownership {
public:
    bool fail_write = false;
    bool short_write = false;
    bool fail_truncate = false;
    bool fail_pread = false;

    explicit FailCreateIOFile(photon::fs::IFile *file)
        : photon::fs::ForwardFile_Ownership(file, true) {}

    ssize_t pread(void *buf, size_t count, off_t offset) override {
        if (fail_pread) {
            errno = EIO;
            return -1;
        }
        return m_file->pread(buf, count, offset);
    }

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
        if (fail_truncate) {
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

    // recover_sparse_rw_tail must fail with EIO when reading header fails, so
    // pending-snapshot recovery does not drop .snapshot on I/O errors.
    {
        FailCreateIOFile fdata(photon::fs::open_localfile_adaptor(
            data_path.c_str(), O_RDWR | O_CREAT | O_TRUNC, 0600));
        ASSERT_EQ(fdata.ftruncate(4096), 0);
        fdata.fail_pread = true;
        errno = 0;
        int r = LSMT::recover_sparse_rw_tail(&fdata);
        int saved = errno;
        EXPECT_EQ(r, -1);
        EXPECT_EQ(saved, EIO);
    }

    ::unlink(data_path.c_str());
    ::unlink(index_path.c_str());
}

TEST_F(CreateSnapshotTest, empty_upper_chain_and_invalid_errno) {
    const std::string base = "/tmp/overlaybd/snap_chain_";
    const std::string data0 = base + "data0.lsmt";
    const std::string index0 = base + "index0.lsmt";
    const std::string data1 = base + "data1.lsmt";
    const std::string index1 = base + "index1.lsmt";
    const std::string data2 = base + "data2.lsmt";
    const std::string index2 = base + "index2.lsmt";
    const std::string cfg_path = base + "cfg.json";
    const std::string new_cfg = base + "new_cfg.json";
    const std::string ro_cfg = base + "ro_cfg.json";
    const std::string upper_only_cfg = base + "upper_only.json";
    const std::string uo_data = base + "uo_data.lsmt";
    const std::string uo_index = base + "uo_index.lsmt";

    auto cleanup = [&]() {
        for (const auto &p : {data0, index0, data1, index1, data2, index2, cfg_path, new_cfg,
                              ro_cfg, upper_only_cfg, uo_data, uo_index, cfg_path + ".snapshot",
                              cfg_path + ".snapshot.undo"}) {
            ::unlink(p.c_str());
        }
    };
    cleanup();
    DEFER(cleanup());

    // 1. Upper-only device rejects snapshot with EINVAL.
    write_file(upper_only_cfg, R"({
        "lowers": [],
        "upper": {
            "data": "/tmp/overlaybd/snap_chain_uo_data.lsmt",
            "index": "/tmp/overlaybd/snap_chain_uo_index.lsmt",
            "createIfMissing": true,
            "vsize": 1
        }
    })");
    auto *uo_img = imgservice->create_image_file(upper_only_cfg.c_str(), "");
    ASSERT_NE(uo_img, nullptr);
    DEFER(delete uo_img);
    errno = 0;
    EXPECT_EQ(uo_img->create_snapshot(new_cfg.c_str()), -1);
    EXPECT_EQ(errno, EINVAL);

    // 2. Empty upper layer snapshot -> write -> chained 2nd snapshot -> reopen RO chain.
    create_file_rw(data0.c_str(), index0.c_str());
    write_file(cfg_path, R"({
        "lowers": [
            {"file": "/opt/overlaybd/baselayers/ext4_64"}
        ],
        "upper": {
            "data": "/tmp/overlaybd/snap_chain_data0.lsmt",
            "index": "/tmp/overlaybd/snap_chain_index0.lsmt"
        }
    })");
    auto *img = imgservice->create_image_file(cfg_path.c_str(), "");
    ASSERT_NE(img, nullptr);

    // Reject upper aliasing an existing lower with EINVAL.
    write_file(new_cfg, R"({
        "lowers": [
            {"file": "/opt/overlaybd/baselayers/ext4_64"},
            {"file": "/tmp/overlaybd/snap_chain_data0.lsmt"}
        ],
        "upper": {
            "data": "/opt/overlaybd/baselayers/ext4_64",
            "index": "/tmp/overlaybd/snap_chain_index1.lsmt",
            "createIfMissing": true
        }
    })");
    errno = 0;
    EXPECT_EQ(img->create_snapshot(new_cfg.c_str()), -1);
    EXPECT_EQ(errno, EINVAL);

    // Snapshot 1 with zero writes to upper0 (empty sealed layer).
    write_file(new_cfg, R"({
        "lowers": [
            {"file": "/opt/overlaybd/baselayers/ext4_64"},
            {"file": "/tmp/overlaybd/snap_chain_data0.lsmt"}
        ],
        "upper": {
            "data": "/tmp/overlaybd/snap_chain_data1.lsmt",
            "index": "/tmp/overlaybd/snap_chain_index1.lsmt",
            "createIfMissing": true
        }
    })");
    ASSERT_EQ(img->create_snapshot(new_cfg.c_str()), 0);

    // Write unique block to upper1 and take snapshot 2.
    const size_t len = 4096;
    ALIGNED_MEM4K(wbuf, len);
    memset(wbuf, 0x5a, len);
    ASSERT_EQ(PWRITEV_SINGLE(img, wbuf, len, 0), (ssize_t)len);

    write_file(new_cfg, R"({
        "lowers": [
            {"file": "/opt/overlaybd/baselayers/ext4_64"},
            {"file": "/tmp/overlaybd/snap_chain_data0.lsmt"},
            {"file": "/tmp/overlaybd/snap_chain_data1.lsmt"}
        ],
        "upper": {
            "data": "/tmp/overlaybd/snap_chain_data2.lsmt",
            "index": "/tmp/overlaybd/snap_chain_index2.lsmt",
            "createIfMissing": true
        }
    })");
    ASSERT_EQ(img->create_snapshot(new_cfg.c_str()), 0);
    delete img;

    // Reopen RO config spanning empty sealed data0 + written sealed data1.
    write_file(ro_cfg, R"({
        "lowers": [
            {"file": "/opt/overlaybd/baselayers/ext4_64"},
            {"file": "/tmp/overlaybd/snap_chain_data0.lsmt"},
            {"file": "/tmp/overlaybd/snap_chain_data1.lsmt"}
        ]
    })");
    auto *ro_img = imgservice->create_image_file(ro_cfg.c_str(), "");
    ASSERT_NE(ro_img, nullptr);
    DEFER(delete ro_img);
    ALIGNED_MEM4K(rbuf, len);
    ASSERT_EQ(PREADV_SINGLE(ro_img, rbuf, len, 0), (ssize_t)len);
    EXPECT_EQ(memcmp(rbuf, wbuf, len), 0);
}

TEST_F(CreateSnapshotTest, rejects_alias_and_mismatched_upper_vsize) {
    const std::string base = "/tmp/overlaybd/snap_alias_";
    const std::string data0 = base + "data0.lsmt";
    const std::string index0 = base + "index0.lsmt";
    const std::string data1 = base + "data1.lsmt";
    const std::string index1 = base + "index1.lsmt";
    const std::string sym_data0 = base + "sym_data0.lsmt";
    const std::string hard_data0 = base + "hard_data0.lsmt";
    const std::string dangling = base + "dangling.lsmt";
    const std::string dir_link = base + "dirlink";
    const std::string moved = base + "moved.lsmt";
    const std::string bad_append_data = base + "bad_append.data";
    const std::string bad_append_index = base + "bad_append.index";
    const std::string bad_hybrid_data = base + "bad_hybrid.data";
    const std::string bad_hybrid_index = base + "bad_hybrid.index";
    const std::string nonempty_data = base + "nonempty.data";
    const std::string nonempty_index = base + "nonempty.index";
    const std::string lower_target = base + "lower_target.raw";
    const std::string target_cfg = base + "target_active.json";
    const std::string cfg_path = base + "active.json";
    const std::string new_cfg = base + "new.json";

    auto cleanup = [&]() {
        for (const auto &p :
             {data0, index0, data1, index1, sym_data0, hard_data0, dangling, dir_link, moved,
              bad_append_data, bad_append_index, bad_hybrid_data, bad_hybrid_index,
              nonempty_data, nonempty_index, lower_target, target_cfg, cfg_path, new_cfg,
              cfg_path + ".snapshot", cfg_path + ".snapshot.undo",
              target_cfg + ".snapshot", target_cfg + ".snapshot.undo"}) {
            ::unlink(p.c_str());
        }
    };
    cleanup();
    DEFER(cleanup());

    create_file_rw(data0.c_str(), index0.c_str());
    ASSERT_EQ(::symlink(data0.c_str(), sym_data0.c_str()), 0);
    ASSERT_EQ(::link(data0.c_str(), hard_data0.c_str()), 0);
    ASSERT_EQ(::symlink("/tmp/overlaybd/nonexistent_target.lsmt", dangling.c_str()), 0);
    ASSERT_EQ(::symlink("/tmp/overlaybd", dir_link.c_str()), 0);

    auto create_custom_rw = [](const std::string &d, const std::string &idx, uint64_t vsize,
                               LSMT::RWType rw_type) {
        auto *fdata = photon::fs::open_localfile_adaptor(d.c_str(), O_RDWR | O_CREAT | O_TRUNC,
                                                         S_IRWXU);
        auto *findex = photon::fs::open_localfile_adaptor(idx.c_str(), O_RDWR | O_CREAT | O_TRUNC,
                                                          S_IRWXU);
        LSMT::LayerInfo args(fdata, findex);
        args.rw_type = rw_type;
        args.virtual_size = vsize;
        auto *f = LSMT::create_file_rw(args, true);
        ASSERT_NE(f, nullptr);
        delete f;
    };
    create_custom_rw(bad_append_data, bad_append_index, 128ULL << 20, LSMT::RWType::Append);
    create_custom_rw(bad_hybrid_data, bad_hybrid_index, 128ULL << 20, LSMT::RWType::Hybrid);

    // Pre-created Append upper of matching size (64 MiB) that already has a written mapping.
    {
        auto *fdata = photon::fs::open_localfile_adaptor(nonempty_data.c_str(),
                                                         O_RDWR | O_CREAT | O_TRUNC, S_IRWXU);
        auto *findex = photon::fs::open_localfile_adaptor(nonempty_index.c_str(),
                                                          O_RDWR | O_CREAT | O_TRUNC, S_IRWXU);
        LSMT::LayerInfo args(fdata, findex);
        args.rw_type = LSMT::RWType::Append;
        args.virtual_size = 64ULL << 20;
        auto *f = LSMT::create_file_rw(args, true);
        ASSERT_NE(f, nullptr);
        ALIGNED_MEM4K(dirty, 4096);
        memset(dirty, 0xee, 4096);
        ASSERT_EQ(f->pwrite(dirty, 4096, 0), 4096);
        delete f;
    }

    write_file(cfg_path, R"({
        "lowers": [{"file": "/opt/overlaybd/baselayers/ext4_64"}],
        "upper": {
            "data": "/tmp/overlaybd/snap_alias_data0.lsmt",
            "index": "/tmp/overlaybd/snap_alias_index0.lsmt"
        }
    })");
    auto *img = imgservice->create_image_file(cfg_path.c_str(), "");
    ASSERT_NE(img, nullptr);
    DEFER(delete img);

    const size_t len = 4096;
    ALIGNED_MEM4K(wbuf, len);
    memset(wbuf, 0x33, len);
    ASSERT_EQ(PWRITEV_SINGLE(img, wbuf, len, 0), (ssize_t)len);

    auto expect_einval = [&](const std::string &json_cfg) {
        write_file(new_cfg, json_cfg);
        errno = 0;
        EXPECT_EQ(img->create_snapshot(new_cfg.c_str()), -1);
        EXPECT_EQ(errno, EINVAL);
        EXPECT_NE(::access((cfg_path + ".snapshot").c_str(), F_OK), 0);
    };

    // Symlink to old upper data (in-place seal).
    expect_einval(R"({
        "lowers": [
            {"file": "/opt/overlaybd/baselayers/ext4_64"},
            {"file": "/tmp/overlaybd/snap_alias_data0.lsmt"}
        ],
        "upper": {
            "data": "/tmp/overlaybd/snap_alias_sym_data0.lsmt",
            "index": "/tmp/overlaybd/snap_alias_index1.lsmt"
        }
    })");

    // Hardlink to old upper data (in-place seal).
    expect_einval(R"({
        "lowers": [
            {"file": "/opt/overlaybd/baselayers/ext4_64"},
            {"file": "/tmp/overlaybd/snap_alias_data0.lsmt"}
        ],
        "upper": {
            "data": "/tmp/overlaybd/snap_alias_hard_data0.lsmt",
            "index": "/tmp/overlaybd/snap_alias_index1.lsmt"
        }
    })");

    // Dangling symlink as new upper data.
    expect_einval(R"({
        "lowers": [
            {"file": "/opt/overlaybd/baselayers/ext4_64"},
            {"file": "/tmp/overlaybd/snap_alias_data0.lsmt"}
        ],
        "upper": {
            "data": "/tmp/overlaybd/snap_alias_dangling.lsmt",
            "index": "/tmp/overlaybd/snap_alias_index1.lsmt",
            "createIfMissing": true
        }
    })");

    // Uncreated new upper aliasing move target through symlinked parent directory.
    expect_einval(R"({
        "lowers": [
            {"file": "/opt/overlaybd/baselayers/ext4_64"},
            {"file": "/tmp/overlaybd/snap_alias_moved.lsmt"}
        ],
        "upper": {
            "data": "/tmp/overlaybd/snap_alias_dirlink/snap_alias_moved.lsmt",
            "index": "/tmp/overlaybd/snap_alias_index1.lsmt",
            "createIfMissing": true
        }
    })");

    // Pre-created Append upper with mismatched virtual size (128 MiB vs 64 MiB).
    expect_einval(R"({
        "lowers": [
            {"file": "/opt/overlaybd/baselayers/ext4_64"},
            {"file": "/tmp/overlaybd/snap_alias_data0.lsmt"}
        ],
        "upper": {
            "data": "/tmp/overlaybd/snap_alias_bad_append.data",
            "index": "/tmp/overlaybd/snap_alias_bad_append.index"
        }
    })");

    // Pre-created Hybrid upper with mismatched virtual size (128 MiB vs 64 MiB).
    expect_einval(R"({
        "lowers": [
            {"file": "/opt/overlaybd/baselayers/ext4_64"},
            {"file": "/tmp/overlaybd/snap_alias_data0.lsmt"}
        ],
        "upper": {
            "data": "/tmp/overlaybd/snap_alias_bad_hybrid.data",
            "index": "/tmp/overlaybd/snap_alias_bad_hybrid.index"
        }
    })");

    // Pre-created Append upper with existing mappings must be rejected with EINVAL.
    expect_einval(R"({
        "lowers": [
            {"file": "/opt/overlaybd/baselayers/ext4_64"},
            {"file": "/tmp/overlaybd/snap_alias_data0.lsmt"}
        ],
        "upper": {
            "data": "/tmp/overlaybd/snap_alias_nonempty.data",
            "index": "/tmp/overlaybd/snap_alias_nonempty.index"
        }
    })");

    // Empty last lower ({}) or missing upper.data/index must be rejected with EINVAL before touching disk.
    expect_einval(R"({
        "lowers": [
            {"file": "/opt/overlaybd/baselayers/ext4_64"},
            {}
        ],
        "upper": {
            "data": "/tmp/overlaybd/snap_alias_data1.lsmt",
            "index": "/tmp/overlaybd/snap_alias_index1.lsmt",
            "createIfMissing": true
        }
    })");
    EXPECT_NE(::access(data1.c_str(), F_OK), 0);
    expect_einval(R"({
        "lowers": [
            {"file": "/opt/overlaybd/baselayers/ext4_64"},
            {"file": "/tmp/overlaybd/snap_alias_data0.lsmt"}
        ],
        "upper": {
            "data": "",
            "index": "/tmp/overlaybd/snap_alias_index1.lsmt"
        }
    })");

    // Running device remains intact and readable after all rejected attempts.
    ALIGNED_MEM4K(rbuf, len);
    ASSERT_EQ(PREADV_SINGLE(img, rbuf, len, 0), (ssize_t)len);
    EXPECT_EQ(memcmp(rbuf, wbuf, len), 0);

    // Alias against lower.targetFile must also be rejected with EINVAL.
    write_file(lower_target, std::string(4096, '\x11'));
    create_file_rw(data1.c_str(), index1.c_str());
    write_file(target_cfg, R"({
        "lowers": [
            {
                "file": "/opt/overlaybd/baselayers/ext4_64",
                "targetFile": "/tmp/overlaybd/snap_alias_lower_target.raw"
            }
        ],
        "upper": {
            "data": "/tmp/overlaybd/snap_alias_data1.lsmt",
            "index": "/tmp/overlaybd/snap_alias_index1.lsmt"
        }
    })");
    auto *target_img = imgservice->create_image_file(target_cfg.c_str(), "");
    ASSERT_NE(target_img, nullptr);
    DEFER(delete target_img);
    write_file(new_cfg, R"({
        "lowers": [
            {
                "file": "/opt/overlaybd/baselayers/ext4_64",
                "targetFile": "/tmp/overlaybd/snap_alias_lower_target.raw"
            },
            {"file": "/tmp/overlaybd/snap_alias_data1.lsmt"}
        ],
        "upper": {
            "data": "/tmp/overlaybd/snap_alias_moved.lsmt",
            "index": "/tmp/overlaybd/snap_alias_lower_target.raw",
            "createIfMissing": true
        }
    })");
    errno = 0;
    EXPECT_EQ(target_img->create_snapshot(new_cfg.c_str()), -1);
    EXPECT_EQ(errno, EINVAL);
    EXPECT_EQ(::access(lower_target.c_str(), F_OK), 0);
}

TEST_F(CreateSnapshotTest, ro_index_size_limit) {
    const std::string base = "/tmp/overlaybd/snap_idxlim_";
    const std::string base_data = base + "base.data";
    const std::string base_index = base + "base.index";
    const std::string data_over = base + "over.data";
    const std::string index_over = base + "over.index";
    const std::string data_exact = base + "exact.data";
    const std::string index_exact = base + "exact.index";
    const std::string data_next = base + "next.data";
    const std::string index_next = base + "next.index";
    const std::string cfg_over = base + "over.json";
    const std::string cfg_exact = base + "exact.json";
    const std::string new_cfg = base + "new.json";

    auto cleanup = [&]() {
        for (const auto &p : {base_data, base_index, data_over, index_over, data_exact,
                              index_exact, data_next, index_next, cfg_over, cfg_exact, new_cfg,
                              cfg_over + ".snapshot", cfg_exact + ".snapshot"}) {
            ::unlink(p.c_str());
        }
    };
    cleanup();
    DEFER(cleanup());

    const uint64_t vsize = 2ULL << 30; // 2 GiB fits > 1,000,001 non-adjacent 512B mappings
    {
        auto *fdata = photon::fs::open_localfile_adaptor(base_data.c_str(),
                                                         O_RDWR | O_CREAT | O_TRUNC, S_IRWXU);
        auto *findex = photon::fs::open_localfile_adaptor(base_index.c_str(),
                                                          O_RDWR | O_CREAT | O_TRUNC, S_IRWXU);
        LSMT::LayerInfo args(fdata, findex);
        args.virtual_size = vsize;
        auto *f = LSMT::create_file_rw(args, true);
        ASSERT_NE(f, nullptr);
        ASSERT_EQ(f->close_seal(), 0);
        delete f;
    }

    auto make_upper_with_entries = [&](const std::string &dpath, const std::string &ipath,
                                       size_t entry_count) {
        auto *fdata = photon::fs::open_localfile_adaptor(dpath.c_str(),
                                                         O_RDWR | O_CREAT | O_TRUNC, S_IRWXU);
        auto *findex = photon::fs::open_localfile_adaptor(ipath.c_str(),
                                                          O_RDWR | O_CREAT | O_TRUNC, S_IRWXU);
        LSMT::LayerInfo args(fdata, findex);
        args.virtual_size = vsize;
        auto *f = LSMT::create_file_rw(args, true);
        ASSERT_NE(f, nullptr);
        delete f;

        // Write a 4 KiB payload block at data offset 4096 (moffset = 8 in 512B sectors).
        int dfd = ::open(dpath.c_str(), O_RDWR);
        ASSERT_GE(dfd, 0);
        std::vector<char> block(4096, static_cast<char>(0xab));
        ASSERT_EQ(::pwrite(dfd, block.data(), block.size(), 4096), (ssize_t)block.size());
        ::close(dfd);

        // Append entry_count non-adjacent 512B mappings pointing to moffset = 8.
        int ifd = ::open(ipath.c_str(), O_RDWR);
        ASSERT_GE(ifd, 0);
        std::vector<LSMT::SegmentMapping> entries(entry_count);
        for (size_t i = 0; i < entry_count; i++) {
            entries[i] = LSMT::SegmentMapping(i * 2, 1, 8);
        }
        const char *ptr = reinterpret_cast<const char *>(entries.data());
        size_t total = entries.size() * sizeof(LSMT::SegmentMapping);
        size_t written = 0;
        while (written < total) {
            ssize_t n = ::pwrite(ifd, ptr + written, total - written,
                                 static_cast<off_t>(4096 + written));
            ASSERT_GT(n, 0);
            written += static_cast<size_t>(n);
        }
        ::close(ifd);
    };

    // 1. Over limit (MAX_LSMT_RO_INDEX_SIZE + 1): snapshot rejected with EFBIG, device stays usable.
    make_upper_with_entries(data_over, index_over, LSMT::MAX_LSMT_RO_INDEX_SIZE + 1);
    write_file(cfg_over, R"({
        "lowers": [{"file": "/tmp/overlaybd/snap_idxlim_base.data"}],
        "upper": {
            "data": "/tmp/overlaybd/snap_idxlim_over.data",
            "index": "/tmp/overlaybd/snap_idxlim_over.index"
        }
    })");
    write_file(new_cfg, R"({
        "lowers": [
            {"file": "/tmp/overlaybd/snap_idxlim_base.data"},
            {"file": "/tmp/overlaybd/snap_idxlim_over.data"}
        ],
        "upper": {
            "data": "/tmp/overlaybd/snap_idxlim_next.data",
            "index": "/tmp/overlaybd/snap_idxlim_next.index",
            "createIfMissing": true
        }
    })");
    {
        auto *img = imgservice->create_image_file(cfg_over.c_str(), "");
        ASSERT_NE(img, nullptr);
        DEFER(delete img);
        errno = 0;
        EXPECT_EQ(img->create_snapshot(new_cfg.c_str()), -1);
        EXPECT_EQ(errno, EFBIG);
        EXPECT_NE(::access((cfg_over + ".snapshot").c_str(), F_OK), 0);

        // Original device still reads existing data and accepts new writes.
        ALIGNED_MEM4K(buf, 4096);
        ASSERT_EQ(PREADV_SINGLE(img, buf, 512, 0), 512);
        for (int i = 0; i < 512; i++)
            EXPECT_EQ(static_cast<unsigned char>(buf[i]), 0xab);
        memset(buf, 0xcd, 4096);
        ASSERT_EQ(PWRITEV_SINGLE(img, buf, 4096, 0), 4096);
        ALIGNED_MEM4K(verify_buf, 4096);
        ASSERT_EQ(PREADV_SINGLE(img, verify_buf, 4096, 0), 4096);
        EXPECT_EQ(memcmp(verify_buf, buf, 4096), 0);
    }
    ::unlink(data_next.c_str());
    ::unlink(index_next.c_str());

    // 2. Exact limit (MAX_LSMT_RO_INDEX_SIZE): snapshot succeeds and remounts cleanly.
    make_upper_with_entries(data_exact, index_exact, LSMT::MAX_LSMT_RO_INDEX_SIZE);
    write_file(cfg_exact, R"({
        "lowers": [{"file": "/tmp/overlaybd/snap_idxlim_base.data"}],
        "upper": {
            "data": "/tmp/overlaybd/snap_idxlim_exact.data",
            "index": "/tmp/overlaybd/snap_idxlim_exact.index"
        }
    })");
    write_file(new_cfg, R"({
        "lowers": [
            {"file": "/tmp/overlaybd/snap_idxlim_base.data"},
            {"file": "/tmp/overlaybd/snap_idxlim_exact.data"}
        ],
        "upper": {
            "data": "/tmp/overlaybd/snap_idxlim_next.data",
            "index": "/tmp/overlaybd/snap_idxlim_next.index",
            "createIfMissing": true
        }
    })");
    {
        auto *img = imgservice->create_image_file(cfg_exact.c_str(), "");
        ASSERT_NE(img, nullptr);
        ASSERT_EQ(img->create_snapshot(new_cfg.c_str()), 0);
        delete img;
    }
    {
        auto *reopened = imgservice->create_image_file(cfg_exact.c_str(), "");
        ASSERT_NE(reopened, nullptr);
        DEFER(delete reopened);
        ALIGNED_MEM4K(rbuf, 4096);
        ASSERT_EQ(PREADV_SINGLE(reopened, rbuf, 512, 0), 512);
        for (int i = 0; i < 512; i++)
            EXPECT_EQ(static_cast<unsigned char>(rbuf[i]), 0xab);
    }
}

TEST_F(CreateSnapshotTest, close_seal_rejects_lseek_failure) {
    struct FailSeekFile : public photon::fs::ForwardFile_Ownership {
        bool fail_seek = false;
        int write_calls = 0;
        FailSeekFile(photon::fs::IFile *f) : photon::fs::ForwardFile_Ownership(f, true) {}
        off_t lseek(off_t offset, int whence) override {
            if (fail_seek) {
                errno = EIO;
                return -1;
            }
            return m_file->lseek(offset, whence);
        }
        ssize_t write(const void *buf, size_t count) override {
            if (fail_seek)
                write_calls++;
            return m_file->write(buf, count);
        }
        ssize_t pwrite(const void *buf, size_t count, off_t offset) override {
            if (fail_seek)
                write_calls++;
            return m_file->pwrite(buf, count, offset);
        }
    };

    const std::string dpath = "/tmp/overlaybd/snap_lseek_fail.data";
    const std::string ipath = "/tmp/overlaybd/snap_lseek_fail.index";
    ::unlink(dpath.c_str());
    ::unlink(ipath.c_str());
    DEFER({
        ::unlink(dpath.c_str());
        ::unlink(ipath.c_str());
    });
    create_file_rw(dpath.c_str(), ipath.c_str());
    off_t size_before = file_size(dpath);

    auto *raw_data = photon::fs::open_localfile_adaptor(dpath.c_str(), O_RDWR);
    auto *raw_idx = photon::fs::open_localfile_adaptor(ipath.c_str(), O_RDWR);
    ASSERT_NE(raw_data, nullptr);
    ASSERT_NE(raw_idx, nullptr);
    auto *wrapped = new FailSeekFile(raw_data);
    auto *rw = LSMT::open_file_rw(wrapped, raw_idx, true);
    ASSERT_NE(rw, nullptr);
    DEFER(delete rw);

    wrapped->fail_seek = true;
    errno = 0;
    EXPECT_EQ(rw->close_seal(), -1);
    EXPECT_EQ(errno, EIO);
    EXPECT_EQ(wrapped->write_calls, 0);
    EXPECT_EQ(file_size(dpath), size_before);
}

TEST_F(CreateSnapshotTest, sealed_sparse_not_truncated_by_stale_rw_open) {
    const std::string base = "/tmp/overlaybd/snap_sparse_seal_";
    const std::string data0 = base + "data0.lsmt";
    const std::string index0 = base + "index0.lsmt";
    const std::string data1 = base + "data1.lsmt";
    const std::string index1 = base + "index1.lsmt";
    const std::string active_cfg = base + "active.json";
    const std::string stale_cfg = base + "stale.json";
    const std::string new_cfg = base + "new.json";
    const std::string ro_cfg = base + "ro.json";

    auto cleanup = [&]() {
        for (const auto &p : {data0, index0, data1, index1, active_cfg, stale_cfg, new_cfg,
                              ro_cfg, active_cfg + ".snapshot", stale_cfg + ".snapshot"}) {
            ::unlink(p.c_str());
        }
    };
    cleanup();
    DEFER(cleanup());

    create_file_rw(data0.c_str(), index0.c_str(), true);
    const std::string initial_json = R"({
        "lowers": [{"file": "/opt/overlaybd/baselayers/ext4_64"}],
        "upper": {
            "data": "/tmp/overlaybd/snap_sparse_seal_data0.lsmt",
            "index": "/tmp/overlaybd/snap_sparse_seal_index0.lsmt"
        }
    })";
    write_file(active_cfg, initial_json);
    write_file(stale_cfg, initial_json);

    auto *img = imgservice->create_image_file(active_cfg.c_str(), "");
    ASSERT_NE(img, nullptr);
    const size_t len = 4096;
    ALIGNED_MEM4K(wbuf, len);
    memset(wbuf, 0x77, len);
    ASSERT_EQ(PWRITEV_SINGLE(img, wbuf, len, 0), (ssize_t)len);

    // In-place seal of sparse data0.
    write_file(new_cfg, R"({
        "lowers": [
            {"file": "/opt/overlaybd/baselayers/ext4_64"},
            {"file": "/tmp/overlaybd/snap_sparse_seal_data0.lsmt"}
        ],
        "upper": {
            "data": "/tmp/overlaybd/snap_sparse_seal_data1.lsmt",
            "index": "/tmp/overlaybd/snap_sparse_seal_index1.lsmt",
            "createIfMissing": true,
            "rwType": "sparse"
        }
    })");
    ASSERT_EQ(img->create_snapshot(new_cfg.c_str()), 0);
    delete img;

    off_t sealed_size = file_size(data0);
    ASSERT_GT(sealed_size, static_cast<off_t>((64ULL << 20) + 4096));

    // Reopening the sealed sparse file via a stale RW config (no .snapshot journal)
    // must fail without truncating the sealed trailer.
    EXPECT_EQ(imgservice->create_image_file(stale_cfg.c_str(), ""), nullptr);
    EXPECT_EQ(file_size(data0), sealed_size);

    // Sealed sparse lower remains mountable RO and readable.
    write_file(ro_cfg, R"({
        "lowers": [
            {"file": "/opt/overlaybd/baselayers/ext4_64"},
            {"file": "/tmp/overlaybd/snap_sparse_seal_data0.lsmt"}
        ]
    })");
    auto *ro_img = imgservice->create_image_file(ro_cfg.c_str(), "");
    ASSERT_NE(ro_img, nullptr);
    DEFER(delete ro_img);
    ALIGNED_MEM4K(rbuf, len);
    ASSERT_EQ(PREADV_SINGLE(ro_img, rbuf, len, 0), (ssize_t)len);
    EXPECT_EQ(memcmp(rbuf, wbuf, len), 0);
}

TEST_F(CreateSnapshotTest, preloaded_bytes_and_before_commit_abort) {
    const std::string base = "/tmp/overlaybd/snap_preload_";
    const std::string data0 = base + "data0.lsmt";
    const std::string index0 = base + "index0.lsmt";
    const std::string data1 = base + "data1.lsmt";
    const std::string index1 = base + "index1.lsmt";
    const std::string active_cfg = base + "active.json";
    const std::string req_cfg = base + "req.json";

    auto cleanup = [&]() {
        for (const auto &p : {data0, index0, data1, index1, active_cfg, req_cfg,
                              active_cfg + ".snapshot"}) {
            ::unlink(p.c_str());
        }
    };
    cleanup();
    DEFER(cleanup());

    create_file_rw(data0.c_str(), index0.c_str());
    write_file(active_cfg, R"({
        "lowers": [{"file": "/opt/overlaybd/baselayers/ext4_64"}],
        "upper": {
            "data": "/tmp/overlaybd/snap_preload_data0.lsmt",
            "index": "/tmp/overlaybd/snap_preload_index0.lsmt"
        }
    })");
    auto *img = imgservice->create_image_file(active_cfg.c_str(), "");
    ASSERT_NE(img, nullptr);
    DEFER(delete img);

    const size_t len = 4096;
    ALIGNED_MEM4K(wbuf, len);
    memset(wbuf, 0x42, len);
    ASSERT_EQ(PWRITEV_SINGLE(img, wbuf, len, 0), (ssize_t)len);

    const std::string preloaded_json = R"({
        "lowers": [
            {"file": "/opt/overlaybd/baselayers/ext4_64"},
            {"file": "/tmp/overlaybd/snap_preload_data0.lsmt"}
        ],
        "upper": {
            "data": "/tmp/overlaybd/snap_preload_data1.lsmt",
            "index": "/tmp/overlaybd/snap_preload_index1.lsmt",
            "createIfMissing": true
        }
    })";
    // Overwrite req_cfg on disk with garbage to verify create_snapshot uses preloaded_json.
    write_file(req_cfg, "{not valid json");

    // 1. before_commit abort prevents sealing and journaling; errno preserved.
    bool cb_ran = false;
    errno = 0;
    EXPECT_EQ(img->create_snapshot(req_cfg.c_str(), &preloaded_json, [&]() {
        cb_ran = true;
        EXPECT_EQ(::access(data1.c_str(), F_OK), 0);
        errno = EBUSY;
        return -1;
    }), -1);
    EXPECT_TRUE(cb_ran);
    EXPECT_EQ(errno, EBUSY);
    EXPECT_NE(::access((active_cfg + ".snapshot").c_str(), F_OK), 0);

    // 2. When before_commit succeeds, preloaded_json commits cleanly despite req_cfg garbage.
    ASSERT_EQ(img->create_snapshot(req_cfg.c_str(), &preloaded_json, []() { return 0; }), 0);
    ALIGNED_MEM4K(rbuf, len);
    ASSERT_EQ(PREADV_SINGLE(img, rbuf, len, 0), (ssize_t)len);
    EXPECT_EQ(memcmp(rbuf, wbuf, len), 0);
}

TEST_F(CreateSnapshotTest, metadata_error_keeps_journal_and_recovers) {
    const std::string sub = "/tmp/overlaybd/snap_meta_sub";
    const std::string sub_real = "/tmp/overlaybd/snap_meta_sub_real";
    const std::string data0 = sub + "/data0.lsmt";
    const std::string index0 = sub + "/index0.lsmt";
    const std::string cfg_path = "/tmp/overlaybd/snap_meta_cfg.json";
    const std::string snap_journal = cfg_path + ".snapshot";
    const std::string loop_dir = "/tmp/overlaybd/snap_meta_loop";

    auto cleanup = [&]() {
        ::unlink(sub.c_str());
        ::unlink(data0.c_str());
        ::unlink(index0.c_str());
        ::unlink((sub_real + "/data0.lsmt").c_str());
        ::unlink((sub_real + "/index0.lsmt").c_str());
        ::rmdir(sub.c_str());
        ::rmdir(sub_real.c_str());
        ::unlink(cfg_path.c_str());
        ::unlink(snap_journal.c_str());
        ::unlink(loop_dir.c_str());
    };
    cleanup();
    DEFER(cleanup());

    ASSERT_EQ(::mkdir(sub.c_str(), 0755), 0);
    create_file_rw(data0.c_str(), index0.c_str(), true);
    const std::string cfg_json = R"({
        "lowers": [{"file": "/opt/overlaybd/baselayers/ext4_64"}],
        "upper": {
            "data": "/tmp/overlaybd/snap_meta_sub/data0.lsmt",
            "index": "/tmp/overlaybd/snap_meta_sub/index0.lsmt"
        }
    })";
    write_file(cfg_path, cfg_json);

    // Write 64 KiB into the sparse upper and close cleanly.
    const size_t len = 64 * 1024;
    ALIGNED_MEM4K(wbuf, len);
    for (size_t i = 0; i < len; i++)
        wbuf[i] = static_cast<char>((i * 17 + 3) & 0xff);
    {
        auto *img = imgservice->create_image_file(cfg_path.c_str(), "");
        ASSERT_NE(img, nullptr);
        ASSERT_EQ(PWRITEV_SINGLE(img, wbuf, len, 0), (ssize_t)len);
        delete img;
    }

    // Simulate an uncommitted sparse seal tail + .snapshot journal on disk.
    const off_t clean_size = file_size(data0);
    ASSERT_EQ(::truncate(data0.c_str(), clean_size + 4096), 0);
    const std::string pending_json = R"({
        "lowers": [
            {"file": "/opt/overlaybd/baselayers/ext4_64"},
            {"file": "/tmp/overlaybd/snap_meta_sub/data0.lsmt"}
        ],
        "upper": {
            "data": "/tmp/overlaybd/snap_meta_sub/data1.lsmt",
            "index": "/tmp/overlaybd/snap_meta_sub/index1.lsmt"
        }
    })";
    write_file(snap_journal, pending_json);

    // 1. Temporarily missing upper (ENOENT, e.g. upper volume not mounted yet)
    // must fail and keep .snapshot rather than discarding recovery metadata.
    ASSERT_EQ(::rename(sub.c_str(), sub_real.c_str()), 0);
    EXPECT_EQ(imgservice->create_image_file(cfg_path.c_str(), ""), nullptr);
    EXPECT_EQ(::access(snap_journal.c_str(), F_OK), 0);
    EXPECT_GT(file_size(sub_real + "/data0.lsmt"), clean_size);

    // 2. Induce ELOOP on open(data0, O_RDWR) (works even when running as root).
    ASSERT_EQ(::symlink(sub.c_str(), sub.c_str()), 0);

    // Recovery must fail and keep .snapshot rather than treating ELOOP as ENOENT.
    EXPECT_EQ(imgservice->create_image_file(cfg_path.c_str(), ""), nullptr);
    EXPECT_EQ(::access(snap_journal.c_str(), F_OK), 0);
    EXPECT_GT(file_size(sub_real + "/data0.lsmt"), clean_size);

    // Clear the metadata error; next open must recover, trim tail, remove .snapshot,
    // and preserve previously written data.
    ASSERT_EQ(::unlink(sub.c_str()), 0);
    ASSERT_EQ(::rename(sub_real.c_str(), sub.c_str()), 0);
    {
        auto *img = imgservice->create_image_file(cfg_path.c_str(), "");
        ASSERT_NE(img, nullptr);
        DEFER(delete img);
        EXPECT_NE(::access(snap_journal.c_str(), F_OK), 0);
        EXPECT_EQ(file_size(data0), clean_size);
        ALIGNED_MEM4K(rbuf, len);
        ASSERT_EQ(PREADV_SINGLE(img, rbuf, len, 0), (ssize_t)len);
        EXPECT_EQ(memcmp(rbuf, wbuf, len), 0);
    }

    // 3. probe_path_exists must also fail on metadata errors (ELOOP) instead of
    // treating .snapshot as absent.
    ASSERT_EQ(::symlink(loop_dir.c_str(), loop_dir.c_str()), 0);
    std::string loop_cfg = loop_dir + "/cfg.json";
    EXPECT_EQ(imgservice->create_image_file(loop_cfg.c_str(), "", &cfg_json), nullptr);

    // 4. open_localfile() candidate fallback parity: ELOOP on preferred lower.file
    // must fail rather than silently falling through to secondary dir candidate,
    // whereas ENOENT on lower.file falls through cleanly.
    const std::string fallback_dir = "/tmp/overlaybd/snap_meta_fallback_dir";
    const std::string fallback_commit = fallback_dir + "/overlaybd.commit";
    const std::string fallback_cfg = "/tmp/overlaybd/snap_meta_fallback.json";
    DEFER({
        ::unlink(fallback_commit.c_str());
        ::rmdir(fallback_dir.c_str());
        ::unlink(fallback_cfg.c_str());
    });
    ::unlink(fallback_commit.c_str());
    ::rmdir(fallback_dir.c_str());
    ASSERT_EQ(::mkdir(fallback_dir.c_str(), 0755), 0);
    ASSERT_EQ(::symlink("/opt/overlaybd/baselayers/ext4_64", fallback_commit.c_str()), 0);

    std::string eloop_lower_cfg = std::string(R"({"lowers":[{"file":")") + loop_dir +
                                  R"(/bad.lsmt","dir":")" + fallback_dir + R"("}]})";
    write_file(fallback_cfg, eloop_lower_cfg);
    EXPECT_EQ(imgservice->create_image_file(fallback_cfg.c_str(), ""), nullptr);

    std::string enoent_lower_cfg = std::string(R"({"lowers":[{"file":")") +
                                   "/tmp/overlaybd/nonexistent_preferred.lsmt" +
                                   R"(","dir":")" + fallback_dir + R"("}]})";
    write_file(fallback_cfg, enoent_lower_cfg);
    {
        auto *img = imgservice->create_image_file(fallback_cfg.c_str(), "");
        ASSERT_NE(img, nullptr);
        delete img;
    }
}

int main(int argc, char** argv) {
    photon::init(photon::INIT_EVENT_DEFAULT, photon::INIT_IO_DEFAULT);
    DEFER(photon::fini(););
    ::testing::InitGoogleTest(&argc, argv);
    auto ret = RUN_ALL_TESTS();
    return ret;
}
