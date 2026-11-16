#pragma once
#include <algorithm>
#include <cstdint>
#include <cstring>
#include <fstream>
#include <optional>
#include <string>
#include <vector>

#include "bloom.hpp"
#include "crc32c.hpp"
#include "durable.hpp"
#include "encoding.hpp"
#include "record.hpp"

// A sorted string table: what a memtable becomes when it is flushed, and the
// unit compaction merges. Immutable once written.
//
// Layout, little-endian throughout:
//
//     magic         "NXSSTBL"   7 bytes
//     version       u8          5
//     count         u64         records in the file
//     tombstones    u64         how many of them are deletions
//     index_offset  u64
//     bloom_offset  u64
//     bloom_bits    u64
//     bloom_hashes  u32
//     index_stride  u32         records between index entries
//     header_crc    u32         over every header byte before it
//     records       count * [flags u8][klen u32][key][vlen u32][value]
//     index         [entries u32] then entries * [klen u32][key][offset u64][crc u32]
//     bloom         ceil(bloom_bits / 8) bytes
//     meta_crc      u32         over the index and the Bloom filter
//
// The records between one index entry and the next are a block, and the entry
// carries the block's checksum. A point lookup asks the Bloom filter whether the
// key can be here at all, reads the one block that could hold it, and checks
// that block before believing a byte of it.
namespace sst {

inline constexpr char MAGIC[7] = {'N', 'X', 'S', 'S', 'T', 'B', 'L'};
inline constexpr uint8_t VERSION = 5;
inline constexpr size_t HEADER_BYTES = sizeof(MAGIC) + 1 + 8 * 5 + 4 * 2 + 4;
inline constexpr uint32_t DEFAULT_INDEX_STRIDE = 16;

}  // namespace sst

// Writes one file. Records must arrive in key order with one version of each key.
class SSTableWriter {
public:
    static bool write(const std::string& path, const std::vector<Record>& records,
                      uint32_t index_stride = sst::DEFAULT_INDEX_STRIDE,
                      int bloom_bits_per_key = BloomFilter::DEFAULT_BITS_PER_KEY) {
        std::ofstream out(path, std::ios::binary | std::ios::trunc);
        if (!out) return false;

        // Header first with the offsets left blank: they are only known once the
        // records are down, and rewriting a few bytes beats buffering the file.
        out.write(header(records.size(), 0, 0, 0, 0, 0, index_stride).data(), sst::HEADER_BYTES);

        struct IndexEntry {
            std::string key;
            uint64_t offset;
            uint32_t crc;
        };
        std::vector<IndexEntry> index;
        std::vector<std::string> keys;
        keys.reserve(records.size());

        uint64_t tombstones = 0;
        uint64_t offset = sst::HEADER_BYTES;
        std::string block;

        // A block is checksummed as the bytes that go to disk, so it is built in
        // memory and written whole.
        const auto close_block = [&] {
            if (index.empty()) return;
            index.back().crc = crc32c(block);
            out.write(block.data(), static_cast<std::streamsize>(block.size()));
            offset += block.size();
            block.clear();
        };

        for (size_t i = 0; i < records.size(); i++) {
            // The first and last records are always indexed, so the index also
            // carries the key range of the file.
            if (i % index_stride == 0 || i + 1 == records.size()) {
                close_block();
                index.push_back(IndexEntry{records[i].key, offset, 0});
            }
            if (records[i].tombstone) tombstones++;
            append_record(block, records[i].key, records[i].value, records[i].tombstone);
            keys.push_back(records[i].key);
        }
        close_block();

        const uint64_t index_offset = offset;
        std::string meta;
        append_u32(meta, static_cast<uint32_t>(index.size()));
        for (const auto& entry : index) {
            append_bytes(meta, entry.key);
            append_u64(meta, entry.offset);
            append_u32(meta, entry.crc);
        }

        const BloomFilter bloom = BloomFilter::build(keys, bloom_bits_per_key);
        const uint64_t bloom_offset = index_offset + meta.size();
        meta.append(reinterpret_cast<const char*>(bloom.bytes().data()), bloom.bytes().size());
        append_u32(meta, crc32c(meta));
        out.write(meta.data(), static_cast<std::streamsize>(meta.size()));

        out.seekp(0, std::ios::beg);
        out.write(header(records.size(), tombstones, index_offset, bloom_offset, bloom.bit_count(),
                         bloom.hash_count(), index_stride)
                      .data(),
                  sst::HEADER_BYTES);

        out.close();
        if (!out) return false;

        // The caller is about to name this file in the manifest and delete the
        // log that held these records, so it has to be on the device first.
        return sync_file(path);
    }

private:
    static std::string header(uint64_t count, uint64_t tombstones, uint64_t index_offset, uint64_t bloom_offset,
                              uint64_t bloom_bits, uint32_t bloom_hashes, uint32_t index_stride) {
        std::string h(sst::MAGIC, sizeof(sst::MAGIC));
        append_u8(h, sst::VERSION);
        append_u64(h, count);
        append_u64(h, tombstones);
        append_u64(h, index_offset);
        append_u64(h, bloom_offset);
        append_u64(h, bloom_bits);
        append_u32(h, bloom_hashes);
        append_u32(h, index_stride);
        append_u32(h, crc32c(h));
        return h;
    }
};

