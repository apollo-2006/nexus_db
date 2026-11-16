#include "../include/db.hpp"
#include <cstdio>
#include <cstring>
#include <optional>
#include <string>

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
}