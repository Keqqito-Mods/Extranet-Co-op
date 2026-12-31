#include "PortKismet.hpp"
#include "EngineHook.hpp"

#include <algorithm>
#include <cctype>
#include <cstdio>
#include <cstring>

#include "Core/Log.hpp"
#include "Network/NetManager.hpp"
#include "Util/Validation.hpp"
#include "GameState.hpp"
#include "PortBorrow.hpp"
#include "PortCombat.hpp"
#include "PortGame.hpp"
#include "PortPlot.hpp"
#include "PortScenes.hpp"
#include "PortSquad.hpp"
#include "PortWorld.hpp"
#include "ClassScan.hpp"

namespace ME3Coop {

using namespace Sdk;

static constexpr int kScanSlice = 4000;              // GObjects entries per tick
static constexpr double kOutputSettleMs = 60.0;      // read which outputs fired a beat after the count rose
static constexpr double kApplyDelayMs = 150.0;       // client: give our own Kismet a moment to fire it first
static constexpr double kRetryMs = 500.0;
static constexpr double kPendingTtlMs = 20000.0;
static constexpr int kMaxLogged = 200;
static constexpr int kMaxProblemLogs = 60;
static constexpr uint8_t kWhoPlayerOnly = 0, kWhoPlayerOnlyLocal = 1, kWhoTagList = 4;

static std::string Lower(std::string s) {
    for (char& c : s) c = static_cast<char>(tolower(static_cast<unsigned char>(c)));
    return s;
}

// Events every machine fires by itself (ME3's KismetSync list): sending the host's would run them twice.
static bool IsLocalOnly(const char* cls) {
    static const char* kSkip[] = { "SeqEvent_SequenceActivated", "SeqEvent_LevelLoaded", "SeqEvent_LevelStartup", "SeqEvent_LevelBeginning",
                                   "LevelIsLive", "PersistentLevelStarted", "BioSeqEvt_ConvNode",
                                   // v0.20.75 (census WORKLIST_2026-11-07 D): each screen's own loads and screens (ME1 and ME2 names)
                                   "ForegroundStreamingDone", "BackgroundStreamingDone", "LoadingScreenClosed", "BioSeqEvt_AreaMap",
                                   "SeqEvent_PlayerSpawned", "StorageDeviceReconnected" };
    for (const char* k : kSkip) if (cls && strstr(cls, k)) return true;
#if ME_GAME == 1
    // v0.21.124 (ME1, the 25 Nov session's G8, DECISIONS b40fbc57: "co-op players see no message; only the host sees the prompt"):
    // the host's "return to the Normandy" from the Mako fires BioSeqEvt_VehicleLeaveWorld, whose chain opens the game's return prompt
    // (P2 23:19:36: the sent event fired, its game mode went GUI). The travel is the host's (clients follow its load), so it isn't sent.
    if (cls && strstr(cls, "BioSeqEvt_VehicleLeaveWorld")) return true;
#endif
#if ME_GAME == 2
    // v0.21.24 (the 26 Nov ME2 people session, A6: "players see an 'Exit to Normandy' prompt as in ME1's Mako section: suppress it
    // for clients"): ME2's is SFXSeqEvt_LeaveWorld (SFXGame #30124; SFXGameModeBase.LeaveWorld runs its CheckActivate;
    // BioD_N7Shipwreck ItemsToCollect.SequenceReference_10.Sequence_321.SFXSeqEvt_LeaveWorld_0). Both clients' games went to GUI
    // mode within 1 s of the host's at 21:39:28. The travel is the host's (clients follow its load), so it isn't sent.
    if (cls && strstr(cls, "SFXSeqEvt_LeaveWorld")) return true;
#endif
    return false;
}

// v0.20.75 (census WORKLIST_2026-11-07 A1): events a client's own action fires (a placeable used, a skill game won or lost, its
// shot): its copy fires here and the host is asked to fire its own (KismetUseRequest kUseFlagDamage, ME3 v0.18.74's flag)
static bool IsOwnAsk(const char* cls) {
    // v0.21.2 (ME2 people session 13 Nov, A1: research a co-op player's own Hammerhead mined never counted on the host): ME2's
    // SFXVehicleHover fires a node's SFXSeqEvt_VehicleMiningSuccess script to script (CheckActivate in SFXVehicleHover's tick, SFXGame.txt ~line 213670), in our world only
    static const char* kAsk[] = { "BioSeqEvt_ArtPlaceableUsed", "BioSeqEvt_ArtPlaceableSkillGameSuccess", "BioSeqEvt_ArtPlaceableSkillGameFailed",
                                  "BioSeqEvt_TakeDamage", "SeqEvent_TakeDamage", "SFXSeqEvt_VehicleMiningSuccess" };
    for (const char* k : kAsk) if (cls && strcmp(cls, k) == 0) return true;
    return false;
}
// v0.21.7 (me2-qa 001400: node 0 was mined, but "stays ours: a personal screen (point of interest SFXMiningNode_0)"): an
// SFXMiningNode is an SFXPointOfInterest, which PersonalOf counts as a personal screen; a mined node is the party's research
static bool IsSharedFind(const char* cls) { return cls && std::strcmp(cls, "SFXSeqEvt_VehicleMiningSuccess") == 0; }
// A2: events only the host's own action should fire (its press, its physics, its view): a client's copy is switched off in missions
static bool IsHostOnly(const char* cls) {
    static const char* kHost[] = { "BioSeqEvt_PlayerInput", "SeqEvent_RigidBodyCollision", "BioSeqEvt_OnLookingAt" };
    for (const char* k : kHost) if (cls && strcmp(cls, k) == 0) return true;
    return false;
}

PortKismet& PortKismet::Get() {
    static PortKismet instance;
    return instance;
}

void PortKismet::Initialize() {
    NetManager& net = NetManager::Get();
    net.RegisterHandler(PacketType::KismetEventFired, [this](uint8_t, const uint8_t* d, size_t) {
        if (!NetManager::Get().IsClient() || !GameState::Get().Settings().kismetSync.load()) return;
        KismetEventPacket p; memcpy(&p, d, sizeof(p));
        p.path[kMaxKismetPath - 1] = 0;
        p.originator[kMaxKismetPath - 1] = 0;
        const double now = EngineBridge::NowMs();
#if ME_GAME == 2
        if (SafeString(p.originator) == kGateShutMark) {   // v0.21.250
            if (m_shutGates.size() < 64) m_shutGates.push_back({ SafeString(p.path), now, now });
            return;
        }
#endif
        m_pending.push_back({ p, now, now + kApplyDelayMs, 0 });
        if (m_pending.size() > 2048) m_pending.erase(m_pending.begin());
    });
    net.RegisterHandler(PacketType::KismetUseRequest, [this](uint8_t slot, const uint8_t* d, size_t) {
        if (!NetManager::Get().IsHost()) return;
        KismetUseRequestPacket p; memcpy(&p, d, sizeof(p));
        p.path[kMaxKismetPath - 1] = 0;
        p.originator[kMaxKismetPath - 1] = 0;
        HandleUseRequest(slot, p);
    });
    net.RegisterHandler(PacketType::HubUseResult, [this](uint8_t, const uint8_t* d, size_t) {   // v0.19.12 (Track 3 item 3)
        if (!NetManager::Get().IsClient()) return;
        HubUseResultPacket p; memcpy(&p, d, sizeof(p));
        p.what[kMaxHubUseWhat - 1] = 0;
        HubHandleResult(p);
    });
}

void PortKismet::OnSessionEnded() {
    if (m_epoch == EngineBridge::Get().WorldEpoch()) {
        TouchBlock(false); HubRestore("the session ended"); LockerBlockTick(false); HostOnlyBlockTick(false);
#if ME_GAME == 1
        AwayUseTick(false);   // v0.21.385
#endif
        int restored = 0;   // v0.20.87: the touches we slowed
        for (auto& e : m_events)
            if (e.savedRetrigger >= 0.0f && e.evt && Alive(e)) { Field<float>(e.evt, SeqEvent_ReTriggerDelay) = e.savedRetrigger; e.savedRetrigger = -1.0f; ++restored; }
        if (restored) Log("PortKismet: " + std::to_string(restored) + " slowed touch event(s) back to their own retrigger delay");
    }
    m_pending.clear();
#if ME_GAME == 1
    m_noSquadSinceMs = 0; m_noSquadStage = 0;
#endif
    m_hostAsks.clear();
#if ME_GAME == 1
    m_heldUses.clear();
#endif
    m_hostBusy.clear();
    m_hubPrompt = HubPromptState{};
    m_hubWaiting = false;
    m_hubWaitLine.clear();
}

void PortKismet::ResetWorld() {
    m_events.clear();
    m_byPtr.clear();
    m_byHash.clear();
    m_pending.clear();
#if ME_GAME == 1
    m_noSquadSinceMs = 0; m_noSquadStage = 0;
    m_lastMissionMs = 0;
#endif
#if ME_GAME == 2
    m_shutGates.clear();
#endif
    m_hostAsks.clear();
#if ME_GAME == 1
    m_heldUses.clear();
#endif
    m_hostBusy.clear();
    m_cursor = 0;
    m_fullPass = false;
    m_logged = m_problemLogs = m_dupLogs = 0;
    m_dupSaid.clear();
    m_dupRan.clear();
    m_answers.clear();
    m_touchBlocked = 0;
    m_hubBlockedCount = m_hubLogs = m_hubPressLogs = 0;   // v0.19.12: the old world's events are gone with it
    m_lockerBlocked = 0;
    m_hostOnlyBlocked = 0;
    m_ownAskLogs = 0;
    m_hubPrompt = HubPromptState{};
    m_hubNextSortMs = m_hubNextGuardMs = 0;
}

bool PortKismet::Alive(const Entry& e) const {
    EngineBridge& eb = EngineBridge::Get();
    TArray<UObject*>* objs = eb.GObjects();
    if (!objs || e.gobjIndex < 0 || e.gobjIndex >= objs->Count || objs->Data[e.gobjIndex] != e.evt) return false;
    return !eb.IsPendingKill(e.evt) && eb.IsA(e.evt, m_seqEventClass);
}

void PortKismet::Snapshot(Entry& e) const {
    e.downstream.clear();
    e.targetCounts.clear();
    auto& outs = Field<TArray<uint8_t>>(e.evt, SeqOp_OutputLinks);
    if (!outs.Data || outs.Count <= 0 || outs.Count > 32) return;
    for (int i = 0; i < outs.Count; ++i) {
        auto& targets = Field<TArray<uint8_t>>(outs.Data + static_cast<size_t>(i) * SeqOutputLink_Stride, SeqOutputLink_Links);
        int32_t sum = 0;
        for (int k = 0; targets.Data && k < targets.Count && k < 64; ++k) {
            UObject* op = Field<UObject*>(targets.Data + static_cast<size_t>(k) * SeqOutputInputLink_Stride, SeqOutputInputLink_LinkedOp);
            const bool ok = op && IsValidReadPtr(op, SeqOp_ActivateCount + 4);
            if (ok) sum += Field<int32_t>(op, SeqOp_ActivateCount);
            // v0.21.197 (me2-qa 003682: BioD_PtyMtL_410Gunship's SeqEvent_Death_0 had fired, but its output 'only looked fired'): the
            // engine doesn't count a run of an op that is already bActive (MassEffect2.exe+0x72619f, MassEffect1.exe+0x51cd5f), as a CombatController is all
            // through its fight, so an op that runs at the snapshot proves nothing by standing still: not judged (-1)
            e.targetCounts.push_back(ok && !(Field<uint32_t>(op, SeqOp_Flags) & SeqOp_bActive) ? Field<int32_t>(op, SeqOp_ActivateCount) : -1);
        }
        e.downstream.push_back(sum);
    }
}

uint32_t PortKismet::FiredOutputs(const Entry& e) const {
    Entry now = e;
    Snapshot(now);
    uint32_t mask = 0;
    for (size_t i = 0; i < now.downstream.size() && i < e.downstream.size() && i < 32; ++i)
        if (now.downstream[i] > e.downstream[i]) mask |= 1u << i;
    const uint32_t unfired = mask ? mask & UnfiredOutputs(e, now) : 0;
    if (unfired) {
        static int s_logs = 0;
        if (s_logs < 40) {
            ++s_logs;
            char line[128];
            snprintf(line, sizeof(line), ": outputs 0x%X only looked fired (another chain ran one of their ops); left out", unfired);
            Log("PortKismet: " + e.path + line);
        }
    }
    return mask & ~unfired;
}

// ME2 v0.21.194 (me2-qa 003660/003665: the client alone played twrli1_loginplease): the snapshot is as old as the event's last run,
// so an op that another chain ran meanwhile made an output look fired. BioD_Exp1Lvl1_370OfficeAirlk's door event leads on output 3
// (UsedWhenPlotLocked) to the talk and to SeqAct_SetBool_0; the terminal's use runs SetBool_0 too, and the door's next run was sent as
// outputs 0x8. The engine raises ActivateCount each time it starts an op that isn't bActive (USequence::ExecuteActiveOps,
// MassEffect2.exe+0x726198..0x7261ae), so an output with a linked action or condition that is idle and whose count stands still did
// not fire. Not judged: disabled or delayed links, ops still running, sub-sequences (their inner events run instead).
// ME1 from v0.21.310: its engine counts the same way (MassEffect1.exe+0x51cd57..0x51cd6e; the link delays read at +0x51cf51/57).
uint32_t PortKismet::UnfiredOutputs(const Entry& e, const Entry& now) const {
    if (now.targetCounts.size() != e.targetCounts.size()) return 0;
    EngineBridge& eb = EngineBridge::Get();
    auto& outs = Field<TArray<uint8_t>>(e.evt, SeqOp_OutputLinks);
    if (!outs.Data || outs.Count <= 0 || outs.Count > 32) return 0;
    uint32_t mask = 0;
    size_t n = 0;
    for (int i = 0; i < outs.Count; ++i) {
        uint8_t* out = outs.Data + static_cast<size_t>(i) * SeqOutputLink_Stride;
        const bool plain = !(Field<uint32_t>(out, SeqOutputLink_Flags) & SeqOutputLink_bDisabled) && Field<float>(out, SeqOutputLink_ActivateDelay) <= 0.0f;
        auto& targets = Field<TArray<uint8_t>>(out, SeqOutputLink_Links);
        for (int k = 0; targets.Data && k < targets.Count && k < 64; ++k, ++n) {
            if (n >= now.targetCounts.size()) return 0;
            if (!plain || (mask & (1u << i)) || e.targetCounts[n] < 0 || now.targetCounts[n] < 0 || now.targetCounts[n] != e.targetCounts[n]) continue;
            uint8_t* link = targets.Data + static_cast<size_t>(k) * SeqOutputInputLink_Stride;
            UObject* op = Field<UObject*>(link, SeqOutputInputLink_LinkedOp);
            if (!eb.IsLiveObject(op) || (!eb.IsA(op, "SequenceAction") && !eb.IsA(op, "SequenceCondition"))) continue;
            if (Field<uint32_t>(op, SeqOp_Flags) & SeqOp_bActive) continue;
            const int32_t in = Field<int32_t>(link, SeqOutputInputLink_InputLinkIdx);
            auto& ins = Field<TArray<uint8_t>>(op, SeqOp_InputLinks);
            if (!ins.Data || in < 0 || in >= ins.Count) continue;
            uint8_t* il = ins.Data + static_cast<size_t>(in) * SeqInputLink_Stride;
            if ((Field<uint32_t>(il, SeqInputLink_Flags) & SeqInputLink_bDisabled) || Field<float>(il, SeqInputLink_ActivateDelay) > 0.0f) continue;
            mask |= 1u << i;
        }
    }
    return mask;
}

// ME2 v0.21.194: no output seen firing and every linked one surely unfired: the event ran an output nothing hangs on (a touch's
// UnTouched, a door's plain use). It is sent as that output; a mask of 0 makes the client run output 0, which the host didn't
// (003665: Baria_Frontiers.SeqEvent_Touch_4's UnTouched, sent as 0x0, ran its Touched again on the client).
uint32_t PortKismet::SilentOutput(const Entry& e) const {
    Entry now = e;
    Snapshot(now);
    const uint32_t unfired = UnfiredOutputs(e, now);
    if (!unfired) return 0;
    auto& outs = Field<TArray<uint8_t>>(e.evt, SeqOp_OutputLinks);
    uint32_t silent = 0;
    for (int i = 0; outs.Data && i < outs.Count && i < 32; ++i) {
        if (Field<TArray<uint8_t>>(outs.Data + static_cast<size_t>(i) * SeqOutputLink_Stride, SeqOutputLink_Links).Count <= 0) { if (!silent) silent = 1u << i; }
        else if (!(unfired & (1u << i))) return 0;
    }
    return silent;
}

// v0.21.281 (ME1, me1-qa 003381: Virmire JUG00 ADD_HENCHMEN.SeqEvent_Touch_0's Touched and UnTouched both lead to SequenceReference_1,
// so FiredOutputs saw both rise and the host sent outputs 0x3; the client fired both, its Sequence_235 entered and left the
// NoncombatZone at once, and its squad stayed while the host's went: the client possessed the beach Kaidan while the host puppeted the
// camp's): a touch event whose outputs 0 and 1 both read as fired and share a linked op is told apart by its TouchedList: someone in
// it now = Touched (0x1), empty = UnTouched (0x2). Other bits are kept.
uint32_t PortKismet::TouchSide(const Entry& e, uint32_t mask) const {
#if ME_GAME == 1 || ME_GAME == 2   // v0.21.162: ME2 too (me1-code's offer; LE2 TouchedList 0x148)
    if (!e.isTouch || (mask & 0x3u) != 0x3u) return mask;
    auto& outs = Field<TArray<uint8_t>>(e.evt, SeqOp_OutputLinks);
    if (!outs.Data || outs.Count < 2) return mask;
    auto linked = [&](int i, int k) -> UObject* {
        auto& t = Field<TArray<uint8_t>>(outs.Data + static_cast<size_t>(i) * SeqOutputLink_Stride, SeqOutputLink_Links);
        return (t.Data && k < t.Count) ? Field<UObject*>(t.Data + static_cast<size_t>(k) * SeqOutputInputLink_Stride, SeqOutputInputLink_LinkedOp) : nullptr;
    };
    auto count = [&](int i) {
        auto& t = Field<TArray<uint8_t>>(outs.Data + static_cast<size_t>(i) * SeqOutputLink_Stride, SeqOutputLink_Links);
        return t.Data ? std::min(t.Count, 64) : 0;
    };
    bool shared = false;
    for (int a = 0; a < count(0) && !shared; ++a)
        for (int b = 0; b < count(1) && !shared; ++b) shared = linked(0, a) && linked(0, a) == linked(1, b);
    if (!shared) return mask;
    const auto& touched = Field<TArray<UObject*>>(e.evt, SeqEventTouch_TouchedList);
    // v0.21.371 (me1-qa 004286: HenchmenBanter Touch_3, two in it, one left: 'someone in it' read as Touched): someone new in it = Touched, else
    // someone gone = UnTouched; the same as last time, or a first run: by whether anyone is in it
    std::vector<const void*> in;
    for (int i = 0; touched.Data && i < std::min(touched.Count, 64); ++i) in.push_back(touched.Data[i]);
    const auto has = [](const std::vector<const void*>& v, const void* o) { return std::find(v.begin(), v.end(), o) != v.end(); };
    const bool came = std::any_of(in.begin(), in.end(), [&](const void* o) { return !has(e.touchIn, o); });
    const bool left = std::any_of(e.touchIn.begin(), e.touchIn.end(), [&](const void* o) { return !has(in, o); });
    const bool inside = e.touchInKnown && !came && left ? false : !in.empty();
    const size_t before = e.touchIn.size(), nowIn = in.size();
    e.touchIn = std::move(in);
    e.touchInKnown = true;
    const uint32_t side = inside ? 0x1u : 0x2u;
    static int s_logs = 0;
    if (s_logs < 20) {
        ++s_logs;
        Log("PortKismet: " + e.path + ": Touched and UnTouched lead to the same op; " + std::to_string(nowIn) +
            " in it now (" + std::to_string(before) + " before), so this run was its " + (inside ? "Touched" : "UnTouched") + " (only that output sent)");
    }
    return (mask & ~0x3u) | side;
#else
    return mask;
#endif
}

// v0.21.367: a linked output that isn't sent and may have run all the same: its ops all ran at the snapshot already (their counts don't move
// then), or its link is delayed past our look. Said once per event; not sent, since a guess would run the wrong chain on the clients
void PortKismet::SayUnjudged(Entry& e, uint32_t mask) {
    auto& outs = Field<TArray<uint8_t>>(e.evt, SeqOp_OutputLinks);
    uint32_t running = 0, delayed = 0;
    size_t n = 0;
    for (int i = 0; outs.Data && i < outs.Count && i < 32; ++i) {
        uint8_t* out = outs.Data + static_cast<size_t>(i) * SeqOutputLink_Stride;
        const int links = std::min(std::max(Field<TArray<uint8_t>>(out, SeqOutputLink_Links).Count, 0), 64);
        bool all = links > 0;
        for (int k = 0; k < links; ++k, ++n) if (n >= e.targetCounts.size() || e.targetCounts[n] >= 0) all = false;
        if (links == 0 || (mask & (1u << i)) || (Field<uint32_t>(out, SeqOutputLink_Flags) & SeqOutputLink_bDisabled)) continue;
        if (Field<float>(out, SeqOutputLink_ActivateDelay) * 1000.0f >= m_settleMs) delayed |= 1u << i;
        else if (all) running |= 1u << i;
    }
    if (!running && !delayed) return;
    e.unjudgedSaid = true;
    static int s_logs = 0;
    if (++s_logs > 60) return;
    char line[160];
    snprintf(line, sizeof(line), ": outputs 0x%X sent; can't be judged: 0x%X (their ops were running already), 0x%X (delayed links)", mask, running, delayed);
    Log("PortKismet: " + e.path + line);
}

uint32_t PortKismet::ImpulseMask(const Entry& e) const {
    auto& outs = Field<TArray<uint8_t>>(e.evt, SeqOp_OutputLinks);
    uint32_t mask = 0;
    for (int i = 0; outs.Data && i < outs.Count && i < 32; ++i)
        if (Field<uint32_t>(outs.Data + static_cast<size_t>(i) * SeqOutputLink_Stride, SeqOutputLink_Flags) & SeqOutputLink_bHasImpulse) mask |= 1u << i;
    return mask;
}

#if ME_GAME == 2
// v0.21.284 (F4485-1, me2-qa Runt 004485: a glass pane shattered only on the screen whose player shot it). One hit fires two events of the pane
// (BioA_PtyMtL_330RoadB Glass_Asa_01_Prefab_Seq): TakeDamage_3 swaps it for a cracked one through Gate_0, TakeDamage_1 shuts Gate_0 and shatters
// the cracked one. Actor.TakeDamage runs them in the order of the actor's GeneratedEvents (Engine.txt #645); we sent them in the scan's order,
// _1 first, so on the other screen the gate was shut before _3 came. The events of one actor stand in the actor's order in our list too.
void PortKismet::OrderDamage(std::vector<Entry>& events) {
    EngineBridge& eb = EngineBridge::Get();
    std::unordered_map<UObject*, std::vector<size_t>> of;
    for (size_t i = 0; i < events.size(); ++i)
        if (events[i].isDamage && !events[i].localOnly)
            if (UObject* o = Field<UObject*>(events[i].evt, SeqEvent_Originator)) of[o].push_back(i);
    for (auto& g : of) {
        std::vector<size_t>& at = g.second;
        if (at.size() < 2 || !eb.IsLiveObject(g.first) || eb.IsPendingKill(g.first) || !eb.IsA(g.first, "Actor")) continue;
        auto& evs = Field<TArray<UObject*>>(g.first, Actor_GeneratedEvents);
        if (!evs.Data || evs.Count < 2 || evs.Count > 256) continue;
        std::vector<std::pair<int, size_t>> want;
        for (size_t i : at) want.push_back({ static_cast<int>(std::find(evs.Data, evs.Data + evs.Count, events[i].evt) - evs.Data), i });
        std::stable_sort(want.begin(), want.end(), [](const auto& a, const auto& b) { return a.first < b.first; });
        bool same = true;
        for (size_t k = 0; k < at.size(); ++k) same = same && want[k].second == at[k];
        if (same) continue;
        std::vector<Entry> moved;
        std::string names;
        for (const auto& w : want) { moved.push_back(std::move(events[w.second])); names += (names.empty() ? "" : ", ") + eb.NameWithNumber(moved.back().evt); }
        for (size_t k = 0; k < at.size(); ++k) events[at[k]] = std::move(moved[k]);
        static int s_said = 0;
        if (s_said++ < 40) Log("PortKismet: damage events of " + eb.FullPath(g.first, 12) + " go in the game's order: " + names);
    }
}
#endif

void PortKismet::ScanSlice() {
    EngineBridge& eb = EngineBridge::Get();
    TArray<UObject*>* objs = eb.GObjects();
    if (!objs || !objs->Data) return;
    if (!m_seqEventClass) m_seqEventClass = eb.FindClass("SequenceEvent");
    if (!m_seqEventClass) return;
    if (m_cursor >= objs->Count) {
        m_cursor = 0;
        m_fullPass = true;
        std::vector<Entry> keep;
        keep.reserve(m_events.size());
        for (auto& e : m_events) if (e.evt && Alive(e)) keep.push_back(std::move(e));
        m_events.swap(keep);
#if ME_GAME == 2
        OrderDamage(m_events);   // before the indexes below
#endif
        m_byPtr.clear();
        m_byHash.clear();
        for (size_t i = 0; i < m_events.size(); ++i) { m_byPtr[m_events[i].evt] = i; m_byHash.emplace(m_events[i].hash, i); }
    }
    const int end = std::min(objs->Count, m_cursor + kScanSlice);
    ClassScan events(m_seqEventClass);   // v0.21.253
    for (int i = m_cursor; i < end; ++i) {
        UObject* o = objs->Data[i];
        if (!o || !events.Is(o) || m_byPtr.count(o)) continue;
        if (strncmp(eb.Name(o), "Default__", 9) == 0) continue;
        Entry e;
        e.evt = o;
        e.gobjIndex = i;
        e.lastCount = Field<int32_t>(o, SeqEvent_TriggerCount);   // only new fires count
        // A use: SeqEvent_Used, or an NPC's BioSeqEvt_OnPlayerActivate (talking to it: BioAiController.PlayerActivate)
        e.isUsed = eb.IsA(o, "SeqEvent_Used") || eb.IsA(o, "BioSeqEvt_OnPlayerActivate");
        e.isActivate = e.isUsed && !eb.IsA(o, "SeqEvent_Used");
        // v0.20.126 (ME1 QA's 001174: the CIC console is a placeable: its use is BIOA_NOR10_03_DSG Main_Sequence.GalaxyMap
        // .BioSeqEvt_ArtPlaceableUsed_0, never sorted, so a client's press opened its own map without the helm): a placeable use
        // in a galaxy-map sequence counts as a use (sorted as the galaxy map's, switched off on clients, the press asks the helm)
        if (!e.isUsed && eb.IsA(o, "BioSeqEvt_ArtPlaceableUsed")) {
            std::string low = eb.FullPath(o, 12);
            for (char& c : low) c = static_cast<char>(tolower(static_cast<unsigned char>(c)));
            if (low.find("galaxymap") != std::string::npos) e.isUsed = true;
        }
        e.localOnly = IsLocalOnly(eb.Name(eb.ClassOf(o)));
        e.ownAsk = !e.isUsed && IsOwnAsk(eb.Name(eb.ClassOf(o)));
        e.hostOnly = IsHostOnly(eb.Name(eb.ClassOf(o)));
        e.isTouch = eb.IsA(o, "SeqEvent_Touch");
#if ME_GAME == 2
        e.leaveWorld = eb.IsA(o, "SFXSeqEvt_LeaveWorld");   // v0.21.54
        e.leaveSeen = e.lastCount;
        e.isDamage = eb.IsA(o, "SeqEvent_TakeDamage");   // v0.21.284
#endif
        e.path = eb.FullPath(o, 12);
        // v0.21.32 (ME1, the 17 Nov session's C2: "the Quasar buttons don't work, trapping the client"): Flux's Quasar game takes its
        // buttons through a BioSeqEvt_PlayerInput in BIOA_STA60_09casino_DSG's Main_Sequence.Gambling, and the host-only rule switched
        // our copy off. Since v0.21.22 that game is its user's own screen, so its input is ours
        if (e.hostOnly && e.path.find("Main_Sequence.Gambling") != std::string::npos) e.hostOnly = false;
#if ME_GAME == 1
        // v0.21.300: a timed bar's cancel key is its user's: ours works here, and the host's press isn't sent
        if (e.hostOnly && eb.IsA(o, "BioSeqEvt_PlayerInput") && SeqHasBar(Field<UObject*>(o, SeqObj_ParentSequence))) { e.hostOnly = false; e.localOnly = true; }
#endif
#if ME_GAME == 2
        // v0.21.30 (me2-qa 001900: after the host launched from BlbGtl's squad screen the client couldn't leave the pre-mission screens:
        // its Escape on Squad Weapons went back to Powers). ME2 dump BioP_BlbGtl.txt, Sequence_0.Hench_GUI_During_Map_Load:
        // SequenceActivated -> PMCheckConditional 169 -> Hench_PickSquad + Gate_0 open; SeqEvent_RemoteEvent_0 (re_henchSpawnComplete)
        // -> Gate_0 -> PMExecuteTransition 400 -> re_afterFirstHenchSelect -> Show_Squad_Level_Weapons (Powers, then Squad Weapons).
        // Every screen fires re_henchSpawnComplete itself once its own squad has spawned; the host's arrived first (23:58:44.9, "host
        // event ...Hench_GUI_During_Map_Load.SeqEvent_RemoteEvent_0 -> fired"), then ours ran the chain a second time. Never sent.
        if (!e.localOnly && eb.IsA(o, "SeqEvent_RemoteEvent") &&
            eb.FNameToString(Field<FNameRaw>(o, SeqEvtRemote_EventName)).rfind("re_henchSpawnComplete", 0) == 0) {
            e.localOnly = true;
            Log("PortKismet: " + e.path + " (re_henchSpawnComplete) fires on every screen after its own squad spawns: never sent");
        }
        // v0.21.89 (me2-qa 002299, 002416, 002481: the client's opening ran 49 s early behind our cover, then again with the host's, its
        // screen black twice). ME2 dump BioP_BlbGtl.txt, Sequence_1 (the squad setup every mission map carries): re_SpawnHenchmenFinished
        // -> FinishSequence -> SeqCond_CompareBool_0: the first one shows Powers and Squad Weapons and clears the bool, a second one ends the
        // setup (the mission's opening starts). BioP_Global fires it on every screen once its own squad has spawned; in those three runs the
        // host's came first and ours was the second. The client waits for its own (ClientApplyPending). Only the setup's own copy: OmgGrA,
        // SunTlA and ShpCr2 (Breathers) use the same event for their story.
        const size_t dot = e.path.rfind('.');
        const size_t up = dot == std::string::npos || dot == 0 ? std::string::npos : e.path.rfind('.', dot - 1);
        if (up != std::string::npos && e.path.rfind("BioP_", 0) == 0 && eb.IsA(o, "SeqEvent_RemoteEvent") &&
            (e.path.compare(up + 1, 9, "Sequence_") == 0 || e.path.compare(up + 1, 13, "REF_Henchmen_") == 0) &&
            eb.FNameToString(Field<FNameRaw>(o, SeqEvtRemote_EventName)).rfind("re_SpawnHenchmenFinished", 0) == 0)
            e.squadSpawned = true;
#endif
        e.hash = Fnv1a32(e.path.c_str());
        Snapshot(e);
        m_byPtr[o] = m_events.size();
        m_byHash.emplace(e.hash, m_events.size());
        m_events.push_back(std::move(e));
    }
    m_cursor = end;
}

// What personal screen a use opens: the class names of the ops it starts (up to three links on). A store, bench,
// locker, research terminal, galaxy map, hacking game or squad screen is the user's alone.
// v0.21.52 (ME1, the 23 Nov session's C2: the Quasar screen stuck open with no exit): the host's own use of a Quasar machine is a
// BioSeqEvt_ArtPlaceableUsed (an own-ask class, not a use), so the personal-screen test never ran for it: the host sent it and the
// client fired it into its own running Quasar game (Player 2 19:54:47, BIOA_STA60_09casino_DSG Main_Sequence
// .BioSeqEvt_ArtPlaceableUsed_0, Originator BioInert_3 tag placu_lowStakesQuasar_0). A Quasar machine's events are personal
// whatever their class.
static bool QuasarOrigin(UObject* evt) {
    EngineBridge& eb = EngineBridge::Get();
    UObject* orig = evt ? Field<UObject*>(evt, SeqEvent_Originator) : nullptr;
    if (!orig || !eb.IsLiveObject(orig) || !eb.IsA(orig, "Actor")) return false;
    std::string tag = eb.FNameToString(Field<FNameRaw>(orig, Actor_Tag));
    for (char& c : tag) c = static_cast<char>(tolower(static_cast<unsigned char>(c)));
    return tag.find("quasar") != std::string::npos;
}

// v0.21.381 (ME1, G8 of the user's session of 27 Dec: the host read a sign on the Citadel and its text came up on the client): a placeable's use
// that leads to nothing but messages (BIOA_STA60_00_DSG SignPosts: ArtPlaceableUsed_12 -> ShowMessage_0, no more) is its reader's own.
static bool SignUse(UObject* evt) {
#if ME_GAME == 1
    EngineBridge& eb = EngineBridge::Get();
    if (!evt || !eb.IsLiveObject(evt) || !eb.IsA(evt, "BioSeqEvt_ArtPlaceableUsed")) return false;
    auto linked = [&](UObject* op, std::vector<UObject*>& to) {
        auto& outs = Field<TArray<uint8_t>>(op, SeqOp_OutputLinks);
        for (int i = 0; outs.Data && i < outs.Count && i < 16; ++i) {
            auto& t = Field<TArray<uint8_t>>(outs.Data + static_cast<size_t>(i) * SeqOutputLink_Stride, SeqOutputLink_Links);
            for (int k = 0; t.Data && k < t.Count && k < 16; ++k)
                if (UObject* n = Field<UObject*>(t.Data + static_cast<size_t>(k) * SeqOutputInputLink_Stride, SeqOutputInputLink_LinkedOp)) to.push_back(n);
        }
    };
    std::vector<UObject*> first, more;
    linked(evt, first);
    for (UObject* op : first) {
        if (!eb.IsLiveObject(op) || !eb.IsA(op, "BioSeqAct_ShowMessage")) return false;
        linked(op, more);
    }
    return !first.empty() && more.empty();
#else
    (void)evt;
    return false;
#endif
}

// v0.21.24 (ME2, E1 of the 26 Nov people session; see PersonalOf): walks the use's chain six steps (into sub-sequences and remote
// events, HubChainNext). A message shown (BioSeqAct_ShowMessage: a datapad, a note, a clue) keeps it the reader's; else the first
// story op found (dump scan: the Collector ship's console reaches its talk only through SeqAct_ActivateRemoteEvent) makes it the host's.
// (v0.21.25: ten steps, out of a finished sub-sequence too.)
bool PortKismet::PoiStartsStory(Entry& e) {
    EngineBridge& eb = EngineBridge::Get();
    // AwardTreasure (E3 of the same session: "collected salvage isn't synced"): the Collector ship's TREASURE uses are SeqEvent_Used
    // AttachDups on a point of interest, and each screen ran its own BioSeqAct_AwardTreasure; a find is the party's, so the host's
    static const char* kStory[] = { "StartConversation", "SeqAct_Interp", "ActivateRemoteEvent", "SetStreamingState", "SaveGame",
                                    "SeqAct_Teleport", "AwardTreasure",
                                    // v0.21.26 (me2-qa 001868, V225-1): 130TurnIntoHusk's salvage awards a resource inside Sequence_4543
                                    // (Used_4 #7365 -> CompareBool_0/2/1 -> SFXSeqAct_AwardResource_2 #7554, seven steps)
                                    "AwardResource" };
    e.poiStory.clear();
    std::string story;
    std::vector<UObject*> frontier{ e.evt }, seen{ e.evt };
    // v0.21.25 (me2-qa 001862, V224-6: BioD_ShpCr2_130TurnIntoHusk TREASURE.SequenceReference_2.Sequence_4543 ends in
    // SeqAct_FinishSequence (#7224/7225); its awards sit past the SequenceReference's own outputs, in TREASURE.Pick-up_cutscene
    // (#7374, from BioSeqAct_BlackScreen_2 #386)): a FinishSequence leads on to its sequence's outputs and, for a referenced
    // sequence, its SequenceReference's; ten steps, so the award inside the next sub-sequence is in reach
    for (int depth = 0; depth < 10 && !frontier.empty(); ++depth) {
        std::vector<UObject*> next;
        for (UObject* op : frontier) {
            std::vector<UObject*> succ;
            HubChainNext(op, succ);
            if (eb.IsA(op, "SeqAct_FinishSequence"))
                if (UObject* seq = Field<UObject*>(op, SeqObj_ParentSequence); seq && eb.IsLiveObject(seq)) {
                    HubChainNext(seq, succ);
                    if (UObject* ref = Field<UObject*>(seq, Object_Outer); ref && eb.IsLiveObject(ref) && eb.IsA(ref, "SequenceReference")) HubChainNext(ref, succ);
                }
            for (UObject* t : succ) {
                if (!t || !eb.IsLiveObject(t) || std::find(seen.begin(), seen.end(), t) != seen.end() || seen.size() > 400) continue;
                seen.push_back(t);
                const std::string cls = eb.Name(eb.ClassOf(t));
                if (cls.find("ShowMessage") != std::string::npos) return false;   // a datapad's text: the reader's
                if (story.empty()) for (const char* k : kStory) if (cls.find(k) != std::string::npos) { story = cls + " " + eb.Name(t); break; }
                next.push_back(t);
            }
        }
        frontier.swap(next);
    }
    e.poiStory = story;
    return !story.empty();
}

const std::string& PortKismet::PersonalOf(Entry& e) {
    if (e.personalKnown) return e.personal;
    e.personalKnown = true;
    static const char* kWords[] = { "store", "shop", "bench", "locker", "research", "galaxy", "planet", "skillgame", "minigame",
                                    "partyselection", "squadselect", "codex", "datapad", "upgrade", "armory", "loadout", "charrec",
                                    // v0.19.23 (docs/LE2/WORKLIST_2026-10-31 item 9): ME2's stores are BioSeqAct_ShowChoiceGUI chains in a
                                    // sub-sequence (ME2 dump BioD_OmgHub_450Market.txt: Store.SeqEvent_Used_1 -> the Sequence
                                    // Marsh_Choice_GUI_Logic_1), so a linked op's own name counts too (these words only)
                                    "choicegui", "choice_gui" };
    static const char* kNameWords[] = { "choicegui", "choice_gui" };
    EngineBridge& eb = EngineBridge::Get();
    if (SignUse(e.evt)) { e.personal = "a sign or note"; return e.personal; }   // v0.21.381
    // v0.19.36 (me2-qa 000531): a point of interest (ME2's datapads and clues, SFXPointOfInterest) is the reader's own (user
    // decision 1 Nov, docs/COORDINATOR/DECISIONS.md). v0.19.30 sorted it so only on the hub path, but an ME2 hub with the squad
    // out counts as a mission (InMission), so the client's use went to the host, which played the note too. ME1 has no such class.
    if (UObject* orig = Field<UObject*>(e.evt, SeqEvent_Originator))
        if (eb.IsLiveObject(orig) && eb.IsA(orig, "SFXPointOfInterest")) {
#if ME_GAME == 2
            // v0.21.24 (the 26 Nov ME2 people session, E1: on the Collector ship Player 2 used the command console first; "we used
            // BioD_ShpCr2_140CommandDeck...CommandRoom_Console_Conversation.SeqEvent_Used_2: a personal screen (point of interest
            // SFXPointOfInterest_11), ours alone", so EDI's talk and the chamber scenes ran on Player 2's screen only, a soft lock).
            // In ME2 nearly every use is an SFXPointOfInterest: consoles, bypass doors, elevators, hatches, talks (a scan of the
            // dump's BioD_* levels: 481 point-of-interest uses, 119 of them start a remote event). A datapad or clue shows its text
            // (BioSeqAct_ShowMessage: CitHub_420LowerSouth RP_Ish_Datapad); the user's decision of 1 Nov keeps those the reader's.
            // A use whose chain shows no message but starts the level's story (a conversation, a matinee, a remote event, a
            // streaming change, a save, a teleport) is the host's, as any mission use. Hubs keep their own sorting (HubGroupOf).
            if (!PoiStartsStory(e)) { e.personal = "point of interest " + eb.NameWithNumber(orig); return e.personal; }
            Log("PortKismet: " + e.path + " (point of interest " + eb.NameWithNumber(orig) + ") starts the level's story (" + e.poiStory +
                "): the host's, not the reader's");
            return e.personal;
#else
            e.personal = "point of interest " + eb.NameWithNumber(orig);
            return e.personal;
#endif
        }
    // v0.21.22 (ME1, the user's second fix queue item 6, me1-qa 001438: a client's use of Flux's Quasar machine opened the game on
    // the host's screen too, and the host had to press Exit): a Quasar machine (tag placu_lowStakesQuasar / placu_highStakesQuasar,
    // BIOA_STA60_09casino_DSG; its game is the Gambling sub-sequence's BioSeqAct_DUISetQuasarLayout) is its user's own
    if (UObject* orig = Field<UObject*>(e.evt, SeqEvent_Originator))
        if (eb.IsLiveObject(orig) && eb.IsA(orig, "Actor") && Lower(eb.FNameToString(Field<FNameRaw>(orig, Actor_Tag))).find("quasar") != std::string::npos) {
            e.personal = "a Quasar machine (" + eb.NameWithNumber(orig) + ")";
            return e.personal;
        }
    std::vector<UObject*> frontier{ e.evt }, seen;
    for (int depth = 0; depth < 3 && !frontier.empty() && e.personal.empty(); ++depth) {
        std::vector<UObject*> next;
        for (UObject* op : frontier) {
            auto& outs = Field<TArray<uint8_t>>(op, SeqOp_OutputLinks);
            for (int i = 0; outs.Data && i < outs.Count && i < 16; ++i) {
                auto& targets = Field<TArray<uint8_t>>(outs.Data + static_cast<size_t>(i) * SeqOutputLink_Stride, SeqOutputLink_Links);
                for (int k = 0; targets.Data && k < targets.Count && k < 16; ++k) {
                    UObject* t = Field<UObject*>(targets.Data + static_cast<size_t>(k) * SeqOutputInputLink_Stride, SeqOutputInputLink_LinkedOp);
                    if (!t || !eb.IsLiveObject(t) || std::find(seen.begin(), seen.end(), t) != seen.end()) continue;
                    seen.push_back(t);
                    const std::string cls = Lower(eb.Name(eb.ClassOf(t)));
                    for (const char* w : kWords) if (cls.find(w) != std::string::npos) { e.personal = eb.Name(eb.ClassOf(t)); break; }
                    const std::string own = Lower(eb.Name(t));
                    if (e.personal.empty()) for (const char* w : kNameWords) if (own.find(w) != std::string::npos) { e.personal = eb.Name(t); break; }
                    if (!e.personal.empty()) break;
                    next.push_back(t);
                }
                if (!e.personal.empty()) break;
            }
            if (!e.personal.empty()) break;
        }
        frontier.swap(next);
    }
    return e.personal;
}

// ---------------------------------------------------------------------------------------------------------------
void PortKismet::Tick() {
    EngineBridge& eb = EngineBridge::Get();
    m_pathMemo.clear();   // v0.21.254
    if (eb.WorldEpoch() != m_epoch) { m_epoch = eb.WorldEpoch(); ResetWorld(); m_ownUse = OwnUseCheck{}; }
    NetManager& net = NetManager::Get();
    const bool enabled = GameState::Get().Settings().kismetSync.load();
    const bool active = m_watch || (enabled && net.IsActive());
    if (m_touchBlocked && (!active || !net.IsClient() || !TouchesOff())) TouchBlock(false);
    if (!active || !eb.InGame() || !eb.WorldSettled()) { if (m_hubBlockedCount && !net.IsActive()) HubRestore("no session"); return; }
    if (!m_watch && !eb.InMission()) {   // v0.19.12 (Track 3 item 3): hubs sort their uses
        if (m_hostOnlyBlocked) HostOnlyBlockTick(false);   // v0.20.75: the host's fires are sent in missions only
        if (HubActive()) { ScanSlice(); HubTick(EngineBridge::NowMs()); }
        else if (m_hubBlockedCount) HubRestore("hub uses are all local now (setting hubUseMode)");
#if ME_GAME == 1
        // v0.21.311 (me1-qa 003707: Virmire's camp turned into a hub 38 ms after the host left the Mako, before Kirrahe's touch and
        // ADD_HENCHMEN's second one had settled for their send; 290 ms in 003441, where both went out): in the same world the host
        // still sends what fires in the first second of a hub
        if (net.IsHost() && m_lastMissionMs > 0) {
            const double hubNow = EngineBridge::NowMs();
            if (hubNow - m_lastMissionMs < 1000.0) HostPoll(hubNow, true);
            else m_lastMissionMs = 0;
        }
        ClientNoSquadTick(EngineBridge::NowMs());   // v0.21.302
#endif
        return;
    }
    ScanSlice();
    const double now = EngineBridge::NowMs();
#if ME_GAME == 1
    if (m_noSquadStage) Log("PortKismet: our mission squad is here; the rest of the host's events follow as usual");
    m_noSquadSinceMs = 0; m_noSquadStage = 0;
    m_lastMissionMs = now;
#endif
    if (net.IsClient()) {
        if (const void* p = PortSquad::Get().PossessedPawn(); p != m_touchPawn) { m_touchPawn = p; m_touchNextMs = 0; }   // v0.21.370: at once
        if (now >= m_touchNextMs) { m_touchNextMs = now + 500.0; OwnTouchLog(); TouchBlock(TouchesOff() && GameState::Get().Settings().hostOnlyTriggers.load()); }
        ClientApplyPending(now);
#if ME_GAME == 2
        ClientShutGates(now);
#endif
        ClientReportUses(now);
#if ME_GAME == 1
        BarTick(now);
#endif
        OwnUseTick(now);
    } else {
        HostPoll(now);
#if ME_GAME == 1
        BarTick(now);
#endif
        HostRetryAsks(now);
        OwnUseTick(now);
    }
#if ME_GAME == 1
    // v0.20.28 (ME1 QA's 000632): ME1 counts the Citadel, Port Hanshan and every place a squad follows as a mission, and a
    // client's NPC talk there played on its own game only (its own wheel and plot; the host refused its late copy). Story
    // talks are now sorted as in hubs: off on clients, a Use press asks the host player, who plays it with Shepard.
    if (!m_watch) {
        if (HubActive()) { if (net.IsClient()) HubClientTick(now, true); else if (net.IsHost()) HubHostTick(now); }
        else if (m_hubBlockedCount) HubRestore("hub uses are all local now (setting hubUseMode)");
    }
#endif
}

// v0.21.370 (E4278-1): PortPlot asks before it sends or takes plot values
bool PortKismet::HostSettling() {
    for (auto& e : m_events)
        if (e.evt && !e.localOnly && Alive(e) && (e.pendingSinceMs > 0 || Field<int32_t>(e.evt, SeqEvent_TriggerCount) > e.lastCount)) return true;
    return false;
}
bool PortKismet::EventWaitsFrom(double ms) const {
    for (const auto& pd : m_pending) if (pd.firstMs <= ms && ms - pd.firstMs < 1000.0) return true;
    return false;
}

// Host (and the kismetwatch probe): a count that rose is sent once its outputs have run.
void PortKismet::HostPoll(double now, bool hubJustBegan) {
    EngineBridge& eb = EngineBridge::Get();
    NetManager& net = NetManager::Get();
    const bool send = net.IsHost() && net.ConnectedClientCount() > 0 && (eb.InMission() || hubJustBegan);
    for (auto& e : m_events) {
        if (!e.evt || !Alive(e)) { e.evt = nullptr; continue; }
        const int32_t c = Field<int32_t>(e.evt, SeqEvent_TriggerCount);
        if (c < e.lastCount) { e.lastCount = c; Snapshot(e); continue; }
        if (c > e.lastCount && e.pendingSinceMs <= 0) { e.pendingSinceMs = now; e.pendingCount = c; e.impulseMask = ImpulseMask(e); }
        // v0.20.87 (the 8 Nov session, problem 6: the host's game stopped in Flux while HenchBanterZone.SeqEvent_Touch_1 fired about
        // 20 times a second, touch and untouch in turn, each run starting its banter chain): a touch firing more than 5 times in a
        // second gets a 1 s ReTriggerDelay, so the game itself stops running it faster (put back at the session's end)
        if (e.isTouch && c > e.lastCount) {
            if (now - e.rateWindowMs > 1000.0) { e.rateWindowMs = now; e.rateCount = 0; }
            e.rateCount += c - std::max(e.lastCount, e.rateSeen);
            e.rateSeen = c;
            float& delay = Field<float>(e.evt, SeqEvent_ReTriggerDelay);
            if (e.rateCount > 5 && e.savedRetrigger < 0.0f && delay < 1.0f) {
                e.savedRetrigger = delay;
                delay = 1.0f;
                char line[96];
                snprintf(line, sizeof(line), " fired %d times within a second (count %d): retrigger delay 1 s now (was %.2f s)", e.rateCount, c, e.savedRetrigger);
                Log("PortKismet: " + e.path + line);
            }
        }
        if (e.pendingSinceMs <= 0 || now - e.pendingSinceMs < m_settleMs) continue;
        uint32_t mask = TouchSide(e, e.impulseMask | FiredOutputs(e));   // v0.21.281 (ME1)
        if (!mask) mask = SilentOutput(e);   // ME2 v0.21.194, ME1 v0.21.310
        if (send && mask && !e.localOnly && !e.unjudgedSaid) SayUnjudged(e, mask);   // v0.21.367
        e.lastCount = std::max(c, e.pendingCount);
        e.pendingSinceMs = 0;
        Snapshot(e);
        std::string personal = (e.isUsed || QuasarOrigin(e.evt) || SignUse(e.evt)) ? PersonalOf(e) : std::string();   // v0.21.52: Quasar
        // v0.21.24 (ME2): the host's own use of a story point of interest stays unsent, as before: its clients follow its scene's ops
        // (PortScenes) and talk (PortTalk); only a client's use of one now goes to the host
        if (personal.empty() && !e.poiStory.empty()) personal = "point of interest (the host's story)";
        // v0.20.51 (the 5 Nov people session: ten of the host's BIOG_UIWorld events fired on a client in the 23 s before its crash
        // at MassEffect1.exe+0xbd82a5): the character and inventory screens' UI world is the host's own screen, never sent
        if (!e.localOnly && e.path.rfind("BIOG_UIWorld", 0) == 0) {
            e.localOnly = true;
            Log("PortKismet: " + e.path + " belongs to the host's own UI world (its squad/inventory screen): never sent");
        }
        // v0.20.68 (ME1 QA's 000868: Port Hanshan's elevator SeqEvent_Touch_0 sent 230 times in ~5 s while the party stood in it):
        // a touch that fires again with the same outputs within 1 s of its last send waits for the next second (the count it
        // carries is the newest, so a client behind fires its own once)
        // ME1 v0.21.8 (ME1 QA 001361: END70_02D's SeqEvent_RigidBodyCollision_AttachDup_3 was sent 1568 times in 6 s, every one dropped
        // on the client): a rigid-body collision event repeats like a touch, so it is held the same way
        const bool repeater = e.isTouch || e.path.find("SeqEvent_RigidBodyCollision") != std::string::npos;
        if (send && personal.empty() && !e.localOnly && repeater && mask == e.lastSentMask && now - e.lastSentMs < 1000.0) {
            if (e.repeatsHeld++ == 0) Log("PortKismet: " + e.path + " fires again within 1 s; repeats are sent at most once a second");
            continue;
        }
#if ME_GAME == 1
        if (net.IsHost() && net.IsActive() && !e.localOnly && TimedBarOf(e)) { BarStart(e, mask, now); continue; }   // v0.21.300
#endif
        if (send && personal.empty() && !e.localOnly) {
            e.lastSentMs = now;
            e.lastSentMask = mask;
            KismetEventPacket p{};
            p.triggerCount = e.lastCount;
            p.outputMask = mask;
            p.pathHash = e.hash;
            CopyToField(p.path, e.path);
            if (UObject* orig = Field<UObject*>(e.evt, SeqEvent_Originator))
                if (eb.IsLiveObject(orig) && !eb.IsPendingKill(orig)) CopyToField(p.originator, eb.FullPath(orig, 12));
            net.Broadcast(CH_WORLD, p, true);
            ++m_sent;
        }
        if (!personal.empty() && net.IsHost() && net.ConnectedClientCount() > 0) {
            // v0.19.39 (me2-qa 000545, P25-3): the host's own personal use (a clue, a datapad) is logged always (the 200-line
            // cap had run out in a long session) and checked 1.5 s and 6 s on, as a client's own
            Log("PortKismet: the host used " + e.path + ": a personal screen (" + personal + "), not sent (outputs 0x" + [&] { char b[16]; snprintf(b, sizeof(b), "%X", mask); return std::string(b); }() + ")");
            m_ownUse = OwnUseCheck{ e.path, FiredOps(e, mask), mask, now, 0 };
#if ME_GAME == 2
            if (send && !e.poiStory.empty()) HostSendShutGates(e, mask, 0xFF);
#endif
            continue;
        }
        if (m_logged < kMaxLogged && ((send && !e.localOnly) || m_watch)) {
            ++m_logged;
            char line[120];
            snprintf(line, sizeof(line), " (count %d, outputs 0x%X)%s", e.lastCount, mask, hubJustBegan ? ", in a hub's first second" : "");
            Log(std::string("PortKismet: ") + (!personal.empty() ? "kept (personal screen " + personal + ") " : e.localOnly ? "local " : send ? "sent " : "fired ") +
                e.path + line);
        }
    }
}

// ME2 v0.21.250 (F4166-1, me2-qa 004172: the host's use of Tuchanka's keystone, BioD_KroKgL Artifact_and_Streaming_and_Crater_Ambients
// .SeqEvent_Used_0, shuts Gate_0 and Gate_2, which end Grunt's "use it" reminder, a talk every 15 s; the client's copy had them open, so the
// reminder went on there and displaced the host's lines). The use stays unsent: what it starts reaches the clients by itself (remote events,
// scenes, talk, plot), and would run twice. The gates it closes by a link of its own don't, so those that are shut here now are named to the
// clients. A scan of the dump's levels: 21 such links in 10 levels, nearly all of them the end of a reminder or of radio chatter.
void PortKismet::HostTellShutGates(uint8_t slot) {
#if ME_GAME == 2
    if (!NetManager::Get().IsHost() || slot == 0 || slot >= kMaxPlayers || !EngineBridge::Get().InMission()) return;
    for (auto& e : m_events)
        if (e.isUsed && e.evt && Alive(e) && Field<int32_t>(e.evt, SeqEvent_TriggerCount) > 0 && PersonalOf(e).empty() && !e.poiStory.empty())
            HostSendShutGates(e, 0, slot);
#else
    (void)slot;
#endif
}

#if ME_GAME == 2
// mask 0 = all of its outputs; slot 0xFF = every client
void PortKismet::HostSendShutGates(const Entry& e, uint32_t mask, uint8_t slot) {
    EngineBridge& eb = EngineBridge::Get();
    std::vector<UObject*> gates;
    auto& outs = Field<TArray<uint8_t>>(e.evt, SeqOp_OutputLinks);
    for (int i = 0; outs.Data && i < outs.Count && i < 16; ++i) {
        if (mask && !(mask & (1u << i))) continue;
        auto& targets = Field<TArray<uint8_t>>(outs.Data + static_cast<size_t>(i) * SeqOutputLink_Stride, SeqOutputLink_Links);
        for (int k = 0; targets.Data && k < targets.Count && k < 32; ++k) {
            uint8_t* link = targets.Data + static_cast<size_t>(k) * SeqOutputInputLink_Stride;
            UObject* t = Field<UObject*>(link, SeqOutputInputLink_LinkedOp);
            if (Field<int32_t>(link, SeqOutputInputLink_InputLinkIdx) != Gate_InputClose || !t || !eb.IsLiveObject(t) || !eb.IsA(t, "SeqAct_Gate")) continue;
            if ((Field<uint32_t>(t, Gate_Flags) & Gate_bOpen) || std::find(gates.begin(), gates.end(), t) != gates.end()) continue;
            gates.push_back(t);
        }
    }
    std::string names;
    for (UObject* g : gates) {
        KismetEventPacket p{};
        const std::string path = eb.FullPath(g, 12);
        if (path.size() >= kMaxKismetPath) continue;
        CopyToField(p.path, path);
        CopyToField(p.originator, kGateShutMark);
        p.pathHash = Fnv1a32(p.path);
        if (slot == 0xFF) NetManager::Get().Broadcast(CH_WORLD, p, true);
        else NetManager::Get().SendToSlot(slot, CH_WORLD, p, true);
        names += (names.empty() ? "" : ", ") + eb.NameWithNumber(g);
    }
    if (!names.empty())
        Log("PortKismet: told " + (slot == 0xFF ? std::string("the clients") : PortSquad::Get().PlayerName(slot) + ", new in our world,") + " that " + e.path + " shut " + names);
}

// Client: shut them here too; one in a level not loaded yet is looked for every 2 s, for two minutes
void PortKismet::ClientShutGates(double now) {
    EngineBridge& eb = EngineBridge::Get();
    for (size_t i = 0; i < m_shutGates.size();) {
        ShutGate& g = m_shutGates[i];
        if (now < g.nextTryMs) { ++i; continue; }
        g.nextTryMs = now + 2000.0;
        UObject* op = eb.FindObjectByPath(g.path, "SeqAct_Gate");
        if (!op && now - g.firstMs < 120000.0) { ++i; continue; }
        if (op) {
            uint32_t& f = Field<uint32_t>(op, Gate_Flags);
            Log("PortKismet: " + g.path + " is shut at the host: " + ((f & Gate_bOpen) ? "shut here too now" : "shut here already"));
            f &= ~Gate_bOpen;
        } else {
            Log("PortKismet: " + g.path + " is shut at the host; not found here in 120 s");
        }
        m_shutGates.erase(m_shutGates.begin() + i);
    }
}
#endif

// v0.19.107 (ME2; ME3's "benches off for clients, the Squad menu only"; me2-qa O7-1, 000888: a client's mission weapon locker
// opened the game's own loadout screen on the client alone, listing its hidden Shepard and the host's squadmates, so a pick would
// change only its own records). A client in a session switches off the Used events whose chain runs SFXSeqAct_ChooseLoadout
// (bEnabled; restored at the session end); its squadmate's weapons are the Squad menu's Gear tab, through the host.
void PortKismet::LockerBlockTick(bool on) {
#if ME_GAME == 2
    int changed = 0;
    std::string first;
    for (auto& e : m_events) {
        if (!e.isUsed || !e.evt || !Alive(e)) continue;
        uint32_t& flags = Field<uint32_t>(e.evt, SeqEvent_Flags);
        if (!on) {
            if (e.lockerBlocked) { e.lockerBlocked = false; flags |= SeqEvent_bEnabled; ++changed; }
            continue;
        }
        if (e.lockerBlocked) { if (flags & SeqEvent_bEnabled) flags &= ~SeqEvent_bEnabled; continue; }   // Kismet may switch it on
        if (PersonalOf(e).find("ChooseLoadout") == std::string::npos || !(flags & SeqEvent_bEnabled)) continue;
        flags &= ~SeqEvent_bEnabled;
        e.lockerBlocked = true;
        ++changed;
        if (first.empty()) first = e.path;
    }
    m_lockerBlocked += on ? changed : -changed;
    if (changed)
        Log(std::string("PortKismet: ") + (on ? "weapon lockers off for us (the Squad menu's Gear tab changes our squadmate's weapons, through the host): "
                                               : "weapon lockers back on: ") + std::to_string(changed) + (first.empty() ? "" : " (" + first + ")"));
#else
    (void)on;
#endif
}

// ME2 v0.21.54 (me2-qa's automation round, A6/F4: the 26 Nov session's "players see an 'Exit to Normandy' prompt"; v0.21.24 stopped
// sending the host's SFXSeqEvt_LeaveWorld): on a client in a session, a LeaveWorld event of ours whose count rose is the game's Exit
// box opening here. Checked once a second for every LeaveWorld event of the level (the first pass says the check was reached).
void PortKismet::LeaveWorldCheck() {
#if ME_GAME == 2
    EngineBridge& eb = EngineBridge::Get();
    if (!NetManager::Get().IsHandshaken() || !eb.InMission()) return;
    for (auto& e : m_events) {
        if (!e.leaveWorld || !e.evt || !Alive(e)) continue;
        const int32_t c = Field<int32_t>(e.evt, SeqEvent_TriggerCount);
        if (c > e.leaveSeen) Log("PortKismet: " + e.path + " (SFXSeqEvt_LeaveWorld) fired on this client (count " + std::to_string(e.leaveSeen) + " -> " +
                                 std::to_string(c) + "): the game's Exit box would open here; game mode " + PortGame::ModeName(eb.CurrentGameMode()));
        COOP_EXPECT_MSG(c <= e.leaveSeen, "A6.exitbox", e.path + " fired on this client: the game's Exit box would open here");
        e.leaveSeen = c;
    }
#endif
}

// Client: our own Used events (what the squadmate we control used) are the host's to fire.
void PortKismet::ClientReportUses(double now) {
    EngineBridge& eb = EngineBridge::Get();
    NetManager& net = NetManager::Get();
    const bool send = net.IsHandshaken() && eb.InMission() && PortWorld::Get().SameMapAsHost();
    {   // v0.19.107: once a second
        static double s_lockerMs = 0;
#if ME_GAME == 1
        static double s_awayMs = 0;
        if (now - s_awayMs > 250.0) { s_awayMs = now; AwayUseTick(send); }   // v0.21.385
#endif
        if (now - s_lockerMs > 1000.0) { s_lockerMs = now; LockerBlockTick(net.IsHandshaken()); HostOnlyBlockTick(net.IsHandshaken()); LeaveWorldCheck(); }
    }
    for (auto& e : m_events) {
        if ((!e.isUsed && !e.ownAsk) || !e.evt || !Alive(e)) continue;
        const int32_t c = Field<int32_t>(e.evt, SeqEvent_TriggerCount);
        if (c < e.lastCount) { e.lastCount = c; Snapshot(e); continue; }
        if (c > e.lastCount && e.pendingSinceMs <= 0) { e.pendingSinceMs = now; e.pendingCount = c; e.impulseMask = ImpulseMask(e); }
        if (e.pendingSinceMs <= 0 || now - e.pendingSinceMs < kOutputSettleMs) continue;
        const uint32_t mask = e.impulseMask | FiredOutputs(e);
        e.lastCount = std::max(c, e.pendingCount);
        e.pendingSinceMs = 0;
        Snapshot(e);
        if (!send) continue;
#if ME_GAME == 1
        if (e.ownAsk && TimedBarOf(e)) { BarStart(e, mask, now); continue; }   // v0.21.300
#endif
        if (e.ownAsk) { AskHostOwnFire(e, mask); continue; }
        if (!PersonalOf(e).empty()) {
            if (m_logged < kMaxLogged) { ++m_logged; Log("PortKismet: we used " + e.path + ": a personal screen (" + e.personal + "), ours alone"); }
            // v0.19.38 (me2-qa 000539): what it runs here: the ops on the output links that fired, then a conversation check
            m_ownUse = OwnUseCheck{ e.path, FiredOps(e, mask), mask, now, 0 };
            continue;
        }
        KismetUseRequestPacket p{};
        p.triggerCount = e.lastCount;
        p.outputMask = mask;
        p.pathHash = e.hash;
        CopyToField(p.path, e.path);
        if (UObject* orig = Field<UObject*>(e.evt, SeqEvent_Originator))
            if (eb.IsLiveObject(orig) && !eb.IsPendingKill(orig)) CopyToField(p.originator, eb.FullPath(orig, 12));
        net.SendToHost(CH_WORLD, p, true);
        Log("PortKismet: we used " + e.path + "; asked the host to fire it");
    }
}

// v0.19.39: the ops on an event's output links that fired (all links if the mask is 0), for the own-use lines
std::string PortKismet::FiredOps(const Entry& e, uint32_t mask) {
    EngineBridge& eb = EngineBridge::Get();
    std::string ops;
    int n = 0;
    auto& outs = Field<TArray<uint8_t>>(e.evt, SeqOp_OutputLinks);
    for (int i = 0; outs.Data && i < outs.Count && i < 16; ++i) {
        if (mask && !(mask & (1u << i))) continue;
        auto& targets = Field<TArray<uint8_t>>(outs.Data + static_cast<size_t>(i) * SeqOutputLink_Stride, SeqOutputLink_Links);
        for (int k = 0; targets.Data && k < targets.Count && k < 16 && n < 6; ++k) {
            UObject* t = Field<UObject*>(targets.Data + static_cast<size_t>(k) * SeqOutputInputLink_Stride, SeqOutputInputLink_LinkedOp);
            if (!t || !eb.IsLiveObject(t)) continue;
            ops += std::string(n++ ? ", " : "") + eb.NameWithNumber(t) + " (output " + std::to_string(i) + ")";
        }
    }
    return ops.empty() ? std::string("none linked") : ops;
}

// v0.19.38 (me2-qa 000539): whether our own personal use (a clue, a datapad) played here: P25-2 saw the event fire on the
// client and nothing on screen, with no line saying what ran. 1.5 s and 6 s after it: the conversation (if any) and who we are.
void PortKismet::OwnUseTick(double now) {
    if (m_ownUse.path.empty() || m_ownUse.step >= 2 || now - m_ownUse.firedMs < (m_ownUse.step == 0 ? 1500.0 : 6000.0)) return;
    EngineBridge& eb = EngineBridge::Get();
    ++m_ownUse.step;
    char head[96];
    snprintf(head, sizeof(head), "PortKismet: our use %.1f s on (outputs 0x%X): ", (now - m_ownUse.firedMs) / 1000.0, m_ownUse.mask);
    std::string conv = "no conversation here";
    PortGame::ConvState c;
    if (PortGame::ReadConversation(c) && c.active) {
        conv = "conversation " + std::to_string(c.resRef) + (c.ended ? " (ended)" : "") + ", owner " + (c.owner ? eb.NameWithNumber(c.owner) : std::string("none")) +
               ", speaker " + (c.speaker ? eb.NameWithNumber(c.speaker) : std::string("none")) + ", entry " + std::to_string(c.entry) + ", replies " +
               std::to_string(c.replies.size());
    }
    APawn* me = eb.PlayerPawn();
    Log(std::string(head) + conv + "; it runs " + m_ownUse.ops + "; we are " + (me ? eb.NameWithNumber(me) : std::string("no pawn")) +
        (PortSquad::Get().IsPossessing() ? " (our squadmate)" : "") + "; " + m_ownUse.path);
}

#if ME_GAME == 1
// v0.21.302 (me1-qa 003615: on the drop to Eden Prime the client's own squad setup never ran, and the host's events, which could have
// run it, waited in m_pending for a mission squad the client could only get from them): the host sends these events in missions only, so
// once they have waited 5 s here outside a scene, its mission touches are applied (the landing's first touch runs the whole chain);
// 7 s later, still without a squad, all of them (the squad setup's own remote event among them).
void PortKismet::ClientNoSquadTick(double now) {
    if (!NetManager::Get().IsClient() || !GameState::Get().Settings().kismetSync.load() || m_pending.empty() || !PortWorld::Get().SameMapAsHost()) {
        m_noSquadSinceMs = 0;
        m_noSquadStage = 0;
        return;
    }
    const int mode = EngineBridge::Get().CurrentGameMode();
    if (m_noSquadStage == 0 && (PortGame::IsConversationMode(mode) || PortGame::IsCinematicMode(mode))) { m_noSquadSinceMs = now; return; }
    if (m_noSquadSinceMs <= 0) m_noSquadSinceMs = now;
    if (!m_fullPass) return;   // our events aren't all known yet
    const double waited = now - m_noSquadSinceMs;
    if (m_noSquadStage == 0 && waited >= 5000.0) {
        m_noSquadStage = 1;
        Log("PortKismet: the host is in a mission and we have no mission squad 5 s on: applying its mission touches (" + std::to_string(m_pending.size()) + " event(s) wait here)");
        ClientApplyPending(now, true);
    } else if (m_noSquadStage >= 1 && waited >= 12000.0) {
        if (m_noSquadStage == 1) Log("PortKismet: still no mission squad 12 s on: applying all of the host's " + std::to_string(m_pending.size()) + " waiting event(s)");
        m_noSquadStage = 2;
        ClientApplyPending(now);
    }
}
#endif

#if ME_GAME == 1
// v0.21.352 (E4053-1, me1-qa 004052-004055: 5 s of black as Saren's talk on Virmire began, and in 004055 no talk at all on the client): the host's
// scene ends first, so its RE_JUG80_Sarenentry_END came while our copy of the scene still played its last half second. Fired here, it started the
// talk; then our own scene ended, went black (BIOA_JUG80_07_CIN BioSeqAct_BlackScreen_4) and raised the same event (SeqAct_ActivateRemoteEvent_1):
// the talk started a second time, over the first. A host remote event that a cutscene of ours in its last 5 s has an op for (same event name, same
// level as the cutscene) waits for our own; it fires here 1 s after that cutscene is over if ours didn't come, or after 8 s in any case.
// v0.21.363 (E4190-1, E4214-1; me1-qa 004148, 004178, 004190, 004214): one step further. RE_JUG80_nukeactivation_END waited so, but the event its
// level answers it with (BIOA_JUG80_07_DSG SeqAct_ActivateRemoteEvent_0: RE_JUG80_Wounded_BEGIN) was fired here at once, so Wounded began under the
// last half second of nukeactivation, whose end then took Ashley's place in it. A host remote event that the level of a waiting one has an op for
// waits as well, with that level's (`waiting`), and then up to 1 s for our own.
bool PortKismet::SceneRaisesIt(Entry& e, PendingEvt& pd, double now, const std::vector<std::string>& waiting) {
    EngineBridge& eb = EngineBridge::Get();
    if (now - pd.firstMs > 8000.0) return false;
    // v0.21.377 (004383): a waiting event that ran here a moment ago: its level's answer runs a frame or more later
    auto answers = [&](const std::string& pkg) {
        return std::any_of(m_answers.begin(), m_answers.end(), [&](const std::pair<std::string, double>& a) { return now - a.second <= 500.0 && (pkg.empty() || a.first == pkg); });
    };
    if (pd.raisers < 0) {
        pd.raisers = 0;
        UClass* act = eb.FindClass("SeqAct_ActivateRemoteEvent");
        TArray<UObject*>* objs = eb.GObjects();
        if (act && eb.IsA(e.evt, "SeqEvent_RemoteEvent") && (!waiting.empty() || answers("") || PortScenes::Get().OurCinematicPlaying(nullptr) || PortScenes::Get().OurCinematicJustNow())) {   // v0.21.373: or one waits (004316); .376: or one just ended
            const uint64_t name = Field<uint64_t>(e.evt, SeqEvtRemote_EventName);
            ClassScan raisers(act);   // v0.21.364
            for (int i = 0; objs && objs->Data && i < objs->Count && !pd.raisers; ++i) {
                UObject* o = objs->Data[i];
                if (!o || !raisers.Is(o) || eb.IsPendingKill(o) || Field<uint64_t>(o, SeqActRemote_EventName) != name) continue;
                const std::string path = eb.FullPath(o, 12);
                const std::string pkg = path.substr(0, path.find('.'));
                if (PortScenes::Get().OurSceneNearEnd(pkg, 5.0f, nullptr)) pd.raisers = 1;
                else if (std::find(waiting.begin(), waiting.end(), pkg) != waiting.end() || answers(pkg)) pd.raisers = 2;
                else continue;
                pd.raiserPkg = pkg;
            }
        }
    }
    if (!pd.raisers) return false;
    if (pd.raisers == 2) {
        if (std::find(waiting.begin(), waiting.end(), pd.raiserPkg) != waiting.end() || (pd.sceneMs <= 0 && answers(pd.raiserPkg))) {
            if (std::find(waiting.begin(), waiting.end(), pd.raiserPkg) == waiting.end()) {
                double ranMs = 0;
                for (const auto& a : m_answers) if (a.first == pd.raiserPkg) ranMs = std::max(ranMs, a.second);
                static int s_answerLogs = 0;
                if (s_answerLogs < 20 && ++s_answerLogs)
                    Log("PortKismet: host event " + e.path + " waits for our own: the event of " + pd.raiserPkg + " that raises it ran here " + std::to_string(static_cast<int>(now - ranMs)) + " ms ago (until v0.21.376 it was fired here, and ran twice)");
            } else if (pd.sceneMs <= 0 && m_problemLogs < kMaxProblemLogs) {
                ++m_problemLogs;
                Log("PortKismet: host event " + e.path + " waits: " + pd.raiserPkg + " raises it once its own waiting event has run here");
            }
            pd.sceneMs = now;
        }
        return pd.sceneMs > 0 && now - pd.sceneMs < 1000.0;
    }
    std::string scene;
    if (PortScenes::Get().OurSceneNearEnd(pd.raiserPkg, 5.0f, &scene)) {
        if (pd.sceneMs <= 0 && m_problemLogs < kMaxProblemLogs) {
            ++m_problemLogs;
            Log("PortKismet: host event " + e.path + " waits: our own " + scene + " is about to end and raises it");
        }
        pd.sceneMs = now;
    }
    return pd.sceneMs > 0 && now - pd.sceneMs < 1000.0;
}
#endif

void PortKismet::ClientApplyPending(double now, bool touchesOnly) {
    EngineBridge& eb = EngineBridge::Get();
    if (m_pending.empty() || !PortWorld::Get().SameMapAsHost()) return;
    std::vector<PendingEvt> keep;
#if ME_GAME == 1
    std::vector<std::string> waiting;   // v0.21.352: levels with an event that waits for our scene: their later events keep their order
#endif
    for (auto& pd : m_pending) {
        const std::string path = pd.pkt.path;
#if ME_GAME == 1
        if (std::find(waiting.begin(), waiting.end(), path.substr(0, path.find('.'))) != waiting.end()) { keep.push_back(pd); continue; }
#endif
        Entry* e = FindOrDup(pd.pkt.pathHash, path, std::string(pd.pkt.originator));   // v0.21.27: attached copies too
        if (touchesOnly && (!e || !e->isTouch || path.rfind("BIOA_NOR", 0) == 0)) { keep.push_back(pd); continue; }   // v0.21.302
        if (!e) {
            // R1.3 (ME3 V10/V2): an event in a level that is still streaming in here waits for it (up to 3 minutes)
            if (m_fullPass && now - pd.firstMs > kPendingTtlMs && !PortWorld::Get().LevelStillLoading(path, now - pd.firstMs < 180000.0)) {
                // v0.21.258 (me2-qa 004247, F4247-1): the host's second fire of a hub's TakeDamage copy; the level had destroyed the hub here after
                // our own run of it, and a copy is found by its object
                if (const std::string key = DupKey(path, std::string(pd.pkt.originator)); !key.empty() && m_dupRan.count(key) && !ObjectByPath(std::string(pd.pkt.originator))) {
                    if (m_logged < kMaxLogged) { ++m_logged; Log("PortKismet: host event " + path + " dropped: it ran here before, and its object is gone here since"); }
                    continue;
                }
                if (m_problemLogs < kMaxProblemLogs) { ++m_problemLogs; Log("PortKismet: host event not found here, dropped: " + path); }
                // ME2 v0.21.45 (automation item 5, the 26 Nov session's D2): an attached copy the originator match couldn't place
#if ME_GAME == 1
                // v0.21.340 (me1-qa 003980, END80's combat_SpawnMarauders): the host's spawner attaches its death event to each marauder it wakes, so
                // no client has that copy; it only starts the host's next spawn (list, teleport, SetActive, AI), and WakeCopy wakes ours
                if (path.find("SeqEvent_Death_AttachDup_") != std::string::npos) continue;
                // v0.21.401 (me1-qa 004550): the host's dead body still collides; our copy of its event went with the pawn
                if (path.find("SeqEvent_RigidBodyCollision_AttachDup_") != std::string::npos) {
                    UObject* o = ObjectByPath(std::string(pd.pkt.originator));
                    if (!o || !eb.IsLiveObject(o) || eb.IsPendingKill(o) || (eb.IsA(o, "Pawn") && eb.GetHealth(static_cast<APawn*>(o)) <= 0.0f)) continue;
                }
#endif
                COOP_EXPECT_MSG(path.find("_AttachDup_") == std::string::npos, "D2.attachdup", "host event " + path + " (originator " + std::string(pd.pkt.originator) + ")");
                continue;
            }
            keep.push_back(pd);
            continue;
        }
#if ME_GAME == 2
        // v0.21.89: our own squad's spawn fires this one; the host's only when ours hasn't come after 30 s
        if (e->squadSpawned) {
            const bool ours = Field<int32_t>(e->evt, SeqEvent_TriggerCount) >= pd.pkt.triggerCount;
            if (!ours && now - pd.firstMs < 30000.0) {
                if (!pd.waited) Log("PortKismet: host event " + path + " (re_SpawnHenchmenFinished): our own squad hasn't spawned yet; waiting for our own event (30 s at most)");
                pd.waited = true;
                keep.push_back(pd);
                continue;
            }
            if (pd.waited && ours) Log("PortKismet: our own re_SpawnHenchmenFinished came " + std::to_string(static_cast<int>(now - pd.firstMs)) + " ms after the host's");
            COOP_EXPECT_MSG(ours, "V289.squadspawn", "our own re_SpawnHenchmenFinished didn't come within 30 s of the host's; the host's is used: " + path);
        }
#endif
#if ME_GAME == 1
        // v0.21.329 (E3854-1): a hit's chain in our fresh world waits for the host's shut gates
        if (path.find("TakeDamage") != std::string::npos && !PortScenes::Get().HostGatesKnown(now)) { keep.push_back(pd); continue; }
        if (TimedBarOf(*e)) { BarApply(*e, "the host's game"); continue; }   // v0.21.300: a finished bar's result (cancelled tries make the counts differ)
#endif
        if (Field<int32_t>(e->evt, SeqEvent_TriggerCount) > 0)   // v0.21.258
            if (std::string key = DupKey(path, std::string(pd.pkt.originator)); !key.empty()) m_dupRan.insert(std::move(key));
        if (Field<int32_t>(e->evt, SeqEvent_TriggerCount) >= pd.pkt.triggerCount) {   // our Kismet fired it already
            // v0.20.80 (ME1 QA's 000942: an op-net flag on a host touch the client never logged): say so, capped per world
            if (m_logged < kMaxLogged) {
                ++m_logged;
                Log("PortKismet: host event " + path + " (count " + std::to_string(pd.pkt.triggerCount) + "): ours is at " +
                    std::to_string(Field<int32_t>(e->evt, SeqEvent_TriggerCount)) + " already, not fired again");
            }
#if ME_GAME == 1
            if (pd.sceneMs > 0) {   // v0.21.377: it waited for our own scene
                m_answers.erase(std::remove_if(m_answers.begin(), m_answers.end(), [&](const std::pair<std::string, double>& a) { return now - a.second > 500.0; }), m_answers.end());
                m_answers.push_back({ path.substr(0, path.find('.')), now });
            }
#endif
            continue;
        }
        if ((e->isUsed || QuasarOrigin(e->evt) || SignUse(e->evt)) && !PersonalOf(*e).empty()) {                // never the host's screens
            if (!e->isUsed && m_logged < kMaxLogged) { ++m_logged; Log("PortKismet: host event " + path + ": a personal screen (" + e->personal + "), not fired here"); }
            continue;
        }
        if (now < pd.nextTryMs) { keep.push_back(pd); continue; }
#if ME_GAME == 1
        if (SceneRaisesIt(*e, pd, now, waiting)) { waiting.push_back(path.substr(0, path.find('.'))); keep.push_back(pd); continue; }   // v0.21.352
#endif
#if ME_GAME == 1
        // v0.21.367: ME1 queues an event that is still active without our outputs, and the queue then runs all of them: the next tick takes
        // it. One second at most (a sequence that isn't ticked keeps its event active)
        if (pd.pkt.outputMask && (Field<uint32_t>(e->evt, SeqOp_Flags) & SeqOp_bActive)) {
            if (pd.activeMs <= 0) pd.activeMs = now;
            if (now - pd.activeMs < 1000.0) { keep.push_back(pd); continue; }
        }
#endif
        // v0.21.369: the host couldn't tell which of a touch's outputs ran (Touched or UnTouched): neither runs here, as before
        if (e->isTouch && !pd.pkt.outputMask) {
            if (m_logged < kMaxLogged) { ++m_logged; Log("PortKismet: host event " + path + ": which output ran isn't known, not run here"); }
            continue;
        }
#if ME_GAME == 1
        if (IsElevatorUse(*e)) PortScenes::Get().NoteLiftRide(e->evt, e->path);   // v0.21.381, before our own ride begins
#endif
        if (Activate(*e, pd.pkt.outputMask, std::string(pd.pkt.originator), nullptr, "host")) continue;
        if (++pd.tries < 3) { pd.nextTryMs = now + kRetryMs; keep.push_back(pd); }
        else if (!e->isTouch) ForceOutputs(*e, pd.pkt.outputMask, pd.pkt.triggerCount);   // the host's game ran it: so do its outputs
    }
    m_pending.swap(keep);
    (void)eb;
}

PortKismet::Entry* PortKismet::Find(uint32_t hash, const std::string& path) {
    auto range = m_byHash.equal_range(hash);
    for (auto it = range.first; it != range.second; ++it) {
        if (it->second >= m_events.size()) continue;
        Entry& e = m_events[it->second];
        if (e.evt && e.path == path && Alive(e)) return &e;
    }
    return nullptr;
}

// v0.21.27 (ME2, the 26 Nov people session's D2 "destruction not synced": the host logged "Player 3's own fire of ...Hub_1.
// Hub_Destroyed.SequenceReference_0.Sequence_1185.SeqEvent_TakeDamage_AttachDup_2: no such event here" and both clients "host event
// not found here, dropped: ...Sequence_1185.SeqEvent_TakeDamage_AttachDup_0"; the same for 104Hall2's OnPlayerActivate and Death
// copies). Kismet's SeqAct_AttachToEvent copies an event at runtime and numbers the copy in creation order, so the number differs
// between screens. Our copy is the one with the same path up to the number whose Originator has the sender's originator path.
// Without an originator only a single candidate is taken (two would be a guess).
std::string PortKismet::DupKey(const std::string& path, const std::string& originator) {
    const size_t cut = path.rfind("_AttachDup_");
    return cut == std::string::npos || originator.empty() ? std::string() : path.substr(0, cut) + "|" + originator;
}

PortKismet::Entry* PortKismet::FindOrDup(uint32_t hash, const std::string& path, const std::string& originatorPath) {
    if (Entry* e = Find(hash, path)) return e;
    const size_t cut = path.rfind("_AttachDup_");
    if (cut == std::string::npos) return nullptr;
    const std::string base = path.substr(0, cut + 11);   // "..._AttachDup_"
    EngineBridge& eb = EngineBridge::Get();
    Entry* best = nullptr;
    int candidates = 0;
    for (auto& e : m_events) {
        if (!e.evt || e.path.size() <= base.size() || e.path.compare(0, base.size(), base) != 0) continue;
        if (e.path.find_first_not_of("0123456789", base.size()) != std::string::npos || !Alive(e)) continue;
        if (!originatorPath.empty()) {
            UObject* o = Field<UObject*>(e.evt, SeqEvent_Originator);
            if (!o || !eb.IsLiveObject(o) || eb.IsPendingKill(o) || eb.FullPath(o, 12) != originatorPath) continue;
        }
        ++candidates;
        if (!best || Field<int32_t>(e.evt, SeqEvent_TriggerCount) < Field<int32_t>(best->evt, SeqEvent_TriggerCount)) best = &e;
    }
    if (best && originatorPath.empty() && candidates > 1) {
        if (m_dupLogs < kMaxLogged) { ++m_dupLogs; Log("PortKismet: " + path + ": " + std::to_string(candidates) + " attached copies here and no originator to tell them apart; none taken"); }
        return nullptr;
    }
    if (best && m_dupLogs < kMaxLogged && m_dupSaid.insert(path + ">" + best->path).second) { ++m_dupLogs; Log("PortKismet: " + path + " is " + best->path + " here (attached copy, same originator)"); }
    return best;
}

// v0.21.254 (me2-qa 004218, F4218-1: 42 host events in one tick cost a client 25.6 ms each, a freeze of 1.16 s): the events of one
// tick share a lookup. An object that an event of this very tick makes can be missed; a refused event is tried again with a new lookup
UObject* PortKismet::ObjectByPath(const std::string& path) {
    if (path.empty()) return nullptr;
    EngineBridge& eb = EngineBridge::Get();
    auto it = m_pathMemo.find(path);
    if (it != m_pathMemo.end() && (!it->second || (!eb.IsPendingKill(it->second) && eb.FullPath(it->second, 12) == path))) return it->second;
    UObject* found = ScanForPath(path);
    m_pathMemo[path] = found;
    return found;
}

// Every object's name is compared as the engine holds it, without building its text or checking its memory first (what GObjects lists
// is live); the full checks run for objects with the right name
UObject* PortKismet::ScanForPath(const std::string& path) {
    EngineBridge& eb = EngineBridge::Get();
    static const uintptr_t base = reinterpret_cast<uintptr_t>(GetModuleHandleW(nullptr));
    TArray<UObject*>* objs = eb.GObjects();
    const size_t dot = path.find_last_of('.');
    const std::string leaf = dot == std::string::npos ? path : path.substr(dot + 1);
    // "Name_4" is held as {Name, 5}, or (rarely) as the whole text with number 0
    std::string stem;
    int32_t number = 0;
    const size_t us = leaf.find_last_of('_');
    if (us != std::string::npos && us + 1 < leaf.size() && leaf.size() - us <= 10 && leaf.find_first_not_of("0123456789", us + 1) == std::string::npos) {
        stem = leaf.substr(0, us);
        number = atoi(leaf.c_str() + us + 1) + 1;
    }
    for (int i = 0; objs && objs->Data && i < objs->Count; ++i) {
        UObject* o = objs->Data[i];
        if (!o) continue;
        const int32_t n = Field<FNameRaw>(o, Object_Name).Number;
        const std::string* want = n <= 0 ? &leaf : n == number ? &stem : nullptr;
        if (!want || strcmp(EngineHook::FastNameOf(o, base), want->c_str()) != 0) continue;
        if (!eb.IsPendingKill(o) && eb.FullPath(o, 12) == path) return o;
    }
    return nullptr;
}

bool PortKismet::Activate(Entry& e, uint32_t mask, const std::string& originatorPath, APawn* user, const char* why) {
    EngineBridge& eb = EngineBridge::Get();
    auto& outs = Field<TArray<uint8_t>>(e.evt, SeqOp_OutputLinks);
    const int nOut = outs.Data ? outs.Count : 0;
    int32_t indices[32];
    int nIdx = 0;
    if (mask) { for (int i = 0; i < nOut && i < 32; ++i) if (mask & (1u << i)) indices[nIdx++] = i; }
    else if (nOut > 1) indices[nIdx++] = 0;
    UObject* originator = Field<UObject*>(e.evt, SeqEvent_Originator);
    if (!originator || !eb.IsLiveObject(originator) || eb.IsPendingKill(originator)) originator = ObjectByPath(originatorPath);
    APawn* candidates[3] = { user ? user : PortSquad::Get().LocalShepard(), user ? PortSquad::Get().LocalShepard() : eb.PlayerPawn(), eb.PlayerPawn() };
    // A Used event also checks distance and aim; the host's player met them, our copy may lag: lift both for this call.
    float savedDist = 0; uint32_t savedUsed = 0;
    const bool usedFields = e.isUsed && !e.isActivate;   // SeqEvent_Used's own fields (OnPlayerActivate has none)
    if (usedFields) {
        savedDist = Field<float>(e.evt, SeqEventUsed_InteractDistance);
        savedUsed = Field<uint32_t>(e.evt, SeqEventUsed_Flags);
        Field<float>(e.evt, SeqEventUsed_InteractDistance) = 1.0e7f;
        Field<uint32_t>(e.evt, SeqEventUsed_Flags) = savedUsed & ~SeqEventUsed_bAimToInteract;
    }
    if (e.savedWho >= 0) Field<uint8_t>(e.evt, SeqEvent_WhoTriggers) = static_cast<uint8_t>(e.savedWho);   // a blocked touch fires for the host
    uint32_t& flags = Field<uint32_t>(e.evt, SeqEvent_Flags);
    const bool wasEnabled = (flags & SeqEvent_bEnabled) != 0;
#if ME_GAME == 1
    if (e.awayHeld) { e.awayHeld = false; flags |= SeqEvent_bEnabled; }   // v0.21.385: the host used it; the next tick decides again
#endif
    if (e.hostOnlyBlocked) flags |= SeqEvent_bEnabled;   // v0.20.75: we switched it off; the host's fire runs it
    // v0.21.367 (me3-qa 004252, E4252-1: a door's 'locked' message on a client, though the host's event ran 'unlocked' only): ME1's
    // CheckActivate never gets our ActivateIndices (its wrapper reads the list with a null result, and execNativeParm then returns before it
    // sets GPropAddr), and ActivateEvent without a list starts every output that isn't bDisabled. The outputs the host didn't name are off
    // for this call. ME2's gets the list; there this covers TriggerEventClass below, which takes one output or all
    uint32_t turnedOff = 0;
    const bool wasActive = (Field<uint32_t>(e.evt, SeqOp_Flags) & SeqOp_bActive) != 0;
    const int32_t countWas = Field<int32_t>(e.evt, SeqEvent_TriggerCount);
    if (mask && nIdx > 0)
        for (int i = 0; i < nOut && i < 32; ++i) {
            uint32_t& f = Field<uint32_t>(outs.Data + static_cast<size_t>(i) * SeqOutputLink_Stride, SeqOutputLink_Flags);
            if ((mask & (1u << i)) || (f & SeqOutputLink_bDisabled)) continue;
            f |= SeqOutputLink_bDisabled;
            turnedOff |= 1u << i;
        }
    bool ok = false;
    for (int attempt = 0; attempt < 4 && !ok; ++attempt) {
        APawn* inst = attempt < 3 ? candidates[attempt] : candidates[0];
        if (attempt < 3 && !inst) continue;
        if (attempt == 3) flags |= SeqEvent_bEnabled;   // last try: the host's Kismet had it enabled
        ok = PortGame::ActivateEvent(e.evt, static_cast<AActor*>(originator), inst, nIdx ? indices : nullptr, nIdx);
    }
    if ((!wasEnabled && !ok) || e.hostOnlyBlocked) flags &= ~SeqEvent_bEnabled;
    // The game's own path for actor events: the originator triggers its events of that class.
    if (!ok && originator && eb.IsA(originator, "Actor")) {
        const int32_t before = Field<int32_t>(e.evt, SeqEvent_TriggerCount);
        Parms::TriggerEventClass t{};
        t.InEventClass = eb.ClassOf(e.evt);
        t.InInstigator = candidates[0] ? candidates[0] : eb.PlayerPawn();
        t.ActivateIndex = nIdx == 1 ? indices[0] : -1;
        eb.Call(originator, "TriggerEventClass", "Actor", &t);
        ok = t.ReturnValue != 0 && Field<int32_t>(e.evt, SeqEvent_TriggerCount) > before;
    }
    // only the bDisabled bit goes back: the call sets bHasImpulse in the same word
    uint32_t started = 0;
    for (int i = 0; outs.Data && i < outs.Count && i < 32; ++i) {
        uint32_t& f = Field<uint32_t>(outs.Data + static_cast<size_t>(i) * SeqOutputLink_Stride, SeqOutputLink_Flags);
        if (turnedOff & (1u << i)) f &= ~SeqOutputLink_bDisabled;
        if (f & SeqOutputLink_bHasImpulse) started |= 1u << i;
    }
    if (e.savedWho >= 0) Field<uint8_t>(e.evt, SeqEvent_WhoTriggers) = kWhoTagList;
    if (usedFields) {
        Field<float>(e.evt, SeqEventUsed_InteractDistance) = savedDist;
        Field<uint32_t>(e.evt, SeqEventUsed_Flags) = savedUsed;
    }
    if (ok) { ++m_applied; e.lastCount = Field<int32_t>(e.evt, SeqEvent_TriggerCount); }
    if ((ok && m_logged < kMaxLogged) || (!ok && m_problemLogs < kMaxProblemLogs)) {
        if (ok) ++m_logged; else ++m_problemLogs;
        char line[160], got[64] = "";
        // v0.21.369: CheckActivate also says yes to an event that is off, and runs nothing: its count stays
        if (ok && Field<int32_t>(e.evt, SeqEvent_TriggerCount) <= countWas) {
            snprintf(got, sizeof(got), ", but it didn't run here");
#if ME_GAME == 1
            if (e.isTouch && PortGame::TouchLeftOut(e.evt)) snprintf(got, sizeof(got), "; not run here on purpose (Instigator)");
#endif
        }
        else if (ok) snprintf(got, sizeof(got), ", started 0x%X%s", started, wasActive ? " (it was still active)" : "");   // v0.21.367
        snprintf(line, sizeof(line), " (outputs 0x%X%s) -> %s%s", mask, wasEnabled ? "" : ", was disabled here", ok ? "fired" : "refused", got);
        Log(std::string("PortKismet: ") + why + " event " + e.path + line);
    }
    return ok;
}

// Three refusals of an event the host's game ran: start the ops it fired there directly, and set our count to the host's
// so our own Kismet doesn't run it a second time (ME3 v0.15.0).
void PortKismet::ForceOutputs(Entry& e, uint32_t mask, int32_t count) {
    EngineBridge& eb = EngineBridge::Get();
    auto& outs = Field<TArray<uint8_t>>(e.evt, SeqOp_OutputLinks);
    if (!outs.Data || outs.Count <= 0) return;
    const uint32_t m = mask ? mask : 1u;
    int started = 0;
    for (int i = 0; i < std::min(outs.Count, 32); ++i) {
        if (!(m & (1u << i))) continue;
        auto& targets = Field<TArray<uint8_t>>(outs.Data + static_cast<size_t>(i) * SeqOutputLink_Stride, SeqOutputLink_Links);
        for (int k = 0; targets.Data && k < std::min(targets.Count, 16); ++k) {
            uint8_t* link = targets.Data + static_cast<size_t>(k) * SeqOutputInputLink_Stride;
            UObject* op = Field<UObject*>(link, SeqOutputInputLink_LinkedOp);
            if (!op || !eb.IsLiveObject(op) || eb.IsPendingKill(op)) continue;
            Parms::ForceActivateInput f{ Field<int32_t>(link, SeqOutputInputLink_InputLinkIdx) };
            if (eb.Call(op, "ForceActivateInput", "SequenceOp", &f)) ++started;
        }
    }
    if (started) {
        Field<int32_t>(e.evt, SeqEvent_TriggerCount) = std::max(Field<int32_t>(e.evt, SeqEvent_TriggerCount), count);
        e.lastCount = Field<int32_t>(e.evt, SeqEvent_TriggerCount);
        ++m_applied;
    }
    if (m_problemLogs < kMaxProblemLogs) {
        ++m_problemLogs;
        Log("PortKismet: host event " + e.path + " refused 3 times here; started its " + std::to_string(started) + " next op(s) directly");
    }
}

// Player-only touch triggers: our controlled squadmate is the PlayerController's pawn here, so it would fire story
// triggers only the host's Shepard should (ME3 v0.11.0). They are set to TagList for us; host events still fire them.
// v0.21.370 (me1-qa E4276-1: the client alone ran PRO10_01's FloaterEncounter touch and its plot change during the ambush scene): while
// our squadmate is lent we are behind our copy of the host's Shepard. The mirror's skip covers the script Touch only; the game runs the
// Kismet touches itself, and they passed as a player's.
bool PortKismet::TouchesOff() const {
#if ME_GAME == 1
    if (PortBorrow::Get().MineLent()) return true;
#endif
    return PortSquad::Get().IsPossessing();
}
void PortKismet::OwnTouchLog() {
#if ME_GAME == 1
    EngineBridge& eb = EngineBridge::Get();
    for (auto& e : m_events) {
        if (!e.isTouch || !e.evt || !Alive(e)) continue;
        const int32_t c = Field<int32_t>(e.evt, SeqEvent_TriggerCount);
        const int32_t seen = e.touchSeen < 0 ? c : std::max(e.touchSeen, e.lastCount);   // lastCount: the host's runs we replayed
        e.touchSeen = c;
        if (c <= seen || m_ownTouchLogs >= 100) continue;
        ++m_ownTouchLogs;
        UObject* who = Field<UObject*>(e.evt, SeqEvent_Instigator);
        Log("PortKismet: our own game ran touch " + e.path + " (count " + std::to_string(c) + "), last by " +
            (who && eb.IsLiveObject(who) ? eb.NameWithNumber(who) : std::string("nobody")) + (PortBorrow::Get().MineLent() ? "; our squadmate is lent" : ""));
    }
#endif
}
void PortKismet::TouchBlock(bool on) {
    int n = 0;
    for (auto& e : m_events) {
        if (!e.isTouch || !e.evt || !Alive(e)) continue;
        uint8_t& who = Field<uint8_t>(e.evt, SeqEvent_WhoTriggers);
        if (on && e.savedWho < 0 && (who == kWhoPlayerOnly || who == kWhoPlayerOnlyLocal)) { e.savedWho = static_cast<int8_t>(who); who = kWhoTagList; ++n; }
        else if (!on && e.savedWho >= 0) { who = static_cast<uint8_t>(e.savedWho); e.savedWho = -1; ++n; }
    }
    if (on) m_touchBlocked += n; else m_touchBlocked = 0;
    if (n) Log("PortKismet: " + std::to_string(n) + " player-only touch trigger(s) " + (on ? "off for our pawn (the host's Shepard fires them)" : "back on"));
}

void PortKismet::HandleUseRequest(uint8_t slot, const KismetUseRequestPacket& p) {
    EngineBridge& eb = EngineBridge::Get();
    if (std::string(p.path) == kDoorUsePath) { PortWorld::Get().HostDoorRequest(slot, std::string(p.originator), p.triggerCount); return; }   // R1.6 (hubs too)
    if (p.flags & kUseFlagHub) { HubHostRequest(slot, p); return; }   // v0.19.12 (Track 3 item 3): a story use in a hub
    if (!GameState::Get().Settings().kismetSync.load() || !eb.InMission()) return;
    if (p.flags & kUseFlagDamage) { HostOwnFire(slot, p); return; }   // v0.20.75 (census A1)
    const std::string who = "Player " + std::to_string(slot + 1);
    const std::string path = p.path;
    Entry* e = FindOrDup(p.pathHash, path, std::string(p.originator));   // v0.21.27
    if (!e || !e->isUsed) { Log("PortKismet: " + who + " used " + path + ": no such Used event here"); return; }
    const int32_t here = Field<int32_t>(e->evt, SeqEvent_TriggerCount);
    if (here >= p.triggerCount) { Log("PortKismet: " + who + " used " + path + ": already fired here"); return; }
    if (!PersonalOf(*e).empty()) { Log("PortKismet: " + who + " used " + path + ": a personal screen (" + e->personal + "), not here"); return; }
    UObject* originator = Field<UObject*>(e->evt, SeqEvent_Originator);
    if (!originator || !eb.IsLiveObject(originator)) originator = ObjectByPath(std::string(p.originator));
    APawn* comp = PortSquad::Get().FindCompanion(PortSquad::Get().ClaimOf(slot));
    if (originator && comp && eb.IsA(originator, "Actor")) {
        const float reach = e->isActivate ? 600.0f : std::max(Field<float>(e->evt, SeqEventUsed_InteractDistance) * 2.0f, 400.0f);
        const float dist = (eb.Location(comp) - eb.Location(static_cast<AActor*>(originator))).Size();
        if (dist > reach) {
            char line[160];
            snprintf(line, sizeof(line), ": refused, our copy of its squadmate is %.0f units away (reach %.0f)", dist, reach);
            Log("PortKismet: " + who + " used " + path + line);
            return;
        }
    }
    if (WaitWhileActive(slot, p, *e)) return;   // v0.21.367
    Activate(*e, p.outputMask, std::string(p.originator), comp, (who + " use").c_str());
}

// v0.20.75 (census WORKLIST_2026-11-07 A1): our own action fired our copy of an event the host replays (a placeable used, a skill
// game won or lost, our shot): its chain ran here only. The host is asked to fire its own with our squadmate (KismetUseRequest
// kUseFlagDamage, ME3 v0.18.74's flag), and its fire goes on to the other clients.
void PortKismet::AskHostOwnFire(Entry& e, uint32_t mask) {
    EngineBridge& eb = EngineBridge::Get();
    UObject* orig = Field<UObject*>(e.evt, SeqEvent_Originator);
    if (orig && (!eb.IsLiveObject(orig) || eb.IsPendingKill(orig))) orig = nullptr;
    const char* skip = nullptr;
    if (IsElevatorUse(e)) skip = "an elevator (the host's to use)";   // v0.20.89 (ME1 QA's 001010)
    // v0.20.78 (ME1 QA's 000937): a skill game's result fires with its user as the originator (BioArtPlaceable.OnSkillGameSucceeded:
    // CheckActivate(oUsingPawn, Self)), so the pawn test is for damage events only
    const bool damage = strstr(eb.Name(eb.ClassOf(e.evt)), "TakeDamage") != nullptr;
    if (orig && eb.IsA(orig, "BioDoor")) skip = "a door (doors go through the host's door path)";
    else if (damage && orig && eb.IsA(orig, "Pawn")) {
        APawn* pawn = static_cast<APawn*>(orig);
        // a host character's copy (our shot): the host applies our damage report as health, with no TakeDamage there
        if (!PortCombat::Get().IsAuthorityPawn(pawn) || PortGame::IsPartyPawn(pawn)) skip = "a squad pawn (its damage is its own screen's)";
    } else if (!PersonalOf(e).empty() && !IsSharedFind(eb.Name(eb.ClassOf(e.evt)))) skip = "a personal screen";
    if (skip) {
        if (m_ownAskLogs < kMaxLogged) { ++m_ownAskLogs; Log("PortKismet: our own fire of " + e.path + " stays ours: " + skip + (e.personal.empty() ? "" : " (" + e.personal + ")")); }
        return;
    }
    KismetUseRequestPacket p{};
    p.flags = kUseFlagDamage;
    p.triggerCount = e.lastCount;
    p.outputMask = mask;
    p.pathHash = e.hash;
    CopyToField(p.path, e.path);
    if (orig) CopyToField(p.originator, eb.FullPath(orig, 12));
    NetManager::Get().SendToHost(CH_WORLD, p, true);
    if (m_ownAskLogs < kMaxLogged) {
        ++m_ownAskLogs;
        char line[64];
        snprintf(line, sizeof(line), " (count %d, outputs 0x%X)", e.lastCount, mask);
        Log("PortKismet: our own action fired " + e.path + line + "; asked the host to fire it too");
    }
}

#if ME_GAME == 1
// v0.21.300 (the 19 Dec session's #7, me1-qa 003608: a client's disarm showed the "Disarming" bar on the host's screen, crouched its
// Shepard and took its Escape). Eden Prime's charges (BIOA_PRO10_11_DSG DemolitionCharges.BioSeqEvt_ArtPlaceableUsed_0.._3) start
// REF_UNCMineralSurvey_<n>: BioSeqAct_MiniGame (a game mode) + BioSeqAct_Crouch on the local player, a 5 s DUI bar, Escape cancels it
// (BioSeqEvt_PlayerInput); its "Succeeded" output runs the plot transition and adds 1 to the charge count (plot int 59). A replayed
// use ran a whole bar of its own on every screen: a cancel on one left the others to disarm the charge. Now only the user has the
// bar; its use is sent once the bar succeeds, and the other screens run what "Succeeded" leads to.
bool PortKismet::SeqHasBar(UObject* seq) {
    EngineBridge& eb = EngineBridge::Get();
    if (!seq || !eb.IsLiveObject(seq) || !eb.IsA(seq, "Sequence")) return false;
    // SequenceObjects is empty in the cooked levels: walk from the input links, inside this sequence only
    std::vector<UObject*> todo, seen;
    auto& ins = Field<TArray<uint8_t>>(seq, SeqOp_InputLinks);
    for (int i = 0; ins.Data && i < ins.Count && i < 4; ++i)
        if (UObject* t = Field<UObject*>(ins.Data + static_cast<size_t>(i) * SeqInputLink_Stride, SeqInputLink_LinkedOp)) todo.push_back(t);
    bool mode = false, fill = false;
    while (!todo.empty() && seen.size() < 48 && !(mode && fill)) {
        UObject* op = todo.front();
        todo.erase(todo.begin());
        if (!op || !eb.IsLiveObject(op) || std::find(seen.begin(), seen.end(), op) != seen.end() || Field<UObject*>(op, SeqObj_ParentSequence) != seq) continue;
        seen.push_back(op);
        if (eb.IsA(op, "BioSeqAct_MiniGame")) mode = true;
        if (eb.IsA(op, "BioSeqAct_DUISetBarFillPercent")) fill = true;
        if (!eb.IsA(op, "Sequence")) HubChainNext(op, todo);
    }
    return mode && fill;
}

bool PortKismet::TimedBarOf(Entry& e) {
    if (e.barState) {
        if (e.barState == 2 && !EngineBridge::Get().IsLiveObject(e.barSeq)) e.barState = 1;
        return e.barState == 2;
    }
    EngineBridge& eb = EngineBridge::Get();
    e.barState = 1;
    if (!e.evt || !eb.IsA(e.evt, "BioSeqEvt_ArtPlaceableUsed")) return false;
    std::vector<UObject*> frontier{ e.evt };
    for (int depth = 0; depth < 3 && !frontier.empty(); ++depth) {
        std::vector<UObject*> next;
        for (UObject* op : frontier) if (op && eb.IsLiveObject(op) && !eb.IsA(op, "Sequence")) HubChainNext(op, next);
        for (UObject* op : next) {
            if (!op || !eb.IsLiveObject(op) || !eb.IsA(op, "Sequence") || !SeqHasBar(op)) continue;
            auto& outs = Field<TArray<uint8_t>>(op, SeqOp_OutputLinks);
            UObject* won = nullptr; UObject* over = nullptr;
            for (int i = 0; outs.Data && i < outs.Count && i < 8; ++i) {
                uint8_t* link = outs.Data + static_cast<size_t>(i) * SeqOutputLink_Stride;
                UObject* fin = Field<UObject*>(link, SeqOutputLink_LinkedOp);
                if (!fin || !eb.IsLiveObject(fin) || !eb.IsA(fin, "SequenceOp")) continue;
                if (EngineBridge::FStringToUtf8(Field<FStringRaw>(link, SeqOutputLink_LinkDesc)) == "Succeeded") won = fin; else over = fin;
            }
            if (!won || !over) continue;
            e.barState = 2; e.barSeq = op; e.barWon = won; e.barOver = over;
            Log("PortKismet: " + e.path + " starts a timed bar (" + eb.NameWithNumber(op) + "): its user's own; the others get its result when it succeeds");
            return true;
        }
        frontier.swap(next);
    }
    return false;
}

void PortKismet::BarStart(Entry& e, uint32_t mask, double now) {
    EngineBridge& eb = EngineBridge::Get();
    if (!eb.IsLiveObject(e.barWon) || !eb.IsLiveObject(e.barOver)) return;
    e.barSinceMs = now; e.barOverMs = 0; e.barMask = mask;
    e.barWonCount = Field<int32_t>(e.barWon, SeqOp_ActivateCount);
    e.barOverCount = Field<int32_t>(e.barOver, SeqOp_ActivateCount);
    Log("PortKismet: we used " + e.path + ": our own timed bar runs; sent when it succeeds");
}

void PortKismet::BroadcastFire(Entry& e, uint32_t mask, const std::string& originator) {
    NetManager& net = NetManager::Get();
    if (!net.IsHost() || net.ConnectedClientCount() <= 0) return;
    KismetEventPacket k{};
    k.triggerCount = Field<int32_t>(e.evt, SeqEvent_TriggerCount);
    k.outputMask = mask;
    k.pathHash = e.hash;
    CopyToField(k.path, e.path);
    CopyToField(k.originator, originator);
    e.lastSentMs = EngineBridge::NowMs();
    e.lastSentMask = mask;
    net.Broadcast(CH_WORLD, k, true);
    ++m_sent;
}

void PortKismet::BarTick(double now) {
    EngineBridge& eb = EngineBridge::Get();
    for (auto& e : m_events) {
        if (e.barSinceMs <= 0) continue;
        if (!e.evt || !Alive(e) || !eb.IsLiveObject(e.barWon) || !eb.IsLiveObject(e.barOver)) { e.barSinceMs = 0; continue; }
        const std::string took = std::to_string(static_cast<int>(now - e.barSinceMs)) + " ms";
        if (Field<int32_t>(e.barWon, SeqOp_ActivateCount) > e.barWonCount) {
            e.barSinceMs = 0;
            e.barDone = true;
            Log("PortKismet: our timed bar of " + e.path + " succeeded after " + took + ": sent now");
            if (NetManager::Get().IsClient()) { AskHostOwnFire(e, e.barMask); continue; }
            UObject* orig = Field<UObject*>(e.evt, SeqEvent_Originator);
            BroadcastFire(e, e.barMask, orig && eb.IsLiveObject(orig) && !eb.IsPendingKill(orig) ? eb.FullPath(orig, 12) : std::string());
            continue;
        }
        // the other output comes at every end of the bar, a success too (in the same Kismet run): 300 ms for the success to show
        if (e.barOverMs <= 0 && Field<int32_t>(e.barOver, SeqOp_ActivateCount) > e.barOverCount) e.barOverMs = now;
        if (e.barOverMs > 0 ? now - e.barOverMs < 300.0 : now - e.barSinceMs < 60000.0) continue;
        Log("PortKismet: our timed bar of " + e.path + (e.barOverMs > 0 ? " was cancelled after " : " never ended in ") + took + ": nothing sent");
        e.barSinceMs = 0;
    }
}

bool PortKismet::BarApply(Entry& e, const char* who) {
    EngineBridge& eb = EngineBridge::Get();
    if (e.barDone || (e.barSinceMs > 0 && Field<int32_t>(e.barWon, SeqOp_ActivateCount) > e.barWonCount)) {
        Log("PortKismet: " + std::string(who) + " finished the timed bar of " + e.path + ": done here already");
        return false;
    }
    if (e.barSinceMs > 0) {   // ours runs on the same thing: end it the game's way (what its cancel key starts), or it would count twice
        int cancelled = 0;
        for (auto& c : m_events) {
            if (!c.evt || !Alive(c) || !eb.IsA(c.evt, "BioSeqEvt_PlayerInput") || Field<UObject*>(c.evt, SeqObj_ParentSequence) != e.barSeq) continue;
            auto& outs = Field<TArray<uint8_t>>(c.evt, SeqOp_OutputLinks);
            for (int i = 0; outs.Data && i < outs.Count && i < 32 && !cancelled; ++i) {
                auto& to = Field<TArray<uint8_t>>(outs.Data + static_cast<size_t>(i) * SeqOutputLink_Stride, SeqOutputLink_Links);
                if (!to.Data || to.Count <= 0) continue;
                UObject* op = Field<UObject*>(to.Data, SeqOutputInputLink_LinkedOp);
                if (!op || !eb.IsLiveObject(op)) continue;
                Parms::ForceActivateInput f{ Field<int32_t>(to.Data, SeqOutputInputLink_InputLinkIdx) };
                if (eb.Call(op, "ForceActivateInput", "SequenceOp", &f)) ++cancelled;
            }
        }
        e.barSinceMs = 0;
        Log("PortKismet: " + std::string(who) + " finished " + e.path + " first: our own bar " + (cancelled ? "cancelled" : "could NOT be cancelled"));
    }
    PortPlot::Get().OwnChainRuns();
    int started = 0;
    auto& outs = Field<TArray<uint8_t>>(e.barSeq, SeqOp_OutputLinks);
    for (int i = 0; outs.Data && i < outs.Count && i < 8; ++i) {
        uint8_t* link = outs.Data + static_cast<size_t>(i) * SeqOutputLink_Stride;
        if (Field<UObject*>(link, SeqOutputLink_LinkedOp) != e.barWon) continue;
        auto& to = Field<TArray<uint8_t>>(link, SeqOutputLink_Links);
        for (int k = 0; to.Data && k < to.Count && k < 16; ++k) {
            uint8_t* t = to.Data + static_cast<size_t>(k) * SeqOutputInputLink_Stride;
            UObject* op = Field<UObject*>(t, SeqOutputInputLink_LinkedOp);
            if (!op || !eb.IsLiveObject(op) || eb.IsPendingKill(op)) continue;
            Parms::ForceActivateInput f{ Field<int32_t>(t, SeqOutputInputLink_InputLinkIdx) };
            if (eb.Call(op, "ForceActivateInput", "SequenceOp", &f)) ++started;
        }
    }
    e.barDone = started > 0;
    if (started) ++m_applied;
    Log("PortKismet: " + std::string(who) + " finished the timed bar of " + e.path + ": its result runs here (" + std::to_string(started) + " op(s)), no bar");
    return started > 0;
}
#endif

// ME2 v0.21.72 (me2-qa 002308, D2: Player 2 shot an Omega barrel in 202Warzone while the host had that level loaded but hidden):
// SeqAct_AttachToEvent makes a level's attached copies only once the level is shown, so the host had no such event yet and dropped
// the client's fire; its barrel stayed whole for good. A client's damage event waits until the level is visible here, then 3 s more
// (every copy made and scanned), as the host's events wait on a client (ClientApplyPending). Damage only: the other fires are
// checked against where the player stands now.
static constexpr double kAskSettleMs = 3000.0;
static constexpr size_t kMaxHostAsks = 64;
static bool StreamingLevelHidden(const std::string& objectPath) {
    EngineBridge& eb = EngineBridge::Get();
    UObject* wi = eb.WorldInfo();
    const std::string pkg = objectPath.substr(0, objectPath.find('.'));
    if (!wi || pkg.empty()) return false;
    auto& levels = Field<TArray<UObject*>>(wi, WorldInfo_StreamingLevels);
    for (int i = 0; levels.Data && i < levels.Count && i < 1024; ++i) {
        UObject* ls = levels.Data[i];
        if (!ls || _stricmp(eb.FNameToString(Field<FNameRaw>(ls, LevelStreaming_PackageName)).c_str(), pkg.c_str()) != 0) continue;
        return !Field<UObject*>(ls, LevelStreaming_LoadedLevel) || !(Field<uint32_t>(ls, LevelStreaming_Flags) & LevelStreaming_bIsVisible);
    }
    return false;   // not a streaming level of this world
}

// v0.21.367: ME1 queues a run of an event that is still active without its outputs and then runs all of them (see Activate), on the host too:
// a player's request for one is asked again each tick, with every check, for one second at most
bool PortKismet::WaitWhileActive(uint8_t slot, const KismetUseRequestPacket& p, const Entry& e) {
#if ME_GAME == 1
    if (!p.outputMask || !(Field<uint32_t>(e.evt, SeqOp_Flags) & SeqOp_bActive) || m_hostBusy.size() >= kMaxHostAsks) return false;
    const double now = EngineBridge::NowMs(), first = m_busyFirstMs > 0 ? m_busyFirstMs : now;
    if (now - first >= 1000.0) return false;
    m_hostBusy.push_back({ slot, p, first });
    return true;
#else
    (void)slot; (void)p; (void)e;
    return false;
#endif
}

void PortKismet::HostRetryAsks(double now) {
    std::vector<BusyAsk> busy;
    busy.swap(m_hostBusy);
    for (const BusyAsk& a : busy) {
        m_busyFirstMs = a.firstMs;
        HandleUseRequest(a.slot, a.pkt);
        m_busyFirstMs = 0;
    }
#if ME_GAME == 1
    // v0.21.383 (004436): the level of a use we showed for a player stays shown while a talk runs here (10 min at most) and 3 s after
    for (auto it = m_heldUses.begin(); it != m_heldUses.end();) {
        if (it->untilMs > now && it->untilMs < now + 3000.0 && now - it->startMs < 600000.0 && EngineBridge::Get().CurrentGameMode() == 5) it->untilMs = now + 3000.0;
        if (now >= it->untilMs) {
            Log("PortKismet: " + it->pkg + " needn't stay shown any more (" + it->why + ", " + std::to_string(static_cast<int>((now - it->startMs) / 1000.0)) + " s)");
            it = m_heldUses.erase(it);
            continue;
        }
        PortCombat::Get().HoldRoom(it->pkg, it->why, now);
        if (const size_t n = it->pkg.size(); n > 4 && _stricmp(it->pkg.c_str() + n - 4, "_DSG") == 0)
            PortCombat::Get().HoldRoom(it->pkg.substr(0, n - 4) + "_LAY", it->why, now);
        ++it;
    }
#endif
    if (m_hostAsks.empty() || now < m_hostAskNextMs) return;
    m_hostAskNextMs = now + kRetryMs;
    std::vector<PendingAsk> due, keep;
    for (PendingAsk& a : m_hostAsks) {
        if (StreamingLevelHidden(a.pkt.path)) {
            a.visibleMs = 0;
            if (a.showUntilMs > 0) {   // v0.21.382
                const std::string path = a.pkt.path;
                if (now >= a.showUntilMs) { Log("PortKismet: Player " + std::to_string(a.slot + 1) + "'s own fire of " + path + ": its level didn't come here in time; dropped"); continue; }
                PortSquad::Get().ShowLevel(path.substr(0, path.find('.')), "Player " + std::to_string(a.slot + 1) + " used something in it", now);
            }
            keep.push_back(a);
            continue;
        }
        if (a.visibleMs <= 0) a.visibleMs = now;
        (now - a.visibleMs >= kAskSettleMs ? due : keep).push_back(a);
    }
    m_hostAsks.swap(keep);
    for (const PendingAsk& a : due) {
        Log("PortKismet: Player " + std::to_string(a.slot + 1) + "'s own fire of " + std::string(a.pkt.path) + ": its level is shown here now");
#if ME_GAME == 1
        for (HeldUse& h : m_heldUses) if (std::string(a.pkt.path).rfind(h.pkg + ".", 0) == 0) h.untilMs = now + 8000.0;   // time for its talk to begin
#endif
        HostOwnFire(a.slot, a.pkt);
    }
}

void PortKismet::HostOwnFire(uint8_t slot, const KismetUseRequestPacket& p) {
    EngineBridge& eb = EngineBridge::Get();
    const std::string who = "Player " + std::to_string(slot + 1);
    const std::string path = p.path;
    Entry* e = FindOrDup(p.pathHash, path, std::string(p.originator));   // v0.21.27 (D2: the geth hubs' TakeDamage copies)
    const bool hiddenHere = !e && StreamingLevelHidden(path);   // v0.21.72
    if (hiddenHere && path.find("TakeDamage") != std::string::npos && m_hostAsks.size() < kMaxHostAsks) {
        m_hostAsks.push_back({ slot, p, 0.0 });
        Log("PortKismet: " + who + "'s own fire of " + path + ": its level isn't shown here yet; it waits until it is");
        return;
    }
#if ME_GAME == 1
    if (AwayPathDue(path) && StreamingLevelHidden(path)) {
        Log("PortKismet: " + who + "'s own fire of " + path + ": it waits for us and its level isn't shown here, we are too far away; not fired here");
        return;
    }
    if (e && e->evt && AwayRow(*e) >= 0) {   // v0.21.385 (E4441-1): the client holds it already; this is for a press on its way as we walked off
        APawn* shep = PortSquad::Get().LocalShepard();
        if (AwayUseWaits(*e, shep != nullptr, shep ? eb.Location(shep) : FVector())) {
            Log("PortKismet: " + who + "'s own fire of " + path + ": it waits for us; not fired here");
            return;
        }
    }
#endif
    if (!e || !e->ownAsk) {
        Log("PortKismet: " + who + "'s own fire of " + path + ": " + (e ? "not an event a client's action fires here" : "no such event here"));
        COOP_EXPECT_MSG(e || hiddenHere || path.find("_AttachDup_") == std::string::npos, "D2.attachdup", who + "'s own fire of " + path + " (originator " + std::string(p.originator) + ")");   // v0.21.45
        return;
    }
    if (IsElevatorUse(*e)) { Log("PortKismet: " + who + "'s own fire of " + path + ": an elevator, ours to run (refused)"); return; }   // v0.20.89
#if ME_GAME == 1
    const bool bar = TimedBarOf(*e);   // v0.21.300: the player's bar succeeded; cancelled tries make the counts differ, so barDone decides
#else
    const bool bar = false;
#endif
    if (!bar && Field<int32_t>(e->evt, SeqEvent_TriggerCount) >= p.triggerCount) { Log("PortKismet: " + who + "'s own fire of " + path + ": already fired here"); return; }
    if (!PersonalOf(*e).empty() && !IsSharedFind(eb.Name(eb.ClassOf(e->evt)))) { Log("PortKismet: " + who + "'s own fire of " + path + ": a personal screen (" + e->personal + "), not here"); return; }
    UObject* originator = Field<UObject*>(e->evt, SeqEvent_Originator);
    if (!originator || !eb.IsLiveObject(originator)) originator = ObjectByPath(std::string(p.originator));
    APawn* comp = PortSquad::Get().FindCompanion(PortSquad::Get().ClaimOf(slot));
    // v0.21.2 (ME2 A1): a player driving their own vehicle reaches from our copy of that vehicle (a mining node's radius is 600;
    // our copy lags a beat), not from its squadmate, which stands where it got in
    APawn* reachFrom = comp;
    float reach = 600.0f;
    if (const PortGame::RemoteVehicleSupport* rv = PortGame::GetRemoteVehicleSupport(); rv && rv->vehicleFor)
        if (APawn* v = rv->vehicleFor(slot); v && eb.IsLiveObject(v) && !eb.IsPendingKill(v)) { reachFrom = v; reach = 1500.0f; }
    // a placeable is used or opened where its squadmate stands (our copy lags a beat); damage comes from range
    if (originator && reachFrom && eb.IsA(originator, "Actor") && !eb.IsA(originator, "Pawn") && strstr(eb.Name(eb.ClassOf(e->evt)), "TakeDamage") == nullptr) {
        const float dist = (eb.Location(reachFrom) - eb.Location(static_cast<AActor*>(originator))).Size();
        if (dist > reach) {
            char line[160];
            snprintf(line, sizeof(line), ": refused, our copy of its %s is %.0f units away (reach %.0f)", reachFrom == comp ? "squadmate" : "vehicle", dist, reach);
            Log("PortKismet: " + who + "'s own fire of " + path + line);
            return;
        }
    }
#if ME_GAME == 1
    if (bar) {
        if (BarApply(*e, who.c_str())) BroadcastFire(*e, p.outputMask, std::string(p.originator));
        return;
    }
#endif
    if (WaitWhileActive(slot, p, *e)) return;   // v0.21.367
    const bool ok = Activate(*e, p.outputMask, std::string(p.originator), comp, (who + " own fire").c_str());
    // v0.21.287 (ME1 people session 19 Dec, #7: Eden Prime's DemolitionCharges; each client's ArtPlaceableUsed fired here but never on
    // the other client, so their charge counts differed and Alex used Hannah's charge _3 again): Activate takes the new count as
    // seen, so HostPoll never sent it on. It goes to every client now; the one that fired it has that count already
    // (its "ours is at N already" line), which also lets two copies on one PC show the send.
    bool sent = false;
    if (ok && NetManager::Get().IsHost() && NetManager::Get().ConnectedClientCount() > 0 && PersonalOf(*e).empty() && !e->localOnly) {
        KismetEventPacket k{};
        k.triggerCount = Field<int32_t>(e->evt, SeqEvent_TriggerCount);
        k.outputMask = p.outputMask;
        k.pathHash = e->hash;
        CopyToField(k.path, e->path);
        CopyToField(k.originator, std::string(p.originator));
        e->lastSentMs = EngineBridge::NowMs();
        e->lastSentMask = p.outputMask;
        NetManager::Get().Broadcast(CH_WORLD, k, true);
        ++m_sent;
        sent = true;
    }
    Log("PortKismet: " + who + "'s own fire of " + path + (ok ? ": fired here too" : ": REFUSED here") + (sent ? "; sent to the other players" : ""));
}

// v0.20.75 (census A2): a client's copies of events only the host's own action should fire (its press, physics, its view) are
// switched off in missions; the host's fire still runs them (Activate switches it on for the call). Checked once a second: our
// Kismet may switch one on again.
// v0.20.88 (the 8 Nov session, problem 5: Player 2 pressed Use on Port Hanshan's elevator console during the host's ride; its own
// ArtPlaceableUsed ran the ride again in its game only, the cars diverged and the host stalled 12 s later): a placeable use whose
// chain (into sub-sequences, as the hub sorting walks it) reaches an op under a sequence named "...Elev..." is an elevator, and on a
// client in a mission it is host-only like the A2 events (the host's fire runs it here). Cached per event.
bool PortKismet::IsElevatorUse(Entry& e) {
    if (e.elevKnown) return e.isElevator;
    e.elevKnown = true;
    if (!e.ownAsk || !e.evt || strcmp(EngineBridge::Get().Name(EngineBridge::Get().ClassOf(e.evt)), "BioSeqEvt_ArtPlaceableUsed") != 0) return false;
    EngineBridge& eb = EngineBridge::Get();
    // v0.20.89 (ME1 QA's 001010: no "runs an elevator" line): the use links to a SequenceReference, and HubChainNext doesn't step
    // through a reference into the sequence it runs, where Port Hanshan's HUB_Elev_Cutscene_Control lives. So the world's ops whose
    // path names an elevator are indexed once per world, and a linked op is an elevator when one of them lies under its path.
    if (m_elevEpoch != eb.WorldEpoch()) {
        m_elevEpoch = eb.WorldEpoch();
        m_elevOpPaths.clear();
        UClass* opClass = eb.FindClass("SequenceOp");
        TArray<UObject*>* objs = eb.GObjects();
        for (int i = 0; opClass && objs && objs->Data && i < objs->Count; ++i) {
            UObject* o = objs->Data[i];
            if (!o || !eb.IsA(o, opClass) || strncmp(eb.Name(o), "Default__", 9) == 0) continue;
            std::string path = Lower(eb.FullPath(o, 24));
            if (path.find("elev") != std::string::npos) m_elevOpPaths.push_back(std::move(path));
        }
        Log("PortKismet: " + std::to_string(m_elevOpPaths.size()) + " Kismet op(s) in this world name an elevator");
    }
    std::vector<UObject*> frontier{ e.evt }, seen;
    for (int depth = 0; depth < 6 && !frontier.empty() && !e.isElevator && seen.size() < 80; ++depth) {
        std::vector<UObject*> next;
        for (UObject* op : frontier) {
            std::vector<UObject*> succ;
            HubChainNext(op, succ);
            for (UObject* t : succ) {
                if (!t || !eb.IsLiveObject(t) || std::find(seen.begin(), seen.end(), t) != seen.end()) continue;
                seen.push_back(t);
                const std::string tp = Lower(eb.FullPath(t, 24));
                if (tp.find("elev") != std::string::npos) { e.isElevator = true; break; }
                const std::string under = tp + ".";
                for (const std::string& ep : m_elevOpPaths) if (ep.compare(0, under.size(), under) == 0) { e.isElevator = true; break; }
                if (e.isElevator) break;
                next.push_back(t);
            }
            if (e.isElevator) break;
        }
        frontier.swap(next);
    }
    if (e.isElevator) Log("PortKismet: " + e.path + " runs an elevator: on a client it is the host's to use (the host's ride runs it here)");
    return e.isElevator;
}

#if ME_GAME == 1
// v0.21.385 (E4441-1): uses that start a scene the host's game can't play from afar; they wait until the host's Shepard is within reach
namespace {
struct AwayUse { const char* path; const char* part; int plotOn, plotOff1, plotOff2; bool hostOnly; const char* title; const char* text; };
constexpr AwayUse kAwayUses[] = {
    { "BIOA_STA60_00_PLC.TheWorld.PersistentLevel.Main_Sequence.SequenceReference_1.Sequence_5812.BioSeqEvt_ArtPlaceableUsed", "", 4415, 4413, 4414, true,   // v0.21.386 (E4452-1): the scene moves the user away before the host hears of the use
      "CLINIC DOOR", "The host has to open this door. You will see the scene behind it too." },
    { "BIOA_STA", ".Main_Sequence.CallCab.", -1, -1, -1, false,   // every rapid transit console of the Citadel
      "RAPID TRANSIT", "The host has to be here for this: you can call the cab once the host stands near it." },
};
constexpr float kAwayUseReach = 1500.0f;

int AwayRowOf(const std::string& path) {
    if (path.find(".BioSeqEvt_ArtPlaceableUsed") == std::string::npos) return -1;
    for (int i = 0; i < static_cast<int>(std::size(kAwayUses)); ++i)
        if (path.rfind(kAwayUses[i].path, 0) == 0 && path.find(kAwayUses[i].part) != std::string::npos) return i;
    return -1;
}

bool AwaySceneDue(const AwayUse& a) {
    EngineBridge& eb = EngineBridge::Get();
    return a.plotOn < 0 || (eb.GetPlotBool(a.plotOn) == 1 && eb.GetPlotBool(a.plotOff1) != 1 && eb.GetPlotBool(a.plotOff2) != 1);
}
}

bool PortKismet::AwayPathDue(const std::string& path) {
    const int row = AwayRowOf(path);
    return row >= 0 && AwaySceneDue(kAwayUses[row]);
}

int PortKismet::AwayRow(Entry& e) {
    if (e.awayRow == -2) e.awayRow = static_cast<int8_t>(AwayRowOf(e.path));
    return e.awayRow;
}

bool PortKismet::AwayUseWaits(Entry& e, bool havePos, const FVector& hostAt) {
    EngineBridge& eb = EngineBridge::Get();
    const int row = AwayRow(e);
    if (row < 0 || !AwaySceneDue(kAwayUses[row])) return false;
    if (kAwayUses[row].hostOnly) return true;
    UObject* orig = Field<UObject*>(e.evt, SeqEvent_Originator);
    if (!orig || !eb.IsLiveObject(orig) || !eb.IsA(orig, "Actor")) return false;
    return !havePos || (eb.Location(static_cast<AActor*>(orig)) - hostAt).Size() > kAwayUseReach;
}

void PortKismet::AwayUseTick(bool on) {
    FVector at;
    const bool have = on && PortSquad::Get().RecentPosition(0, at, 3000.0);
    for (auto& e : m_events) {
        if (!e.evt || !Alive(e) || AwayRow(e) < 0) continue;
        const bool hold = on && AwayUseWaits(e, have, at);
        uint32_t& flags = Field<uint32_t>(e.evt, SeqEvent_Flags);
        if (hold != e.awayHeld) {
            if (hold && !(flags & SeqEvent_bEnabled)) continue;   // off by the game itself: not ours to hold or put back
            e.awayHeld = hold;
            if (!hold) flags |= SeqEvent_bEnabled;
            Log("PortKismet: " + e.path + (hold ? kAwayUses[AwayRow(e)].hostOnly ? " is off for us: the host has to use it" : " is off for us: the host is too far away" : " is back on for us"));
        }
        if (hold) flags &= ~SeqEvent_bEnabled;
    }
}

// A press on (or, with nothing selected, in front of) a use that waits for the host
bool PortKismet::AwayUsePress(UObject* target) {
    EngineBridge& eb = EngineBridge::Get();
    APawn* me = eb.PlayerPawn();
    if (!me) return false;
    const FVector at = eb.Location(me);
    const float yaw = static_cast<float>(eb.Rotation(me).Yaw) * (3.14159265f / 32768.0f);
    for (auto& e : m_events) {
        if (!e.awayHeld || !e.evt || !Alive(e)) continue;
        UObject* orig = Field<UObject*>(e.evt, SeqEvent_Originator);
        if (!orig || !eb.IsLiveObject(orig) || !eb.IsA(orig, "Actor")) continue;
        if (target != orig) {
            if (target) continue;
            const FVector d = eb.Location(static_cast<AActor*>(orig)) - at;
            const float dist = d.Size2D();
            if (dist > 300.0f || dist < 1.0f || (d.X * std::cos(yaw) + d.Y * std::sin(yaw)) / dist < 0.766f) continue;
        }
        const AwayUse& a = kAwayUses[AwayRow(e)];
        GameState::Get().SetStatus(a.text);
        PortGame::ShowNotice(a.title, a.text, 6000.0);
        Log("PortKismet: Use pressed on " + eb.NameWithNumber(orig) + ": it waits for the host; told our player (" + e.path + ")");
        return true;
    }
    return false;
}
#endif

void PortKismet::HostOnlyBlockTick(bool on) {
    int changed = 0;
    std::string first;
    for (auto& e : m_events) {
        if (!e.evt || !Alive(e) || (!e.hostOnly && !(on && IsElevatorUse(e)) && !e.hostOnlyBlocked)) continue;
        uint32_t& flags = Field<uint32_t>(e.evt, SeqEvent_Flags);
        if (!on) {
            if (e.hostOnlyBlocked) { e.hostOnlyBlocked = false; flags |= SeqEvent_bEnabled; ++changed; }
            continue;
        }
        if (e.hostOnlyBlocked) { flags &= ~SeqEvent_bEnabled; continue; }
        e.hostOnlyBlocked = true;
        flags &= ~SeqEvent_bEnabled;
        ++changed;
        if (first.empty()) first = e.path;
    }
    m_hostOnlyBlocked = on ? m_hostOnlyBlocked + changed : 0;
    if (changed)
        Log(std::string("PortKismet: ") + std::to_string(changed) + " event(s) only the host's own action fires (input, physics, its view) " +
            (on ? "off for us; the host's fires run them: " + first : std::string("back on")));
}

bool PortKismet::ProbeHostFire(const std::string& filter, bool uses) {
    EngineBridge& eb = EngineBridge::Get();
    const std::string f = Lower(filter);
    for (auto& e : m_events) {
        if (!e.evt || !Alive(e) || e.localOnly || (e.isUsed && !uses) || Lower(e.path).find(f) == std::string::npos) continue;
        KismetEventPacket p{};
        p.triggerCount = Field<int32_t>(e.evt, SeqEvent_TriggerCount) + 1;
        p.pathHash = e.hash;
        CopyToField(p.path, e.path);
        if (UObject* orig = Field<UObject*>(e.evt, SeqEvent_Originator))
            if (eb.IsLiveObject(orig) && !eb.IsPendingKill(orig)) CopyToField(p.originator, eb.FullPath(orig, 12));
        std::vector<uint8_t> bytes(sizeof(p));
        memcpy(bytes.data(), &p, sizeof(p));
        std::string why;
        Log("PortKismet: probe: the host fires " + e.path + " (count " + std::to_string(p.triggerCount) + ")");
        if (!NetManager::Get().InjectPacket(0, bytes, why)) Log("PortKismet: probe refused: " + why);
        return true;
    }
    return false;
}

void PortKismet::ProbeList(const std::string& filter) {
    const bool countsOnly = filter == "#counts";
    const std::string f = Lower(filter);
    int shown = 0, fired = 0;
    for (auto& e : m_events) {
        if (!e.evt || !Alive(e)) continue;
        const int32_t c = Field<int32_t>(e.evt, SeqEvent_TriggerCount);
        if (c > 0) ++fired;
        if (countsOnly || (!f.empty() && Lower(e.path).find(f) == std::string::npos)) continue;
        if (++shown > 40) continue;
        Log("PortKismet:   " + e.path + " count " + std::to_string(c) + (e.isUsed ? " [used]" : e.isTouch ? " [touch]" : "") +
            (e.savedWho >= 0 ? " [blocked for us]" : ""));
    }
    Log("PortKismet: " + std::to_string(m_events.size()) + " events known (" + std::to_string(fired) + " fired here), " +
        (countsOnly ? std::string("") : std::to_string(shown) + " match '" + filter + "'") + "; sent " + std::to_string(m_sent) + ", applied " + std::to_string(m_applied) +
        ", pending " + std::to_string(m_pending.size()) + (m_fullPass ? "" : " (scan not complete yet)"));
}

} // namespace ME3Coop
