#pragma once
#include <fcntl.h>
#include <unistd.h>

#include <cerrno>
#include <cstring>
#include <stdexcept>
#include <string>
#include <vector>

#include "crc32c.hpp"
#include "durable.hpp"
#include "encoding.hpp"
#include "record.hpp"

// The write-ahead log: every write is appended here before it reaches the
// memtable, so a crash loses nothing that the caller was told had been written.
//
//     header   "NXWAL" 5 bytes, version u8
//     records  [crc u32][len u32][payload], crc covering the payload
//     payload  one or more of [flags u8][klen u32][key][vlen u32][value]
//
// A payload holding several writes is a batch: one checksum covers all of them,
// so replay applies the whole batch or none of it. Version 2 logs held exactly
// one write per record and read the same way.
//
// Each write is the shape an SSTable stores. The length and checksum in front
// of it are what let replay tell a record that was fully written from one the
// crash cut short, or one the disk handed back changed: the first log format had
// neither, and replayed a flipped byte in a value as if it had been written.
namespace wal {

inline constexpr char MAGIC[5] = {'N', 'X', 'W', 'A', 'L'};
inline constexpr uint8_t VERSION = 3;
inline constexpr uint8_t OLDEST_VERSION = 2;
inline constexpr size_t HEADER_BYTES = sizeof(MAGIC) + 1;

}  // namespace wal

class WriteAheadLog {
private:
    std::string filepath;
    int fd_ = -1;
    bool sync_;
    off_t end_ = 0;         // where the next record goes
    bool dirty_ = false;    // holds bytes the device may not have yet
    bool named_ = false;    // the directory entry for this file has been synced
    bool broken_ = false;   // a failed write left it in a state nobody can vouch for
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
    // With `sync_every`, an append returns only once the record is on the device.
    // Without it the record is in the kernel's page cache when that returns,
    // which survives this process dying but not the machine losing power.
    WriteAheadLog(const std::string& path, bool sync_every) : filepath(path), sync_(sync_every) {
        fd_ = ::open(filepath.c_str(), O_WRONLY | O_CREAT | O_APPEND | O_CLOEXEC, 0644);
        if (fd_ < 0) throw std::runtime_error("cannot open " + filepath + ": " + std::strerror(errno));

        end_ = ::lseek(fd_, 0, SEEK_END);
        if (end_ != 0) return;
        try {
            std::string header(wal::MAGIC, sizeof(wal::MAGIC));
            append_u8(header, wal::VERSION);
            write_all(header);
            end_ = static_cast<off_t>(header.size());
            dirty_ = true;
            if (sync_) sync();
        } catch (...) {
            // Nothing is in it yet. Left behind, it would be a newer log than the
            // one still being written to.
            ::close(fd_);
            ::unlink(filepath.c_str());
            throw;
        }
    }

    ~WriteAheadLog() {
        if (fd_ >= 0) ::close(fd_);
    }

    WriteAheadLog(const WriteAheadLog&) = delete;
    WriteAheadLog& operator=(const WriteAheadLog&) = delete;

    // Both appends throw if the record could not be written: a write the log does
    // not hold must not be reported as done.
    void append(const std::string& key, const std::string& value, bool tombstone) {
        begin();
        append_record(scratch_, key, value, tombstone);
        commit(sync_);
    }

    // Several writes as one record. Replay sees all of them or none.
    void append_batch(const std::vector<Record>& batch, bool and_sync) {
        begin();
        for (const Record& r : batch) append_record(scratch_, r.key, r.value, r.tombstone);
        commit(and_sync || sync_);
    }

    // Returns once everything appended so far is on the device.
    void sync() {
        if (broken_) throw std::runtime_error(filepath + " failed an earlier write and takes no more");
        if (!dirty_) return;
        // After a failed sync the kernel may drop the pages and report the next
        // one as a success, so there is no retrying: the log is done.
        // fdatasync skips the metadata fsync would also flush (the modification
        // time), but still writes the file size, which an append changes.
        if (::fdatasync(fd_) != 0) {
            broken_ = true;
            throw std::runtime_error("cannot sync " + filepath + ": " + std::strerror(errno));
        }
        if (!named_) {
            sync_parent_dir(filepath);
            named_ = true;
        }
        dirty_ = false;
    }

    const std::string& path() const { return filepath; }

private:
    void begin() {
        if (broken_) throw std::runtime_error(filepath + " failed an earlier write and takes no more");
        scratch_.clear();
        scratch_.resize(8);  // checksum and length, filled in once the payload is known
    }

    void commit(bool and_sync) {

        const uint32_t len = static_cast<uint32_t>(scratch_.size() - 8);
        const uint32_t crc = crc32c(scratch_.data() + 8, len);
        for (int i = 0; i < 4; i++) {
            scratch_[static_cast<size_t>(i)] = static_cast<char>((crc >> (8 * i)) & 0xFF);
            scratch_[static_cast<size_t>(4 + i)] = static_cast<char>((len >> (8 * i)) & 0xFF);
        }

        // One write call for the whole record, so a process killed mid-append
        // leaves either all of it or a tail the checksum rejects.
        try {
            write_all(scratch_);
        } catch (...) {
            // A full disk can take half a record. Left there, it would sit in
            // front of every later append, and replay stops at the first record
            // that is not whole.
            if (::ftruncate(fd_, end_) != 0) broken_ = true;
            throw;
        }
        end_ += static_cast<off_t>(scratch_.size());
        dirty_ = true;
        if (and_sync) sync();
    }
};