// An open file: its Bloom filter and sparse index are read once and kept, the
// records stay on disk. Immutable and therefore safe to share between readers.
class SSTableReader {
public:
    explicit SSTableReader(std::string path) : path_(std::move(path)) { load(); }

    // False for anything that is not a whole file of this format: a file from
    // another version, a truncated one, or one whose header, index or Bloom
    // filter fails its checksum.
    bool ok() const { return ok_; }
    const std::string& path() const { return path_; }
    uint64_t record_count() const { return count_; }
    // How many of those records are deletions. A level thick with them is worth
    // compacting even when its size is within budget: the space they hold down
    // is only released once they meet the values they delete.
    uint64_t tombstone_count() const { return tombstones_; }
    uint64_t file_bytes() const { return file_size_; }
    // Both empty when the file holds no records.
    const std::string& min_key() const { return min_key_; }
    const std::string& max_key() const { return max_key_; }

    // Whether this file could hold the key at all: key range first, since it is
    // free, then the Bloom filter.
    bool may_hold(const std::string& key) const {
        if (!ok_ || count_ == 0) return false;
        if (key < min_key_ || key > max_key_) return false;
        return bloom_.maybe_contains(key);
    }

    // The record for `key`, or nothing. A tombstone comes back like any other
    // record: only the caller knows whether an older file is still worth reading.
    // Throws Corruption if the block that would hold the key is damaged.
    std::optional<Record> get(const std::string& key) const {
        if (!may_hold(key)) return std::nullopt;

        // The last indexed record whose key is not above the target starts the
        // only block the key can be in.
        auto it = std::upper_bound(index_.begin(), index_.end(), key,
                                   [](const std::string& k, const IndexEntry& entry) { return k < entry.key; });
        if (it == index_.begin()) return std::nullopt;
        const size_t block = static_cast<size_t>(it - index_.begin()) - 1;

        std::ifstream in(path_, std::ios::binary);
        std::string bytes;
        read_block(in, block, bytes);

        ByteReader reader(bytes);
        while (reader.left() > 0) {
            uint8_t flags;
            std::string_view found, value;
            if (!reader.u8(flags) || !reader.bytes(found) || !reader.bytes(value)) throw malformed(block);

            if (found == key) {
                Record r;
                r.key.assign(found);
                r.value.assign(value);
                r.tombstone = (flags & RECORD_TOMBSTONE) != 0;
                return r;
            }
            if (found > key) break;  // sorted: the key is not in this file
        }
        return std::nullopt;
    }

    // Walks the file in key order, one block in memory at a time. Each block is
    // checked as it is read, so this throws Corruption when it reaches a damaged
    // one. The reader has to outlive the iterator.
    class Iterator {
    public:
        explicit Iterator(const SSTableReader& reader) : reader_(&reader), in_(reader.path_, std::ios::binary) {}

        void seek_to_first() { load(0); }

        // Positions at the first record whose key is not below `key`.
        void seek(const std::string& key) {
            const auto& index = reader_->index_;
            auto it = std::upper_bound(index.begin(), index.end(), key,
                                       [](const std::string& k, const IndexEntry& entry) { return k < entry.key; });
            // The block before the first one that starts above the key. If the
            // key is past everything in it, stepping rolls into the next block,
            // which starts above the key.
            load(it == index.begin() ? 0 : static_cast<size_t>(it - index.begin()) - 1);
            while (valid() && records_[pos_].key < key) next();
        }

        bool valid() const { return pos_ < records_.size(); }
        const Record& record() const { return records_[pos_]; }

        void next() {
            if (++pos_ >= records_.size()) load(block_ + 1);
        }

    private:
        void load(size_t block) {
            records_.clear();
            pos_ = 0;
            block_ = block;
            if (!reader_->ok_ || block >= reader_->index_.size()) return;

            reader_->read_block(in_, block, bytes_);
            ByteReader in(bytes_);
            while (in.left() > 0) {
                Record r;
                if (!read_record(in, r)) throw reader_->malformed(block);
                records_.push_back(std::move(r));
            }
        }

        const SSTableReader* reader_;
        std::ifstream in_;
        std::string bytes_;
        std::vector<Record> records_;
        size_t pos_ = 0;
        size_t block_ = 0;
    };

    // Every record in key order, for tests. Throws Corruption rather than
    // returning part of a file.
    std::vector<Record> read_all() const {
        std::vector<Record> records;
        records.reserve(static_cast<size_t>(count_));
        Iterator it(*this);
        for (it.seek_to_first(); it.valid(); it.next()) records.push_back(it.record());
        if (ok_ && records.size() != count_) {
            throw Corruption(path_ + " holds " + std::to_string(records.size()) + " records but its header says " +
                             std::to_string(count_));
        }
        return records;
    }

private:
    struct IndexEntry {
        std::string key;
        uint64_t offset;
        uint32_t crc;
    };

