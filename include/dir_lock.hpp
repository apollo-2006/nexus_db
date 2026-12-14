#pragma once
#include <fcntl.h>
#include <sys/file.h>
#include <unistd.h>

#include <cerrno>
#include <cstring>
#include <stdexcept>
#include <string>

// Holds a database directory for one opener at a time.
//
// Two of them cannot share one. The second would replay the first's live log and
// then, on a clean close, flush those records and delete the log, while the first
// went on appending to a file that no longer has a name.
//
// The kernel drops the lock when the descriptor closes, however the process ends,
// so a kill leaves nothing behind to clean up. The LOCK file itself stays: removing
// it would let one opener lock the old file while another creates a new one.
class DirLock {
    int fd_ = -1;

public:
    explicit DirLock(const std::string& dir) {
#ifndef __EMSCRIPTEN__  // the demo's filesystem lives in one page, with nobody to share it
        const std::string path = dir + "/LOCK";
        fd_ = ::open(path.c_str(), O_RDWR | O_CREAT | O_CLOEXEC, 0644);
        if (fd_ < 0) throw std::runtime_error("cannot open " + path + ": " + std::strerror(errno));
        if (::flock(fd_, LOCK_EX | LOCK_NB) != 0) {
            const int why = errno;
            ::close(fd_);
            throw std::runtime_error(why == EWOULDBLOCK ? dir + " is already open"
                                                        : "cannot lock " + path + ": " + std::strerror(why));
        }
#else
        (void)dir;
#endif
    }

    ~DirLock() {
        if (fd_ >= 0) ::close(fd_);
    }

    DirLock(const DirLock&) = delete;
    DirLock& operator=(const DirLock&) = delete;
};
