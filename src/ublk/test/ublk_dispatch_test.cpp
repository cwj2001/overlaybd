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
#include "../cli.h"
#include "../config_patch.h"
#include "../io_dispatch.h"
#include "../snapshot_locks.h"
#include "../ublkd_protocol.h"

#include <gtest/gtest.h>
#include <linux/falloc.h>
#include <ublk_cmd.h>

#include <atomic>
#include <cerrno>
#include <condition_variable>
#include <cstring>
#include <fcntl.h>
#include <mutex>
#include <sys/file.h>
#include <sys/stat.h>
#include <thread>
#include <unistd.h>
#include <vector>

// ---------------------------------------------------------------------------
// io_dispatch: in-memory UblkIOTarget covering the ImageFile seam
// ---------------------------------------------------------------------------

class MemTarget : public UblkIOTarget {
public:
    explicit MemTarget(size_t size) : data(size, 0) {
    }

    ssize_t preadv(const struct iovec *iov, int iovcnt, off_t offset) override {
        if (fail_read) {
            errno = EIO;
            return -1;
        }
        ssize_t done = 0;
        for (int i = 0; i < iovcnt; i++) {
            size_t n = iov[i].iov_len;
            if (short_read && n > 0)
                n -= 1; // simulate partial read
            memcpy(iov[i].iov_base, data.data() + offset + done, n);
            done += n;
            if (short_read)
                break;
        }
        return done;
    }

    ssize_t pwritev(const struct iovec *iov, int iovcnt, off_t offset) override {
        if (write_errno != 0) {
            errno = write_errno;
            return -1;
        }
        ssize_t done = 0;
        for (int i = 0; i < iovcnt; i++) {
            memcpy(data.data() + offset + done, iov[i].iov_base, iov[i].iov_len);
            done += iov[i].iov_len;
        }
        return done;
    }

    int fdatasync() override {
        sync_cnt++;
        return sync_ret;
    }

    int fallocate(int mode, off_t offset, off_t len) override {
        last_fallocate_mode = mode;
        if (fallocate_ret == 0)
            memset(data.data() + offset, 0, len); // punch hole => read zeros
        return fallocate_ret;
    }

    std::vector<char> data;
    bool fail_read = false;
    bool short_read = false;
    int write_errno = 0;
    int sync_ret = 0;
    int sync_cnt = 0;
    int fallocate_ret = 0;
    int last_fallocate_mode = -1;
};

TEST(io_dispatch, write_then_read_roundtrip) {
    MemTarget tgt(1 << 20);
    char wbuf[4096], rbuf[4096];
    memset(wbuf, 0xab, sizeof(wbuf));

    int ret = ublk_dispatch_io(&tgt, UBLK_IO_OP_WRITE, 8192, sizeof(wbuf), wbuf);
    EXPECT_EQ(ret, (int)sizeof(wbuf));

    ret = ublk_dispatch_io(&tgt, UBLK_IO_OP_READ, 8192, sizeof(rbuf), rbuf);
    EXPECT_EQ(ret, (int)sizeof(rbuf));
    EXPECT_EQ(memcmp(wbuf, rbuf, sizeof(rbuf)), 0);
}

TEST(io_dispatch, read_failure_maps_to_eio) {
    MemTarget tgt(1 << 20);
    char buf[512];
    tgt.fail_read = true;
    EXPECT_EQ(ublk_dispatch_io(&tgt, UBLK_IO_OP_READ, 0, sizeof(buf), buf), -EIO);
}

TEST(io_dispatch, partial_read_is_an_error) {
    MemTarget tgt(1 << 20);
    char buf[512];
    tgt.short_read = true;
    EXPECT_EQ(ublk_dispatch_io(&tgt, UBLK_IO_OP_READ, 0, sizeof(buf), buf), -EIO);
}

TEST(io_dispatch, write_erofs_is_propagated) {
    MemTarget tgt(1 << 20);
    char buf[512] = {};
    tgt.write_errno = EROFS;
    EXPECT_EQ(ublk_dispatch_io(&tgt, UBLK_IO_OP_WRITE, 0, sizeof(buf), buf), -EROFS);
    tgt.write_errno = ENOSPC; // any other write error becomes EIO
    EXPECT_EQ(ublk_dispatch_io(&tgt, UBLK_IO_OP_WRITE, 0, sizeof(buf), buf), -EIO);
}

TEST(io_dispatch, flush_maps_to_fdatasync) {
    MemTarget tgt(1 << 20);
    EXPECT_EQ(ublk_dispatch_io(&tgt, UBLK_IO_OP_FLUSH, 0, 0, nullptr), 0);
    EXPECT_EQ(tgt.sync_cnt, 1);
    tgt.sync_ret = -1;
    EXPECT_EQ(ublk_dispatch_io(&tgt, UBLK_IO_OP_FLUSH, 0, 0, nullptr), -EIO);
}

