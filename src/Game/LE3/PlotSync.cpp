#include "PlotSync.hpp"
#include "WorldOrder.hpp"

#include <algorithm>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <sstream>

#include "Core/Log.hpp"
#include "Network/NetManager.hpp"
#include "GameState.hpp"
#include "CutsceneWatch.hpp"
#include "LevelData.hpp"

namespace ME3Coop {

using namespace Sdk;

static constexpr double kPollMs = 500.0;
static constexpr int kMaxWords = 8192;              // 262,144 bools: far above ME3's table
static constexpr int kMaxMapSlots = 20000;
static constexpr int kLogLines = 30;                // per world, then debug only
static constexpr bool kGateHoldDefault = true;      // v0.21.151: v0.21.150's wait for our own run-once gate; probe "gatehold on|off"

// v0.18.4 (WORKLIST_2026-10-20d S4.5, X19: "direct travel didn't work"): each player rides the elevators on its own,
// and their Kismet keeps where this game's elevator is in plot ints. The host's values made a client's elevator think
// it was already at the deck the host went to (Requested_Deck == Current_Deck: no trip). They stay each game's own.
static bool PerPlayerInt(int32_t index) {
    return index == 10267 ||    // BioD_Nor_001Global Elevator: Current_Deck
           index == 10268 ||    // Requested_Deck
           index == 10474;      // BioA_CitHub_Presidium_Global: Elevator_Current_Floor
}

PlotSync& PlotSync::Get() {
    static PlotSync instance;
    return instance;
}

void PlotSync::Initialize() {
    m_gateHoldOn = kGateHoldDefault;
    NetManager& net = NetManager::Get();
    net.RegisterHandler(PacketType::PlotDelta, [this](uint8_t, const uint8_t* d, size_t) {
        if (!NetManager::Get().IsClient()) return;
        PlotDeltaPacket p; memcpy(&p, d, sizeof(p));
        Apply(p);
    });
    net.RegisterHandler(PacketType::PlotBoolWords, [this](uint8_t, const uint8_t* d, size_t) {
        if (!NetManager::Get().IsClient()) return;
        PlotBoolWordsPacket p; memcpy(&p, d, sizeof(p));
        ApplyWords(p);
    });
    net.RegisterHandler(PacketType::PlotResyncRequest, [this](uint8_t slot, const uint8_t*, size_t) {
        if (NetManager::Get().IsHost() && slot > 0 && slot < kMaxPlayers) {
            SendFull(slot);
            CutsceneWatch::Get().SendOpCatchUp(slot);   // v0.18.15 (L11): its world just loaded
        }
    });
}

void PlotSync::OnSessionEnded() {
    m_haveBaseline = false;
    m_words.clear(); m_ints.clear(); m_floats.clear();
    m_resyncEpoch = 0;
    m_gateHeld.clear();
}

UObject* PlotSync::Table() {
    EngineBridge& eb = EngineBridge::Get();
    if (!eb.WorldInfo() || !eb.IsA(eb.WorldInfo(), "BioWorldInfo")) return nullptr;
    Parms::ObjectReturn g{};
    if (!eb.Call(eb.WorldInfo(), "GetGlobalVariables", "BioWorldInfo", &g)) return nullptr;
    return static_cast<UObject*>(g.ReturnValue);
}

void PlotSync::ReadMap(UObject* table, size_t offset, std::unordered_map<int32_t, int32_t>& out) {
    out.clear();
    auto& elems = Field<TArray<uint8_t>>(table, offset);   // TSparseArray data: 16-byte elements
    if (!elems.Data || elems.Count <= 0 || elems.Count > kMaxMapSlots) return;
    for (int i = 0; i < elems.Count; ++i) {
        const uint8_t* e = elems.Data + static_cast<size_t>(i) * PlotMapElement_Stride;
        out[*reinterpret_cast<const int32_t*>(e)] = *reinterpret_cast<const int32_t*>(e + 4);
    }
}

bool PlotSync::Confirm(UObject* table, uint8_t kind, int32_t index, int32_t value) {
    EngineBridge& eb = EngineBridge::Get();
    if (kind == PlotKind::Int) {
        Parms::PlotGetInt g{ index, 0 };
        return eb.Call(table, "GetInt", "BioGlobalVariableTable", &g) && g.ReturnValue == value;
    }
    Parms::PlotGetFloat g{ index, 0.0f };
    float f;
    memcpy(&f, &value, sizeof(f));
    return eb.Call(table, "GetFloat", "BioGlobalVariableTable", &g) && g.ReturnValue == f;
}

// v0.21.205: "18531=1 18803=1", the first four
static std::string BoolNames(const PlotDeltaPacket& p) {
    std::string s;
    const int n = std::min<int>(p.count, kMaxPlotEntries);
    for (int i = 0; i < std::min(n, 4); ++i) s += (i ? " " : "") + std::to_string(p.entries[i].index) + "=" + std::to_string(p.entries[i].value);
    return n > 4 ? s + " ..." : s;
}

void PlotSync::Flush(uint8_t kind, std::vector<PlotEntry>& entries, uint8_t toSlot) {
    for (size_t at = 0; at < entries.size(); at += kMaxPlotEntries) {
        PlotDeltaPacket p{};
        p.kind = kind;
        p.count = static_cast<uint8_t>(std::min<size_t>(kMaxPlotEntries, entries.size() - at));
        for (uint8_t i = 0; i < p.count; ++i) p.entries[i] = entries[at + i];
        if (toSlot == kSlotNone) NetManager::Get().Broadcast(CH_WORLD, p, true);
        if (toSlot == kSlotNone && kind == PlotKind::Bool && NetManager::Get().ConnectedClientCount() > 0)   // v0.21.205 (S3, log only)
            WorldOrder::Get().Sent(WorldOrder::Plot, BoolNames(p), EngineBridge::NowMs());
        else NetManager::Get().SendToSlot(toSlot, CH_WORLD, p, true);
        m_sent += p.count;
    }
    entries.clear();
}

void PlotSync::Tick() {
    WatchTick(EngineBridge::NowMs());           // v0.10.0 probe (any role)
    EngineBridge& eb = EngineBridge::Get();
    NetManager& net = NetManager::Get();
    if (!net.IsActive() || !GameState::Get().Settings().plotSync.load() || !eb.InGame()) return;
    const double now = EngineBridge::NowMs();
    if (net.IsHost()) {
        if (eb.WorldEpoch() != m_epoch) { m_epoch = eb.WorldEpoch(); m_haveBaseline = false; }   // clients load our save: resync then
        if (net.ConnectedClientCount() == 0 || !eb.WorldSettled() || now < m_nextPollMs) return;
        m_nextPollMs = now + kPollMs;
        HostPoll(false);
        return;
    }
    GateTick(now);                              // v0.21.150
    // Client: after our world settles (a load), ask for the host's whole table once.
    if (!eb.WorldSettled()) { m_settledSinceMs = 0; return; }
    if (m_settledSinceMs == 0) m_settledSinceMs = now;
    if (m_resyncEpoch != eb.WorldEpoch() && now - m_settledSinceMs > 3000.0 && net.IsHandshaken()) {
        m_resyncEpoch = eb.WorldEpoch();
        PlotResyncRequestPacket r{};
        net.SendToHost(CH_WORLD, r, true);
        Log("PlotSync: asked the host for its plot table (our world just loaded)");
    }
}

// Host: diff against the baseline; send what changed.
void PlotSync::HostPoll(bool force) {
    (void)force;
    UObject* table = Table();
    if (!table) return;
    auto& bools = Field<TArray<uint32_t>>(table, GlobalVars_BoolVariables);
    const int n = (bools.Data && bools.Count > 0) ? std::min(bools.Count, kMaxWords) : 0;
    std::unordered_map<int32_t, int32_t> ints, floats;
    ReadMap(table, GlobalVars_IntVariables, ints);
    ReadMap(table, GlobalVars_FloatVariables, floats);
    if (!m_haveBaseline) {
        m_words.assign(bools.Data, bools.Data + n);
        m_ints.swap(ints);
        m_floats.swap(floats);
        m_haveBaseline = true;
        Log("PlotSync: host baseline: " + std::to_string(n * 32) + " bools, " + std::to_string(m_ints.size()) + " int slots, " +
            std::to_string(m_floats.size()) + " float slots");
        return;
    }
    std::vector<PlotEntry> out;
    int logged = 0;
    for (int w = 0; w < n; ++w) {
        const uint32_t now = bools.Data[w];
        const uint32_t was = w < static_cast<int>(m_words.size()) ? m_words[w] : 0;
        if (now == was) continue;
        for (int b = 0; b < 32; ++b) {
            if (((now ^ was) >> b) & 1u) {
                PlotEntry e{ w * 32 + b, static_cast<int32_t>((now >> b) & 1u) };
                out.push_back(e);
                if (logged++ < 8) Log("PlotSync: host bool " + std::to_string(e.index) + " = " + std::to_string(e.value));
            }
        }
    }
    m_words.assign(bools.Data, bools.Data + n);
    if (!out.empty()) Flush(PlotKind::Bool, out, kSlotNone);
    for (int kind = PlotKind::Int; kind <= PlotKind::Float; ++kind) {
        auto& cur = kind == PlotKind::Int ? ints : floats;
        auto& base = kind == PlotKind::Int ? m_ints : m_floats;
        for (const auto& [k, v] : cur) {
            auto it = base.find(k);
            if (it != base.end() && it->second == v) continue;
            if (kind == PlotKind::Int && PerPlayerInt(k)) continue;              // v0.18.4 (S4.5)
            if (!Confirm(table, static_cast<uint8_t>(kind), k, v)) continue;   // a free slot's junk
            out.push_back(PlotEntry{ k, v });
            if (logged++ < 8) Log("PlotSync: host " + std::string(kind == PlotKind::Int ? "int " : "float ") + std::to_string(k) + " changed");
        }
        base.swap(cur);
        if (!out.empty()) Flush(static_cast<uint8_t>(kind), out, kSlotNone);
    }
}

// Host: everything, to one client that just loaded a save.
void PlotSync::SendFull(uint8_t slot) {
    UObject* table = Table();
    if (!table) return;
    auto& bools = Field<TArray<uint32_t>>(table, GlobalVars_BoolVariables);
    const int n = (bools.Data && bools.Count > 0) ? std::min(bools.Count, kMaxWords) : 0;
    for (int w = 0; w < n; w += kMaxPlotWords) {
        PlotBoolWordsPacket p{};
        p.firstWord = static_cast<uint16_t>(w);
        p.count = static_cast<uint8_t>(std::min(kMaxPlotWords, n - w));
        memcpy(p.words, bools.Data + w, sizeof(uint32_t) * p.count);
        NetManager::Get().SendToSlot(slot, CH_WORLD, p, true);
    }
    size_t mapEntries = 0;
    for (int kind = PlotKind::Int; kind <= PlotKind::Float; ++kind) {
        std::unordered_map<int32_t, int32_t> cur;
        ReadMap(table, kind == PlotKind::Int ? GlobalVars_IntVariables : GlobalVars_FloatVariables, cur);
        std::vector<PlotEntry> out;
        for (const auto& [k, v] : cur)
            if (!(kind == PlotKind::Int && PerPlayerInt(k)) && Confirm(table, static_cast<uint8_t>(kind), k, v)) out.push_back(PlotEntry{ k, v });
        mapEntries += out.size();
        Flush(static_cast<uint8_t>(kind), out, slot);
    }
    Log("PlotSync: sent Player " + std::to_string(slot + 1) + " the whole plot table (" + std::to_string(n * 32) + " bools, " +
        std::to_string(mapEntries) + " ints/floats)");
}

// Client: does this host bool guard a run-once gate of a mission level in our world, and is it still off here? Then it waits.
// v0.21.153 (E3855-1, Cit004's upper dock: conditional 3495 = 24075 && !24076): the level data now also names the plot checks
// (PMCheckState, PMCheckConditional) with spawners behind them whose own path sets the bool (docs/research/run_once_checks_le3.py).
bool PlotSync::HoldForGate(int32_t index) {
    EngineBridge& eb = EngineBridge::Get();
    if (!m_gateHoldOn || !NetManager::Get().IsClient() || !eb.InMission() || !eb.WorldSettled()) return false;
    for (const GateHeld& g : m_gateHeld) if (g.index == index) return true;
    if (eb.GetPlotBool(index) != 0) return false;   // on already, or unreadable
    for (const LevelData::Gate* g : LevelData::GatesOnBool(static_cast<uint32_t>(index))) {
        if (eb.StreamingLevelState(g->level) < 0) continue;   // another map's
        m_gateEpoch = eb.WorldEpoch();
        m_gateHeld.push_back(GateHeld{ index, g->level, g->target, EngineBridge::NowMs(), 0.0,
                                       WorldOrder::Get().Arrived(WorldOrder::Plot, std::to_string(index) + "=1, held") });   // v0.21.206: its real wait
        if (m_applied <= kLogLines * 10) Log("PlotSync: host bool " + std::to_string(index) + " guards " + g->target + " (run once); it waits for our own chain");
        return true;
    }
    return false;
}

void PlotSync::ProbeGateHold(const std::string& args) {
    if (args == "on" || args == "off") m_gateHoldOn = args == "on";
    if (!m_gateHoldOn) { for (GateHeld& g : m_gateHeld) g.sinceMs = -1e9; GateTick(EngineBridge::NowMs()); }
    Log(std::string("PlotSync: gatehold ") + (m_gateHoldOn ? "on" : "off") + ", " + std::to_string(m_gateHeld.size()) + " held");
}

void PlotSync::ReleaseGates(const std::string& opPath) {
    const std::string op = LevelData::Lower(opPath);
    for (GateHeld& g : m_gateHeld) if (op.rfind(LevelData::Lower(g.level) + ".", 0) == 0) g.sinceMs = -1e9;
    GateTick(EngineBridge::NowMs());
}

void PlotSync::GateTick(double now) {
    if (m_gateHeld.empty()) return;
    EngineBridge& eb = EngineBridge::Get();
    UObject* table = Table();
    if (!table) return;
    if (m_gateEpoch != eb.WorldEpoch()) { m_gateHeld.clear(); return; }   // a new world asks for the whole table
    for (auto it = m_gateHeld.begin(); it != m_gateHeld.end();) {
        const bool ours = eb.GetPlotBool(it->index) == 1;
        if (!ours) {
            if (it->shownMs <= 0 && eb.StreamingLevelState(it->level) == 2) it->shownMs = now;
            if (now - it->sinceMs < 15000.0 && (it->shownMs <= 0 || now - it->shownMs < 5000.0)) { ++it; continue; }
            Parms::PlotSetBool s{ it->index, 1u, 0u, 0u };
            if (eb.Call(table, "SetBool", "BioGlobalVariableTable", &s)) ++m_applied; else ++m_rejected;
        }
        if (m_applied <= kLogLines * 10) Log("PlotSync: host bool " + std::to_string(it->index) + (ours ? ": our own chain set it, " : " applied here: our own chain didn't run, ") +
                                             (it->sinceMs < 0 ? std::string("released early (its spawner is started for the host)")
                                                              : std::to_string(static_cast<int>(now - it->sinceMs)) + " ms after the host's came"));
        WorldOrder::Get().Applied(it->order);   // v0.21.206
        it = m_gateHeld.erase(it);
    }
}

void PlotSync::Apply(const PlotDeltaPacket& p) {
    EngineBridge& eb = EngineBridge::Get();
    UObject* table = Table();
    if (!table || !GameState::Get().Settings().plotSync.load()) return;
    const int count = std::min<int>(p.count, kMaxPlotEntries);
    if (p.kind == PlotKind::Bool) WorldOrder::Get().Applied(WorldOrder::Get().Arrived(WorldOrder::Plot, BoolNames(p)));   // v0.21.205
    for (int i = 0; i < count; ++i) {
        const PlotEntry& e = p.entries[i];
        if (e.index < 0) { ++m_rejected; continue; }
        if (p.kind == PlotKind::Int && PerPlayerInt(e.index)) continue;   // v0.18.4 (S4.5): an older host sends them
        if (m_guard) m_guardHost.insert((static_cast<int64_t>(p.kind) << 32) | static_cast<uint32_t>(e.index));   // v0.18.2
        bool ok = false;
        if (p.kind == PlotKind::Bool) {
            if (e.value && HoldForGate(e.index)) continue;   // v0.21.150
            if (!e.value) m_gateHeld.erase(std::remove_if(m_gateHeld.begin(), m_gateHeld.end(), [&e](const GateHeld& g) { return g.index == e.index; }), m_gateHeld.end());
            Parms::PlotSetBool s{ e.index, e.value ? 1u : 0u, 0u, 0u };
            ok = eb.Call(table, "SetBool", "BioGlobalVariableTable", &s);
        } else if (p.kind == PlotKind::Int) {
            Parms::PlotSetInt s{ e.index, e.value, 1u };
            ok = eb.Call(table, "SetInt", "BioGlobalVariableTable", &s);
        } else if (p.kind == PlotKind::Float) {
            Parms::PlotSetFloat s{ e.index, 0.0f, 1u };
            memcpy(&s.fValue, &e.value, sizeof(float));
            ok = eb.Call(table, "SetFloat", "BioGlobalVariableTable", &s);
        }
        if (ok) ++m_applied; else ++m_rejected;
        if (m_applied <= kLogLines && count <= 4)
            Log("PlotSync: host " + std::string(p.kind == PlotKind::Bool ? "bool " : p.kind == PlotKind::Int ? "int " : "float ") +
                std::to_string(e.index) + " applied here");
    }
    if (count > 4 && m_applied <= kLogLines) Log("PlotSync: applied " + std::to_string(count) + " plot values from the host");
}

// Full resync: write the words straight into our bool array where it is long enough; bits beyond it
// go through SetBool (which grows the array).
void PlotSync::ApplyWords(const PlotBoolWordsPacket& p) {
    EngineBridge& eb = EngineBridge::Get();
    UObject* table = Table();
    if (!table || !GameState::Get().Settings().plotSync.load()) return;
    m_gateHeld.clear();                         // v0.21.150: the whole table comes
    auto& bools = Field<TArray<uint32_t>>(table, GlobalVars_BoolVariables);
    const int count = std::min<int>(p.count, kMaxPlotWords);
    int changed = 0;
    for (int i = 0; i < count; ++i) {
        const int w = p.firstWord + i;
        if (m_guard) m_guardHost.insert((static_cast<int64_t>(9) << 32) | static_cast<uint32_t>(w));   // v0.18.2: a whole word
        if (bools.Data && w < bools.Count) {
            if (bools.Data[w] != p.words[i]) { bools.Data[w] = p.words[i]; ++changed; }
            continue;
        }
        for (int b = 0; b < 32; ++b) {
            if (!((p.words[i] >> b) & 1u)) continue;
            Parms::PlotSetBool s{ w * 32 + b, 1u, 0u, 0u };
            eb.Call(table, "SetBool", "BioGlobalVariableTable", &s);
            ++changed;
        }
    }
    m_applied += static_cast<uint32_t>(changed);
    if (changed) Log("PlotSync: host bool words " + std::to_string(p.firstWord) + ".." + std::to_string(p.firstWord + count - 1) +
                     ": " + std::to_string(changed) + " changed here");
}

void PlotSync::ProbeStatus() {
    UObject* table = Table();
    if (!table) { Log("PlotSync: no plot table"); return; }
    auto& bools = Field<TArray<uint32_t>>(table, GlobalVars_BoolVariables);
    std::unordered_map<int32_t, int32_t> ints, floats;
    ReadMap(table, GlobalVars_IntVariables, ints);
    ReadMap(table, GlobalVars_FloatVariables, floats);
    Log("PlotSync: " + std::to_string(bools.Count * 32) + " bools, " + std::to_string(ints.size()) + " int slots, " +
        std::to_string(floats.size()) + " float slots; sent " + std::to_string(m_sent) + ", applied " + std::to_string(m_applied) +
        ", rejected " + std::to_string(m_rejected));
}

void PlotSync::ProbeSet(const std::string& args) {
    std::istringstream in(args);
    std::string kind;
    int32_t index = -1;
    double value = 0;
    in >> kind >> index >> value;
    UObject* table = Table();
    EngineBridge& eb = EngineBridge::Get();
    if (!table || index < 0) { Log("PlotSync: plotset bool|int|float <index> <value>"); return; }
    if (kind == "bool") { Parms::PlotSetBool s{ index, value != 0 ? 1u : 0u, 0u, 0u }; eb.Call(table, "SetBool", "BioGlobalVariableTable", &s); }
    else if (kind == "int") { Parms::PlotSetInt s{ index, static_cast<int32_t>(value), 1u }; eb.Call(table, "SetInt", "BioGlobalVariableTable", &s); }
    else if (kind == "float") { Parms::PlotSetFloat s{ index, static_cast<float>(value), 1u }; eb.Call(table, "SetFloat", "BioGlobalVariableTable", &s); }
    else { Log("PlotSync: plotset bool|int|float <index> <value>"); return; }
    Log("PlotSync: plotset " + kind + " " + std::to_string(index) + " = " + std::to_string(value) + " (our own table)");
}

} // namespace ME3Coop

