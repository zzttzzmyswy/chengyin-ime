// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once
#include <cerrno>
#include <fcntl.h>
#include <string>
#include <sys/file.h>
#include <unistd.h>

namespace chengyin {
class PosixProfileLock {
public:
    PosixProfileLock() = default;
    PosixProfileLock(const PosixProfileLock &) = delete;
    PosixProfileLock &operator=(const PosixProfileLock &) = delete;
    ~PosixProfileLock() { if (fd_ >= 0) { ::close(fd_); } }

    // The sync store creates this lock before its first transaction. Ordinary
    // learning in a directory that has never synchronized needs no lock file.
    bool acquire(const std::string &path, bool create) {
        do {
            fd_ = ::open(path.c_str(), O_RDWR | O_CLOEXEC | O_NOFOLLOW | (create ? O_CREAT : 0), 0600);
        } while (fd_ < 0 && errno == EINTR);
        if (fd_ < 0) { return !create && (errno == ENOENT || errno == ENOTDIR); }
        int rc;
        do { rc = ::flock(fd_, LOCK_EX); } while (rc < 0 && errno == EINTR);
        return rc == 0;
    }
private:
    int fd_ = -1;
};
} // namespace chengyin