    void load() {
        std::ifstream in(path_, std::ios::binary);
        if (!in.is_open()) return;

        in.seekg(0, std::ios::end);
        file_size_ = static_cast<uint64_t>(in.tellg());
        in.seekg(0, std::ios::beg);
        if (file_size_ < sst::HEADER_BYTES + 4) return;

        // Anything this build does not recognise is refused rather than read as
        // lengths, which is what a file from an older format would be.
        std::string head(sst::HEADER_BYTES, '\0');
        if (!in.read(&head[0], sst::HEADER_BYTES)) return;
        if (std::memcmp(head.data(), sst::MAGIC, sizeof(sst::MAGIC)) != 0) return;
        if (static_cast<uint8_t>(head[sizeof(sst::MAGIC)]) != sst::VERSION) return;

        ByteReader header(head.data() + sizeof(sst::MAGIC) + 1, sst::HEADER_BYTES - sizeof(sst::MAGIC) - 1);
        uint64_t bloom_offset = 0, bloom_bits = 0;
        uint32_t bloom_hashes = 0, stride = 0, header_crc = 0;
        if (!header.u64(count_) || !header.u64(tombstones_) || !header.u64(index_offset_) ||
            !header.u64(bloom_offset) || !header.u64(bloom_bits) || !header.u32(bloom_hashes) ||
            !header.u32(stride) || !header.u32(header_crc))
            return;
        if (header_crc != crc32c(head.data(), sst::HEADER_BYTES - 4)) return;
        if (index_offset_ < sst::HEADER_BYTES || index_offset_ > bloom_offset || bloom_offset > file_size_ - 4) return;

        // The index and the filter decide which block a read looks in and
        // whether it looks at all, so they are checked before either is used.
        std::string meta(static_cast<size_t>(file_size_ - index_offset_), '\0');
        in.seekg(static_cast<std::streamoff>(index_offset_), std::ios::beg);
        if (!in.read(&meta[0], static_cast<std::streamsize>(meta.size()))) return;

        ByteReader tail(meta.data() + meta.size() - 4, 4);
        uint32_t meta_crc = 0;
        tail.u32(meta_crc);
        if (meta_crc != crc32c(meta.data(), meta.size() - 4)) return;

        ByteReader index(meta.data(), static_cast<size_t>(bloom_offset - index_offset_));
        uint32_t entries;
        if (!index.u32(entries)) return;
        index_.reserve(entries);
        for (uint32_t i = 0; i < entries; i++) {
            std::string_view key;
            IndexEntry entry;
            if (!index.bytes(key) || !index.u64(entry.offset) || !index.u32(entry.crc)) return;
            if (entry.offset < sst::HEADER_BYTES || entry.offset > index_offset_) return;
            if (!index_.empty() && entry.offset <= index_.back().offset) return;
            entry.key.assign(key);
            index_.push_back(std::move(entry));
        }

        const uint64_t bloom_bytes = (bloom_bits + 7) / 8;
        if (bloom_offset + bloom_bytes + 4 != file_size_) return;
        const char* bloom_start = meta.data() + (bloom_offset - index_offset_);
        std::vector<uint8_t> bits(bloom_start, bloom_start + bloom_bytes);
        bloom_ = BloomFilter(std::move(bits), bloom_bits, bloom_hashes);

        if (!index_.empty()) {
            min_key_ = index_.front().key;
            max_key_ = index_.back().key;
        }
        ok_ = true;
    }

    // Reads one block and checks it. A block runs from its index entry to the
    // next one, or to the start of the index for the last.
    void read_block(std::ifstream& in, size_t block, std::string& bytes) const {
        const uint64_t begin = index_[block].offset;
        const uint64_t end = block + 1 < index_.size() ? index_[block + 1].offset : index_offset_;
        bytes.resize(static_cast<size_t>(end - begin));

        if (!in.is_open()) throw Corruption(path_ + " cannot be opened");
        in.seekg(static_cast<std::streamoff>(begin), std::ios::beg);
        if (!in.read(&bytes[0], static_cast<std::streamsize>(bytes.size()))) {
            throw Corruption(path_ + " ends before the block at offset " + std::to_string(begin));
        }
        if (crc32c(bytes) != index_[block].crc) {
            throw Corruption(path_ + ": the block at offset " + std::to_string(begin) + " fails its checksum");
        }
    }

    Corruption malformed(size_t block) const {
        return Corruption(path_ + ": the block at offset " + std::to_string(index_[block].offset) +
                          " passes its checksum but does not parse as records");
    }

    std::string path_;
    bool ok_ = false;
    uint64_t count_ = 0;
    uint64_t tombstones_ = 0;
    uint64_t file_size_ = 0;
    uint64_t index_offset_ = 0;
    std::vector<IndexEntry> index_;
    BloomFilter bloom_;
    std::string min_key_, max_key_;
};
