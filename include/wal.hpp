#pragma once
#include <fcntl.h>
#include <unistd.h>

#include <cerrno>
#include <cstring>
#include <stdexcept>
#include <string>

#include "crc32c.hpp"
#include "durable.hpp"
#include "encoding.hpp"
#include "record.hpp"

// The write-ahead log: every write is appended here before it reaches the
// memtable, so a crash loses nothing that the caller was told had been written.
//
//     header   "NXWAL" 5 bytes, version u8
//     records  [crc u32][len u32][payload], crc covering the payload
//     payload  [flags u8][klen u32][key][vlen u32][value]
//
// The payload is the shape an SSTable stores. The length and checksum in front
// of it are what let replay tell a record that was fully written from one the
// crash cut short, or one the disk handed back changed: the first log format had
// neither, and replayed a flipped byte in a value as if it had been written.
namespace wal {

inline constexpr char MAGIC[5] = {'N', 'X', 'W', 'A', 'L'};
inline constexpr uint8_t VERSION = 2;
inline constexpr size_t HEADER_BYTES = sizeof(MAGIC) + 1;

}  // namespace wal

class WriteAheadLog {
private:
    std::string filepath;
    int fd_ = -1;
    bool sync_;
    std::string scratch_;

    void write_all(const std::string& bytes) {
        const char* p = bytes.data();
        size_t left = bytes.size();
        while (left > 0) {
            const ssize_t n = ::write(fd_, p, left);
            if (n < 0) {
                if (errno == EINTR) continue;
                throw std::runtime_error("cannot append to " + filepath + ": " + std::strerror(errno));
            }
            p += n;
            left -= static_cast<size_t>(n);
        }
    }

public:
    // With `sync`, append() returns only once the record is on the device.
    // Without it the record is in the kernel's page cache when append() returns,
    // which survives this process dying but not the machine losing power.
    WriteAheadLog(const std::string& path, bool sync) : filepath(path), sync_(sync) {
        fd_ = ::open(filepath.c_str(), O_WRONLY | O_CREAT | O_APPEND | O_CLOEXEC, 0644);
        if (fd_ < 0) throw std::runtime_error("cannot open " + filepath + ": " + std::strerror(errno));

        if (::lseek(fd_, 0, SEEK_END) == 0) {
            std::string header(wal::MAGIC, sizeof(wal::MAGIC));
            append_u8(header, wal::VERSION);
            write_all(header);
            if (sync_) {
                ::fsync(fd_);
                sync_parent_dir(filepath);
            }
        }
    }

    ~WriteAheadLog() {
        if (fd_ >= 0) ::close(fd_);
    }

    WriteAheadLog(const WriteAheadLog&) = delete;
    WriteAheadLog& operator=(const WriteAheadLog&) = delete;

    // Throws if the record could not be written: a write the log does not hold
    // must not be reported as done.
    void append(const std::string& key, const std::string& value, bool tombstone) {
        scratch_.clear();
        scratch_.resize(8);  // checksum and length, filled in once the payload is known
        append_record(scratch_, key, value, tombstone);

        const uint32_t len = static_cast<uint32_t>(scratch_.size() - 8);
        const uint32_t crc = crc32c(scratch_.data() + 8, len);
        for (int i = 0; i < 4; i++) {
            scratch_[static_cast<size_t>(i)] = static_cast<char>((crc >> (8 * i)) & 0xFF);
            scratch_[static_cast<size_t>(4 + i)] = static_cast<char>((len >> (8 * i)) & 0xFF);
        }

        // One write call for the whole record, so a process killed mid-append
        // leaves either all of it or a tail the checksum rejects.
        write_all(scratch_);

        // fdatasync skips the metadata fsync would also flush (the modification
        // time), but still writes the file size, which an append changes.
        if (sync_ && ::fdatasync(fd_) != 0) {
            throw std::runtime_error("cannot sync " + filepath + ": " + std::strerror(errno));
        }
    }

    const std::string& path() const { return filepath; }
};
