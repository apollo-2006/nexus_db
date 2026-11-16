#pragma once
#include <array>
#include <cstddef>
#include <cstdint>
#include <string>

// CRC-32C (Castagnoli), the checksum every block, log record and manifest carries.
//
// A disk or a bad cable can hand back bytes that differ from what was written,
// and without a checksum the engine parses them as lengths and keys. This is the
// table-driven form that eats eight bytes a step, so it needs no CPU extension
// and runs the same in the WebAssembly build.
namespace crc32c_detail {

constexpr std::array<std::array<uint32_t, 256>, 8> make_tables() {
    std::array<std::array<uint32_t, 256>, 8> t{};
    for (uint32_t i = 0; i < 256; i++) {
        uint32_t crc = i;
        for (int bit = 0; bit < 8; bit++) crc = (crc >> 1) ^ ((crc & 1) ? 0x82F63B78u : 0u);
        t[0][i] = crc;
    }
    for (uint32_t i = 0; i < 256; i++) {
        for (size_t k = 1; k < 8; k++) t[k][i] = (t[k - 1][i] >> 8) ^ t[0][t[k - 1][i] & 0xFF];
    }
    return t;
}

inline constexpr std::array<std::array<uint32_t, 256>, 8> TABLES = make_tables();

}  // namespace crc32c_detail

inline uint32_t crc32c(const void* data, size_t n) {
    const auto& t = crc32c_detail::TABLES;
    const unsigned char* p = static_cast<const unsigned char*>(data);
    uint32_t crc = 0xFFFFFFFFu;

    while (n >= 8) {
        const uint32_t lo = crc ^ (static_cast<uint32_t>(p[0]) | static_cast<uint32_t>(p[1]) << 8 |
                                   static_cast<uint32_t>(p[2]) << 16 | static_cast<uint32_t>(p[3]) << 24);
        crc = t[7][lo & 0xFF] ^ t[6][(lo >> 8) & 0xFF] ^ t[5][(lo >> 16) & 0xFF] ^ t[4][lo >> 24] ^
              t[3][p[4]] ^ t[2][p[5]] ^ t[1][p[6]] ^ t[0][p[7]];
        p += 8;
        n -= 8;
    }
    while (n--) crc = t[0][(crc ^ *p++) & 0xFF] ^ (crc >> 8);

    return ~crc;
}

inline uint32_t crc32c(const std::string& bytes) { return crc32c(bytes.data(), bytes.size()); }
