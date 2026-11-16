#include "../include/db.hpp"
#include <cstdio>
#include <cstring>
#include <optional>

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

void db_free_string(const char* str) {
    delete[] str;
}
}