#pragma once
// Platform-independent helpers for validating untrusted network input.
// Kept header-only and free of Windows/engine dependencies so tests/ProtocolTests.cpp
// can exercise them natively.

#include <cstdint>
#include "Core/GameInfo.hpp"
#include <cstddef>
#include <cstring>
#include <string>

namespace ME3Coop {

// ---------------------------------------------------------------------------
// CRC32 (IEEE 802.3, reflected, poly 0xEDB88320) for save-file integrity.
// ---------------------------------------------------------------------------
inline uint32_t Crc32(const uint8_t* data, size_t len, uint32_t crc = 0) {
    struct Table {
        uint32_t t[256];
        Table() {
            for (uint32_t i = 0; i < 256; ++i) {
                uint32_t c = i;
                for (int k = 0; k < 8; ++k) c = (c & 1) ? (0xEDB88320u ^ (c >> 1)) : (c >> 1);
                t[i] = c;
            }
        }
    };
    static const Table table;   // thread-safe magic static
    crc = ~crc;
    for (size_t i = 0; i < len; ++i) crc = table.t[(crc ^ data[i]) & 0xFFu] ^ (crc >> 8);
    return ~crc;
}

// FNV-1a 32-bit, used for stable network IDs derived from object path names.
inline uint32_t Fnv1a32(const char* s, uint32_t h = 2166136261u) {
    while (s && *s) { h ^= static_cast<uint8_t>(*s++); h *= 16777619u; }
    return h;
}

// FNV-1a 64-bit, used for the optional session password.
inline uint64_t Fnv1a64(const char* s, uint64_t h = 1469598103934665603ull) {
    while (s && *s) { h ^= static_cast<uint8_t>(*s++); h *= 1099511628211ull; }
    return h;
}

inline uint64_t HashSessionPassword(const char* password) {
    if (!password || !password[0]) return 0;                 // 0 = "no password"
    return Fnv1a64(password, Fnv1a64(GameInfo::kSessionSalt));
}

// ---------------------------------------------------------------------------
// Fixed-size char fields from the wire are NOT guaranteed to be terminated.
// Always read them through this.
// ---------------------------------------------------------------------------
template <size_t N>
inline std::string SafeString(const char (&field)[N]) {
    size_t len = 0;
    while (len < N && field[len] != '\0') ++len;
    return std::string(field, len);
}

template <size_t N>
inline void CopyToField(char (&field)[N], const std::string& s) {
    size_t n = s.size() < (N - 1) ? s.size() : (N - 1);
    memcpy(field, s.data(), n);
    memset(field + n, 0, N - n);
}

// ---------------------------------------------------------------------------
// Save-file name rules. A career folder or file name received from a peer is
// only accepted if it is a plain name: [A-Za-z0-9 _-.], no "..", no separators,
// no drive letters, bounded length. Files must end in ".pcsav".
// ---------------------------------------------------------------------------
inline bool IsSafePathComponent(const std::string& s, size_t maxLen = 63) {
    if (s.empty() || s.size() > maxLen) return false;
    if (s == "." || s == "..") return false;
    if (s.find("..") != std::string::npos) return false;
    if (s.front() == ' ' || s.back() == ' ' || s.back() == '.') return false;
    for (char c : s) {
        bool ok = (c >= 'A' && c <= 'Z') || (c >= 'a' && c <= 'z') || (c >= '0' && c <= '9') ||
                  c == '_' || c == '-' || c == ' ' || c == '.';
        if (!ok) return false;
    }
    // Reserved DOS device names (CON, NUL, COM1 ...) are rejected outright.
    std::string upper;
    for (char c : s) upper += (c >= 'a' && c <= 'z') ? static_cast<char>(c - 32) : c;
    size_t dot = upper.find('.');
    std::string stem = upper.substr(0, dot);
    static const char* reserved[] = { "CON", "PRN", "AUX", "NUL", "COM1", "COM2", "COM3", "COM4",
                                      "LPT1", "LPT2", "LPT3" };
    for (const char* r : reserved) if (stem == r) return false;
    return true;
}

inline bool IsSafeSaveFileName(const std::string& s) {
    if (!IsSafePathComponent(s)) return false;
    const std::string ext = ".pcsav";
    if (s.size() <= ext.size()) return false;
    std::string tail = s.substr(s.size() - ext.size());
    for (auto& c : tail) if (c >= 'A' && c <= 'Z') c = static_cast<char>(c + 32);
    return tail == ext;
}

constexpr uint32_t kMaxSaveFileBytes = 4u * 1024u * 1024u;   // ME3 saves are ~30-200 KB

} // namespace ME3Coop