TEST(io_dispatch, discard_and_write_zeroes) {
    MemTarget tgt(1 << 20);
    char wbuf[4096], rbuf[4096], zero[4096] = {};
    memset(wbuf, 0xcd, sizeof(wbuf));
    ublk_dispatch_io(&tgt, UBLK_IO_OP_WRITE, 0, sizeof(wbuf), wbuf);

    EXPECT_EQ(ublk_dispatch_io(&tgt, UBLK_IO_OP_DISCARD, 0, sizeof(wbuf), nullptr), 0);
    EXPECT_EQ(tgt.last_fallocate_mode, FALLOC_FL_PUNCH_HOLE | FALLOC_FL_KEEP_SIZE);
    ublk_dispatch_io(&tgt, UBLK_IO_OP_READ, 0, sizeof(rbuf), rbuf);
    EXPECT_EQ(memcmp(rbuf, zero, sizeof(rbuf)), 0);

    tgt.last_fallocate_mode = -1;
    EXPECT_EQ(ublk_dispatch_io(&tgt, UBLK_IO_OP_WRITE_ZEROES, 0, 4096, nullptr), 0);
    EXPECT_EQ(tgt.last_fallocate_mode, FALLOC_FL_ZERO_RANGE | FALLOC_FL_KEEP_SIZE);

    tgt.fallocate_ret = -1;
    EXPECT_EQ(ublk_dispatch_io(&tgt, UBLK_IO_OP_DISCARD, 0, 4096, nullptr), -EIO);
}

TEST(io_dispatch, unknown_op_is_rejected) {
    MemTarget tgt(4096);
    EXPECT_EQ(ublk_dispatch_io(&tgt, UBLK_IO_OP_ZONE_APPEND, 0, 0, nullptr), -ENOTSUP);
}

// ---------------------------------------------------------------------------
// cli parsing
// ---------------------------------------------------------------------------

static int parse(std::vector<const char *> args, UblkCliCmd &cmd) {
    args.insert(args.begin(), "overlaybd-ublk");
    return ublk_parse_cli((int)args.size(), (char **)args.data(), cmd);
}

TEST(cli, add_requires_existing_config) {
    UblkCliCmd cmd;
    EXPECT_NE(parse({"add", "--config", "/nonexistent/config.v1.json"}, cmd), 0);
    EXPECT_EQ(cmd.kind, UblkCliCmd::Kind::NONE);
}

TEST(cli, add_parses_options) {
    UblkCliCmd cmd;
    // use this test binary itself as an always-existing file path
    char self[] = "/proc/self/exe";
    ASSERT_EQ(parse({"add", "--config", self, "-n", "3", "--depth", "64", "--foreground"},
                    cmd),
              0);
    EXPECT_EQ(cmd.kind, UblkCliCmd::Kind::ADD);
    EXPECT_EQ(cmd.opts.dev_id, 3);
    EXPECT_EQ(cmd.opts.queue_depth, 64);
    EXPECT_TRUE(cmd.foreground);
    EXPECT_EQ(cmd.opts.image_config_path, self);
}

TEST(cli, add_defaults) {
    UblkCliCmd cmd;
    char self[] = "/proc/self/exe";
    ASSERT_EQ(parse({"add", "--config", self}, cmd), 0);
    EXPECT_EQ(cmd.opts.dev_id, -1);       // kernel allocates
    EXPECT_EQ(cmd.opts.queue_depth, 128); // documented default
    EXPECT_FALSE(cmd.foreground);
    EXPECT_TRUE(cmd.opts.service_config_path.empty());
    EXPECT_TRUE(cmd.opts.log_path.empty()); // default: shared log
}

TEST(cli, add_log_path) {
    UblkCliCmd cmd;
    char self[] = "/proc/self/exe";
    ASSERT_EQ(parse({"add", "--config", self, "--log-path", "/var/log/obd-ublk0.log"},
                    cmd),
              0);
    EXPECT_EQ(cmd.opts.log_path, "/var/log/obd-ublk0.log");
}

TEST(cli, add_instance_id) {
    UblkCliCmd cmd;
    char self[] = "/proc/self/exe";
    ASSERT_EQ(parse({"add", "--config", self, "--instance-id", "snap-42"}, cmd), 0);
    EXPECT_EQ(cmd.opts.instance_id, "snap-42");

    UblkCliCmd cmd2;
    ASSERT_EQ(parse({"add", "--config", self}, cmd2), 0);
    EXPECT_TRUE(cmd2.opts.instance_id.empty()); // default: auto slot
}

