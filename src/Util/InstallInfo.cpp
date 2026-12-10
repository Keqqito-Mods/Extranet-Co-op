#include "InstallInfo.hpp"

#include <windows.h>

#include <fstream>
#include <mutex>

#include "Core/Log.hpp"
#include "Validation.hpp"

namespace ME3Coop {

namespace {
std::string Narrow(const std::wstring& w) {
    if (w.empty()) return {};
    const int n = WideCharToMultiByte(CP_UTF8, 0, w.data(), static_cast<int>(w.size()), nullptr, 0, nullptr, nullptr);
    std::string s(static_cast<size_t>(n), '\0');
    WideCharToMultiByte(CP_UTF8, 0, w.data(), static_cast<int>(w.size()), s.data(), n, nullptr, nullptr);
    return s;
}

uint32_t FileCrc(const std::wstring& path) {
    std::ifstream f(path.c_str(), std::ios::binary);
    if (!f) return 0;
    std::vector<uint8_t> bytes((std::istreambuf_iterator<char>(f)), std::istreambuf_iterator<char>());
    if (bytes.empty() || bytes.size() > (16u << 20)) return 0;
    return Crc32(bytes.data(), bytes.size());
}
} // namespace

const std::vector<DlcInfo>& InstalledDlc() {
    static std::vector<DlcInfo> list;
    static std::once_flag once;
    std::call_once(once, [] {
        // <ME3>\Binaries\Win64\MassEffect3.exe -> <ME3>\BioGame\DLC (same layout in ME1 and ME2)
        wchar_t exe[MAX_PATH] = {0};
        GetModuleFileNameW(nullptr, exe, MAX_PATH);
        std::wstring dir(exe);
        for (int up = 0; up < 3; ++up) {
            const size_t s = dir.find_last_of(L"\\/");
            if (s == std::wstring::npos) break;
            dir.resize(s);
        }
        const std::wstring dlcRoot = dir + L"\\BioGame\\DLC";
        WIN32_FIND_DATAW fd;
        HANDLE h = FindFirstFileW((dlcRoot + L"\\*").c_str(), &fd);
        if (h != INVALID_HANDLE_VALUE) {
            do {
                if (!(fd.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) || fd.cFileName[0] == L'.') continue;
                const std::wstring folder = dlcRoot + L"\\" + fd.cFileName;
                const bool mounted = GetFileAttributesW((folder + L"\\CookedPCConsole\\Mount.dlc").c_str()) != INVALID_FILE_ATTRIBUTES
#if ME_GAME == 1
                    // v0.16.0: LE1 mods load through AutoLoad.ini (unverified: no LE1 mod on Runt yet)
                    || GetFileAttributesW((folder + L"\\AutoLoad.ini").c_str()) != INVALID_FILE_ATTRIBUTES
#endif
                    ;
                if (!mounted) continue;
                DlcInfo d;
                d.name = Narrow(fd.cFileName);
                if (!IsOfficialDlc(d.name)) d.tocCrc = FileCrc(folder + L"\\PCConsoleTOC.bin");
                list.push_back(d);
            } while (FindNextFileW(h, &fd));
            FindClose(h);
        }
        std::sort(list.begin(), list.end(), [](const DlcInfo& a, const DlcInfo& b) { return a.name < b.name; });
        int mods = 0;
        std::string modNames;
        for (const DlcInfo& d : list) if (!IsOfficialDlc(d.name)) { ++mods; modNames += " " + d.name; }
        Log("InstallInfo: " + std::to_string(list.size()) + " DLC folders (" + std::to_string(mods) + " mods" +
            (mods ? ":" + modNames : "") + ") in " + Narrow(dlcRoot));
    });
    return list;
}

} // namespace ME3Coop
