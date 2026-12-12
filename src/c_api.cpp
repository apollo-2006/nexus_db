#include "../include/db.hpp"
#include <cstdio>
#include <cstring>
#include <optional>
#include <string>
#include <vector>

// Prevents C++ name mangling so Python ctypes can locate these exact function signatures
extern "C" {
NexusDB* db_create(const char* path) {
    return new NexusDB(path);
}

void db_destroy(NexusDB* db) {
    delete db;
}

void db_put(NexusDB* db, const char* key, const char* value) {
    db->put(key, value);
}

const char* db_get(NexusDB* db, const char* key) {
    std::optional<std::string> val;
    try {
        val = db->get(key);
    } catch (const std::exception& e) {
        // This signature has no way to say "damaged" apart from "missing", so the
        // reason goes to stderr. A caller that needs the difference wants a
        // status code here.
        std::fprintf(stderr, "[NexusDB] %s\n", e.what());
        return nullptr;
    }
    if (val) {
        char* res = new char[val->length() + 1];
        std::strcpy(res, val->c_str());
        return res;
    }
    return nullptr;
}

// Up to `limit` live keys with start <= key < end, in key order; an empty end
// means no upper bound. The result is key, NUL, value, NUL, repeated, with its
// total length in *out_len, and is released with db_free_string. Null if the
// scan met a damaged block.
const char* db_scan(NexusDB* db, const char* start, const char* end, int limit, size_t* out_len) {
    std::string packed;
    try {
        for (const auto& [key, value] : db->scan(start, end, limit < 0 ? NexusDB::NO_LIMIT : static_cast<size_t>(limit))) {
            packed.append(key).push_back('\0');
            packed.append(value).push_back('\0');
        }
    } catch (const std::exception& e) {
        std::fprintf(stderr, "[NexusDB] %s\n", e.what());
        *out_len = 0;
        return nullptr;
    }
    char* res = new char[packed.size() + 1];
    std::memcpy(res, packed.data(), packed.size());
    res[packed.size()] = '\0';
    *out_len = packed.size();
    return res;
}

void db_free_string(const char* str) {
    delete[] str;
}

// The calls below are for a caller that has to know whether a write happened,
// which the ones above cannot say. Keys and values carry lengths, so they may
// hold any byte. Every call returns 0 or more on success and -1 on failure, with
// the reason in db_error(), which is kept per thread.
static thread_local std::string last_error;

const char* db_error() {
    return last_error.c_str();
}

NexusDB* db_open(const char* path) {
    try {
        return new NexusDB(path);
    } catch (const std::exception& e) {
        last_error = e.what();
        return nullptr;
    }
}

// `batch` is records back to back, as the log stores them:
// [flags u8][klen u32][key][vlen u32][value], little endian, flag 1 a deletion.
// All of them apply or none do. With `sync`, returns once they are on the device.
int db_write(NexusDB* db, const char* batch, size_t len, int sync) {
    try {
        ByteReader in(batch, len);
        std::vector<Record> records;
        Record r;
        while (in.left() > 0) {
            if (!read_record(in, r)) throw std::runtime_error("malformed batch");
            records.push_back(r);
        }
        db->write_batch(records, sync != 0);
        return 0;
    } catch (const std::exception& e) {
        last_error = e.what();
        return -1;
    }
}

static char* copy_out(const std::string& bytes, size_t* out_len) {
    char* res = new char[bytes.size() + 1];
    std::memcpy(res, bytes.data(), bytes.size());
    res[bytes.size()] = '\0';
    *out_len = bytes.size();
    return res;
}

// 1 if found, 0 if not. The value is released with db_free_string.
int db_read(NexusDB* db, const char* key, size_t klen, char** out, size_t* out_len) {
    try {
        const auto val = db->get(std::string(key, klen));
        if (!val) return 0;
        *out = copy_out(*val, out_len);
        return 1;
    } catch (const std::exception& e) {
        last_error = e.what();
        return -1;
    }
}

// Live records with start <= key < end in the format db_write takes, at most
// `limit` of them (no limit if negative). Returns how many.
long long db_range(NexusDB* db, const char* start, size_t slen, const char* end, size_t elen, long long limit,
                   char** out, size_t* out_len) {
    try {
        std::string packed;
        const auto rows = db->scan(std::string(start, slen), std::string(end, elen),
                                   limit < 0 ? NexusDB::NO_LIMIT : static_cast<size_t>(limit));
        for (const auto& [key, value] : rows) append_record(packed, key, value, false);
        *out = copy_out(packed, out_len);
        return static_cast<long long>(rows.size());
    } catch (const std::exception& e) {
        last_error = e.what();
        return -1;
    }
}
}
