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
#include <photon/fs/filesystem.h>

// switch to local file after background download finished, and audit for local file pread
// operations. if initialized with local file, only audit for pread.
class ISwitchFile : public photon::fs::IFile {
public:
    virtual void set_switch_file(const char *filepath) = 0;
    // Switch directly to an already-opened, verified local IFile (taking
    // ownership of local_file and optional pre-acquired lock_fd, closing both
    // if the switch is refused or fails).
    virtual void set_switch_file(photon::fs::IFile *local_file, const char *filepath,
                                 int lock_fd = -1) = 0;
    // Acquire the shared local-inode lock (if configured) BEFORE verifying a
    // local file's contents so the inode cannot be opened RW between hashing
    // and switching. Returns 0 on success (with lock_fd_out == -1 if no hook
    // is installed, or >= 0 for an owned lock fd), or -1 on lock conflict.
    virtual int acquire_local_inode_lock(uint64_t dev, uint64_t ino, int &lock_fd_out) {
        (void)dev;
        (void)ino;
        lock_fd_out = -1;
        return 0;
    }
    // Optional callback invoked with (st_dev, st_ino) of the opened local file
    // before switching reads to it; returns an owned lock fd (>= 0) closed on
    // SwitchFile destruction, or < 0 to refuse switching to the local file.
    virtual void set_local_inode_lock_fn(std::function<int(uint64_t, uint64_t)> fn) {
        (void)fn;
    }
};

extern "C" ISwitchFile *new_switch_file(photon::fs::IFile *source, bool local = false,
                                        const char *filepath = nullptr);