namespace ME3Coop {

// v0.10.0 (stage 6, shops research): every local plot change for a while, with or without a session.
void PlotSync::ProbeWatch(const std::string& args) {
    const double secs = args.empty() ? 60.0 : std::max(1.0, std::min(600.0, std::atof(args.c_str())));
    UObject* table = Table();
    if (!table) { Log("PlotSync: plotwatch: no plot table"); return; }
    auto& bools = Field<TArray<uint32_t>>(table, GlobalVars_BoolVariables);
    const int n = (bools.Data && bools.Count > 0) ? std::min(bools.Count, kMaxWords) : 0;
    m_watchWords.assign(bools.Data, bools.Data + n);
    ReadMap(table, GlobalVars_IntVariables, m_watchInts);
    ReadMap(table, GlobalVars_FloatVariables, m_watchFloats);
    m_watchUntilMs = EngineBridge::NowMs() + secs * 1000.0;
    Log("PlotSync: plotwatch for " + std::to_string(static_cast<int>(secs)) + " s (buy something, finish a quest step ...)");
}

void PlotSync::WatchTick(double now) {
    if (m_watchUntilMs <= 0 || now < m_watchNextMs) return;
    m_watchNextMs = now + 250.0;
    if (now >= m_watchUntilMs) { m_watchUntilMs = 0; Log("PlotSync: plotwatch done"); return; }
    UObject* table = Table();
    if (!table) return;
    auto& bools = Field<TArray<uint32_t>>(table, GlobalVars_BoolVariables);
    const int n = (bools.Data && bools.Count > 0) ? std::min(bools.Count, kMaxWords) : 0;
    for (int w = 0; w < n; ++w) {
        const uint32_t was = w < static_cast<int>(m_watchWords.size()) ? m_watchWords[w] : 0;
        if (bools.Data[w] == was) continue;
        for (int b = 0; b < 32; ++b)
            if (((bools.Data[w] ^ was) >> b) & 1u)
                Log("PlotSync: plotwatch bool " + std::to_string(w * 32 + b) + " -> " + std::to_string((bools.Data[w] >> b) & 1u));
    }
    m_watchWords.assign(bools.Data, bools.Data + n);
    for (int kind = PlotKind::Int; kind <= PlotKind::Float; ++kind) {
        std::unordered_map<int32_t, int32_t> cur;
        ReadMap(table, kind == PlotKind::Int ? GlobalVars_IntVariables : GlobalVars_FloatVariables, cur);
        auto& base = kind == PlotKind::Int ? m_watchInts : m_watchFloats;
        for (const auto& [k, v] : cur) {
            auto it = base.find(k);
            if (it != base.end() && it->second == v) continue;
            if (!Confirm(table, static_cast<uint8_t>(kind), k, v)) continue;
            if (kind == PlotKind::Int) Log("PlotSync: plotwatch int " + std::to_string(k) + " -> " + std::to_string(v));
            else { float f; memcpy(&f, &v, sizeof(f)); Log("PlotSync: plotwatch float " + std::to_string(k) + " -> " + std::to_string(f)); }
        }
        base.swap(cur);
    }
}

} // namespace ME3Coop

