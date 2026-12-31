#include "PortPlot.hpp"

#include <algorithm>
#include <cstdio>
#include <cstring>
#include <sstream>

#include "Core/Log.hpp"
#include "Network/NetManager.hpp"
#include "GameState.hpp"
#include "LevelData.hpp"
#include "PortGame.hpp"
#include "PortKismet.hpp"
#include "PortScenes.hpp"
#include "PortTalk.hpp"
#include "PortWorld.hpp"

namespace ME3Coop {

using namespace Sdk;

static constexpr int kMaxBoolWords = 16384, kMaxInts = 65536, kMaxFloats = 65536;

PortPlot& PortPlot::Get() {
    static PortPlot instance;
    return instance;
}

void PortPlot::Initialize() {
    NetManager& net = NetManager::Get();
    net.RegisterHandler(PacketType::PlotDelta, [this](uint8_t, const uint8_t* d, size_t) {
        if (!NetManager::Get().IsClient()) return;
        PlotDeltaPacket p; memcpy(&p, d, sizeof(p)); TakeDelta(p);
    });
    net.RegisterHandler(PacketType::PlotBoolWords, [this](uint8_t, const uint8_t* d, size_t) {
        if (!NetManager::Get().IsClient()) return;
        PlotBoolWordsPacket p; memcpy(&p, d, sizeof(p)); ApplyWords(p);
    });
    net.RegisterHandler(PacketType::PlotResyncRequest, [this](uint8_t slot, const uint8_t*, size_t) {
        if (NetManager::Get().IsHost() && slot != 0 && slot < kMaxPlayers) {
            SendAll(slot);
            PortScenes::Get().NoteClientWorld(slot);   // v0.21.293 (ME1): a player in a new world joins our running scene
            PortKismet::Get().HostTellShutGates(slot);   // v0.21.250 (ME2)
        }
    });
}

void PortPlot::OnSessionEnded() {
    m_baselined = false;
    m_bools.clear(); m_ints.clear(); m_floats.clear();
    m_resyncEpoch = 0;
    m_holding = false;
    m_held.clear();
    m_behind.clear();
#if ME_GAME == 1
    m_tookInts.clear(); m_lateInts.clear(); m_lateIntsUntilMs = 0;
    m_talkHeld.clear();
#endif
    m_lineHeld.clear();
    m_ownSceneMs = m_ownSceneCheckMs = -1e12;
    m_diffSinceMs = 0;
}

#if ME_GAME == 1
static bool Holds(uint8_t kind, int32_t index, int32_t value, bool have, const std::vector<uint32_t>& b,
                  const std::vector<int32_t>& i, const std::vector<int32_t>& f);

void PortPlot::OwnChainRuns() {
    if (!NetManager::Get().IsClient() || !GameState::Get().Settings().plotSync.load() || m_holding) return;
    const double now = EngineBridge::NowMs();
    m_lateIntsUntilMs = now + 1000.0;
    std::vector<uint32_t> b; std::vector<int32_t> i, f;
    const bool have = Read(b, i, f);
    for (auto it = m_tookInts.rbegin(); it != m_tookInts.rend(); ++it) {
        if (now - it->ms > 1500.0) break;
        if (!Holds(PlotKind::Int, it->index, it->value, have, b, i, f)) continue;   // changed since: not ours to put back
        if (!PortGame::PlotSetInt(it->index, it->old)) continue;
        m_lateInts.emplace(it->index, it->value);   // the newest one stays
        Log("PortPlot: the host's i" + std::to_string(it->index) + "=" + std::to_string(it->value) + " came before our own chain that changes it; back to " +
            std::to_string(it->old) + " for 1 s");
        if (static_cast<size_t>(it->index) < i.size()) i[static_cast<size_t>(it->index)] = it->old;
    }
    m_tookInts.clear();
}

void PortPlot::LateIntsTick(double now) {
    if (m_lateIntsUntilMs <= 0) return;
    if (m_resyncEpoch != EngineBridge::Get().WorldEpoch()) { m_lateIntsUntilMs = 0; m_lateInts.clear(); m_tookInts.clear(); return; }   // the whole table comes
    if (now < m_lateIntsUntilMs) return;
    m_lateIntsUntilMs = 0;
    std::vector<uint32_t> b; std::vector<int32_t> i, f;
    const bool have = Read(b, i, f);
    std::string line;
    for (const auto& [index, value] : m_lateInts) {
        const bool set = ApplyOne(PlotKind::Int, index, value, have, b, i, f);
        line += " i" + std::to_string(index) + "=" + std::to_string(value) + (set ? " (ours differed)" : " (ours too)");
    }
    m_lateInts.clear();
    if (!line.empty()) Log("PortPlot: the host's int(s) that waited for our own chain:" + line);
}
#endif

bool PortPlot::Read(std::vector<uint32_t>& bools, std::vector<int32_t>& ints, std::vector<int32_t>& floats) {
    UObject* t = PortGame::PlotTable();
    if (!t) return false;
    auto& b = Field<TArray<uint32_t>>(t, GlobalVars_BoolVariables);
    auto& i = Field<TArray<int32_t>>(t, GlobalVars_IntVariables);
    auto& f = Field<TArray<int32_t>>(t, GlobalVars_FloatVariables);   // float bits
    if (b.Count < 0 || b.Count > kMaxBoolWords || i.Count < 0 || i.Count > kMaxInts || f.Count < 0 || f.Count > kMaxFloats) return false;
    if ((b.Count && !IsValidReadPtr(b.Data, b.Count * 4u)) || (i.Count && !IsValidReadPtr(i.Data, i.Count * 4u)) ||
        (f.Count && !IsValidReadPtr(f.Data, f.Count * 4u))) return false;
    bools.assign(b.Data, b.Data + b.Count);
    ints.assign(i.Data, i.Data + i.Count);
    floats.assign(f.Data, f.Data + f.Count);
    return true;
}

void PortPlot::Tick() {
    NetManager& net = NetManager::Get();
    EngineBridge& eb = EngineBridge::Get();
    if (!net.IsActive() || !GameState::Get().Settings().plotSync.load() || !eb.InGame() || !eb.WorldSettled()) return;
    const double now = EngineBridge::NowMs();
    if (net.IsHost()) { HostTick(now); return; }
    if (now - m_ownSceneCheckMs >= 250.0) {   // v0.21.359
        m_ownSceneCheckMs = now;
        if (eb.InMission() && (PortWorld::Get().LocalCinematic() || PortScenes::Get().OurCinematicPlaying(nullptr))) m_ownSceneMs = now;
    }
    LineHoldTick(now, false);   // v0.21.414
    BehindTick(now, false);
    HoldTick(now);
#if ME_GAME == 1
    LateIntsTick(now);
    TalkHoldTick(now);
#endif
    // Client: after every load, the host's whole table (our save may be older than the host's world).
    if (net.IsHandshaken() && m_resyncEpoch != eb.WorldEpoch()) {
        m_resyncEpoch = eb.WorldEpoch();
        net.SendToHost(CH_WORLD, PlotResyncRequestPacket{}, true);
        Log("PortPlot: asked the host for its plot table (new world)");
    }
}

void PortPlot::SendEntries(uint8_t kind, const std::vector<PlotEntry>& entries, int slot) {
    NetManager& net = NetManager::Get();
    for (size_t off = 0; off < entries.size(); off += kMaxPlotEntries) {
        PlotDeltaPacket p{};
        p.kind = kind;
        p.count = static_cast<uint8_t>(std::min<size_t>(kMaxPlotEntries, entries.size() - off));
        for (uint8_t k = 0; k < p.count; ++k) p.entries[k] = entries[off + k];
        if (slot < 0) net.Broadcast(CH_WORLD, p, true); else net.SendToSlot(static_cast<uint8_t>(slot), CH_WORLD, p, true);
        ++m_sent;
    }
}

void PortPlot::HostTick(double now) {
    EngineBridge& eb = EngineBridge::Get();
    if (eb.WorldEpoch() != m_epoch) { m_epoch = eb.WorldEpoch(); m_baselined = false; }
    if (now - m_lastPollMs < 1000.0) return;
    // v0.21.370 (E4278-1): what an event of this moment set goes out after the event itself (sent 60 ms after it ran); 0.3 s more at most
    if (eb.InMission() && NetManager::Get().ConnectedClientCount() > 0 && PortKismet::Get().HostSettling()) {
        if (now - m_lastPollMs < 1300.0) return;
        if (m_behindLogs < 60) { ++m_behindLogs; Log("PortPlot: events keep running here; the plot check no longer waits for them"); }
    }
    m_lastPollMs = now;
    std::vector<uint32_t> b; std::vector<int32_t> i, f;
    if (!Read(b, i, f)) return;
    if (!m_baselined || NetManager::Get().ConnectedClientCount() == 0) { m_bools = b; m_ints = i; m_floats = f; m_baselined = true; return; }
    std::vector<PlotEntry> bools, ints, floats;
    for (size_t w = 0; w < b.size(); ++w) {
        const uint32_t was = w < m_bools.size() ? m_bools[w] : 0;
        uint32_t diff = b[w] ^ was;
        while (diff) {
            const int bit = __builtin_ctz(diff);
            diff &= diff - 1;
            bools.push_back({ static_cast<int32_t>(w * 32 + bit), (b[w] >> bit) & 1 ? 1 : 0 });
        }
    }
    for (size_t k = 0; k < i.size(); ++k) if (k >= m_ints.size() || i[k] != m_ints[k]) ints.push_back({ static_cast<int32_t>(k), i[k] });
    for (size_t k = 0; k < f.size(); ++k) if (k >= m_floats.size() || f[k] != m_floats[k]) floats.push_back({ static_cast<int32_t>(k), f[k] });
#if ME_GAME == 2
    // v0.21.316 (ME3's E172-1, there kSendAfterMs): what a talk's start sets must not reach a client before the talk's own word. Outside a talk
    // changed values go out 300 ms after they were seen
    PortGame::ConvState talk;
    if (bools.empty() && ints.empty() && floats.empty()) m_diffSinceMs = 0;
    else if (m_diffSinceMs <= 0 && !(PortGame::ReadConversation(talk) && talk.active && !talk.ended && !talk.ambient)) { m_diffSinceMs = now; m_lastPollMs = now - 700.0; return; }
    else m_diffSinceMs = 0;
#endif
    m_bools.swap(b); m_ints.swap(i); m_floats.swap(f);
    if (bools.empty() && ints.empty() && floats.empty()) return;
    SendEntries(PlotKind::Bool, bools, -1);
    SendEntries(PlotKind::Int, ints, -1);
    SendEntries(PlotKind::Float, floats, -1);
    std::string first;
    for (size_t k = 0; k < bools.size() && k < 6; ++k) first += " b" + std::to_string(bools[k].index) + "=" + std::to_string(bools[k].value);
    for (size_t k = 0; k < ints.size() && k < 4; ++k) first += " i" + std::to_string(ints[k].index) + "=" + std::to_string(ints[k].value);
    Log("PortPlot: host plot changed: " + std::to_string(bools.size()) + " bool(s), " + std::to_string(ints.size()) + " int(s), " +
        std::to_string(floats.size()) + " float(s) sent;" + first);
}

void PortPlot::SendAll(uint8_t slot) {
    std::vector<uint32_t> b; std::vector<int32_t> i, f;
    if (!Read(b, i, f)) { Log("PortPlot: no plot table to send"); return; }
    NetManager& net = NetManager::Get();
    for (size_t off = 0; off < b.size(); off += kMaxPlotWords) {
        PlotBoolWordsPacket p{};
        p.firstWord = static_cast<uint16_t>(off);
        p.count = static_cast<uint8_t>(std::min<size_t>(kMaxPlotWords, b.size() - off));
        for (uint8_t k = 0; k < p.count; ++k) p.words[k] = b[off + k];
        net.SendToSlot(slot, CH_WORLD, p, true);
    }
    std::vector<PlotEntry> ints, floats;
    for (size_t k = 0; k < i.size(); ++k) if (i[k]) ints.push_back({ static_cast<int32_t>(k), i[k] });
    for (size_t k = 0; k < f.size(); ++k) if (f[k]) floats.push_back({ static_cast<int32_t>(k), f[k] });
    SendEntries(PlotKind::Int, ints, slot);
    SendEntries(PlotKind::Float, floats, slot);
    Log("PortPlot: sent Player " + std::to_string(slot + 1) + " the whole plot table (" + std::to_string(b.size()) + " bool words, " +
        std::to_string(ints.size()) + " ints, " + std::to_string(floats.size()) + " floats)");
}

// True when our table already holds `value` there (have: the table was read)
static bool Holds(uint8_t kind, int32_t index, int32_t value, bool have, const std::vector<uint32_t>& b,
                  const std::vector<int32_t>& i, const std::vector<int32_t>& f) {
    if (!have || index < 0) return false;
    const size_t x = static_cast<size_t>(index);
    if (kind == PlotKind::Bool) return x / 32 < b.size() && (((b[x / 32] >> (x % 32)) & 1) != 0) == (value != 0);
    if (kind == PlotKind::Int) return x < i.size() && i[x] == value;
    if (kind == PlotKind::Float) return x < f.size() && f[x] == value;
    return false;
}

bool PortPlot::ApplyOne(uint8_t kind, int32_t index, int32_t value, bool have, const std::vector<uint32_t>& b,
                        const std::vector<int32_t>& i, const std::vector<int32_t>& f) {
    if (index < 0 || Holds(kind, index, value, have, b, i, f)) return false;
    if (kind == PlotKind::Bool) return PortGame::PlotSetBool(index, value != 0);
    if (kind == PlotKind::Int) return PortGame::PlotSetInt(index, value);
    if (kind == PlotKind::Float) { float v; memcpy(&v, &value, sizeof(v)); return PortGame::PlotSetFloat(index, v); }
    return false;
}

#if ME_GAME == 1
void PortPlot::HoldForLanding(const PlotDeltaPacket& p) {
    EngineBridge& eb = EngineBridge::Get();
    if (m_holding || p.kind != PlotKind::Bool || eb.InMission() || !eb.WorldSettled() || !PortWorld::Get().SameMapAsHost()) return;
    std::vector<uint32_t> b; std::vector<int32_t> i, f;
    if (!Read(b, i, f)) return;
    for (uint8_t k = 0; k < p.count && k < kMaxPlotEntries; ++k) {
        const PlotEntry& e = p.entries[k];
        if (e.index < 0 || e.value == 0 || Holds(p.kind, e.index, e.value, true, b, i, f)) continue;
        for (const LevelData::Gate* g : LevelData::GatesOnBool(static_cast<uint32_t>(e.index))) {
            const std::string level = LevelData::Lower(g->level);
            if (eb.StreamingLevelState(g->level) < 0) continue;   // another world's
            // v0.21.304: the ship's own only in a scene of its story (the host's, or ours a moment behind it)
            if (level.rfind("bioa_nor", 0) == 0 && !PortWorld::Get().HostInCinematic() && !PortWorld::Get().LocalCinematic() &&
                !PortWorld::Get().BlackScreenUp()) continue;
            HoldForLaunch();
            m_holdOwnScene = true;
            Log("PortPlot: the host's plot bool " + std::to_string(e.index) + " guards " + g->target + " (run once), and we have no mission squad yet: our own chain goes first");
            return;
        }
    }
}
#endif

bool PortPlot::WaitForOurTalk(double now) const {
    const double hostFor = PortTalk::Get().HostTalkForMs(now);
    if (hostFor < 0 || !PortWorld::Get().SameMapAsHost()) return false;
    PortGame::ConvState c;
    if (PortGame::ReadConversation(c) && c.active && c.entry >= 0 && PortTalk::Get().HostTalkIs(c.resRef)) return false;   // begun
    // v0.21.359 (E4053-1): in a mission 3 s, or 8 s while a cutscene of ours plays or ended in the last 3 s (the talk follows from it)
    if (EngineBridge::Get().InMission()) return hostFor < 3000.0 || (hostFor < 8000.0 && now - m_ownSceneMs < 3000.0);
    return hostFor < 8000.0 || (hostFor < 15000.0 && PortWorld::Get().LocalCinematic());
}

#if ME_GAME == 1
void PortPlot::TalkHoldTick(double now) {
    if (m_talkHeld.empty()) return;
    if (m_resyncEpoch != EngineBridge::Get().WorldEpoch()) { m_talkHeld.clear(); return; }   // the whole table comes
    if (now - m_talkHeldSinceMs < 15000.0 && WaitForOurTalk(now)) return;
    std::vector<uint32_t> b; std::vector<int32_t> i, f;
    const bool have = Read(b, i, f);
    int changed = 0;
    for (const auto& [index, value] : m_talkHeld)
        if (ApplyOne(PlotKind::Bool, index, value, have, b, i, f)) ++changed;
    m_applied += changed;
    PortGame::ConvState c;
    const bool on = PortGame::ReadConversation(c) && c.active && c.entry >= 0;
    Log("PortPlot: the host's " + std::to_string(m_talkHeld.size()) + " bool(s) that waited for our copy of its talk: " + std::to_string(changed) +
        " applied after " + std::to_string(static_cast<int>(now - m_talkHeldSinceMs)) + " ms; " +
        (on ? "our conversation " + std::to_string(c.resRef) + " is at entry " + std::to_string(c.entry) : std::string("no conversation here")));
    m_talkHeld.clear();
}
#endif

void PortPlot::HoldForLaunch() {
    if (!NetManager::Get().IsClient() || !GameState::Get().Settings().plotSync.load()) return;
    const double now = EngineBridge::NowMs();
    if (!m_holding) { m_held.clear(); m_heldTotal = m_heldOurs = 0; }
    m_holdOwnScene = false;
    m_holding = true;
    m_holdSinceMs = m_holdCineMs = m_holdCheckMs = now;
    m_holdEpoch = EngineBridge::Get().WorldEpoch();
    Log("PortPlot: holding the host's plot changes while our own launch chain runs (it checks values the host's chain set first)");
}

void PortPlot::HoldTick(double now) {
    if (!m_holding || now - m_holdCheckMs < 250.0) return;
    m_holdCheckMs = now;
    EngineBridge& eb = EngineBridge::Get();
    std::vector<uint32_t> b; std::vector<int32_t> i, f;
    const bool have = Read(b, i, f);
    for (auto it = m_held.begin(); it != m_held.end();) {   // our own chain set it too: nothing to apply
        if (Holds(static_cast<uint8_t>(it->first >> 32), static_cast<int32_t>(it->first & 0xFFFFFFFFu), it->second, have, b, i, f)) {
            ++m_heldOurs;
            it = m_held.erase(it);
        } else {
            ++it;
        }
    }
    if (PortWorld::Get().HostInCinematic() || (m_holdOwnScene && (PortWorld::Get().LocalCinematic() || PortWorld::Get().BlackScreenUp()))) m_holdCineMs = now;
    const char* why = nullptr;
    if (eb.WorldEpoch() != m_holdEpoch) why = "a new world";
    else if (now - m_holdSinceMs >= 120000.0) why = "120 s";
    else if (now - m_holdSinceMs >= 10000.0 && now - m_holdCineMs >= 3000.0) why = "the host's scene is over";
    if (!why) return;
    if (eb.WorldEpoch() == m_holdEpoch && now - m_holdSinceMs < 120000.0 && WaitForOurTalk(now)) return;   // v0.21.306 (ME2 v0.21.316)
    m_holding = false;
    int changed = 0;
    std::string first;
    for (const auto& [key, value] : m_held) {
        const uint8_t kind = static_cast<uint8_t>(key >> 32);
        const int32_t index = static_cast<int32_t>(key & 0xFFFFFFFFu);
        if (!ApplyOne(kind, index, value, have, b, i, f)) continue;
        ++changed;
        if (changed <= 6) first += std::string(" ") + (kind == PlotKind::Bool ? "b" : kind == PlotKind::Int ? "i" : "f") + std::to_string(index);
    }
    m_applied += changed;
    char line[200];
    snprintf(line, sizeof(line), "PortPlot: launch hold over (%s) after %.1f s: %d of the host's %d held value(s) our own game had set too, %d applied now",
             why, (now - m_holdSinceMs) / 1000.0, m_heldOurs, m_heldTotal, changed);
    Log(line + (first.empty() ? std::string() : ";" + first));
    m_held.clear();
}

// v0.21.370 (me1-qa E4278-1, 004278: the ambush's touch asks plot 3551 'already played', and the host's own run of it sets 3551; that value
// came 44 ms before our touch had waited its 150 ms, so the scene didn't start): the host's values keep their place behind the events that
// came before them, and 50 ms more for the events' own checks. One second at most
void PortPlot::TakeDelta(const PlotDeltaPacket& p) {
#if ME_GAME == 2
    const bool before = WaitForOurTalk(EngineBridge::NowMs());   // v0.21.316 (E172-1)
#else
    const bool before = false;   // m_talkHeld has its bools
#endif
    if (!m_lineHeld.empty() || before || PortTalk::Get().TalkCopyRuns()) {   // v0.21.414
        if (m_lineHeld.size() >= 256) LineHoldTick(EngineBridge::NowMs(), true);
        m_lineHeld.push_back({ p, EngineBridge::NowMs(), -1, false });
        return;
    }
    TakeDeltaNow(p);
}

void PortPlot::LineHoldTick(double now, bool all) {
    if (m_lineHeld.empty()) return;
    if (!all && m_resyncEpoch != EngineBridge::Get().WorldEpoch()) { m_lineHeld.clear(); return; }   // the whole table comes
    PortTalk& talk = PortTalk::Get();
    const bool runs = !all && talk.TalkCopyRuns();
#if ME_GAME == 2
    // v0.21.316 (E172-1): our copy hasn't begun; each value's place is kept for when it has. 30 s at most, also over several talks (me1-code)
    if (!all && !runs && now - m_lineHeld.front().ms < 30000.0 && WaitForOurTalk(now)) {
        for (LineHeld& h : m_lineHeld) {
            if (h.place < 0 && now - h.ms >= 150.0) h.place = talk.HostTalkPlace();
            if (h.told) continue;
            h.told = true;
            if (m_lineLogs < 80) {
                ++m_lineLogs;
                Log("PortPlot: " + std::to_string(h.pkt.count) + " host value(s) (kind " + std::to_string(h.pkt.kind) + ", first " + std::to_string(h.pkt.entries[0].index) + "=" +
                    std::to_string(h.pkt.entries[0].value) + ") wait: our copy of the host's talk hasn't begun");
            }
        }
        return;
    }
#endif
    size_t n = 0;
    for (; n < m_lineHeld.size(); ++n) {
        LineHeld& h = m_lineHeld[n];
        if (runs) {
            if (now - h.ms < 150.0) break;   // the host's new line may come just behind its value
            if (h.place < 0) h.place = talk.HostTalkPlace();
            if (now - h.ms < 30000.0 && talk.CopyShortOf(h.place)) {
                if (!h.told && m_lineLogs < 80) {
                    ++m_lineLogs;
                    Log("PortPlot: " + std::to_string(h.pkt.count) + " host value(s) (kind " + std::to_string(h.pkt.kind) + ", first " + std::to_string(h.pkt.entries[0].index) + "=" +
                        std::to_string(h.pkt.entries[0].value) + ") wait: our copy of the host's talk is behind the line they came with");
                }
                h.told = true;
                break;
            }
        }
        if (h.told && m_lineLogs < 80) {
            ++m_lineLogs;
            Log("PortPlot: the host value(s) from " + std::to_string(h.pkt.entries[0].index) + " are taken after " + std::to_string(static_cast<int>(now - h.ms)) + " ms (" +
                (all ? "the whole table comes" : !runs ? "no copy of the host's talk runs here" : now - h.ms >= 30000.0 ? "30 s are up" : "our copy is at that line") + ")");
        }
        TakeDeltaNow(h.pkt);
    }
    m_lineHeld.erase(m_lineHeld.begin(), m_lineHeld.begin() + static_cast<std::ptrdiff_t>(n));
}

void PortPlot::TakeDeltaNow(const PlotDeltaPacket& p) {
    const double now = EngineBridge::NowMs();
    if (EngineBridge::Get().InMission() && m_behind.size() < 256 && (!m_behind.empty() || PortKismet::Get().EventWaitsFrom(now))) m_behind.push_back({ p, now, 0 });
    else { BehindTick(now, true); ApplyDelta(p); }
}
void PortPlot::BehindTick(double now, bool all) {
    // each one's 50 ms from its own clear moment: the packets of one host poll go in together (me2-code)
    for (auto& h : m_behind) { if (PortKismet::Get().EventWaitsFrom(h.ms)) h.clearMs = 0; else if (h.clearMs <= 0) h.clearMs = now; }
    size_t n = 0;
    for (; n < m_behind.size(); ++n) {
        const Behind& h = m_behind[n];
        if (!all && now - h.ms < 1000.0 && (h.clearMs <= 0 || now - h.clearMs < 50.0)) break;
        if (m_behindLogs < 60) {
            ++m_behindLogs;
            Log("PortPlot: " + std::to_string(h.pkt.count) + " host value(s) (kind " + std::to_string(h.pkt.kind) + ") waited " +
                std::to_string(static_cast<int>(now - h.ms)) + " ms for the events sent before them");
        }
        ApplyDelta(h.pkt);
    }
    m_behind.erase(m_behind.begin(), m_behind.begin() + static_cast<std::ptrdiff_t>(n));
}

void PortPlot::ApplyDelta(const PlotDeltaPacket& p) {
    if (!GameState::Get().Settings().plotSync.load()) return;
#if ME_GAME == 1
    HoldForLanding(p);   // v0.21.302
#endif
    int changed = 0;
    std::vector<uint32_t> b; std::vector<int32_t> i, f;
    const bool have = Read(b, i, f);
    int held = 0;
    for (uint8_t k = 0; k < p.count && k < kMaxPlotEntries; ++k) {
        const PlotEntry& e = p.entries[k];
        if (e.index < 0) continue;
        if (m_holding) {   // v0.20.104: our own launch chain goes first
            if (Holds(p.kind, e.index, e.value, have, b, i, f)) { m_held.erase((static_cast<uint64_t>(p.kind) << 32) | static_cast<uint32_t>(e.index)); continue; }
            auto [it, added] = m_held.insert_or_assign((static_cast<uint64_t>(p.kind) << 32) | static_cast<uint32_t>(e.index), e.value);
            (void)it;
            if (added) ++m_heldTotal;
            ++held;
            continue;
        }
#if ME_GAME == 1
        if (p.kind == PlotKind::Bool && !Holds(p.kind, e.index, e.value, have, b, i, f) && WaitForOurTalk(EngineBridge::NowMs())) {   // v0.21.306
            if (m_talkHeld.empty()) m_talkHeldSinceMs = EngineBridge::NowMs();
            m_talkHeld.insert_or_assign(e.index, e.value);
            Log("PortPlot: the host's plot bool " + std::to_string(e.index) + "=" + std::to_string(e.value) + " waits until our copy of the host's talk has begun");
            continue;
        }
        if (p.kind == PlotKind::Bool) m_talkHeld.erase(e.index);
        if (p.kind == PlotKind::Int && m_lateIntsUntilMs > 0) { m_lateInts.insert_or_assign(e.index, e.value); continue; }   // v0.21.300
#endif
        if (ApplyOne(p.kind, e.index, e.value, have, b, i, f)) {
            ++changed;
#if ME_GAME == 1
            if (p.kind == PlotKind::Int && have) {
                if (m_tookInts.size() >= 32) m_tookInts.erase(m_tookInts.begin());
                m_tookInts.push_back({ e.index, static_cast<size_t>(e.index) < i.size() ? i[static_cast<size_t>(e.index)] : 0, e.value, EngineBridge::NowMs() });
            }
#endif
        }
    }
    if (held) {
        std::string first;
        for (uint8_t k = 0; k < p.count && k < kMaxPlotEntries && k < 6; ++k)
            first += std::string(" ") + (p.kind == PlotKind::Bool ? "b" : p.kind == PlotKind::Int ? "i" : "f") + std::to_string(p.entries[k].index) + "=" + std::to_string(p.entries[k].value);
        Log("PortPlot: held " + std::to_string(held) + " of the host's plot value(s) (kind " + std::to_string(p.kind) + ") for our own launch chain;" + first);
    }
    m_applied += changed;
    if (changed) Log("PortPlot: took " + std::to_string(changed) + " of the host's plot value(s) (kind " + std::to_string(p.kind) + ")");
}

void PortPlot::ApplyWords(const PlotBoolWordsPacket& p) {
    if (!GameState::Get().Settings().plotSync.load()) return;
    LineHoldTick(EngineBridge::NowMs(), true);   // v0.21.414
    BehindTick(EngineBridge::NowMs(), true);   // v0.21.370: older ones first
    std::vector<uint32_t> b; std::vector<int32_t> i, f;
    if (!Read(b, i, f)) return;
    int changed = 0;
    for (uint8_t k = 0; k < p.count && k < kMaxPlotWords; ++k) {
        const size_t w = static_cast<size_t>(p.firstWord) + k;
        const uint32_t mine = w < b.size() ? b[w] : 0;
        uint32_t diff = mine ^ p.words[k];
        while (diff) {
            const int bit = __builtin_ctz(diff);
            diff &= diff - 1;
            if (PortGame::PlotSetBool(static_cast<int>(w * 32 + bit), ((p.words[k] >> bit) & 1) != 0)) ++changed;
        }
    }
    m_applied += changed;
    if (changed) Log("PortPlot: resync: " + std::to_string(changed) + " bool(s) differed from the host's (words " +
                     std::to_string(p.firstWord) + "+" + std::to_string(p.count) + ")");
}

void PortPlot::ProbeInfo(const std::string& args) {
    std::vector<uint32_t> b; std::vector<int32_t> i, f;
    if (!Read(b, i, f)) { Log("PortPlot: no plot table"); return; }
    std::string line = "PortPlot: table " + std::to_string(b.size()) + " bool words, " + std::to_string(i.size()) + " ints, " +
                       std::to_string(f.size()) + " floats; applied " + std::to_string(m_applied) + ", packets sent " + std::to_string(m_sent);
    std::istringstream in(args);
    std::string kind; int idx = -1;
#if ME_GAME == 1
    // v0.21.304 (me1-qa 003619): "host bool|int <index> <value>": on a client, taken as if the host had just sent it (tests of a host
    // value that arrives before our own level script runs)
    if (args.rfind("host ", 0) == 0) {
        std::string word; int value = 0;
        if (!(in >> word >> kind >> idx >> value) || idx < 0 || (kind != "bool" && kind != "int")) { Log("PortPlot: usage: coopplot host bool|int <index> <value>"); return; }
        if (!NetManager::Get().IsClient()) { Log("PortPlot: coopplot host: only on a client in a session"); return; }
        PlotDeltaPacket p{};
        p.kind = kind == "int" ? PlotKind::Int : PlotKind::Bool;
        p.count = 1;
        p.entries[0].index = idx;
        p.entries[0].value = value;
        Log("PortPlot: probe: the host's " + kind + " " + std::to_string(idx) + "=" + std::to_string(value) + " taken now");
        ApplyDelta(p);
        return;
    }
#endif
    if (in >> kind >> idx && idx >= 0) {
        if (kind == "bool" && static_cast<size_t>(idx / 32) < b.size()) line += "; bool " + std::to_string(idx) + " = " + std::to_string((b[idx / 32] >> (idx % 32)) & 1);
        if (kind == "int" && static_cast<size_t>(idx) < i.size()) line += "; int " + std::to_string(idx) + " = " + std::to_string(i[idx]);
    }
    Log(line);
}

} // namespace ME3Coop
