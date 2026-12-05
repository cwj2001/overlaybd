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
#include <atomic>
#include <cstdint>
#include <errno.h>
#include <fcntl.h>
#include <limits.h>
#include <memory>
#include <stdio.h>
#include <stdlib.h>
#include <string>
#include <sys/stat.h>
#include <sys/syscall.h>
#include <sys/types.h>
#include <unistd.h>
#include <vector>
#include <algorithm>

#include <photon/common/alog.h>
#include <photon/common/alog-stdstring.h>
#include <photon/fs/filesystem.h>
#include <photon/fs/aligned-file.h>
#include <photon/fs/localfs.h>
#include "overlaybd/lsmt/file.h"
#include "overlaybd/lsmt/index.h"
#include "overlaybd/zfile/zfile.h"
#include "config.h"
#include "image_file.h"
#include "path_resolve.h"
#include "switch_file.h"
#include "overlaybd/gzip/gz.h"
#include "overlaybd/gzindex/gzfile.h"
#include "overlaybd/tar/tar_file.h"
#ifdef PHOTON_ENABLE_RESIZE
#include <photon/fs/extfs/extfs.h>
#endif

#define PARALLEL_LOAD_INDEX 32
using namespace photon::fs;

static const char *SNAPSHOT_SUFFIX = ".snapshot";
static const char *SNAPSHOT_UNDO_SUFFIX = ".snapshot.undo";
static const uint64_t MAX_CONFIG_BYTES = 8 << 20;

// glibc 2.19 introduced O_TMPFILE; the value is the same on the architectures
// overlaybd targets, and a kernel without support rejects the open call
#ifndef O_TMPFILE
#define O_TMPFILE (020000000 | O_DIRECTORY)
#endif

static std::string parent_dir(const std::string &path) {
    auto slash = path.find_last_of('/');
    if (slash == std::string::npos)
        return ".";
    return slash == 0 ? std::string("/") : path.substr(0, slash);
}

static int write_all(int fd, const std::string &content) {
    for (size_t done = 0; done < content.size();) {
        auto n = ::write(fd, content.data() + done, content.size() - done);
        if (n < 0 && errno == EINTR)
            continue;
        if (n <= 0)
            return -1;
        done += n;
    }
    return 0;
}

static int write_journal(const std::string &path, const std::string &content,
                         struct stat *st_out = nullptr,
                         const std::function<int(uint64_t, uint64_t)> &lock_inode_fn = nullptr,
                         int *lock_fd_out = nullptr) {
    if (lock_fd_out != nullptr)
        *lock_fd_out = -1;
    auto dir = parent_dir(path);
    int fd = ::open(dir.c_str(), O_TMPFILE | O_WRONLY | O_CLOEXEC, 0600);
    if (fd < 0) {
        if (errno == EOPNOTSUPP || errno == ENOTSUP)
            errno = ENOSYS; // distinguish storage O_TMPFILE lack from config ENOTSUP
        LOG_ERRNO_RETURN(0, -1, "open(`) for an unnamed file failed", dir);
    }
    DEFER(::close(fd));
    if (write_all(fd, content) != 0)
        LOG_ERRNO_RETURN(0, -1, "write ` failed", path);
    struct stat st = {};
    if (::fstat(fd, &st) != 0)
        LOG_ERRNO_RETURN(0, -1, "fstat ` failed", path);
    if (st_out != nullptr)
        *st_out = st;
    int lock_fd = -1;
    if (lock_inode_fn != nullptr) {
        // Acquire exclusive inode lock BEFORE linkat() publishes the journal
        // into the directory so no concurrent resultFile can truncate it.
        lock_fd = lock_inode_fn(static_cast<uint64_t>(st.st_dev),
                                static_cast<uint64_t>(st.st_ino));
        if (lock_fd < 0)
            LOG_ERROR_RETURN(EBUSY, -1, "failed to lock journal inode for `", path);
    }
    auto proc = "/proc/self/fd/" + std::to_string(fd);
    if (::linkat(AT_FDCWD, proc.c_str(), AT_FDCWD, path.c_str(), AT_SYMLINK_FOLLOW) != 0) {
        int saved = errno;
        if (lock_fd >= 0)
            ::close(lock_fd);
        errno = saved;
        if (saved == EEXIST)
            LOG_ERROR_RETURN(EEXIST, -1, "` already exists, refusing to replace it.", path);
        LOG_ERRNO_RETURN(0, -1, "link ` into place failed", path);
    }
    if (lock_fd_out != nullptr) {
        *lock_fd_out = lock_fd;
    } else if (lock_fd >= 0) {
        ::close(lock_fd);
    }
    return 0;
}

static int read_regular_fd_content(int fd, const std::string &path, std::string &content,
                                   struct stat *st_out = nullptr) {
    struct stat st = {};
    if (::fstat(fd, &st) != 0)
        LOG_ERRNO_RETURN(0, -1, "fstat(`) failed", path);
    if (!S_ISREG(st.st_mode))
        LOG_ERROR_RETURN(EINVAL, -1, "` is not a regular file", path);
    if ((uint64_t)st.st_size > MAX_CONFIG_BYTES)
        LOG_ERROR_RETURN(EINVAL, -1, "` is larger than ` bytes", path, MAX_CONFIG_BYTES);
    content.resize(st.st_size);
    for (size_t done = 0; done < content.size();) {
        auto ret = ::read(fd, &content[done], content.size() - done);
        if (ret < 0 && errno == EINTR)
            continue;
        if (ret < 0)
            LOG_ERRNO_RETURN(0, -1, "read(`) failed", path);
        if (ret == 0)
            LOG_ERROR_RETURN(EIO, -1, "` shrank while being read", path);
        done += ret;
    }
    if (st_out != nullptr)
        *st_out = st;
    return 0;
}

static int read_file_content(const std::string &path, std::string &content) {
    int fd = ::open(path.c_str(), O_RDONLY | O_NONBLOCK | O_CLOEXEC);
    if (fd < 0)
        LOG_ERRNO_RETURN(0, -1, "open(`) failed", path);
    DEFER(::close(fd));
    return read_regular_fd_content(fd, path, content);
}

// Open without following a final symlink, verify S_ISREG, read full bytes from
// that exact fd, and return its fstat() identity. When fd_out is provided,
// ownership of the open fd is transferred to the caller so the inode cannot be
// recycled before a subsequent same-inode unlink.
static int read_regular_nofollow(const std::string &path, std::string &content,
                                 struct stat &st_out, int *fd_out = nullptr,
                                 const std::function<int(uint64_t, uint64_t)> &lock_inode_fn = nullptr,
                                 int *lock_fd_out = nullptr) {
    st_out = {};
    if (fd_out != nullptr)
        *fd_out = -1;
    if (lock_fd_out != nullptr)
        *lock_fd_out = -1;
    int fd = ::open(path.c_str(), O_RDONLY | O_NOFOLLOW | O_NONBLOCK | O_CLOEXEC);
    if (fd < 0) {
        int saved = errno;
        if (saved == ELOOP)
            saved = EINVAL;
        errno = saved;
        LOG_ERRNO_RETURN(0, -1, "open(`, O_NOFOLLOW) failed", path);
    }
    struct stat st = {};
    if (::fstat(fd, &st) != 0) {
        int saved = errno;
        ::close(fd);
        errno = saved;
        LOG_ERRNO_RETURN(0, -1, "fstat(`) failed", path);
    }
    if (!S_ISREG(st.st_mode)) {
        ::close(fd);
        LOG_ERROR_RETURN(EINVAL, -1, "` is not a regular file", path);
    }
    int lock_fd = -1;
    if (lock_inode_fn != nullptr) {
        lock_fd = lock_inode_fn(static_cast<uint64_t>(st.st_dev),
                                static_cast<uint64_t>(st.st_ino));
        if (lock_fd < 0) {
            ::close(fd);
            LOG_ERROR_RETURN(EBUSY, -1, "failed to lock inode for `", path);
        }
    }
    if (read_regular_fd_content(fd, path, content, &st_out) != 0) {
        int saved = errno;
        if (lock_fd >= 0)
            ::close(lock_fd);
        ::close(fd);
        errno = saved;
        return -1;
    }
    if (fd_out != nullptr) {
        *fd_out = fd;
    } else {
        ::close(fd);
    }
    if (lock_fd_out != nullptr) {
        *lock_fd_out = lock_fd;
    } else if (lock_fd >= 0) {
        ::close(lock_fd);
    }
    return 0;
}

static std::string absolute_path(const std::string &path) {
    if (!path.empty() && path[0] == '/')
        return path;
    char buf[PATH_MAX];
    if (getcwd(buf, sizeof(buf)) == nullptr)
        return path;
    return std::string(buf) + "/" + path;
}

static int mkdir_p_track(const std::string &path, std::vector<std::string> &created_dirs) {
    if (path.empty()) {
        errno = EINVAL;
        return -1;
    }
    struct stat st = {};
    if (::stat(path.c_str(), &st) == 0) {
        if (S_ISDIR(st.st_mode))
            return 0;
        errno = ENOTDIR;
        return -1;
    }
    std::string cur;
    size_t pos = 0;
    if (path[0] == '/') {
        cur = "/";
        pos = 1;
    }
    while (pos < path.size()) {
        while (pos < path.size() && path[pos] == '/')
            pos++;
        if (pos >= path.size())
            break;
        size_t next = path.find('/', pos);
        std::string comp =
            (next == std::string::npos) ? path.substr(pos) : path.substr(pos, next - pos);
        if (cur.empty() || cur == "/")
            cur += comp;
        else
            cur += "/" + comp;
        if (::stat(cur.c_str(), &st) == 0) {
            if (!S_ISDIR(st.st_mode)) {
                errno = ENOTDIR;
                return -1;
            }
        } else if (errno == ENOENT) {
            if (::mkdir(cur.c_str(), 0755) == 0) {
                created_dirs.push_back(cur);
            } else if (errno == EEXIST) {
                if (::stat(cur.c_str(), &st) != 0 || !S_ISDIR(st.st_mode)) {
                    errno = ENOTDIR;
                    return -1;
                }
            } else {
                return -1;
            }
        } else {
            return -1;
        }
        if (next == std::string::npos)
            break;
        pos = next + 1;
    }
    return 0;
}

static void rmdir_tracked(std::vector<std::string> &created_dirs) {
    int saved = errno;
    for (auto it = created_dirs.rbegin(); it != created_dirs.rend(); ++it)
        ::rmdir(it->c_str());
    created_dirs.clear();
    errno = saved;
}

// the record of a move: original path, move target, and optional file identity
// (<st_dev>:<st_ino>) so recovery never confuses another file at either path.
static std::string snapshot_move_record(const std::string &data_path,
                                        const std::string &move_to,
                                        uint64_t dev, uint64_t ino) {
    return absolute_path(data_path) + "\n" + move_to + "\n" +
           std::to_string(dev) + ":" + std::to_string(ino) + "\n";
}