TEST(cli, del_requires_dev_id) {
    UblkCliCmd cmd;
    EXPECT_NE(parse({"del"}, cmd), 0);
    EXPECT_EQ(cmd.kind, UblkCliCmd::Kind::NONE);

    UblkCliCmd cmd2;
    ASSERT_EQ(parse({"del", "-n", "5"}, cmd2), 0);
    EXPECT_EQ(cmd2.kind, UblkCliCmd::Kind::DEL);
    EXPECT_EQ(cmd2.del_dev_id, 5);
    EXPECT_FALSE(cmd2.del_force); // default: refuse risky teardown

    UblkCliCmd cmd3;
    ASSERT_EQ(parse({"del", "-n", "5", "--force"}, cmd3), 0);
    EXPECT_TRUE(cmd3.del_force);
}

TEST(cli, list_and_missing_subcommand) {
    UblkCliCmd cmd;
    ASSERT_EQ(parse({"list"}, cmd), 0);
    EXPECT_EQ(cmd.kind, UblkCliCmd::Kind::LIST);

    UblkCliCmd cmd2;
    EXPECT_NE(parse({}, cmd2), 0); // subcommand is mandatory
    EXPECT_EQ(cmd2.kind, UblkCliCmd::Kind::NONE);
}

// ---------------------------------------------------------------------------
// config_patch: per-device cache dir rewriting (--cache-dir)
// ---------------------------------------------------------------------------

TEST(config_patch, rewrites_all_cache_dirs) {
    std::string base = R"({
        "logConfig": { "logLevel": 1 },
        "cacheConfig": { "cacheType": "file", "cacheDir": "/opt/overlaybd/registry_cache" },
        "gzipCacheConfig": { "enable": true, "cacheDir": "/opt/overlaybd/gzip_cache" }
    })";
    std::string out;
    ASSERT_EQ(ublk_patch_cache_dirs(base, "/var/cache/obd-dev0", out), 0);
    EXPECT_NE(out.find("/var/cache/obd-dev0/registry_cache"), std::string::npos);
    EXPECT_NE(out.find("/var/cache/obd-dev0/gzip_cache"), std::string::npos);
    EXPECT_EQ(out.find("/opt/overlaybd/registry_cache"), std::string::npos);
    EXPECT_EQ(out.find("/opt/overlaybd/gzip_cache"), std::string::npos);
    // unrelated fields survive the rewrite
    EXPECT_NE(out.find("\"cacheType\":\"file\""), std::string::npos);
    EXPECT_NE(out.find("\"logLevel\":1"), std::string::npos);
}

TEST(config_patch, legacy_config_without_cache_sections) {
    std::string out;
    ASSERT_EQ(ublk_patch_cache_dirs("{}", "/tmp/c", out), 0);
    // both the legacy field and the new-style section are covered
    EXPECT_NE(out.find("\"registryCacheDir\":\"/tmp/c/registry_cache\""),
              std::string::npos);
    EXPECT_NE(out.find("\"cacheConfig\""), std::string::npos);
    EXPECT_EQ(out.find("gzipCacheConfig"), std::string::npos); // section not invented
}

TEST(config_patch, rejects_invalid_json) {
    std::string out;
    EXPECT_NE(ublk_patch_cache_dirs("not json", "/tmp/c", out), 0);
    EXPECT_NE(ublk_patch_cache_dirs("[1,2]", "/tmp/c", out), 0); // array, not object
}

TEST(config_patch, disables_legacy_service_api) {
    std::string base = R"({
        "serviceConfig": { "enable": true, "address": "http://127.0.0.1:9862" }
    })";
    std::string out;
    ASSERT_EQ(ublk_patch_cache_dirs(base, "/tmp/c", out), 0);
    EXPECT_EQ(out.find("serviceConfig"), std::string::npos) << out;

    // duplicate serviceConfig keys and non-object serviceConfig are all stripped
    std::string dup = R"({
        "serviceConfig": { "enable": true, "enable": true },
        "serviceConfig": { "enable": true, "address": "http://127.0.0.1:9862" }
    })";
    std::string out2;
    ASSERT_EQ(ublk_patch_cache_dirs(dup, "/tmp/c", out2), 0);
    EXPECT_EQ(out2.find("serviceConfig"), std::string::npos) << out2;

    std::string out3;
    ASSERT_EQ(ublk_patch_cache_dirs(R"({"serviceConfig":true})", "/tmp/c", out3), 0);
    EXPECT_EQ(out3.find("serviceConfig"), std::string::npos) << out3;
}

TEST(config_patch, image_cache_key_is_stable_hex16) {
    auto k1 = ublk_image_cache_key("/tmp/a/config.v1.json");
    auto k2 = ublk_image_cache_key("/tmp/a/config.v1.json");
    auto k3 = ublk_image_cache_key("/tmp/b/config.v1.json");
    EXPECT_EQ(k1, k2); // deterministic: same image -> same (warm) cache dir
    EXPECT_NE(k1, k3); // different images never share a dir
    EXPECT_EQ(k1.size(), 16u);
    EXPECT_EQ(k1.find_first_not_of("0123456789abcdef"), std::string::npos);
}

