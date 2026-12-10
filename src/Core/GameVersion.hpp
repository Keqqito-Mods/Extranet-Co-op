#pragma once
#include <cstdint>
#include <string>

namespace ME3Coop {

struct GameVersionResult {
    bool isTargetGame = false;   // v0.16.0: the exe this build is for (GameInfo::kExeName)
    bool readOk = false;
    bool matches = false;       // 2.0.0.48602, the build SdkLayout.hpp was verified against
    bool overridden = false;    // <Mod>.ignoreversion present next to the exe
    uint16_t version[4] = {};
    std::string ToString() const;
};

GameVersionResult CheckGameVersion();

} // namespace ME3Coop
