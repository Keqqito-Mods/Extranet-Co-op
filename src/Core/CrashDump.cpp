#include "CrashDump.hpp"
#include "Core/GameInfo.hpp"

#include <windows.h>
#include <dbghelp.h>
#include <psapi.h>
#include <algorithm>

#include <atomic>
#include <cstdio>
#include <cwchar>
#include <thread>

#include "Config.hpp"
#include "Log.hpp"

namespace ME3Coop {
namespace CrashDump {

namespace {

using MiniDumpWriteDumpFn = BOOL(WINAPI*)(HANDLE, DWORD, HANDLE, MINIDUMP_TYPE, PMINIDUMP_EXCEPTION_INFORMATION,
                                          PMINIDUMP_USER_STREAM_INFORMATION, PMINIDUMP_CALLBACK_INFORMATION);
MiniDumpWriteDumpFn g_writeDump = nullptr;
LPTOP_LEVEL_EXCEPTION_FILTER g_previous = nullptr;
std::atomic<int> g_entered{0};
wchar_t g_dir[MAX_PATH] = {0};          // resolved at install: nothing is allocated during a crash
wchar_t g_prefix[64] = ME_COOP_MOD_NAME_W;

// Module file name (no path) containing addr, into a caller buffer: no allocation (crash path).
// ME1 v0.21.155: no CRT calls here (me1-qa 001961: the header-first .crash.txt from a quit was still empty; the CRT's
// formatting, torn down at exit, is the one call left between CreateFileW and WriteFile).
void ModuleOf(const void* addr, uintptr_t* offset, char* out, size_t outLen) {
    if (!out || outLen < 2) return;
    out[0] = '?';
    out[1] = 0;
    HMODULE mod = nullptr;
    if (!addr || !GetModuleHandleExW(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS | GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT,
                                     static_cast<LPCWSTR>(addr), &mod) || !mod)
        return;
    if (offset) *offset = reinterpret_cast<uintptr_t>(addr) - reinterpret_cast<uintptr_t>(mod);
    char name[MAX_PATH] = {0};
    GetModuleFileNameA(mod, name, MAX_PATH);
    const char* base = name;
    for (const char* c = name; *c; ++c)
        if (*c == '\\' || *c == '/') base = c + 1;
    size_t i = 0;
    for (; base[i] && i + 1 < outLen; ++i) out[i] = base[i];
    out[i] = 0;
}

// ME1 v0.21.155: the crash header's text, built without the CRT (see ModuleOf).
struct RawText {
    char* buf;
    size_t cap;
    size_t len = 0;
    void Put(const char* s) { for (; s && *s && len + 1 < cap; ++s) buf[len++] = *s; buf[len] = 0; }
    void Hex(unsigned long long v, int minDigits) {
        char t[17];
        int k = 0;
        do { t[k++] = "0123456789ABCDEF"[v & 0xF]; v >>= 4; } while ((v || k < minDigits) && k < 16);
        Put("0x");
        while (k > 0 && len + 1 < cap) buf[len++] = t[--k];
        buf[len] = 0;
    }
    void Dec(unsigned long long v) {
        char t[21];
        int k = 0;
        do { t[k++] = static_cast<char>('0' + v % 10); v /= 10; } while (v && k < 20);
        while (k > 0 && len + 1 < cap) buf[len++] = t[--k];
        buf[len] = 0;
    }
};

// ME1 v0.21.157 (me1-qa 002019, E2253-2 again on v0.21.155+: a client quit left an empty .crash.txt stamped the second the filter
// ran, the process gone ~2 s later; CreateFileW is the only call between the file's creation and the header's WriteFile, so the
// crashing thread never got past it): the report file is opened at Install, delete-on-close, as <prefix>.crash.pending. The
// crash path clears the delete, writes the header, then renames it to the timestamped name: no file is created while crashing.
// Not *.crash.txt while pending: the watcher's collect copies those while the games run, and a delete-pending file can't be opened.
// A pending file left by a crash that went no further is renamed at the next start (Install logs it). The filter's buffers are
// static (it runs once: g_entered), so a stack overflow's last few KB aren't spent on them.
HANDLE g_crashTxt = INVALID_HANDLE_VALUE;
wchar_t g_pendingPath[MAX_PATH] = {0};
wchar_t g_stem[MAX_PATH];
wchar_t g_path[MAX_PATH];
char g_mod[MAX_PATH];
char g_head[1024];
alignas(8) unsigned char g_renameBuf[sizeof(FILE_RENAME_INFO) + MAX_PATH * sizeof(wchar_t)];

void (*g_reportExtra)(std::FILE*) = nullptr;   // v0.20.52
std::atomic<bool> g_fullCrash{false};        // v0.21.179: SetFullCrashDump

bool RoomForFullDump() {
    ULARGE_INTEGER freeBytes{};
    return GetDiskFreeSpaceExW(g_dir, &freeBytes, nullptr, nullptr) && freeBytes.QuadPart >= 16ull * 1024 * 1024 * 1024;
}
extern std::atomic<bool> g_exiting;          // defined below (v0.18.71)
void WriteCrashStack(std::FILE* t, const CONTEXT* c);   // defined below (v0.18.72)

LONG WINAPI Filter(EXCEPTION_POINTERS* ep) {
    // v0.18.33: KeepInFront chains us to a filter that may chain back to us; the second entry goes no further
    if (g_entered.fetch_add(1) != 0) return EXCEPTION_CONTINUE_SEARCH;
    if (g_dir[0]) {
        SYSTEMTIME st;
        GetLocalTime(&st);
        wchar_t* const stem = g_stem;
        swprintf(stem, MAX_PATH, L"%ls\\%ls_%04u%02u%02u_%02u%02u%02u", g_dir, g_prefix, st.wYear, st.wMonth, st.wDay,
                 st.wHour, st.wMinute, st.wSecond);
        wchar_t* const path = g_path;
        // v0.18.71 (QA 000781: every quit left an empty .dmp and no .crash.txt): an exception while the game quits ended the
        // process inside MiniDumpWriteDump, before the text was written. While quitting, write only the text.
        const bool quitting = g_exiting.load();
        if (g_writeDump && !quitting) {
            swprintf(path, MAX_PATH, L"%ls.dmp", stem);
            HANDLE f = CreateFileW(path, GENERIC_WRITE, 0, nullptr, CREATE_ALWAYS, FILE_ATTRIBUTE_NORMAL, nullptr);
            if (f != INVALID_HANDLE_VALUE) {
                MINIDUMP_EXCEPTION_INFORMATION mei{ GetCurrentThreadId(), ep, FALSE };
                g_writeDump(GetCurrentProcess(), GetCurrentProcessId(), f, MiniDumpNormal, ep ? &mei : nullptr, nullptr, nullptr);
                LARGE_INTEGER size{};
                const bool empty = !GetFileSizeEx(f, &size) || size.QuadPart == 0;
                CloseHandle(f);
                if (empty) DeleteFileW(path);   // v0.18.21 (S12.5): a quit left an empty .dmp (the dump couldn't be written then)
            }
        }
        // Plain text next to it (no locks: the logger's mutex may be held by the crashing thread).
        // ME1 v0.21.153 (me1-qa 001936: two 0-byte .crash.txt files from an exception during the client's quit: _wfopen made the file,
        // then the CRT, being torn down, wrote nothing): the header lines go out first through CreateFileW/WriteFile from a stack
        // buffer; the stack and the extra lines are appended through the CRT afterwards, as before.
        swprintf(path, MAX_PATH, L"%ls.crash.txt", stem);
        const DWORD code = ep && ep->ExceptionRecord ? ep->ExceptionRecord->ExceptionCode : 0;
        void* addr = ep && ep->ExceptionRecord ? ep->ExceptionRecord->ExceptionAddress : nullptr;
        uintptr_t off = 0;
        char* const mod = g_mod;
        ModuleOf(addr, &off, mod, MAX_PATH);
        // v0.21.155 (me1-qa 001961: still 0 bytes from a quit on v0.21.154): the header is built without the CRT (RawText).
        char* const head = g_head;
        RawText h{head, sizeof(g_head)};
        h.Put(ME_COOP_MOD_NAME " crash report\nexception ");
        h.Hex(code, 8);
        h.Put(" at ");
        h.Put(mod);
        h.Put("+");
        h.Hex(off, 1);
        h.Put(" (thread ");
        h.Dec(GetCurrentThreadId());
        h.Put(")\n");
        if (code == EXCEPTION_ACCESS_VIOLATION && ep->ExceptionRecord->NumberParameters >= 2) {
            h.Put(ep->ExceptionRecord->ExceptionInformation[0] ? "access violation writing " : "access violation reading ");
            h.Hex(ep->ExceptionRecord->ExceptionInformation[1], 1);
            h.Put("\n");
        }
        h.Put("dump: ");
        h.Put(quitting ? "none (the game was quitting)\n" : g_writeDump ? "written next to this file (.dmp)\n" : "dbghelp unavailable\n");
        if (g_crashTxt != INVALID_HANDLE_VALUE) {   // v0.21.157: the file opened at Install
            HANDLE hf = g_crashTxt;
            g_crashTxt = INVALID_HANDLE_VALUE;
            FILE_DISPOSITION_INFO keep{ FALSE };
            SetFileInformationByHandle(hf, FileDispositionInfo, &keep, sizeof(keep));
            DWORD wrote = 0;
            WriteFile(hf, head, static_cast<DWORD>(h.len), &wrote, nullptr);
            // to the timestamped name; if that fails the stack below goes into the pending file (renamed at the next start)
            auto* ri = reinterpret_cast<FILE_RENAME_INFO*>(g_renameBuf);
            size_t n = 0;
            while (path[n] && n + 1 < MAX_PATH) { ri->FileName[n] = path[n]; ++n; }
            ri->FileName[n] = 0;
            ri->ReplaceIfExists = FALSE;
            ri->RootDirectory = nullptr;
            ri->FileNameLength = static_cast<DWORD>(n * sizeof(wchar_t));
            const bool renamed = SetFileInformationByHandle(hf, FileRenameInfo, ri, sizeof(g_renameBuf)) != FALSE;
            CloseHandle(hf);
            if (!renamed) { n = 0; while (g_pendingPath[n] && n + 1 < MAX_PATH) { path[n] = g_pendingPath[n]; ++n; } path[n] = 0; }
        } else if (HANDLE hf = CreateFileW(path, GENERIC_WRITE, FILE_SHARE_READ, nullptr, CREATE_ALWAYS, FILE_ATTRIBUTE_NORMAL, nullptr); hf != INVALID_HANDLE_VALUE) {
            DWORD wrote = 0;
            WriteFile(hf, head, static_cast<DWORD>(h.len), &wrote, nullptr);
            CloseHandle(hf);
        }
        if (FILE* t = _wfopen(path, L"a")) {
            if (ep && ep->ContextRecord) WriteCrashStack(t, ep->ContextRecord);   // v0.18.72 (000786: a quit crash in ntdll, no stack)
            fflush(t);
            if (g_reportExtra) g_reportExtra(t);   // v0.20.52: last, so the lines above are written whatever it does
            fclose(t);
        }
        // v0.21.179: last, so everything above is on disk whatever happens here. The .full.crash.txt says it is complete.
        if (g_fullCrash.load() && g_writeDump && !quitting && RoomForFullDump()) {
            swprintf(path, MAX_PATH, L"%ls.full.dmp", stem);
            HANDLE f = CreateFileW(path, GENERIC_WRITE, 0, nullptr, CREATE_ALWAYS, FILE_ATTRIBUTE_NORMAL, nullptr);
            if (f != INVALID_HANDLE_VALUE) {
                MINIDUMP_EXCEPTION_INFORMATION mei{ GetCurrentThreadId(), ep, FALSE };
                const ULONGLONG t0 = GetTickCount64();
                const bool ok = g_writeDump(GetCurrentProcess(), GetCurrentProcessId(), f,
                                            static_cast<MINIDUMP_TYPE>(MiniDumpWithFullMemory | MiniDumpWithHandleData | MiniDumpWithThreadInfo | MiniDumpWithUnloadedModules),
                                            ep ? &mei : nullptr, nullptr, nullptr) != FALSE;
                const DWORD err = ok ? 0 : GetLastError();
                CloseHandle(f);
                RawText m{head, sizeof(g_head)};
                m.Put(ok ? "full-memory dump written, ms: " : "full-memory dump FAILED, error and ms: ");
                if (!ok) { m.Hex(err, 1); m.Put(", "); }
                m.Dec(GetTickCount64() - t0);
                m.Put("\n");
                swprintf(path, MAX_PATH, L"%ls.full.crash.txt", stem);
                HANDLE d = CreateFileW(path, GENERIC_WRITE, FILE_SHARE_READ, nullptr, CREATE_ALWAYS, FILE_ATTRIBUTE_NORMAL, nullptr);
                if (d != INVALID_HANDLE_VALUE) {
                    DWORD wrote = 0;
                    WriteFile(d, head, static_cast<DWORD>(m.len), &wrote, nullptr);
                    CloseHandle(d);
                }
            }
        }
    }
    // v0.21.263 (the coordinator, 17 Dec: every ME1 relay quit since 21:37 left a WER crash in "wrap_oal.dll_unloaded+0x50ae0", the
    // filter KeepInFront chained to): at exit the OpenAL wrapper had unloaded, so the chain itself faulted and hid the real exception
    // (ours: ntdll+0x1a12d). A previous filter whose module is gone is never called.
    if (g_previous) {
        HMODULE m = nullptr;
        if (!GetModuleHandleExW(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS | GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT,
                                reinterpret_cast<LPCWSTR>(g_previous), &m) || !m)
            return EXCEPTION_CONTINUE_SEARCH;
        return g_previous(ep);
    }
    return EXCEPTION_CONTINUE_SEARCH;
}

// ---- v0.18.6 (T1.3): heap-free stall stacks ---------------------------------------------------------------------
struct NotedThread { char tag[8]; DWORD tid; };
NotedThread g_threads[8] = {};
std::atomic<int> g_threadCount{0};
std::atomic<bool> g_exiting{false};         // v0.18.6: the game is quitting (its exit takes 10+ s without ticks)
struct ModInfo { uintptr_t base; uintptr_t size; char name[40]; };
ModInfo g_mods[256] = {};
int g_modCount = 0;                          // watchdog thread only
HANDLE g_stallTxt = INVALID_HANDLE_VALUE;    // opened when the watch starts (opening a file later may need the heap)
std::atomic<bool> g_stallWritten{false};     // v0.18.21 (S12.5): an unused .stall.txt is deleted when the game quits
char g_stallBuf[16384];                      // watchdog thread only

void RefreshModules() {                      // while the game is healthy (this allocates nothing we keep)
    HMODULE mods[256];
    DWORD needed = 0;
    if (!K32EnumProcessModules(GetCurrentProcess(), mods, sizeof(mods), &needed)) return;
    const int n = static_cast<int>(std::min<DWORD>(needed / sizeof(HMODULE), 256));
    int k = 0;
    for (int i = 0; i < n; ++i) {
        MODULEINFO mi{};
        if (!K32GetModuleInformation(GetCurrentProcess(), mods[i], &mi, sizeof(mi))) continue;
        g_mods[k].base = reinterpret_cast<uintptr_t>(mi.lpBaseOfDll);
        g_mods[k].size = mi.SizeOfImage;
        if (!K32GetModuleBaseNameA(GetCurrentProcess(), mods[i], g_mods[k].name, sizeof(g_mods[k].name))) snprintf(g_mods[k].name, sizeof(g_mods[k].name), "?");
        ++k;
    }
    g_modCount = k;
}

int Sym(uintptr_t a, char* out, size_t len) {
    for (int i = 0; i < g_modCount; ++i)
        if (a >= g_mods[i].base && a < g_mods[i].base + g_mods[i].size) return snprintf(out, len, "%s+0x%llx", g_mods[i].name, static_cast<unsigned long long>(a - g_mods[i].base));
    return snprintf(out, len, "0x%llx", static_cast<unsigned long long>(a));
}

// Heap-free stack walk from a context (the stall watchdog's, v0.18.6; the crash filter's, v0.18.72).
int UnwindFrames(CONTEXT ctx, uintptr_t* frames, int max) {
    int nf = 0;
    for (; nf < max && ctx.Rip; ++nf) {
        frames[nf] = ctx.Rip;
        DWORD64 imageBase = 0;
        PRUNTIME_FUNCTION fn = RtlLookupFunctionEntry(ctx.Rip, &imageBase, nullptr);
        if (!fn) {                                       // a leaf: the return address is on top of the stack
            if (IsBadReadPtr(reinterpret_cast<void*>(ctx.Rsp), 8)) break;
            ctx.Rip = *reinterpret_cast<DWORD64*>(ctx.Rsp);
            ctx.Rsp += 8;
            continue;
        }
        void* handlerData = nullptr;
        DWORD64 establisher = 0;
        RtlVirtualUnwind(UNW_FLAG_NHANDLER, imageBase, ctx.Rip, fn, &ctx, &handlerData, &establisher, nullptr);
    }
    return nf;
}

// v0.18.72 (QA 000786: the host's quit crash, ntdll+0x1a12d writing 0x24, came with no stack): the faulting thread's own tag
// when it is one of ours, and its frames as module+offset (GetModuleHandleEx, no heap; works without the watchdog's module list).
void WriteCrashStack(std::FILE* t, const CONTEXT* c) {
    const DWORD tid = GetCurrentThreadId();
    const char* tag = "not one of ours";
    const int count = g_threadCount.load();
    for (int i = 0; i < count && i < 8; ++i) if (g_threads[i].tid == tid) tag = g_threads[i].tag;
    fprintf(t, "thread: %s%s\n", tag, g_exiting.load() ? " (the game was quitting)" : "");
    uintptr_t frames[24];
    const int nf = UnwindFrames(*c, frames, 24);
    for (int i = 0; i < nf; ++i) {
        uintptr_t off = 0;
        char mod[MAX_PATH];
        ModuleOf(reinterpret_cast<void*>(frames[i]), &off, mod, sizeof(mod));
        if (mod[0] == '?' && !mod[1]) fprintf(t, "  #%02d 0x%llx\n", i, static_cast<unsigned long long>(frames[i]));
        else fprintf(t, "  #%02d %s+0x%llx\n", i, mod, static_cast<unsigned long long>(off));
    }
}

void WriteStallStacks(double since) {
    if (g_stallTxt == INVALID_HANDLE_VALUE) return;
    size_t at = 0;
    auto put = [&](int n) { if (n > 0) at = std::min(sizeof(g_stallBuf) - 1, at + static_cast<size_t>(n)); };
    SYSTEMTIME st;
    GetLocalTime(&st);
    put(snprintf(g_stallBuf + at, sizeof(g_stallBuf) - at, ME_COOP_MOD_NAME " stall at %02u:%02u:%02u: the game thread hasn't ticked for %.0f s\r\n",
                 st.wHour, st.wMinute, st.wSecond, since / 1000.0));
    const int count = g_threadCount.load();
    for (int t = 0; t < count && t < 8; ++t) {
        HANDLE th = OpenThread(THREAD_SUSPEND_RESUME | THREAD_GET_CONTEXT | THREAD_QUERY_INFORMATION, FALSE, g_threads[t].tid);
        put(snprintf(g_stallBuf + at, sizeof(g_stallBuf) - at, "thread %s (tid %lu):\r\n", g_threads[t].tag, static_cast<unsigned long>(g_threads[t].tid)));
        if (!th) { put(snprintf(g_stallBuf + at, sizeof(g_stallBuf) - at, "  (gone)\r\n")); continue; }
        uintptr_t frames[32];
        int nf = 0;
        if (SuspendThread(th) != static_cast<DWORD>(-1)) {
            CONTEXT ctx{};
            ctx.ContextFlags = CONTEXT_FULL;
            if (GetThreadContext(th, &ctx)) nf = UnwindFrames(ctx, frames, 32);
            ResumeThread(th);
        }
        CloseHandle(th);
        for (int i = 0; i < nf; ++i) {
            char sym[96];
            Sym(frames[i], sym, sizeof(sym));
            put(snprintf(g_stallBuf + at, sizeof(g_stallBuf) - at, "  #%02d %s\r\n", i, sym));
        }
    }
    // ME1 v0.21.9 (ME1 QA, the END80 stall 14 Nov: the .stall.txt named no script function): the report extra (ME1's ProcessEvent
    // calls in progress and the last 32 entered) as the crash text has it, through a temporary file; only ME1 sets one
    if (g_reportExtra) {
        if (std::FILE* tf = std::tmpfile()) {
            g_reportExtra(tf);
            std::fflush(tf);
            std::rewind(tf);
            const size_t room = sizeof(g_stallBuf) - 1 - at;
            const size_t got = std::fread(g_stallBuf + at, 1, room, tf);
            at += got;
            std::fclose(tf);
        }
    }
    LARGE_INTEGER zero{};
    SetFilePointerEx(g_stallTxt, zero, nullptr, FILE_BEGIN);
    DWORD wrote = 0;
    WriteFile(g_stallTxt, g_stallBuf, static_cast<DWORD>(at), &wrote, nullptr);
    g_stallWritten = true;
    SetEndOfFile(g_stallTxt);
    FlushFileBuffers(g_stallTxt);
}

void WriteFullStallDump(double since) {
    if (!RoomForFullDump()) {
        Log("CrashDump: the stall goes on; no full-memory dump (less than 16 GB free on the log folder's disk)");
        return;
    }
    SYSTEMTIME st;
    GetLocalTime(&st);
    wchar_t path[MAX_PATH];
    swprintf(path, MAX_PATH, L"%ls\\%ls_%04u%02u%02u_%02u%02u%02u.stall.full.dmp", g_dir, g_prefix, st.wYear, st.wMonth, st.wDay,
             st.wHour, st.wMinute, st.wSecond);
    HANDLE f = CreateFileW(path, GENERIC_WRITE, 0, nullptr, CREATE_ALWAYS, FILE_ATTRIBUTE_NORMAL, nullptr);
    bool ok = false;
    LARGE_INTEGER size{};
    if (f != INVALID_HANDLE_VALUE) {
        ok = g_writeDump(GetCurrentProcess(), GetCurrentProcessId(), f,
                         static_cast<MINIDUMP_TYPE>(MiniDumpWithFullMemory | MiniDumpWithHandleData | MiniDumpWithThreadInfo | MiniDumpWithUnloadedModules),
                         nullptr, nullptr, nullptr) != FALSE;
        GetFileSizeEx(f, &size);
        CloseHandle(f);
    }
    char line[240];
    snprintf(line, sizeof(line), "CrashDump: the stall goes on (%.0f s): full-memory dump %s (%ls, %.1f GB)", since / 1000.0, ok ? "written" : "FAILED",
             wcsrchr(path, L'\\') ? wcsrchr(path, L'\\') + 1 : path, static_cast<double>(size.QuadPart) / 1073741824.0);
    Log(line);
}

// v0.21.157 (E2253-2): a pending report left by the last run's crash gets its own timestamped name (its last write time), then a
// fresh pending file is opened delete-on-close, so a run without a crash leaves nothing.
void OpenPendingReport() {
    swprintf(g_pendingPath, MAX_PATH, L"%ls\\%ls.crash.pending", g_dir, g_prefix);
    WIN32_FILE_ATTRIBUTE_DATA fa{};
    if (GetFileAttributesExW(g_pendingPath, GetFileExInfoStandard, &fa)) {
        FILETIME local{};
        SYSTEMTIME st{};
        FileTimeToLocalFileTime(&fa.ftLastWriteTime, &local);
        FileTimeToSystemTime(&local, &st);
        wchar_t to[MAX_PATH];
        swprintf(to, MAX_PATH, L"%ls\\%ls_%04u%02u%02u_%02u%02u%02u.crash.txt", g_dir, g_prefix, st.wYear, st.wMonth, st.wDay,
                 st.wHour, st.wMinute, st.wSecond);
        const bool moved = MoveFileExW(g_pendingPath, to, 0) != FALSE;
        char line[MAX_PATH + 200];
        snprintf(line, sizeof(line), "CrashDump: the last run's crash report stopped before its rename (%u bytes): %s %ls",
                 static_cast<unsigned>(fa.nFileSizeLow), moved ? "kept as" : "could not be renamed; crash reports are written the old way.",
                 moved ? (wcsrchr(to, L'\\') + 1) : L"");
        Log(line);
        if (!moved) return;
    }
    g_crashTxt = CreateFileW(g_pendingPath, GENERIC_WRITE | DELETE, FILE_SHARE_READ | FILE_SHARE_DELETE, nullptr, CREATE_ALWAYS,
                             FILE_ATTRIBUTE_NORMAL, nullptr);
    if (g_crashTxt == INVALID_HANDLE_VALUE) return;
    FILE_DISPOSITION_INFO del{ TRUE };
    if (!SetFileInformationByHandle(g_crashTxt, FileDispositionInfo, &del, sizeof(del))) {
        CloseHandle(g_crashTxt);
        g_crashTxt = INVALID_HANDLE_VALUE;
        DeleteFileW(g_pendingPath);
    }
}

} // namespace

void Install() {
    const std::wstring dir = LogDirectory();
    if (dir.empty() || dir.size() >= MAX_PATH - 40) { Log("CrashDump: no log folder; crash dumps off"); return; }
    wcsncpy(g_dir, dir.c_str(), MAX_PATH - 1);
    const std::wstring pfx = SlotFilePrefixW();
    wcsncpy(g_prefix, pfx.c_str(), 63);
    if (HMODULE dbg = LoadLibraryW(L"dbghelp.dll"))
        g_writeDump = reinterpret_cast<MiniDumpWriteDumpFn>(reinterpret_cast<void*>(GetProcAddress(dbg, "MiniDumpWriteDump")));
    OpenPendingReport();   // v0.21.157
    g_previous = SetUnhandledExceptionFilter(&Filter);
    char prev[MAX_PATH] = "none";
    if (g_previous) {
        uintptr_t off = 0;
        ModuleOf(reinterpret_cast<const void*>(g_previous), &off, prev, sizeof(prev));
    }
    Log(std::string("CrashDump: crash handler installed (dbghelp ") + (g_writeDump ? "ok" : "MISSING") +
        "; chains to the previous filter: " + prev + ")");
}

// v0.18.33 (WORKLIST_2026-10-28c F1: no co-op dump on Runt from any crash, the game's filter replaces ours during its start;
// one log even found MassEffect3.exe's in place before ours): ours goes back in front and chains to the replacement.
void KeepInFront() {
    if (!g_dir[0] || g_entered.load()) return;
    const LPTOP_LEVEL_EXCEPTION_FILTER cur = SetUnhandledExceptionFilter(&Filter);
    if (cur == &Filter) return;
    if (cur) g_previous = cur;
    static const void* s_logged[4] = {};
    static int s_count = 0;
    for (int i = 0; i < s_count; ++i) if (s_logged[i] == reinterpret_cast<const void*>(cur)) return;
    if (s_count < 4) s_logged[s_count++] = reinterpret_cast<const void*>(cur);
    char mod[MAX_PATH] = "none";
    uintptr_t off = 0;
    if (cur) ModuleOf(reinterpret_cast<const void*>(cur), &off, mod, sizeof(mod));
    char line[MAX_PATH + 120];
    snprintf(line, sizeof(line), "CrashDump: our crash handler had been replaced by %s+0x%llx; ours is back in front (chains to it)", mod,
             static_cast<unsigned long long>(off));
    Log(line);
}

void StartStallWatch(std::function<double()> msSinceTick, std::function<bool()> armed) {
    if (!g_writeDump || !g_dir[0]) return;
    if (g_stallTxt == INVALID_HANDLE_VALUE) {
        wchar_t path[MAX_PATH];
        swprintf(path, MAX_PATH, L"%ls\\%ls.stall.txt", g_dir, g_prefix);
        g_stallTxt = CreateFileW(path, GENERIC_WRITE | DELETE, FILE_SHARE_READ | FILE_SHARE_DELETE, nullptr, OPEN_ALWAYS, FILE_ATTRIBUTE_NORMAL, nullptr);
    }
    std::thread([msSinceTick, armed] {
        int written = 0;
        double lastModsMs = -1e9;
        double clock = 0;
        bool inStall = false;
        bool wasArmed = false;
        bool fullWritten = false;
        bool fullOn = false;       // ME3 v0.21.183 (all games): [Debug] FullHangDump in <Mod>.ini, read while the game still ticks
        double stallDumpAt = 0;
        while (written < 3 || (inStall && !fullWritten)) {
            Sleep(1000);
            clock += 1000.0;
            if (g_exiting.load()) return;                                          // quitting: no stall dumps (000149/000151)
            KeepInFront();                                                          // v0.18.33: once a second
            const double since = msSinceTick();
            if (since < 2000.0) {                                                   // ticking: remember whether in a world
                inStall = false;
                wasArmed = armed();
                if (clock - lastModsMs > 60000.0) {   // v0.18.6 (T1.3)
                    lastModsMs = clock;
                    RefreshModules();
                    const bool on = Config::FullHangDump();
                    if (on != fullOn) Log(std::string("CrashDump: [Debug] FullHangDump is ") + (on ? "on: a hang of about 40 s writes one full-memory dump" : "off"));
                    fullOn = on;
                }
                continue;
            }
            // v0.18.6 (WORKLIST_2026-10-21 T1.3): a stall still there 30 s after its dump gets one full-memory dump per run
            // (the heap too: the objects and locks the threads wait on), when the disk has room for it.
            if (inStall && !fullWritten && since - stallDumpAt >= 30000.0) {
                fullWritten = true;
                if (fullOn) WriteFullStallDump(since);
                else Log("CrashDump: the stall goes on; no full-memory dump ([Debug] FullHangDump=1 in the mod's ini turns it on)");
                continue;
            }
            if (inStall || !wasArmed || since < 10000.0 || written >= 3) continue;
            inStall = true;
            stallDumpAt = since;
            ++written;
            WriteStallStacks(since);   // v0.18.6 (T1.3): first, without the heap (the dump below may hang on it)
            SYSTEMTIME st;
            GetLocalTime(&st);
            wchar_t path[MAX_PATH];
            swprintf(path, MAX_PATH, L"%ls\\%ls_%04u%02u%02u_%02u%02u%02u.stall.dmp", g_dir, g_prefix, st.wYear, st.wMonth, st.wDay,
                     st.wHour, st.wMinute, st.wSecond);
            HANDLE f = CreateFileW(path, GENERIC_WRITE, 0, nullptr, CREATE_ALWAYS, FILE_ATTRIBUTE_NORMAL, nullptr);
            bool ok = false;
            if (f != INVALID_HANDLE_VALUE) {
                ok = g_writeDump(GetCurrentProcess(), GetCurrentProcessId(), f,
                                 static_cast<MINIDUMP_TYPE>(MiniDumpNormal | MiniDumpWithThreadInfo), nullptr, nullptr, nullptr) != FALSE;
                CloseHandle(f);
            }
            char line[200];
            snprintf(line, sizeof(line), "CrashDump: the game thread hasn't ticked for %.0f s in a world: stall dump %s (%ls)", since / 1000.0,
                     ok ? "written" : "FAILED", wcsrchr(path, L'\\') ? wcsrchr(path, L'\\') + 1 : path);
            Log(line);
        }
    }).detach();
}

void SetReportExtra(void (*fn)(std::FILE* f)) { g_reportExtra = fn; }   // v0.20.52

bool SetFullCrashDump(bool on) {   // v0.21.179
    g_fullCrash.store(on && g_writeDump && RoomForFullDump());
    return g_fullCrash.load();
}

void NoteExiting(const char* why) {
    if (g_exiting.exchange(true)) return;
    // v0.18.21 (S12.5: every start left an empty ME3LECoop.stall.txt): nothing was written this run, so the file goes
    LARGE_INTEGER size{};
    if (g_stallTxt != INVALID_HANDLE_VALUE && !g_stallWritten.load() && GetFileSizeEx(g_stallTxt, &size) && size.QuadPart == 0) {
        FILE_DISPOSITION_INFO del{ TRUE };
        SetFileInformationByHandle(g_stallTxt, FileDispositionInfo, &del, sizeof(del));
    }
    Log(std::string("CrashDump: the game is quitting (") + why + "); no stall dumps from here on");
}

void NoteThread(const char* tag) {
    const int i = g_threadCount.load();
    if (i >= 8) return;
    snprintf(g_threads[i].tag, sizeof(g_threads[i].tag), "%s", tag);
    g_threads[i].tid = GetCurrentThreadId();
    g_threadCount.store(i + 1);
}

std::wstring NewestDump() {
    const std::wstring dir = LogDirectory();
    const std::wstring pfx = SlotFilePrefixW();
    WIN32_FIND_DATAW fd;
    HANDLE h = FindFirstFileW((dir + L"\\" + pfx + L"_*.dmp").c_str(), &fd);
    if (h == INVALID_HANDLE_VALUE) return {};
    std::wstring best;
    FILETIME bestTime{ 0, 0 };
    do {
        if (wcsstr(fd.cFileName, L".full.dmp")) continue;   // v0.18.6: full-memory stall dumps stay out of the log bundle (GBs)
        if (CompareFileTime(&fd.ftLastWriteTime, &bestTime) > 0) { bestTime = fd.ftLastWriteTime; best = dir + L"\\" + fd.cFileName; }
    } while (FindNextFileW(h, &fd));
    FindClose(h);
    return best;
}

} // namespace CrashDump
} // namespace ME3Coop
