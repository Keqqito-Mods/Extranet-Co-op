#include "GameVersion.hpp"
#include "Core/GameInfo.hpp"

#include <Windows.h>
#include <string>
#include <vector>

#include "Log.hpp"

namespace ME3Coop {

// The only build the offsets in Game/SdkLayout.hpp were verified against.
static const uint16_t kExpected[4] = { 2, 0, 0, 48602 };

GameVersionResult CheckGameVersion() {
    GameVersionResult r;
    wchar_t path[MAX_PATH] = {0};
    GetModuleFileNameW(nullptr, path, MAX_PATH);
    std::wstring exe(path);
    std::wstring name = exe.substr(exe.find_last_of(L"\\/") + 1);
    for (auto& c : name) c = static_cast<wchar_t>(towlower(c));
    r.isTargetGame = (name == GameInfo::kExeNameLower);

    DWORD dummy = 0;
    DWORD size = GetFileVersionInfoSizeW(path, &dummy);
    if (size) {
        std::vector<uint8_t> data(size);
        VS_FIXEDFILEINFO* info = nullptr;
        UINT len = 0;
        if (GetFileVersionInfoW(path, 0, size, data.data()) &&
            VerQueryValueW(data.data(), L"\\", reinterpret_cast<void**>(&info), &len) && info) {
            r.version[0] = HIWORD(info->dwFileVersionMS);
            r.version[1] = LOWORD(info->dwFileVersionMS);
            r.version[2] = HIWORD(info->dwFileVersionLS);
            r.version[3] = LOWORD(info->dwFileVersionLS);
            r.readOk = true;
        }
    }
    r.matches = r.readOk && r.version[0] == kExpected[0] && r.version[1] == kExpected[1] &&
                r.version[2] == kExpected[2] && r.version[3] == kExpected[3];

    // Escape hatch for testers on a patched build: create "<Mod>.ignoreversion" (ME3LECoop.ignoreversion...) next to the exe.
    std::wstring flag = exe.substr(0, exe.find_last_of(L"\\/")) + L"\\" ME_COOP_MOD_NAME_W L".ignoreversion";
    r.overridden = GetFileAttributesW(flag.c_str()) != INVALID_FILE_ATTRIBUTES;
    return r;
}

std::string GameVersionResult::ToString() const {
    if (!readOk) return "unknown";
    return std::to_string(version[0]) + "." + std::to_string(version[1]) + "." + std::to_string(version[2]) + "." +
           std::to_string(version[3]);
}

} // namespace ME3Coop