TEST(config_patch, detects_writable_upper) {
    // LSMT upper -> writable, must be mounted exclusively
    EXPECT_TRUE(ublk_config_has_upper(
        R"({"lowers":[],"upper":{"index":"/x/idx","data":"/x/data"}})"));
    // turboOCI-style upper
    EXPECT_TRUE(ublk_config_has_upper(R"({"upper":{"target":"/x/tgt"}})"));
    // read-only: lowers only / empty or pathless upper / invalid json
    EXPECT_FALSE(ublk_config_has_upper(R"({"lowers":[{"file":"/x/l0"}]})"));
    EXPECT_FALSE(ublk_config_has_upper(R"({"upper":{}})"));
    EXPECT_FALSE(ublk_config_has_upper(R"({"upper":{"index":""}})"));
    EXPECT_FALSE(ublk_config_has_upper("not json"));
}

// ---------------------------------------------------------------------------
// ublkd control protocol codec: pure JSON, no daemon needed
// ---------------------------------------------------------------------------

TEST(ublkd_protocol, parse_add_full_and_defaults) {
    UblkdAddRequest req;
    std::string err;
    ASSERT_EQ(ublkd_parse_add(
                  R"({"config":"/tmp/c.json","dev_id":3,"queue_depth":64,)"
                  R"("instance_id":"snap-1","future_field":true})",
                  req, err),
              0); // unknown fields ignored: forward compatibility
    EXPECT_EQ(req.config, "/tmp/c.json");
    EXPECT_EQ(req.dev_id, 3);
    EXPECT_EQ(req.queue_depth, 64);
    EXPECT_EQ(req.instance_id, "snap-1");

    UblkdAddRequest defaults;
    ASSERT_EQ(ublkd_parse_add(R"({"config":"/tmp/c.json"})", defaults, err), 0);
    EXPECT_EQ(defaults.dev_id, -1);       // kernel allocates
    EXPECT_EQ(defaults.queue_depth, 128); // CLI default kept
}

TEST(ublkd_protocol, parse_add_rejects_malformed) {
    UblkdAddRequest req;
    std::string err;
    EXPECT_EQ(ublkd_parse_add("not json", req, err), -1);
    EXPECT_EQ(ublkd_parse_add(R"({"dev_id":1})", req, err), -1); // no config
    EXPECT_EQ(ublkd_parse_add(R"({"config":""})", req, err), -1);
    EXPECT_EQ(ublkd_parse_add(R"({"config":"/c","queue_depth":0})", req, err), -1);
    EXPECT_EQ(ublkd_parse_add(R"({"config":"/c","dev_id":"x"})", req, err), -1);
    EXPECT_EQ(ublkd_parse_add(R"({"config":"/c\u0000x"})", req, err), -1);
    EXPECT_FALSE(err.empty());
}

TEST(ublkd_protocol, parse_del) {
    int id = -1;
    std::string err;
    ASSERT_EQ(ublkd_parse_del(R"({"dev_id":7})", id, err), 0);
    EXPECT_EQ(id, 7);
    EXPECT_EQ(ublkd_parse_del(R"({"dev_id":-1})", id, err), -1);
    EXPECT_EQ(ublkd_parse_del(R"({})", id, err), -1);
}

TEST(ublkd_protocol, parse_resize) {
    UblkdResizeRequest req;
    std::string err;
    ASSERT_EQ(ublkd_parse_resize(
                  R"({"dev_id":2,"size_gb":50,"resize_fs":true})", req, err),
              0);
    EXPECT_EQ(req.dev_id, 2);
    EXPECT_EQ(req.size_gb, 50UL);
    EXPECT_TRUE(req.resize_fs);

    UblkdResizeRequest defaults;
    ASSERT_EQ(ublkd_parse_resize(R"({"dev_id":0,"size_gb":1})", defaults, err), 0);
    EXPECT_FALSE(defaults.resize_fs); // default: block device only

    // malformed: no dev_id / no size / zero / absurd size / bad type
    EXPECT_EQ(ublkd_parse_resize(R"({"size_gb":10})", req, err), -1);
    EXPECT_EQ(ublkd_parse_resize(R"({"dev_id":0})", req, err), -1);
    EXPECT_EQ(ublkd_parse_resize(R"({"dev_id":0,"size_gb":0})", req, err), -1);
    EXPECT_EQ(ublkd_parse_resize(R"({"dev_id":0,"size_gb":99999999})", req, err), -1);
    EXPECT_EQ(ublkd_parse_resize(R"({"dev_id":0,"size_gb":1,"resize_fs":"y"})", req,
                                 err),
              -1);
}

