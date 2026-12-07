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
#include "../ublk_device.h"

#include <errno.h>
#include <gtest/gtest.h>
#include <sys/file.h>
#include <sys/stat.h>
#include <unistd.h>

#include <cstdlib>
#include <fstream>
#include <string>

namespace {

struct TempDirGuard {
    std::string path;
    explicit TempDirGuard(std::string p) : path(std::move(p)) {}
    ~TempDirGuard() {
        if (!path.empty()) {
            std::string cmd = "rm -rf " + path;
            (void)std::system(cmd.c_str());
        }
    }
};

std::string make_temp_dir() {
    char tmpl[] = "/tmp/obd_rwlock_test_XXXXXX";
    char *p = mkdtemp(tmpl);
    EXPECT_NE(p, nullptr);
    return p ? std::string(p) : std::string();
}

void write_text(const std::string &path, const std::string &content) {
    std::ofstream out(path, std::ios::trunc);
    ASSERT_TRUE(out.good()) << path;
    out << content;
    ASSERT_TRUE(out.good()) << path;
}

// Simulates worst-case Linux non-atomic flock(2) downgrade failure: LOCK_EX is
// lost on the fd and flock returns -1 / EWOULDBLOCK.
int fail_flock_and_unlock(int fd, int /*op*/) {
    ::flock(fd, LOCK_UN);
    errno = EWOULDBLOCK;
    return -1;
}

// Simulates kernel error on downgrade where the fd retains LOCK_EX.
int fail_flock_keep_ex(int /*fd*/, int /*op*/) {
    errno = EIO;
    return -1;
}

} // namespace

