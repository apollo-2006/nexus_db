#pragma once
#include <cstdint>
#include <stdexcept>
#include <string>

#include "encoding.hpp"

// One version of one key, as it is held in memory and written to disk.
//
// A deletion is a record whose tombstone flag is set, not a value with a
// reserved shape. The engine used to store the literal string "@@TOMBSTONE@@",
// which a caller could write by accident and read back as a missing key.
struct Record {
    std::string key;
    std::string value;
    bool tombstone = false;
};

// Bit 0 of the flags byte that precedes every stored record.
inline constexpr uint8_t RECORD_TOMBSTONE = 1u << 0;

// Stored bytes failed their checksum, or do not parse as what they claim to be.
//
// This is thrown rather than turned into a miss. A damaged block that read as
// "key not found" would let the search carry on into older files and hand back
// a value that was overwritten or deleted long ago.
struct Corruption : std::runtime_error {
    using std::runtime_error::runtime_error;
};

// [flags u8][klen u32][key][vlen u32][value], the shape of a record in a log and
// in an SSTable block alike.
inline void append_record(std::string& out, std::string_view key, std::string_view value, bool tombstone) {
    append_u8(out, tombstone ? RECORD_TOMBSTONE : 0);
    append_bytes(out, key);
    append_bytes(out, value);
}

inline bool read_record(ByteReader& in, Record& r) {
    uint8_t flags;
    std::string_view key, value;
    if (!in.u8(flags) || !in.bytes(key) || !in.bytes(value)) return false;
    r.key.assign(key);
    r.value.assign(value);
    r.tombstone = (flags & RECORD_TOMBSTONE) != 0;
    return true;
}
