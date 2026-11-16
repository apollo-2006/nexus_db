#pragma once
#include <cstdint>
#include <cstring>
#include <istream>
#include <ostream>
#include <string>
#include <string_view>

// Fixed-width little-endian encoding for everything the engine writes.
//
// The first format wrote size_t directly, so a file written by a 64-bit build
// could not be read by a 32-bit one, and the WebAssembly build is 32-bit. Lengths
// are u32 and offsets u64 on every target.

inline void put_u32(std::ostream& out, uint32_t v) {
    char b[4];
    for (int i = 0; i < 4; i++) b[i] = static_cast<char>((v >> (8 * i)) & 0xFF);
    out.write(b, 4);
}

inline void put_u64(std::ostream& out, uint64_t v) {
    char b[8];
    for (int i = 0; i < 8; i++) b[i] = static_cast<char>((v >> (8 * i)) & 0xFF);
    out.write(b, 8);
}

inline void put_u8(std::ostream& out, uint8_t v) { out.write(reinterpret_cast<const char*>(&v), 1); }

inline void put_bytes(std::ostream& out, const std::string& s) {
    put_u32(out, static_cast<uint32_t>(s.size()));
    out.write(s.data(), static_cast<std::streamsize>(s.size()));
}

inline bool get_u32(std::istream& in, uint32_t& v) {
    unsigned char b[4];
    if (!in.read(reinterpret_cast<char*>(b), 4)) return false;
    v = 0;
    for (int i = 0; i < 4; i++) v |= static_cast<uint32_t>(b[i]) << (8 * i);
    return true;
}

inline bool get_u64(std::istream& in, uint64_t& v) {
    unsigned char b[8];
    if (!in.read(reinterpret_cast<char*>(b), 8)) return false;
    v = 0;
    for (int i = 0; i < 8; i++) v |= static_cast<uint64_t>(b[i]) << (8 * i);
    return true;
}

inline bool get_u8(std::istream& in, uint8_t& v) {
    return static_cast<bool>(in.read(reinterpret_cast<char*>(&v), 1));
}

// Reads a length-prefixed string, refusing a length that cannot fit in what is
// left of the file. A truncated or corrupt record otherwise asks for an
// allocation the size of whatever garbage the length field happened to hold.
inline bool get_bytes(std::istream& in, std::string& s, uint64_t bytes_left) {
    uint32_t len;
    if (!get_u32(in, len)) return false;
    if (len > bytes_left) return false;
    s.assign(len, '\0');
    return len == 0 || static_cast<bool>(in.read(&s[0], len));
}

// The same encoding into a buffer rather than a stream. Anything that carries a
// checksum is built here first, because the checksum covers the finished bytes.

inline void append_u8(std::string& out, uint8_t v) { out.push_back(static_cast<char>(v)); }

inline void append_u32(std::string& out, uint32_t v) {
    for (int i = 0; i < 4; i++) out.push_back(static_cast<char>((v >> (8 * i)) & 0xFF));
}

inline void append_u64(std::string& out, uint64_t v) {
    for (int i = 0; i < 8; i++) out.push_back(static_cast<char>((v >> (8 * i)) & 0xFF));
}

inline void append_bytes(std::string& out, std::string_view s) {
    append_u32(out, static_cast<uint32_t>(s.size()));
    out.append(s.data(), s.size());
}

// Decodes from bytes already in memory. Every read is bounds checked and fails
// rather than running off the end, so a damaged length can never reach past the
// buffer it came from.
class ByteReader {
public:
    ByteReader(const char* data, size_t n) : p_(data), end_(data + n) {}
    explicit ByteReader(const std::string& s) : ByteReader(s.data(), s.size()) {}

    size_t left() const { return static_cast<size_t>(end_ - p_); }

    bool u8(uint8_t& v) {
        if (left() < 1) return false;
        v = static_cast<uint8_t>(*p_++);
        return true;
    }

    bool u32(uint32_t& v) {
        if (left() < 4) return false;
        v = 0;
        for (int i = 0; i < 4; i++) v |= static_cast<uint32_t>(static_cast<unsigned char>(p_[i])) << (8 * i);
        p_ += 4;
        return true;
    }

    bool u64(uint64_t& v) {
        if (left() < 8) return false;
        v = 0;
        for (int i = 0; i < 8; i++) v |= static_cast<uint64_t>(static_cast<unsigned char>(p_[i])) << (8 * i);
        p_ += 8;
        return true;
    }

    // A length-prefixed string, as a view into the buffer: nothing is copied
    // until the caller decides this is the record it wanted.
    bool bytes(std::string_view& s) {
        uint32_t len;
        if (!u32(len) || len > left()) return false;
        s = std::string_view(p_, len);
        p_ += len;
        return true;
    }

    bool raw(size_t n, std::string_view& s) {
        if (n > left()) return false;
        s = std::string_view(p_, n);
        p_ += n;
        return true;
    }

private:
    const char* p_;
    const char* end_;
};