TEST(ublk_rwlock, handoff_downgrade_failure_preserves_write_protection) {
    TempDirGuard root_guard(make_temp_dir());
    const std::string &root = root_guard.path;
    ASSERT_FALSE(root.empty());
    std::string cache_dir = root + "/cache";
    std::string other_cache_dir = root + "/cache2";
    std::string base = root + "/base.lsmt";
    std::string u0_data = root + "/u0.data";
    std::string u0_hardlink = root + "/u0_alias.data";
    std::string u0_idx = root + "/u0.index";
    std::string u1_data = root + "/u1.data";
    std::string u1_idx = root + "/u1.index";
    std::string cfg0_path = root + "/cfg0.json";
    std::string stale_cfg0_path = root + "/stale_cfg0.json";
    std::string hardlink_cfg0_path = root + "/hardlink_cfg0.json";
    std::string cfg1_path = root + "/cfg1.json";

    write_text(base, "base");
    write_text(u0_data, "u0");
    ASSERT_EQ(::link(u0_data.c_str(), u0_hardlink.c_str()), 0);
    write_text(u0_idx, "i0");
    write_text(u1_data, "u1");
    write_text(u1_idx, "i1");

    std::string cfg0_json = std::string(R"({"lowers":[{"file":")") + base +
                            R"("}],"upper":{"data":")" + u0_data +
                            R"(","index":")" + u0_idx + R"("}})";
    std::string hardlink_cfg0_json = std::string(R"({"lowers":[{"file":")") + base +
                                     R"("}],"upper":{"data":")" + u0_hardlink +
                                     R"(","index":")" + u0_idx + R"("}})";
    std::string cfg1_json = std::string(R"({"lowers":[{"file":")") + base +
                            R"("},{"file":")" + u0_data +
                            R"("}],"upper":{"data":")" + u1_data +
                            R"(","index":")" + u1_idx + R"("}})";
    write_text(cfg0_path, cfg0_json);
    write_text(stale_cfg0_path, cfg0_json);
    write_text(hardlink_cfg0_path, hardlink_cfg0_json);
    write_text(cfg1_path, cfg1_json);

    // Case 1: injected downgrade failure that even drops LOCK_EX on the inode
    // fd must still block RW leases in the same cache dir via BOTH the original
    // path AND a pre-existing hardlink alias (by inode via pre-commit guard).
    {
        UblkRwLock cur_lock;
        ASSERT_EQ(ublk_acquire_rw_lock(cfg0_path, cfg0_json, cache_dir, cur_lock, true), 0);
        {
            UblkRwLock next_lock;
            ASSERT_EQ(ublk_acquire_snapshot_upper_locks(cfg1_json, cache_dir, cur_lock, next_lock),
                      0);
            ASSERT_EQ(ublk_prepare_snapshot_lower_guards(cur_lock, cache_dir, next_lock), 0);
            cur_lock.handoff_after_snapshot(next_lock, cfg1_json, fail_flock_and_unlock);
        } // next_lock destructs here

        UblkRwLock probe;
        EXPECT_EQ(ublk_acquire_rw_lock(stale_cfg0_path, cfg0_json, cache_dir, probe, true), -2);
        EXPECT_EQ(ublk_acquire_rw_lock(hardlink_cfg0_path, hardlink_cfg0_json, cache_dir, probe,
                                       true),
                  -2);
        // Snapshot request whose new upper aliases this device's own sealed lower
        // (directly or via hardlink) must return -3 (400), not -2 (409).
        std::string alias_snap_json = std::string(R"({"lowers":[{"file":")") + base +
                                      R"("},{"file":")" + u0_data + R"("},{"file":")" + u1_data +
                                      R"("}],"upper":{"data":")" + u0_hardlink +
                                      R"(","index":")" + root + R"(/u2.index"}})";
        UblkRwLock alias_next;
        EXPECT_EQ(ublk_acquire_snapshot_upper_locks(alias_snap_json, cache_dir, cur_lock,
                                                    alias_next),
                  -3);

        cur_lock.reset();
        EXPECT_EQ(ublk_acquire_rw_lock(hardlink_cfg0_path, hardlink_cfg0_json, cache_dir, probe,
                                       true),
                  0);
    }

    // Case 2: injected downgrade failure (EIO) leaving LOCK_EX on the fd must
    // block stale RW mounts in both the same cache dir and a separate cache dir
    // (including via hardlink alias).
    {
        UblkRwLock cur_lock;
        ASSERT_EQ(ublk_acquire_rw_lock(cfg0_path, cfg0_json, cache_dir, cur_lock, true), 0);
        {
            UblkRwLock next_lock;
            ASSERT_EQ(ublk_acquire_snapshot_upper_locks(cfg1_json, cache_dir, cur_lock, next_lock),
                      0);
            ASSERT_EQ(ublk_prepare_snapshot_lower_guards(cur_lock, cache_dir, next_lock), 0);
            cur_lock.handoff_after_snapshot(next_lock, cfg1_json, fail_flock_keep_ex);
        }

        UblkRwLock probe;
        EXPECT_EQ(ublk_acquire_rw_lock(stale_cfg0_path, cfg0_json, cache_dir, probe, true), -2);
        EXPECT_EQ(ublk_acquire_rw_lock(hardlink_cfg0_path, hardlink_cfg0_json, cache_dir, probe,
                                       true),
                  -2);
        EXPECT_EQ(ublk_acquire_rw_lock(stale_cfg0_path, cfg0_json, other_cache_dir, probe, true),
                  -2);

        cur_lock.reset();
        EXPECT_EQ(ublk_acquire_rw_lock(stale_cfg0_path, cfg0_json, other_cache_dir, probe, true),
                  0);
    }

    // Case 3: move-snapshot downgrade failure must still block same-cache-dir
    // RW mounts targeting either the moved sealed lower OR a pre-existing
    // hardlink to the same inode (zero post-commit lock creation required).
    {
        std::string moved = root + "/s0_moved.lsmt";
        std::string move_cfg1_json = std::string(R"({"lowers":[{"file":")") + base +
                                     R"("},{"file":")" + moved +
                                     R"("}],"upper":{"data":")" + u1_data +
                                     R"(","index":")" + u1_idx + R"("}})";
        std::string stale_moved_rw_path = root + "/stale_moved_rw.json";
        std::string stale_moved_rw_json = std::string(R"({"lowers":[{"file":")") + base +
                                          R"("}],"upper":{"data":")" + moved +
                                          R"(","index":")" + u0_idx + R"("}})";
        write_text(stale_moved_rw_path, stale_moved_rw_json);

        UblkRwLock cur_lock;
        ASSERT_EQ(ublk_acquire_rw_lock(cfg0_path, cfg0_json, cache_dir, cur_lock, true), 0);
        {
            UblkRwLock next_lock;
            ASSERT_EQ(
                ublk_acquire_snapshot_upper_locks(move_cfg1_json, cache_dir, cur_lock, next_lock),
                0);
            ASSERT_EQ(ublk_prepare_snapshot_lower_guards(cur_lock, cache_dir, next_lock), 0);
            ASSERT_EQ(::rename(u0_data.c_str(), moved.c_str()), 0);
            cur_lock.handoff_after_snapshot(next_lock, move_cfg1_json, fail_flock_and_unlock);
        }

        UblkRwLock probe;
        EXPECT_EQ(ublk_acquire_rw_lock(stale_moved_rw_path, stale_moved_rw_json, cache_dir, probe,
                                       true),
                  -2);
        EXPECT_EQ(ublk_acquire_rw_lock(hardlink_cfg0_path, hardlink_cfg0_json, cache_dir, probe,
                                       true),
                  -2);
        cur_lock.reset();
        EXPECT_EQ(ublk_acquire_rw_lock(stale_moved_rw_path, stale_moved_rw_json, cache_dir, probe,
                                       true),
                  0);
    }
}