TEST(ublkd_protocol, parse_snapshot) {
    UblkdSnapshotRequest req;
    std::string err;
    ASSERT_EQ(ublkd_parse_snapshot(
                  R"({"dev_id":4,"config":"/tmp/new.json","future_field":1})", req, err),
              0);
    EXPECT_EQ(req.dev_id, 4);
    EXPECT_EQ(req.config, "/tmp/new.json");

    // malformed: not json / missing or negative dev_id / missing or empty config / bad types
    EXPECT_EQ(ublkd_parse_snapshot("not json", req, err), -1);
    EXPECT_EQ(ublkd_parse_snapshot(R"({"config":"/tmp/new.json"})", req, err), -1);
    EXPECT_EQ(ublkd_parse_snapshot(R"({"dev_id":-1,"config":"/tmp/new.json"})", req, err), -1);
    EXPECT_EQ(ublkd_parse_snapshot(R"({"dev_id":"4","config":"/tmp/new.json"})", req, err), -1);
    EXPECT_EQ(ublkd_parse_snapshot(R"({"dev_id":4})", req, err), -1);
    EXPECT_EQ(ublkd_parse_snapshot(R"({"dev_id":4,"config":""})", req, err), -1);
    EXPECT_EQ(ublkd_parse_snapshot(R"({"dev_id":4,"config":123})", req, err), -1);
    EXPECT_EQ(ublkd_parse_snapshot(R"({"dev_id":4,"config":"/tmp/new.json\u0000x"})", req, err),
              -1);
    std::string raw_nul(R"({"dev_id":4,"config":"/tmp/new.json"})");
    raw_nul.push_back('\0');
    raw_nul += "junk";
    EXPECT_EQ(ublkd_parse_snapshot(raw_nul, req, err), -1);
    EXPECT_FALSE(err.empty());
}

TEST(ublkd_protocol, parse_acquire) {
    UblkdAcquireRequest req;
    std::string err;
    // mode defaults to shared
    ASSERT_EQ(ublkd_parse_acquire(R"({"config":"/tmp/c.json"})", req, err), 0);
    EXPECT_EQ(req.config, "/tmp/c.json");
    EXPECT_EQ(req.mode, "shared");

    UblkdAcquireRequest ex;
    ASSERT_EQ(ublkd_parse_acquire(
                  R"({"config":"/tmp/c.json","mode":"exclusive"})", ex, err),
              0);
    EXPECT_EQ(ex.mode, "exclusive");

    // malformed: no config / bad mode value / bad mode type / not json
    EXPECT_EQ(ublkd_parse_acquire(R"({"mode":"shared"})", req, err), -1);
    EXPECT_EQ(ublkd_parse_acquire(R"({"config":"/c","mode":"rw"})", req, err), -1);
    EXPECT_EQ(ublkd_parse_acquire(R"({"config":"/c","mode":1})", req, err), -1);
    EXPECT_EQ(ublkd_parse_acquire(R"({"config":"/c\u0000x","mode":"exclusive"})", req, err), -1);
    EXPECT_EQ(ublkd_parse_acquire("nope", req, err), -1);
}

TEST(ublkd_protocol, acquire_release_responses) {
    auto acq = ublkd_msg_acquired(3, "/dev/ublkb3", "shared", 2);
    EXPECT_NE(acq.find(R"("mode":"shared")"), std::string::npos);
    EXPECT_NE(acq.find(R"("refcount":2)"), std::string::npos);
    EXPECT_NE(acq.find(R"("dev_id":3)"), std::string::npos);

    EXPECT_NE(ublkd_msg_released(1).find(R"("refcount":1)"), std::string::npos);
    // refcount 0 means the device was torn down by this release
    EXPECT_NE(ublkd_msg_released(0).find(R"("refcount":0)"), std::string::npos);
}

TEST(ublkd_protocol, responses_roundtrip) {
    EXPECT_EQ(ublkd_msg_ok(), R"({"ok":true})");
    EXPECT_NE(ublkd_msg_error("boom").find(R"("ok":false)"), std::string::npos);
    auto added = ublkd_msg_added(2, "/dev/ublkb2");
    EXPECT_NE(added.find(R"("dev_id":2)"), std::string::npos);
    EXPECT_NE(added.find("/dev/ublkb2"), std::string::npos);

    std::vector<UblkdDeviceInfo> devs(1);
    devs[0].dev_id = 0;
    devs[0].dev_path = "/dev/ublkb0";
    devs[0].config = "/tmp/c.json";
    devs[0].writable = true;
    devs[0].state = "running";
    devs[0].mode = "shared";
    devs[0].refcount = 3;
    auto list = ublkd_msg_list(devs);
    EXPECT_NE(list.find(R"("writable":true)"), std::string::npos);
    EXPECT_NE(list.find(R"("state":"running")"), std::string::npos);
    EXPECT_NE(list.find(R"("mode":"shared")"), std::string::npos);
    EXPECT_NE(list.find(R"("refcount":3)"), std::string::npos);
}

