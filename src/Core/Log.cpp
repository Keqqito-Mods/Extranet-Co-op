#include "Log.hpp"
#include "Core/GameInfo.hpp"

#include <Windows.h>
#include <ShlObj.h>
#include <atomic>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <cwchar>
#include <cwctype>
#include <deque>
#include <mutex>
#include <vector>

namespace ME3Coop {

namespace {
std::mutex g_logMutex;
FILE* g_logFile = nullptr;
std::deque<std::string> g_recent;
std::atomic<bool> g_debug{false};
std::atomic<LogTapFn> g_tap{nullptr};   // ME2 v0.21.28 (automation item 3)
thread_local char t_tag = '?';

std::once_flag g_slotOnce;
int g_coopSlot = 1;
HANDLE g_slotMutex = nullptr;
std::once_flag g_saveSeedOnce;

int ParseCoopSlotCli(const wchar_t* cmdLine) {
    if (!cmdLine) return 0;
    std::wstring lower(cmdLine);
    for (wchar_t& c : lower) c = static_cast<wchar_t>(towlower(c));

    const wchar_t* key = L"-coopslot";
    size_t pos = lower.find(key);
    while (pos != std::wstring::npos) {
        size_t after = pos + wcslen(key);
        while (after < lower.size() && (lower[after] == L' ' || lower[after] == L'\t' || lower[after] == L'=')) {
            ++after;
        }
        if (after < lower.size() && iswdigit(lower[after])) {
            int val = _wtoi(lower.c_str() + after);
            if (val >= 1 && val <= 16) return val;
        }
        pos = lower.find(key, after);
    }
    return 0;
}

void ResolveCoopSlotOnce() {
    wchar_t envSlot[32] = {0};
    if (GetEnvironmentVariableW(L"MELE_COOP_SLOT", envSlot, 32) > 0) {
        int s = _wtoi(envSlot);
        if (s >= 1 && s <= 16) {
            g_coopSlot = s;
            return;
        }
    }

    wchar_t exePath[MAX_PATH] = {0};
    GetModuleFileNameW(nullptr, exePath, MAX_PATH);
    std::wstring ws(exePath);
    size_t pos = ws.find_last_of(L"\\/");
    std::wstring exeName = (pos != std::wstring::npos) ? ws.substr(pos + 1) : L"MassEffect3.exe";

    int cliSlot = ParseCoopSlotCli(GetCommandLineW());
    if (cliSlot >= 1) {
        g_coopSlot = cliSlot;
        wchar_t mutexName[256] = {0};
        swprintf(mutexName, 256, L"Local\\MELECoop_Slot_%ls_%d", exeName.c_str(), g_coopSlot);
        g_slotMutex = CreateMutexW(nullptr, FALSE, mutexName);
        SetLastError(0);
    } else {
        for (int s = 1; s <= 8; ++s) {
            wchar_t mutexName[256] = {0};
            swprintf(mutexName, 256, L"Local\\MELECoop_Slot_%ls_%d", exeName.c_str(), s);
            HANDLE h = CreateMutexW(nullptr, FALSE, mutexName);
            DWORD err = GetLastError();
            if (h && err != ERROR_ALREADY_EXISTS) {
                g_coopSlot = s;
                g_slotMutex = h;
                SetLastError(0);
                break;
            }
            if (h) CloseHandle(h);
        }
    }

    wchar_t valBuf[16] = {0};
    swprintf(valBuf, 16, L"%d", g_coopSlot);
    SetEnvironmentVariableW(L"MELE_COOP_SLOT", valBuf);
}

void OpenLogFile() {
    wchar_t exePath[MAX_PATH] = {0};
    GetModuleFileNameW(nullptr, exePath, MAX_PATH);
    std::wstring ws(exePath);
    size_t pos = ws.find_last_of(L"\\/");
    if (pos == std::wstring::npos) return;
    std::wstring dir = ws.substr(0, pos) + L"\\Logs";
    CreateDirectoryW(dir.c_str(), nullptr);
    const std::wstring prefix = SlotFilePrefixW();
    std::wstring path = dir + L"\\" + prefix + L".log";
    // Rotate a log that has grown past 5 MB (e.g. the 138 MB of v0.3.3 spam) so the current
    // session's log stays small enough to read and copy.
    WIN32_FILE_ATTRIBUTE_DATA fad{};
    if (GetFileAttributesExW(path.c_str(), GetFileExInfoStandard, &fad) &&
        (fad.nFileSizeHigh != 0 || fad.nFileSizeLow > 5u * 1024u * 1024u)) {
        std::wstring prev = dir + L"\\" + prefix + L".prev.log";
        MoveFileExW(path.c_str(), prev.c_str(), MOVEFILE_REPLACE_EXISTING);
    }
    g_logFile = _wfopen(path.c_str(), L"a");
}
} // namespace

int GetCoopSlot() {
    std::call_once(g_slotOnce, ResolveCoopSlotOnce);
    return g_coopSlot;
}

std::wstring SlotFilePrefixW() {
    const int slot = GetCoopSlot();
    if (slot <= 1) return ME_COOP_MOD_NAME_W;
    return std::wstring(ME_COOP_MOD_NAME_W) + L".slot" + std::to_wstring(slot);
}

std::string SlotFilePrefix() {
    const int slot = GetCoopSlot();
    if (slot <= 1) return ME_COOP_MOD_NAME;
    return std::string(ME_COOP_MOD_NAME) + ".slot" + std::to_string(slot);
}

std::wstring SaveGameDirectoryW() {
    wchar_t doc[MAX_PATH] = {0};
    if (FAILED(SHGetFolderPathW(nullptr, CSIDL_PERSONAL, nullptr, SHGFP_TYPE_CURRENT, doc))) {
        return {};
    }
    const int slot = GetCoopSlot();
    std::wstring baseRoot = std::wstring(doc) + L"\\BioWare\\Mass Effect Legendary Edition\\Save";
    std::wstring activeRoot = baseRoot;
    if (slot >= 2) {
        activeRoot += L"_Slot" + std::to_wstring(slot);
    }

#if ME_GAME == 1
    const wchar_t* gameSub = L"\\ME1";
#elif ME_GAME == 2
    const wchar_t* gameSub = L"\\ME2";
#else
    const wchar_t* gameSub = L"\\ME3";
#endif

    std::wstring activeGameDir = activeRoot + gameSub;
    if (slot >= 2) {
        std::call_once(g_saveSeedOnce, [&]() {
            CreateDirectoryW(activeRoot.c_str(), nullptr);
            CreateDirectoryW(activeGameDir.c_str(), nullptr);
            std::wstring srcGameDir = baseRoot + gameSub;
            const wchar_t* profiles[] = { L"\\Local_Profile.sav", L"\\Profile.MassEffectProfile" };
            for (const wchar_t* pf : profiles) {
                std::wstring src = srcGameDir + pf;
                std::wstring dst = activeGameDir + pf;
                if (GetFileAttributesW(src.c_str()) != INVALID_FILE_ATTRIBUTES) {
                    CopyFileW(src.c_str(), dst.c_str(), TRUE);
                }
            }
        });
    }
    return activeGameDir;
}

std::wstring LogDirectory() {
    wchar_t exePath[MAX_PATH] = {0};
    GetModuleFileNameW(nullptr, exePath, MAX_PATH);
    std::wstring ws(exePath);
    const size_t pos = ws.find_last_of(L"\\/");
    return pos == std::wstring::npos ? std::wstring() : ws.substr(0, pos) + L"\\Logs";
}

void SetThreadTag(char tag) { t_tag = tag; }
void SetThreadTagIfUnset(char tag) { if (t_tag == '?') t_tag = tag; }
void SetDebugLogging(bool enabled) { g_debug.store(enabled); }
bool IsDebugLogging() { return g_debug.load(); }

void Log(const std::string& msg) {
    SYSTEMTIME st;
    GetLocalTime(&st);
    char prefix[64];
    snprintf(prefix, sizeof(prefix), "%04u-%02u-%02u %02u:%02u:%02u.%03u [%c] ",
             st.wYear, st.wMonth, st.wDay, st.wHour, st.wMinute, st.wSecond, st.wMilliseconds, t_tag);
    std::string line = std::string(prefix) + msg;

    {
        std::lock_guard<std::mutex> lk(g_logMutex);
        if (!g_logFile) OpenLogFile();
        if (g_logFile) {
            fputs(line.c_str(), g_logFile);
            fputc('\n', g_logFile);
            fflush(g_logFile);
        }
        g_recent.push_back(line);
        while (g_recent.size() > 200) g_recent.pop_front();
    }
    if (LogTapFn tap = g_tap.load(std::memory_order_acquire)) tap(msg);   // ME2 v0.21.28: outside the lock (the tap may log)
}

void SetLogTap(LogTapFn fn) { g_tap.store(fn, std::memory_order_release); }

// ME2 v0.21.28 (automation item 5)
namespace {
std::mutex s_expectMutex;
struct ExpectRow { std::string id; unsigned fails = 0, passes = 0; };
std::vector<ExpectRow> s_expectRows;   // few rows: a list is enough
ExpectRow& ExpectRowOf(const std::string& id) {   // s_expectMutex held
    for (ExpectRow& r : s_expectRows) if (r.id == id) return r;
    s_expectRows.push_back(ExpectRow{ id, 0u, 0u });
    return s_expectRows.back();
}
const char* BaseName(const char* file) {
    const char* base = file ? file : "?";
    for (const char* s = base; *s; ++s) if (*s == '/' || *s == '\\') base = s + 1;
    return base;
}
} // namespace

// ME2 v0.21.46 (me2-qa): the first pass of a row in this run is logged, later ones only counted
void ExpectPass(const char* row, const char* cond, const char* file, int line) {
    const std::string id = row ? row : "?";
    unsigned n = 0;
    {
        std::lock_guard<std::mutex> lk(s_expectMutex);
        n = ++ExpectRowOf(id).passes;
    }
    if (n == 1) Log("EXPECT PASS " + id + " (" + (cond ? cond : "?") + ") at " + BaseName(file) + ":" + std::to_string(line));
}

void ExpectFail(const char* row, const char* cond, const char* file, int line, const std::string& detail) {
    const std::string id = row ? row : "?";
    unsigned n = 0;
    {
        std::lock_guard<std::mutex> lk(s_expectMutex);
        n = ++ExpectRowOf(id).fails;
    }
    if (n > 3 && n % 100 != 0) return;
    const char* base = BaseName(file);
    std::string msg = "EXPECT FAIL " + id + " (" + (cond ? cond : "?") + ") at " + base + ":" + std::to_string(line);
    if (!detail.empty()) msg += ": " + detail;
    if (n > 3) msg += " (" + std::to_string(n) + " times)";
    Log(msg);
}

void LogDebug(const std::string& msg) {
    if (g_debug.load()) Log("[debug] " + msg);
}

std::vector<std::string> GetRecentLogLines(size_t maxLines) {
    std::lock_guard<std::mutex> lk(g_logMutex);
    std::vector<std::string> out;
    size_t start = g_recent.size() > maxLines ? g_recent.size() - maxLines : 0;
    for (size_t i = start; i < g_recent.size(); ++i) out.push_back(g_recent[i]);
    return out;
}

} // namespace ME3Coop