namespace ME3Coop {

// v0.18.2 (P6.2, user decision 2026-10-19 17:45): the safety net around a client's local (group 1) hub use.
void PlotSync::BeginGuard() {
    UObject* table = Table();
    if (!table) return;
    auto& bools = Field<TArray<uint32_t>>(table, GlobalVars_BoolVariables);
    const int n = (bools.Data && bools.Count > 0) ? std::min(bools.Count, kMaxWords) : 0;
    m_guardWords.assign(bools.Data, bools.Data + n);
    ReadMap(table, GlobalVars_IntVariables, m_guardInts);
    ReadMap(table, GlobalVars_FloatVariables, m_guardFloats);
    m_guardHost.clear();
    m_guard = true;
}

std::vector<std::string> PlotSync::EndGuard() {
    std::vector<std::string> out;
    if (!m_guard) return out;
    m_guard = false;
    EngineBridge& eb = EngineBridge::Get();
    UObject* table = Table();
    if (!table) return out;
    auto hostChanged = [&](int64_t kind, int32_t index) { return m_guardHost.count((kind << 32) | static_cast<uint32_t>(index)) != 0; };
    auto& bools = Field<TArray<uint32_t>>(table, GlobalVars_BoolVariables);
    const int n = (bools.Data && bools.Count > 0) ? std::min(bools.Count, kMaxWords) : 0;
    for (int w = 0; w < n; ++w) {
        const uint32_t was = w < static_cast<int>(m_guardWords.size()) ? m_guardWords[w] : 0;
        const uint32_t now = bools.Data[w];
        if (now == was || hostChanged(9, w)) continue;
        for (int b = 0; b < 32; ++b) {
            if (!(((now ^ was) >> b) & 1u)) continue;
            const int32_t index = w * 32 + b;
            if (hostChanged(PlotKind::Bool, index)) continue;
            const uint32_t back = (was >> b) & 1u;
            Parms::PlotSetBool s{ index, back, 0u, 0u };
            eb.Call(table, "SetBool", "BioGlobalVariableTable", &s);
            out.push_back("bool " + std::to_string(index) + " " + std::to_string((now >> b) & 1u) + "->" + std::to_string(back));
        }
    }
    for (int kind = PlotKind::Int; kind <= PlotKind::Float; ++kind) {
        std::unordered_map<int32_t, int32_t> cur;
        ReadMap(table, kind == PlotKind::Int ? GlobalVars_IntVariables : GlobalVars_FloatVariables, cur);
        const auto& base = kind == PlotKind::Int ? m_guardInts : m_guardFloats;
        for (const auto& [k, v] : cur) {
            auto it = base.find(k);
            if (it != base.end() && it->second == v) continue;
            if (hostChanged(kind, k) || !Confirm(table, static_cast<uint8_t>(kind), k, v)) continue;   // the host's, or a free slot
            const int32_t back = it != base.end() ? it->second : 0;
            if (kind == PlotKind::Int) {
                Parms::PlotSetInt s{ k, back, 1u };
                eb.Call(table, "SetInt", "BioGlobalVariableTable", &s);
                out.push_back("int " + std::to_string(k) + " " + std::to_string(v) + "->" + std::to_string(back));
            } else {
                Parms::PlotSetFloat s{ k, 0.0f, 1u };
                memcpy(&s.fValue, &back, sizeof(float));
                eb.Call(table, "SetFloat", "BioGlobalVariableTable", &s);
                out.push_back("float " + std::to_string(k));
            }
        }
    }
    m_guardWords.clear(); m_guardInts.clear(); m_guardFloats.clear(); m_guardHost.clear();
    return out;
}

} // namespace ME3Coop