static bool parse_u64_strict(const std::string &s, uint64_t &out) {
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

static int parse_snapshot_move_record(const std::string &record, std::string &data_path,
                                      std::string &move_to, bool *has_id = nullptr,
                                      uint64_t *dev_out = nullptr,
                                      uint64_t *ino_out = nullptr) {
    if (has_id)
        *has_id = false;
    if (record.find('\0') != std::string::npos)
        return -1;
    auto path_end = record.find('\n');
    if (path_end == std::string::npos || path_end == 0)
        return -1;
    auto move_end = record.find('\n', path_end + 1);
    if (move_end == std::string::npos)
        return -1;
    data_path = record.substr(0, path_end);
    move_to = record.substr(path_end + 1, move_end - path_end - 1);
    if (data_path[0] != '/' || move_to.empty() || move_to[0] != '/')
        return -1;
    if (move_end + 1 == record.size())
        return 0; // legacy 2-line format
    auto id_end = record.find('\n', move_end + 1);
    if (id_end == std::string::npos || id_end + 1 != record.size())
        return -1;
    std::string id_line = record.substr(move_end + 1, id_end - move_end - 1);
    auto colon = id_line.find(':');
    if (colon == std::string::npos)
        return -1;
    uint64_t dev = 0, ino = 0;
    if (!parse_u64_strict(id_line.substr(0, colon), dev) ||
        !parse_u64_strict(id_line.substr(colon + 1), ino))
        return -1;
    if (has_id)
        *has_id = true;
    if (dev_out)
        *dev_out = dev;
    if (ino_out)
        *ino_out = ino;
    return 0;
}

// A snapshot journal is recognized by its content (either the full staged
// ImageConfig carrying BOTH at least one valid lower and a non-empty RW upper
// pair, or an empty "{}" crash-recovery marker); arbitrary unrelated JSON or
// read-only configs with empty upper are rejected so foreign files occupying
// the journal name are never deleted.
static bool is_snapshot_record_bytes(const std::string &bytes) {
    if (bytes.empty() || bytes.find('\0') != std::string::npos)
        return false;
    ImageConfigNS::ImageConfig cfg;
    if (!cfg.ParseJSONStream(bytes) || !cfg.IsObject() || !cfg.is_valid())
        return false;
    if (cfg.MemberCount() == 0)
        return true;
    if (!cfg.HasMember("lowers") || !cfg["lowers"].IsArray() ||
        !cfg.HasMember("upper") || !cfg["upper"].IsObject())
        return false;
    bool has_valid_lower = false;
    for (auto &l : cfg.lowers()) {
        if (!l.file().empty() || !l.dir().empty() || !l.digest().empty()) {
            has_valid_lower = true;
            break;
        }
    }
    auto u = cfg.upper();
    return has_valid_lower && !u.data().empty() && !u.index().empty();
}

// a stale `.undo` may belong to a committed move, whose first line names the
// previous upper rather than the current one
static bool is_undo_record_bytes(const std::string &record) {
    std::string data_path, move_to;
    return parse_snapshot_move_record(record, data_path, move_to) == 0;
}

// a dangling symlink occupying the name counts as present, so that it is never
// mistaken for an absent record and deleted
static bool path_exists(const std::string &path) {
    struct stat st;
    return ::lstat(path.c_str(), &st) == 0;
}

// Like path_exists(), but distinguishes ENOENT from non-ENOENT lstat failures
// (e.g. EIO/EACCES) so a transient query error never makes a live two-journal
// snapshot look like a single stale journal to be unlinked.
static int path_exists_checked(const std::string &path, bool &exists_out) {
    struct stat st = {};
    if (::lstat(path.c_str(), &st) == 0) {
        exists_out = true;
        return 0;
    }
    if (errno == ENOENT) {
        exists_out = false;
        return 0;
    }
    exists_out = false;
    return -1;
}

static bool same_file(const std::string &a, const std::string &b) {
    struct stat sa, sb;
    return ::stat(a.c_str(), &sa) == 0 && ::stat(b.c_str(), &sb) == 0 &&
           sa.st_dev == sb.st_dev && sa.st_ino == sb.st_ino;
}

static std::string canonical_path_for_create(const std::string &path) {
    return overlaybd_path::resolve_target_path(path);
}

static std::string path_basename(const std::string &path) {
    auto slash = path.find_last_of('/');
    return (slash == std::string::npos) ? path : path.substr(slash + 1);
}

static bool split_nearest_existing_ancestor(const std::string &canon,
                                            struct stat &anc_st_out,
                                            std::string &rel_out) {
    rel_out.clear();
    if (canon.empty() || canon[0] != '/')
        return false;
    std::string cur = canon;
    while (cur.size() > 1 && cur.back() == '/')
        cur.pop_back();
    std::vector<std::string> tail;
    while (true) {
        if (::stat(cur.c_str(), &anc_st_out) == 0) {
            for (auto it = tail.rbegin(); it != tail.rend(); ++it) {
                if (!rel_out.empty())
                    rel_out.push_back('/');
                rel_out += *it;
            }
            return true;
        }
        if (cur == "/")
            return false;
        auto slash = cur.find_last_of('/');
        if (slash == std::string::npos)
            return false;
        std::string comp = cur.substr(slash + 1);
        if (!comp.empty())
            tail.push_back(std::move(comp));
        cur = (slash == 0) ? std::string("/") : cur.substr(0, slash);
    }
}

static bool paths_alias(const std::string &a, const std::string &b) {
    if (a.empty() || b.empty())
        return false;
    if (a == b || same_file(a, b))
        return true;
    struct stat la = {}, lb = {};
    if (::lstat(a.c_str(), &la) == 0 && ::lstat(b.c_str(), &lb) == 0 &&
        la.st_dev == lb.st_dev && la.st_ino == lb.st_ino)
        return true;
    // Compare immediate (parent dir (dev, ino), basename) so non-existent
    // directory entries accessed through bind-mount aliases collide before
    // any O_CREAT call can materialize them.
    std::string ba = path_basename(a);
    std::string bb = path_basename(b);
    if (!ba.empty() && ba != "." && ba != ".." && ba == bb) {
        struct stat pda = {}, pdb = {};
        if (::stat(parent_dir(a).c_str(), &pda) == 0 &&
            ::stat(parent_dir(b).c_str(), &pdb) == 0 &&
            pda.st_dev == pdb.st_dev && pda.st_ino == pdb.st_ino)
            return true;
    }
    std::string ca = canonical_path_for_create(a);
    std::string cb = canonical_path_for_create(b);
    if (ca.empty() || cb.empty())
        return false;
    if (ca == cb)
        return true;
    struct stat aa = {}, ab = {};
    std::string rela, relb;
    if (split_nearest_existing_ancestor(ca, aa, rela) &&
        split_nearest_existing_ancestor(cb, ab, relb) &&
        aa.st_dev == ab.st_dev && aa.st_ino == ab.st_ino && rela == relb)
        return true;
    return false;
}

static bool is_reserved_config_path(const std::string &path, const std::string &config_path) {
    if (config_path.empty() || path.empty())
        return false;
    return paths_alias(path, config_path) ||
           paths_alias(path, config_path + SNAPSHOT_SUFFIX) ||
           paths_alias(path, config_path + SNAPSHOT_UNDO_SUFFIX);
}

#ifndef RENAME_NOREPLACE
#define RENAME_NOREPLACE (1 << 0)
#endif

static int renameat_noreplace(int olddirfd, const char *oldname,
                              int newdirfd, const char *newname) {
#if defined(__GLIBC__) && (__GLIBC__ > 2 || (__GLIBC__ == 2 && __GLIBC_MINOR__ >= 28))
    return ::renameat2(olddirfd, oldname, newdirfd, newname, RENAME_NOREPLACE);
#elif defined(SYS_renameat2)
    return ::syscall(SYS_renameat2, olddirfd, oldname, newdirfd, newname, RENAME_NOREPLACE);
#else
    (void)olddirfd;
    (void)oldname;
    (void)newdirfd;
    (void)newname;
    errno = ENOSYS;
    return -1;
#endif
}

static int rename_noreplace(const std::string &from, const std::string &to) {
    return renameat_noreplace(AT_FDCWD, from.c_str(), AT_FDCWD, to.c_str());
}

// moves the layer without ever replacing an entry which is already there
static int move_layer(const std::string &from, const std::string &to) {
    if (rename_noreplace(from, to) != 0)
        LOG_ERRNO_RETURN(0, -1, "rename(`) to ` failed", from, to);
    return 0;
}

// Check whether two paths refer to the exact same directory entry (same parent
// directory (st_dev, st_ino) AND same basename). Conservatively returns true
// if either parent directory cannot be stat'd.
static bool same_dir_entry(const std::string &a, const std::string &b) {
    if (a.empty() || b.empty())
        return false;
    struct stat da = {}, db = {};
    if (::stat(parent_dir(a).c_str(), &da) != 0 || ::stat(parent_dir(b).c_str(), &db) != 0)
        return true;
    if (da.st_dev != db.st_dev || da.st_ino != db.st_ino)
        return false;
    return path_basename(a) == path_basename(b);
}

// puts the layer back where it was, verifying file identity and rejecting
// ambiguous states (both paths present, symlinks, or wrong inode) so journals
// are never deleted while the real sealed layer is still stranded at move_to.
static int move_layer_back(const std::string &data_path, const std::string &move_to,
                           bool has_id = false, uint64_t expected_dev = 0,
                           uint64_t expected_ino = 0) {
    struct stat data_st = {}, move_st = {};
    bool data_present = (::lstat(data_path.c_str(), &data_st) == 0);
    int data_err = data_present ? 0 : errno;
    if (!data_present && data_err != ENOENT) {
        errno = data_err;
        LOG_ERRNO_RETURN(0, -1, "lstat(`) failed", data_path);
    }
    bool move_present = (::lstat(move_to.c_str(), &move_st) == 0);
    int move_err = move_present ? 0 : errno;
    if (!move_present && move_err != ENOENT) {
        errno = move_err;
        LOG_ERRNO_RETURN(0, -1, "lstat(`) failed", move_to);
    }
    if (data_present && move_present) {
        LOG_ERROR_RETURN(EEXIST, -1,
                         "ambiguous snapshot move state: both ` and ` exist.",
                         data_path, move_to);
    }
    if (data_present) {
        if (S_ISLNK(data_st.st_mode))
            LOG_ERROR_RETURN(EINVAL, -1, "` is a symlink, refusing to treat as recovered.",
                             data_path);
        if (has_id && (static_cast<uint64_t>(data_st.st_dev) != expected_dev ||
                       static_cast<uint64_t>(data_st.st_ino) != expected_ino)) {
            LOG_ERROR_RETURN(ESTALE, -1,
                             "` has unexpected inode (expected `:` got `:`), refusing recovery.",
                             data_path, expected_dev, expected_ino,
                             static_cast<uint64_t>(data_st.st_dev),
                             static_cast<uint64_t>(data_st.st_ino));
        }
        return 0;
    }
    if (!move_present)
        LOG_ERROR_RETURN(ENOENT, -1, "` and ` are both gone", data_path, move_to);
    if (S_ISLNK(move_st.st_mode))
        LOG_ERROR_RETURN(EINVAL, -1, "` is a symlink, refusing to move back.", move_to);
    if (has_id && (static_cast<uint64_t>(move_st.st_dev) != expected_dev ||
                   static_cast<uint64_t>(move_st.st_ino) != expected_ino)) {
        LOG_ERROR_RETURN(ESTALE, -1,
                         "` has unexpected inode (expected `:` got `:`), refusing recovery.",
                         move_to, expected_dev, expected_ino,
                         static_cast<uint64_t>(move_st.st_dev),
                         static_cast<uint64_t>(move_st.st_ino));
    }
    if (move_layer(move_to, data_path) != 0)
        return -1;
    // Verify the restored destination path still matches the expected inode
    // (or the pre-rename source inode for legacy 2-line records) before
    // callers discard recovery journals.
    struct stat after_st = {};
    uint64_t check_dev = has_id ? expected_dev : static_cast<uint64_t>(move_st.st_dev);
    uint64_t check_ino = has_id ? expected_ino : static_cast<uint64_t>(move_st.st_ino);
    if (::lstat(data_path.c_str(), &after_st) != 0 || S_ISLNK(after_st.st_mode) ||
        static_cast<uint64_t>(after_st.st_dev) != check_dev ||
        static_cast<uint64_t>(after_st.st_ino) != check_ino) {
        LOG_ERROR_RETURN(ESTALE, -1,
                         "restored ` does not match expected inode `:`, refusing recovery.",
                         data_path, check_dev, check_ino);
    }
    return 0;
}

// Normalize parent dir without following a symlink on the final component so
// a symlink placed at data_path or idx_path after a crash never changes the
// deterministic stage record filename and bypasses recovery validation.
static std::string stage_key_path_nofollow(const std::string &path) {
    if (path.empty())
        return "";
    std::string abs = absolute_path(path);
    auto slash = abs.find_last_of('/');
    std::string dir = (slash == std::string::npos) ? std::string(".")
                                                   : (slash == 0 ? std::string("/") : abs.substr(0, slash));
    std::string base = (slash == std::string::npos) ? abs : abs.substr(slash + 1);
    if (base.empty() || base == "." || base == "..")
        return canonical_path_for_create(abs);
    std::string norm_dir = overlaybd_path::resolve_target_path(dir);
    if (norm_dir.empty())
        norm_dir = dir;
    return (norm_dir == "/" ? std::string("/") : norm_dir + "/") + base;
}

static std::string upper_stage_record_path(const std::string &data_path,
                                           const std::string &idx_path) {
    std::string key_src =
        stage_key_path_nofollow(data_path) + "\n" + stage_key_path_nofollow(idx_path);
    uint64_t h = 14695981039346656037ULL;
    for (unsigned char c : key_src) {
        h ^= c;
        h *= 1099511628211ULL;
    }
    char hex[17];
    snprintf(hex, sizeof(hex), "%016llx", (unsigned long long)h);
    std::string dir = parent_dir(data_path);
    return (dir == "/" ? std::string("/") : dir + "/") + ".obd_stage_" + std::string(hex) + ".tmp";
}

std::string image_upper_stage_record_path(const std::string &data_path,
                                          const std::string &idx_path) {
    if (data_path.empty() || idx_path.empty())
        return "";
    return upper_stage_record_path(data_path, idx_path);
}

static bool same_inode_path(const struct stat &st, const std::string &path) {
    if (path.empty())
        return false;
    struct stat ost = {};
    if (::stat(path.c_str(), &ost) == 0 &&
        st.st_dev == ost.st_dev && st.st_ino == ost.st_ino)
        return true;
    struct stat lst = {};
    return ::lstat(path.c_str(), &lst) == 0 &&
           st.st_dev == lst.st_dev && st.st_ino == lst.st_ino;
}

bool image_config_inode_collides(const rapidjson::Value &cfg,
                                 const std::string &config_path,
                                 const struct stat &st) {
    if (!config_path.empty()) {
        if (same_inode_path(st, config_path) ||
            same_inode_path(st, config_path + SNAPSHOT_SUFFIX) ||
            same_inode_path(st, config_path + SNAPSHOT_UNDO_SUFFIX))
            return true;
    }
    if (!cfg.IsObject())
        return false;
    auto check_str_member = [&](const rapidjson::Value &obj, const char *key) -> bool {
        if (!obj.IsObject() || !obj.HasMember(key) || !obj[key].IsString())
            return false;
        std::string p(obj[key].GetString(), obj[key].GetStringLength());
        return same_inode_path(st, p);
    };
    if (cfg.HasMember("upper") && cfg["upper"].IsObject()) {
        const auto &u = cfg["upper"];
        for (const char *k : {"data", "index", "target", "gzipIndex"}) {
            if (check_str_member(u, k))
                return true;
        }
        if (u.HasMember("data") && u["data"].IsString() &&
            u.HasMember("index") && u["index"].IsString()) {
            std::string ud(u["data"].GetString(), u["data"].GetStringLength());
            std::string ui(u["index"].GetString(), u["index"].GetStringLength());
            if (!ud.empty() && !ui.empty() &&
                same_inode_path(st, upper_stage_record_path(ud, ui)))
                return true;
        }
    }
    if (cfg.HasMember("lowers") && cfg["lowers"].IsArray()) {
        for (const auto &l : cfg["lowers"].GetArray()) {
            if (!l.IsObject())
                continue;
            for (const char *k : {"file", "targetFile", "gzipIndex", "dir"}) {
                if (check_str_member(l, k))
                    return true;
            }
            if (l.HasMember("dir") && l["dir"].IsString()) {
                std::string dir(l["dir"].GetString(), l["dir"].GetStringLength());
                if (!dir.empty()) {
                    for (const std::string &cand :
                         {dir + "/" + COMMIT_FILE_NAME, dir + "/" + LEGACY_COMMIT_FILE_NAME,
                          dir + "/" + SEALED_FILE_NAME, dir + "/" + BKDL::DOWNLOAD_TMP_NAME}) {
                        if (same_inode_path(st, cand))
                            return true;
                    }
                }
            }
        }
    }
    return false;
}

// Unlink `path` ONLY if it is still a non-symlink with exact inode `expected_st`,
// pinned to the parent directory fd so intermediate path symlinks cannot redirect
// the unlink.
// Returns:
//   0 : confirmed removed or already ENOENT
//   1 : occupied by a different inode or symlink (left untouched)
//  -1 : open/fstatat (non-ENOENT) or unlinkat failed
static int unlink_if_same_inode_strict(const std::string &path, const struct stat &expected_st) {
    if (path.empty())
        return 0;
    auto slash = path.find_last_of('/');
    std::string dir = (slash == std::string::npos)
                          ? std::string(".")
                          : (slash == 0 ? std::string("/") : path.substr(0, slash));
    std::string base = (slash == std::string::npos) ? path : path.substr(slash + 1);
    if (base.empty() || base == "." || base == "..") {
        errno = EINVAL;
        return -1;
    }
    int dirfd = ::open(dir.c_str(), O_PATH | O_DIRECTORY | O_CLOEXEC);
    if (dirfd < 0)
        return (errno == ENOENT) ? 0 : -1;
    DEFER(::close(dirfd));
    struct stat cur = {};
    if (::fstatat(dirfd, base.c_str(), &cur, AT_SYMLINK_NOFOLLOW) != 0)
        return (errno == ENOENT) ? 0 : -1;
    if (S_ISLNK(cur.st_mode) || cur.st_dev != expected_st.st_dev ||
        cur.st_ino != expected_st.st_ino)
        return 1;
    if (::unlinkat(dirfd, base.c_str(), 0) != 0 && errno != ENOENT)
        return -1;
    return 0;
}

// Unlink `path` ONLY if it is still a non-symlink with exact inode `expected_st`.
// Returns 0 if removed, already ENOENT, or replaced by another inode; returns -1
// if `lstat` fails (non-ENOENT) or `unlink` fails while the inode still matches.
static int unlink_if_same_inode(const std::string &path, const struct stat &expected_st) {
    int r = unlink_if_same_inode_strict(path, expected_st);
    return (r < 0) ? -1 : 0;
}

bool image_config_path_collides(const rapidjson::Value &cfg,
                                const std::string &config_path,
                                const std::string &candidate_path) {
    if (candidate_path.empty())
        return false;
    if (canonical_path_for_create(candidate_path).empty())
        return true;
    if (is_reserved_config_path(candidate_path, config_path))
        return true;
    if (!cfg.IsObject())
        return false;
    auto check_str_member = [&](const rapidjson::Value &obj, const char *key) -> bool {
        if (!obj.IsObject() || !obj.HasMember(key) || !obj[key].IsString())
            return false;
        std::string p(obj[key].GetString(), obj[key].GetStringLength());
        return !p.empty() && paths_alias(candidate_path, p);
    };
    if (cfg.HasMember("upper") && cfg["upper"].IsObject()) {
        const auto &u = cfg["upper"];
        for (const char *k : {"data", "index", "target", "gzipIndex"}) {
            if (check_str_member(u, k))
                return true;
        }
        if (u.HasMember("data") && u["data"].IsString() &&
            u.HasMember("index") && u["index"].IsString()) {
            std::string ud(u["data"].GetString(), u["data"].GetStringLength());
            std::string ui(u["index"].GetString(), u["index"].GetStringLength());
            if (!ud.empty() && !ui.empty() &&
                paths_alias(candidate_path, upper_stage_record_path(ud, ui)))
                return true;
        }
    }
    if (cfg.HasMember("lowers") && cfg["lowers"].IsArray()) {
        for (const auto &l : cfg["lowers"].GetArray()) {
            if (!l.IsObject())
                continue;
            for (const char *k : {"file", "targetFile", "gzipIndex", "dir"}) {
                if (check_str_member(l, k))
                    return true;
            }
            if (l.HasMember("dir") && l["dir"].IsString()) {
                std::string dir(l["dir"].GetString(), l["dir"].GetStringLength());
                if (!dir.empty()) {
                    for (const std::string &cand :
                         {dir + "/" + COMMIT_FILE_NAME, dir + "/" + LEGACY_COMMIT_FILE_NAME,
                          dir + "/" + SEALED_FILE_NAME, dir + "/" + BKDL::DOWNLOAD_TMP_NAME}) {
                        if (paths_alias(candidate_path, cand))
                            return true;
                    }
                }
            }
        }
    }
    return false;
}

bool image_config_result_file_collides(const rapidjson::Value &cfg,
                                       const std::string &config_path) {
    if (!cfg.IsObject() || !cfg.HasMember("resultFile") || !cfg["resultFile"].IsString())
        return false;
    std::string result_file(cfg["resultFile"].GetString(),
                            cfg["resultFile"].GetStringLength());
    return image_config_path_collides(cfg, config_path, result_file);
}

static bool layer_config_equal(ImageConfigNS::LayerConfig &a, ImageConfigNS::LayerConfig &b) {
    return a.file() == b.file() && a.gzipIndex() == b.gzipIndex() &&
           a.targetFile() == b.targetFile() && a.dir() == b.dir() &&
           a.digest() == b.digest() && a.targetDigest() == b.targetDigest() &&
           a.size() == b.size();
}

// a retry after a lost response describes exactly the committed stack
static bool snapshot_request_matches(ImageConfigNS::ImageConfig &committed,
                                     ImageConfigNS::ImageConfig &request) {
    auto committed_lowers = committed.lowers();
    auto request_lowers = request.lowers();
    if (committed_lowers.size() != request_lowers.size())
        return false;
    for (size_t i = 0; i < committed_lowers.size(); i++) {
        if (!layer_config_equal(committed_lowers[i], request_lowers[i]))
            return false;
    }
    auto committed_upper = committed.upper();
    auto request_upper = request.upper();
    return committed_upper.index() == request_upper.index() &&
           committed_upper.data() == request_upper.data() &&
           committed_upper.target() == request_upper.target() &&
           committed_upper.gzipIndex() == request_upper.gzipIndex();
}

// the sealed layer is moved when the request names another path for it, so the
// target must be free and reachable by rename. Validates without creating any
// directories on disk; parent directories are created right before commit.
static int snapshot_move_target(ImageConfigNS::ImageConfig &committed,
                                ImageConfigNS::LayerConfig &appended, std::string &move_to) {
    move_to.clear();
    auto data_path = committed.upper().data();
    if (appended.file() == data_path)
        return 0;
    if (!appended.file().empty() && appended.file().back() == '/')
        LOG_ERROR_RETURN(EINVAL, -1, "snapshot move target ` must not end with '/'.",
                         appended.file());

    move_to = absolute_path(appended.file());
    if (move_to.size() >= PATH_MAX)
        LOG_ERROR_RETURN(ENAMETOOLONG, -1, "snapshot move target path too long.");
    {
        auto slash = move_to.find_last_of('/');
        std::string base =
            (slash == std::string::npos) ? move_to : move_to.substr(slash + 1);
        if (base.empty() || base == "." || base == "..")
            LOG_ERROR_RETURN(EINVAL, -1, "invalid snapshot move target basename: `.", move_to);
        if (base.size() > NAME_MAX)
            LOG_ERROR_RETURN(ENAMETOOLONG, -1, "snapshot move target basename too long.");
    }

    struct stat target, data, parent;
    if (::lstat(appended.file().c_str(), &target) == 0)
        LOG_ERROR_RETURN(EEXIST, -1, "the snapshot target ` already exists.", appended.file());
    if (errno != ENOENT)
        LOG_ERRNO_RETURN(0, -1, "stat(`) failed", appended.file());
    // the undo record is line based, so a path holding a newline can not be stored
    if (data_path.find('\n') != std::string::npos || move_to.find('\n') != std::string::npos)
        LOG_ERROR_RETURN(EINVAL, -1, "` or ` holds a newline, which the move record can not store.",
                         data_path, move_to);
    if (::lstat(data_path.c_str(), &data) != 0)
        LOG_ERRNO_RETURN(0, -1, "lstat(`) failed", data_path);
    // a rename moves the link itself, which would leave the new lower dangling
    if (S_ISLNK(data.st_mode))
        LOG_ERROR_RETURN(EINVAL, -1, "the upper data ` is a symlink, refusing to move it.",
                         data_path);
    std::string canon_move = canonical_path_for_create(move_to);
    if (canon_move.empty())
        LOG_ERROR_RETURN(ELOOP, -1, "cannot resolve snapshot move target `.", move_to);
    if (::lstat(canon_move.c_str(), &target) == 0)
        LOG_ERROR_RETURN(EEXIST, -1, "the snapshot target ` already exists.", appended.file());
    if (errno != ENOENT)
        LOG_ERRNO_RETURN(0, -1, "stat(`) failed", canon_move);

    // Walk parent_dir(move_to) left-to-right mirroring mkdir_p_track without
    // mutating disk: reject '..' crossing non-existent dirs, dangling symlinks,
    // non-directory components, and cross-filesystem targets up front.
    std::string dir = parent_dir(move_to);
    if (::stat("/", &parent) != 0)
        LOG_ERRNO_RETURN(0, -1, "stat(/) failed");
    std::string cur = "/";
    bool missing_prefix = false;
    size_t pos = (!dir.empty() && dir[0] == '/') ? 1 : 0;
    while (pos < dir.size()) {
        while (pos < dir.size() && dir[pos] == '/')
            pos++;
        if (pos >= dir.size())
            break;
        size_t next = dir.find('/', pos);
        std::string comp =
            (next == std::string::npos) ? dir.substr(pos) : dir.substr(pos, next - pos);
        if (comp.size() > NAME_MAX)
            LOG_ERROR_RETURN(ENAMETOOLONG, -1, "snapshot move target directory component too long.");
        if (comp == ".") {
            if (next == std::string::npos)
                break;
            pos = next + 1;
            continue;
        }
        if (comp == "..") {
            if (missing_prefix)
                LOG_ERROR_RETURN(EINVAL, -1,
                                 "snapshot move target ` traverses '..' across non-existent directory.",
                                 move_to);
            cur = (cur == "/") ? "/.." : (cur + "/..");
            struct stat st = {};
            if (::stat(cur.c_str(), &st) != 0)
                LOG_ERRNO_RETURN(0, -1, "stat(`) failed", cur);
            if (!S_ISDIR(st.st_mode))
                LOG_ERROR_RETURN(ENOTDIR, -1, "` is not a directory.", cur);
            parent = st;
        } else {
            cur = (cur == "/") ? ("/" + comp) : (cur + "/" + comp);
            if (!missing_prefix) {
                struct stat st = {};
                if (::stat(cur.c_str(), &st) == 0) {
                    if (!S_ISDIR(st.st_mode))
                        LOG_ERROR_RETURN(ENOTDIR, -1, "` is not a directory.", cur);
                    parent = st;
                } else if (errno == ENOENT) {
                    struct stat lst = {};
                    if (::lstat(cur.c_str(), &lst) == 0)
                        LOG_ERROR_RETURN(ENOTDIR, -1, "` is a dangling symlink.", cur);
                    missing_prefix = true;
                } else {
                    LOG_ERRNO_RETURN(0, -1, "stat(`) failed", cur);
                }
            }
        }
        if (next == std::string::npos)
            break;
        pos = next + 1;
    }
    if (parent.st_dev != data.st_dev)
        LOG_ERROR_RETURN(EXDEV, -1, "` is not on the same file system as `.", move_to, data_path);
    return 0;
}

// Validate top-level non-layer attributes and inherit omitted ones from the
// active config so a minimal snapshot request ({lowers, upper}) preserves
// repoBlobUrl, block4k, download, resultFile, and recordTracePath on disk and
// in memory.
static int merge_and_validate_image_attrs(ImageConfigNS::ImageConfig &committed,
                                          ImageConfigNS::ImageConfig &request,
                                          std::string &serialized_in_out) {
    bool modified = false;
    if (request.HasMember("block4k")) {
        if (request.block4k() != committed.block4k())
            LOG_ERROR_RETURN(EINVAL, -1,
                             "snapshot cannot change block4k from ` to `.",
                             committed.block4k(), request.block4k());
    } else if (committed.HasMember("block4k")) {
        request.AddMember("block4k", committed.block4k(), request.GetAllocator());
        modified = true;
    }

    if (request.HasMember("repoBlobUrl") &&
        request.repoBlobUrl() != committed.repoBlobUrl()) {
        LOG_ERROR_RETURN(EINVAL, -1,
                         "snapshot cannot change repoBlobUrl from ` to `.",
                         committed.repoBlobUrl(), request.repoBlobUrl());
    }

    for (const char *key : {"repoBlobUrl", "download", "resultFile", "recordTracePath"}) {
        if (!request.HasMember(key) && committed.HasMember(key)) {
            rapidjson::Value k(key, request.GetAllocator());
            rapidjson::Value v(committed[key], request.GetAllocator());
            request.AddMember(k, v, request.GetAllocator());
            modified = true;
        }
    }

    if (modified)
        serialized_in_out = request.DumpString();
    return 0;
}

static int validate_snapshot_config(ImageConfigNS::ImageConfig &committed,
                                    ImageConfigNS::ImageConfig &request,
                                    const std::string &config_path,
                                    std::string &move_to) {
    if (committed.accelerationLayer() || request.accelerationLayer())
        LOG_ERROR_RETURN(ENOTSUP, -1, "snapshot is not supported with an acceleration layer");
    auto committed_upper = committed.upper();
    auto request_upper = request.upper();
    if (committed_upper.target() != "" || request_upper.target() != "")
        LOG_ERROR_RETURN(ENOTSUP, -1, "snapshot is not supported with a warpfile upper layer");
    if (request_upper.data().empty() || request_upper.index().empty())
        LOG_ERROR_RETURN(EINVAL, -1, "snapshot upper data and index paths must be non-empty.");
    if (canonical_path_for_create(request_upper.data()).empty() ||
        canonical_path_for_create(request_upper.index()).empty())
        LOG_ERROR_RETURN(ELOOP, -1, "cannot resolve snapshot upper paths.");
    if (paths_alias(request_upper.data(), request_upper.index()))
        LOG_ERROR_RETURN(EINVAL, -1, "snapshot upper.data and upper.index must be distinct: `.",
                         request_upper.data());
    std::string new_stage =
        upper_stage_record_path(request_upper.data(), request_upper.index());
    if (paths_alias(new_stage, request_upper.data()) ||
        paths_alias(new_stage, request_upper.index()))
        LOG_ERROR_RETURN(EINVAL, -1,
                         "snapshot upper path collides with internal staging record `.",
                         new_stage);
    if (is_reserved_config_path(request_upper.data(), config_path) ||
        is_reserved_config_path(request_upper.index(), config_path) ||
        is_reserved_config_path(new_stage, config_path))
        LOG_ERROR_RETURN(EINVAL, -1,
                         "snapshot upper path collides with config or journal path.");
    std::string old_stage =
        (!committed_upper.data().empty() && !committed_upper.index().empty())
            ? upper_stage_record_path(committed_upper.data(), committed_upper.index())
            : std::string();
    for (const auto &cur : {committed_upper.data(), committed_upper.index(),
                            committed_upper.gzipIndex(), committed_upper.target(),
                            old_stage}) {
        if (paths_alias(request_upper.data(), cur) ||
            paths_alias(request_upper.index(), cur) ||
            paths_alias(new_stage, cur))
            LOG_ERROR_RETURN(EINVAL, -1,
                             "The new upper layer(`, `) should be different from the old upper layer(`, `).",
                             request_upper.data(), request_upper.index(),
                             committed_upper.data(), committed_upper.index());
    }

    auto committed_lowers = committed.lowers();
    auto request_lowers = request.lowers();
    if (request_lowers.size() != committed_lowers.size() + 1)
        LOG_ERROR_RETURN(EINVAL, -1, "new lowers count is `, expect ` (the old lowers plus the old upper).",
                         request_lowers.size(), committed_lowers.size() + 1);
    if (request_lowers.size() > static_cast<size_t>(LSMT::MAX_STACK_LAYERS))
        LOG_ERROR_RETURN(EINVAL, -1, "snapshot would exceed maximum lower layer count (` > `).",
                         request_lowers.size(), LSMT::MAX_STACK_LAYERS);
    for (size_t i = 0; i < committed_lowers.size(); i++) {
        if (!layer_config_equal(committed_lowers[i], request_lowers[i]))
            LOG_ERROR_RETURN(EINVAL, -1, "the `-th lower of the new config differs from the current one.",
                             i);
    }
    auto &appended = request_lowers.back();
    if (appended.file().empty())
        LOG_ERROR_RETURN(EINVAL, -1, "snapshot appended lower file path must be non-empty.");
    if (canonical_path_for_create(appended.file()).empty())
        LOG_ERROR_RETURN(ELOOP, -1, "cannot resolve snapshot appended lower path.");
    if (appended.gzipIndex() != "" || appended.targetFile() != "" || appended.dir() != "" ||
        appended.digest() != "" || appended.targetDigest() != "" || appended.size() != 0)
        LOG_ERROR_RETURN(EINVAL, -1,
                         "the last lower(`) should only reference the old upper data(`), got dir(`) digest(`) size(`).",
                         appended.file(), committed_upper.data(), appended.dir(),
                         appended.digest(), appended.size());
    if (snapshot_move_target(committed, appended, move_to) != 0)
        return -1;
    if (!move_to.empty() && is_reserved_config_path(move_to, config_path))
        LOG_ERROR_RETURN(EINVAL, -1, "snapshot move target ` collides with config/journal path.",
                         move_to);
    // Reject new upper or move target colliding with any existing/sealed lower
    // (including local files resolved via lower.dir and background download
    // staging paths) BEFORE creating directories or calling open_upper().
    for (size_t i = 0; i < request_lowers.size(); i++) {
        auto &l = request_lowers[i];
        std::vector<std::string> lower_paths = layer_local_file_candidates(l);
        if (!l.dir().empty())
            lower_paths.push_back(l.dir() + "/" + BKDL::DOWNLOAD_TMP_NAME);
        for (const auto &extra : {l.targetFile(), l.gzipIndex(), l.dir()}) {
            if (!extra.empty())
                lower_paths.push_back(extra);
        }
        for (const auto &lp : lower_paths) {
            if (paths_alias(request_upper.data(), lp) ||
                paths_alias(request_upper.index(), lp) ||
                paths_alias(new_stage, lp))
                LOG_ERROR_RETURN(EINVAL, -1,
                                 "snapshot upper(`, `) collides with lower layer path `.",
                                 request_upper.data(), request_upper.index(), lp);
            if (i < committed_lowers.size() && !move_to.empty() &&
                paths_alias(move_to, lp))
                LOG_ERROR_RETURN(EINVAL, -1,
                                 "snapshot move target ` collides with lower layer path `.",
                                 move_to, lp);
        }
    }
    if (!move_to.empty() &&
        (paths_alias(request_upper.data(), move_to) ||
         paths_alias(request_upper.index(), move_to) ||
         paths_alias(new_stage, move_to) ||
         paths_alias(old_stage, move_to) ||
         paths_alias(committed_upper.index(), move_to) ||
         paths_alias(committed_upper.target(), move_to) ||
         paths_alias(committed_upper.gzipIndex(), move_to)))
        LOG_ERROR_RETURN(EINVAL, -1,
                         "snapshot upper(`, `) collides with snapshot move target `.",
                         request_upper.data(), request_upper.index(), move_to);

    // Reject resultFile colliding with active config, journals, move target,
    // or any lower/upper layer so subsequent reopen's O_TRUNC never clobbers them.
    std::string result_file = request.resultFile();
    if (!result_file.empty()) {
        if (canonical_path_for_create(result_file).empty())
            LOG_ERROR_RETURN(ELOOP, -1, "cannot resolve snapshot resultFile path.");
        if (image_config_result_file_collides(request, config_path))
            LOG_ERROR_RETURN(EINVAL, -1,
                             "snapshot resultFile ` collides with config/journal or layer path.",
                             result_file);
        for (const auto &p : {committed_upper.data(), committed_upper.index(),
                              committed_upper.target(), committed_upper.gzipIndex(),
                              old_stage, move_to}) {
            if (paths_alias(result_file, p))
                LOG_ERROR_RETURN(EINVAL, -1,
                                 "snapshot resultFile ` collides with layer path `.",
                                 result_file, p);
        }
    }
    return 0;
}

int ImageFile::lock_open_ro_file(IFile *file) {
    if (!file || !image_service.on_switch_local_inode)
        return 0;
    struct stat st = {};
    if (file->fstat(&st) != 0)
        LOG_ERRNO_RETURN(0, -1, "fstat local lower file failed");
    int lock_fd = image_service.on_switch_local_inode(static_cast<uint64_t>(st.st_dev),
                                                      static_cast<uint64_t>(st.st_ino));
    if (lock_fd < 0) {
        int saved = errno;
        if (saved == 0 || saved == EAGAIN || saved == EWOULDBLOCK || saved == EACCES)
            saved = EBUSY;
        errno = saved;
        LOG_ERROR_RETURN(saved, -1, "local lower inode `:` is locked by another device",
                         static_cast<uint64_t>(st.st_dev), static_cast<uint64_t>(st.st_ino));
    }
    photon::scoped_lock lk(m_lower_lock_mtx);
    m_lower_lock_fds.push_back(lock_fd);
    return 0;
}

IFile *ImageFile::__open_ro_file(const std::string &path, const std::string &expected_digest) {
    int flags = O_RDONLY;

    LOG_INFO("open ro file: `", path);
    auto ioengine = image_service.global_conf.ioEngine();
    if (ioengine > ImageConfigNS::IOENGINE_IOURING_DIRECT) {
        LOG_WARN("invalid ioengine: `, set to psync", ioengine);
        ioengine = 0;
    }
    bool direct = ioengine == ioengine_libaio ||
                  ioengine == ImageConfigNS::IOENGINE_IOURING_DIRECT;
    if (ImageConfigNS::is_iouring_ioengine(ioengine))
        ioengine = ioengine_iouring;
    if (direct) {
        flags |= O_DIRECT;
        LOG_DEBUG("`: flag add O_DIRECT", path);
    }

    IFile *file = nullptr;
    if (!expected_digest.empty()) {
        // Remote-backed local cache file (lower.dir/overlaybd.commit with
        // digest): open without following a final symlink, acquire the shared
        // inode lock BEFORE hashing, verify SHA-256 on that exact open fd, and
        // reopen via /proc/self/fd so a wrong-digest occupant can never bypass
        // verification on reopen.
        int vfd = ::open(path.c_str(), O_RDONLY | O_NOFOLLOW | O_NONBLOCK | O_CLOEXEC);
        if (vfd < 0) {
            int saved = errno;
            LOG_WARN("open local cached layer ` (O_NOFOLLOW) failed: `", path, strerror(saved));
            errno = (saved == ELOOP) ? EINVAL : saved;
            return nullptr;
        }
        struct stat st = {};
        if (::fstat(vfd, &st) != 0 || !S_ISREG(st.st_mode)) {
            ::close(vfd);
            LOG_WARN("local cached layer ` is not a regular file", path);
            errno = EINVAL;
            return nullptr;
        }
        int lock_fd = -1;
        if (image_service.on_switch_local_inode) {
            lock_fd = image_service.on_switch_local_inode(static_cast<uint64_t>(st.st_dev),
                                                          static_cast<uint64_t>(st.st_ino));
            if (lock_fd < 0) {
                int saved = errno;
                if (saved == 0 || saved == EAGAIN || saved == EWOULDBLOCK || saved == EACCES)
                    saved = EBUSY;
                ::close(vfd);
                set_failed("local lower file is locked: " + path);
                errno = saved;
                LOG_ERROR_RETURN(saved, nullptr, "local lower inode `:` is locked by another device",
                                 static_cast<uint64_t>(st.st_dev),
                                 static_cast<uint64_t>(st.st_ino));
            }
        }
        std::string computed;
        if (!BKDL::verify_fd_sha256(vfd, expected_digest, &computed)) {
            if (lock_fd >= 0)
                ::close(lock_fd);
            ::close(vfd);
            LOG_ERROR("refusing local cached layer ` with mismatched digest (expect: `, got: `)",
                      path, expected_digest, computed);
            errno = EINVAL;
            return nullptr;
        }
        std::string proc_fd = "/proc/self/fd/" + std::to_string(vfd);
        int final_fd = ::open(proc_fd.c_str(), flags | O_CLOEXEC);
        int saved = (final_fd < 0) ? errno : 0;
        ::close(vfd);
        if (final_fd < 0) {
            if (lock_fd >= 0)
                ::close(lock_fd);
            errno = saved;
            set_failed("failed to reopen verified local file " + path);
            LOG_ERRNO_RETURN(0, nullptr, "reopen verified local file ` failed", path);
        }
        file = photon::fs::new_localfile_adaptor(final_fd, ioengine);
        if (!file) {
            ::close(final_fd);
            if (lock_fd >= 0)
                ::close(lock_fd);
            set_failed("failed to wrap verified local file " + path);
            LOG_ERROR_RETURN(ENOMEM, nullptr, "new_localfile_adaptor(`) failed", path);
        }
        if (lock_fd >= 0) {
            photon::scoped_lock lk(m_lower_lock_mtx);
            m_lower_lock_fds.push_back(lock_fd);
        }
    } else {
        file = open_localfile_adaptor(path.c_str(), flags, 0644, ioengine);
        if (!file) {
            set_failed("failed to open local file " + path);
            LOG_ERRNO_RETURN(0, nullptr, "open(`) failed", path);
        }
        if (lock_open_ro_file(file) != 0) {
            int saved = errno;
            set_failed("local lower file is locked: " + path);
            delete file;
            errno = saved;
            return nullptr;
        }
    }

    if (flags & O_DIRECT) {
        LOG_DEBUG("create aligned file. IO_FLAGS: `", flags);
        auto aligned_file = new_aligned_file_adaptor(file, ALIGNMENT_4K, true, true);
        if (!aligned_file) {
            set_failed("failed to open aligned_file_adaptor " + path);
            delete file;
            LOG_ERRNO_RETURN(0, nullptr, "new_aligned_file_adaptor(`) failed", path);
        }
        file = aligned_file;
    }

    auto tar_file = new_tar_file_adaptor(file);
    if (!tar_file) {
        set_failed("failed to open file as tar file " + path);
        delete file;
        LOG_ERROR_RETURN(0, nullptr, "new_tar_file_adaptor(`) failed", path);
    }
    file = tar_file;
    // set to local, no need to switch, for zfile and audit
    ISwitchFile *switch_file = new_switch_file(file, true, path.c_str());
    if (!switch_file) {
        set_failed("failed to open switch file " + path);
        delete file;
        LOG_ERRNO_RETURN(0, nullptr, "new_switch_file(`) failed", path);
    }
    file = switch_file;

    return file;
}

IFile *ImageFile::__open_ro_target_file(const std::string &path) {
    auto file = open_localfile_adaptor(path.c_str(), O_RDONLY, 0644, 0);
    if (!file) {
        set_failed("failed to open local data file " + path);
        LOG_ERRNO_RETURN(0, nullptr, "open(`) failed", path);
    }
    if (lock_open_ro_file(file) != 0) {
        int saved = errno;
        set_failed("local target lower file is locked: " + path);
        delete file;
        errno = saved;
        return nullptr;
    }
    return file;
}

IFile *ImageFile::__open_ro_target_remote(const std::string &dir, const std::string &data_digest,
                                          const uint64_t size, int layer_index) {
    std::string url;

    if (conf.repoBlobUrl() == "") {
        set_failed("empty repoBlobUrl");
        LOG_ERROR_RETURN(0, nullptr, "empty repoBlobUrl for remote layer");
    }
    url = conf.repoBlobUrl();

    if (url[url.length() - 1] != '/')
        url += "/";
    url += data_digest;

    LOG_INFO("open file from remotefs: `", url);
    IFile *remote_file = image_service.global_fs.remote_fs->open(url.c_str(), O_RDONLY);
    if (!remote_file) {
        if (errno == EPERM)
            set_auth_failed();
        else
            set_failed("failed to open remote file " + url);
        LOG_ERROR_RETURN(0, nullptr, "failed to open remote file `", url);
    }

    return remote_file;
}

void get_error_msg(int eno, std::string &err_msg) {
    if (eno == EPERM || eno == EACCES) {
        err_msg = "Authentication failed";
    } else if (eno == ENOTCONN) {
        err_msg = "Connection failed";
    } else if (eno == ETIMEDOUT) {
        err_msg = "Get meta timedout";
    } else if (eno == ENOENT) {
        err_msg = "No such file or directory";
    } else if (eno == EBUSY) {
        err_msg = "Too many requests";
    } else if (eno == EIO) {
        err_msg = "Unexpected response";
    } else {
        err_msg = std::string(strerror(eno));
    }
}

IFile *ImageFile::__open_ro_remote(const std::string &dir, const std::string &digest,
                                   const uint64_t size, int layer_index) {
    if (conf.repoBlobUrl() == "") {
        set_failed("empty repoBlobUrl");
        LOG_ERROR_RETURN(0, nullptr, "empty repoBlobUrl for remote layer");
    }
    estring url = estring().appends("/", conf.repoBlobUrl(),
                                    (conf.repoBlobUrl().back() != '/') ? "/" : "", digest);

    LOG_INFO("open file from remotefs: `, size: `", url, size);
    IFile *remote_file = image_service.global_fs.remote_fs->open(url.c_str(), O_RDONLY);
    if (!remote_file) {
        std::string err_msg;
        get_error_msg(errno, err_msg);
        set_failed("failed to open remote file ", url, ": ", err_msg);
        LOG_ERRNO_RETURN(0, nullptr, "failed to open remote file `: `", url, err_msg);
    }
    if (!dir.empty()) {
        remote_file->ioctl(SET_SIZE, size);
        bool allow_local_dir = true;
        std::string effective_cache_type =
            image_service.global_conf.cacheConfig().cacheType().empty()
                ? image_service.global_conf.cacheType()
                : image_service.global_conf.cacheConfig().cacheType();
        if (effective_cache_type == "download") {
            // PersistentCacheFile opens dir/.download internally via O_RDWR|O_CREAT
            // + ftruncate() without O_NOFOLLOW, digest checks, or an exclusive
            // lock on the written fd. When host-level locking is active, refuse
            // SET_LOCAL_DIR so it cannot truncate or read a shared/locked file;
            // even without lock hooks, skip unsafe symlink/hardlink entries.
            if (image_service.on_lock_result_path || image_service.on_lock_result_inode ||
                image_service.on_switch_local_inode) {
                LOG_WARN("skipping SET_LOCAL_DIR for `: persistent download cache lacks exclusive fd locking",
                         dir);
                allow_local_dir = false;
            } else {
                std::string dl_cache = dir + "/.download";
                struct stat dl_st = {};
                if (::lstat(dl_cache.c_str(), &dl_st) == 0) {
                    if (!S_ISREG(dl_st.st_mode) || dl_st.st_nlink > 1) {
                        LOG_WARN("skipping SET_LOCAL_DIR for `: unsafe .download entry", dir);
                        allow_local_dir = false;
                    }
                } else if (errno != ENOENT) {
                    LOG_WARN("skipping SET_LOCAL_DIR for `: lstat(.download) failed", dir);
                    allow_local_dir = false;
                }
            }
        }
        if (allow_local_dir)
            remote_file->ioctl(SET_LOCAL_DIR, dir);
    } else {
        LOG_WARN(
            "local dir of layer ` (`) didn't set, skip background anyway",
            layer_index, digest.c_str());
    }

    IFile *tar_file = new_tar_file_adaptor(remote_file);
    if (!tar_file) {
        std::string err_msg;
        get_error_msg(errno, err_msg);
        set_failed("failed to open remote file as tar file ", url, ": ", err_msg);
        delete remote_file;
        LOG_ERRNO_RETURN(0, nullptr, "failed to open remote file as tar file `: `", url, err_msg);
    }

    ISwitchFile *switch_file = new_switch_file(tar_file, false, url.c_str());
    if (!switch_file) {
        set_failed("failed to open switch file ", url);
        delete tar_file;
        LOG_ERRNO_RETURN(0, nullptr, "failed to open switch file `", url);
    }
    if (image_service.on_switch_local_inode)
        switch_file->set_local_inode_lock_fn(image_service.on_switch_local_inode);

    if (conf.HasMember("download") && conf.download().enable() == 1 && !dir.empty()) {
        // download from registry, verify sha256 after downloaded.
        IFile *srcfile = image_service.global_fs.srcfs->open(url.c_str(), O_RDONLY);
        if (srcfile == nullptr) {
            LOG_WARN("failed to open source file, ignore download");
        } else {
            BKDL::BkDownload *obj = new BKDL::BkDownload(
                switch_file, srcfile, size, dir, digest, url, m_status, conf.download().maxMBps(),
                conf.download().tryCnt(), conf.download().blockSize());
            LOG_DEBUG("add to download list for `", dir);
            dl_list.push_back(obj);
        }
    }

    return switch_file;
}

void ImageFile::start_bk_dl_thread() {
    if (dl_list.empty()) {
        LOG_INFO("no need to download");
        return;
    }

    uint64_t extra_range = conf.download().delayExtra();
    extra_range = (extra_range <= 0) ? 30 : extra_range;
    uint64_t delay_sec = (rand() % extra_range) + conf.download().delay();
    LOG_INFO("background download is enabled, delay `, maxMBps `, tryCnt `, blockSize `", delay_sec,
             conf.download().maxMBps(), conf.download().tryCnt(), conf.download().blockSize());
    dl_thread_jh = photon::thread_enable_join(
        photon::thread_create11(&BKDL::bk_download_proc, dl_list, delay_sec, m_status));
}

struct ParallelOpenTask {
    std::vector<IFile *> &files;
    int eno = 0;
    int i = 0, nlayers;
    std::vector<ImageConfigNS::LayerConfig> &layers;

    int get_next_job_index() {
        LOG_DEBUG("create job, layer_id: `", i);
        if (i < nlayers) {
            int res = i;
            i++;
            return res;
        }
        return -1;
    }
    void set_error(int eno) {
        this->eno = eno;
    }

    ParallelOpenTask(std::vector<IFile *> &files, size_t nlayers,
                     std::vector<ImageConfigNS::LayerConfig> &layers)
        : files(files), nlayers(nlayers), layers(layers) {
    }
};

void *do_parallel_open_files(ImageFile *imgfile, ParallelOpenTask &tm) {
    while (true) {
        int idx = tm.get_next_job_index();
        if (idx == -1 || tm.eno != 0) {
            // error occured from another threads.
            return nullptr;
        }
        int ret = imgfile->open_lower_layer(tm.files[idx], tm.layers[idx], idx);
        if (ret < 0) {
            int saved = errno ? errno : EIO;
            if (tm.files[idx] != nullptr) {
                delete tm.files[idx];
                tm.files[idx] = nullptr;
            }
            tm.set_error(saved);
            LOG_ERROR_RETURN(0, nullptr, "failed to open files");
        }
    }
    return nullptr;
}

static std::string resolve_local_lower_file(ImageConfigNS::LayerConfig &layer) {
    for (const auto &path : layer_local_file_candidates(layer)) {
        if (::access(path.c_str(), F_OK) == 0)
            return path;
    }
    return "";
}

IFile *ImageFile::open_localfile(ImageConfigNS::LayerConfig &layer, std::string &opened,
                                 bool *rejected_out) {
    if (rejected_out != nullptr)
        *rejected_out = false;
    std::string chosen = resolve_local_lower_file(layer);
    if (!chosen.empty()) {
        opened = std::move(chosen);
        // Decide digest verification by the ACTUAL selected candidate rather
        // than layer.file().empty(), so a missing layer.file falling through
        // to dir/overlaybd.commit still verifies digest + O_NOFOLLOW.
        std::string expected_digest;
        if (!layer.dir().empty() && !layer.digest().empty() && !conf.repoBlobUrl().empty() &&
            opened == layer.dir() + "/" + COMMIT_FILE_NAME) {
            expected_digest = layer.digest();
        }
        IFile *f = __open_ro_file(opened, expected_digest);
        if (f == nullptr && !expected_digest.empty() && rejected_out != nullptr)
            *rejected_out = true;
        return f;
    }
    return nullptr;
}
int ImageFile::open_lower_layer(IFile *&file, ImageConfigNS::LayerConfig &layer, int index) {
    std::string opened;
    bool local_rejected = false;
    errno = 0;
    file = open_localfile(layer, opened, &local_rejected); // try to open localfile if downloaded
    if (file == nullptr) {
        if (errno == EBUSY)
            return -1;
        opened = layer.digest();
        // When a local dir/overlaybd.commit failed digest/nofollow validation,
        // pass an empty dir to __open_ro_remote() so neither PersistentCache
        // (SET_LOCAL_DIR/.download) nor BkDownload reuses the tainted dir.
        const std::string &remote_dir = local_rejected ? std::string() : layer.dir();
        file = __open_ro_remote(remote_dir, layer.digest(), layer.size(), index);
    }
    if (file == nullptr) {
        return -1;
    }

    if (m_prefetcher != nullptr) {
        file = m_prefetcher->new_prefetch_file(file, index);
    }

    IFile *target_file = nullptr;

    if (layer.targetFile() != "") {
        LOG_INFO("open local data file `", layer.targetFile());
        target_file = __open_ro_target_file(layer.targetFile());
        if (!target_file) {
            int saved = errno;
            delete file;
            file = nullptr;
            errno = saved;
            return -1;
        }
    } else if (layer.targetDigest() != "") {
        LOG_INFO("open remote data file `", layer.targetDigest());
        target_file = __open_ro_target_remote(layer.dir(), layer.targetDigest(), 0, index);
        if (!target_file) {
            int saved = errno;
            delete file;
            file = nullptr;
            errno = saved;
            return -1;
        }
    }
    if (layer.gzipIndex() != "") {
        auto gz_index = open_localfile_adaptor(layer.gzipIndex().c_str(), O_RDONLY, 0644, 0);
        if (!gz_index) {
            int saved = errno;
            set_failed("failed to open gzip index " + layer.gzipIndex());
            delete target_file;
            delete file;
            file = nullptr;
            errno = saved;
            LOG_ERRNO_RETURN(0, -1, "open(`) failed", layer.gzipIndex());
        }
        if (lock_open_ro_file(gz_index) != 0) {
            int saved = errno;
            set_failed("local gzip index is locked: " + layer.gzipIndex());
            delete gz_index;
            delete target_file;
            delete file;
            file = nullptr;
            errno = saved;
            return -1;
        }
        if (target_file == nullptr) {
            set_failed("gzipIndex requires targetFile or targetDigest: " + layer.gzipIndex());
            delete gz_index;
            delete file;
            file = nullptr;
            errno = EINVAL;
            return -1;
        }
        IFile *orig_target = target_file;
        target_file = new_gzfile(orig_target, gz_index, true);
        if (target_file == nullptr) {
            int saved = errno ? errno : EIO;
            set_failed("failed to wrap gzip file with index " + layer.gzipIndex());
            delete gz_index;
            delete orig_target;
            delete file;
            file = nullptr;
            errno = saved;
            return -1;
        }
        if (image_service.global_conf.gzipCacheConfig().enable() && layer.targetDigest() != "") {
            // open_cached_gzip_file() takes ownership of target_file and
            // deletes it internally on failure; do not double-delete it here.
            target_file = image_service.global_fs.gzcache_fs->open_cached_gzip_file(
                target_file, layer.targetDigest().c_str());
            if (target_file == nullptr) {
                int saved = errno ? errno : EIO;
                set_failed("failed to open cached gzip file for " + layer.targetDigest());
                delete file;
                file = nullptr;
                errno = saved;
                return -1;
            }
        }
    }
    if (target_file != nullptr) {
        IFile *orig_file = file;
        file = LSMT::open_warpfile_ro(orig_file, target_file, true);
        if (!file) {
            int saved = errno;
            delete target_file;
            delete orig_file;
            errno = saved;
            return -1;
        }
    }
    if (file != nullptr) {
        LOG_DEBUG("layer index: `, open(`) success", index, opened);
        return 0;
    }
    return -1;
}

LSMT::IFileRO *ImageFile::open_lowers(std::vector<ImageConfigNS::LayerConfig> &lowers,
                                      bool &has_error) {
    LSMT::IFileRO *ret = NULL;
    has_error = false;

    if (lowers.size() == 0)
        return NULL;

    photon::join_handle *ths[PARALLEL_LOAD_INDEX];
    std::vector<IFile *> files; // layer0 ... layerN-1
    files.resize(lowers.size(), nullptr);
    auto n = std::min(PARALLEL_LOAD_INDEX, (int)lowers.size());
    LOG_DEBUG("create ` photon threads to open lowers", n);

    ParallelOpenTask tm(files, lowers.size(), lowers); // layer0 ... layerN-1
    for (auto i = 0; i < n; ++i) {
        ths[i] =
            photon::thread_enable_join(photon::thread_create11(&do_parallel_open_files, this, tm));
    }

    for (int i = 0; i < n; i++) {
        photon::thread_join(ths[i]);
    }

    if (tm.eno != 0)
        goto ERROR_EXIT;
    for (size_t i = 0; i < files.size(); i++) {
        if (files[i] == NULL) {
            LOG_ERROR("layer index ` open failed, exit.", i);
            if (m_exception == "")
                m_exception = "failed to open layer " + std::to_string(i);

            goto ERROR_EXIT;
        }
    }
    ret = LSMT::open_files_ro((IFile **)&(files[0]), lowers.size(), true);
    if (!ret) {
        LOG_ERROR("LSMT::open_files_ro(files, `, `) return NULL", lowers.size(), true);
        goto ERROR_EXIT;
    }
    LOG_INFO("LSMT::open_files_ro(files, `) success", lowers.size());

    return ret;

ERROR_EXIT:
    if (m_exception == "") {
        m_exception = "failed to create overlaybd device";
    }
    for (size_t i = 0; i < lowers.size(); i++) {
        if (files[i] != NULL)
            delete files[i];
    }
    if (tm.eno != 0)
        errno = tm.eno;
    has_error = true;
    return NULL;
}

struct UpperCreateOpts {
    bool is_snapshot = false;
    uint64_t required_vsize_bytes = 0;
    LSMT::RWType default_rw_type = LSMT::RWType::Append;
    bool *created_out = nullptr;
    struct stat *created_data_stat_out = nullptr;
    struct stat *created_index_stat_out = nullptr;
    IFile **created_data_file_out = nullptr;
    IFile **created_index_file_out = nullptr;
    struct stat *data_stat_out = nullptr;
    struct stat *index_stat_out = nullptr;
    ImageFile::SnapshotBeforeOpenUpperFn before_open_upper;
};

static bool parse_upper_rw_type(const std::string &rw_type, LSMT::RWType &out) {
    if (rw_type.empty() || rw_type == "append") {
        out = LSMT::RWType::Append;
        return true;
    }
    if (rw_type == "sparse") {
        out = LSMT::RWType::Sparse;
        return true;
    }
    if (rw_type == "hybrid") {
        out = LSMT::RWType::Hybrid;
        return true;
    }
    return false;
}

static bool parse_dev_ino_line(const std::string &line, struct stat &st_out) {
    auto colon = line.find(':');
    if (colon == std::string::npos)
        return false;
    uint64_t dev = 0, ino = 0;
    if (!parse_u64_strict(line.substr(0, colon), dev) ||
        !parse_u64_strict(line.substr(colon + 1), ino))
        return false;
    st_out = {};
    st_out.st_dev = static_cast<dev_t>(dev);
    st_out.st_ino = static_cast<ino_t>(ino);
    return true;
}

static bool parse_upper_stage_record(const std::string &content, std::string &tmp_data,
                                     std::string &tmp_index, struct stat &data_st,
                                     struct stat &idx_st) {
    size_t p1 = content.find('\n');
    if (p1 == std::string::npos || p1 == 0)
        return false;
    size_t p2 = content.find('\n', p1 + 1);
    if (p2 == std::string::npos || p2 <= p1 + 1)
        return false;
    size_t p3 = content.find('\n', p2 + 1);
    if (p3 == std::string::npos || p3 <= p2 + 1)
        return false;
    size_t p4 = content.find('\n', p3 + 1);
    if (p4 == std::string::npos || p4 + 1 != content.size())
        return false;
    tmp_data = content.substr(0, p1);
    tmp_index = content.substr(p1 + 1, p2 - p1 - 1);
    return parse_dev_ino_line(content.substr(p2 + 1, p3 - p2 - 1), data_st) &&
           parse_dev_ino_line(content.substr(p3 + 1, p4 - p3 - 1), idx_st);
}

static int write_upper_stage_record(const std::string &stage_path, const std::string &pid_seq,
                                    const std::string &tmp_data, const std::string &tmp_index,
                                    const struct stat &data_st, const struct stat &idx_st,
                                    const std::function<int(uint64_t, uint64_t)> &lock_inode_fn,
                                    struct stat *stage_st_out,
                                    int *stage_fd_out,
                                    int *stage_lock_fd_out) {
    if (stage_st_out != nullptr)
        *stage_st_out = {};
    if (stage_fd_out != nullptr)
        *stage_fd_out = -1;
    if (stage_lock_fd_out != nullptr)
        *stage_lock_fd_out = -1;
    std::string dir = parent_dir(stage_path);
    std::string body = tmp_data + "\n" + tmp_index + "\n" +
                       std::to_string(static_cast<uint64_t>(data_st.st_dev)) + ":" +
                       std::to_string(static_cast<uint64_t>(data_st.st_ino)) + "\n" +
                       std::to_string(static_cast<uint64_t>(idx_st.st_dev)) + ":" +
                       std::to_string(static_cast<uint64_t>(idx_st.st_ino)) + "\n";

    // Prefer an unnamed O_TMPFILE so the stage inode is written, fdatasync'd,
    // and exclusively locked via lock_inode_fn BEFORE linkat() publishes it
    // into the directory. Fall back to O_EXCL + rename_noreplace on
    // filesystems without O_TMPFILE, locking the inode right after creation.
    int fd = ::open(dir.c_str(), O_TMPFILE | O_WRONLY | O_CLOEXEC, 0600);
    if (fd >= 0) {
        struct stat st = {};
        if (write_all(fd, body) != 0 || ::fdatasync(fd) != 0 || ::fstat(fd, &st) != 0) {
            int saved = errno;
            ::close(fd);
            errno = saved;
            return -1;
        }
        int lock_fd = -1;
        if (lock_inode_fn != nullptr) {
            lock_fd = lock_inode_fn(static_cast<uint64_t>(st.st_dev),
                                    static_cast<uint64_t>(st.st_ino));
            if (lock_fd < 0) {
                ::close(fd);
                errno = EBUSY;
                return -1;
            }
        }
        std::string proc = "/proc/self/fd/" + std::to_string(fd);
        if (::linkat(AT_FDCWD, proc.c_str(), AT_FDCWD, stage_path.c_str(),
                     AT_SYMLINK_FOLLOW) != 0) {
            int saved = errno;
            if (lock_fd >= 0)
                ::close(lock_fd);
            ::close(fd);
            errno = saved;
            return -1;
        }
        if (stage_st_out != nullptr)
            *stage_st_out = st;
        if (stage_fd_out != nullptr) {
            *stage_fd_out = fd;
        } else {
            ::close(fd);
        }
        if (stage_lock_fd_out != nullptr) {
            *stage_lock_fd_out = lock_fd;
        } else if (lock_fd >= 0) {
            ::close(lock_fd);
        }
        return 0;
    }
    if (errno != EOPNOTSUPP && errno != ENOTSUP)
        return -1;

    std::string tmp_stage =
        (dir == "/" ? std::string("/") : dir + "/") + ".obd_st_" + pid_seq + ".tmp";
    fd = ::open(tmp_stage.c_str(), O_WRONLY | O_CREAT | O_EXCL | O_CLOEXEC, 0600);
    if (fd < 0)
        return -1;
    struct stat st = {};
    if (::fstat(fd, &st) != 0) {
        int saved = errno;
        ::unlink(tmp_stage.c_str());
        ::close(fd);
        errno = saved;
        return -1;
    }
    int lock_fd = -1;
    if (lock_inode_fn != nullptr) {
        lock_fd = lock_inode_fn(static_cast<uint64_t>(st.st_dev),
                                static_cast<uint64_t>(st.st_ino));
        if (lock_fd < 0) {
            unlink_if_same_inode_strict(tmp_stage, st);
            ::close(fd);
            errno = EBUSY;
            return -1;
        }
    }
    if (write_all(fd, body) != 0 || ::fdatasync(fd) != 0) {
        int saved = errno;
        unlink_if_same_inode_strict(tmp_stage, st);
        if (lock_fd >= 0)
            ::close(lock_fd);
        ::close(fd);
        errno = saved;
        return -1;
    }
    if (rename_noreplace(tmp_stage, stage_path) != 0) {
        int saved = errno;
        unlink_if_same_inode_strict(tmp_stage, st);
        if (lock_fd >= 0)
            ::close(lock_fd);
        ::close(fd);
        errno = saved;
        return -1;
    }
    if (stage_st_out != nullptr)
        *stage_st_out = st;
    if (stage_fd_out != nullptr) {
        *stage_fd_out = fd;
    } else {
        ::close(fd);
    }
    if (stage_lock_fd_out != nullptr) {
        *stage_lock_fd_out = lock_fd;
    } else if (lock_fd >= 0) {
        ::close(lock_fd);
    }
    return 0;
}

static bool is_valid_staged_temp_path(const std::string &tmp_path,
                                      const std::string &target_path,
                                      const char *kind_suffix,
                                      std::string &pid_seq_out) {
    pid_seq_out.clear();
    std::string expected_dir = parent_dir(target_path);
    std::string prefix =
        (expected_dir == "/" ? std::string("/") : expected_dir + "/") + ".obd_new_";
    if (tmp_path.size() <= prefix.size() + strlen(kind_suffix))
        return false;
    if (tmp_path.compare(0, prefix.size(), prefix) != 0)
        return false;
    std::string tail = tmp_path.substr(prefix.size());
    if (tail.find('/') != std::string::npos)
        return false;
    size_t suf_len = strlen(kind_suffix);
    if (tail.size() <= suf_len || tail.compare(tail.size() - suf_len, suf_len, kind_suffix) != 0)
        return false;
    std::string mid = tail.substr(0, tail.size() - suf_len);
    auto us = mid.find('_');
    if (us == std::string::npos || us == 0 || us + 1 >= mid.size())
        return false;
    uint64_t pid = 0, seq = 0;
    if (!parse_u64_strict(mid.substr(0, us), pid) || !parse_u64_strict(mid.substr(us + 1), seq))
        return false;
    pid_seq_out = mid;
    return true;
}

// Recover an interrupted two-file upper creation recorded in stage_path.
// Verifies BOTH target and temp paths against the recorded inodes and confines
// temp cleanup strictly to matching .obd_new_<pid>_<seq>_{d,i}.tmp in each
// target's parent dir: refuses with EINVAL/EEXIST and preserves stage_path on
// any unparseable record or ambiguous/foreign state.
static int recover_upper_stage_record(const std::string &stage_path,
                                      const std::string &data_path,
                                      const std::string &idx_path,
                                      std::string &err_msg,
                                      const std::function<int(uint64_t, uint64_t)> &lock_inode_fn = nullptr) {
    struct stat st = {};
    if (::lstat(stage_path.c_str(), &st) != 0) {
        if (errno == ENOENT)
            return 0;
        int saved = errno;
        err_msg = std::string("cannot inspect upper staging record: ") + strerror(saved);
        errno = saved;
        return -1;
    }
    if (!S_ISREG(st.st_mode)) {
        LOG_ERROR("upper staging record ` is not a regular file, refusing to overwrite", stage_path);
        err_msg = "invalid upper staging record";
        errno = EINVAL;
        return -1;
    }
    std::string content, tmp_data, tmp_index, data_pid_seq, idx_pid_seq;
    struct stat rec_data_st = {}, rec_idx_st = {}, stage_fd_st = {};
    int stage_fd = -1;
    int stage_lock_fd = -1;
    DEFER({
        int saved = errno;
        if (stage_lock_fd >= 0)
            ::close(stage_lock_fd);
        if (stage_fd >= 0)
            ::close(stage_fd);
        errno = saved;
    });
    if (read_regular_nofollow(stage_path, content, stage_fd_st, &stage_fd,
                              lock_inode_fn, &stage_lock_fd) != 0) {
        int saved = (errno == EBUSY) ? EBUSY : EINVAL;
        LOG_ERROR("cannot read/lock upper staging record `, preserving and refusing startup", stage_path);
        err_msg = (saved == EBUSY) ? "upper staging record is locked" : "unparseable upper staging record";
        errno = saved;
        return -1;
    }
    if (!parse_upper_stage_record(content, tmp_data, tmp_index, rec_data_st, rec_idx_st) ||
        !is_valid_staged_temp_path(tmp_data, data_path, "_d.tmp", data_pid_seq) ||
        !is_valid_staged_temp_path(tmp_index, idx_path, "_i.tmp", idx_pid_seq) ||
        data_pid_seq != idx_pid_seq ||
        same_dir_entry(tmp_data, data_path) || same_dir_entry(tmp_data, idx_path) ||
        same_dir_entry(tmp_index, data_path) || same_dir_entry(tmp_index, idx_path) ||
        same_dir_entry(tmp_data, tmp_index)) {
        LOG_ERROR("unparseable upper staging record `, preserving and refusing startup", stage_path);
        err_msg = "unparseable upper staging record";
        errno = EINVAL;
        return -1;
    }
    auto inspect_side = [](const std::string &p, const struct stat &rec,
                           bool &present, bool &matches) -> int {
        present = false;
        matches = false;
        struct stat cur = {};
        if (::lstat(p.c_str(), &cur) != 0) {
            if (errno == ENOENT)
                return 0;
            return -1;
        }
        present = true;
        matches = (!S_ISLNK(cur.st_mode) && cur.st_dev == rec.st_dev && cur.st_ino == rec.st_ino);
        return 0;
    };
    bool data_present = false, data_matches = false;
    bool idx_present = false, idx_matches = false;
    bool tmp_d_present = false, tmp_d_matches = false;
    bool tmp_i_present = false, tmp_i_matches = false;
    if (inspect_side(data_path, rec_data_st, data_present, data_matches) != 0 ||
        inspect_side(idx_path, rec_idx_st, idx_present, idx_matches) != 0 ||
        inspect_side(tmp_data, rec_data_st, tmp_d_present, tmp_d_matches) != 0 ||
        inspect_side(tmp_index, rec_idx_st, tmp_i_present, tmp_i_matches) != 0) {
        int saved = errno;
        err_msg = std::string("failed to inspect staged upper files: ") + strerror(saved);
        errno = saved;
        return -1;
    }
    auto remove_stage_strict = [&]() -> int {
        int sr = unlink_if_same_inode_strict(stage_path, stage_fd_st);
        if (sr != 0) {
            int saved = (sr > 0) ? EEXIST : errno;
            LOG_ERROR("failed to unlink upper staging record `", stage_path);
            err_msg = std::string("failed to unlink upper staging record: ") + strerror(saved);
            errno = saved;
            return -1;
        }
        return 0;
    };
    if (data_present && idx_present) {
        // rename_noreplace() atomically removes tmp_data and tmp_index on
        // publish; if either temp name is still present alongside both targets
        // (extra hardlink or casefold alias), treat the state as ambiguous and
        // preserve all files and stage_path instead of unlinking.
        if (data_matches && idx_matches && !tmp_d_present && !tmp_i_present) {
            // Crash occurred after both renames completed before unlinking stage_path.
            return remove_stage_strict();
        }
        LOG_ERROR("ambiguous upper staging state: both ` and ` exist but do not match staging record `",
                  data_path, idx_path, stage_path);
        err_msg = "ambiguous upper staging state";
        errno = EEXIST;
        return -1;
    }
    if (data_present && !data_matches) {
        LOG_ERROR("foreign file occupies ` while staging record ` exists", data_path, stage_path);
        err_msg = "foreign file conflicts with upper staging record";
        errno = EEXIST;
        return -1;
    }
    if (idx_present && !idx_matches) {
        LOG_ERROR("foreign file occupies ` while staging record ` exists", idx_path, stage_path);
        err_msg = "foreign file conflicts with upper staging record";
        errno = EEXIST;
        return -1;
    }
    if ((tmp_d_present && !tmp_d_matches) || (tmp_i_present && !tmp_i_matches)) {
        LOG_ERROR("foreign file occupies staged temp path while staging record ` exists",
                  stage_path);
        err_msg = "foreign file conflicts with staged temp path";
        errno = EEXIST;
        return -1;
    }
    if (data_present) {
        int ur = unlink_if_same_inode_strict(data_path, rec_data_st);
        if (ur != 0) {
            int saved = (ur > 0) ? EEXIST : errno;
            LOG_ERROR("failed to unlink staged upper data `, preserving staging record `",
                      data_path, stage_path);
            err_msg = std::string("failed to unlink staged upper data: ") + strerror(saved);
            errno = saved;
            return -1;
        }
    }
    if (idx_present) {
        int ur = unlink_if_same_inode_strict(idx_path, rec_idx_st);
        if (ur != 0) {
            int saved = (ur > 0) ? EEXIST : errno;
            LOG_ERROR("failed to unlink staged upper index `, preserving staging record `",
                      idx_path, stage_path);
            err_msg = std::string("failed to unlink staged upper index: ") + strerror(saved);
            errno = saved;
            return -1;
        }
    }
    int td_ur = unlink_if_same_inode_strict(tmp_data, rec_data_st);
    int ti_ur = unlink_if_same_inode_strict(tmp_index, rec_idx_st);
    if (td_ur != 0 || ti_ur != 0) {
        int saved = (td_ur > 0 || ti_ur > 0) ? EEXIST : errno;
        LOG_ERROR("failed to unlink staged temp files, preserving staging record `", stage_path);
        err_msg = std::string("failed to unlink staged temp files: ") + strerror(saved);
        errno = saved;
        return -1;
    }
    return remove_stage_strict();
}

// Create an empty LSMT RW upper layer in-process when createIfMissing is set
// and neither data nor index exists yet, avoiding an external overlaybd-create
// subprocess on the hot open/acquire path.
static int ensure_upper_created(ImageConfigNS::UpperConfig &upper,
                                const std::string &config_path,
                                const UpperCreateOpts *opts,
                                std::string &err_msg,
                                const std::function<int(uint64_t, uint64_t)> &lock_inode_fn = nullptr,
                                bool lock_existing_stage_inode = false) {
    if (opts && opts->created_out)
        *opts->created_out = false;
    if (!upper.is_valid()) {
        LOG_ERROR("invalid upper config fields");
        err_msg = "invalid upper config fields";
        errno = EINVAL;
        return -1;
    }
    if (!upper.createIfMissing())
        return 0;
    if (!upper.target().empty()) {
        LOG_ERROR("upper.createIfMissing is not supported with turboOCI target `", upper.target());
        err_msg = "upper.createIfMissing is not supported with turboOCI target";
        errno = EINVAL;
        return -1;
    }
    if (is_reserved_config_path(upper.data(), config_path) ||
        is_reserved_config_path(upper.index(), config_path)) {
        LOG_ERROR("refusing to auto-create upper layer at reserved config/journal path: data=`, index=`",
                  upper.data(), upper.index());
        err_msg = "upper path collides with reserved config or snapshot journal path";
        errno = EINVAL;
        return -1;
    }
    if (paths_alias(upper.data(), upper.index())) {
        LOG_ERROR("upper.data and upper.index must be distinct paths: `", upper.data());
        err_msg = "upper.data and upper.index must be distinct paths";
        errno = EINVAL;
        return -1;
    }
    std::string stage_path = upper_stage_record_path(upper.data(), upper.index());
    if (paths_alias(stage_path, upper.data()) || paths_alias(stage_path, upper.index()) ||
        is_reserved_config_path(stage_path, config_path)) {
        LOG_ERROR("upper path collides with internal staging record `", stage_path);
        err_msg = "upper path collides with staging record";
        errno = EINVAL;
        return -1;
    }
    if (recover_upper_stage_record(stage_path, upper.data(), upper.index(), err_msg,
                                   lock_existing_stage_inode ? lock_inode_fn : nullptr) != 0)
        return -1;
    bool data_exists = false;
    bool idx_exists = false;
    if (path_exists_checked(upper.data(), data_exists) != 0 ||
        path_exists_checked(upper.index(), idx_exists) != 0) {
        int saved = errno;
        LOG_ERROR("lstat upper layer paths failed: data=`, index=`, err=`",
                  upper.data(), upper.index(), strerror(saved));
        err_msg = std::string("failed to inspect upper layer paths: ") + strerror(saved);
        errno = saved;
        return -1;
    }
    if (data_exists && idx_exists)
        return 0;
    if (data_exists != idx_exists) {
        const std::string &present = data_exists ? upper.data() : upper.index();
        struct stat pst = {};
        if (::stat(present.c_str(), &pst) == 0 && !S_ISREG(pst.st_mode)) {
            LOG_ERROR("upper path ` is not a regular file", present);
            err_msg = "upper layer path is not a regular file";
            errno = EINVAL;
            return -1;
        }
        LOG_ERROR("refusing to auto-create upper layer with half-present state: data=` (exists=`), index=` (exists=`)",
                  upper.data(), data_exists, upper.index(), idx_exists);
        err_msg = "half-present upper layer state";
        errno = EEXIST;
        return -1;
    }
    const uint64_t max_vsize_bytes =
        LSMT::Segment::MAX_OFFSET * static_cast<uint64_t>(LSMT::ALIGNMENT);
    const uint64_t max_vsize_gb = max_vsize_bytes >> 30;
    uint64_t vsize_gb = upper.vsize();
    uint64_t virtual_size = 0;
    if (opts && opts->is_snapshot) {
        if (vsize_gb == 0) {
            virtual_size = opts->required_vsize_bytes;
            if (virtual_size == 0 || virtual_size > max_vsize_bytes ||
                (virtual_size % LSMT::ALIGNMENT4K) != 0) {
                LOG_ERROR("invalid snapshot virtual size ` bytes", virtual_size);
                err_msg = "invalid snapshot virtual size";
                errno = EINVAL;
                return -1;
            }
        } else if (vsize_gb > max_vsize_gb || (vsize_gb << 30) != opts->required_vsize_bytes) {
            LOG_ERROR("upper.vsize ` GiB does not match running image size ` bytes",
                      vsize_gb, opts->required_vsize_bytes);
            err_msg = "upper.vsize does not match running image size";
            errno = EINVAL;
            return -1;
        } else {
            virtual_size = vsize_gb << 30;
        }
    } else {
        if (vsize_gb == 0 || vsize_gb > max_vsize_gb) {
            LOG_ERROR("invalid upper.vsize ` GiB for createIfMissing", vsize_gb);
            err_msg = "invalid upper.vsize";
            errno = EINVAL;
            return -1;
        }
        virtual_size = vsize_gb << 30;
    }

    LSMT::RWType rw_type =
        (opts && opts->is_snapshot) ? opts->default_rw_type : LSMT::RWType::Append;
    if (!upper.rwType().empty() && !parse_upper_rw_type(upper.rwType(), rw_type)) {
        LOG_ERROR("invalid upper.rwType ` (expected append, sparse, or hybrid)", upper.rwType());
        err_msg = "invalid upper.rwType";
        errno = EINVAL;
        return -1;
    }
    if (opts && opts->is_snapshot &&
        (rw_type == LSMT::RWType::Sparse) != (opts->default_rw_type == LSMT::RWType::Sparse)) {
        LOG_ERROR("snapshot upper.rwType ` is incompatible with running upper layer",
                  upper.rwType());
        err_msg = "incompatible upper.rwType for snapshot";
        errno = EINVAL;
        return -1;
    }

    // Stage new upper files in short directory-local temp names (independent of
    // target basename length so NAME_MAX is never exceeded for valid targets)
    // and publish via rename_noreplace after checking fdatasync().
    static std::atomic<uint64_t> tmp_seq{0};
    uint64_t seq = tmp_seq.fetch_add(1, std::memory_order_relaxed);
    std::string pid_seq = std::to_string(::getpid()) + "_" + std::to_string(seq);
    auto make_stage_path = [&](const std::string &target, const char *kind) {
        std::string dir = parent_dir(target);
        return (dir == "/" ? std::string("/") : dir + "/") + ".obd_new_" + pid_seq + "_" + kind +
               ".tmp";
    };
    std::string tmp_data = make_stage_path(upper.data(), "d");
    std::string tmp_index = make_stage_path(upper.index(), "i");

    const int flag = O_RDWR | O_EXCL | O_CREAT;
    const mode_t mode = S_IRUSR | S_IWUSR | S_IRGRP | S_IROTH;
    IFile *fdata = open_localfile_adaptor(tmp_data.c_str(), flag, mode);
    if (!fdata) {
        int saved = errno;
        LOG_ERROR("create upper data ` failed: `", tmp_data, strerror(saved));
        err_msg = std::string("create upper data failed: ") + strerror(saved);
        errno = saved;
        return -1;
    }
    IFile *findex = open_localfile_adaptor(tmp_index.c_str(), flag, mode);
    if (!findex) {
        int saved = errno;
        LOG_ERROR("create upper index ` failed: `", tmp_index, strerror(saved));
        delete fdata;
        ::unlink(tmp_data.c_str());
        err_msg = std::string("create upper index failed: ") + strerror(saved);
        errno = saved;
        return -1;
    }
    LSMT::LayerInfo args(fdata, findex);
    args.virtual_size = virtual_size;
    args.rw_type = rw_type;
    LSMT::IFileRW *created = LSMT::create_file_rw(args, false);
    if (!created) {
        int saved = errno;
        LOG_ERROR("LSMT::create_file_rw failed for upper data=`, index=`", upper.data(), upper.index());
        delete fdata;
        delete findex;
        ::unlink(tmp_data.c_str());
        ::unlink(tmp_index.c_str());
        err_msg = std::string("create upper LSMT layer failed: ") + strerror(saved);
        errno = saved;
        return -1;
    }
    // Keep fdata and findex open across publish and handoff to open_upper() so
    // the filesystem cannot recycle either inode during reopen verification or
    // failure rollback.
    struct stat created_data_st = {}, created_idx_st = {};
    bool sync_ok = (fdata->fdatasync() == 0 && findex->fdatasync() == 0 &&
                    fdata->fstat(&created_data_st) == 0 && findex->fstat(&created_idx_st) == 0);
    int sync_errno = sync_ok ? 0 : errno;
    delete created;
    if (!sync_ok) {
        ::unlink(tmp_data.c_str());
        ::unlink(tmp_index.c_str());
        delete fdata;
        delete findex;
        LOG_ERROR("fdatasync/fstat new upper failed: `", strerror(sync_errno));
        err_msg = std::string("sync new upper failed: ") + strerror(sync_errno);
        errno = (sync_errno != 0) ? sync_errno : EIO;
        return -1;
    }
    struct stat stage_st = {};
    int stage_fd = -1;
    int stage_lock_fd = -1;
    DEFER({
        int saved = errno;
        if (stage_lock_fd >= 0)
            ::close(stage_lock_fd);
        if (stage_fd >= 0)
            ::close(stage_fd);
        errno = saved;
    });
    if (write_upper_stage_record(stage_path, pid_seq, tmp_data, tmp_index, created_data_st,
                                 created_idx_st, lock_inode_fn, &stage_st, &stage_fd,
                                 &stage_lock_fd) != 0) {
        int saved = errno;
        ::unlink(tmp_data.c_str());
        ::unlink(tmp_index.c_str());
        delete fdata;
        delete findex;
        LOG_ERROR("write upper staging record ` failed: `", stage_path, strerror(saved));
        err_msg = std::string("write upper staging record failed: ") + strerror(saved);
        errno = saved;
        return -1;
    }
    if (rename_noreplace(tmp_data, upper.data()) != 0) {
        int saved = errno;
        bool td_cleaned = (unlink_if_same_inode_strict(tmp_data, created_data_st) == 0);
        bool ti_cleaned = (unlink_if_same_inode_strict(tmp_index, created_idx_st) == 0);
        if (td_cleaned && ti_cleaned)
            unlink_if_same_inode_strict(stage_path, stage_st);
        delete fdata;
        delete findex;
        LOG_ERROR("publish upper data ` failed: `", upper.data(), strerror(saved));
        err_msg = std::string("publish upper data failed: ") + strerror(saved);
        errno = saved;
        return -1;
    }
    if (rename_noreplace(tmp_index, upper.index()) != 0) {
        int saved = errno;
        // Only remove stage_path when BOTH our published upper.data and staged
        // tmp_index are confirmed removed by exact inode match; if either fails
        // or was replaced by another inode, keep the file and stage_path.
        bool data_cleaned = (unlink_if_same_inode_strict(upper.data(), created_data_st) == 0);
        bool tmp_cleaned = (unlink_if_same_inode_strict(tmp_index, created_idx_st) == 0);
        if (data_cleaned && tmp_cleaned)
            unlink_if_same_inode_strict(stage_path, stage_st);
        delete fdata;
        delete findex;
        LOG_ERROR("publish upper index ` failed: `", upper.index(), strerror(saved));
        err_msg = std::string("publish upper index failed: ") + strerror(saved);
        errno = saved;
        return -1;
    }
    if (unlink_if_same_inode_strict(stage_path, stage_st) != 0)
        LOG_WARN("failed to unlink upper staging record `", stage_path);
    if (opts && opts->created_data_file_out) {
        *opts->created_data_file_out = fdata;
    } else {
        delete fdata;
    }
    if (opts && opts->created_index_file_out) {
        *opts->created_index_file_out = findex;
    } else {
        delete findex;
    }
    if (opts && opts->created_data_stat_out)
        *opts->created_data_stat_out = created_data_st;
    if (opts && opts->created_index_stat_out)
        *opts->created_index_stat_out = created_idx_st;
    if (opts && opts->created_out)
        *opts->created_out = true;
    return 0;
}

LSMT::IFileRW *ImageFile::open_upper(ImageConfigNS::UpperConfig &upper,
                                     const UpperCreateOpts *create_opts) {
    IFile *data_file = NULL;
    IFile *idx_file = NULL;
    IFile *target_file = NULL;
    IFile *created_data_file = NULL;
    IFile *created_idx_file = NULL;
    LSMT::IFileRW *ret = NULL;
    struct stat data_st = {};
    struct stat idx_st = {};
    struct stat created_data_st = {};
    struct stat created_idx_st = {};
    std::string create_err;
    bool created_here = false;
    UpperCreateOpts local_opts;
    if (create_opts)
        local_opts = *create_opts;
    local_opts.created_out = &created_here;
    local_opts.created_data_stat_out = &created_data_st;
    local_opts.created_index_stat_out = &created_idx_st;
    local_opts.created_data_file_out = &created_data_file;
    local_opts.created_index_file_out = &created_idx_file;
    if (ensure_upper_created(upper, config_path, &local_opts, create_err,
                             image_service.on_lock_result_inode,
                             !m_expected_undo.enforced) != 0) {
        int saved = errno;
        set_failed("failed to auto-create upper layer: ", create_err);
        errno = saved;
        return NULL;
    }
    auto engine = image_service.global_conf.ioEngine();
    if (!upper.target().empty() || engine == ioengine_posixaio)
        engine = ioengine_psync;
    bool direct = engine == ioengine_libaio ||
                  engine == ImageConfigNS::IOENGINE_IOURING_DIRECT;
    if (ImageConfigNS::is_iouring_ioengine(engine))
        engine = ioengine_iouring;
    // Open data and index ONCE (without O_TRUNC, with O_NONBLOCK so FIFOs never
    // block). Verify S_ISREG, verify created identity if created_here, acquire
    // inode locks via before_open_upper, and inspect header/size on these exact
    // open fds BEFORE calling LSMT::open_file_rw().
    data_file = open_localfile_adaptor(
        upper.data().c_str(), O_RDWR | O_NONBLOCK | (direct ? O_DIRECT : 0), 0644, engine);
    if (!data_file) {
        LOG_ERROR("open(`,flags), `:`", upper.data(), errno, strerror(errno));
        goto ERROR_EXIT;
    }
    if (data_file->fstat(&data_st) != 0) {
        LOG_ERROR("fstat(`) failed: `", upper.data(), strerror(errno));
        goto ERROR_EXIT;
    }
    if (!S_ISREG(data_st.st_mode)) {
        LOG_ERROR("upper data ` is not a regular file", upper.data());
        errno = EINVAL;
        goto ERROR_EXIT;
    }
    if (created_here && (data_st.st_dev != created_data_st.st_dev ||
                         data_st.st_ino != created_data_st.st_ino)) {
        LOG_ERROR("newly created upper data ` changed inode before open", upper.data());
        errno = ESTALE;
        goto ERROR_EXIT;
    }
    if (create_opts && create_opts->data_stat_out)
        *create_opts->data_stat_out = data_st;

    idx_file = open_localfile_adaptor(upper.index().c_str(), O_RDWR | O_NONBLOCK, 0644);
    if (!idx_file) {
        LOG_ERROR("open(`,flags), `:`", upper.index(), errno, strerror(errno));
        goto ERROR_EXIT;
    }
    if (idx_file->fstat(&idx_st) != 0) {
        LOG_ERROR("fstat(`) failed: `", upper.index(), strerror(errno));
        goto ERROR_EXIT;
    }
    if (!S_ISREG(idx_st.st_mode)) {
        LOG_ERROR("upper index ` is not a regular file", upper.index());
        errno = EINVAL;
        goto ERROR_EXIT;
    }
    if (created_here && (idx_st.st_dev != created_idx_st.st_dev ||
                         idx_st.st_ino != created_idx_st.st_ino)) {
        LOG_ERROR("newly created upper index ` changed inode before open", upper.index());
        errno = ESTALE;
        goto ERROR_EXIT;
    }
    if (create_opts && create_opts->index_stat_out)
        *create_opts->index_stat_out = idx_st;

    if (create_opts && create_opts->before_open_upper &&
        create_opts->before_open_upper(data_st, idx_st) != 0) {
        goto ERROR_EXIT;
    }

    if (direct) {
        auto aligned = new_aligned_file_adaptor(data_file, ALIGNMENT_4K, true, true);
        if (!aligned)
            goto ERROR_EXIT;
        data_file = aligned;
    }

    // Always inspect header/size on the exact opened snapshot fds (even when
    // created_here) so no unvalidated or sealed sparse file can reach open_file_rw.
    if (create_opts && create_opts->is_snapshot) {
        const bool cur_is_sparse = (create_opts->default_rw_type == LSMT::RWType::Sparse);
        LSMT::UpperHeaderInfo hdr;
        if (LSMT::inspect_rw_header(data_file, hdr) != 0)
            goto ERROR_EXIT;
        const bool cand_is_sparse = (hdr.rw_type == LSMT::RWType::Sparse);
        if (cand_is_sparse != cur_is_sparse) {
            LOG_ERROR("snapshot upper ` rwType does not match running device.", upper.data());
            errno = EINVAL;
            goto ERROR_EXIT;
        }
        if (hdr.sealed) {
            LOG_ERROR("snapshot upper ` is already sealed; refusing to overwrite.", upper.data());
            errno = EINVAL;
            goto ERROR_EXIT;
        }
        if (hdr.virtual_size != create_opts->required_vsize_bytes) {
            LOG_ERROR("snapshot upper ` virtual_size ` does not match running size `.",
                      upper.data(), hdr.virtual_size, create_opts->required_vsize_bytes);
            errno = EINVAL;
            goto ERROR_EXIT;
        }
        if (cand_is_sparse) {
            if (static_cast<uint64_t>(data_st.st_size) != hdr.virtual_size + LSMT::ALIGNMENT4K) {
                LOG_ERROR("pre-existing sparse snapshot upper ` has unexpected size `.",
                          upper.data(), data_st.st_size);
                errno = EINVAL;
                goto ERROR_EXIT;
            }
            if (idx_st.st_size != 0) {
                LOG_ERROR("pre-existing sparse snapshot upper.index ` must be empty (got ` bytes).",
                          upper.index(), idx_st.st_size);
                errno = EINVAL;
                goto ERROR_EXIT;
            }
        } else {
            if (static_cast<uint64_t>(data_st.st_size) != LSMT::ALIGNMENT4K) {
                LOG_ERROR("pre-existing snapshot upper.data ` must be empty (got ` bytes).",
                          upper.data(), data_st.st_size);
                errno = EINVAL;
                goto ERROR_EXIT;
            }
            if (static_cast<uint64_t>(idx_st.st_size) != LSMT::ALIGNMENT4K) {
                LOG_ERROR("pre-existing snapshot upper.index ` must be empty (got ` bytes).",
                          upper.index(), idx_st.st_size);
                errno = EINVAL;
                goto ERROR_EXIT;
            }
        }
    }

    if (upper.target() != "") {
        LOG_INFO("turboOCIv1 upper layer : `, `, `, `", upper.index(), upper.data(),
                 upper.target());
        target_file = open_localfile_adaptor(upper.target().c_str(), O_RDWR | O_NONBLOCK, 0644);
        if (!target_file) {
            LOG_ERROR("open(`,flags), `:`", upper.target(), errno, strerror(errno));
            goto ERROR_EXIT;
        }
        struct stat target_st = {}, gzip_st = {};
        if (target_file->fstat(&target_st) != 0 || !S_ISREG(target_st.st_mode)) {
            LOG_ERROR("upper target ` is not a regular file", upper.target());
            errno = EINVAL;
            goto ERROR_EXIT;
        }
        IFile *gzip_index = NULL;
        if (upper.gzipIndex() != "") {
            gzip_index = open_localfile_adaptor(upper.gzipIndex().c_str(), O_RDWR | O_NONBLOCK, 0644);
            if (!gzip_index) {
                LOG_ERROR("open(`,flags), `:`", upper.gzipIndex(), errno, strerror(errno));
                goto ERROR_EXIT;
            }
            if (gzip_index->fstat(&gzip_st) != 0 || !S_ISREG(gzip_st.st_mode)) {
                delete gzip_index;
                LOG_ERROR("upper gzipIndex ` is not a regular file", upper.gzipIndex());
                errno = EINVAL;
                goto ERROR_EXIT;
            }
        }
        if (create_opts && create_opts->before_open_upper &&
            create_opts->before_open_upper(target_st, gzip_index ? gzip_st : target_st) != 0) {
            delete gzip_index;
            goto ERROR_EXIT;
        }
        if (gzip_index) {
            IFile *gz = new_gzfile(target_file, gzip_index, true);
            if (!gz) {
                delete gzip_index;
                LOG_ERROR("new_gzfile failed for upper target=`", upper.target());
                errno = EIO;
                goto ERROR_EXIT;
            }
            target_file = gz;
            gzip_index = NULL;
        }
        ret = LSMT::open_warpfile_rw(idx_file, data_file, target_file, true);
        if (!ret) {
            LOG_ERROR("LSMT::open_warpfile_rw(`,`,`,`) return NULL", (uint64_t)data_file,
                      (uint64_t)idx_file, (uint64_t)target_file, true);
            goto ERROR_EXIT;
        }
        target_file = NULL;
    } else {
        LOG_INFO("overlaybd upper layer : ` , `", upper.index(), upper.data());
        ret = LSMT::open_file_rw(data_file, idx_file, true);
        if (!ret) {
            LOG_ERROR("LSMT::open_file_rw(`,`,`) return NULL", (uint64_t)data_file,
                      (uint64_t)idx_file, true);
            goto ERROR_EXIT;
        }
    }
    if (ret->set_data_file_direct_io(direct) != 0) {
        data_file = NULL;
        idx_file = NULL;
        goto ERROR_EXIT;
    }
    delete created_data_file;
    created_data_file = NULL;
    delete created_idx_file;
    created_idx_file = NULL;
    if (create_opts && create_opts->created_out)
        *create_opts->created_out = created_here;
    if (create_opts && create_opts->created_data_stat_out)
        *create_opts->created_data_stat_out = created_data_st;
    if (create_opts && create_opts->created_index_stat_out)
        *create_opts->created_index_stat_out = created_idx_st;
    return ret;

ERROR_EXIT: {
    int saved_errno = errno;
    // Unlink our own created paths BEFORE closing the pinning fds so neither
    // inode can be recycled before unlink_if_same_inode completes.
    if (created_here) {
        unlink_if_same_inode(upper.data(), created_data_st);
        unlink_if_same_inode(upper.index(), created_idx_st);
    }
    delete ret;
    delete target_file;
    delete data_file;
    delete idx_file;
    delete created_data_file;
    delete created_idx_file;
    errno = saved_errno;
    return NULL;
}
}

int ImageFile::init_image_file() {
    if (!conf.is_valid()) {
        set_failed("invalid image config");
        LOG_ERROR_RETURN(EINVAL, -1, "invalid image config: `", config_path);
    }
    m_block4k = conf.block4k();
    // a pending snapshot must be rolled back before any layer is opened
    if (recover_pending_snapshot() != 0) {
        set_failed("failed to recover the pending snapshot");
        return -1;
    }

    LSMT::IFileRO *lower_file = nullptr;
    LSMT::IFileRW *upper_file = nullptr;
    LSMT::IFileRW *stack_ret = nullptr;
    ImageConfigNS::UpperConfig upper;
    bool record_no_download = false;
    bool has_error = false;
    auto lowers = conf.lowers(); // layer0 ... layerN-1
    auto concurrency = image_service.global_conf.prefetchConfig().concurrency();

    if (conf.accelerationLayer() && !conf.recordTracePath().empty()) {
        LOG_ERROR("Cannot record trace while acceleration layer exists");
        goto ERROR_EXIT;

    } else if (conf.accelerationLayer() && !lowers.empty()) {
        std::string accel_layer = lowers.back().dir();
        lowers.pop_back();
        LOG_INFO("Acceleration layer found at `, ignore the last lower", accel_layer);

        std::string trace_file = accel_layer + "/trace";
        if (Prefetcher::detect_mode(trace_file) == Prefetcher::Mode::Replay) {
            m_prefetcher = new_prefetcher(trace_file, concurrency);
        }

    } else if (!conf.recordTracePath().empty() && (::access(conf.recordTracePath().c_str(), F_OK) == 0)) {
        auto mode = Prefetcher::detect_mode(conf.recordTracePath());
        if (mode != Prefetcher::Mode::Record && mode != Prefetcher::Mode::Replay) {
            LOG_ERROR("Prefetch: incorrect mode ` for prefetching", mode);
            goto ERROR_EXIT;
        }
        m_prefetcher = new_prefetcher(conf.recordTracePath(), concurrency);
        if (mode == Prefetcher::Mode::Record) {
            record_no_download = true;
        }
    }

    upper.CopyFrom(conf.upper(), upper.GetAllocator());
    lower_file = open_lowers(lowers, has_error);

    if (has_error) {
        // NOTE: lower_file is allowed to be NULL. In this case, there is only one layer.
        LOG_ERROR("open lower layer failed.");
        goto ERROR_EXIT;
    }

    // have only RO layers
    if (upper.index() == "" || upper.data() == "") {
        if (lower_file == nullptr) {
            set_failed("no valid lower or upper layer configured");
            errno = EINVAL;
            goto ERROR_EXIT;
        }
        LOG_INFO("RW layer path not set. return RO layers.");
        m_file = lower_file;
        read_only = true;
        goto SUCCESS_EXIT;
    }

    {
        UpperCreateOpts open_opts;
        open_opts.before_open_upper = m_before_open_upper;
        open_opts.index_stat_out = &m_upper_index_st;
        upper_file = open_upper(upper, &open_opts);
        if (upper_file != nullptr)
            m_has_upper_index_stat = true;
    }
    if (!upper_file) {
        LOG_ERROR("open upper layer failed.");
        goto ERROR_EXIT;
    }

    // have only one RW layer
    if (!lower_file) {
        LOG_INFO("RO layers path not set. return RW layer.");
        m_file = upper_file;
        read_only = false;
        goto SUCCESS_EXIT;
    }

    // stack_files(..., ownership=true) will destruct lower_file and upper_file
    // immediately, but the read-only lower_file is needed by prefetcher, so we
    // have to use stack_files(..., ownership=false) instead.
    //
    // For this reason, lower_file and upper_file must be maintained until m_file
    // is deconstructed.
    stack_ret = LSMT::stack_files(upper_file, lower_file, false, false);
    if (!stack_ret) {
        LOG_ERROR("LSMT::stack_files(`, `)", (uint64_t)upper_file, true);
        goto ERROR_EXIT;
    }
    m_file = stack_ret;
    read_only = false;
    m_lower_file = lower_file;
    m_upper_file = upper_file;

SUCCESS_EXIT:
    if (m_file != nullptr) {
        struct stat st;
        if (m_file->fstat(&st) != 0 || (st.st_size % LSMT::ALIGNMENT4K) != 0) {
            set_failed("image size is not 4K aligned");
            return -1;
        }
    }
    if (conf.download().enable() && !record_no_download) {
        start_bk_dl_thread();
    }
    if (m_prefetcher && lower_file) {
        m_prefetcher->replay(this);
    }
    return 1;

ERROR_EXIT: {
    int saved_errno = errno;
    delete lower_file;
    delete upper_file;
    errno = saved_errno;
    return -1;
}
}

int ImageFile::compact(IFile *as) {
    return ((LSMT::IFileRO*)m_file)->flatten(as);
}

void ImageFile::set_auth_failed() {
    if (m_status == 0) // only set exit in image boot phase
    {
        m_status = -1;
        m_exception = "Authentication failed";
    }
}

template <typename... Ts>
void ImageFile::set_failed(const Ts &...xs) {
    if (m_status == 0) // only set exit in image boot phase
    {
        m_status = -1;
        m_exception = estring().appends(xs...);
    }
}

int ImageFile::recover_pending_snapshot() {
    auto pending_path = config_path + SNAPSHOT_SUFFIX;
    auto undo_path = config_path + SNAPSHOT_UNDO_SUFFIX;
    auto data_path = absolute_path(conf.upper().data());
    bool pending = false;
    bool undo = false;
    if (path_exists_checked(pending_path, pending) != 0)
        LOG_ERRNO_RETURN(0, -1, "lstat(`) failed, refusing to start.", pending_path);
    if (path_exists_checked(undo_path, undo) != 0)
        LOG_ERRNO_RETURN(0, -1, "lstat(`) failed, refusing to start.", undo_path);

    if (m_expected_undo.enforced &&
        (pending != m_expected_undo.has_pending || undo != m_expected_undo.has_undo))
        LOG_ERROR_RETURN(EBUSY, -1,
                         "snapshot journal presence changed after pre-lock, refusing to start.");

    const auto &journal_lock_fn =
        !m_expected_undo.enforced ? image_service.on_lock_result_inode
                                  : std::function<int(uint64_t, uint64_t)>();
    if (!pending) {
        // the snapshot is either committed or never started, so only a stale record
        // may be left behind
        if (!undo)
            return 0;
        std::string undo_bytes;
        struct stat undo_st = {};
        int undo_fd = -1;
        int undo_lock_fd = -1;
        DEFER({
            int saved = errno;
            if (undo_lock_fd >= 0)
                ::close(undo_lock_fd);
            if (undo_fd >= 0)
                ::close(undo_fd);
            errno = saved;
        });
        if (read_regular_nofollow(undo_path, undo_bytes, undo_st, &undo_fd,
                                  journal_lock_fn, &undo_lock_fd) != 0) {
            int saved = (errno == EBUSY) ? EBUSY : EINVAL;
            LOG_ERROR_RETURN(saved, -1, "` is not a snapshot record, move it away to start.",
                             undo_path);
        }
        if (!is_undo_record_bytes(undo_bytes))
            LOG_ERROR_RETURN(EINVAL, -1, "` is not a snapshot record, move it away to start.",
                             undo_path);
        if (m_expected_undo.enforced &&
            (static_cast<uint64_t>(undo_st.st_dev) != m_expected_undo.undo_dev ||
             static_cast<uint64_t>(undo_st.st_ino) != m_expected_undo.undo_ino))
            LOG_ERROR_RETURN(EBUSY, -1,
                             "stale snapshot undo record ` changed after pre-lock, refusing to start.",
                             undo_path);
        int ur = unlink_if_same_inode_strict(undo_path, undo_st);
        if (ur != 0)
            LOG_ERROR_RETURN((ur > 0) ? EBUSY : errno, -1,
                             "failed to remove stale snapshot undo record `, refusing to start.",
                             undo_path);
        return 0;
    }

    std::string pending_bytes;
    struct stat pending_st = {};
    int pending_fd = -1;
    int pending_lock_fd = -1;
    DEFER({
        int saved = errno;
        if (pending_lock_fd >= 0)
            ::close(pending_lock_fd);
        if (pending_fd >= 0)
            ::close(pending_fd);
        errno = saved;
    });
    if (read_regular_nofollow(pending_path, pending_bytes, pending_st, &pending_fd,
                              journal_lock_fn, &pending_lock_fd) != 0) {
        int saved = (errno == EBUSY) ? EBUSY : EINVAL;
        LOG_ERROR_RETURN(saved, -1, "` is not a snapshot record, move it away to start.",
                         pending_path);
    }
    if (!is_snapshot_record_bytes(pending_bytes))
        LOG_ERROR_RETURN(EINVAL, -1, "` is not a snapshot record, move it away to start.",
                         pending_path);
    if (m_expected_undo.enforced &&
        (static_cast<uint64_t>(pending_st.st_dev) != m_expected_undo.pending_dev ||
         static_cast<uint64_t>(pending_st.st_ino) != m_expected_undo.pending_ino))
        LOG_ERROR_RETURN(EBUSY, -1,
                         "snapshot pending record ` changed after pre-lock, refusing to start.",
                         pending_path);

    // the config is not updated: put a moved layer back
    struct stat undo_st = {};
    int undo_fd = -1;
    int undo_lock_fd = -1;
    DEFER({
        int saved = errno;
        if (undo_lock_fd >= 0)
            ::close(undo_lock_fd);
        if (undo_fd >= 0)
            ::close(undo_fd);
        errno = saved;
    });
    if (undo) {
        struct stat undo_probe = {};
        if (::lstat(undo_path.c_str(), &undo_probe) == 0 &&
            undo_probe.st_dev == pending_st.st_dev &&
            undo_probe.st_ino == pending_st.st_ino)
            LOG_ERROR_RETURN(EINVAL, -1, "` aliases pending record `, refusing to start.",
                             undo_path, pending_path);
        std::string record, recorded, move_to;
        bool has_id = false;
        uint64_t expected_dev = 0, expected_ino = 0;
        if (read_regular_nofollow(undo_path, record, undo_st, &undo_fd,
                                  journal_lock_fn, &undo_lock_fd) != 0) {
            int saved = (errno == EBUSY) ? EBUSY : EINVAL;
            LOG_ERROR_RETURN(saved, -1, "` is invalid, refusing to start.", undo_path);
        }
        if (parse_snapshot_move_record(record, recorded, move_to, &has_id, &expected_dev,
                                       &expected_ino) != 0 ||
            recorded != data_path)
            LOG_ERROR_RETURN(EINVAL, -1, "` is invalid, refusing to start.", undo_path);
        if (m_expected_undo.enforced) {
            bool matches_prelocked =
                (m_expected_undo.has_pair &&
                 static_cast<uint64_t>(undo_st.st_dev) == m_expected_undo.undo_dev &&
                 static_cast<uint64_t>(undo_st.st_ino) == m_expected_undo.undo_ino &&
                 recorded == m_expected_undo.recorded &&
                 move_to == m_expected_undo.move_to &&
                 has_id == m_expected_undo.has_id &&
                 (!has_id || (expected_dev == m_expected_undo.file_dev &&
                              expected_ino == m_expected_undo.file_ino)));
            if (!matches_prelocked)
                LOG_ERROR_RETURN(EBUSY, -1,
                                 "snapshot undo record ` changed after pre-lock, refusing to recover.",
                                 undo_path);
        }
        if (move_layer_back(recorded, move_to, has_id, expected_dev, expected_ino) != 0)
            LOG_ERROR_RETURN(0, -1, "move ` back to ` failed, refusing to start.", move_to,
                             recorded);
    }
    int pr = unlink_if_same_inode_strict(pending_path, pending_st);
    int ur = undo ? unlink_if_same_inode_strict(undo_path, undo_st) : 0;
    if (pr != 0 || ur != 0)
        LOG_ERROR_RETURN((pr > 0 || ur > 0) ? EBUSY : errno, -1,
                         "failed to remove the snapshot records, refusing to start.");
    LOG_INFO("the uncommitted snapshot of ` is discarded.", config_path);
    return 0;
}

void ImageFile::swap_snapshot_layers(LSMT::IFileRW *upper_file) {
    if(m_upper_file) {
        // transfer the sealed layer from m_upper_file to m_lower_file before m_upper_file is destructed
        auto sealed = ((LSMT::IFileRW *)m_upper_file)->get_file(0);
        ((LSMT::IFileRO *)m_lower_file)->insert_file(sealed);
        ((LSMT::IFileRW *)m_upper_file)->clear_files();
        safe_delete(m_upper_file);
    }
    // m_file already writes into upper_file, only the ownership moves here
    auto combo_index = (LSMT::IComboIndex *)((LSMT::IFileRW *)m_file)->index(); // m_file->m_index
    ((LSMT::IFileRO *)m_lower_file)->index(combo_index->backing_index());

    m_upper_file = upper_file;
}

int ImageFile::create_snapshot(const char *new_config_path) {
    if (!m_lower_file || !m_upper_file)
        LOG_ERROR_RETURN(EINVAL, -1, "Lower or upper layer is NULL.");

    if (!config_path.empty() && same_file(new_config_path, config_path))
        LOG_ERROR_RETURN(EINVAL, -1, "` is the active image config of this device.",
                         new_config_path);
    auto pending_path = config_path + SNAPSHOT_SUFFIX;
    auto undo_path = config_path + SNAPSHOT_UNDO_SUFFIX;
    if ((path_exists(pending_path) && same_file(new_config_path, pending_path)) ||
        (path_exists(undo_path) && same_file(new_config_path, undo_path)))
        LOG_ERROR_RETURN(EINVAL, -1, "` is a snapshot record of this device.",
                         new_config_path);

    std::string new_cfg_bytes;
    LOG_INFO("Load new config `.", new_config_path);
    if (read_file_content(new_config_path, new_cfg_bytes) != 0)
        return -1;
    return create_snapshot_from_bytes(new_cfg_bytes);
}

int ImageFile::unlink_owned_journal(const std::string &path, const struct stat &st,
                                    int &lock_fd) {
    struct stat cur = {};
    if (::lstat(path.c_str(), &cur) != 0) {
        if (errno == ENOENT) {
            if (lock_fd >= 0) {
                ::close(lock_fd);
                lock_fd = -1;
            }
            return 0;
        }
        if (lock_fd >= 0) {
            m_retained_journal_locks.push_back(
                {path, static_cast<uint64_t>(st.st_dev), static_cast<uint64_t>(st.st_ino), lock_fd});
            lock_fd = -1;
        }
        return -1;
    }
    if (S_ISLNK(cur.st_mode) || cur.st_dev != st.st_dev || cur.st_ino != st.st_ino) {
        // A different file now occupies `path`: never unlink a foreign occupant.
        if (lock_fd >= 0) {
            ::close(lock_fd);
            lock_fd = -1;
        }
        return 0;
    }
    if (::unlink(path.c_str()) != 0 && errno != ENOENT) {
        if (lock_fd >= 0) {
            m_retained_journal_locks.push_back(
                {path, static_cast<uint64_t>(st.st_dev), static_cast<uint64_t>(st.st_ino), lock_fd});
            lock_fd = -1;
        }
        return -1;
    }
    if (lock_fd >= 0) {
        ::close(lock_fd);
        lock_fd = -1;
    }
    return 0;
}

void ImageFile::retire_removed_journal_locks() {
    std::vector<RetainedJournalLock> kept;
    for (auto &j : m_retained_journal_locks) {
        struct stat cur = {};
        if (::lstat(j.path.c_str(), &cur) != 0) {
            if (errno == ENOENT) {
                if (j.fd >= 0)
                    ::close(j.fd);
            } else {
                // Non-ENOENT error (e.g. EIO/EACCES): cannot prove journal is
                // gone, so retain its lock fd conservatively.
                kept.push_back(std::move(j));
            }
            continue;
        }
        bool still_there = (!S_ISLNK(cur.st_mode) &&
                            static_cast<uint64_t>(cur.st_dev) == j.dev &&
                            static_cast<uint64_t>(cur.st_ino) == j.ino);
        if (still_there) {
            kept.push_back(std::move(j));
        } else if (j.fd >= 0) {
            ::close(j.fd);
        }
    }
    m_retained_journal_locks = std::move(kept);
}

int ImageFile::create_snapshot_from_bytes(const std::string &req_bytes,
                                          const SnapshotBeforeCommitFn &before_commit,
                                          bool *committed_out,
                                          const SnapshotBeforeOpenUpperFn &before_open_upper) {
    if (committed_out)
        *committed_out = false;
    // load new config bytes to get the snapshot layer path
    // open new upper layer
    // restack() current RW layer as snapshot layer
    if (!m_lower_file || !m_upper_file)
        LOG_ERROR_RETURN(EINVAL, -1,
                         "snapshot requires at least one read-only lower layer and a writable upper layer.");

    typedef photon::scoped_lock Lock;
    Lock lock(m_snapshot_mtx);

    auto pending_path = config_path + SNAPSHOT_SUFFIX;
    auto undo_path = config_path + SNAPSHOT_UNDO_SUFFIX;
    bool pending = false;
    bool undo = false;
    if (path_exists_checked(pending_path, pending) != 0)
        LOG_ERRNO_RETURN(0, -1, "lstat(`) failed, refusing snapshot.", pending_path);
    if (path_exists_checked(undo_path, undo) != 0)
        LOG_ERRNO_RETURN(0, -1, "lstat(`) failed, refusing snapshot.", undo_path);
    // only both records together mean that a move may still be in flight
    if (pending && undo)
        LOG_ERROR_RETURN(EBUSY, -1,
                         "a previous snapshot is not committed, restart the device to recover "
                         "before taking another one.");
    if (pending || undo) {
        // Verify identity and content from a single O_NOFOLLOW fd before
        // removing a stale single journal: if this process retained a lock for
        // this path, require an exact (dev, ino) match so a foreign replacement
        // is never unlinked.
        const std::string &stale_path = pending ? pending_path : undo_path;
        std::string stale_bytes;
        struct stat jst = {};
        int stale_fd = -1;
        DEFER({
            if (stale_fd >= 0)
                ::close(stale_fd);
        });
        if (read_regular_nofollow(stale_path, stale_bytes, jst, &stale_fd) != 0)
            LOG_ERROR_RETURN(EBUSY, -1, "` is not a snapshot record, move it away.", stale_path);
        bool has_retained = false;
        bool retained_matches = false;
        for (const auto &j : m_retained_journal_locks) {
            if (j.path == stale_path) {
                has_retained = true;
                if (static_cast<uint64_t>(jst.st_dev) == j.dev &&
                    static_cast<uint64_t>(jst.st_ino) == j.ino) {
                    retained_matches = true;
                    break;
                }
            }
        }
        if (has_retained && !retained_matches)
            LOG_ERROR_RETURN(EBUSY, -1, "` does not match retained snapshot record identity.",
                             stale_path);
        bool ours = pending ? is_snapshot_record_bytes(stale_bytes)
                            : is_undo_record_bytes(stale_bytes);
        if (!ours)
            LOG_ERROR_RETURN(EBUSY, -1, "` is not a snapshot record, move it away.", stale_path);
        int ur = unlink_if_same_inode_strict(stale_path, jst);
        if (ur > 0)
            LOG_ERROR_RETURN(EBUSY, -1, "` changed while removing stale snapshot record.",
                             stale_path);
        if (ur < 0)
            LOG_ERROR_RETURN(0, -1, "failed to remove the stale snapshot record `", stale_path);
    }
    retire_removed_journal_locks();

    std::string new_cfg_bytes = req_bytes;
    ImageConfigNS::ImageConfig new_cfg;
    if (!new_cfg.ParseJSONStream(new_cfg_bytes)) {
        LOG_ERROR_RETURN(EINVAL, -1, "Error parse new snapshot config json.");
    }
    if (!new_cfg.is_valid())
        LOG_ERROR_RETURN(EINVAL, -1, "invalid snapshot request config.");
    if (merge_and_validate_image_attrs(conf, new_cfg, new_cfg_bytes) != 0)
        return -1;
    if (new_cfg_bytes.size() > MAX_CONFIG_BYTES)
        LOG_ERROR_RETURN(EINVAL, -1,
                         "merged snapshot config size ` exceeds maximum ` bytes.",
                         new_cfg_bytes.size(), MAX_CONFIG_BYTES);

    if (snapshot_request_matches(conf, new_cfg)) {
        LOG_INFO("snapshot is already committed, nothing to do.");
        return 0;
    }
    std::string move_to;
    if (validate_snapshot_config(conf, new_cfg, config_path, move_to) != 0)
        return -1;

    struct stat cur_st = {};
    if (m_file->fstat(&cur_st) != 0)
        LOG_ERRNO_RETURN(0, -1, "fstat running image failed.");
    if (cur_st.st_size <= 0)
        LOG_ERROR_RETURN(EINVAL, -1, "invalid running image size `.", cur_st.st_size);
    int cur_rw = ((LSMT::IFileRW *)m_file)->ioctl(LSMT::IFileRW::GetRWType);
    if (cur_rw < 0)
        LOG_ERROR_RETURN(EINVAL, -1, "failed to get current upper rwType.");
    auto upper = new_cfg.upper();
    bool created_upper = false;
    struct stat new_data_st = {};
    struct stat new_idx_st = {};
    UpperCreateOpts create_opts;
    create_opts.is_snapshot = true;
    create_opts.required_vsize_bytes = static_cast<uint64_t>(cur_st.st_size);
    create_opts.default_rw_type = static_cast<LSMT::RWType>(cur_rw);
    create_opts.created_out = &created_upper;
    create_opts.data_stat_out = &new_data_st;
    create_opts.index_stat_out = &new_idx_st;
    create_opts.before_open_upper = before_open_upper;
    errno = 0;
    std::unique_ptr<LSMT::IFileRW> upper_guard(open_upper(upper, &create_opts));
    auto upper_file = upper_guard.get();
    if (!upper_file) {
        if (errno == 0)
            errno = EINVAL;
        LOG_ERROR_RETURN(0, -1, "Open upper layer failed.");
    }
    bool committed = false;
    std::vector<std::string> created_move_dirs;
    DEFER({
        if (!committed) {
            int saved = errno;
            if (created_upper) {
                // Keep upper_guard open until after unlink_if_same_inode so
                // neither newly created inode can be recycled before unlink.
                unlink_if_same_inode(upper.data(), new_data_st);
                unlink_if_same_inode(upper.index(), new_idx_st);
            }
            // Always destroy upper_guard before restoring errno so Photon's
            // iouring_close cannot overwrite the failure errno (e.g. ESTALE)
            // after this DEFER exits.
            upper_guard.reset();
            rmdir_tracked(created_move_dirs);
            errno = saved;
        }
    });
    struct stat upper_st = {};
    if (upper_file->fstat(&upper_st) != 0)
        LOG_ERRNO_RETURN(0, -1, "fstat snapshot upper failed.");
    if (upper_st.st_size != cur_st.st_size)
        LOG_ERROR_RETURN(EINVAL, -1,
                         "snapshot upper size ` does not match running image size `.",
                         upper_st.st_size, cur_st.st_size);
    if (upper_file->index() && upper_file->index()->size() > 0)
        LOG_ERROR_RETURN(EINVAL, -1,
                         "snapshot upper layer must be empty (got ` existing mappings).",
                         upper_file->index()->size());

    if (((LSMT::IFileRO *)m_lower_file)->reserve_files(1) != 0)
        LOG_ERROR_RETURN(0, -1, "failed to reserve a slot for the sealed layer.");

    auto data_path = absolute_path(conf.upper().data());
    auto req_lowers = new_cfg.lowers();
    const std::string sealed_lower_path =
        !move_to.empty() ? move_to : req_lowers.back().file();
    auto *sealed_file = ((LSMT::IFileRW *)m_upper_file)->get_file(0);
    struct stat sealed_st = {};
    if (!sealed_file || sealed_file->fstat(&sealed_st) != 0)
        LOG_ERRNO_RETURN(0, -1, "fstat open upper data file failed.");
    const uint64_t sealed_dev = static_cast<uint64_t>(sealed_st.st_dev);
    const uint64_t sealed_ino = static_cast<uint64_t>(sealed_st.st_ino);

    // Verify actual opened new-upper fds are mutually distinct and distinct
    // from the currently open old upper data and index inodes (tracked from
    // open_upper / prior restack, never skipped).
    if (!m_has_upper_index_stat) {
        LOG_ERROR_RETURN(EINVAL, -1, "missing active upper index inode identity.");
    }
    auto same_dev_ino = [](const struct stat &a, const struct stat &b) {
        return a.st_dev == b.st_dev && a.st_ino == b.st_ino;
    };
    if (same_dev_ino(new_data_st, new_idx_st) ||
        same_dev_ino(new_data_st, sealed_st) ||
        same_dev_ino(new_idx_st, sealed_st) ||
        same_dev_ino(new_data_st, m_upper_index_st) ||
        same_dev_ino(new_idx_st, m_upper_index_st)) {
        LOG_ERROR_RETURN(EINVAL, -1,
                         "snapshot upper fds alias each other or the active upper inodes.");
    }

    // Create missing parent directories for move_to and pin BOTH source and
    // destination parent dirfds (O_PATH) BEFORE before_commit() so commit locks
    // and the final renameat2(RENAME_NOREPLACE) operate on the EXACT SAME
    // directory inodes even if an ancestor directory is renamed concurrently;
    // created_move_dirs is rolled back via DEFER on failure.
    int move_src_dirfd = -1;
    int move_dst_dirfd = -1;
    std::string move_src_base;
    std::string move_dst_base;
    struct stat move_dst_parent_st = {};
    DEFER({
        int saved = errno;
        if (move_dst_dirfd >= 0)
            ::close(move_dst_dirfd);
        if (move_src_dirfd >= 0)
            ::close(move_src_dirfd);
        errno = saved;
    });
    if (!move_to.empty()) {
        std::string src_dir = parent_dir(data_path);
        move_src_base = path_basename(data_path);
        std::string dst_dir = parent_dir(move_to);
        move_dst_base = path_basename(move_to);
        if (move_src_base.empty() || move_src_base == "." || move_src_base == ".." ||
            move_dst_base.empty() || move_dst_base == "." || move_dst_base == "..")
            LOG_ERROR_RETURN(EINVAL, -1, "invalid snapshot move path ` -> `.", data_path, move_to);
        if (mkdir_p_track(dst_dir, created_move_dirs) != 0)
            LOG_ERRNO_RETURN(0, -1, "failed to create the directory of `", move_to);
        move_src_dirfd = ::open(src_dir.c_str(), O_PATH | O_DIRECTORY | O_CLOEXEC);
        if (move_src_dirfd < 0)
            LOG_ERRNO_RETURN(0, -1, "open(`) failed", src_dir);
        move_dst_dirfd = ::open(dst_dir.c_str(), O_PATH | O_DIRECTORY | O_CLOEXEC);
        if (move_dst_dirfd < 0)
            LOG_ERRNO_RETURN(0, -1, "open(`) failed", dst_dir);
        if (::fstat(move_dst_dirfd, &move_dst_parent_st) != 0)
            LOG_ERRNO_RETURN(0, -1, "fstat(`) failed", dst_dir);
        if (!S_ISDIR(move_dst_parent_st.st_mode))
            LOG_ERROR_RETURN(ENOTDIR, -1, "` is not a directory.", dst_dir);
        struct stat data_st = {};
        if (::fstatat(move_src_dirfd, move_src_base.c_str(), &data_st, AT_SYMLINK_NOFOLLOW) != 0)
            LOG_ERRNO_RETURN(0, -1, "fstatat(`) failed", data_path);
        if (S_ISLNK(data_st.st_mode))
            LOG_ERROR_RETURN(EINVAL, -1, "the upper data ` is a symlink, refusing to move it.",
                             data_path);
        if (static_cast<uint64_t>(data_st.st_dev) != sealed_dev ||
            static_cast<uint64_t>(data_st.st_ino) != sealed_ino)
            LOG_ERROR_RETURN(ESTALE, -1,
                             "upper data ` changed identity before move, refusing snapshot.",
                             data_path);
        if (move_dst_parent_st.st_dev != data_st.st_dev)
            LOG_ERROR_RETURN(EXDEV, -1, "` is not on the same file system as `.", move_to,
                             data_path);
    }

    if (before_commit) {
        SnapshotCommitInfo commit_info;
        commit_info.new_upper_data = upper.data();
        commit_info.new_upper_data_dev = static_cast<uint64_t>(new_data_st.st_dev);
        commit_info.new_upper_data_ino = static_cast<uint64_t>(new_data_st.st_ino);
        commit_info.has_new_upper_data_stat = true;
        commit_info.new_upper_index = upper.index();
        commit_info.new_upper_index_dev = static_cast<uint64_t>(new_idx_st.st_dev);
        commit_info.new_upper_index_ino = static_cast<uint64_t>(new_idx_st.st_ino);
        commit_info.has_new_upper_index_stat = true;
        commit_info.sealed_lower_path = sealed_lower_path;
        commit_info.sealed_lower_dev = sealed_dev;
        commit_info.sealed_lower_ino = sealed_ino;
        commit_info.has_sealed_lower_stat = true;
        commit_info.is_move = !move_to.empty();
        if (!move_to.empty()) {
            commit_info.has_move_dst_dir_stat = true;
            commit_info.move_dst_dir_dev = static_cast<uint64_t>(move_dst_parent_st.st_dev);
            commit_info.move_dst_dir_ino = static_cast<uint64_t>(move_dst_parent_st.st_ino);
            commit_info.move_dst_base = move_dst_base;
        }
        if (before_commit(commit_info) != 0)
            return -1;
    }

    // the move record comes first, so a pending `.snapshot` always has a complete one;
    // lock each journal inode inside write_journal() BEFORE linkat() publishes it.
    struct stat undo_st = {}, pending_st = {};
    int undo_lock_fd = -1;
    int new_cfg_lock_fd = -1;
    DEFER({
        int saved = errno;
        if (undo_lock_fd >= 0)
            ::close(undo_lock_fd);
        if (new_cfg_lock_fd >= 0)
            ::close(new_cfg_lock_fd);
        errno = saved;
    });
    if (!move_to.empty()) {
        if (write_journal(undo_path, snapshot_move_record(data_path, move_to, sealed_dev, sealed_ino),
                          &undo_st, image_service.on_lock_result_inode, &undo_lock_fd) != 0)
            return -1;
    }
    if (write_journal(pending_path, new_cfg_bytes, &pending_st,
                      image_service.on_lock_result_inode, &new_cfg_lock_fd) != 0) {
        int saved = errno;
        if (!move_to.empty())
            unlink_owned_journal(undo_path, undo_st, undo_lock_fd);
        errno = saved;
        return -1;
    }

    bool moved = false;
    bool rollback_failed = false;
    int rollback_errno = 0;
    auto verify_path_inode = [](const std::string &path, uint64_t expected_dev,
                                uint64_t expected_ino, bool follow_links) -> bool {
        struct stat st = {};
        int r = follow_links ? ::stat(path.c_str(), &st) : ::lstat(path.c_str(), &st);
        if (r != 0)
            return false;
        if (!follow_links && S_ISLNK(st.st_mode))
            return false;
        return static_cast<uint64_t>(st.st_dev) == expected_dev &&
               static_cast<uint64_t>(st.st_ino) == expected_ino;
    };

    auto rollback_moved_layer = [&]() -> int {
        // Attempt rollback at most once; preserve the first failure errno
        // (e.g. ESTALE when a common ancestor dir was renamed) rather than
        // overwriting it with ENOENT on a redundant outer retry.
        if (rollback_failed) {
            errno = rollback_errno;
            return -1;
        }
        struct stat cur_dst = {};
        if (move_src_dirfd >= 0 && move_dst_dirfd >= 0 &&
            ::fstatat(move_dst_dirfd, move_dst_base.c_str(), &cur_dst, AT_SYMLINK_NOFOLLOW) == 0 &&
            !S_ISLNK(cur_dst.st_mode) &&
            static_cast<uint64_t>(cur_dst.st_dev) == sealed_dev &&
            static_cast<uint64_t>(cur_dst.st_ino) == sealed_ino) {
            if (renameat_noreplace(move_dst_dirfd, move_dst_base.c_str(),
                                   move_src_dirfd, move_src_base.c_str()) == 0) {
                if (verify_path_inode(data_path, sealed_dev, sealed_ino, false))
                    return 0;
                rollback_failed = true;
                rollback_errno = ESTALE;
                errno = ESTALE;
                return -1;
            }
        }
        if (move_layer_back(data_path, move_to, true, sealed_dev, sealed_ino) != 0) {
            rollback_failed = true;
            rollback_errno = (errno != 0) ? errno : EIO;
            errno = rollback_errno;
            return -1;
        }
        if (!verify_path_inode(data_path, sealed_dev, sealed_ino, false)) {
            rollback_failed = true;
            rollback_errno = ESTALE;
            errno = ESTALE;
            return -1;
        }
        return 0;
    };

    auto commit = [&]() -> int {
        if (!move_to.empty()) {
            struct stat src_st = {};
            if (::fstatat(move_src_dirfd, move_src_base.c_str(), &src_st, AT_SYMLINK_NOFOLLOW) != 0 ||
                S_ISLNK(src_st.st_mode) ||
                static_cast<uint64_t>(src_st.st_dev) != sealed_dev ||
                static_cast<uint64_t>(src_st.st_ino) != sealed_ino) {
                LOG_ERROR_RETURN(ESTALE, -1,
                                 "upper data ` changed identity before rename, aborting commit.",
                                 data_path);
            }
            if (renameat_noreplace(move_src_dirfd, move_src_base.c_str(),
                                   move_dst_dirfd, move_dst_base.c_str()) != 0)
                LOG_ERRNO_RETURN(0, -1, "rename(`) to ` failed", data_path, move_to);
            moved = true;
            struct stat dst_st = {};
            if (::fstatat(move_dst_dirfd, move_dst_base.c_str(), &dst_st, AT_SYMLINK_NOFOLLOW) != 0 ||
                S_ISLNK(dst_st.st_mode) ||
                static_cast<uint64_t>(dst_st.st_dev) != sealed_dev ||
                static_cast<uint64_t>(dst_st.st_ino) != sealed_ino ||
                !verify_path_inode(move_to, sealed_dev, sealed_ino, false)) {
                int stale_err = ESTALE;
                if (rollback_moved_layer() == 0)
                    moved = false;
                LOG_ERROR_RETURN(stale_err, -1,
                                 "moved sealed lower ` does not resolve to sealed inode, aborting commit.",
                                 move_to);
            }
        } else {
            if (!verify_path_inode(sealed_lower_path, sealed_dev, sealed_ino, true)) {
                LOG_ERROR_RETURN(ESTALE, -1,
                                 "in-place sealed lower ` does not match open upper inode, aborting commit.",
                                 sealed_lower_path);
            }
        }
        if (!verify_path_inode(upper.data(), static_cast<uint64_t>(new_data_st.st_dev),
                               static_cast<uint64_t>(new_data_st.st_ino), true) ||
            !verify_path_inode(upper.index(), static_cast<uint64_t>(new_idx_st.st_dev),
                               static_cast<uint64_t>(new_idx_st.st_ino), true)) {
            int stale_err = ESTALE;
            if (moved && rollback_moved_layer() == 0)
                moved = false;
            LOG_ERROR_RETURN(stale_err, -1,
                             "new upper paths (`, `) no longer match opened upper inodes, aborting commit.",
                             upper.data(), upper.index());
        }
        if (!verify_path_inode(pending_path, static_cast<uint64_t>(pending_st.st_dev),
                               static_cast<uint64_t>(pending_st.st_ino), false)) {
            int stale_err = ESTALE;
            if (moved && rollback_moved_layer() == 0)
                moved = false;
            LOG_ERROR_RETURN(stale_err, -1,
                             "pending snapshot config ` changed identity before rename, aborting commit.",
                             pending_path);
        }
        if (::rename(pending_path.c_str(), config_path.c_str()) != 0) {
            int rename_errno = errno;
            if (moved) {
                if (rollback_moved_layer() != 0)
                    LOG_ERROR_RETURN(0, -1, "the layer stays at `", move_to);
                moved = false;
            }
            errno = rename_errno;
            LOG_ERRNO_RETURN(0, -1, "rename(`) to ` failed", pending_path, config_path);
        }
        return 0;
    };

    if (((LSMT::IFileRW *)m_file)->restack(upper_file, commit) != 0) {
        int saved_errno = errno;
        auto retain_journal_locks = [&]() {
            if (undo_lock_fd >= 0) {
                m_retained_journal_locks.push_back(
                    {undo_path, static_cast<uint64_t>(undo_st.st_dev),
                     static_cast<uint64_t>(undo_st.st_ino), undo_lock_fd});
                undo_lock_fd = -1;
            }
            if (new_cfg_lock_fd >= 0) {
                m_retained_journal_locks.push_back(
                    {pending_path, static_cast<uint64_t>(pending_st.st_dev),
                     static_cast<uint64_t>(pending_st.st_ino), new_cfg_lock_fd});
                new_cfg_lock_fd = -1;
            }
        };
        // Only attempt rollback move (and preserve journals + their inode locks
        // on failure) when rename actually moved the source; otherwise remove
        // each journal individually by matching inode and retain locks only for
        // any journal that could not be unlinked.
        if (moved && rollback_moved_layer() != 0) {
            retain_journal_locks();
            LOG_ERROR_RETURN(0, -1, "move ` back to ` failed, keep the records.", move_to,
                             data_path);
        }
        if (unlink_owned_journal(pending_path, pending_st, new_cfg_lock_fd) != 0)
            LOG_WARN("failed to remove pending snapshot record `, retaining its lock", pending_path);
        if (!move_to.empty() && unlink_owned_journal(undo_path, undo_st, undo_lock_fd) != 0)
            LOG_WARN("failed to remove snapshot undo record `, retaining its lock", undo_path);
        errno = saved_errno;
        LOG_ERRNO_RETURN(0, -1, "Restack new rwlayer failed.");
    }

    committed = true;
    m_upper_index_st = new_idx_st;
    m_has_upper_index_stat = true;
    if (new_cfg_lock_fd >= 0) {
        if (m_config_inode_lock_fd >= 0)
            ::close(m_config_inode_lock_fd);
        m_config_inode_lock_fd = new_cfg_lock_fd;
        new_cfg_lock_fd = -1;
    }
    swap_snapshot_layers(upper_file);
    upper_guard.release();
    conf.Swap(new_cfg);
    if (!move_to.empty() && unlink_owned_journal(undo_path, undo_st, undo_lock_fd) != 0)
        LOG_WARN("failed to unlink committed undo record `, retaining its lock", undo_path);
    if (committed_out)
        *committed_out = true;
    LOG_INFO("snapshot committed, config ` is updated.", config_path);
    return 0;
}

int ImageFile::resize(uint64_t target_size, bool resize_fs) {
    if (read_only) {
        LOG_ERROR_RETURN(EROFS, -1, "cannot resize a read-only image (no upper layer)");
    }
    // a size that is not a multiple of the device block would leave a
    // truncated tail block
    uint32_t align = LSMT::ALIGNMENT4K;
    if (target_size % align != 0) {
        LOG_ERROR_RETURN(EINVAL, -1, "target size must be ` aligned, got `", align, target_size);
    }

    auto rw = (LSMT::IFileRW *)m_file;
    struct stat st;
    if (m_file->fstat(&st) != 0) {
         LOG_ERRNO_RETURN(0, -1, "fstat failed");
    }
    uint64_t current = (uint64_t)st.st_size;

    if (target_size == current && !resize_fs) {
        LOG_INFO("vsize already equals target (` bytes), nothing to do", target_size);
        return 0;
    }

    if (target_size > current) {
        // Expand: grow block device first, then filesystem
        if (rw->update_vsize(target_size) != 0) {
            LOG_ERROR_RETURN(0, -1, "failed to update vsize for expand");
        }
    }

    if (resize_fs) {
#ifdef PHOTON_ENABLE_RESIZE
        auto aligned = new_aligned_file_adaptor(m_file, LSMT::ALIGNMENT4K, true, false);
        if (aligned == nullptr) {
            LOG_ERROR_RETURN(0, -1, "failed to create 4K aligned adaptor for resize");
        }
        DEFER(delete aligned);
        if (photon::fs::resize_extfs(aligned, target_size, 0) != 0) {
            if (target_size >= current) {
                LOG_ERROR("resize_extfs failed. "
                          "Re-run to retry or use e2fsck to recover.");
            } else {
                LOG_ERROR("resize_extfs failed during shrink.");
            }
            return -1;
        }
#else
        LOG_ERROR_RETURN(ENOSYS, -1, "resize_fs not supported (built without PHOTON_ENABLE_RESIZE)");
#endif
    }

    if (target_size < current) {
        // Shrink: shrinking without resizing the filesystem is unsafe.
         if (!resize_fs) {
             LOG_ERROR_RETURN(EINVAL, -1, "cannot shrink without resizing filesystem");
         }
        // Shrink: update vsize after filesystem is shrunk
        if (rw->update_vsize(target_size) != 0) {
            LOG_ERROR("filesystem resized but failed to update vsize. Re-run to retry.");
            return -1;
        }
    }

    LOG_INFO("resize done: ` -> ` bytes", current, target_size);
    return 0;
}