// ---------------------------------------------------------------------------
// snapshot_locks: handover, OFD lock downgrade fault injection, waiter lifecycle
// ---------------------------------------------------------------------------

namespace {

int open_locked_tmp(const std::string &path, short lock_type) {
    int fd = ::open(path.c_str(), O_CREAT | O_RDWR | O_CLOEXEC, 0600);
    if (fd < 0)
        return -1;
    if (ublk_ofd_lock(fd, lock_type) != 0) {
        ::close(fd);
        return -1;
    }
    return fd;
}

int probe_ofd_lock_compat(const std::string &path, short lock_type) {
    int fd = ::open(path.c_str(), O_RDWR | O_CLOEXEC, 0600);
    if (fd < 0)
        return -1;
    int r = ublk_ofd_lock(fd, lock_type);
    int saved = errno;
    ::close(fd);
    errno = saved;
    return r;
}

short query_ofd_kernel_lock_type(const std::string &path, short probe_type) {
    int fd = ::open(path.c_str(), O_RDWR | O_CLOEXEC, 0600);
    if (fd < 0)
        return -1;
    struct flock fl;
    std::memset(&fl, 0, sizeof(fl));
    fl.l_type = probe_type;
    fl.l_whence = SEEK_SET;
    fl.l_start = 0;
    fl.l_len = 0;
    fl.l_pid = 0;
    int r = ::fcntl(fd, F_OFD_GETLK, &fl);
    ::close(fd);
    return (r == 0) ? fl.l_type : -1;
}

int g_fail_downgrade_fd = -1;

int inject_enomem_on_downgrade(int fd, short lock_type) {
    if (fd == g_fail_downgrade_fd && lock_type == F_RDLCK) {
        errno = ENOMEM;
        return -1;
    }
    return ublk_ofd_lock(fd, lock_type);
}

} // namespace

