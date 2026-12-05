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

#include <climits>
#include <deque>
#include <string>
#include <sys/stat.h>
#include <unistd.h>
#include <utility>

namespace overlaybd_path {

inline void push_front_components(const std::string &path,
                                  std::deque<std::string> &queue) {
    // Push in reverse so the first component lands at queue.front().
    size_t end = path.size();
    while (end > 0) {
        while (end > 0 && path[end - 1] == '/')
            end--;
        if (end == 0)
            break;
        size_t start = end;
        while (start > 0 && path[start - 1] != '/')
            start--;
        queue.push_front(path.substr(start, end - start));
        end = start;
    }
}

// Resolve a path left-to-right following POSIX VFS rules even when trailing
// components do not exist yet: symlinks are expanded BEFORE applying any
// subsequent ".." component (so "/work/sym/../x" with sym -> "/work/a/sub"
// resolves to "/work/a/x", never "/work/x"). Returns "" on symlink loop.
inline std::string resolve_target_path(const std::string &raw_path) {
    if (raw_path.empty() || raw_path.find('\0') != std::string::npos)
        return "";
    std::string abs = raw_path;
    if (abs[0] != '/') {
        char cwd[PATH_MAX];
        if (::getcwd(cwd, sizeof(cwd)) == nullptr)
            return "";
        abs = std::string(cwd) + "/" + abs;
    }
    std::deque<std::string> comps;
    push_front_components(abs, comps);

    std::string cur = "/";
    int symlinks = 0;
    while (!comps.empty()) {
        std::string seg = std::move(comps.front());
        comps.pop_front();
        if (seg.empty() || seg == ".")
            continue;
        if (seg == "..") {
            if (cur != "/") {
                auto slash = cur.find_last_of('/');
                cur = (slash == 0) ? "/" : cur.substr(0, slash);
            }
            continue;
        }
        std::string cand = (cur == "/") ? ("/" + seg) : (cur + "/" + seg);
        struct stat lst;
        if (::lstat(cand.c_str(), &lst) == 0 && S_ISLNK(lst.st_mode)) {
            if (++symlinks > 40)
                return ""; // ELOOP
            char link_buf[PATH_MAX];
            ssize_t n = ::readlink(cand.c_str(), link_buf,
                                   sizeof(link_buf) - 1);
            if (n <= 0)
                return "";
            link_buf[n] = '\0';
            std::string target(link_buf);
            if (target[0] == '/')
                cur = "/";
            push_front_components(target, comps);
            continue;
        }
        cur = std::move(cand);
    }
    return cur;
}

} // namespace overlaybd_path
