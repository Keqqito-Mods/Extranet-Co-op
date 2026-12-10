#include "ProbeConsole.hpp"

#include <windows.h>

#include <algorithm>
#include <atomic>
#include <deque>
#include <mutex>
#include <cstdio>
#include <sstream>
#include <string>

#include "Core/GameInfo.hpp"
#include "Core/Log.hpp"
#include "EngineBridge.hpp"
#include "GameLayer.hpp"

namespace ME3Coop {

// ME2 v0.21.28 (automation item 3): the log tap behind `waitfor log`. While a probe queue is active (s_record) it keeps the last 64
// messages with their numbers, so a waitfor also sees the lines of the command just before it; while a waitfor is armed it
// looks for its text. Every thread logs, so all of it is under s_tapMutex; the flags let normal play skip it.
namespace {
std::atomic<bool> s_record{false}, s_armed{false};
std::mutex s_tapMutex;
unsigned long long s_seq = 0;                                       // lines seen while recording
std::deque<std::pair<unsigned long long, std::string>> s_ring;     // the newest 64
std::string s_pattern, s_hitLine;
bool s_hit = false;

void ProbeLogTap(const std::string& msg) {
    if (!s_record.load(std::memory_order_relaxed)) return;
    if (msg.rfind("ProbeConsole: ", 0) == 0 || msg.rfind("WAITFOR ", 0) == 0) return;   // our own lines
    std::lock_guard<std::mutex> lk(s_tapMutex);
    ++s_seq;
    s_ring.emplace_back(s_seq, msg.substr(0, 400));
    while (s_ring.size() > 64) s_ring.pop_front();
    if (s_armed.load(std::memory_order_relaxed) && !s_hit && msg.find(s_pattern) != std::string::npos) {
        s_hit = true;
        s_hitLine = msg.substr(0, 300);
        s_armed.store(false, std::memory_order_relaxed);
    }
}

unsigned long long TapSeq() { std::lock_guard<std::mutex> lk(s_tapMutex); return s_seq; }
} // namespace

// v0.17.1 (Cowork 2026-10-18: a probe file left in Logs while the game was closed ran 26 ms after the next start and loaded
// another save): a probe file written before this game process started is stale. It is moved to <Mod>.probe.stale.txt,
// not run, and logged.
static bool WrittenBeforeThisProcess(const std::wstring& path) {
    WIN32_FILE_ATTRIBUTE_DATA a{};
    FILETIME created{}, exited{}, kernel{}, user{};
    if (!GetFileAttributesExW(path.c_str(), GetFileExInfoStandard, &a)) return false;
    if (!GetProcessTimes(GetCurrentProcess(), &created, &exited, &kernel, &user)) return false;
    return CompareFileTime(&a.ftLastWriteTime, &created) < 0;
}

ProbeConsole& ProbeConsole::Get() {
    static ProbeConsole instance;
    return instance;
}

static std::wstring ProbeFileDir() {
    wchar_t exePath[MAX_PATH] = {0};
    GetModuleFileNameW(nullptr, exePath, MAX_PATH);
    std::wstring ws(exePath);
    const size_t slash = ws.find_last_of(L"\\/");
    return (slash == std::wstring::npos ? std::wstring(L".") : ws.substr(0, slash)) + L"\\Logs";
}

void ProbeConsole::Tick() {
    const double now = EngineBridge::NowMs();
    static const bool s_tapSet = (SetLogTap(&ProbeLogTap), true);   // ME2 v0.21.28 (automation item 3)
    (void)s_tapSet;
    if (!m_later.empty()) {                       // v0.18.22b (Track 4.1): `after <ms> <command>` lines that are due
        std::vector<Later> due, keep;
        for (Later& l : m_later) (l.atMs <= now ? due : keep).push_back(l);
        m_later.swap(keep);
        for (const Later& l : due) {
            Log("ProbeConsole: after: running `" + l.command + "`");
            GameLayer::RunProbeCommand(l.command);
        }
    }
    if (now < m_nextPollMs) { RunQueue(now); return; }
    m_nextPollMs = now + 500.0;
    static const std::wstring dir = ProbeFileDir();
    static const std::wstring prefixW = SlotFilePrefixW();
    static const std::string prefixA = SlotFilePrefix();
    const std::wstring path = dir + L"\\" + prefixW + L".probe.txt";
    if (GetFileAttributesW(path.c_str()) == INVALID_FILE_ATTRIBUTES) { RunQueue(now); return; }
    std::string text;
    if (FILE* f = _wfopen(path.c_str(), L"rb")) {
        char buf[1024];
        size_t n;
        while ((n = fread(buf, 1, sizeof(buf), f)) > 0 && text.size() < 16384) text.append(buf, n);
        fclose(f);
    } else {
        RunQueue(now);
        return;                                   // still being written; try next poll
    }
    if (WrittenBeforeThisProcess(path)) {
        const std::wstring stale = dir + L"\\" + prefixW + L".probe.stale.txt";
        if (!MoveFileExW(path.c_str(), stale.c_str(), MOVEFILE_REPLACE_EXISTING)) DeleteFileW(path.c_str());
        Log("ProbeConsole: a probe file from before this game started was not run (moved to " + prefixA + ".probe.stale.txt): " +
            std::to_string(std::count(text.begin(), text.end(), '\n')) + " line(s)");
        RunQueue(now);
        return;
    }
    const std::wstring done = dir + L"\\" + prefixW + L".probe.done.txt";
    if (!MoveFileExW(path.c_str(), done.c_str(), MOVEFILE_REPLACE_EXISTING)) DeleteFileW(path.c_str());
    m_lastReadMs = now;
    s_record.store(true);   // ME2 v0.21.28: before its first command runs
    std::istringstream in(text);
    std::string line;
    while (std::getline(in, line)) {
        while (!line.empty() && (line.back() == '\r' || line.back() == ' ' || line.back() == '\t')) line.pop_back();
        size_t start = line.find_first_not_of(" \t");
        if (start == std::string::npos || line[start] == '#') continue;
        // v0.19.48 (ME2 QA, 000621): a watcher step writes one line, and steps come 20-60 s apart, so ` ;; ` puts
        // several commands on one line (each one as if on its own line: `goto nearest 900 ;; after 1500 cast ...`).
        std::vector<std::string> cmds;
        for (std::string rest = line.substr(start);;) {
            const size_t sep = rest.find(" ;; ");
            std::string one = rest.substr(0, sep);
            const size_t a = one.find_first_not_of(" \t"), z = one.find_last_not_of(" \t");
            if (a != std::string::npos) cmds.push_back(one.substr(a, z - a + 1));
            if (sep == std::string::npos) break;
            rest = rest.substr(sep + 4);
        }
        for (const std::string& cmd : cmds) {
            if (m_queue.size() >= 256) { Log("ProbeConsole: queue full (256); not run: " + cmd); continue; }
            m_queue.push_back(cmd);
        }
    }
    if (m_wait != WaitKind::None && !m_queue.empty()) Log("ProbeConsole: " + std::to_string(m_queue.size()) + " command(s) queued behind the wait");
    RunQueue(now);
}

// ME2 v0.21.28 (automation item 3): runs queued commands until one starts a wait; called every tick
void ProbeConsole::RunQueue(double now) {
    if (m_wait == WaitKind::Log) {
        bool hit = false;
        std::string line;
        {
            std::lock_guard<std::mutex> lk(s_tapMutex);
            hit = s_hit;
            line = s_hitLine;
        }
        char secs[32];
        snprintf(secs, sizeof(secs), "%.1f", (now - m_waitStartMs) / 1000.0);
        if (hit) {
            Log("WAITFOR OK " + m_waitText + " after " + secs + " s: " + line);
            m_wait = WaitKind::None;
        } else if (now >= m_waitUntilMs) {
            s_armed.store(false);
            Log("WAITFOR TIMEOUT " + m_waitText + " after " + secs + " s" +
                (m_waitOrStop && !m_queue.empty() ? "; orstop: " + std::to_string(m_queue.size()) + " queued command(s) dropped" : ""));
            if (m_waitOrStop) m_queue.clear();
            m_wait = WaitKind::None;
        }
    } else if (m_wait == WaitKind::Time && now >= m_waitUntilMs) {
        m_wait = WaitKind::None;
    }
    while (m_wait == WaitKind::None && !m_queue.empty()) {
        const std::string cmd = m_queue.front();
        m_queue.pop_front();
        Dispatch(cmd, now);
    }
    const bool busy = m_wait != WaitKind::None || !m_queue.empty();
    if (busy) m_queueWaited = true;
    else if (m_queueWaited) { m_queueWaited = false; Log("ProbeConsole: queue done"); }
    // record while a recipe runs and a little after the file is read (the next line may be a waitfor)
    s_record.store(busy || now - m_lastReadMs < 5000.0);
}

void ProbeConsole::Dispatch(const std::string& cmd, double now) {
    if (cmd.rfind("after ", 0) == 0) {
        std::istringstream a(cmd.substr(6));
        double ms = -1;
        std::string rest;
        a >> ms;
        std::getline(a, rest);
        const size_t r = rest.find_first_not_of(" \t");
        if (ms < 0 || ms > 600000 || r == std::string::npos || m_later.size() >= 32) {
            Log("ProbeConsole: after: usage `after <ms 0-600000> <command>` (32 at most waiting); not run: " + cmd);
            return;
        }
        m_later.push_back(Later{ now + ms, rest.substr(r) });
        Log("ProbeConsole: after: `" + rest.substr(r) + "` runs in " + std::to_string(static_cast<int>(ms)) + " ms");
        return;
    }
    if (cmd.rfind("wait ", 0) == 0) {
        const double ms = std::atof(cmd.c_str() + 5);
        if (ms <= 0 || ms > 600000) { Log("ProbeConsole: wait: usage `wait <ms 1-600000>`; not run: " + cmd); return; }
        m_wait = WaitKind::Time;
        m_waitStartMs = now;
        m_waitUntilMs = now + ms;
        Log("ProbeConsole: wait " + std::to_string(static_cast<int>(ms)) + " ms");
        return;
    }
    if (cmd.rfind("waitfor ", 0) == 0) {
        std::vector<std::string> tok;
        { std::istringstream in(cmd.substr(8)); std::string t; while (in >> t) tok.push_back(t); }
        bool orStop = false;
        if (!tok.empty() && tok.back() == "orstop") { orStop = true; tok.pop_back(); }
        double secs = 0;
        if (tok.size() >= 3 && tok[0] == "log") secs = std::atof(tok.back().c_str());
        if (tok.size() < 3 || tok[0] != "log" || secs < 1 || secs > 600) {
            Log("ProbeConsole: waitfor: usage `waitfor log <text> <seconds 1-600> [orstop]`; not run: " + cmd);
            return;
        }
        // the text: everything between "log" and the seconds, as written (inner spaces kept), outer quotes removed
        std::string body = cmd.substr(8);
        body = body.substr(body.find("log") + 3);
        const size_t secAt = body.rfind(tok.back());
        std::string text = body.substr(0, secAt);
        const size_t a = text.find_first_not_of(" \t"), z = text.find_last_not_of(" \t");
        text = a == std::string::npos ? std::string() : text.substr(a, z - a + 1);
        if (text.size() >= 2 && text.front() == '"' && text.back() == '"') text = text.substr(1, text.size() - 2);
        if (text.empty()) { Log("ProbeConsole: waitfor: no text; not run: " + cmd); return; }
        m_wait = WaitKind::Log;
        m_waitText = text;
        m_waitOrStop = orStop;
        m_waitStartMs = now;
        m_waitUntilMs = now + secs * 1000.0;
        {
            std::lock_guard<std::mutex> lk(s_tapMutex);
            s_pattern = text;
            s_hit = false;
            s_hitLine.clear();
            for (const auto& l : s_ring)   // the command just before it may have logged it already
                if (l.first > m_lastCmdSeq && l.second.find(text) != std::string::npos) { s_hit = true; s_hitLine = l.second.substr(0, 300); break; }
            s_armed.store(!s_hit);
        }
        Log("ProbeConsole: waitfor log \"" + text + "\" (" + std::to_string(static_cast<int>(secs)) + " s" + (orStop ? ", orstop" : "") + ")");
        return;
    }
    m_lastCmdSeq = TapSeq();
    GameLayer::RunProbeCommand(cmd);
}

} // namespace ME3Coop