TEST(snapshot_locks, downgrade_enomem_preserves_wrlck_and_retries_atomically) {
    std::string dir = "/tmp/ublk_lock_test_" + std::to_string(::getpid());
    ::mkdir(dir.c_str(), 0700);
    std::string old_data_lock = dir + "/ino_old_data.lock";
    std::string old_idx_lock = dir + "/ino_old_idx.lock";
    std::string new_data_lock = dir + "/ino_new_data.lock";
    std::string moved_path_lock = dir + "/path_moved.lock";

    UblkRwLock rw;
    int fd_old_data = open_locked_tmp(old_data_lock, F_WRLCK);
    int fd_old_idx = open_locked_tmp(old_idx_lock, F_WRLCK);
    ASSERT_GE(fd_old_data, 0);
    ASSERT_GE(fd_old_idx, 0);
    rw.upper_lock.add("ino_old_data", fd_old_data, F_WRLCK);
    rw.upper_lock.add("ino_old_idx", fd_old_idx, F_WRLCK);

    UblkLockGroup pending_upper;
    UblkLockGroup pending_lower;
    int fd_new_data = open_locked_tmp(new_data_lock, F_WRLCK);
    // Move destination path lock starts in F_WRLCK (blocking concurrent lower
    // download/readers during rename) and is atomically downgraded to F_RDLCK.
    int fd_moved_path = open_locked_tmp(moved_path_lock, F_WRLCK);
    ASSERT_GE(fd_new_data, 0);
    ASSERT_GE(fd_moved_path, 0);
    pending_upper.add("ino_new_data", fd_new_data, F_WRLCK);
    pending_lower.add("path_moved", fd_moved_path, F_WRLCK);

    std::vector<std::string> final_upper = {"ino_new_data"};
    std::vector<std::string> final_lower = {"ino_old_data", "path_moved"};
    UblkHandoverScratch scratch;
    ublk_prepare_handover_scratch(rw, pending_upper, pending_lower, scratch);
    static_assert(noexcept(ublk_handover_snapshot_locks(
                      rw, final_upper, final_lower, pending_upper, pending_lower,
                      scratch, &inject_enomem_on_downgrade)),
                  "post-commit lock handover must be noexcept");

    // Inject ENOMEM on F_WRLCK -> F_RDLCK downgrade of fd_old_data.
    g_fail_downgrade_fd = fd_old_data;
    errno = 0;
    EXPECT_EQ(ublk_handover_snapshot_locks(rw, final_upper, final_lower,
                                           pending_upper, pending_lower, scratch,
                                           &inject_enomem_on_downgrade),
              -1);
    EXPECT_EQ(errno, ENOMEM);
    g_fail_downgrade_fd = -1;

    // New upper lock is active; retired old index lock was closed.
    ASSERT_EQ(rw.upper_lock.entries.size(), 1u);
    EXPECT_EQ(rw.upper_lock.entries[0].key, "ino_new_data");
    EXPECT_EQ(rw.upper_lock.entries[0].mode, F_WRLCK);
    EXPECT_EQ(probe_ofd_lock_compat(old_idx_lock, F_WRLCK), 0);

    // Failed downgrade FD stays held in rw.lower_lock with its real F_WRLCK
    // mode (NOT misaccounted as F_RDLCK, and NOT dropped).
    ASSERT_EQ(rw.lower_lock.entries.size(), 2u);
    bool found_old_data = false;
    for (const auto &e : rw.lower_lock.entries) {
        if (e.key == "ino_old_data") {
            found_old_data = true;
            EXPECT_EQ(e.mode, F_WRLCK);
        } else if (e.key == "path_moved") {
            EXPECT_EQ(e.mode, F_RDLCK);
        }
    }
    EXPECT_TRUE(found_old_data);
    // Kernel OFD state is genuinely still F_WRLCK, so readers get EAGAIN/EACCES.
    EXPECT_EQ(query_ofd_kernel_lock_type(old_data_lock, F_RDLCK), F_WRLCK);
    EXPECT_EQ(probe_ofd_lock_compat(old_data_lock, F_RDLCK), -1);
    EXPECT_TRUE(errno == EAGAIN || errno == EACCES);
    // Moved path was atomically downgraded to F_RDLCK (blocks writers, allows readers).
    EXPECT_EQ(query_ofd_kernel_lock_type(moved_path_lock, F_WRLCK), F_RDLCK);

    // Once ENOMEM clears, retry completes the atomic F_OFD_SETLK downgrade.
    EXPECT_EQ(ublk_retry_pending_lower_downgrades(rw), 0);
    for (const auto &e : rw.lower_lock.entries)
        EXPECT_EQ(e.mode, F_RDLCK);
    // Another reader can now acquire F_RDLCK on both old_data and moved_path,
    // while writers are still blocked on both.
    EXPECT_EQ(query_ofd_kernel_lock_type(old_data_lock, F_WRLCK), F_RDLCK);
    EXPECT_EQ(probe_ofd_lock_compat(old_data_lock, F_RDLCK), 0);
    EXPECT_EQ(probe_ofd_lock_compat(old_data_lock, F_WRLCK), -1);
    EXPECT_TRUE(errno == EAGAIN || errno == EACCES);
    EXPECT_EQ(probe_ofd_lock_compat(moved_path_lock, F_RDLCK), 0);
    EXPECT_EQ(probe_ofd_lock_compat(moved_path_lock, F_WRLCK), -1);
    EXPECT_TRUE(errno == EAGAIN || errno == EACCES);

    rw.reset();
    for (const auto &p : {old_data_lock, old_idx_lock, new_data_lock, moved_path_lock})
        ::unlink(p.c_str());
    ::rmdir(dir.c_str());
}

TEST(snapshot_locks, handover_preserves_inode_locks_even_if_paths_vanish) {
    std::string dir = "/tmp/ublk_vanish_test_" + std::to_string(::getpid());
    ::mkdir(dir.c_str(), 0700);
    std::string layer_file = dir + "/sealed.lsmt";
    std::string ino_lock = dir + "/ino_sealed.lock";
    std::string upper_ino_lock = dir + "/ino_upper.lock";
    int lfd = ::open(layer_file.c_str(), O_CREAT | O_RDWR | O_CLOEXEC, 0600);
    ASSERT_GE(lfd, 0);
    ::close(lfd);

    UblkRwLock rw;
    int fd_sealed = open_locked_tmp(ino_lock, F_WRLCK);
    ASSERT_GE(fd_sealed, 0);
    rw.upper_lock.add("ino_sealed", fd_sealed, F_WRLCK);

    UblkLockGroup pending_upper;
    UblkLockGroup pending_lower;
    int fd_upper = open_locked_tmp(upper_ino_lock, F_WRLCK);
    ASSERT_GE(fd_upper, 0);
    pending_upper.add("ino_upper", fd_upper, F_WRLCK);

    // Precomputed keys from pre-commit fstat(); now delete the backing layer
    // path BEFORE handover runs to verify handover never calls stat() on it.
    ASSERT_EQ(::unlink(layer_file.c_str()), 0);
    ASSERT_NE(::access(layer_file.c_str(), F_OK), 0);

    std::vector<std::string> final_upper = {"ino_upper"};
    std::vector<std::string> final_lower = {"ino_sealed"};
    UblkHandoverScratch scratch;
    ublk_prepare_handover_scratch(rw, pending_upper, pending_lower, scratch);
    EXPECT_EQ(ublk_handover_snapshot_locks(rw, final_upper, final_lower,
                                           pending_upper, pending_lower, scratch),
              0);
    EXPECT_TRUE(rw.upper_lock.contains("ino_upper"));
    EXPECT_TRUE(rw.lower_lock.contains("ino_sealed"));
    // Inode lock is still actively held in F_RDLCK (blocks writers, allows readers).
    EXPECT_EQ(query_ofd_kernel_lock_type(ino_lock, F_WRLCK), F_RDLCK);
    EXPECT_EQ(probe_ofd_lock_compat(ino_lock, F_RDLCK), 0);
    EXPECT_EQ(probe_ofd_lock_compat(ino_lock, F_WRLCK), -1);
    EXPECT_TRUE(errno == EAGAIN || errno == EACCES);

    rw.reset();
    for (const auto &p : {ino_lock, upper_ino_lock})
        ::unlink(p.c_str());
    ::rmdir(dir.c_str());
}

