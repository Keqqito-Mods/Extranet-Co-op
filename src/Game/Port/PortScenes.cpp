#include "PortScenes.hpp"

#include <algorithm>
#include <cctype>
#include <cmath>
#include <cstring>
#include <sstream>

#include "Core/GameInfo.hpp"
#include "Core/Log.hpp"
#include "OpNet.hpp"
#include "Network/NetManager.hpp"
#include "Util/Validation.hpp"
#include "PortBorrow.hpp"
#include "PortGame.hpp"
#include "PortHooks.hpp"
#include "PortKismet.hpp"
#include "PortSquad.hpp"
#include "PortWorld.hpp"

namespace ME3Coop {

using namespace Sdk;

namespace PortHooks {
std::atomic<uint32_t> g_activatedName{ 0xFFFFFFFFu };
void OnSeqOpActivated(UObject* op) { PortScenes::Get().OnOpActivated(op); }
std::atomic<const void*> g_guardPC{ nullptr };      // v0.19.118 (census N2)
std::atomic<const void*> g_guardPawn{ nullptr };
std::atomic<uint32_t> g_guardNames[kGuardNames] = { {0xFFFFFFFFu}, {0xFFFFFFFFu}, {0xFFFFFFFFu}, {0xFFFFFFFFu}, {0xFFFFFFFFu}, {0xFFFFFFFFu} };
bool GuardPlayerOp(UObject* object, const void* parms) { return PortScenes::Get().GuardPlayerOp(object, parms); }
std::atomic<const void*> g_skipOpClass[kSkipOpClasses] = { {nullptr}, {nullptr}, {nullptr}, {nullptr} };   // v0.19.118 (census N4)
void OnSkippedOp(UObject* op) { PortScenes::Get().OnSkippedOp(op); }
}

#if ME_GAME == 2
static bool SequenceTicked(EngineBridge& eb, UObject* seq);   // v0.19.129 (O1), below
#endif

// v0.19.118 (census N2): the handlers UE3's SequenceAction calls on each of its targets (Engine.txt, ME2 and ME1 alike)
static const char* kGuardHandlers[PortHooks::kGuardNames] = { "OnTeleport", "OnToggleInput", "OnPossess", "OnSetPhysics",
                                                              "OnSetVelocity", "OnChangeCollision" };

namespace {
constexpr int kScanSlice = 30000;          // GObjects entries per frame
constexpr double kPollMs = 200.0;
constexpr int kMaxLogsPerMap = 300;
constexpr double kOpStartDelayMs = 1500.0;
constexpr double kOpStartTtlMs = 12000.0;
#if ME_GAME == 2
// v0.21.99 (F2697, me2-qa 002697: N7Ruins' Combat_Encounter_Turrets loop decides per machine (its own Hammerhead's distance and
// facing, its own squad count), so the client's own loop spawned 26 geth drones while the host had 1; DECISIONS: the coordinator's
// go, 12 Dec, for a test build): on a client in a mission, a SeqAct_ActorFactory (not a prefab's) runs only when the host's does:
// its input links are disabled (the engine queues nothing into a bDisabled input), and the host's run, which PortScenes already
// replays, lifts that for kHostSpawnReleaseMs. The world's first kOwnSpawnWindowMs stay as before: the level's start-up spawns
// (which the host ran in its own load, before a join) are the client's own.
constexpr double kOwnSpawnWindowMs = 30000.0;
constexpr double kHostSpawnReleaseMs = 1000.0;
constexpr int kMaxHoldLogs = 60;
#endif
// v0.19.92 (ME2; 000807-000818): starting a host cutscene through its idle sub-sequence's input (v0.19.90, 1 of 3 runs) and making a
// host movie wait for our own chain (v0.19.91, 0 of 3) both did worse than v0.19.89's direct starts (2 of 3); both are off, kept for
// the research (a host movie queued with its impulse set that the engine never activates; docs/LE2/HANDOFF_v0.19.92_for_Cowork.md)
constexpr bool kStartThroughSubSequence = false;
constexpr bool kMovieWaitsForOurChain = false;
constexpr bool kHoldCutsceneWhileOursPlays = true;   // v0.19.93
constexpr double kHubTalkWaitMs = 8000.0;   // v0.19.9 (D1): how long a host hub conversation op may take to show whose talk it is
constexpr double kHubStartDelayMs = 200.0;  // v0.19.9 (D1): a hub talk's trigger (the host's Use) never runs here
constexpr float kHubNearUnits = 1500.0f;    // v0.20.5 (item 1): players this close to the host's Shepard watch its hub talks
constexpr double kHubPosMaxAgeMs = 3000.0;  // v0.20.5: a player's position counts while its last transform is this fresh
constexpr double kHubLendGraceMs = 1000.0;  // v0.20.5: a client waits this long for a lend before playing a hub talk
constexpr double kMissionLendWaitMs = 1500.0;   // ME1 v0.21.205 (E2442-1): after kOpStartDelayMs, how much longer a mission's talk waits for our lend
constexpr double kLendSettleMs = 60.0;          // and how long after the hand-back it starts
constexpr uint8_t kKindMatinee = static_cast<uint8_t>(KismetOpKind::Matinee);
constexpr uint8_t kKindConv = static_cast<uint8_t>(KismetOpKind::Conversation);
constexpr uint8_t kKindOp = static_cast<uint8_t>(KismetOpKind::Op);
}

PortScenes& PortScenes::Get() {
    static PortScenes instance;
    return instance;
}

void PortScenes::Initialize() {
    NetManager& net = NetManager::Get();
    net.RegisterHandler(PacketType::KismetOpStart, [this](uint8_t, const uint8_t* d, size_t) {
        if (!NetManager::Get().IsClient()) return;
        KismetOpStartPacket p; memcpy(&p, d, sizeof(p));
        HandleOpStart(p);
    });
    net.RegisterHandler(PacketType::KismetOpBind, [this](uint8_t, const uint8_t* d, size_t) {
        if (!NetManager::Get().IsClient()) return;
        KismetOpBindPacket p; memcpy(&p, d, sizeof(p));
        HandleOpBind(p);
    });
}

void PortScenes::OnSessionEnded() {
    m_activated.clear();
    m_starts.clear();
    m_binds.clear();
    m_lastSentMs.clear();
    m_lastSentInput.clear();
    m_rebinds.clear();
    m_showWatch.clear();
    m_movieWatch.clear();
    m_hubTalks.clear();
    m_hubWatch = HubWatch{};
    m_hubHoldMs = 0;
}

bool PortScenes::Alive(const Op& o) const {
    EngineBridge& eb = EngineBridge::Get();
    TArray<UObject*>* objs = eb.GObjects();
    return objs && o.gobjIndex >= 0 && o.gobjIndex < objs->Count && objs->Data[o.gobjIndex] == o.op && !eb.IsPendingKill(o.op);
}

void PortScenes::ScanSlice() {
    EngineBridge& eb = EngineBridge::Get();
    TArray<UObject*>* objs = eb.GObjects();
    UClass* seqOp = eb.FindClass("SequenceOp");
    UClass* interp = eb.FindClass("SeqAct_Interp");
    if (!objs || !objs->Data || !seqOp) return;
    if (m_scanCursor >= objs->Count) {
        m_scanCursor = 0;
        std::vector<Op> keep;
        for (auto& o : m_ops) if (Alive(o)) keep.push_back(o);
        m_ops.swap(keep);
        m_byPtr.clear();
        for (size_t i = 0; i < m_ops.size(); ++i) m_byPtr[m_ops[i].op] = i;
    }
    const int end = std::min(objs->Count, m_scanCursor + kScanSlice);
    for (int i = m_scanCursor; i < end; ++i) {
        UObject* o = objs->Data[i];
        if (!o || m_byPtr.count(o) || !eb.IsA(o, seqOp)) continue;
        if (strncmp(eb.Name(o), "Default__", 9) == 0) continue;
        const char* cls = eb.Name(eb.ClassOf(o));
        Op op;
        op.interp = interp && eb.IsA(o, interp);
        op.conv = strstr(cls, "StartConversation") != nullptr;   // Bio/SFXSeqAct_StartConversation (not ambient)
        op.attach = strstr(cls, "SeqAct_AttachToActor") != nullptr;
        op.factory = eb.IsA(o, "SeqAct_ActorFactory");
        op.toggle = eb.IsA(o, "SeqAct_Toggle") || eb.IsA(o, "SeqAct_ToggleHidden") || op.factory;   // by class (ME3 v0.18.1)
        op.movie = strstr(cls, "MovieBink") != nullptr;   // v0.19.84 (000787)
        if (!op.interp && !op.conv && !op.attach && !op.toggle && !op.movie) continue;
        // Only ops placed in this world: not archetype templates (BioSeq_*, BioVFX_*, BioDpl_* packages) and never the
        // character screen's UI world (run 000106: its BIOG_UIWorld matinees are director cutscenes).
        const std::string path = eb.FullPath(o, 12);
        if (path.find(".TheWorld.") == std::string::npos || path.rfind("BIOG_UIWorld", 0) == 0) continue;
        op.prefab = path.find("PrefabSequence") != std::string::npos || path.find("Prefab_Seq") != std::string::npos ||
                    path.find(".Prefabs.") != std::string::npos;
        op.op = o;
        op.gobjIndex = i;
        op.lastCount = Field<int32_t>(o, SeqOp_ActivateCount);   // baseline: only new runs count
        m_byPtr[o] = m_ops.size();
        m_ops.push_back(op);
    }
    m_scanCursor = end;
}

PortScenes::Op* PortScenes::FindOp(UObject* op) {
    auto it = m_byPtr.find(op);
    return (it != m_byPtr.end() && it->second < m_ops.size() && m_ops[it->second].op == op) ? &m_ops[it->second] : nullptr;
}

// SeqAct_Interp.InterpData is set when the matinee first plays; before that the data is the InterpData variable on its
// "Data" link (ME3 v0.18.1).
UObject* PortScenes::InterpDataOf(UObject* interp) {
    if (!interp) return nullptr;
    if (UObject* d = Field<UObject*>(interp, Interp_InterpData)) return d;
    EngineBridge& eb = EngineBridge::Get();
    auto& links = Field<TArray<uint8_t>>(interp, SeqOp_VariableLinks);
    for (int l = 0; links.Data && l < std::min(links.Count, 24); ++l) {
        auto& vars = Field<TArray<UObject*>>(links.Data + static_cast<size_t>(l) * SeqVarLink_Stride, SeqVarLink_LinkedVariables);
        for (int v = 0; vars.Data && v < std::min(vars.Count, 4); ++v)
            if (vars.Data[v] && eb.IsA(vars.Data[v], "InterpData")) return vars.Data[v];
    }
    return nullptr;
}

bool PortScenes::IsCinematic(Op& o) {
    if (o.cinematic >= 0) return o.cinematic == 1;
    EngineBridge& eb = EngineBridge::Get();
    UObject* data = InterpDataOf(o.op);
    if (!data) return false;                         // not known yet: ask again later
    o.cinematic = 0;
    auto& all = Field<TArray<UObject*>>(data, InterpData_InterpGroups);
    for (int i = 0; all.Data && i < std::min(all.Count, 64); ++i)
        if (all.Data[i] && eb.IsA(all.Data[i], "InterpGroupDirector")) { o.cinematic = 1; break; }
    return o.cinematic == 1;
}

// A plain matinee worth mirroring moves or shows a world actor (lift, door, glass, laser); one that only animates pawns
// is an AI route and stays local.
bool PortScenes::MovesWorldActors(UObject* interp) const {
    EngineBridge& eb = EngineBridge::Get();
    auto& groups = Field<TArray<UObject*>>(interp, Interp_GroupInst);
    for (int i = 0; groups.Data && i < std::min(groups.Count, 48); ++i) {
        UObject* gi = groups.Data[i];
        if (!gi || !IsValidReadPtr(gi, InterpGroupInst_GroupActor + 8)) continue;
        UObject* a = Field<UObject*>(gi, InterpGroupInst_GroupActor);
        if (a && !eb.IsPendingKill(a) && eb.IsA(a, "Actor") && !eb.IsA(a, "Pawn") && !eb.IsA(a, "Controller")) return true;
    }
    UClass* objVar = eb.FindClass("SeqVar_Object");
    auto& links = Field<TArray<uint8_t>>(interp, SeqOp_VariableLinks);
    for (int l = 0; links.Data && l < std::min(links.Count, 24); ++l) {
        auto& vars = Field<TArray<UObject*>>(links.Data + static_cast<size_t>(l) * SeqVarLink_Stride, SeqVarLink_LinkedVariables);
        for (int v = 0; vars.Data && v < std::min(vars.Count, 8); ++v) {
            UObject* var = vars.Data[v];
            if (!var || !objVar || !eb.IsA(var, objVar) || eb.IsA(var, "SeqVar_Player")) continue;
            UObject* a = Field<UObject*>(var, SeqVarObject_ObjValue);
            if (a && !eb.IsPendingKill(a) && eb.IsA(a, "Actor") && !eb.IsA(a, "Pawn") && !eb.IsA(a, "Controller")) return true;
        }
    }
    return false;
}

int PortScenes::InputByName(UObject* op, const char* name) {
    auto& ins = Field<TArray<uint8_t>>(op, SeqOp_InputLinks);
    for (int i = 0; ins.Data && i < std::min(ins.Count, 8); ++i)
        if (EngineBridge::FStringToUtf8(Field<FStringRaw>(ins.Data + static_cast<size_t>(i) * SeqInputLink_Stride, 0)) == name) return i;
    return -1;
}

// The detour, before SequenceOp.Activated runs: the input that fired still has its impulse.
void PortScenes::OnOpActivated(UObject* op) {
    NetManager& net = NetManager::Get();
    if (!net.IsHost() || net.ConnectedClientCount() == 0 || m_activated.size() >= 128) return;
    Op* o = FindOp(op);
    if (!o || !(o->toggle || o->interp || o->conv || o->movie)) return;   // movie: v0.19.85 (000789: dropped here)
    if (!m_sawActivated)
        Log("PortScenes: SequenceOp.Activated reaches the hook (first watched op: " + std::string(EngineBridge::Get().Name(EngineBridge::Get().ClassOf(op))) + ")");
    m_sawActivated = true;
    uint8_t input = kOpInputUnknown;
    auto& ins = Field<TArray<uint8_t>>(op, SeqOp_InputLinks);
    for (int i = 0; ins.Data && i < std::min(ins.Count, 16); ++i)
        if (Field<uint32_t>(ins.Data + static_cast<size_t>(i) * SeqInputLink_Stride, SeqInputLink_Flags) & SeqInputLink_bHasImpulse) { input = static_cast<uint8_t>(i); break; }
    m_activated.emplace_back(op, input);
}

void PortScenes::Tick() {
    EngineBridge& eb = EngineBridge::Get();
    PlayerGuardTick();   // v0.19.118 (census N2)
    if (eb.WorldEpoch() != m_epoch) {
        m_epoch = eb.WorldEpoch();
        m_ops.clear();
        m_byPtr.clear();
        m_scanCursor = 0;
        m_logs = m_guardLogs = m_loopLogs = m_showLogs = 0;
        m_lastSentInput.clear();
        m_rebinds.clear();
        m_showWatch.clear();
        m_movieWatch.clear();
        m_oursSceneMs = 0;
        m_starts.clear();
        m_binds.clear();
        m_activated.clear();
        m_lastSentMs.clear();
        m_ambientLogged.clear();
        m_hubTalks.clear();
        m_lastHubTalkMs = 0;
        m_lastHubTalkSent = 0;
        m_hubWatch = HubWatch{};
        m_hubHoldMs = 0;
        m_driven.clear();   // v0.19.129
        m_keptScenes.clear();   // v0.19.130
        m_ownScenesSince.clear();   // v0.19.131
        m_ownSceneLevels.clear();
        m_levelLinger.clear();   // v0.19.132
        m_keptSetLogged.clear();   // v0.19.135
        m_sceneKeepLogs = 0;
        m_holdLogs = m_heldCount = 0;   // v0.21.99
        m_holdOn = false;
    }
    NetManager& net = NetManager::Get();
    const bool active = m_forced || (net.IsActive() && (net.IsClient() || net.ConnectedClientCount() > 0));
    // v0.19.9 (D1): hubs too, for the host's talks with a squadmate a player plays (nothing else is sent or started there)
    const bool hub = !eb.InMission();
    SpawnHoldTick(active && net.IsClient() && !hub && eb.InGame() && eb.WorldSettled(), EngineBridge::NowMs());   // v0.21.99 (ME2)
    if (!active || !eb.InGame() || !eb.WorldSettled()) { m_activated.clear(); return; }
    if (net.IsClient()) DriveTick(EngineBridge::NowMs());   // v0.19.129 (O1)
    if (net.IsClient() && !hub) SceneLevelKeepTick(EngineBridge::NowMs());   // v0.19.130
    ScanSlice();
    const double now = EngineBridge::NowMs();
    if (now < m_nextPollMs) return;
    m_nextPollMs = now + kPollMs;
    if (hub) {
        if (net.IsHost()) {
            for (auto& [op, input] : m_activated) {
                Op* o = FindOp(op);
                if (!o || !o->conv || !Alive(*o)) continue;
                bool queued = false;
                for (const HubTalk& t : m_hubTalks) queued = queued || t.op == op;
                if (!queued && m_hubTalks.size() < 16) { m_lastHubTalkMs = now; m_lastHubTalkSent = 0; m_hubTalks.push_back({ op, input, now, 0, PortKismet::Get().HubAcceptedFor(3000.0) }); }
            }
            m_activated.clear();
            for (auto& o : m_ops) {
                if (!Alive(o)) continue;
                const int32_t c = Field<int32_t>(o.op, SeqOp_ActivateCount);
                if (c == o.lastCount) continue;
                o.lastCount = c;                       // the missions' Report baseline
                if (!o.conv) continue;
                bool queued = false;                   // the Activated hook missed it: by its count, input unknown
                for (const HubTalk& t : m_hubTalks) queued = queued || t.op == o.op;
                if (!queued && m_hubTalks.size() < 16) { m_lastHubTalkMs = now; m_lastHubTalkSent = 0; m_hubTalks.push_back({ o.op, kOpInputUnknown, now, 0, PortKismet::Get().HubAcceptedFor(3000.0) }); }
            }
            HostHubTalkTick(now);
        } else if (net.IsClient()) {
            ClientApplyOpStarts(now);
            ClientHubWatchTick(now);
        }
        return;
    }
    m_hubTalks.clear();
    LoopHoldTick(now);                              // v0.19.80 (ME2, ME3 v0.18.28 A2)
    RebindTick(now);                                // v0.19.82 (ME2, ME3 v0.18.24 O1)
#if ME_GAME == 2
    if (net.IsClient()) {                           // v0.19.93: when our own chain was last mid-scene
        std::string ours;
        const bool movie = eb.CurrentGameMode() == 8;
        if (movie || OurCinematicPlaying(&ours)) { m_oursSceneMs = now; m_oursSceneName = movie ? std::string("movie (game mode 8)") : ours; }
    }
#elif ME_GAME == 1
    // v0.20.104 (the 8 Nov session's E1, X57): our own launch chain plays the opening movie ~1.5 s after the host's; while one of
    // our movie ops runs (a latent op: bActive), a host cutscene waits for it (our chain starts it as the movie completes)
    if (net.IsClient()) {
        for (auto& o : m_ops) {
            if (!o.movie || !Alive(o) || !(Field<uint32_t>(o.op, SeqOp_Flags) & 0x1u)) continue;
            m_oursSceneMs = now;
            m_oursSceneName = "movie " + eb.FullPath(o.op, 4);
            break;
        }
    }
#endif
    MovieWatchTick(now);                            // v0.19.86 (ME2, 000793)
    if (net.IsHost() && !m_activated.empty()) {      // before Report, so it doesn't send these again
        std::vector<std::pair<UObject*, uint8_t>> acts;
        acts.swap(m_activated);
        for (auto& [op, input] : acts) {
            Op* o = FindOp(op);
            if (!o || !Alive(*o)) continue;
            if (o->conv) HostSendOp(op, kKindConv, input, now);
            else if (o->interp && IsCinematic(*o)) HostSendOp(op, kKindMatinee, input, now);
            else if (o->prefab) continue;     // effects and props every machine plays for itself (ME1 combat VFX, run 000107)
            else if (o->toggle) HostSendOp(op, kKindOp, input, now);
#if ME_GAME == 2
            // v0.19.84 (000787: the host's "scene" windows were Bink movies; the client mirrored the host's gameplay camera
            // and never played the movie): a movie the host starts is started on clients whose own chain doesn't run it
            else if (o->movie) HostSendOp(op, kKindOp, input, now);
#endif
            else if (o->interp && MovesWorldActors(op)) HostSendOp(op, kKindOp, input, now);
        }
    }
    for (auto& o : m_ops) if (Alive(o)) Report(o);
    if (net.IsClient()) ClientApplyOpStarts(now);
}

void PortScenes::ReleaseHold(Op& o) {
#if ME_GAME == 2
    if (!o.held) return;
    o.held = false;
    if (m_heldCount > 0) --m_heldCount;
    const uint32_t mask = o.heldMask;
    o.heldMask = 0;
    if (!Alive(o)) return;
    auto& ins = Field<TArray<uint8_t>>(o.op, SeqOp_InputLinks);
    for (int i = 0; ins.Data && i < std::min(ins.Count, 32); ++i)
        if (mask & (1u << i)) Field<uint32_t>(ins.Data + static_cast<size_t>(i) * SeqInputLink_Stride, SeqInputLink_Flags) &= ~SeqInputLink_bDisabled;
#else
    (void)o;
#endif
}

// v0.21.99 (ME2, F2697; see kOwnSpawnWindowMs; v0.21.101: plain SeqAct_ActorFactory only): on: we are a client in a mission. Every spawner of this world that isn't a prefab's
// gets its input links disabled (only those the level left enabled; heldMask remembers ours) and is logged once ('our own runs held');
// off (the host, no session, a hub, a load, the world's first 30 s) puts back exactly what we disabled.
void PortScenes::SpawnHoldTick(bool on, double now) {
#if ME_GAME == 2
    EngineBridge& eb = EngineBridge::Get();
    if (on && eb.MsSinceWorldStart() < kOwnSpawnWindowMs) on = false;
    if (on != m_holdOn) {
        m_holdOn = on;
        Log(on ? std::string("PortScenes: our spawners follow the host's runs from now (F2697; a client in a mission, 30 s into the world)")
               : std::string("PortScenes: our spawners run by themselves again"));
    }
    if (!on && m_heldCount == 0) return;
    if (on && now < m_holdPollMs) return;
    m_holdPollMs = now + kPollMs;
    for (auto& o : m_ops) {
        if (!o.factory || o.prefab) continue;
        // v0.21.101 (me2-qa 002709, n18 Omega: the 12 BioSeqAct_RespawnFactory held here never ran, since the host's runs of that
        // class aren't replayed (a host-only class in the level data), and the host's enemies were missing here): only the plain
        // SeqAct_ActorFactory, whose host runs PortScenes replays (002704), is held; its subclasses run here as before .99
        if (strcmp(eb.Name(eb.ClassOf(o.op)), "SeqAct_ActorFactory") != 0) continue;
        if (!Alive(o)) { if (o.held && m_heldCount > 0) --m_heldCount; o.held = false; o.heldMask = 0; continue; }
        if (!on || now < o.releaseUntilMs) { ReleaseHold(o); continue; }
        auto& ins = Field<TArray<uint8_t>>(o.op, SeqOp_InputLinks);
        for (int i = 0; ins.Data && i < std::min(ins.Count, 32); ++i) {
            uint32_t& f = Field<uint32_t>(ins.Data + static_cast<size_t>(i) * SeqInputLink_Stride, SeqInputLink_Flags);
            if (f & SeqInputLink_bDisabled) continue;          // the level's own, or ours already
            f |= SeqInputLink_bDisabled;
            o.heldMask |= 1u << i;
        }
        if (!o.held) {
            o.held = true;
            ++m_heldCount;
            if (!o.holdLogged && m_holdLogs < kMaxHoldLogs) {
                o.holdLogged = true;
                ++m_holdLogs;
                Log("PortScenes: spawner " + eb.FullPath(o.op, 12) + " (" + eb.Name(eb.ClassOf(o.op)) + "): our own runs held; the host's runs start it here");
            }
        }
    }
#else
    (void)on; (void)now;
#endif
}

void PortScenes::Report(Op& o) {
    const int32_t c = Field<int32_t>(o.op, SeqOp_ActivateCount);
    if (c == o.lastCount) return;
    o.lastCount = c;
    const double now = EngineBridge::NowMs();
    o.lastRunMs = now;
    NetManager& net = NetManager::Get();
    if (net.IsHost() && net.ConnectedClientCount() > 0) {
        // The fallback when the Activated hook didn't see it: cutscenes and conversations by their count.
        auto sent = m_lastSentMs.find(o.op);
        const bool recent = sent != m_lastSentMs.end() && now - sent->second < 1500.0;
        if (!recent && o.conv) HostSendOp(o.op, kKindConv, kOpInputUnknown, now);
        else if (!recent && o.interp && IsCinematic(o)) HostSendOp(o.op, kKindMatinee, kOpInputUnknown, now);
#if ME_GAME == 2
        // v0.19.85 (000789: no movie was ever sent; OnOpActivated dropped movie ops): the fallback by activate count, as for
        // cutscenes (BioSeqAct_MovieBink.Activated, SFXGame.txt #16385, is what turns on game mode 8)
        else if (!recent && o.movie) HostSendOp(o.op, kKindOp, kOpInputUnknown, now);
#endif
        if (o.interp && (Field<uint32_t>(o.op, Interp_Flags) & Interp_bIsPlaying)) {
            HostSendBindings(o.op);
#if ME_GAME == 2
            if (m_rebinds.size() < 16) m_rebinds.push_back(Rebind{ o.op, now + 1000.0, 2 });   // v0.19.82 (ME3 v0.18.24 O1)
#endif
        }
    }
    if (net.IsClient() && (o.interp || o.attach)) GuardPossessed(o);
}

void PortScenes::HostSendOp(UObject* op, uint8_t kind, uint8_t input, double now) {
    EngineBridge& eb = EngineBridge::Get();
    auto last = m_lastSentMs.find(op);
#if ME_GAME == 2
    // v0.19.82 (ME3 v0.18.25 e16: a start on another input right after one was dropped): one start per activation and input
    if (last != m_lastSentMs.end() && now - last->second < 300.0 && m_lastSentInput[op] == input) return;
#else
    if (last != m_lastSentMs.end() && now - last->second < 300.0) return;   // one start per activation
#endif
    // v0.19.8 (WORKLIST_2026-10-26c E3.4, run 000337: Tuchanka's crater ambient sent and started on the client every
    // 18 s): an ambient conversation (no wheel) stays local, as ME3's barks do. Known after its first run.
    if (kind == kKindConv && PortGame::ConversationOpAmbient(op) == 1) {
        if (m_ambientLogged.insert(op).second)
            Log("PortScenes: " + eb.FullPath(op, 12) + " plays an ambient conversation; it stays local (not sent again)");
        return;
    }
    m_lastSentMs[op] = now;
    m_lastSentInput[op] = input;
    KismetOpStartPacket p{};
    p.kind = static_cast<KismetOpKind>(kind);
    p.inputIndex = input;
    p.hostActivateCount = Field<int32_t>(op, SeqOp_ActivateCount);
    const std::string path = eb.FullPath(op, 12);
    CopyToField(p.path, path);
    p.pathHash = Fnv1a32(p.path);
    NetManager::Get().Broadcast(CH_WORLD, p, true);
    ++m_sent;
    if (m_logs < kMaxLogsPerMap) {
        ++m_logs;
        Log(std::string("PortScenes: told clients the host started ") + eb.Name(eb.ClassOf(op)) + " " + path + " (input " +
            (input == kOpInputUnknown ? std::string("?") : std::to_string(input)) + ")");
    }
}

void PortScenes::HostSendBindings(UObject* interp) {
    EngineBridge& eb = EngineBridge::Get();
    char pathField[kMaxKismetPath] = {0};
    CopyToField(pathField, eb.FullPath(interp, 12));
    const uint32_t hash = Fnv1a32(pathField);
    auto& groups = Field<TArray<UObject*>>(interp, Interp_GroupInst);
    int sent = 0;
    for (int i = 0; groups.Data && i < std::min(groups.Count, 48) && sent < 24; ++i) {
        UObject* gi = groups.Data[i];
        if (!gi || !IsValidReadPtr(gi, InterpGroupInst_GroupActor + 8)) continue;
        UObject* g = Field<UObject*>(gi, InterpGroupInst_Group);
        UObject* a = Field<UObject*>(gi, InterpGroupInst_GroupActor);
        if (!g || !a || eb.IsPendingKill(a) || eb.IsA(g, "InterpGroupDirector")) continue;
        KismetOpBindPacket b{};
        b.opPathHash = hash;
        CopyToField(b.groupName, eb.FNameToString(Field<FNameRaw>(g, InterpGroup_GroupName)));
        CopyToField(b.actorClass, std::string(eb.Name(eb.ClassOf(a))));
        CopyToField(b.actorPath, eb.FullPath(a, 12));
        if (eb.IsA(a, "Actor") && !(Field<uint32_t>(a, Actor_HiddenFlags) & Actor_bHidden)) b.flags |= kOpBindHostShown;   // v0.19.82
        if (eb.IsA(a, "Actor")) { const FVector at = eb.Location(static_cast<AActor*>(a)); b.posX = at.X; b.posY = at.Y; b.posZ = at.Z; }
        NetManager::Get().Broadcast(CH_WORLD, b, true);
        ++sent;
    }
}

void PortScenes::HandleOpStart(const KismetOpStartPacket& p) {
    PendingStart ps;
    ps.path = SafeString(p.path);
    ps.hash = p.pathHash;
    ps.kind = static_cast<uint8_t>(p.kind);
    ps.input = p.inputIndex;
    ps.arrivedMs = EngineBridge::NowMs();
    m_starts.push_back(ps);
    if (m_starts.size() > 64) m_starts.erase(m_starts.begin());
}

void PortScenes::HandleOpBind(const KismetOpBindPacket& p) {
    std::vector<Bind>& list = m_binds[p.opPathHash];
    const std::string group = SafeString(p.groupName);
    for (Bind& b : list)
        if (b.group == group) { b.actorPath = SafeString(p.actorPath); b.actorClass = SafeString(p.actorClass); b.pos = FVector(p.posX, p.posY, p.posZ); b.applied = false;
                                b.hostShown = (p.flags & kOpBindHostShown) != 0; return; }
    if (list.size() >= 32) return;
    Bind b;
    b.group = group;
    b.actorPath = SafeString(p.actorPath);
    b.actorClass = SafeString(p.actorClass);
    b.pos = FVector(p.posX, p.posY, p.posZ);
    b.hostShown = (p.flags & kOpBindHostShown) != 0;
    list.push_back(b);
    if (m_binds.size() > 256) m_binds.clear();
}

#if ME_GAME == 2
// v0.21.102 (n18, me2-qa 002723: the host's Omega RespawnFactory runs, started here, spawned nothing: '0 spawn points, spawned 0'):
// BioSeqAct_RespawnFactory.Activated takes its spawn points from its SFXCombatStateData's m_SpawnRequest (ME2 dump, e.g.
// BioD_ArvLvl1_650Cells.txt #49), which the level's BioSeqAct_SpawnLocation fills (AttemptSpawn -> RequestSpawn, #85) just before its
// Request Spawn output reaches the factory (directly or through a SeqAct_Switch: BioD_OmgPrA_202Warzone SpawnLocation_5 -> Switch_1 ->
// RespawnFactory_11). When our own chain didn't run (the reason we start the host's run here), the request is empty. So before the
// start: the spawn points of the SpawnLocation(s) in the factory's sequence that feed it (their SeqVar_Object variables) go into the
// combat data through the game's own RequestSpawn. Returns a note for the log line ('' when the op isn't a respawn factory).
// A property's offset by name (ME3's EngineBridge::PropertyOffset, which the shared header declares for ME3 only), for the
// SFXGameContent classes the LE2 SDK doesn't have. The Offset field of a UProperty is found once from Actor.Tag and Pawn.Controller.
static int32_t PropertyOffsetLE2(EngineBridge& eb, UClass* cls, const char* name) {
    static int32_t s_field = -1;
    static bool s_tried = false;
    UClass* propClass = eb.FindClass("Property");
    auto find = [&](UClass* c, const char* n) -> UObject* {
        for (int depth = 0; c && depth < 32; ++depth, c = Field<UClass*>(c, Field_SuperField)) {
            UObject* f = Field<UObject*>(c, Struct_Children);
            for (int k = 0; f && k < 4096; ++k, f = Field<UObject*>(f, Field_Next))
                if (propClass && eb.IsA(f, propClass) && strcmp(eb.Name(f), n) == 0) return f;
        }
        return nullptr;
    };
    if (!s_tried) {
        s_tried = true;
        UObject* tag = find(eb.FindClass("Actor"), "Tag");
        UObject* ctrl = find(eb.FindClass("Pawn"), "Controller");
        for (int32_t o = 0x70; tag && ctrl && o < 0xC0; o += 4)
            if (Field<int32_t>(tag, o) == static_cast<int32_t>(Actor_Tag) && Field<int32_t>(ctrl, o) == static_cast<int32_t>(Pawn_Controller)) { s_field = o; break; }
        char hex[16];
        snprintf(hex, sizeof(hex), "0x%X", static_cast<unsigned>(s_field));
        Log(s_field >= 0 ? "PortScenes: property offsets found at UProperty+" + std::string(hex) + " (checked on Actor.Tag and Pawn.Controller)"
                         : std::string("PortScenes: property offsets NOT found: lookups by name are off"));
    }
    UObject* p = (s_field >= 0 && cls) ? find(cls, name) : nullptr;
    return p ? Field<int32_t>(p, s_field) : -1;
}
static bool OutputsReach(EngineBridge& eb, UObject* from, UObject* target, int depth) {
    auto& outs = Field<TArray<uint8_t>>(from, SeqOp_OutputLinks);
    for (int i = 0; outs.Data && i < outs.Count && i < 16; ++i) {
        auto& links = Field<TArray<uint8_t>>(outs.Data + static_cast<size_t>(i) * SeqOutputLink_Stride, SeqOutputLink_Links);
        for (int k = 0; links.Data && k < links.Count && k < 32; ++k) {
            UObject* to = Field<UObject*>(links.Data + static_cast<size_t>(k) * SeqOutputInputLink_Stride, SeqOutputInputLink_LinkedOp);
            if (!to || !eb.IsLiveObject(to)) continue;
            if (to == target) return true;
            if (depth > 0 && eb.IsA(to, "SeqAct_Switch") && OutputsReach(eb, to, target, depth - 1)) return true;
        }
    }
    return false;
}
static std::string PrimeRespawnFactory(EngineBridge& eb, UObject* op) {
    if (!op || !eb.IsA(op, "BioSeqAct_RespawnFactory")) return "";
    UObject* data = nullptr;
    auto& vl = Field<TArray<uint8_t>>(op, SeqOp_VariableLinks);
    for (int i = 0; vl.Data && i < vl.Count && i < 16 && !data; ++i) {
        auto& vars = Field<TArray<UObject*>>(vl.Data + static_cast<size_t>(i) * SeqVarLink_Stride, SeqVarLink_LinkedVariables);
        for (int k = 0; vars.Data && k < vars.Count && k < 16 && !data; ++k) {
            UObject* v = vars.Data[k];
            if (!v || !eb.IsLiveObject(v) || !eb.IsA(v, "BioSeqVar_CombatState")) continue;
            const int32_t off = PropertyOffsetLE2(eb, eb.ClassOf(v), "m_oCombatStateData");
            UObject* d = off > 0 ? Field<UObject*>(v, off) : nullptr;
            if (d && eb.IsLiveObject(d) && eb.IsA(d, "SFXCombatStateData")) data = d;
        }
    }
    if (!data) return "; a respawn factory without combat state data: started as it is";
    UObject* seq = Field<UObject*>(op, SeqObj_ParentSequence);
    UClass* locCls = eb.FindClass("BioSeqAct_SpawnLocation");
    TArray<UObject*>* objs = eb.GObjects();
    std::vector<UObject*> points;
    std::string from;
    for (int i = 0; locCls && seq && objs && objs->Data && i < objs->Count; ++i) {
        UObject* o = objs->Data[i];
        if (!o || !eb.IsA(o, locCls) || Field<UObject*>(o, SeqObj_ParentSequence) != seq || !OutputsReach(eb, o, op, 1)) continue;
        from += (from.empty() ? "" : ", ") + eb.NameWithNumber(o);
        auto& lvl = Field<TArray<uint8_t>>(o, SeqOp_VariableLinks);
        for (int j = 0; lvl.Data && j < lvl.Count && j < 16; ++j) {
            auto& vars = Field<TArray<UObject*>>(lvl.Data + static_cast<size_t>(j) * SeqVarLink_Stride, SeqVarLink_LinkedVariables);
            for (int k = 0; vars.Data && k < vars.Count && k < 32; ++k) {
                UObject* v = vars.Data[k];
                if (!v || !eb.IsLiveObject(v) || !eb.IsA(v, "SeqVar_Object")) continue;
                UObject* a = Field<UObject*>(v, SeqVarObject_ObjValue);
                if (a && eb.IsLiveObject(a) && eb.IsA(a, "Actor") && std::find(points.begin(), points.end(), a) == points.end() && points.size() < 64) points.push_back(a);
            }
        }
    }
    if (points.empty()) return "; its spawn locations here name no spawn points" + (from.empty() ? std::string(" (none feed it)") : " (" + from + ")");
    Parms::RequestSpawn r{};
    r.nmRequesterName = Field<FNameRaw>(op, Object_Name);
    r.aoSpawnPoints.Data = points.data();   // the script copies the array into m_SpawnRequest (a parameter is never freed by the callee)
    r.aoSpawnPoints.Count = static_cast<int32_t>(points.size());
    r.aoSpawnPoints.Max = static_cast<int32_t>(points.size());
    const bool ok = eb.Call(data, "RequestSpawn", "SFXCombatStateData", &r);
    return "; its combat data's spawn request " + std::string(ok ? "set to " : "could NOT be set to ") + std::to_string(points.size()) + " spawn point(s) of " + from +
           " (our own chain didn't run)";
}
#endif

void PortScenes::ClientApplyOpStarts(double now) {
    if (m_starts.empty()) { m_hubHoldMs = 0; return; }
    EngineBridge& eb = EngineBridge::Get();
    const bool hub = !eb.InMission();
    std::vector<PendingStart> keep;
    for (PendingStart& ps : m_starts) {
        const char* kind = ps.kind == kKindConv ? "conversation op" : ps.kind == kKindOp ? "op" : "cutscene";
        // v0.19.9 (D1): in a hub the host sends only its talks with our squadmate; anything else waits as before (a mission's)
        if (hub && ps.kind != kKindConv) { keep.push_back(ps); continue; }
        if (!ps.op) {                                   // among the ops we watch (same path on both machines)
            for (auto& o : m_ops)
                if (Alive(o) && Fnv1a32(eb.FullPath(o.op, 12).c_str()) == ps.hash) { ps.op = o.op; break; }
            if (!ps.op) {
                // R1.3: its level is still streaming in here: wait for it (up to 3 minutes) instead of dropping it
                const bool loading = PortWorld::Get().LevelStillLoading(ps.path, now - ps.arrivedMs < 180000.0);
                if (now - ps.arrivedMs > kOpStartTtlMs && !loading) Log(std::string("PortScenes: the host's ") + kind + " " + ps.path + " was not found here; not started");
                else keep.push_back(ps);
                continue;
            }
            ps.countAtArrival = Field<int32_t>(ps.op, SeqOp_ActivateCount);
            if (Op* o = FindOp(ps.op)) ps.ranJustBefore = o->lastRunMs > 0 && ps.arrivedMs - o->lastRunMs < 3000.0;
        }
        if (eb.IsPendingKill(ps.op)) { Log(std::string("PortScenes: the host's ") + kind + " " + ps.path + " was unloaded here"); continue; }
        if (Field<int32_t>(ps.op, SeqOp_ActivateCount) > ps.countAtArrival || ps.ranJustBefore) continue;   // ours ran it
        Op* heldOp = FindOp(ps.op);   // v0.21.99 (ME2): a held spawner can't run here by itself: start the host's run at once
        const bool heldSpawner = heldOp && heldOp->held;
        if (!heldSpawner && now - ps.arrivedMs < (hub ? kHubStartDelayMs : kOpStartDelayMs)) { keep.push_back(ps); continue; }
#if ME_GAME == 1
        // v0.21.205 (E2442-1, 002442/002464: a wall instead of the talk in 3 of 6): the host lends our squadmate 1.5 s into its talk, as
        // long as we wait to start ours, so either came first; started while we still played the squadmate, the talk's camera stayed wrong.
        // A talk of a mission waits for the lend (no longer than kMissionLendWaitMs: lending can be off)
        if (!hub && ps.kind == kKindConv) {
            if (PortSquad::Get().PossessedPawn()) m_possessedSeenMs = now;
            const bool held = now - m_possessedSeenMs < kLendSettleMs;
            if (held && now - ps.arrivedMs < kOpStartDelayMs + kMissionLendWaitMs) {
                if (!ps.lendWaitLogged) {
                    ps.lendWaitLogged = true;
                    Log("PortScenes: the host's conversation op " + ps.path + " waits for our squadmate to be lent");
                }
                keep.push_back(ps);
                continue;
            }
            if (held) Log("PortScenes: the host's conversation op " + ps.path + ": no lend came; started while we play our squadmate");
        }
        // v0.20.104: a host cutscene waits while our own movie plays and 2 s after (60 s cap); dropped above if our chain runs it
        if (ps.kind != kKindConv && now - ps.arrivedMs < 60000.0 && m_oursSceneMs > 0 && now - m_oursSceneMs < 2000.0) {
            if (!ps.waitLogged) {
                ps.waitLogged = true;
                Log("PortScenes: the host's " + std::string(kind) + " " + ps.path + " waits: our own " + m_oursSceneName + " still plays (our chain may start it)");
            }
            keep.push_back(ps);
            continue;
        }
#endif
#if ME_GAME == 2
        // v0.19.137 (000979-000989, every arrival run: part2's SeqAct_Toggle_0 'host 1, here 2'): the host's op is fed here by our
        // own copy of a matinee that still plays (our copy started ~1.6 s after the host's, so the host's Completed came first and
        // we replayed it 1.5 s later, then our matinee ran it again). Wait for our matinee (30 s cap); dropped above if it runs it.
        if (ps.kind != kKindConv && now - ps.arrivedMs < 30000.0) {
            std::string feeder;
            if (OurPlayingMatineeFeeds(ps.op, ps.input, feeder)) {
                if (!ps.feederLogged) {
                    ps.feederLogged = true;
                    Log(std::string("PortScenes: the host's ") + kind + " " + ps.path + " waits: our own " + feeder + " still plays and leads to it");
                }
                keep.push_back(ps);
                continue;
            }
        }
        // v0.19.91 (000812/000813: a host movie we started while our own copy of the matinee before it still played stayed
        // queued, alone, and never ran; in every pass our own chain started it or ours came after): our chain goes first. A host
        // movie waits 4 s and while a cutscene of ours plays (up to 30 s), and is dropped above if our chain runs it meanwhile.
        // v0.19.93 (v0.19.89-v0.19.92: the arrival's second movie played in every run where our own chain ran part4 and in none
        // where the host's part4 op came first and we started its matinee while our own copy of the scene before it still played):
        // a host cutscene waits while our own chain is mid-scene (a movie, game mode 8, or a cutscene of ours, and 2 s after), and
        // is dropped above if our chain runs it meanwhile (30 s cap)
        if (kHoldCutsceneWhileOursPlays && ps.kind == kKindMatinee && now - ps.arrivedMs < 30000.0 && m_oursSceneMs > 0 && now - m_oursSceneMs < 2000.0) {
            if (!ps.waitLogged) {
                ps.waitLogged = true;
                Log("PortScenes: the host's cutscene " + ps.path + " waits: our own " + m_oursSceneName + " still plays (our chain may start it)");
            }
            keep.push_back(ps);
            continue;
        }
        if (Op* mo = FindOp(ps.op); kMovieWaitsForOurChain && mo && mo->movie && now - ps.arrivedMs < 30000.0) {
            std::string ours;
            if (now - ps.arrivedMs < 4000.0 || OurCinematicPlaying(&ours)) {
                if (!ps.waitLogged && !ours.empty()) {
                    ps.waitLogged = true;
                    Log("PortScenes: the host's movie " + ps.path + " waits for our own chain (our " + ours + " still plays)");
                }
                keep.push_back(ps);
                continue;
            }
        }
#endif
        // v0.20.5: a talk with our squadmate in it starts once it is lent (as before; ME1 would hide our body in it): a
        // second for the lend to come, then it plays as a near player's talk
        if (hub && !PortBorrow::Get().MineLent() && now - ps.arrivedMs < kHubLendGraceMs) { keep.push_back(ps); continue; }
        // v0.19.9 (D1): the host's talk plays here once we no longer control our squadmate (else it would be the talk's
        // player). v0.20.5 (ME1 WORKLIST_2026-10-29 item 1): the host also sends it when we are near or asked for it, so our
        // squadmate needn't be lent: we let it go (PortSquad, while HubWatching) and Shepard plays the talk
        if (hub && PortSquad::Get().PossessedPawn()) {
            if (m_hubHoldMs <= 0) {
                m_hubHoldMs = now;
                Log(std::string("PortScenes: the host's ") + kind + " " + ps.path + ": we let our squadmate go to watch it");
            }
            if (now - ps.arrivedMs < kOpStartTtlMs) { keep.push_back(ps); continue; }
            Log(std::string("PortScenes: the host's ") + kind + " " + ps.path + ": not started here, we still controlled our squadmate after " +
                std::to_string(static_cast<int>(kOpStartTtlMs / 1000)) + " s");
            continue;
        }
        // v0.20.5: an op in a room our game doesn't show doesn't run (its Kismet sleeps): wait for the room, as for loading
        if (hub) {
            const size_t dot = ps.path.find('.');
            const std::string pkg = dot == std::string::npos ? ps.path : ps.path.substr(0, dot);
            const int st = eb.StreamingLevelState(pkg);
            if (st == 0 || st == 1) {
                if (now - ps.arrivedMs < kOpStartTtlMs) { keep.push_back(ps); continue; }
                Log(std::string("PortScenes: the host's ") + kind + " " + ps.path + ": not started here, its level " + pkg + " is " +
                    (st == 1 ? "loaded, not shown" : "not loaded") + " here (we are too far from it)");
                continue;
            }
        }
        const bool isInterp = eb.IsA(ps.op, "SeqAct_Interp");
        int input = ps.input;
        if (input == kOpInputUnknown) input = isInterp ? 0 : std::max(0, InputByName(ps.op, "Toggle"));   // unknown = Play / Toggle
        auto& ins = Field<TArray<uint8_t>>(ps.op, SeqOp_InputLinks);
        if (!ins.Data || input >= ins.Count) { Log(std::string("PortScenes: the host's ") + kind + " " + ps.path + ": input " + std::to_string(input) + " doesn't exist here"); continue; }
        std::string skip;
        if (ps.kind != kKindConv && isInterp && input == 0 && (Field<uint32_t>(ps.op, Interp_Flags) & Interp_bIsPlaying)) skip = "it is already playing here";
        else if (ps.kind == kKindConv) {
            PortGame::ConvState c;
            // v0.21.32 (the 17 Nov session's B8: Opold's talk never started on the client, "already running" twice): which one
            if (PortGame::ReadConversation(c) && c.active && !c.ended) {
                EngineBridge& eb2 = EngineBridge::Get();
                skip = "a conversation is already running here (" + eb2.NameWithNumber(c.conv) + ", resref " + std::to_string(c.resRef) + ", entry " +
                       std::to_string(c.entry) + ", owner " + (c.owner ? eb2.NameWithNumber(c.owner) : std::string("none")) + ")";
            }
        }
        if (!skip.empty()) { Log(std::string("PortScenes: the host's ") + kind + " " + ps.path + ": not started here, " + skip); continue; }
        std::string bound;
        auto bit = m_binds.find(ps.hash);
        if (bit != m_binds.end() && isInterp) {
            const int n = ApplyBindings(ps.op, bit->second);
            if (n) bound = "; " + std::to_string(n) + " groups bound to the host's actors";
        }
#if ME_GAME == 2
        Op* movieOp = FindOp(ps.op);
        const bool isMovie = movieOp && movieOp->movie;
        const int32_t movieCount = Field<int32_t>(ps.op, SeqOp_ActivateCount);
        const bool movieActive = (Field<uint32_t>(ps.op, SeqOp_Flags) & 0x1u) != 0;
#endif
        UObject* startOp = ps.op;
        int startInput = input;
        std::string via;
#if ME_GAME == 2
        // v0.19.90 (000807/000808 passed, 000809 failed: in the failure we started part4's matinee inside its idle
        // ANIMCUTSCENE_ sub-sequence, and the arrival's next movie then never activated; in the passes our own chain had run
        // part4 through the sub-sequence's input): a host cutscene's matinee whose nested sub-sequence is idle and has one input
        // starts through that input, so its Kismet runs the chain the game's own does (the matinee, then FinishSequence and
        // the sub-sequence's Completed output)
        if (kStartThroughSubSequence && isInterp && ps.kind == kKindMatinee && input == 0) {
            UObject* sub = Field<UObject*>(ps.op, SeqObj_ParentSequence);
            UObject* outer = sub && eb.IsLiveObject(sub) ? Field<UObject*>(sub, SeqObj_ParentSequence) : nullptr;
            if (outer && eb.IsA(sub, "Sequence") && !eb.IsA(sub, "PrefabSequence") && !(Field<uint32_t>(sub, SeqOp_Flags) & 0x1u)) {
                auto& sins = Field<TArray<uint8_t>>(sub, SeqOp_InputLinks);
                if (sins.Data && sins.Count == 1) {
                    startOp = sub;
                    startInput = 0;
                    via = " through its sub-sequence " + eb.NameWithNumber(sub) + "'s input (as the game's own chain starts it)";
                }
            }
        }
#endif
#if ME_GAME == 2
        if (heldSpawner) {   // v0.21.99: the host ran this spawner: let it run here once
            heldOp->releaseUntilMs = now + kHostSpawnReleaseMs;
            ReleaseHold(*heldOp);
            if (m_holdLogs < kMaxHoldLogs) { ++m_holdLogs; Log("PortScenes: the host ran spawner " + ps.path + ": started here"); }
        }
        if (NetManager::Get().IsClient() && startOp == ps.op && startInput == 0) via += PrimeRespawnFactory(eb, startOp);   // v0.21.102 (n18)
#endif
        Parms::ForceActivateInput f{ startInput };
        const bool called = eb.Call(startOp, "ForceActivateInput", "SequenceOp", &f);
        ++m_started;
#if ME_GAME == 2
        if (called && NetManager::Get().IsClient()) DriveIfOrphaned(startOp, ps.path, now);   // v0.19.129 (O1)
#endif
        if (called && NetManager::Get().IsClient() && !hub && ps.kind != kKindConv && m_keptScenes.size() < 16) {   // v0.19.130
            const size_t dot = ps.path.find('.');
            m_keptScenes.push_back(KeptScene{ ps.op, dot == std::string::npos ? ps.path : ps.path.substr(0, dot), ps.path, now + 120000.0, eb.WorldEpoch() });
        }
#if ME_GAME == 2
        if (called && isMovie && m_movieWatch.size() < 8) {
            m_movieWatch.push_back(MovieWatch{ ps.op, movieCount, movieActive, now, 0, ps.path });
            if (movieActive) Log("PortScenes: the host's movie " + ps.path + " was already running here when we started it (count " + std::to_string(movieCount) + ")");
            std::string copies;
            const size_t n = SamePathOps(ps.op, &copies).size();
            Log("PortScenes: the host's movie " + ps.path + ": " + std::to_string(n) + " live object(s) with its path here:" + copies);
        }
#endif
#if ME_GAME == 2
        if (called && isInterp && bit != m_binds.end()) {   // v0.19.82 (ME3 v0.18.22 S6, v0.18.24 O1)
            std::string shown;
            if (ShowHostShownGroups(ps.op, bit->second, shown)) bound += "; shown as on the host:" + shown;
        }
        if (called && isInterp && m_showWatch.size() < 16) m_showWatch.push_back(ShowWatch{ ps.op, ps.hash, now + 8000.0 });
        // v0.19.89 (000804): we start a matinee inside its sub-sequence, not through the sub-sequence's input; that sequence's state
        if (called && isInterp) {
            static int s_seqLogs = 0;
            UObject* seq = Field<UObject*>(ps.op, SeqObj_ParentSequence);
            if (seq && eb.IsLiveObject(seq) && s_seqLogs++ < 30)
                Log("PortScenes: the host's " + std::string(kind) + " " + eb.FullPath(ps.op, 3) + " sits in " + eb.NameWithNumber(seq) + ": that sequence is " +
                    ((Field<uint32_t>(seq, SeqOp_Flags) & 0x1u) ? "running" : "idle") + " (count " + std::to_string(Field<int32_t>(seq, SeqOp_ActivateCount)) + ")");
        }
#endif
        const std::string inName = EngineBridge::FStringToUtf8(Field<FStringRaw>(ins.Data + static_cast<size_t>(input) * SeqInputLink_Stride, 0));
        Log(std::string("PortScenes: started the host's ") + kind + " " + ps.path + " here on input " + std::to_string(input) +
            (inName.empty() ? "" : " (" + inName + ")") + " (its trigger didn't run here " +
            std::to_string(static_cast<int>(now - ps.arrivedMs)) + " ms after the host's start)" + via + ": " + (called ? "OK" : "FAILED") + bound);
        if (hub && called) {   // v0.19.9 (D1): the host's talk with our squadmate; v0.20.5: or near us / asked for by us
            const PortGame::SquadInfo* info = PortGame::Info(PortSquad::Get().ClaimOf(NetManager::Get().MySlot()));
            const bool lent = PortBorrow::Get().MineLent();
            const bool fresh = !m_hubWatch.active;
            m_hubHoldMs = 0;   // the watch holds our squadmate back from here
            if (fresh) {
                m_hubWatch = HubWatch{};
                m_hubWatch.active = true;
                m_hubWatch.startMs = now;
                m_hubWatch.epoch = eb.WorldEpoch();
                // ME1's hubs: our squadmate's body follows our hidden Shepard, so Shepard goes back where it stood after the talk
                if (PortGame::HubBodyMode())
                    if (APawn* me = eb.PlayerPawn()) { m_hubWatch.shepard = me; m_hubWatch.pos = eb.Location(me); m_hubWatch.yaw = eb.Rotation(me).Yaw; }
            }
            Log(std::string("PortScenes: the host's hub scene ") + (lent ? std::string("with ") + (info ? info->name : "our squadmate") + " (lent to it)"
                                                                          : std::string("(we are near the host or asked for it)")) + ": we watch it" +
                (m_hubWatch.shepard ? " (our position is kept for after)" : "") + (fresh ? "" : " (the same scene goes on)"));
        }
    }
    if (m_hubHoldMs > 0) {   // v0.20.5: the hold ends with its talk (started, or dropped above)
        bool waiting = false;
        for (const PendingStart& k : keep) waiting = waiting || k.kind == kKindConv;
        if (!waiting) m_hubHoldMs = 0;
    }
    m_starts.swap(keep);
}

// v0.19.9 (D1). Host: which players' squadmates a hub conversation op uses: one of its object variables (or that pawn's
// controller), or, once the conversation runs, its owner, speaker or listener.
uint8_t PortScenes::HubTalkSlots(UObject* op, std::string* why) const {
    EngineBridge& eb = EngineBridge::Get();
    NetManager& net = NetManager::Get();
    PortSquad& squad = PortSquad::Get();
    std::vector<UObject*> actors;
    UClass* objVar = eb.FindClass("SeqVar_Object");
    auto& links = Field<TArray<uint8_t>>(op, SeqOp_VariableLinks);
    for (int l = 0; objVar && links.Data && l < std::min(links.Count, 24); ++l) {
        auto& vars = Field<TArray<UObject*>>(links.Data + static_cast<size_t>(l) * SeqVarLink_Stride, SeqVarLink_LinkedVariables);
        for (int v = 0; vars.Data && v < std::min(vars.Count, 8); ++v) {
            UObject* var = vars.Data[v];
            if (!var || !eb.IsA(var, objVar) || eb.IsA(var, "SeqVar_Player")) continue;
            if (UObject* a = Field<UObject*>(var, SeqVarObject_ObjValue)) actors.push_back(a);
        }
    }
    PortGame::ConvState c;
    const bool conv = PortGame::ReadConversation(c) && c.active && !c.ended;
    uint8_t mask = 0;
    for (uint8_t s = 1; s < kMaxPlayers; ++s) {
        if (!net.IsSlotReady(s) || !squad.ClaimOf(s)) continue;
        APawn* p = squad.FindCompanion(squad.ClaimOf(s));
        if (!p) continue;
        UObject* ctrl = eb.ControllerOf(p);
        const char* how = nullptr;
        for (UObject* a : actors) if (a == p || (ctrl && a == ctrl)) { how = "one of its object variables"; break; }
        if (!how && conv && (c.owner == p || c.speaker == p || c.listener == p)) how = "the conversation's owner, speaker or listener";
        if (!how) continue;
        mask |= static_cast<uint8_t>(1u << s);
        const PortGame::SquadInfo* info = PortGame::Info(squad.ClaimOf(s));
        why[s] = std::string("its ") + (info ? info->name : "squadmate") + " is in it (" + how + ")";
    }
    return mask;
}

// v0.20.5 (ME1 WORKLIST_2026-10-29 item 1, 000460: Chakwas's talk, asked for by Player 2 standing 249 units away, "uses no
// squadmate a player plays; it stays the host's"): the player who asked for the talk, and every player within kHubNearUnits
// of our Shepard by its latest transform. notWhy: the others and why not.
uint8_t PortScenes::HubNearSlots(const HubTalk& t, std::string* why, std::string* notWhy) const {
    EngineBridge& eb = EngineBridge::Get();
    NetManager& net = NetManager::Get();
    APawn* me = eb.PlayerPawn();
    // v0.19.67 (ME2; ME3 v0.18.57 X1): a briefing level's talk goes to every player, however far
    const std::string path = t.op ? eb.FullPath(t.op, 12) : std::string();
    const std::string level = path.substr(0, path.find('.'));
    const bool briefing = !level.empty() && PortGame::IsBriefingLevel(level);
    uint8_t mask = 0;
    for (uint8_t s = 1; s < kMaxPlayers; ++s) {
        if (!net.IsSlotReady(s)) continue;
        FVector at;
        const bool known = me && PortSquad::Get().RecentPosition(s, at, kHubPosMaxAgeMs);
        const float d = known ? (at - eb.Location(me)).Size() : -1.0f;
        char dist[48];
        snprintf(dist, sizeof(dist), "%.0f units from our Shepard", d);
        if (s == t.askedBy) why[s] = std::string("it asked for this talk") + (known ? std::string(", ") + dist : std::string());
        else if (briefing) why[s] = "a briefing (" + level + "): every player watches it" + (known ? std::string(", ") + dist : std::string());
        else if (known && d <= kHubNearUnits) why[s] = std::string("near: ") + dist;
        else { notWhy[s] = known ? std::string(dist) : std::string("its position is unknown (no transform in 3 s)"); continue; }
        mask |= static_cast<uint8_t>(1u << s);
    }
    return mask;
}

void PortScenes::HostSendHubOp(UObject* op, uint8_t input, uint8_t slot) {
    EngineBridge& eb = EngineBridge::Get();
    KismetOpStartPacket p{};
    p.kind = KismetOpKind::Conversation;
    p.inputIndex = input;
    p.hostActivateCount = Field<int32_t>(op, SeqOp_ActivateCount);
    CopyToField(p.path, eb.FullPath(op, 12));
    p.pathHash = Fnv1a32(p.path);
    NetManager::Get().SendToSlot(slot, CH_WORLD, p, true);
    ++m_sent;
}

int PortScenes::HostHubTalkState(double now) const {
    if (m_lastHubTalkMs <= 0 || now - m_lastHubTalkMs > 300000.0) return -2;
    if (m_lastHubTalkSent) return 1;
    return now - m_lastHubTalkMs < kHubTalkWaitMs + kPollMs ? -1 : 0;
}

void PortScenes::HostHubTalkTick(double now) {
    EngineBridge& eb = EngineBridge::Get();
    std::vector<HubTalk> keep;
    // Only once our game is in a conversation (an ambient one never puts it there) or a cutscene
    const int mode = eb.CurrentGameMode();
    const bool talking = PortGame::IsConversationMode(mode) || PortGame::IsCinematicMode(mode);
    for (HubTalk& t : m_hubTalks) {
        if (eb.IsPendingKill(t.op)) continue;
        bool ambient = PortGame::ConversationOpAmbient(t.op) == 1;   // E3.4: an ambient conversation stays local
        if (!ambient) {   // ME3 v0.18.4 S4.1: an "Amb..." sequence or an ambient op class
            std::string path = eb.FullPath(t.op, 12), cls = eb.Name(eb.ClassOf(t.op));
            for (auto& ch : path) ch = static_cast<char>(tolower(static_cast<unsigned char>(ch)));
            for (auto& ch : cls) ch = static_cast<char>(tolower(static_cast<unsigned char>(ch)));
            ambient = path.find(".amb") != std::string::npos || path.find("_amb") != std::string::npos || cls.find("ambient") != std::string::npos;
        }
        if (ambient) {
#if ME_GAME == 1
            // v0.21.18 (ME1, the 13 Nov session's B2: a one-liner a client asked for played for the host and that client, not for
            // the other client): a one-liner a player asked for goes to the other players near us too (once, as a hub talk);
            // the asker played it already, and barks nobody asked for stay local as before
            if (t.askedBy) {
                std::string nearWhy[kMaxPlayers], notWhy[kMaxPlayers];
                const uint8_t to = static_cast<uint8_t>(HubNearSlots(t, nearWhy, notWhy) & ~(1u << t.askedBy) & ~t.sentMask);
                std::string sent;
                for (uint8_t s = 1; s < kMaxPlayers; ++s)
                    if (to & (1u << s)) { HostSendHubOp(t.op, t.input, s); sent += (sent.empty() ? "" : ", ") + PortSquad::Get().PlayerName(s) + " (" + nearWhy[s] + ")"; }
                t.sentMask |= to;
                Log("PortScenes: " + eb.FullPath(t.op, 12) + " is a one-liner " + PortSquad::Get().PlayerName(t.askedBy) + " asked for: " +
                    (sent.empty() ? std::string("no other player near us") : "sent to " + sent));
                continue;
            }
#endif
            if (m_ambientLogged.insert(t.op).second)
                Log("PortScenes: " + eb.FullPath(t.op, 12) + " plays an ambient conversation; it stays local (not sent again)");
            continue;
        }
        // v0.19.9: players whose squadmate is in it (however far); v0.20.5: the player who asked for it, and players near us
        std::string why[kMaxPlayers], nearWhy[kMaxPlayers], notWhy[kMaxPlayers];
        uint8_t mask = talking ? HubTalkSlots(t.op, why) : 0;
        const uint8_t nearMask = HubNearSlots(t, nearWhy, notWhy);
        if (talking) mask |= nearMask;
        const uint8_t fresh = static_cast<uint8_t>(mask & ~t.sentMask);
        if (fresh) {
            std::string sent, notSent;
            for (uint8_t s = 1; s < kMaxPlayers; ++s) {
                const std::string reason = why[s].empty() ? nearWhy[s] : nearWhy[s].empty() ? why[s] : why[s] + "; " + nearWhy[s];
                if (fresh & (1u << s)) {
                    HostSendHubOp(t.op, t.input, s);
                    sent += (sent.empty() ? "" : ", ") + PortSquad::Get().PlayerName(s) + " (" + reason + ")";
                } else if (!(t.sentMask & (1u << s)) && !notWhy[s].empty()) {
                    notSent += (notSent.empty() ? "" : ", ") + PortSquad::Get().PlayerName(s) + " (" + notWhy[s] + ")";
                }
            }
            t.sentMask |= fresh;
            if (t.atMs >= m_lastHubTalkMs) m_lastHubTalkSent |= fresh;
            Log("PortScenes: the host's hub talk " + eb.FullPath(t.op, 12) + " (input " + (t.input == kOpInputUnknown ? std::string("?") : std::to_string(t.input)) +
                "): sent to " + sent + (notSent.empty() ? "" : "; not to " + notSent) + " (" + std::to_string(static_cast<int>(now - t.atMs)) + " ms after the start)");
        }
        if (now - t.atMs < kHubTalkWaitMs) { keep.push_back(t); continue; }
        if (!t.sentMask && m_logs < kMaxLogsPerMap) {
            ++m_logs;
            std::string notSent;
            for (uint8_t s = 1; s < kMaxPlayers; ++s)
                if (!notWhy[s].empty()) notSent += (notSent.empty() ? "" : ", ") + PortSquad::Get().PlayerName(s) + " (" + notWhy[s] + ")";
            Log("PortScenes: the host's hub talk " + eb.FullPath(t.op, 12) + " uses no squadmate a player plays and no player asked for it or is within " +
                std::to_string(static_cast<int>(kHubNearUnits)) + " units" + (notSent.empty() ? std::string() : ": " + notSent) +
                "; it stays the host's");
        }
    }
    m_hubTalks.swap(keep);
}

// v0.19.9 (D1). Client: the host's talk with our squadmate is over here once our game has been out of conversation and
// cutscene for 1.5 s (and it ran 4 s at least); an ME1 body player's Shepard goes back where it stood.
// v0.20.54/v0.20.55 (ME1 QA's 000763, 000771; the 5 Nov session's A5: our Shepard stood inside the lent Kaidan): in the host's talk with our
// lent squadmate our Shepard plays the host's, and the lent copy goes where the host's copy stands, i.e. where we stood. Once the lend is
// known during a watch (it comes after the watch starts, 0.5 s in 000771), our Shepard takes the host's Shepard's spot, facing our squadmate,
// once per watch; it goes back where it stood when the talk is over (below).
static void HubWatchShepardSpot(APawn* shepard, const FVector& keptPos, int32_t keptYaw, double watchStartMs) {
    static double s_doneFor = -1.0;
    if (!shepard || s_doneFor == watchStartMs || !PortBorrow::Get().MineLent()) return;
    s_doneFor = watchStartMs;
    EngineBridge& eb = EngineBridge::Get();
    FVector hostAt;
    if (!PortSquad::Get().RecentPosition(0, hostAt, 3000.0)) {
        Log("PortScenes: our squadmate is lent for the host's talk, but no recent host position: our Shepard stays where it stands");
        return;
    }
    Parms::SetLocation sl{ { hostAt.X, hostAt.Y, hostAt.Z }, 0 };
    eb.Call(shepard, "SetLocation", "Actor", &sl);
    int32_t yaw = keptYaw;
    if (APawn* comp = PortSquad::Get().FindCompanion(PortSquad::Get().ClaimOf(NetManager::Get().MySlot()))) {
        const FVector d = eb.Location(comp) - hostAt;
        if (d.Size2D() > 1.0f) yaw = static_cast<int32_t>(std::atan2(d.Y, d.X) * 32768.0 / 3.14159265358979);
    }
    Parms::SetRotation sr{ { 0, yaw, 0 }, 0 };
    eb.Call(shepard, "SetRotation", "Actor", &sr);
    char line[200];
    snprintf(line, sizeof(line), "PortScenes: our squadmate is lent: our Shepard takes the host's Shepard's spot for the talk (%.0f units from where we stood): %s",
             (hostAt - keptPos).Size(), sl.ReturnValue ? "OK" : "SetLocation refused");
    Log(line);
}

void PortScenes::ClientHubWatchTick(double now) {
    if (!m_hubWatch.active) return;
    EngineBridge& eb = EngineBridge::Get();
    if (m_hubWatch.shepard && m_hubWatch.epoch == eb.WorldEpoch() && PortSquad::Get().IsLivePawn(m_hubWatch.shepard))
        HubWatchShepardSpot(m_hubWatch.shepard, m_hubWatch.pos, m_hubWatch.yaw, m_hubWatch.startMs);
    const int mode = eb.CurrentGameMode();
    const bool scene = PortGame::IsConversationMode(mode) || PortGame::IsCinematicMode(mode);
    if (scene) { m_hubWatch.quietSinceMs = 0; return; }
    if (m_hubWatch.quietSinceMs <= 0) { m_hubWatch.quietSinceMs = now; return; }
    if (now - m_hubWatch.startMs < 4000.0 || now - m_hubWatch.quietSinceMs < 1500.0) return;
    const HubWatch w = m_hubWatch;
    m_hubWatch = HubWatch{};
    std::string back;
    if (w.shepard && w.epoch == eb.WorldEpoch() && PortSquad::Get().IsLivePawn(w.shepard) && !eb.IsPendingKill(w.shepard)) {
        const float moved = (eb.Location(w.shepard) - w.pos).Size();
        if (moved > 200.0f) {
            Parms::SetLocation loc{ { w.pos.X, w.pos.Y, w.pos.Z }, 0 };
            eb.Call(w.shepard, "SetLocation", "Actor", &loc);
            Parms::SetRotation r{ { 0, w.yaw, 0 }, 0 };
            eb.Call(w.shepard, "SetRotation", "Actor", &r);
            char line[160];
            snprintf(line, sizeof(line), "; back where we stood before it (%.0f units away): %s", moved, loc.ReturnValue ? "OK" : "SetLocation refused");
            back = line;
        } else {
            back = "; our Shepard is where it stood";
        }
    }
    Log("PortScenes: the host's hub scene is over here after " + std::to_string(static_cast<int>((now - w.startMs) / 1000.0)) + " s" + back);
}

// The host's actor here: the same object path, else the nearest actor of the same class within 1500 units that no other group of
// this matinee holds (`used`). `dist` gets the distance (0 for a path match).
// v0.21.125 (F2, the 25 Nov session's floating guns and missing actors; P2 23:40:50: the river ambush bound RedShirt_=BioPawn_8 and
// Kaiden_=BioPawn_8): on a client the host's squad pawns have other names, so two groups could take the same nearest pawn; one
// pawn then had both parts (its second BeginAnimControl skipped) and the other character was missing from the scene
UObject* PortScenes::ResolveActor(const Bind& b, const std::vector<UObject*>& used, float* dist) const {
    EngineBridge& eb = EngineBridge::Get();
    TArray<UObject*>* objs = eb.GObjects();
    if (dist) *dist = 1e30f;
    if (!objs || !objs->Data) return nullptr;
    const size_t dot = b.actorPath.find_last_of('.');
    const std::string leaf = dot == std::string::npos ? b.actorPath : b.actorPath.substr(dot + 1);
    UClass* cls = b.actorClass.empty() ? nullptr : eb.FindClass(b.actorClass.c_str());
    UObject* nearest = nullptr;
    float best = 1500.0f;
    for (int i = 0; i < objs->Count; ++i) {
        UObject* o = objs->Data[i];
        if (!o || eb.IsPendingKill(o)) continue;
        if (cls ? !eb.IsA(o, cls) : !eb.IsA(o, "Actor")) continue;
        if (Field<UObject*>(o, Actor_WorldInfo) != eb.WorldInfo()) continue;
        if (std::find(used.begin(), used.end(), o) != used.end()) continue;
        if (eb.NameWithNumber(o) == leaf && eb.FullPath(o, 12) == b.actorPath) { if (dist) *dist = 0.0f; return o; }
        if (!cls) continue;
        const float d = (eb.Location(static_cast<AActor*>(o)) - b.pos).Size();
        if (d < best) { best = d; nearest = o; }
    }
    if (nearest && dist) *dist = best;
    return nearest;
}

// Fills the matinee's empty object variables of each group the host bound (variable link name = group name). v0.21.125 (F2): one
// actor per group: the actors our variables already hold are taken, then the group whose actor is closest picks first.
int PortScenes::ApplyBindings(UObject* op, std::vector<Bind>& binds) {
    EngineBridge& eb = EngineBridge::Get();
    UClass* objVar = eb.FindClass("SeqVar_Object");
    auto& links = Field<TArray<uint8_t>>(op, SeqOp_VariableLinks);
    if (!objVar || !links.Data) return 0;
    int filled = 0;
    std::string done, missing;
    std::vector<UObject*> used;
    struct Slot { Bind* b; UObject** val; };
    std::vector<Slot> open;
    for (int l = 0; l < std::min(links.Count, 24); ++l) {
        uint8_t* link = links.Data + static_cast<size_t>(l) * SeqVarLink_Stride;
        auto& vars = Field<TArray<UObject*>>(link, SeqVarLink_LinkedVariables);
        const std::string desc = EngineBridge::FStringToUtf8(Field<FStringRaw>(link, SeqVarLink_LinkDesc));
        Bind* bind = nullptr;
        for (Bind& b : binds) if (!b.applied && b.group == desc) { bind = &b; break; }
        for (int v = 0; vars.Data && v < std::min(vars.Count, 8); ++v) {
            UObject* var = vars.Data[v];
            if (!var || !eb.IsA(var, objVar)) continue;
            UObject*& val = Field<UObject*>(var, SeqVarObject_ObjValue);
            if (val && !eb.IsPendingKill(val)) { if (eb.IsA(val, "Pawn")) used.push_back(val); continue; }   // ours is set: keep it
            if (bind && !eb.IsA(var, "SeqVar_Player")) open.push_back({ bind, &val });
        }
    }
    for (Bind& b : binds) b.applied = true;
    while (!open.empty()) {
        size_t pick = 0;
        UObject* pickActor = nullptr;
        float pickDist = 1e30f;
        for (size_t k = 0; k < open.size(); ++k) {
            float d = 0;
            UObject* a = ResolveActor(*open[k].b, used, &d);
            if (a && d < pickDist) { pickDist = d; pick = k; pickActor = a; }
        }
        if (!pickActor) {
            for (const Slot& s : open) missing += (missing.empty() ? "" : ", ") + s.b->group;
            break;
        }
        if (eb.IsA(pickActor, "Pawn")) used.push_back(pickActor);   // cameras and booms may serve several groups
        if (done.size() < 160) done += (done.empty() ? "" : ", ") + open[pick].b->group + "=" + eb.NameWithNumber(pickActor);
        const Bind* chosen = open[pick].b;
        for (size_t k = open.size(); k-- > 0;)   // every variable of that group gets the same actor
            if (open[k].b == chosen) { *open[k].val = pickActor; ++filled; open.erase(open.begin() + static_cast<std::ptrdiff_t>(k)); }
    }
    if (filled || !missing.empty())
        Log("PortScenes: " + eb.FullPath(op, 12) + ": bound " + std::to_string(filled) + " empty groups to the host's actors" +
            (done.empty() ? "" : " (" + done + ")") + (missing.empty() ? "" : "; not found here: " + missing));
    return filled;
}

// v0.19.118 (census N2, census_policy_LE2/LE1 player_var and player_move rows): while a client plays a squadmate, its own
// Kismet's "player" is that squadmate (SeqVar_Player gives our PC, or its pawn with bReturnPawns): 215 SeqAct_Teleport, 32
// ToggleInput and 48 Possess ops in ME2 target the player. Those moves, input locks and possessions are meant for Shepard,
// whose copy here follows the host's. The handler call is skipped when the action names us through a SeqVar_Player on any
// link but its Destination; a squadmate named by its own object variable (a henchman teleport) still moves.
// As ME3's C4 decision (7 Nov): the player's teleport is Shepard's (in the ports a client's Shepard is the host Shepard's copy,
// which the host's own run moves); our squadmate follows the scene's own henchman teleports.
void PortScenes::PlayerGuardTick() {
    EngineBridge& eb = EngineBridge::Get();
    if (!m_guardNamesResolved) {
        bool all = true;
        for (int i = 0; i < PortHooks::kGuardNames; ++i) {
            FNameRaw n{};
            if (eb.FindName(kGuardHandlers[i], n)) PortHooks::g_guardNames[i].store(n.Index);
            else all = false;
        }
        m_guardNamesResolved = all;
    }
    NetManager& net = NetManager::Get();
    // missions only: in hubs our own uses move us on purpose (the Normandy elevator is BioD_Nor Elevator.Teleport of the player)
    APawn* mine = (net.IsActive() && net.IsClient() && eb.InGame() && eb.InMission()) ? PortSquad::Get().PossessedPawn() : nullptr;
    if (mine && eb.IsPendingKill(mine)) mine = nullptr;
    PortHooks::g_guardPC.store(mine ? static_cast<const void*>(eb.PC()) : nullptr);
    PortHooks::g_guardPawn.store(mine);
    // v0.19.118 (census N4): our own Kismet damage ops, in a mission on a client
    // v0.19.118 (census N5, ME2): SFXSeqAct_ExplodingPlaceable is an exploding object's blast (TakeDamage on every pawn in reach):
    // the host runs it (a client's own damage events go to the host since me1-code's A1, and come back as the host's fire), so
    // ours would hurt our copies and be reported again. Missions only, as the damage ops.
    // v0.19.118 (census N7, ME2): our own SFXSeqAct_SaveGame anywhere in a session (it saves our own copy of the host's game;
    // the host's saves reach us through PortSave). Its latent Update still fires its outputs 0.1 s later, so the chain goes on.
    // v0.20.76 (ME1 census G): ME1's own autosave is BioSeqAct_AutoSave, script too (Activated starts the save; its latent UpdateOp
    // fires Success/Failed once BioSaveGame.IsAutoSaveComplete, and 104 of ME1's 178 chain on from them: cinematic mode, plot
    // transitions, conversations), so it is skipped the same way. An exact class compare: BioSeqAct_SaveCharacter is left alone.
    static const char* kSkip[PortHooks::kSkipOpClasses] = { "BioSeqAct_CauseDamage", "BioSeqAct_AOECauseDamage",
                                                              GameInfo::kGameId == 1 ? "BioSeqAct_AutoSave" : "SFXSeqAct_SaveGame",
                                                              "SFXSeqAct_ExplodingPlaceable" };
    const bool session = net.IsActive() && net.IsClient() && net.IsHandshaken() && eb.InGame();
    for (int i = 0; i < PortHooks::kSkipOpClasses; ++i) {
        const bool skip = session && (i == 2 || eb.InMission());
        PortHooks::g_skipOpClass[i].store(skip ? static_cast<const void*>(eb.FindClass(kSkip[i])) : nullptr);
    }
}

void PortScenes::OnSkippedOp(UObject* op) {
#if ME_GAME == 1
    // v0.20.76 (ME1 census G; me2-code: don't rely on BioSaveGame.IsAutoSaveComplete with no save started): our skipped autosave
    // ends as a successful one would: bAbort makes its latent UpdateOp finish at once, and its Success output fires.
    if (strcmp(EngineBridge::Get().Name(EngineBridge::Get().ClassOf(op)), "BioSeqAct_AutoSave") == 0) {
        Field<uint32_t>(op, Sdk::AutoSave_Flags) |= Sdk::AutoSave_bAbort;
        auto& outs = Field<TArray<uint8_t>>(op, Sdk::SeqOp_OutputLinks);
        if (outs.Data && outs.Count > 0) Field<uint32_t>(outs.Data, Sdk::SeqOutputLink_Flags) |= Sdk::SeqOutputLink_bHasImpulse;
    }
#endif
    if (m_skippedOpLogs >= 40) return;
    ++m_skippedOpLogs;
    EngineBridge& eb = EngineBridge::Get();
    Log(std::string("PortScenes: our own ") + eb.Name(eb.ClassOf(op)) + " " + eb.FullPath(op, 12) +
        (strstr(eb.Name(eb.ClassOf(op)), "Save") ? ": skipped here (saves are the host's; its Success output still fires)"
                                                     : ": skipped here (the host's run deals the damage; ours would hurt our copies and be reported to the host again)"));
}

bool PortScenes::GuardPlayerOp(UObject* object, const void* parms) {
    EngineBridge& eb = EngineBridge::Get();
    UObject* action = *static_cast<UObject* const*>(parms);
    if (!action || !eb.IsLiveObject(action) || !eb.IsA(action, "SequenceAction")) return false;
    UClass* playerVar = eb.FindClass("SeqVar_Player");
    if (!playerVar) return false;
    std::string link;
    auto& links = Field<TArray<uint8_t>>(action, SeqOp_VariableLinks);
    for (int l = 0; links.Data && l < std::min(links.Count, 24) && link.empty(); ++l) {
        const uint8_t* vl = links.Data + static_cast<size_t>(l) * SeqVarLink_Stride;
        const std::string desc = EngineBridge::FStringToUtf8(Field<FStringRaw>(vl, SeqVarLink_LinkDesc));
        if (desc == "Destination") continue;
        auto& vars = Field<TArray<UObject*>>(vl, SeqVarLink_LinkedVariables);
        for (int v = 0; vars.Data && v < std::min(vars.Count, 8); ++v)
            if (vars.Data[v] && eb.IsA(vars.Data[v], playerVar)) { link = desc.empty() ? "?" : desc; break; }
    }
    if (link.empty()) return false;
    if (m_playerGuardLogs < 40) {
        ++m_playerGuardLogs;
        Log(std::string("PortScenes: our own ") + eb.Name(eb.ClassOf(action)) + " " + eb.FullPath(action, 12) + " acts on the player (its " +
            link + " is a SeqVar_Player) = the squadmate we play (" + eb.NameWithNumber(PortSquad::Get().PossessedPawn()) +
            "), through " + eb.NameWithNumber(object) + ": skipped (it is meant for Shepard, whose copy follows the host's)");
    }
    return true;
}

// A matinee or attach of our own Kismet that takes the squadmate we control. Director cutscenes and one-shots play (the
// host's scenes lend it: PortBorrow); a looping route is stopped ("Stop" input); an attach to a non-pawn is undone.
void PortScenes::GuardPossessed(Op& o) {
    EngineBridge& eb = EngineBridge::Get();
    APawn* mine = PortSquad::Get().PossessedPawn();
    if (!mine || eb.IsPendingKill(mine)) return;
    std::string what;
    if (o.interp) {
        bool ours = false;
        auto& groups = Field<TArray<UObject*>>(o.op, Interp_GroupInst);
        for (int i = 0; groups.Data && i < std::min(groups.Count, 48) && !ours; ++i) {
            UObject* gi = groups.Data[i];
            if (gi && IsValidReadPtr(gi, InterpGroupInst_GroupActor + 8) && Field<UObject*>(gi, InterpGroupInst_GroupActor) == mine) ours = true;
        }
        if (!ours || !(Field<uint32_t>(o.op, Interp_Flags) & Interp_bIsPlaying)) return;
        if (IsCinematic(o) || !(Field<uint32_t>(o.op, Interp_Flags) & Interp_bLooping)) {
            if (m_guardLogs++ < 40)
                Log(std::string("PortScenes: our ") + (IsCinematic(o) ? "cutscene " : "one-shot matinee ") + eb.FullPath(o.op, 12) +
                    " takes the squadmate we control (" + eb.NameWithNumber(mine) + "); it plays");
            return;
        }
#if ME_GAME == 2
        // v0.19.80 (ME3 v0.18.28 A2): only our pawn leaves the loop; the matinee goes on for everything else it moves
        if (ReleaseFromLoops(mine, nullptr)) what = "it let go of it (the loop goes on without it)";
        else what = "it let go of nothing";
#else
        const int stopIdx = InputByName(o.op, "Stop");
        if (stopIdx < 0) what = "it has no Stop input; left running";
        else {
            Parms::ForceActivateInput f{ stopIdx };
            OpNet::ModRun(o.op);   // v0.20.82: our own stop, not a run the host's game made (the op net doesn't count it)
            what = std::string("stopped it: ") + (eb.Call(o.op, "ForceActivateInput", "SequenceOp", &f) ? "OK" : "FAILED");
        }
#endif
    } else {
        UObject* base = Field<UObject*>(mine, Actor_Base);
        if (!base || eb.IsA(base, "Pawn") || eb.IsA(base, "InterpActor") || eb.IsA(base, "Vehicle")) return;   // floors/movers are fine
        Parms::SetBase b{};
        eb.Call(mine, "SetBase", "Actor", &b);
        Parms::SetPhysics ph{ Parms::PHYS_Falling, {} };
        eb.Call(mine, "SetPhysics", "Actor", &ph);
        what = "detached it from " + eb.NameWithNumber(base);
    }
    if (m_guardLogs++ < 40)
        Log(std::string("PortScenes: our ") + eb.Name(eb.ClassOf(o.op)) + " " + eb.FullPath(o.op, 12) + " took the squadmate we control (" +
            eb.NameWithNumber(mine) + "); " + what);
}

// v0.19.80 (ME2; ME3 v0.18.28 A2, the cover tutorial's henchman routes): a looping matinee (a patrol or route, never a
// cutscene) that has a pawn a player plays lets go of it: its group's actor is cleared and the pawn gets its own anim sets
// back (BioPawn.FinishAnimControl). Not a lend (PortBorrow never lends for a loop). The host does it for the players'
// squadmates, a client for the one it plays; missions only (hub action stations are loops too).
int PortScenes::ReleaseFromLoops(APawn* pawn, std::string* names) {
    EngineBridge& eb = EngineBridge::Get();
    if (!pawn || !eb.IsLiveObject(pawn) || eb.IsPendingKill(pawn)) return 0;
    int n = 0;
    for (auto& o : m_ops) {
        if (!o.interp || o.toggle || !Alive(o)) continue;
        const uint32_t f = Field<uint32_t>(o.op, Interp_Flags);
        if (!(f & Interp_bIsPlaying) || !(f & Interp_bLooping) || IsCinematic(o)) continue;
        auto& groups = Field<TArray<UObject*>>(o.op, Interp_GroupInst);
        for (int i = 0; groups.Data && i < std::min(groups.Count, 48); ++i) {
            UObject* gi = groups.Data[i];
            if (!gi || !IsValidReadPtr(gi, InterpGroupInst_GroupActor + 8) || Field<UObject*>(gi, InterpGroupInst_GroupActor) != pawn) continue;
            Field<UObject*>(gi, InterpGroupInst_GroupActor) = nullptr;
            ++n;
            if (names && names->size() < 200) *names += (names->empty() ? "" : ", ") + eb.FullPath(o.op, 4);
        }
    }
#if ME_GAME == 2
    if (n && eb.IsA(pawn, "BioPawn")) {
        Parms::FinishAnimControl fin{ nullptr };
        eb.Call(pawn, "FinishAnimControl", "BioPawn", &fin);
    }
#endif
    return n;
}

bool PortScenes::OurCinematicPlaying(std::string* name) {
    EngineBridge& eb = EngineBridge::Get();
    for (auto& o : m_ops) {
        if (!o.interp || o.toggle || !Alive(o)) continue;
        if (!(Field<uint32_t>(o.op, Interp_Flags) & Interp_bIsPlaying) || !IsCinematic(o)) continue;
        if (name) *name = eb.FullPath(o.op, 4);
        return true;
    }
    return false;
}

// v0.19.137: a matinee of ours that plays here and links one of its outputs to `op`'s input `input` (unknown input: any)
bool PortScenes::OurPlayingMatineeFeeds(UObject* op, uint8_t input, std::string& name) {
    EngineBridge& eb = EngineBridge::Get();
    if (!op) return false;
    UObject* parent = Field<UObject*>(op, SeqObj_ParentSequence);
    for (auto& o : m_ops) {
        if (!o.interp || o.op == op || !Alive(o)) continue;
        if (Field<UObject*>(o.op, SeqObj_ParentSequence) != parent) continue;   // the arrival's links stay inside their sequence
        if (!(Field<uint32_t>(o.op, Interp_Flags) & Interp_bIsPlaying)) continue;
        auto& outs = Field<TArray<uint8_t>>(o.op, SeqOp_OutputLinks);
        for (int i = 0; outs.Data && i < std::min(outs.Count, 16); ++i) {
            auto& targets = Field<TArray<uint8_t>>(outs.Data + static_cast<size_t>(i) * SeqOutputLink_Stride, SeqOutputLink_Links);
            for (int k = 0; targets.Data && k < std::min(targets.Count, 16); ++k) {
                const uint8_t* link = targets.Data + static_cast<size_t>(k) * SeqOutputInputLink_Stride;
                if (Field<UObject*>(link, SeqOutputInputLink_LinkedOp) != op) continue;
                if (input != kOpInputUnknown && Field<int32_t>(link, SeqOutputInputLink_InputLinkIdx) != input) continue;
                name = eb.FullPath(o.op, 4);
                return true;
            }
        }
    }
    return false;
}

void PortScenes::ProbeLoops(const std::string& args) {
    EngineBridge& eb = EngineBridge::Get();
    std::istringstream in(args);
    std::string verb, who;
    in >> verb >> who;
    // v0.19.82 (000776: 0 loops on one copy): outside a session Tick never scans, so the probe scans the whole list itself
    NetManager& net = NetManager::Get();
    if (!m_forced && !(net.IsActive() && (net.IsClient() || net.ConnectedClientCount() > 0))) {
        TArray<UObject*>* objs = eb.GObjects();
        const int total = objs ? objs->Count : 0;
        m_scanCursor = 0;
        for (int k = 0; k <= total / kScanSlice + 1 && m_scanCursor < total; ++k) ScanSlice();
        Log("PortScenes: loops: no session, so the ops were scanned for this probe (" + std::to_string(m_ops.size()) + " ops)");
    }
    APawn* target = nullptr;
    int n = 0;
    for (auto& o : m_ops) {
        if (!o.interp || o.toggle || !Alive(o)) continue;
        const uint32_t f = Field<uint32_t>(o.op, Interp_Flags);
        if (!(f & Interp_bIsPlaying) || !(f & Interp_bLooping) || IsCinematic(o)) continue;
        std::string actors;
        auto& groups = Field<TArray<UObject*>>(o.op, Interp_GroupInst);
        for (int i = 0; groups.Data && i < std::min(groups.Count, 48); ++i) {
            UObject* gi = groups.Data[i];
            if (!gi || !IsValidReadPtr(gi, InterpGroupInst_GroupActor + 8)) continue;
            UObject* a = Field<UObject*>(gi, InterpGroupInst_GroupActor);
            if (!a || !eb.IsLiveObject(a)) continue;
            const std::string nm = eb.NameWithNumber(a);
            if (actors.size() < 300) actors += (actors.empty() ? "" : ", ") + nm;
            if (!target && !who.empty() && nm == who && eb.IsA(a, "Pawn")) target = static_cast<APawn*>(a);
        }
        if (++n <= 30) Log("PortScenes:   looping " + eb.FullPath(o.op, 12) + ": [" + actors + "]");
    }
    Log("PortScenes: " + std::to_string(n) + " looping matinee(s) playing here");
    if (verb != "release") return;
    if (!target) { Log("PortScenes: loops release: no pawn '" + who + "' on a playing loop"); return; }
    std::string names;
    const int r = ReleaseFromLoops(target, &names);
    Log("PortScenes: loops release: " + eb.NameWithNumber(target) + " let go by " + std::to_string(r) + " group(s) (" + names + ")");
}

void PortScenes::LoopHoldTick(double now) {
#if ME_GAME == 2
    if (now < m_loopNextMs) return;
    m_loopNextMs = now + 500.0;
    EngineBridge& eb = EngineBridge::Get();
    NetManager& net = NetManager::Get();
    PortSquad& sq = PortSquad::Get();
    std::vector<APawn*> played;
    if (net.IsClient()) { if (APawn* m = sq.PossessedPawn()) played.push_back(m); }
    else if (net.IsHost()) played.assign(sq.Puppets().begin(), sq.Puppets().end());
    for (APawn* p : played) {
        std::string names;
        const int n = ReleaseFromLoops(p, &names);
        if (n && m_loopLogs++ < 30)
            Log("PortScenes: " + eb.NameWithNumber(p) + " (played by a player) was on " + std::to_string(n) + " looping matinee(s) (" + names +
                "); they let go of it (not a lend: a loop never is), its player walks it");
    }
#else
    (void)now;
#endif
}

// v0.19.82 (ME2; ME3 v0.18.24 O1): host: a playing matinee's group actors again 1 s and 3 s in (some are bound after its
// start); client: for 8 s after we started a host matinee, its group actors the host shows are shown here (ME3 v0.18.22
// S6: the Liara intro's guards stayed hidden on clients).
std::vector<UObject*> PortScenes::SamePathOps(UObject* op, std::string* report) {
    std::vector<UObject*> out;
#if ME_GAME == 2
    EngineBridge& eb = EngineBridge::Get();
    TArray<UObject*>* objs = eb.GObjects();
    if (!op || !objs || !objs->Data) return out;
    UClass* cls = eb.ClassOf(op);
    const std::string path = eb.FullPath(op, 12);
    for (int i = 0; i < objs->Count; ++i) {
        UObject* o = objs->Data[i];
        if (!o || eb.ClassOf(o) != cls || eb.IsPendingKill(o)) continue;
        if (eb.FullPath(o, 12) != path) continue;
        out.push_back(o);
        if (report && report->size() < 600) {
            UObject* parent = Field<UObject*>(o, SeqObj_ParentSequence);
            char line[200];
            snprintf(line, sizeof(line), " [%p slot %d, count %d, %s, parent %p %s%s]", static_cast<void*>(o), i, Field<int32_t>(o, SeqOp_ActivateCount),
                     (Field<uint32_t>(o, SeqOp_Flags) & 0x1u) ? "running" : "idle", static_cast<void*>(parent),
                     parent && eb.IsLiveObject(parent) ? eb.NameWithNumber(parent).c_str() : "none", o == op ? ", the one we started" : "");
            *report += line;
        }
        if (out.size() >= 8) break;
    }
#else
    (void)op; (void)report;
#endif
    return out;
}

#if ME_GAME == 2
// v0.19.126/127 (O1): a sequence's ops run only while its parent's update ticks it: it is in the parent's NestedSequences and not
// in the parent's m_aBioPreTickedSequences (ticked elsewhere), and it and every parent are enabled. That chain, up to the root.
static std::string SequenceChain(EngineBridge& eb, UObject* seq) {
    std::string chain;
    for (UObject* s2 = seq; s2 && eb.IsLiveObject(s2) && chain.size() < 600;) {
        UObject* par = Field<UObject*>(s2, SeqObj_ParentSequence);
        if (par && !eb.IsLiveObject(par)) par = nullptr;
        auto inList = [&](size_t off) {
            if (!par) return false;
            auto& l = Field<TArray<UObject*>>(par, off);
            for (int i = 0; l.Data && i < std::min(l.Count, 512); ++i) if (l.Data[i] == s2) return true;
            return false;
        };
        chain += std::string(" ") + eb.FullPath(s2, 3) + "(" +
                 ((Field<uint32_t>(s2, Sequence_Flags) & Sequence_bEnabled) ? "enabled" : "DISABLED") +
                 (par ? std::string(inList(Sequence_NestedSequences) ? ", nested in its parent" : ", NOT in its parent's nested list") +
                            (inList(Sequence_BioPreTicked) ? ", PRE-TICKED there" : "")
                      : std::string(", the root")) + ")";
        s2 = par;
    }
    return chain;
}
#endif

static bool Matches(EngineBridge& eb, UObject* op, const std::string& filter);   // below

#if ME_GAME == 2
// v0.19.129 (O1): does the engine tick this sequence? From its parent's update when it is in the parent's NestedSequences (or in its
// pre-ticked list, ticked elsewhere), all the way up; a sequence with no parent only when it belongs to the persistent map (the
// world's own root). Disabled sequences don't count either.
static bool SequenceTicked(EngineBridge& eb, UObject* seq) {
    for (UObject* s = seq; s && eb.IsLiveObject(s);) {
        if (!(Field<uint32_t>(s, Sequence_Flags) & Sequence_bEnabled)) return false;
        UObject* par = Field<UObject*>(s, SeqObj_ParentSequence);
        if (!par || !eb.IsLiveObject(par)) {
            std::string path = eb.FullPath(s, 3), map = eb.MapName();
            for (auto& c : path) c = static_cast<char>(tolower(static_cast<unsigned char>(c)));
            for (auto& c : map) c = static_cast<char>(tolower(static_cast<unsigned char>(c)));
            return !map.empty() && path.rfind(map + ".", 0) == 0;
        }
        bool listed = false;
        for (size_t off : { Sequence_NestedSequences, Sequence_BioPreTicked }) {
            auto& l = Field<TArray<UObject*>>(par, off);
            for (int i = 0; l.Data && i < std::min(l.Count, 512) && !listed; ++i) listed = l.Data[i] == s;
        }
        if (!listed) return false;
        s = par;
    }
    return false;
}

static bool CallUpdateOp(UObject* seq, float dt) {
    using UpdateOpFn = int (*)(UObject*, float);
    const auto* vt = *reinterpret_cast<UpdateOpFn* const*>(seq);
    if (!IsValidReadPtr(vt + SeqOp_VtUpdateOp, sizeof(void*))) return false;
    vt[SeqOp_VtUpdateOp](seq, dt);
    return true;
}
#endif

// v0.19.129 (O1): the host's op we started sits in a sequence nothing ticks any more (000970: the arrival level's Main_Sequence
// left the root's nested list on both copies, after the host's movie and before our late start of it), so it would wait for good.
// That one sequence is ticked by us (its own native UpdateOp: its scheduler runs the ops queued in it) until the op has run and
// stopped, the engine ticks it again, or 120 s.
void PortScenes::DriveIfOrphaned(UObject* op, const std::string& path, double now) {
#if ME_GAME == 2
    EngineBridge& eb = EngineBridge::Get();
    UObject* seq = op ? Field<UObject*>(op, SeqObj_ParentSequence) : nullptr;
    if (!seq || !eb.IsLiveObject(seq) || !eb.IsA(seq, "Sequence") || SequenceTicked(eb, seq)) return;
    for (const Driven& d : m_driven) if (d.op == op) return;
    if (m_driven.size() >= 8) return;
    m_driven.push_back(Driven{ op, seq, Field<int32_t>(op, SeqOp_ActivateCount), now, now, eb.WorldEpoch(), false, path });
    Log("PortScenes: the host's op " + path + " sits in " + eb.FullPath(seq, 3) + ", which nothing ticks here (chain:" + SequenceChain(eb, seq) +
        "); we tick that sequence until it has run");
#else
    (void)op; (void)path; (void)now;
#endif
}

// v0.19.130: the levels of host scenes still due here (pending starts) and of host scenes we started that still play stay shown.
// The host's streaming (whose states our triggers follow since v0.19.118) can take a level out while we are a few seconds behind
// the host's story in it; then its ops are gone, and the scene is skipped here.
void PortScenes::SceneLevelKeepTick(double now) {
    EngineBridge& eb = EngineBridge::Get();
    std::vector<std::pair<std::string, std::string>> want;   // package, why
    for (const PendingStart& ps : m_starts) {
        if (ps.kind == kKindConv) continue;
        const size_t dot = ps.path.find('.');
        if (dot != std::string::npos) want.emplace_back(ps.path.substr(0, dot), "the host's scene " + ps.path + " is still due here");
    }
    if (now - m_ownScenesScanMs >= 250.0) {   // v0.19.131: our own cinematic matinees and movies that play
        m_ownScenesScanMs = now;
        m_ownSceneLevels.clear();
        std::unordered_map<UObject*, double> seen;
        for (auto& o : m_ops) {
            if (!Alive(o) || !(o.movie || (o.interp && !o.toggle && IsCinematic(o)))) continue;
            if (!(Field<uint32_t>(o.op, SeqOp_Flags) & 0x1u)) continue;   // not running
            if (o.interp && (Field<uint32_t>(o.op, Interp_Flags) & Interp_bLooping)) continue;
            auto it = m_ownScenesSince.find(o.op);
            const double since = it == m_ownScenesSince.end() ? now : it->second;
            seen[o.op] = since;
            if (now - since > 120000.0) continue;
            const std::string path = eb.FullPath(o.op, 12);
            const size_t dot = path.find('.');
            if (dot != std::string::npos) m_ownSceneLevels.emplace_back(path.substr(0, dot), path);
        }
        m_ownScenesSince.swap(seen);
    }
    for (const auto& [pkg, path] : m_ownSceneLevels) want.emplace_back(pkg, "our own scene " + path + " still plays here");
    std::vector<KeptScene> keep;
    for (KeptScene& k : m_keptScenes) {
        if (k.epoch != eb.WorldEpoch() || now > k.untilMs || !k.op || !eb.IsLiveObject(k.op) || eb.IsPendingKill(k.op)) continue;
        const bool running = (Field<uint32_t>(k.op, SeqOp_Flags) & 0x1u) != 0;
        if (!running && now - (k.untilMs - 120000.0) > 3000.0) continue;   // it ran and stopped (3 s for it to start)
        want.emplace_back(k.pkg, "the host's scene " + k.path + " still plays here");
        keep.push_back(k);
    }
    m_keptScenes.swap(keep);
    // v0.19.132: each reason holds its level 10 s past its end; a level whose reasons all ended within 10 s is still asked back
    for (const auto& [pkg, why] : want) m_levelLinger[pkg] = LevelLinger{ now + 10000.0, why };
    for (auto it = m_levelLinger.begin(); it != m_levelLinger.end();) {
        if (now > it->second.untilMs) { it = m_levelLinger.erase(it); continue; }
        bool listed = false;
        for (const auto& w : want) listed = listed || w.first == it->first;
        if (!listed) want.emplace_back(it->first, it->second.why + " (until 10 s after)");
        ++it;
    }
    {   // v0.19.135: which levels are kept now and why (each level's first reason), on every change
        std::string set;
        std::vector<std::string> seenPkgs;
        for (const auto& [pkg, why] : want) {
            if (std::find(seenPkgs.begin(), seenPkgs.end(), pkg) != seenPkgs.end()) continue;
            seenPkgs.push_back(pkg);
            set += (set.empty() ? "" : "; ") + pkg + ": " + why;
        }
        if (set != m_keptSetLogged) {
            m_keptSetLogged = set;
            if (m_sceneKeepLogs < 80) { ++m_sceneKeepLogs; Log("PortScenes: levels kept for scenes now: " + (set.empty() ? std::string("none") : set)); }
        }
    }
    std::vector<std::string> done;
    for (const auto& [pkg, why] : want) {
        if (std::find(done.begin(), done.end(), pkg) != done.end()) continue;
        done.push_back(pkg);
        const int st = eb.StreamingLevelState(pkg);
        if (st >= 0 && st < 2 && m_sceneKeepLogs < 40) {   // a streaming level not (or no longer) shown here: say why we ask for it
            ++m_sceneKeepLogs;
            Log("PortScenes: keeping " + pkg + " here: " + why);
        }
        PortSquad::Get().ShowLevel(pkg, why, now);
    }
}

void PortScenes::DriveTick(double now) {
#if ME_GAME == 2
    if (m_driven.empty()) return;
    EngineBridge& eb = EngineBridge::Get();
    std::vector<Driven> keep;
    for (Driven& d : m_driven) {
        if (d.epoch != eb.WorldEpoch() || !eb.IsLiveObject(d.op) || !eb.IsLiveObject(d.seq)) continue;
        const int32_t count = Field<int32_t>(d.op, SeqOp_ActivateCount);
        const bool active = (Field<uint32_t>(d.op, SeqOp_Flags) & 0x1u) != 0;
        if (!d.ran && count != d.countBefore) {
            d.ran = true;
            Log("PortScenes: the host's op " + d.path + " ran here in the sequence we tick (count " + std::to_string(count) + ", " +
                std::to_string(static_cast<int>(now - d.startMs)) + " ms after our start)");
        }
        std::string why;
        if (d.ran && !active) why = "it has run and stopped";
        else if (SequenceTicked(eb, d.seq)) why = "the engine ticks its sequence again";
        else if (now - d.startMs > 120000.0) why = "120 s are up";
        if (!why.empty()) {
            Log("PortScenes: we stop ticking " + eb.FullPath(d.seq, 3) + " for " + d.path + ": " + why);
            continue;
        }
        const float dt = static_cast<float>(std::max(0.0, std::min(0.1, (now - d.lastMs) / 1000.0)));
        d.lastMs = now;
        if (!CallUpdateOp(d.seq, dt)) { Log("PortScenes: " + eb.FullPath(d.seq, 3) + ": its UpdateOp can't be read; not ticked"); continue; }
        keep.push_back(d);
    }
    m_driven.swap(keep);
#else
    (void)now;
#endif
}

// v0.19.128 (O1, 000967-000969: the streamed level's Main_Sequence was NOT in the root's nested list on the client): for the first
// op matching <filter>, its chain; then the root's NestedSequences and pre-ticked lists, by name, to compare with the host's
void PortScenes::ProbeChain(const std::string& filter) {
#if ME_GAME == 2
    EngineBridge& eb = EngineBridge::Get();
    UClass* seqOp = eb.FindClass("SequenceOp");
    TArray<UObject*>* objs = eb.GObjects();
    UObject* op = nullptr;
    for (int32_t i = 0; seqOp && objs && i < objs->Count && !op; ++i) {
        UObject* o = objs->Data[i];
        if (!o || !eb.IsA(o, seqOp) || eb.IsPendingKill(o) || strncmp(eb.Name(o), "Default__", 9) == 0) continue;
        if (Matches(eb, o, filter)) op = o;
    }
    if (!op) { Log("PortScenes: probe seqchain: no op matches '" + filter + "'"); return; }
    UObject* seq = Field<UObject*>(op, SeqObj_ParentSequence);
    UObject* root = seq;
    while (root && eb.IsLiveObject(root) && Field<UObject*>(root, SeqObj_ParentSequence)) root = Field<UObject*>(root, SeqObj_ParentSequence);
    std::string nested, pre;
    if (root && eb.IsLiveObject(root)) {
        auto& n = Field<TArray<UObject*>>(root, Sequence_NestedSequences);
        for (int i = 0; n.Data && i < std::min(n.Count, 256) && nested.size() < 3000; ++i)
            if (n.Data[i] && eb.IsLiveObject(n.Data[i])) nested += " " + eb.FullPath(n.Data[i], 3);
        auto& t = Field<TArray<UObject*>>(root, Sequence_BioPreTicked);
        for (int i = 0; t.Data && i < std::min(t.Count, 256) && pre.size() < 2000; ++i)
            if (t.Data[i] && eb.IsLiveObject(t.Data[i])) pre += " " + eb.FullPath(t.Data[i], 3);
    }
    Log("PortScenes: probe seqchain " + eb.FullPath(op, 12) + " (count " + std::to_string(Field<int32_t>(op, SeqOp_ActivateCount)) + "): chain:" +
        (seq ? SequenceChain(eb, seq) : std::string(" (no parent)")));
    Log("PortScenes: probe seqchain: root " + (root ? eb.FullPath(root, 3) : std::string("none")) + " nests" +
        (nested.empty() ? std::string(" nothing") : nested) + "; pre-ticked:" + (pre.empty() ? std::string(" none") : pre));
#else
    Log("PortScenes: probe seqchain: ME2 only (" + filter + ")");
#endif
}

void PortScenes::MovieWatchTick(double now) {
#if ME_GAME == 2
    if (m_movieWatch.empty()) return;
    EngineBridge& eb = EngineBridge::Get();
    std::vector<MovieWatch> keep;
    for (MovieWatch& w : m_movieWatch) {
        // v0.19.127 (000964-000966): samples at 1, 3, 10 and 30 s (does it start once our own movie is over?)
        const double at = w.stage == 0 ? 1000.0 : w.stage == 1 ? 3000.0 : w.stage == 2 ? 10000.0 : 30000.0;
        if (now - w.startMs < at) { keep.push_back(w); continue; }
        if (!w.op || !eb.IsLiveObject(w.op) || eb.IsPendingKill(w.op)) continue;
        const int32_t count = Field<int32_t>(w.op, SeqOp_ActivateCount);
        const bool active = (Field<uint32_t>(w.op, SeqOp_Flags) & 0x1u) != 0;
        const int mode = static_cast<int>(eb.CurrentGameMode());
        std::string what;
        // v0.19.127 (000964-000966: stuck with our game mode 8, so v0.19.126's chain line, inside the mode-0 branch, never came):
        // the sequence's state is logged at every sample while the op hasn't run, whatever the mode; starting the other copies
        // stays a first-sample, not-in-a-movie step
        if (count == w.countBefore && !active) {
          if (w.stage == 0 && mode != 8) {
            // v0.19.87 (000799: on one copy the same call starts this movie, with or without part4): our call reached an object
            // our Kismet doesn't run, so every other live copy of the op is started instead
            std::string copies;
            const std::vector<UObject*> all = SamePathOps(w.op, &copies);
            int others = 0;
            for (UObject* o : all) {
                if (o == w.op) continue;
                Parms::ForceActivateInput f{ 0 };
                const bool ok = eb.Call(o, "ForceActivateInput", "SequenceOp", &f);
                char p[48];
                snprintf(p, sizeof(p), " %p", static_cast<void*>(o));
                what += std::string(others++ ? "," : "; it neither ran nor runs: started the other copies:") + p + (ok ? " OK" : " FAILED");
            }
            if (!others) what = "; it neither ran nor runs, and it has no other copy here (" + copies + " )";
          }
            // v0.19.88 (000800/000801): the parent sequence's own state, to tell "queued and stuck" from "never queued"
            UObject* seq = Field<UObject*>(w.op, SeqObj_ParentSequence);
            if (seq && eb.IsLiveObject(seq)) {
                auto& act = Field<TArray<UObject*>>(seq, Sequence_ActiveSequenceOps);
                bool inActive = false;
                std::string movies, actives;
                for (int i = 0; act.Data && i < std::min(act.Count, 256); ++i) {
                    UObject* a = act.Data[i];
                    if (a == w.op) inActive = true;
                    // v0.19.89 (000804: 2 active ops, ours one of them, never activated): which op the other is, and its state
                    if (a && eb.IsLiveObject(a) && actives.size() < 400) {
                        char m[64];
                        snprintf(m, sizeof(m), " (%s, count %d, %s)", eb.Name(eb.ClassOf(a)), Field<int32_t>(a, SeqOp_ActivateCount),
                                 (Field<uint32_t>(a, SeqOp_Flags) & 0x1u) ? "running" : "idle");
                        actives += " [" + std::to_string(i) + "] " + eb.FullPath(a, 2) + m;
                    }
                }
                auto& objs = Field<TArray<UObject*>>(seq, Sequence_SequenceObjects);
                for (int i = 0; objs.Data && i < std::min(objs.Count, 512); ++i) {
                    UObject* o = objs.Data[i];
                    if (!o || eb.ClassOf(o) != eb.ClassOf(w.op)) continue;
                    char m[96];
                    snprintf(m, sizeof(m), " %s count %d %s", eb.NameWithNumber(o).c_str(), Field<int32_t>(o, SeqOp_ActivateCount),
                             (Field<uint32_t>(o, SeqOp_Flags) & 0x1u) ? "running" : "idle");
                    movies += m;
                }
                auto& ins = Field<TArray<uint8_t>>(w.op, SeqOp_InputLinks);
                const bool impulse = ins.Data && ins.Count > 0 && (Field<uint32_t>(ins.Data, SeqInputLink_Flags) & SeqInputLink_bHasImpulse);
                char s[220];
                snprintf(s, sizeof(s), "; its sequence %s: %s, %d active op(s) (ours %s), %d delayed, %d queued; our input 0's impulse %s;",
                         eb.NameWithNumber(seq).c_str(), (Field<uint32_t>(seq, Sequence_Flags) & Sequence_bEnabled) ? "enabled" : "DISABLED",
                         act.Count, inActive ? "among them" : "not among them", Field<TArray<uint8_t>>(seq, Sequence_DelayedActivatedOps).Count,
                         Field<TArray<uint8_t>>(seq, Sequence_QueuedActivations).Count, impulse ? "still set" : "clear");
                what += s + std::string(" its movies:") + movies + "; its active ops:" + actives;
#if ME_GAME == 2
                what += "; its sequence chain:" + SequenceChain(eb, seq);   // v0.19.126/127 (O1)
#endif
            }
        }
        char line[160];
        snprintf(line, sizeof(line), " %.1f s after we started it: count %d -> %d, %s, our game mode %d", (now - w.startMs) / 1000.0,
                 w.countBefore, count, active ? "running" : "not running", mode);
        Log("PortScenes: the host's movie " + w.path + line + (w.activeBefore ? " (it was already running at the start)" : "") + what);
        if (++w.stage < 4) keep.push_back(w);
    }
    m_movieWatch.swap(keep);
#else
    (void)now;
#endif
}

void PortScenes::RebindTick(double now) {
#if ME_GAME == 2
    EngineBridge& eb = EngineBridge::Get();
    NetManager& net = NetManager::Get();
    if (net.IsHost()) {
        std::vector<Rebind> keep;
        for (Rebind& r : m_rebinds) {
            if (now < r.atMs) { keep.push_back(r); continue; }
            if (!r.op || !eb.IsLiveObject(r.op) || !(Field<uint32_t>(r.op, Interp_Flags) & Interp_bIsPlaying) || net.ConnectedClientCount() == 0) continue;
            HostSendBindings(r.op);
            if (--r.left > 0) { r.atMs = now + 2000.0; keep.push_back(r); }
        }
        m_rebinds.swap(keep);
        return;
    }
    m_rebinds.clear();
    std::vector<ShowWatch> keep;
    for (ShowWatch& w : m_showWatch) {
        if (now > w.untilMs || !w.op || !eb.IsLiveObject(w.op) || !(Field<uint32_t>(w.op, Interp_Flags) & Interp_bIsPlaying)) continue;
        keep.push_back(w);
        auto bit = m_binds.find(w.hash);
        if (bit == m_binds.end()) continue;
        std::string shown;
        if (ShowHostShownGroups(w.op, bit->second, shown) && m_showLogs++ < 20)
            Log("PortScenes: " + eb.FullPath(w.op, 12) + ": shown as on the host:" + shown);
    }
    m_showWatch.swap(keep);
#else
    (void)now;
#endif
}

int PortScenes::ShowHostShownGroups(UObject* interp, const std::vector<Bind>& binds, std::string& names) {
    EngineBridge& eb = EngineBridge::Get();
    auto& groups = Field<TArray<UObject*>>(interp, Interp_GroupInst);
    int n = 0;
    for (int i = 0; groups.Data && i < std::min(groups.Count, 48); ++i) {
        UObject* gi = groups.Data[i];
        if (!gi || !IsValidReadPtr(gi, InterpGroupInst_GroupActor + 8)) continue;
        UObject* g = Field<UObject*>(gi, InterpGroupInst_Group);
        UObject* a = Field<UObject*>(gi, InterpGroupInst_GroupActor);
        if (!g || !a || eb.IsPendingKill(a) || !eb.IsA(a, "Actor") || eb.IsA(g, "InterpGroupDirector")) continue;
        if (!(Field<uint32_t>(a, Actor_HiddenFlags) & Actor_bHidden)) continue;
        if (a == PortSquad::Get().PossessedPawn() || a == eb.PlayerPawn()) continue;   // our own pawns stay as the game has them
        const std::string name = eb.FNameToString(Field<FNameRaw>(g, InterpGroup_GroupName));
        bool shown = false;
        for (const Bind& b : binds) if (b.group == name && b.hostShown) { shown = true; break; }
        if (!shown) continue;
        Parms::SetHidden sh{ 0 };
        eb.Call(a, "SetHidden", "Actor", &sh);
        if (names.size() < 200) names += " " + name + "=" + eb.NameWithNumber(a);
        ++n;
    }
    return n;
}

static bool Matches(EngineBridge& eb, UObject* op, const std::string& filter) {
    if (filter.empty()) return true;
    std::string a = eb.FullPath(op, 12) + " " + eb.Name(eb.ClassOf(op)), f = filter;
    for (auto& ch : a) ch = static_cast<char>(tolower(static_cast<unsigned char>(ch)));
    for (auto& ch : f) ch = static_cast<char>(tolower(static_cast<unsigned char>(ch)));
    return a.find(f) != std::string::npos;
}

void PortScenes::ProbeList(const std::string& filter) {
    EngineBridge& eb = EngineBridge::Get();
    int n = 0;
    for (auto& o : m_ops) {
        if (!Alive(o) || !Matches(eb, o.op, filter)) continue;
        if (++n > 40) continue;
        std::string kind = o.conv ? "conversation" : o.toggle ? "toggle" : o.attach ? "attach" : o.movie ? "movie" : (IsCinematic(o) ? "cutscene" : "matinee");
        if (o.interp && !o.toggle && kind == "matinee" && MovesWorldActors(o.op)) kind += " (moves world actors)";
        if (o.interp && (Field<uint32_t>(o.op, Interp_Flags) & Interp_bIsPlaying)) kind += ", playing";
        Log("PortScenes:   " + std::string(eb.Name(eb.ClassOf(o.op))) + " " + eb.FullPath(o.op, 12) + " [" + kind + "] count " +
            std::to_string(Field<int32_t>(o.op, SeqOp_ActivateCount)));
    }
    Log("PortScenes: " + std::to_string(n) + " watched ops match '" + filter + "' (" + std::to_string(m_ops.size()) + " watched)");
}

void PortScenes::ProbeFire(const std::string& filter, int input) {
    EngineBridge& eb = EngineBridge::Get();
    for (auto& o : m_ops) {
        if (!Alive(o) || !Matches(eb, o.op, filter)) continue;
        Parms::ForceActivateInput f{ input };
        const bool ok = eb.Call(o.op, "ForceActivateInput", "SequenceOp", &f);
        Log("PortScenes: probe: ran " + eb.FullPath(o.op, 12) + " on input " + std::to_string(input) + ": " + (ok ? "OK" : "FAILED"));
        return;
    }
    // v0.19.118 (census N2 rows): any other Kismet op of our world by path or class (e.g. a SeqAct_Teleport of the player)
    if (!filter.empty()) {
        UClass* seqOp = eb.FindClass("SequenceOp");
        TArray<UObject*>* objs = eb.GObjects();
        for (int32_t i = 0; seqOp && objs && i < objs->Count; ++i) {
            UObject* op = objs->Data[i];
            if (!op || !eb.IsA(op, seqOp) || eb.IsPendingKill(op) || strncmp(eb.Name(op), "Default__", 9) == 0) continue;
            if (!Matches(eb, op, filter)) continue;
            Parms::ForceActivateInput f{ input };
            const bool ok = eb.Call(op, "ForceActivateInput", "SequenceOp", &f);
            Log("PortScenes: probe: ran " + eb.FullPath(op, 12) + " (" + eb.Name(eb.ClassOf(op)) + ", not a watched op) on input " +
                std::to_string(input) + ": " + (ok ? "OK" : "FAILED"));
            return;
        }
    }
    Log("PortScenes: probe: no op matches '" + filter + "'");
}

void PortScenes::ProbeInjectStart(const std::string& filter, int input) {
    EngineBridge& eb = EngineBridge::Get();
    NetManager& net = NetManager::Get();
    if (!net.IsClient() || !net.IsSimulated()) { Log("PortScenes: probe opstart needs `sim client 1`"); return; }
    for (auto& o : m_ops) {
        if (!Alive(o) || !Matches(eb, o.op, filter)) continue;
        KismetOpStartPacket p{};
        p.kind = o.conv ? KismetOpKind::Conversation : (o.interp && IsCinematic(o)) ? KismetOpKind::Matinee : KismetOpKind::Op;
        p.inputIndex = input < 0 ? kOpInputUnknown : static_cast<uint8_t>(input);
        p.hostActivateCount = Field<int32_t>(o.op, SeqOp_ActivateCount) + 1;
        CopyToField(p.path, eb.FullPath(o.op, 12));
        p.pathHash = Fnv1a32(p.path);
        std::vector<uint8_t> bytes(sizeof(p));
        memcpy(bytes.data(), &p, sizeof(p));
        std::string why;
        Log("PortScenes: probe: the host started " + eb.FullPath(o.op, 12) + (net.InjectPacket(0, bytes, why) ? "" : " (refused: " + why + ")"));
        return;
    }
    Log("PortScenes: probe: no watched op matches '" + filter + "'");
}

std::vector<UObject*> PortScenes::FactoryOps() const {
    std::vector<UObject*> out;
    for (const auto& o : m_ops) if (o.factory && Alive(o)) out.push_back(o.op);
    return out;
}

void PortScenes::ProbeInfo() {
    int interps = 0, toggles = 0, convs = 0, playing = 0;
    for (auto& o : m_ops) {
        if (!Alive(o)) continue;
        interps += o.interp; toggles += o.toggle; convs += o.conv;
        if (o.interp && (Field<uint32_t>(o.op, Interp_Flags) & Interp_bIsPlaying)) ++playing;
    }
    Log("PortScenes: " + std::to_string(m_ops.size()) + " ops watched (" + std::to_string(interps) + " matinees, " + std::to_string(playing) +
        " playing; " + std::to_string(toggles) + " toggles/factories; " + std::to_string(convs) + " conversation ops); Activated hook " +
        (m_sawActivated ? "seen" : "not seen yet") + "; sent " + std::to_string(m_sent) + ", started here " + std::to_string(m_started) +
        ", pending " + std::to_string(m_starts.size()) + (m_forced ? "; forced on" : ""));
}

} // namespace ME3Coop