TEST(ublk_rwlock, unused_lower_fallback_dir_does_not_reject_mount) {
    TempDirGuard root_guard(make_temp_dir());
    const std::string &root = root_guard.path;
    ASSERT_FALSE(root.empty());
    std::string cache_dir = root + "/cache";
    std::string real_lower = root + "/real.lsmt";
    std::string dir_a = root + "/dir_a";
    std::string dir_b = root + "/dir_b";
    std::string fifo_lower = root + "/block.fifo";
    std::string loop_lower = root + "/loop_dir";
    std::string cfg_path = root + "/cfg.json";

    write_text(real_lower, "lower");
    ASSERT_EQ(::mkdir(dir_a.c_str(), 0755), 0);
    ASSERT_EQ(::mkdir((dir_a + "/.commit").c_str(), 0755), 0);
    ASSERT_EQ(::mkdir(dir_b.c_str(), 0755), 0);
    write_text(dir_b + "/overlaybd.commit", "commit");
    ASSERT_EQ(::mkdir((dir_b + "/.commit").c_str(), 0755), 0);
    ASSERT_EQ(::mkfifo(fifo_lower.c_str(), 0644), 0);
    ASSERT_EQ(::symlink(loop_lower.c_str(), loop_lower.c_str()), 0);

    // 1. Valid lower.file must not be rejected because unused dir/.commit is a directory.
    std::string cfg1 = std::string(R"({"lowers":[{"file":")") + real_lower +
                       R"(","dir":")" + dir_a + R"("}]})";
    write_text(cfg_path, cfg1);
    {
        UblkRwLock lock;
        EXPECT_EQ(ublk_acquire_rw_lock(cfg_path, cfg1, cache_dir, lock, true), 0);
    }

    // 2. Valid dir/overlaybd.commit must not be rejected because unused dir/.commit is a directory.
    std::string cfg2 = std::string(R"({"lowers":[{"dir":")") + dir_b + R"("}]})";
    write_text(cfg_path, cfg2);
    {
        UblkRwLock lock;
        EXPECT_EQ(ublk_acquire_rw_lock(cfg_path, cfg2, cache_dir, lock, true), 0);
    }

    // 3. Selected FIFO lower.file must still fail fast with -3 / EINVAL.
    std::string cfg3 = std::string(R"({"lowers":[{"file":")") + fifo_lower +
                       R"(","dir":")" + dir_b + R"("}]})";
    write_text(cfg_path, cfg3);
    {
        UblkRwLock lock;
        errno = 0;
        EXPECT_EQ(ublk_acquire_rw_lock(cfg_path, cfg3, cache_dir, lock, true), -3);
        EXPECT_EQ(errno, EINVAL);
    }

    // 4. ELOOP on preferred lower.file must fail (matching ImageFile::open_localfile())
    // rather than silently falling through to dir/overlaybd.commit, whereas ENOENT
    // falls through cleanly.
    std::string cfg4 = std::string(R"({"lowers":[{"file":")") + loop_lower +
                       R"(/bad.lsmt","dir":")" + dir_b + R"("}]})";
    write_text(cfg_path, cfg4);
    {
        UblkRwLock lock;
        EXPECT_EQ(ublk_acquire_rw_lock(cfg_path, cfg4, cache_dir, lock, true), -1);
    }
    std::string cfg5 = std::string(R"({"lowers":[{"file":")") + root +
                       R"(/missing.lsmt","dir":")" + dir_b + R"("}]})";
    write_text(cfg_path, cfg5);
    {
        UblkRwLock lock;
        EXPECT_EQ(ublk_acquire_rw_lock(cfg_path, cfg5, cache_dir, lock, true), 0);
    }
}