TEST(snapshot_locks, waiter_completes_without_touching_deleted_device_state) {
    // Reproduces the exact completion race: queue thread finishes the snapshot,
    // clears snapshot_active, and signals the waiter; a concurrent teardown
    // destroys the device state BEFORE the waiter resumes. The waiter reads
    // only the standalone refcounted request object and returns cleanly.
    struct StandaloneReq {
        std::mutex mu;
        std::condition_variable cv;
        std::atomic<int> refcount{2};
        std::atomic<bool> finished{false};
        int ret = -1;
        int err_no = 0;
        bool downgrade_failed = false;
        void release() {
            if (refcount.fetch_sub(1, std::memory_order_acq_rel) == 1)
                delete this;
        }
    };
    struct FakeDev {
        int dev_id = 42;
        std::atomic<bool> snapshot_active{true};
    };

    auto *dev = new FakeDev();
    auto *req = new StandaloneReq();

    std::mutex gate_mu;
    std::condition_variable gate_cv;
    bool dev_deleted = false;
    int waiter_rc = -999;
    std::string waiter_err;

    std::thread waiter([&]() {
        // Wait until queue finishes AND concurrent deleter destroys `dev`.
        {
            std::unique_lock<std::mutex> lk(req->mu);
            req->cv.wait(lk, [&]() { return req->finished.load(std::memory_order_acquire); });
        }
        {
            std::unique_lock<std::mutex> lk(gate_mu);
            gate_cv.wait(lk, [&]() { return dev_deleted; });
        }
        // `dev` is already deleted here; waiter must touch ONLY `req`.
        int ret = req->ret;
        int err_no = req->err_no;
        bool dg = req->downgrade_failed;
        req->release();
        waiter_rc = ublk_format_snapshot_result(ret, err_no, dg, false, waiter_err);
    });

    // Queue thread completes snapshot and clears snapshot_active BEFORE signaling.
    req->ret = 0;
    req->err_no = 0;
    req->downgrade_failed = false;
    dev->snapshot_active.store(false, std::memory_order_release);
    {
        std::lock_guard<std::mutex> lk(req->mu);
        req->finished.store(true, std::memory_order_release);
    }
    req->cv.notify_one();
    req->release();

    // Concurrent /v1/del observes snapshot_active == false and destroys FakeDev
    // while waiter has not yet resumed.
    ASSERT_FALSE(dev->snapshot_active.load(std::memory_order_acquire));
    delete dev;
    dev = nullptr;
    {
        std::lock_guard<std::mutex> lk(gate_mu);
        dev_deleted = true;
    }
    gate_cv.notify_one();

    waiter.join();
    EXPECT_EQ(waiter_rc, 0);
    EXPECT_TRUE(waiter_err.empty());
}

TEST(snapshot_locks, format_result_maps_downgrade_and_commit_phase_errors) {
    std::string err;
    EXPECT_EQ(ublk_format_snapshot_result(-1, ENOMEM, true, true, err), -1);
    EXPECT_NE(err.find("downgrade"), std::string::npos);

    err.clear();
    EXPECT_EQ(ublk_format_snapshot_result(-1, EINVAL, false, false, err), -3);
    EXPECT_EQ(ublk_format_snapshot_result(-1, ENXIO, false, false, err), -3);
    EXPECT_EQ(ublk_format_snapshot_result(-1, EISDIR, false, false, err), -3);
    // Commit-phase EISDIR/ENOENT are storage errors (500), never 400 client config errors.
    EXPECT_EQ(ublk_format_snapshot_result(-1, EISDIR, false, true, err), -1);
    EXPECT_EQ(ublk_format_snapshot_result(-1, ENOENT, false, true, err), -1);
    EXPECT_EQ(ublk_format_snapshot_result(-1, EEXIST, false, true, err), -4);
    EXPECT_EQ(ublk_format_snapshot_result(-1, EBUSY, false, true, err), -4);
    EXPECT_EQ(ublk_format_snapshot_result(0, 0, false, true, err), 0);
}

