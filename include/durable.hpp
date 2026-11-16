#pragma once
#include <fcntl.h>
#include <unistd.h>

#include <string>

// Getting bytes onto the disk rather than into the kernel's page cache.
//
// close() promises nothing: the data may sit in memory for another thirty
// seconds, and a power cut in that window loses it. fsync is the call that
// returns only once the device has it.

inline bool sync_file(const std::string& path) {
    const int fd = ::open(path.c_str(), O_RDONLY | O_CLOEXEC);
    if (fd < 0) return false;
    const int rc = ::fsync(fd);
    ::close(fd);
    return rc == 0;
}

// A new or renamed file is an entry in its directory, and that entry is data
// too. Without this a file can be fully synced and still not exist after a
// power cut, because the directory that names it never reached the disk.
inline void sync_parent_dir(const std::string& path) {
    const size_t slash = path.find_last_of('/');
    const std::string dir = slash == std::string::npos ? "." : path.substr(0, slash);
    const int fd = ::open(dir.c_str(), O_RDONLY | O_DIRECTORY | O_CLOEXEC);
    if (fd < 0) return;
    ::fsync(fd);  // some filesystems refuse to sync a directory; nothing to do about it here
    ::close(fd);
}
