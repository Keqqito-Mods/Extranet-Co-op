#pragma once
// Minimal ZIP writer (v0.6.0, roadmap stage 1 item 13): STORED entries only (no compression), so no
// zip library is needed. Explorer, 7-Zip and Python's zipfile open the result. Engine-free and
// covered by ProtocolTests.

#include <cstdint>
#include <cstring>
#include <string>
#include <vector>

#include "Validation.hpp"

namespace ME3Coop {

struct ZipEntry {
    std::string name;              // path inside the zip, '/' separators
    std::vector<uint8_t> data;
};

// dosDate/dosTime: MS-DOS packed date and time stamped on every entry.
inline std::vector<uint8_t> BuildStoredZip(const std::vector<ZipEntry>& entries, uint16_t dosDate = 0x5821, uint16_t dosTime = 0) {
    std::vector<uint8_t> out, central;
    auto put16 = [](std::vector<uint8_t>& v, uint16_t x) { v.push_back(static_cast<uint8_t>(x)); v.push_back(static_cast<uint8_t>(x >> 8)); };
    auto put32 = [&](std::vector<uint8_t>& v, uint32_t x) { put16(v, static_cast<uint16_t>(x)); put16(v, static_cast<uint16_t>(x >> 16)); };
    for (const ZipEntry& e : entries) {
        const uint32_t crc = e.data.empty() ? 0 : Crc32(e.data.data(), e.data.size());
        const uint32_t size = static_cast<uint32_t>(e.data.size());
        const uint32_t localOffset = static_cast<uint32_t>(out.size());
        // Local file header
        put32(out, 0x04034b50); put16(out, 20); put16(out, 0); put16(out, 0);   // version, flags, method = stored
        put16(out, dosTime); put16(out, dosDate);
        put32(out, crc); put32(out, size); put32(out, size);
        put16(out, static_cast<uint16_t>(e.name.size())); put16(out, 0);
        out.insert(out.end(), e.name.begin(), e.name.end());
        out.insert(out.end(), e.data.begin(), e.data.end());
        // Central directory record
        put32(central, 0x02014b50); put16(central, 20); put16(central, 20); put16(central, 0); put16(central, 0);
        put16(central, dosTime); put16(central, dosDate);
        put32(central, crc); put32(central, size); put32(central, size);
        put16(central, static_cast<uint16_t>(e.name.size())); put16(central, 0); put16(central, 0);
        put16(central, 0); put16(central, 0); put32(central, 0); put32(central, localOffset);
        central.insert(central.end(), e.name.begin(), e.name.end());
    }
    const uint32_t centralOffset = static_cast<uint32_t>(out.size());
    out.insert(out.end(), central.begin(), central.end());
    // End of central directory
    put32(out, 0x06054b50); put16(out, 0); put16(out, 0);
    put16(out, static_cast<uint16_t>(entries.size())); put16(out, static_cast<uint16_t>(entries.size()));
    put32(out, static_cast<uint32_t>(central.size())); put32(out, centralOffset); put16(out, 0);
    return out;
}

} // namespace ME3Coop
