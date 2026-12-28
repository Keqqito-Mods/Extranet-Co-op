#include "WorldOrder.hpp"

#include <algorithm>
#include <cstdio>

#include "Core/Log.hpp"
#include "EngineBridge.hpp"

namespace ME3Coop {
namespace {
constexpr int kMaxLines = 150;           // per world
constexpr size_t kMaxWaiting = 2048;     // as KismetSync's own list
constexpr size_t kKeepSent = 96;
constexpr double kSummaryMs = 60000.0;
constexpr double kResultKeepMs = 11000.0;   // KismetSync drops a result our own chain didn't take after 10 s
constexpr double kHeldKeepMs = 20000.0;     // v0.21.206: PlotSync holds a bool 15 s at most; an older one was dropped (a new world, or set off)
const char* const kNames[] = { "event", "start", "check result", "plot bools" };
// touches of the cover tutorial's monitors and other runtime copies come by the hundred: counted, no line
bool Noise(const std::string& name) { return name.find("_AttachDup_") != std::string::npos || name.find("CoverLocationMonitor") != std::string::npos; }
}

WorldOrder& WorldOrder::Get() {
    static WorldOrder instance;
    return instance;
}

void WorldOrder::NewWorld() {
    const uint64_t epoch = EngineBridge::Get().WorldEpoch();
    if (epoch == m_epoch) return;
    m_epoch = epoch;
    m_logs = 0;
    m_out.clear();                       // m_waiting stays: KismetSync and CutsceneWatch settle their own lists
}

void WorldOrder::Sent(Kind kind, const std::string& name, double happenedMs) {
    NewWorld();
    const double now = EngineBridge::NowMs();
    const double late = std::max(0.0, now - happenedMs);
    Stat& s = m_sent[kind];
    ++s.count;
    s.sumMs += late;
    s.worstMs = std::max(s.worstMs, late);
    int before = 0;
    std::string by;
    for (const Out& o : m_out) {
        if (o.happenedMs <= happenedMs) continue;
        if (before++ < 3) by += std::string(before > 1 ? ", " : "") + kNames[o.kind] + " " + o.name;
    }
    if (before) {
        ++s.late;
        if (!Noise(name) && m_logs++ < kMaxLines) {
            char t[96];
            snprintf(t, sizeof(t), " goes out %.0f ms after it happened, behind %d later one(s): ", late, before);
            Log(std::string("WorldOrder: our ") + kNames[kind] + " " + name + t + by + (before > 3 ? ", ..." : ""));
        }
    }
    m_out.push_back({ kind, name, happenedMs });
    if (m_out.size() > kKeepSent) m_out.pop_front();
}

uint32_t WorldOrder::Arrived(Kind kind, const std::string& name) {
    NewWorld();
    if (m_waiting.size() >= kMaxWaiting) m_waiting.erase(m_waiting.begin());
    Msg m;
    m.number = m_next++;
    m.kind = kind;
    m.name = name;
    m.ms = EngineBridge::NowMs();
    m_waiting.push_back(std::move(m));
    return m_waiting.back().number;
}

void WorldOrder::Applied(uint32_t number) {
    auto it = std::find_if(m_waiting.begin(), m_waiting.end(), [number](const Msg& m) { return m.number == number; });
    if (it == m_waiting.end()) return;
    const Msg done = *it;
    m_waiting.erase(it);
    const double held = EngineBridge::NowMs() - done.ms;
    Stat& s = m_in[done.kind];
    ++s.count;
    s.sumMs += held;
    s.worstMs = std::max(s.worstMs, held);
    for (Msg& m : m_waiting) {
        if (m.number >= number) break;                        // in order of arrival
        if (m.overtaken++ < 3) m.by += std::string(m.by.empty() ? "" : ", ") + kNames[done.kind] + " " + done.name + " (no. " + std::to_string(number) + ")";
    }
    if (!done.overtaken) return;
    ++s.late;
    if (!Noise(done.name) && m_logs++ < kMaxLines) {
        char t[128];
        snprintf(t, sizeof(t), " (no. %u) applied here %.0f ms after it came; %d later one(s) went first: ", number, held, done.overtaken);
        Log(std::string("WorldOrder: the host's ") + kNames[done.kind] + " " + done.name + t + done.by + (done.overtaken > 3 ? ", ..." : ""));
    }
}

void WorldOrder::Settle(Kind kind, const std::vector<uint32_t>& stillWaiting) {
    m_waiting.erase(std::remove_if(m_waiting.begin(), m_waiting.end(), [&](const Msg& m) {
        return m.kind == kind && std::find(stillWaiting.begin(), stillWaiting.end(), m.number) == stillWaiting.end(); }), m_waiting.end());
}

void WorldOrder::Tick(double now) {
    if (m_summaryMs <= 0) { m_summaryMs = now + kSummaryMs; return; }
    if (now < m_summaryMs) return;
    m_summaryMs = now + kSummaryMs;
    m_waiting.erase(std::remove_if(m_waiting.begin(), m_waiting.end(), [now](const Msg& m) { return (m.kind == Result && now - m.ms > kResultKeepMs) ||
        (m.kind == Plot && now - m.ms > kHeldKeepMs); }), m_waiting.end());
    for (int side = 0; side < 2; ++side) {
        Stat* stats = side ? m_in : m_sent;
        std::string line;
        for (int k = 0; k < KindCount; ++k) {
            const Stat& s = stats[k];
            if (!s.count) continue;
            char t[160];
            snprintf(t, sizeof(t), "%s%s %d (out of order %d; wait %.0f ms on average, %.0f at worst)", line.empty() ? "" : ", ", kNames[k], s.count, s.late,
                     s.sumMs / s.count, s.worstMs);
            line += t;
            stats[k] = Stat{};
        }
        if (!line.empty()) Log(std::string("WorldOrder: last 60 s, ") + (side ? "applied from the host: " : "sent: ") + line);
    }
}

} // namespace ME3Coop
