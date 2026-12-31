#include "PortScenes.hpp"
#if ME_GAME == 1
#include "FallGuardLE1.hpp"   // v0.21.400 (src/Game/LE1)
#include "OpeningLE1.hpp"     // v0.21.405 (src/Game/LE1)
#endif
#if ME_GAME == 2
#include "JokerWatchLE2.hpp"  // v0.21.285 (src/Game/LE2)
#endif

#include <algorithm>
#include <cctype>
#include <cmath>
#include <cstring>
#include <sstream>

#include "Core/GameInfo.hpp"
#include "Core/Log.hpp"
#include "OpNet.hpp"
#include "StateNet.hpp"
#include "Network/NetManager.hpp"
#include "Util/Validation.hpp"
#include "PortBorrow.hpp"
#include "PortGame.hpp"
#include "PortHooks.hpp"
#include "PortKismet.hpp"
#include "PortSquad.hpp"
#include "PortCombat.hpp"
#include "PortTalk.hpp"
#include "PortWorld.hpp"
#include "ClassScan.hpp"

namespace ME3Coop {

using namespace Sdk;

#if ME_GAME == 2
// v0.21.243 (me2-qa 004081: a second Vasir in sight for 2 s): the level takes the last Vasir (and wave 3's) with BioSeqAct_GetNearestObject, the
// one nearest to or furthest from the player, which here is the squadmate we play. Between characters the host's Shepard decides: we measure
// from our copy of him. Only 3 ops in ME2 choose between pawns (Vasir's two, the thresher maw's tentacles); picks of places stay as they are.
// The native part (MassEffect2.exe+0xbbe2d0) writes its pick to 'Nearest' before this script event, and the next op reads it after.
static void NearestToHostShepard(UObject* op) {
    EngineBridge& eb = EngineBridge::Get();
    if (!op || !NetManager::Get().IsClient() || !eb.IsOnGameThread() || !eb.InMission()) return;
    UClass* cls = eb.ClassOf(op);
    if (!cls) return;
    static uint32_t s_name = 0xFFFFFFFFu;      // the class name's index, the same for the whole run
    const uint32_t name = Field<FNameRaw>(cls, Object_Name).Index;
    if (s_name == 0xFFFFFFFFu && strcmp(eb.Name(cls), "BioSeqAct_GetNearestObject") == 0) s_name = name;
    if (name != s_name) return;
    APawn* mine = PortSquad::Get().PossessedPawn();
    APawn* shep = PortSquad::Get().LocalShepard();
    if (!mine || !shep || shep == mine || !eb.IsLiveObject(shep) || eb.IsPendingKill(shep)) return;
    UClass* objVar = eb.FindClass("SeqVar_Object");
    UClass* playerVar = eb.FindClass("SeqVar_Player");
    if (!objVar || !playerVar) return;
    bool fromPlayer = false;
    std::vector<UObject*> actors, results;
    auto& links = Field<TArray<uint8_t>>(op, SeqOp_VariableLinks);
    for (int l = 0; links.Data && l < std::min(links.Count, 16); ++l) {
        const uint8_t* vl = links.Data + static_cast<size_t>(l) * SeqVarLink_Stride;
        const std::string desc = EngineBridge::FStringToUtf8(Field<FStringRaw>(vl, SeqVarLink_LinkDesc));
        auto& vars = Field<TArray<UObject*>>(vl, SeqVarLink_LinkedVariables);
        for (int v = 0; vars.Data && v < std::min(vars.Count, 16); ++v) {
            UObject* var = vars.Data[v];
            if (!var || !eb.IsLiveObject(var)) continue;
            if (desc == "Target") { if (eb.IsA(var, playerVar)) fromPlayer = true; continue; }
            if (desc != "Actors" && desc != "Nearest") continue;
            if (!eb.IsA(var, objVar) || eb.IsA(var, "SeqVar_ObjectList") || eb.IsA(var, playerVar)) return;   // no plain variable: not ours
            if (desc == "Nearest") { results.push_back(var); continue; }
            UObject* a = Field<UObject*>(var, SeqVarObject_ObjValue);
            if (!a) continue;                  // the native part passes over an empty one too
            if (!eb.IsLiveObject(a) || !eb.IsA(a, "BioPawn")) return;   // a choice of places
            APawn* p = static_cast<APawn*>(a);
            if (PortSquad::Get().IsPlayerPawn(p) || PortGame::IsPartyPawn(p)) return;
            actors.push_back(a);
        }
    }
    if (!fromPlayer || actors.size() < 2 || results.empty()) return;
    const bool furthest = (Field<uint32_t>(op, GetNearestObject_Flags) & 1) != 0;
    const FVector s = eb.Location(shep);
    UObject* pick = nullptr;
    float best = 0;
    for (UObject* a : actors) {
        const FVector l = eb.Location(static_cast<APawn*>(a));
        const float d = (l.X - s.X) * (l.X - s.X) + (l.Y - s.Y) * (l.Y - s.Y) + (l.Z - s.Z) * (l.Z - s.Z);
        if (!pick || (furthest ? d > best : d < best)) { pick = a; best = d; }
    }
    UObject* own = Field<UObject*>(results[0], SeqVarObject_ObjValue);
    for (UObject* r : results) Field<UObject*>(r, SeqVarObject_ObjValue) = pick;
    static int s_logs = 0;
    if (s_logs < 40 && ++s_logs)
        Log("PortScenes: our own " + eb.FullPath(op, 12) + " takes " + eb.NameWithNumber(pick) + ", " + (furthest ? "furthest from" : "nearest to") +
            " the host's Shepard (" + std::to_string(static_cast<int>(std::sqrt(best))) + " units); from our squadmate it was " +
            (own && eb.IsLiveObject(own) ? eb.NameWithNumber(own) : std::string("none")) + (own == pick ? ", the same" : ", changed"));
}

// v0.21.279 (F4429-1, me2-qa 004429: a co-op player's hits left N7Mmnt1's heavy mech asleep, the host's woke it): a hit wakes each of the three
// when its instigator is the player. A co-op player's hit comes from their squadmate's pawn here. The gate just before the comparison runs
// after the damage event filled the instigator's variable: a claimed squadmate there becomes the host's Shepard. The unclaimed ones stay.
static void CoopHitIsPlayers(UObject* op) {
    EngineBridge& eb = EngineBridge::Get();
    if (!op || !NetManager::Get().IsHost() || !eb.IsOnGameThread() || !eb.InMission()) return;
    UClass* cls = eb.ClassOf(op);
    if (!cls) return;
    static uint32_t s_name = 0xFFFFFFFFu;
    const uint32_t name = Field<FNameRaw>(cls, Object_Name).Index;
    if (s_name == 0xFFFFFFFFu && strcmp(eb.Name(cls), "SeqAct_Gate") == 0) s_name = name;
    if (name != s_name) return;
    UObject* seq = Field<UObject*>(op, Object_Outer);
    if (!seq || !eb.IsLiveObject(seq) || strcmp(eb.Name(seq), "Level_Event_MechDamageEvents") != 0) return;
    UClass* cmp = eb.FindClass("SeqCond_CompareObject");
    UClass* objVar = eb.FindClass("SeqVar_Object");
    UClass* playerVar = eb.FindClass("SeqVar_Player");
    APawn* shep = PortSquad::Get().LocalShepard();
    if (!cmp || !objVar || !playerVar || !shep || !eb.IsLiveObject(shep) || eb.IsPendingKill(shep)) return;
    auto& outs = Field<TArray<uint8_t>>(op, SeqOp_OutputLinks);
    for (int i = 0; outs.Data && i < std::min(outs.Count, 4); ++i) {
        auto& to = Field<TArray<uint8_t>>(outs.Data + static_cast<size_t>(i) * SeqOutputLink_Stride, SeqOutputLink_Links);
        for (int k = 0; to.Data && k < std::min(to.Count, 4); ++k) {
            UObject* next = Field<UObject*>(to.Data + static_cast<size_t>(k) * SeqOutputInputLink_Stride, SeqOutputInputLink_LinkedOp);
            if (!next || !eb.IsLiveObject(next) || !eb.IsA(next, cmp)) continue;
            auto& links = Field<TArray<uint8_t>>(next, SeqOp_VariableLinks);
            for (int l = 0; links.Data && l < std::min(links.Count, 4); ++l) {
                auto& vars = Field<TArray<UObject*>>(links.Data + static_cast<size_t>(l) * SeqVarLink_Stride, SeqVarLink_LinkedVariables);
                for (int v = 0; vars.Data && v < std::min(vars.Count, 4); ++v) {
                    UObject* var = vars.Data[v];
                    if (!var || !eb.IsLiveObject(var) || !eb.IsA(var, objVar) || eb.IsA(var, playerVar)) continue;
                    UObject* who = Field<UObject*>(var, SeqVarObject_ObjValue);
                    if (!who || !eb.IsLiveObject(who) || !eb.IsA(who, "Pawn") || who == shep) continue;
                    if (!PortSquad::Get().IsPlayerPawn(static_cast<APawn*>(who))) continue;
                    Field<UObject*>(var, SeqVarObject_ObjValue) = shep;
                    static int s_logs = 0;
                    if (s_logs < 20 && ++s_logs)
                        Log("PortScenes: " + eb.FullPath(op, 12) + ": the hit of a co-op player's " + eb.NameWithNumber(who) + " counts as Shepard's");
                }
            }
        }
    }
}
#endif

namespace PortHooks {
std::atomic<uint32_t> g_activatedName{ 0xFFFFFFFFu };
void OnSeqOpActivated(UObject* op) {
    PortScenes::Get().OnOpActivated(op);
#if ME_GAME == 2
    NearestToHostShepard(op);                 // v0.21.243
    CoopHitIsPlayers(op);                     // v0.21.279
    PortCombat::Get().OnLevelOp(op, false);   // v0.21.241
#endif
}
std::atomic<const void*> g_guardPC{ nullptr };      // v0.19.118 (census N2)
std::atomic<const void*> g_guardPawn{ nullptr };
std::atomic<uint32_t> g_guardNames[kGuardNames] = { {0xFFFFFFFFu}, {0xFFFFFFFFu}, {0xFFFFFFFFu}, {0xFFFFFFFFu}, {0xFFFFFFFFu}, {0xFFFFFFFFu} };
bool GuardPlayerOp(UObject* object, const void* parms) { return PortScenes::Get().GuardPlayerOp(object, parms); }
std::atomic<const void*> g_skipOpClass[kSkipOpClasses] = { {nullptr}, {nullptr}, {nullptr}, {nullptr}, {nullptr}, {nullptr} };   // v0.19.118 (census N4)
void OnSkippedOp(UObject* op) { PortScenes::Get().OnSkippedOp(op); }
std::atomic<const void*> g_debugTransitionClass{nullptr};   // v0.21.169 (ME2)
bool IsDebugSequenceOp(UObject* op) {
    EngineBridge& eb = EngineBridge::Get();
    UObject* seq = op ? Field<UObject*>(op, Object_Outer) : nullptr;
    if (!seq || !eb.IsLiveObject(seq)) return false;
    const char* n = eb.Name(seq);
    return n && _strnicmp(n, "SEQ_DEBUG_", 10) == 0;
}
}

#if ME_GAME == 2
static bool SequenceTicked(EngineBridge& eb, UObject* seq);   // v0.19.129 (O1), below
struct FactoryWatch { UObject* op; uint32_t collision; uint32_t visibility; uint32_t abort; double untilMs; bool blockLogged = false; double runMs = 0; bool gaveUp = false; };   // v0.21.114 (n18, 002794)
static std::vector<FactoryWatch> s_factoryWatch;
static void FactoryWatchTick(EngineBridge& eb, double now);   // below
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
constexpr double kSpawnRunGapMs = 250.0, kSpawnRunCapMs = 3000.0;   // v0.21.195 (ME2): between two host runs of one spawner started here
constexpr int kMaxHoldLogs = 300;   // v0.21.268: 60 were used up by the 'held' lines alone (004291)
#endif
#if ME_GAME == 1
constexpr int kMaxHoldLogs = 60;   // v0.21.277: ConvHoldTick's lines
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
#if ME_GAME == 2
    net.RegisterHandler(PacketType::KismetOpSeek, [this](uint8_t, const uint8_t* d, size_t) {   // v0.21.270: until ChaseLE2 registers its own, which hands on
        if (!NetManager::Get().IsClient()) return;
        KismetOpSeekPacket p; memcpy(&p, d, sizeof(p));
        HandleScenePace(p);
    });
#endif
#if ME_GAME == 1
    net.RegisterHandler(PacketType::KismetOpSeek, [this](uint8_t, const uint8_t* d, size_t) {   // v0.21.290
        if (!NetManager::Get().IsClient()) return;
        KismetOpSeekPacket p; memcpy(&p, d, sizeof(p));
        if (!std::isfinite(p.position) || p.position < 0.0f || p.position > 3600.0f) return;
        if (!std::isfinite(p.playRate) || p.playRate < 0.01f || p.playRate > 10.0f) p.playRate = 1.0f;
        if (p.position >= kSeekOver) {   // v0.21.326; v0.21.329: gates too, then hash 0
            if (p.opPathHash == 0) { m_gatesMs = EngineBridge::NowMs(); m_gatesWanted = m_overAtHost; }   // the gates come before hash 0, the scenes after it
            else if (m_overAtHost.size() < 1024) m_overAtHost.insert(p.opPathHash);
            return;
        }
        if (m_seeks.size() > 32) m_seeks.clear();
        m_seeks[p.opPathHash] = Seek{ p.position, p.playRate, EngineBridge::NowMs() };
        char b[96];
        snprintf(b, sizeof b, "PortScenes: the host's matinee #%08x is at %.1f s (rate %.2f): our late copy plays from there", p.opPathHash, p.position, p.playRate);
        Log(b);
    });
#endif
}

void PortScenes::OnSessionEnded() {
#if ME_GAME == 1
    LateSceneEnd("the session ended");   // v0.21.345
#endif
#if ME_GAME == 2
    ScenePaceStop();   // v0.21.270
#endif
    m_activated.clear();
    m_starts.clear();
    m_binds.clear();
    m_lastSentMs.clear();
#if ME_GAME == 2
    m_hostHeld.clear();   // v0.21.305
#endif
    m_lastSentInput.clear();
    m_rebinds.clear();
    m_showWatch.clear();
    m_movieWatch.clear();
    m_hubTalks.clear();
    m_liveTalk = LiveTalk{};   // v0.21.289
#if ME_GAME == 1
    m_liveScene = LiveScene{}; m_seeks.clear(); m_seekWatch.clear(); CatchUpsStop();   // v0.21.290
    m_overAtHost.clear();   // v0.21.326 (a scene already running fast ends as it is)
    ResetGates();           // v0.21.329
    for (uint8_t s = 0; s < kMaxPlayers; ++s) { m_overAskedMs[s] = 0; m_overSent[s].clear(); }
#endif
    m_hubWatch = HubWatch{};
    m_hubHoldMs = 0;
}

bool PortScenes::Alive(const Op& o) const {
    EngineBridge& eb = EngineBridge::Get();
    TArray<UObject*>* objs = eb.GObjects();
    return objs && o.gobjIndex >= 0 && o.gobjIndex < objs->Count && objs->Data[o.gobjIndex] == o.op && !eb.IsPendingKill(o.op);
}

#if ME_GAME == 1
static uint32_t SceneHash(UObject* op) {   // as HostLiveSceneTick's KismetOpStart: of the path as the packet holds it
    KismetOpStartPacket p{};
    CopyToField(p.path, EngineBridge::Get().FullPath(op, 12));
    return Fnv1a32(p.path);
}
#endif

#if ME_GAME == 1
// v0.21.377 (E4384-1, me1-qa 004384): "was it the player who hit Saren's flyer?" ends the fight at 50 % health; here the player is our squadmate,
// whose hit the host counts as a squadmate's (25 %). Not asked on a client: the host's end of the fight starts the scene here
static void HoldPlayerHitQuestion(UObject* op) {
    EngineBridge& eb = EngineBridge::Get();
    static const char* const kOps[] = {
        "BIOA_JUG80_07_DSG.TheWorld.PersistentLevel.Main_Sequence.Plot_CH2Virmire_Extraction80.SarenFlyerCombat.SequenceReference_45.Sequence_2812.SeqCond_CompareObject_0",
        "BIOA_JUG80_13_DSG.TheWorld.PersistentLevel.Main_Sequence.Plot_CH2Virmire_Incursion40.Saren_Encounter_in_JUG40.SarenFlyerCombat.SequenceReference_45.Sequence_3025.SeqCond_CompareObject_0",
    };
    if (strcmp(eb.Name(op), "SeqCond_CompareObject") != 0) return;
    const std::string path = eb.FullPath(op, 12);
    if (path != kOps[0] && path != kOps[1]) return;
    auto& ins = Field<TArray<uint8_t>>(op, SeqOp_InputLinks);
    int held = 0;
    for (int i = 0; ins.Data && i < std::min(ins.Count, 8); ++i) {
        uint32_t& f = Field<uint32_t>(ins.Data + static_cast<size_t>(i) * SeqInputLink_Stride, SeqInputLink_Flags);
        if (f & SeqInputLink_bDisabled) continue;
        f |= SeqInputLink_bDisabled;
        ++held;
    }
    if (!held) return;   // v0.21.379: seen again, off already
    Log("PortScenes: " + path + ": " + std::to_string(held) + " input(s) off here: our hits don't end this fight, the host's game does");
}
#endif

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
#if ME_GAME == 1
        ++m_scanPasses;   // v0.21.329
        for (auto it = m_gates.begin(); it != m_gates.end();) { if (GateAlive(it->first, it->second)) ++it; else it = m_gates.erase(it); }
#endif
    }
#if ME_GAME == 1
    UClass* gateCls = eb.FindClass("SeqAct_Gate");
    UClass* cmpCls = NetManager::Get().IsClient() ? eb.FindClass("SeqCond_CompareObject") : nullptr;   // v0.21.377
#endif
    if (m_scanCursor == 0) m_slots.BeginPass(objs->Count);
    const int end = std::min(objs->Count, m_scanCursor + kScanSlice);
    // v0.21.253 (me2-qa 004217: 5 to 6 ms of every frame): what an op is depends only on its class, so each class is sorted once a slice
    enum : uint8_t { kInterp = 1, kConv = 2, kAttach = 4, kFactory = 8, kToggle = 16, kMovie = 32, kGate = 64, kCompare = 128 };
    auto kindsOf = [&](const UObject* o) -> uint8_t {
        if (!eb.IsA(o, seqOp)) return 0;
#if ME_GAME == 1
        if (gateCls && eb.ClassOf(o) == gateCls) return kGate;
        if (cmpCls && eb.ClassOf(o) == cmpCls) return kCompare;
#endif
        const char* cls = eb.Name(eb.ClassOf(o));
        uint8_t k = 0;
        if (interp && eb.IsA(o, interp)) k |= kInterp;
        if (strstr(cls, "StartConversation")) k |= kConv;   // Bio/SFXSeqAct_StartConversation (not ambient)
        if (strstr(cls, "SeqAct_AttachToActor")) k |= kAttach;
        if (eb.IsA(o, "SeqAct_ActorFactory")) k |= kFactory | kToggle;
        if (eb.IsA(o, "SeqAct_Toggle") || eb.IsA(o, "SeqAct_ToggleHidden")) k |= kToggle;   // by class (ME3 v0.18.1)
        if (strstr(cls, "MovieBink")) k |= kMovie;   // v0.19.84 (000787)
#if ME_GAME == 2
        if (strstr(cls, "ModifyPropertyPawn")) k |= kGate;   // v0.21.294: ME2 has no use for the gate bit; see Op::modify
#endif
        return k;
    };
    ClassScan scan;
    for (int i = m_scanCursor; i < end; ++i) {
        UObject* o = objs->Data[i];
        if (!m_slots.Look(i, o) || !o) continue;   // v0.21.257 (ME3 v0.21.189): nearly every slot holds what it held a pass ago
        const uint8_t kinds = scan.Of(o, kindsOf);
        if (!kinds) continue;
        if (const auto known = m_byPtr.find(o); known != m_byPtr.end()) {
            if (m_ops[known->second].gobjIndex != i) m_slots.Forget(i);   // a freed op's address in a new slot (me1-code): ours after the wrap
            continue;
        }
        if (strncmp(eb.Name(o), "Default__", 9) == 0) continue;
#if ME_GAME == 1
        if (kinds & kCompare) { HoldPlayerHitQuestion(o); continue; }   // v0.21.377
        if (kinds & kGate) {   // v0.21.329
            auto known = m_gates.find(o);
            if (known != m_gates.end() && known->second.gobjIndex == i) continue;
            if (eb.FullPath(o, 12).find(".TheWorld.") != std::string::npos) m_gates[o] = GateOp{ i, SceneHash(o) };
            continue;
        }
#endif
        Op op;
        op.interp = (kinds & kInterp) != 0;
        op.conv = (kinds & kConv) != 0;
        op.attach = (kinds & kAttach) != 0;
        op.factory = (kinds & kFactory) != 0;
        op.toggle = (kinds & kToggle) != 0;
        op.movie = (kinds & kMovie) != 0;
        // Only ops placed in this world: not archetype templates (BioSeq_*, BioVFX_*, BioDpl_* packages) and never the
        // character screen's UI world (run 000106: its BIOG_UIWorld matinees are director cutscenes).
        const std::string path = eb.FullPath(o, 12);
        if (path.find(".TheWorld.") == std::string::npos || path.rfind("BIOG_UIWorld", 0) == 0) continue;
#if ME_GAME == 2
        op.modify = (kinds & kGate) != 0;
        if (op.modify && !(JokerWatchLE2::InAttackLevel(path) && (path.find(".ANIMCUTSCENE_") != std::string::npos || path.find(".Begin_As_Joker.") != std::string::npos))) continue;   // the latter: v0.21.295
#endif
        op.prefab = path.find("PrefabSequence") != std::string::npos || path.find("Prefab_Seq") != std::string::npos ||
                    path.find(".Prefabs.") != std::string::npos;
        op.op = o;
        op.gobjIndex = i;
        op.lastCount = Field<int32_t>(o, SeqOp_ActivateCount);   // baseline: only new runs count
        op.sendBase = op.lastCount;                               // v0.21.153
#if ME_GAME == 2
        op.seenMs = EngineBridge::NowMs();
        op.unseenRuns = op.factory ? std::max(0, op.lastCount) : 0;
#endif
        m_byPtr[o] = m_ops.size();
        m_ops.push_back(op);
#if ME_GAME == 1
        // v0.21.291 (me1-qa 003562: the host's load replayed River Ambush at once, 4 s before this world settled, so no start went out
        // and the client that followed the load, settled 10 s into it, saw only the host's camera): a cinematic matinee already playing
        // when we first see it in a new world is our live cutscene; HostLiveSceneTick sends it, with where it is, to each player here
        if (op.interp && !m_liveScene.op && NetManager::Get().IsHost() && NetManager::Get().ConnectedClientCount() > 0) {
            const uint32_t fl = Field<uint32_t>(o, Interp_Flags);
            if ((fl & Interp_bIsPlaying) && !(fl & Interp_bLooping) && IsCinematic(m_ops.back())) {
                const double now = EngineBridge::NowMs();
                m_liveScene = LiveScene{};
                m_liveScene.op = o; m_liveScene.atMs = now;
                m_lastSentMs[o] = now;
                char b[64];
                snprintf(b, sizeof b, " (at %.1f s)", Field<float>(o, Interp_Position));
                Log("PortScenes: our cutscene " + path + " was already playing when we started watching this world" + b +
                    ": each player in our world is sent it from where it is");
            }
        }
#endif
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
    if (!o || !(o->toggle || o->interp || o->conv || o->movie || o->modify)) return;   // movie: v0.19.85 (000789: dropped here)
    if (!m_sawActivated)
        Log("PortScenes: SequenceOp.Activated reaches the hook (first watched op: " + std::string(EngineBridge::Get().Name(EngineBridge::Get().ClassOf(op))) + ")");
    m_sawActivated = true;
    uint8_t input = kOpInputUnknown;
    auto& ins = Field<TArray<uint8_t>>(op, SeqOp_InputLinks);
    for (int i = 0; ins.Data && i < std::min(ins.Count, 16); ++i)
        if (Field<uint32_t>(ins.Data + static_cast<size_t>(i) * SeqInputLink_Stride, SeqInputLink_Flags) & SeqInputLink_bHasImpulse) { input = static_cast<uint8_t>(i); break; }
    m_activated.emplace_back(op, input);
}

#if ME_GAME == 2
static void LaunchTalkTick(double now);
static void LaunchTalkStarts(UObject* op, const std::string& path, double now);
#endif
void PortScenes::Tick() {
    EngineBridge& eb = EngineBridge::Get();
#if ME_GAME == 2
    PlayerGroupTick();   // v0.21.215
    LaunchTalkTick(EngineBridge::NowMs());   // v0.21.320: also when we have left the session
#endif
    PlayerGuardTick();   // v0.19.118 (census N2)
    if (eb.WorldEpoch() != m_epoch) {
        m_epoch = eb.WorldEpoch();
#if ME_GAME == 1
        m_lateOp = nullptr;   // v0.21.345: gone with its world
        m_lateDriveMs = 0;
#endif
        m_ops.clear();
        m_byPtr.clear();
        m_slots.Clear();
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
#if ME_GAME == 2
        m_hostHeld.clear();   // v0.21.305
#endif
        m_ambientLogged.clear();
        m_hubTalks.clear();
        m_liveTalk = LiveTalk{};   // v0.21.289
#if ME_GAME == 1
        m_liveScene = LiveScene{}; m_seeks.clear(); m_seekWatch.clear(); CatchUpsStop();   // v0.21.290
        m_worldSinceMs = EngineBridge::NowMs();   // v0.21.326
        m_overAtHost.clear(); m_fastScenes.clear();
        m_gates.clear(); m_scanPasses = 0;   // v0.21.329
        ResetGates();
        for (uint8_t s = 0; s < kMaxPlayers; ++s) { m_overAskedMs[s] = 0; m_overSent[s].clear(); }
#endif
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
        m_sceneReShown.clear();   // v0.21.131
        m_sceneKeepLogs = 0;
        m_holdLogs = m_heldCount = 0;   // v0.21.99
        m_holdOn = false;
        m_convHoldOn = false;   // v0.21.277
#if ME_GAME == 1
        m_soloMute = SoloMuted{};   // v0.21.314: the old world's op
#endif
        m_missionWorld = m_missionHubLogged = false;
#if ME_GAME == 2
        s_factoryWatch.clear();   // v0.21.114: the old world's ops are gone
#endif
    }
    NetManager& net = NetManager::Get();
    const bool active = m_forced || (net.IsActive() && (net.IsClient() || net.ConnectedClientCount() > 0));
    // v0.19.9 (D1): hubs too, for the host's talks with a squadmate a player plays (nothing else is sent or started there)
    bool hub = !eb.InMission();
#if ME_GAME == 2
    // v0.21.144 (me2-qa 003295, BioP_N7Geth1: the level's store_the_henchmen_in_the_squad emptied the squad, so this world counted as
    // a hub; the host's Posses_Hammerhead.SeqAct_ActorFactory_2 ran 0.5 s later and was never sent, while the client's own run of it
    // was still held (F2697), so the client never had the host's Hammerhead): a world that was a mission stays one until it changes
    if (!hub && !m_missionWorld) {
        m_missionWorld = true;
    } else if (hub && m_missionWorld && eb.InGame()) {
        hub = false;
        if (!m_missionHubLogged) {
            m_missionHubLogged = true;
            Log("PortScenes: " + eb.MapName() + "'s squad is empty now (the level stored it); still a mission here: the host's runs are sent and our spawners keep following them");
        }
    }
#endif
    SpawnHoldTick(active && net.IsClient() && !hub && eb.InGame() && eb.WorldSettled(), EngineBridge::NowMs());   // v0.21.99 (ME2)
    ConvHoldTick(active && net.IsClient() && eb.InGame() && eb.WorldSettled() && PortSquad::Get().HostSpecialMode() != 0, EngineBridge::NowMs());   // v0.21.277 (ME1)
    if (!active || !eb.InGame() || !eb.WorldSettled()) { m_activated.clear(); return; }
    if (net.IsClient()) DriveTick(EngineBridge::NowMs());   // v0.19.129 (O1)
#if ME_GAME == 2
    FactoryWatchTick(eb, EngineBridge::NowMs());   // v0.21.114
#endif
    if (net.IsClient() && !hub) SceneLevelKeepTick(EngineBridge::NowMs());   // v0.19.130
    ScanSlice();
    const double now = EngineBridge::NowMs();
    if (now < m_nextPollMs) return;
    m_nextPollMs = now + kPollMs;
#if ME_GAME == 1
    if (net.IsClient()) PlayedTick(now);       // v0.21.376
    if (net.IsClient()) LateSceneTick(now);    // v0.21.345
    if (net.IsClient()) CastFixTick(now);      // v0.21.351
    if (net.IsHost()) HostLiveTalkTick(now);   // v0.21.289
    if (net.IsHost()) HostLiveSceneTick(now);  // v0.21.290
    if (net.IsClient()) { SeekWatchTick(now); CatchUpTick(now); }   // v0.21.290, v0.21.357
#endif
#if ME_GAME == 2
    ScenePaceTick(now);   // v0.21.270
    WatchedTick(now);     // v0.21.298
#endif
    ScenePosTick(now);
    if (hub) {
        if (net.IsHost()) {
            for (auto& [op, input] : m_activated) {
                Op* o = FindOp(op);
#if ME_GAME == 2
                if (o && !o->conv && Alive(*o)) HostWatchedOp(*o, input, now);   // v0.21.291
#endif
                if (!o || !o->conv || !Alive(*o)) continue;
                bool queued = false;
                for (const HubTalk& t : m_hubTalks) queued = queued || t.op == op;
                if (!queued && m_hubTalks.size() < 16) { m_lastHubTalkMs = now; m_lastHubTalkSent = 0; m_hubTalks.push_back({ op, input, now, 0, PortKismet::Get().HubAcceptedFor(3000.0) }); }
            }
            m_activated.clear();
            for (auto& o : m_ops) {
                if (!Alive(o)) continue;
#if ME_GAME == 2
                // v0.21.303 (E189-1, 000189: after the host's Resume its PratAttack began 5 s before its world was settled, and no client was told):
                // one of the attack's scenes that plays and was never sent goes out now; a watching client takes it to the host's place
                if (o.interp && !o.toggle && PortSquad::Get().HostPlaysJoker() && m_lastSentMs.count(o.op)) HostHeldTick(o, now);   // v0.21.304
                if (o.interp && !o.toggle && PortSquad::Get().HostPlaysJoker() && !m_lastSentMs.count(o.op) &&
                    (Field<uint32_t>(o.op, Interp_Flags) & (Interp_bIsPlaying | Interp_bLooping)) == Interp_bIsPlaying && IsCinematic(o)) {
                    m_hostHeld.erase(o.op);
                    HostWatchedOp(o, 0, now);
                    if (m_lastSentMs.count(o.op)) {
                        HostSendBindings(o.op);
                        Log("PortScenes: " + eb.FullPath(o.op, 12) + " ran before we could send it: sent now, at " + std::to_string(Field<float>(o.op, Interp_Position)) + " s");
                    }
                }
#endif
                const int32_t c = Field<int32_t>(o.op, SeqOp_ActivateCount);
                if (c == o.lastCount) continue;
                o.lastCount = c;                       // the missions' Report baseline
#if ME_GAME == 2
                if (!o.conv) HostWatchedOp(o, kOpInputUnknown, now);   // v0.21.291: its actors, and a run the hook missed
#endif
                if (!o.conv) continue;
                bool queued = false;                   // the Activated hook missed it: by its count, input unknown
                for (const HubTalk& t : m_hubTalks) queued = queued || t.op == o.op;
                if (!queued && m_hubTalks.size() < 16) { m_lastHubTalkMs = now; m_lastHubTalkSent = 0; m_hubTalks.push_back({ o.op, kOpInputUnknown, now, 0, PortKismet::Get().HubAcceptedFor(3000.0) }); }
            }
#if ME_GAME == 2
            AdoptBriefingLE2(now);   // v0.21.307
#endif
            HostHubTalkTick(now);
        } else if (net.IsClient()) {
#if ME_GAME == 2
            DebriefTickLE2(now);     // v0.21.307
            FarTalkTickLE2(now);     // v0.21.338
            DebriefRetryLE2(now);    // v0.21.309
#endif
            ClientApplyOpStarts(now);
            ClientHubWatchTick(now);
        }
        return;
    }
    m_hubTalks.clear();
#if ME_GAME == 1
    ChunkWaitTick(now);   // v0.21.381
    if (net.IsHost()) HostScenesOverTick(now); else if (net.IsClient()) ClientScenesOverTick(now);   // v0.21.326
#endif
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
    // v0.21.176 (me2-qa 003442, BioP_PtyMtL): ClientApplyOpStarts takes its own hub test (!InMission), so a hub talk can start a
    // watch in a world kept a mission by v0.21.144 (the party map stores its squad); its end, ClientHubWatchTick, ran only on the
    // hub branch, so the watch never ended and PortSquad never took our squadmate back. It ends here too
    if (net.IsClient()) ClientHubWatchTick(now);
}

void PortScenes::ReleaseHold(Op& o) {   // v0.21.277: both games (ME1's held story talks, ConvHoldTick)
    if (!o.held) return;
    o.held = false;
    if (m_heldCount > 0) --m_heldCount;
    const uint32_t mask = o.heldMask;
    o.heldMask = 0;
    if (!Alive(o)) return;
    auto& ins = Field<TArray<uint8_t>>(o.op, SeqOp_InputLinks);
    for (int i = 0; ins.Data && i < std::min(ins.Count, 32); ++i)
        if (mask & (1u << i)) Field<uint32_t>(ins.Data + static_cast<size_t>(i) * SeqInputLink_Stride, SeqInputLink_Flags) &= ~SeqInputLink_bDisabled;
}

#if ME_GAME == 1
void PortScenes::ProbeLateScene(double ms, const std::string& filter) {
    LateSceneEnd("armed anew or off");
    m_lateMs = filter.empty() ? 0 : ms;
    m_lateFilter = filter;
    Log("PortScenes: probe latescene: " + (m_lateMs > 0 ? "the next host cutscene matching '" + filter + "' starts here " + std::to_string(static_cast<int>(ms)) +
        " ms after its word" : std::string("off")));
}

void PortScenes::LateSceneTick(double now) {
    (void)now;
    if (m_lateMs <= 0 || m_lateOp) return;
    EngineBridge& eb = EngineBridge::Get();
    for (auto& o : m_ops) {
        if (!o.interp || o.held || !Alive(o)) continue;
        const std::string path = eb.FullPath(o.op, 12);
        if (path.find(m_lateFilter) == std::string::npos) continue;
        auto& ins = Field<TArray<uint8_t>>(o.op, SeqOp_InputLinks);
        for (int i = 0; ins.Data && i < std::min(ins.Count, 32); ++i) {
            uint32_t& f = Field<uint32_t>(ins.Data + static_cast<size_t>(i) * SeqInputLink_Stride, SeqInputLink_Flags);
            if (f & SeqInputLink_bDisabled) continue;
            f |= SeqInputLink_bDisabled;
            o.heldMask |= 1u << i;
        }
        o.held = true;
        ++m_heldCount;
        m_lateOp = o.op;
        Log("PortScenes: probe latescene: " + path + " is held here (run " + std::to_string(Field<int32_t>(o.op, SeqOp_ActivateCount)) + " times so far)");
        return;
    }
}

void PortScenes::LateSceneEnd(const char* why) {
    m_lateDriveMs = 0;
    if (m_lateMs <= 0 && !m_lateOp) return;
    if (m_lateOp)
        if (Op* o = FindOp(m_lateOp)) ReleaseHold(*o);
    Log(std::string("PortScenes: probe latescene: ") + (m_lateOp ? "let go" : "disarmed") + " (" + why + ")");
    m_lateOp = nullptr;
    m_lateMs = 0;
}
#endif

// v0.21.99 (ME2, F2697; see kOwnSpawnWindowMs; v0.21.101: plain SeqAct_ActorFactory only): on: we are a client in a mission. Every spawner of this world that isn't a prefab's
// gets its input links disabled (only those the level left enabled; heldMask remembers ours) and is logged once ('our own runs held');
// off (the host, no session, a hub, a load, the world's first 30 s) puts back exactly what we disabled.
// v0.21.264 (me2-qa F4273-1, 004273: four enemies the host didn't have; 003939 on 22 Dec had one of them): when we have to start a host's
// run of a spawner, our own chain is late, not away: AIFactory_0's end led to AIFactory_6 0.05 s after we had started that one too, and the
// fight's CombatController ran RespawnFactory_3 and _1 again 0.8 and 15 s after ours. Such a spawner follows the host's runs from then on.
// Its subclasses' host runs do reach us (n18's trouble in .101 was that they didn't): this one just did. Probe followforced 0|1
bool g_followForcedSpawners = true;
// v0.21.267 (me2-qa F4284-1, 004284: the client's ambush came 15 s before the host's, by voice lines that ended at once here, and made six
// enemies of its own): ME2's two enemy spawner classes are held too, all of them. Both classes' host runs reach us by now (004284: 17 of 17),
// and a held spawner starts them at once, not after 1.5 s. Probe holdspawners 0|1
bool g_holdEnemySpawners = true;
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
    bool releasing = false;   // v0.21.146
    for (auto& o : m_ops) {
        if (!o.factory || o.prefab) continue;
        // v0.21.101 (me2-qa 002709, n18 Omega: the 12 BioSeqAct_RespawnFactory held here never ran, since the host's runs of that
        // class aren't replayed (a host-only class in the level data), and the host's enemies were missing here): only the plain
        // SeqAct_ActorFactory, whose host runs PortScenes replays (002704), is held; its subclasses run here as before .99
        const char* cls = eb.Name(eb.ClassOf(o.op));
        const bool enemies = strcmp(cls, "SFXSeqAct_AIFactory") == 0 || strcmp(cls, "BioSeqAct_RespawnFactory") == 0;
        if (strcmp(cls, "SeqAct_ActorFactory") != 0 && !(enemies && g_holdEnemySpawners) && !(o.followHost && g_followForcedSpawners)) {
            if (o.held) ReleaseHold(o);   // the probe switched it off
            continue;
        }
        if (!Alive(o)) { if (o.held && m_heldCount > 0) --m_heldCount; o.held = false; o.heldMask = 0; continue; }
        // v0.21.146 (me2-qa 003299, N7Geth1: the host ran Posses_Hammerhead.SeqAct_ActorFactory_2 once, and in the 1 s it was let go
        // here our own chain ran it twice more, so we had three Hammerheads besides our own): a released spawner is held again as
        // soon as its one run went by (checked every tick while one is released), at the latest after the 1 s
        if (on && now < o.releaseUntilMs && o.releaseCount >= 0 && Field<int32_t>(o.op, SeqOp_ActivateCount) > o.releaseCount) {
            o.releaseUntilMs = 0;
            o.releaseCount = -1;
            Log("PortScenes: spawner " + eb.FullPath(o.op, 12) + " ran the host's run here; held again");
        }
        if (!on || now < o.releaseUntilMs) { ReleaseHold(o); releasing = releasing || (on && now < o.releaseUntilMs); continue; }
        auto& ins = Field<TArray<uint8_t>>(o.op, SeqOp_InputLinks);
        for (int i = 0; ins.Data && i < std::min(ins.Count, 32); ++i) {
            uint32_t& f = Field<uint32_t>(ins.Data + static_cast<size_t>(i) * SeqInputLink_Stride, SeqInputLink_Flags);
            if (f & SeqInputLink_bDisabled) continue;          // the level's own, or ours already
            f |= SeqInputLink_bDisabled;
            o.heldMask |= 1u << i;
        }
        if (!o.held) {
            o.held = true;
            if (!o.everHeld) o.firstHeldMs = now;
            o.everHeld = true;
            ++m_heldCount;
            if (!o.holdLogged && m_holdLogs < kMaxHoldLogs) {
                o.holdLogged = true;
                ++m_holdLogs;
                Log("PortScenes: spawner " + eb.FullPath(o.op, 12) + " (" + eb.Name(eb.ClassOf(o.op)) + "): our own runs held; the host's runs start it here");
            }
        }
    }
    if (releasing) m_holdPollMs = now;   // v0.21.146: every tick while a released spawner waits for its run
#else
    (void)on; (void)now;
#endif
}

#if ME_GAME == 1
// v0.21.314 (ME1): a talk op whose talk we ended early finishes without running what the level has after the talk: its outputs' link
// counts read 0 until it is done (the engine's op loop walks a fired output's links by that count, exe 0x51cf18), then they are back
void PortScenes::SoloMute(UObject* op, double now) {
    if (m_soloMute.op) return;
    Op* o = FindOp(op);
    if (!o || !(Field<uint32_t>(op, SeqOp_Flags) & SeqOp_bActive)) return;
    auto& outs = Field<TArray<uint8_t>>(op, SeqOp_OutputLinks);
    if (!outs.Data || outs.Count <= 0 || outs.Count > 8) return;
    m_soloMute = SoloMuted{};
    m_soloMute.op = op;
    m_soloMute.gobjIndex = o->gobjIndex;
    m_soloMute.untilMs = now + 3000.0;
    m_soloMute.n = outs.Count;
    for (int i = 0; i < outs.Count; ++i) {
        auto& links = Field<TArray<uint8_t>>(outs.Data + static_cast<size_t>(i) * SeqOutputLink_Stride, SeqOutputLink_Links);
        m_soloMute.count[i] = links.Count;
        links.Count = 0;
    }
}

void PortScenes::SoloMuteTick(double now) {
    if (!m_soloMute.op) return;
    EngineBridge& eb = EngineBridge::Get();
    Op probe;
    probe.op = m_soloMute.op;
    probe.gobjIndex = m_soloMute.gobjIndex;
    if (!Alive(probe)) { m_soloMute = SoloMuted{}; return; }   // its level went away
    const bool done = !(Field<uint32_t>(m_soloMute.op, SeqOp_Flags) & SeqOp_bActive);
    if (!done && now < m_soloMute.untilMs) return;
    auto& outs = Field<TArray<uint8_t>>(m_soloMute.op, SeqOp_OutputLinks);
    for (int i = 0; outs.Data && i < std::min(outs.Count, m_soloMute.n); ++i) {
        auto& links = Field<TArray<uint8_t>>(outs.Data + static_cast<size_t>(i) * SeqOutputLink_Stride, SeqOutputLink_Links);
        if (links.Count == 0 && m_soloMute.count[i] > 0 && m_soloMute.count[i] <= links.Max) links.Count = m_soloMute.count[i];
    }
    Log("PortScenes: story talk " + eb.FullPath(m_soloMute.op, 12) + (done ? ": the op we ended is done" : ": the op we ended still runs after 3 s") +
        "; its outputs are back");
    m_soloMute = SoloMuted{};
}
#endif

// v0.21.277 (ME1, me1-qa 003366, Virmire: once .276 streamed the salarian camp in on a client riding the host's Mako, the camp's
// SeqEvent_LevelLoaded_0 chain (BIOA_JUG20_08_DSG Plot_CH2_Virmire_Rendezvous_20.jug20_sal_captainkirrahe_dlg: SequenceReference_6's
// ActionStation and matinees, ActivateHenchmen, Delay, OverrideStagePlacement) ran BioSeqAct_StartConversation_2 on the client
// alone: the host's copy of the chain waits in SequenceReference_6 while the host drives, so the client sat in Kirrahe's talk by
// itself, 'STUCK conversation', no control for 68 s). on: a client while the host is in a special section (the Mako). A story
// talk (a StartConversation whose conversation isn't ambient) can't start here by itself then: its inputs are disabled, as ME2's
// spawners are (a bDisabled input stops the op; BioSeqAct_StartConversation is native latent, SFXGame.txt #19525, so there is no
// script event to skip); the host's run of it starts it here (ClientApplyOpStarts releases it for that run). Ambient talks
// (squad banter while driving) stay local. Off again: every held talk is let go (an impulse that came meanwhile is gone; the
// host's own run starts the talk).
void PortScenes::ConvHoldTick(bool on, double now) {
#if ME_GAME == 1
    EngineBridge& eb = EngineBridge::Get();
    SoloMuteTick(now);
    if (on != m_convHoldOn) {
        m_convHoldOn = on;
        int held = 0;
        for (auto& o : m_ops) held += o.conv && o.held;
        Log(on ? std::string("PortScenes: the host is in a special section: our story talks wait for the host's runs (our own Kismet can't start one)")
               : "PortScenes: the host's special section is over: our story talks run by themselves again (" + std::to_string(held) + " let go)");
    }
    if (!on) {
        bool any = false;
        for (auto& o : m_ops) if (o.conv && o.held) { ReleaseHold(o); any = true; }
        (void)any;
        return;
    }
    if (now < m_convHoldPollMs) return;
    m_convHoldPollMs = now + kPollMs;
    for (auto& o : m_ops) {
        if (!o.conv || o.prefab) continue;
        if (!Alive(o)) { if (o.held && m_heldCount > 0) --m_heldCount; o.held = false; o.heldMask = 0; continue; }
        if (now < o.releaseUntilMs) {   // released for the host's run: held again once that run went by
            if (o.releaseCount >= 0 && Field<int32_t>(o.op, SeqOp_ActivateCount) > o.releaseCount) {
                o.releaseUntilMs = 0;
                o.releaseCount = -1;
                if (m_holdLogs < kMaxHoldLogs) { ++m_holdLogs; Log("PortScenes: story talk " + eb.FullPath(o.op, 12) + " ran the host's run here; held again"); }
            } else {
                ReleaseHold(o);
                m_convHoldPollMs = now;   // every tick while it waits for that run
                continue;
            }
        }
        if (PortGame::ConversationOpAmbient(o.op) == 1) continue;   // banter, barks: local
        if (m_holdLateMs > 0 && !o.held) {
            if (o.holdSeenMs <= 0) o.holdSeenMs = now;
            if (now - o.holdSeenMs < m_holdLateMs) continue;
        }
        auto& ins = Field<TArray<uint8_t>>(o.op, SeqOp_InputLinks);
        for (int i = 0; ins.Data && i < std::min(ins.Count, 32); ++i) {
            uint32_t& f = Field<uint32_t>(ins.Data + static_cast<size_t>(i) * SeqInputLink_Stride, SeqInputLink_Flags);
            if (f & SeqInputLink_bDisabled) continue;          // the level's own, or ours already
            f |= SeqInputLink_bDisabled;
            o.heldMask |= 1u << i;
        }
        // v0.21.279 (me1-qa 003375: Kirrahe's StartConversation_2 was held 0.5 s after JUG20_08 loaded here, yet conversation 690 started
        // 2.1 s later, our own: the level's chain had reached its Play input before our first scan of the new level, and the op, active,
        // waited for its preload; it plays once m_bPreLoading clears if m_bPlayRequested is set): a held talk caught preloading with a
        // play request of our own has that request taken back (the host's run asks again: ForceActivateInput on Play)
        if ((Field<uint32_t>(o.op, SeqOp_Flags) & 0x1u) != 0) {
            uint32_t& sf = Field<uint32_t>(o.op, StartConversation_Flags124);
            const bool pre = (sf & StartConversation_bPreLoading) != 0, asked = (sf & StartConversation_bPlayRequested) != 0;
            // v0.21.314 (me1-qa 003733: the host's start of the talk we had ended did nothing here for 4.7 s): the request stays set while
            // the op's talk runs, and its update returns at once without it (exe 0xc96b02), so the op could never finish. A talk of this op
            // that has started (m_bKismetInitiated) keeps its request; it is ended below
            UObject* own = Field<UObject*>(o.op, StartConversation_Conv);
            const bool started = own && eb.IsLiveObject(own) && Field<UObject*>(own, Conversation_KismetStart) == o.op &&
                                 (Field<uint32_t>(own, Conversation_Flags2C0) & Conversation_bKismetInitiated) != 0;
            const bool play = asked && !started;
            // v0.21.280 (me1-qa 003378: "preloading 0, play asked 1", and 690 started here 2.0 s later): any play request of ours on a
            // held talk is taken back, preloaded or not (the op waits on its stage / speakers with the request set)
            if (play) {
                sf &= ~StartConversation_bPlayRequested;
                if (++o.playClears == 2 && m_holdLogs < kMaxHoldLogs) {   // asked again after our first clear: the op (or its chain) asks each time
                    ++m_holdLogs;
                    Log("PortScenes: story talk " + eb.FullPath(o.op, 12) + " asked to play again here after we took the request back (taken back again)");
                }
            }
            if (!o.activeLogged && m_holdLogs < kMaxHoldLogs) {
                o.activeLogged = true;
                ++m_holdLogs;
                Log("PortScenes: story talk " + eb.FullPath(o.op, 12) + " was already running here when held (preloading " + (pre ? "1" : "0") +
                    ", play asked " + (asked ? "1" : "0") + (play ? "): our play request taken back" : started ? "): its talk plays here already" : "): no play request of ours"));
            }
        }
        if (!o.held) {
            o.held = true;
            ++m_heldCount;
            if (!o.holdLogged && m_holdLogs < kMaxHoldLogs) {
                o.holdLogged = true;
                ++m_holdLogs;
                Log("PortScenes: story talk " + eb.FullPath(o.op, 12) + ": our own start held while the host is in its special section; the host's run starts it here");
            }
        }
    }
    // v0.21.311 (me1-qa 003707: Kirrahe's talk was past its play request when we took that back; we sat in it alone for 22 s, and a
    // talk running here keeps the host's own from starting): a held talk that runs here while the host is in none is ended, but only on
    // a wheel that has waited 1 s with no pick (an end on a line still playing crashed ME1, v0.21.52)
    PortGame::ConvState c;
    UObject* by = nullptr;
    if (PortGame::ReadConversation(c) && c.active && !c.ended && !c.ambient && c.conv && !PortTalk::Get().HostTalkActive()) {
        UObject* ks = Field<UObject*>(c.conv, Conversation_KismetStart);
        for (const auto& o : m_ops) if (ks && o.op == ks && o.conv && o.held) { by = ks; break; }
    }
    if (!by || c.replies.size() < 2 || c.selected >= 0) { m_soloWheelMs = 0; return; }
    if (m_soloWheelMs <= 0) { m_soloWheelMs = now; return; }
    if (now - m_soloWheelMs < 1000.0) return;
    m_soloWheelMs = now + 4000.0;   // a refused end is tried again in 5 s
    std::string how;
    const bool ok = eb.IsLiveObject(c.conv) && PortGame::EndStaleConversation(c.conv, how);
    if (ok) {   // v0.21.314 (003733): the op finishes on its next update; what the level runs after the talk waits for the host's run
        SoloMute(by, now);
        PortGame::EndOrphanModeSoon();   // the letterbox and talk camera stayed 3 s more
    }
    if (m_soloEnds < 10) {
        ++m_soloEnds;
        Log("PortScenes: story talk " + eb.FullPath(by, 12) + " (resref " + std::to_string(c.resRef) + ", entry " + std::to_string(c.entry) +
            ") ran here alone while the host is in its special section: " + (ok ? "ended (" : "ending it FAILED (") + how + "); the host's run starts it here");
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
    if (!net.IsHost() || net.ConnectedClientCount() == 0) o.sendBase = c - o.runsSent;   // v0.21.153: runs with no one to tell are no backlog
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
        // v0.21.113 (me2-qa 002784: Omega 202Warzone's RespawnFactory_1 ran twice on the host 1.3 s apart, OpNet 'host 2', and
        // only the first reached the Activated hook, so the client never ran the second and the host's second vorcha had no copy
        // there): a respawn factory's run seen only by its count is sent too, as input 0 ('Spawn Pawn'). Its other input, 'Abort
        // Spawn', is linked from nothing in any ME2 level (the 104 level dumps with a BioSeqAct_RespawnFactory, 13 Dec).
        // v0.21.153 (me2-qa 003322, N7Spdr1: the host ran RespawnFactory_0 and _5 again ~0.2 s after their first sends; HostSendOp's
        // 300 ms 'one start per activation' and the 1.5 s 'recent' here both took the second for the first, so the client never ran
        // it and every later spawn there was one ordinal behind): a respawn factory's runs are counted, not timed. Runs since it was
        // found (ActivateCount) beyond the starts sent go out now, past the 300 ms window
        else if (o.factory && c - o.sendBase > o.runsSent && EngineBridge::Get().IsA(o.op, "BioSeqAct_RespawnFactory")) {
            const int unsent = c - o.sendBase - o.runsSent;
            Log("PortScenes: " + EngineBridge::Get().FullPath(o.op, 12) + " ran " + std::to_string(unsent) + " more time(s) than we sent (count " +
                std::to_string(c) + (recent ? ", the last send was moments ago" : ", not seen by the Activated hook") + "); its start sent by the count");
            for (int k = 0; k < unsent && k < 4; ++k) HostSendOp(o.op, kKindOp, 0, now, true);
        }
#endif
        if (o.interp && (Field<uint32_t>(o.op, Interp_Flags) & Interp_bIsPlaying)) {
            HostSendBindings(o.op);
#if ME_GAME == 2
            if (m_rebinds.size() < 16) m_rebinds.push_back(Rebind{ o.op, now + 1000.0, 2 });   // v0.19.82 (ME3 v0.18.24 O1)
#endif
        }
    }
#if ME_GAME == 1
    if (net.IsClient() && o.interp && !o.toggle && EngineBridge::Get().InMission() && IsCinematic(o) && m_castWatch.size() < 16)   // v0.21.351
        m_castWatch.push_back(CastWatch{ o.op, o.gobjIndex, EngineBridge::Get().WorldEpoch(), Fnv1a32(EngineBridge::Get().FullPath(o.op, 12).c_str()), now, PortSquad::Get().PossessedPawn() });
#endif
    if (net.IsClient() && (o.interp || o.attach)) GuardPossessed(o);
}

void PortScenes::HostSendOp(UObject* op, uint8_t kind, uint8_t input, double now, bool force) {
    EngineBridge& eb = EngineBridge::Get();
    auto last = m_lastSentMs.find(op);
#if ME_GAME == 2
    // v0.19.82 (ME3 v0.18.25 e16: a start on another input right after one was dropped): one start per activation and input
    if (!force && last != m_lastSentMs.end() && now - last->second < 300.0 && m_lastSentInput[op] == input) return;
#else
    (void)force;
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
#if ME_GAME == 2
    if (Op* so = FindOp(op); so && so->factory) ++so->runsSent;   // v0.21.153
#endif
    KismetOpStartPacket p{};
    p.kind = static_cast<KismetOpKind>(kind);
    p.inputIndex = input;
    p.hostActivateCount = Field<int32_t>(op, SeqOp_ActivateCount);
    const std::string path = eb.FullPath(op, 12);
    CopyToField(p.path, path);
    p.pathHash = Fnv1a32(p.path);
    NetManager::Get().Broadcast(CH_WORLD, p, true);
    ++m_sent;
#if ME_GAME == 1
    if (kind == kKindConv) {   // v0.21.289: every player watches a mission's talk; those in our world now have it
        uint8_t present = 0;
        FVector at;
        for (uint8_t s = 1; s < kMaxPlayers; ++s)
            if (NetManager::Get().IsSlotReady(s) && PortSquad::Get().RecentPosition(s, at, 3000.0)) present |= static_cast<uint8_t>(1u << s);
        NoteLiveTalk(op, input, 0xFE, present, now);
    }
    if (kind == kKindMatinee) {   // v0.21.290: a cutscene every player watches; those in our world now have it
        uint8_t present = 0;
        FVector at;
        for (uint8_t s = 1; s < kMaxPlayers; ++s)
            if (NetManager::Get().IsSlotReady(s) && PortSquad::Get().RecentPosition(s, at, 3000.0)) present |= static_cast<uint8_t>(1u << s);
        m_liveScene = LiveScene{};
        m_liveScene.op = op; m_liveScene.atMs = now; m_liveScene.gotMask = present;
    }
#endif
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
#if ME_GAME == 1
        // v0.21.294 (me1-qa 003579, ME1 protocol 522): which squadmate the actor is (its hench_ tag), so a client binds its own copy of
        // that squadmate whatever its name or place there
        if (eb.IsA(a, "BioPawn")) b.reserved[0] = PortGame::Identify(static_cast<APawn*>(a));
#endif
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
#if ME_GAME == 1
    m_overAtHost.erase(ps.hash);   // v0.21.326: the host runs it again: it is to be seen
#endif
    m_starts.push_back(ps);
    if (m_starts.size() > 64) m_starts.erase(m_starts.begin());
}

void PortScenes::HandleOpBind(const KismetOpBindPacket& p) {
    std::vector<Bind>& list = m_binds[p.opPathHash];
    const std::string group = SafeString(p.groupName);
    for (Bind& b : list)
        if (b.group == group) { b.actorPath = SafeString(p.actorPath); b.actorClass = SafeString(p.actorClass); b.pos = FVector(p.posX, p.posY, p.posZ); b.applied = false;
                                b.hostShown = (p.flags & kOpBindHostShown) != 0; b.atMs = EngineBridge::NowMs();
#if ME_GAME == 1
                                b.squadId = p.reserved[0];
#endif
                                return; }
    if (list.size() >= 32) return;
    Bind b;
    b.group = group;
    b.actorPath = SafeString(p.actorPath);
    b.actorClass = SafeString(p.actorClass);
    b.pos = FVector(p.posX, p.posY, p.posZ);
    b.hostShown = (p.flags & kOpBindHostShown) != 0;
#if ME_GAME == 1
    b.squadId = p.reserved[0];   // v0.21.294
#endif
    b.atMs = EngineBridge::NowMs();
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
int32_t PropertyOffsetLE2(EngineBridge& eb, UClass* cls, const char* name) {
    static int32_t s_field = -1;
    static bool s_tried = false;
    UClass* propClass = eb.FindClass("Property");
    auto find = [&](UClass* c, const char* n) -> UObject* {
        for (int depth = 0; c && depth < 32; ++depth, c = eb.SuperClassOf(c)) {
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
            // v0.21.150 (me2-qa 003315, BioD_N7Spdr1_100 Combat: SpawnLocation_0 -> SeqCond_CompareBool_3 -> Switch_1 / SeqAct_SetBool_0 ->
            // RespawnFactory_0/3/5): flow-only ops in between (a switch, a condition, a variable set, a gate) are followed too
            if (depth > 0 && (eb.IsA(to, "SeqAct_Switch") || eb.IsA(to, "SequenceCondition") || eb.IsA(to, "SeqAct_SetSequenceVariable") ||
                              eb.IsA(to, "SeqAct_Gate")) && OutputsReach(eb, to, target, depth - 1)) return true;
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
        if (!o || !eb.IsA(o, locCls) || Field<UObject*>(o, SeqObj_ParentSequence) != seq || !OutputsReach(eb, o, op, 3)) continue;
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
    // v0.21.114 (me2-qa 002794: the host's 2nd and 3rd runs of 202Warzone's RespawnFactory_13 were started here, counted, and made
    // no pawn, while the host's made one each): the host already spawned, so this run must too. The factory's own spawn tests can
    // refuse here what the host's world allowed: bTestSpawnVisibility (a point our player sees) and bCheckSpawnCollision (our copy
    // of the pawn from its last run, still there). Both off for this run, put back 3 s later; the result is logged then.
    const uint32_t af = Field<uint32_t>(op, ActorFactory_Flags16C), aif = Field<uint32_t>(op, AIFactory_Flags18C);
    char state[160];
    std::snprintf(state, sizeof state, "; before: active %d, spawning %d, spawned %d, visibility test %d, collision test %d",
                  (Field<uint32_t>(op, SeqOp_Flags) & 0x1u) ? 1 : 0, (af & ActorFactory_bIsSpawning) ? 1 : 0, Field<int32_t>(op, ActorFactory_SpawnedCount),
                  (aif & AIFactory_bTestSpawnVisibility) ? 1 : 0, (af & ActorFactory_bCheckSpawnCollision) ? 1 : 0);
    Field<uint32_t>(op, ActorFactory_Flags16C) = af & ~ActorFactory_bCheckSpawnCollision;
    Field<uint32_t>(op, AIFactory_Flags18C) = aif & ~AIFactory_bTestSpawnVisibility;
    if (s_factoryWatch.size() < 16) {
        Field<uint32_t>(op, AIFactory_Flags18C) &= ~AIFactory_bAbortOnFailSpawn;   // v0.21.267, see LiftSpawnTests
        s_factoryWatch.push_back(FactoryWatch{ op, af & ActorFactory_bCheckSpawnCollision, aif & AIFactory_bTestSpawnVisibility, aif & AIFactory_bAbortOnFailSpawn, EngineBridge::NowMs() + 3000.0 });
    }
    return "; its combat data's spawn request " + std::string(ok ? "set to " : "could NOT be set to ") + std::to_string(points.size()) + " spawn point(s) of " + from +
           " (our own chain didn't run)" + state + "; its spawn tests off for 3 s";
}
// v0.21.264 (me2-qa F4275-1): the same for the other AI factories: bCheckSpawnCollision is on by default and one refused spawn ends the
// run (bAbortOnFailSpawn), while the host's had its room. Off for this run; FactoryWatchTick puts them back and logs the result
// v0.21.267 (004284: AIFactory_15 made none with both tests off): the game's check of a spawn point (exe 0xbc2220) refuses it whenever a pawn
// stands there and reads neither flag's room test. Without bAbortOnFailSpawn the game itself tries again every 0.25 s (0xbd2754)
static std::string LiftSpawnTests(EngineBridge& eb, UObject* op) {
    if (!op || !eb.IsA(op, "SFXSeqAct_AIFactory") || eb.IsA(op, "BioSeqAct_RespawnFactory")) return "";
    for (FactoryWatch& w : s_factoryWatch) {
        if (w.op != op) continue;
        w.runMs = EngineBridge::NowMs();   // v0.21.269: a new run, so its own time to decide
        if (w.gaveUp) {
            w.gaveUp = false;
            Field<uint32_t>(op, ActorFactory_Flags16C) &= ~ActorFactory_bCheckSpawnCollision;
            Field<uint32_t>(op, AIFactory_Flags18C) &= ~(AIFactory_bTestSpawnVisibility | AIFactory_bAbortOnFailSpawn);
        }
        return "; its spawn tests are still off";
    }
    if (s_factoryWatch.size() >= 16) return "";
    uint32_t& af = Field<uint32_t>(op, ActorFactory_Flags16C);
    uint32_t& aif = Field<uint32_t>(op, AIFactory_Flags18C);
    s_factoryWatch.push_back(FactoryWatch{ op, af & ActorFactory_bCheckSpawnCollision, aif & AIFactory_bTestSpawnVisibility, aif & AIFactory_bAbortOnFailSpawn, EngineBridge::NowMs() + 3000.0 });
    const std::string was = "; its spawn tests off for 3 s (collision " + std::to_string((af & ActorFactory_bCheckSpawnCollision) ? 1 : 0) + ", visibility " +
                            std::to_string((aif & AIFactory_bTestSpawnVisibility) ? 1 : 0) + ")";
    af &= ~ActorFactory_bCheckSpawnCollision;
    aif &= ~(AIFactory_bTestSpawnVisibility | AIFactory_bAbortOnFailSpawn);
    return was;
}
// v0.21.114: 3 s after a host-started respawn factory run, its result here, and its own spawn tests back as they were
static void FactoryWatchTick(EngineBridge& eb, double now) {
    for (size_t i = 0; i < s_factoryWatch.size();) {
        FactoryWatch& w = s_factoryWatch[i];
        const double ran = now - (w.untilMs - 3000.0);
        const bool live = w.op && eb.IsLiveObject(w.op);
        const bool active = live && (Field<uint32_t>(w.op, SeqOp_Flags) & 0x1u);
        if (active && !w.blockLogged && ran > 300.0 && Field<int32_t>(w.op, ActorFactory_SpawnedCount) == 0) {   // v0.21.267: who stands there
            w.blockLogged = true;
            std::string who;
            auto& pts = Field<TArray<AActor*>>(w.op, ActorFactory_SpawnPoints);
            for (int k = 0; pts.Data && k < pts.Count && k < 8; ++k) {
                if (!pts.Data[k] || !eb.IsLiveObject(reinterpret_cast<UObject*>(pts.Data[k]))) continue;
                const FVector a = eb.Location(pts.Data[k]);
                for (APawn* p : eb.CollectPawns()) {
                    const FVector b = eb.Location(p);
                    const double d = std::sqrt((a.X - b.X) * (a.X - b.X) + (a.Y - b.Y) * (a.Y - b.Y) + (a.Z - b.Z) * (a.Z - b.Z));
                    if (d < 250.0 && who.size() < 300) who += " " + eb.NameWithNumber(p) + " " + std::to_string(static_cast<int>(d)) + " units from point " + std::to_string(k) + (eb.IsDead(p) ? " (dead)" : "") + ";";
                }
            }
            Log("PortScenes: the host's run of " + eb.FullPath(w.op, 12) + " has made nothing here yet, the game tries again; near its " + std::to_string(pts.Count) + " spawn point(s):" + (who.empty() ? " no pawn" : who));
        }
        // v0.21.269 (me2-qa 004314, F4314-1, the ship's AIFactory_7: the host's second run was refused and given up; ours was tried again
        // until the first mech had walked off, and made one the host never had): after 1.5 s with nothing made, a run whose pawn the host
        // hasn't got either ends at the game's next try, as the host's did. Not known (nothing made here yet): tried on as before
        if (active && !w.gaveUp && now - std::max(w.runMs, w.untilMs - 3000.0) > 1500.0 && Field<int32_t>(w.op, ActorFactory_SpawnedCount) == 0 &&
            PortCombat::Get().HostMissesFrom(w.op) == 0) {
            w.gaveUp = true;
            Field<uint32_t>(w.op, ActorFactory_Flags16C) |= w.collision;
            Field<uint32_t>(w.op, AIFactory_Flags18C) |= w.visibility | w.abort;
            Log("PortScenes: the host's run of " + eb.FullPath(w.op, 12) + " made nothing on the host either: given up here too");
        }
        if (now < w.untilMs || (active && ran < 10000.0)) { ++i; continue; }
        if (live) {
            Field<uint32_t>(w.op, ActorFactory_Flags16C) |= w.collision;
            Field<uint32_t>(w.op, AIFactory_Flags18C) |= w.visibility | w.abort;
            Log("PortScenes: the host's run of " + eb.FullPath(w.op, 12) + " here: spawned " + std::to_string(Field<int32_t>(w.op, ActorFactory_SpawnedCount)) +
                ", active " + ((Field<uint32_t>(w.op, SeqOp_Flags) & 0x1u) ? "1" : "0") + ", spawning " + ((Field<uint32_t>(w.op, ActorFactory_Flags16C) & ActorFactory_bIsSpawning) ? "1" : "0") +
                "; its spawn tests back on");
        }
        s_factoryWatch.erase(s_factoryWatch.begin() + i);
    }
}
#endif

#if ME_GAME == 1
static std::string FillTalkOwner(UObject* op);   // v0.21.394
static std::string PlaceTalkStage(UObject* op);  // v0.21.398
static std::string LeaveTalkStations(UObject* op);   // v0.21.419
#endif
#if ME_GAME == 2
// v0.21.291 (PLAN_joker_spectate step 3): the Collector attack plays in a hub, and a client that watches keeps its levels' Kismet off. The host's
// cutscenes and show/hide switches there run here one by one, by the host's word, with their outputs off. None of the mission rules above and below
// (waiting for our own chain, starting through the sub-sequence) apply: no chain of ours runs there.
bool PortScenes::StartWatched(PendingStart& ps, double now) {
    EngineBridge& eb = EngineBridge::Get();
    const double age = now - ps.arrivedMs;
    if (!JokerWatchLE2::Active()) return false;   // not watching: nothing of the attack is here
    if (!JokerWatchLE2::Watching() || !JokerWatchLE2::LevelInWorld(ps.path)) {   // v0.21.292 (E145-1)
        if (age < 60000.0) return true;
        Log("PortScenes: the host's " + ps.path + " isn't played here: after 60 s " + (JokerWatchLE2::Watching() ? "its level isn't shown" : "we still don't watch"));
        return false;
    }
    if (!JokerWatchLE2::Holds(ps.path) || !ps.op) {
        if (JokerWatchLE2::Holds(ps.path))
            for (auto& o : m_ops)
                if (Alive(o) && Fnv1a32(eb.FullPath(o.op, 12).c_str()) == ps.hash) { ps.op = o.op; break; }
        if (!ps.op) {
            if (age < 60000.0) return true;
            Log("PortScenes: the host's " + ps.path + " isn't played here: not found in 60 s, " + (JokerWatchLE2::Holds(ps.path) ? "its level is here" : "its level isn't"));
            return false;
        }
    }
    Op* o = FindOp(ps.op);
    if (!o || !Alive(*o)) return false;
    const bool interp = eb.IsA(ps.op, "SeqAct_Interp");
    if (!interp && !o->modify && !o->movie && !eb.IsA(ps.op, "SeqAct_ToggleHidden")) { Log("PortScenes: the host's " + ps.path + " isn't run here: we only watch its level"); return false; }
    if (o->movie && age > 3000.0) {   // v0.21.296
        Log("PortScenes: the host's film " + ps.path + " isn't shown here: " + std::to_string(static_cast<int>(age)) + " ms late");
        return false;
    }
    if (interp) {   // v0.21.292: one that waited for us until it was over on the host
        UObject* data = InterpDataOf(ps.op);
        const float len = data && eb.IsLiveObject(data) ? Field<float>(data, InterpData_InterpLength) : 0.0f;
        const auto hp = m_hostPace.find(ps.hash);   // v0.21.304: one the host's level holds isn't over; its going on is a word of its own
        if (hp != m_hostPace.end() && hp->second.rate <= 0.0f && now - hp->second.atMs < 1500.0) {
            Log("PortScenes: the host's " + ps.path + " is held there: ours starts when it goes on");
            return false;
        }
        if (len > 0.0f && age > len * 1000.0 - 3000.0) {   // v0.21.294: or nearly over (E156-2)
            Log("PortScenes: the host's scene " + ps.path + " (input " + std::to_string(ps.input) + ") was over before we could watch it: " + std::to_string(static_cast<int>(age)) + " ms ago, it lasts " +
                std::to_string(static_cast<int>(len * 1000.0f)) + " ms");
            return false;
        }
    }
    if (interp && !JokerWatchLE2::MatesShown()) return true;   // v0.21.293: its squadmates stand in their own levels
    auto bit = m_binds.find(ps.hash);
    if (interp && bit == m_binds.end() && age < 500.0) return true;   // its actors come right behind it
    const int input = ps.input == kOpInputUnknown ? (interp || o->modify || o->movie ? 0 : std::max(0, InputByName(ps.op, "Toggle"))) : ps.input;
    auto& ins = Field<TArray<uint8_t>>(ps.op, SeqOp_InputLinks);
    if (!ins.Data || input >= ins.Count) return false;
    if (interp && input == 0 && (Field<uint32_t>(ps.op, Interp_Flags) & (Interp_bIsPlaying | Interp_bPaused)) == (Interp_bIsPlaying | Interp_bPaused)) {   // v0.21.304
        if (bit != m_binds.end()) ApplyBindings(ps.op, bit->second);
        Field<uint32_t>(ps.op, Interp_Flags) &= ~Interp_bPaused;
        for (Watched& w : m_watched) if (w.op == ps.op) { w.arrivedMs = ps.arrivedMs; w.held = false; w.placed = false; }
        ++m_started;
        Log("PortScenes: we watch: the host's scene " + ps.path + " goes on here from " + std::to_string(Field<float>(ps.op, Interp_Position)) + " s, " + std::to_string(static_cast<int>(age)) + " ms after its word");
        return false;
    }
    if (interp && input == 0 && (Field<uint32_t>(ps.op, Interp_Flags) & Interp_bIsPlaying)) { Log("PortScenes: the host's " + ps.path + " plays here already"); return false; }
    // v0.21.295 (E156-1, 000158): our copy of the scene before runs up to 0.2 s behind the host's; ending, it takes its actors back out of this one
    if (interp && input == 0) {
        if (ps.otherTalkMs <= 0) ps.otherTalkMs = now;   // here: when it could have started
        if (JokerWatchLE2::ActorsBusy(ps.op, now - ps.otherTalkMs)) return true;
    }
    JokerWatchLE2::OutputsOff(ps.op);
    const int bound = interp && bit != m_binds.end() ? ApplyBindings(ps.op, bit->second) : 0;
    Parms::ForceActivateInput f{ input };
    const bool called = eb.Call(ps.op, "ForceActivateInput", "SequenceOp", &f);
    if (called) { o->hostStartMs = now; DriveIfOrphaned(ps.op, ps.path, now); }
    if (called && interp && input == 0) {   // v0.21.298
        m_watched.erase(std::remove_if(m_watched.begin(), m_watched.end(), [&](const Watched& w) { return w.op == ps.op; }), m_watched.end());
        Watched w;
        w.op = ps.op; w.hash = ps.hash; w.path = ps.path; w.arrivedMs = ps.arrivedMs; w.startMs = now;
        m_watched.push_back(w);
        if (ps.path.find("Crt03_PratAttack") != std::string::npos) JokerWatchLE2::EffectsAt(now + 15000.0);   // v0.21.299
    }
    ++m_started;
    Log("PortScenes: we watch: the host's " + std::string(interp ? "scene " : o->modify ? "change of its actors " : o->movie ? "film " : "switch ") + ps.path + " (input " + std::to_string(input) + ") " + (called ? "started here" : "FAILED to start here") + " " +
        std::to_string(static_cast<int>(age)) + " ms after its word, its outputs off" + (interp ? "; " + std::to_string(bound) + " groups bound to the host's actors" : std::string()));
    return false;
}

// Host: a run of one of the attack's scenes or show/hide switches goes to the clients, as in a mission.
// v0.21.298 (E156-2): a watched scene that started late goes to where the host's is (a jump: no events on the way); one the host has left before its
// end (skipped) ends here too
void PortScenes::WatchedTick(double now) {
    JokerWatchLE2::EffectsTick(now);   // v0.21.299
    if (m_watched.empty()) return;
    if (!JokerWatchLE2::Watching()) { m_watched.clear(); return; }
    EngineBridge& eb = EngineBridge::Get();
    for (size_t i = 0; i < m_watched.size();) {
        Watched& w = m_watched[i];
        Op* o = FindOp(w.op);
        const bool live = o && Alive(*o), playing = live && (Field<uint32_t>(w.op, Interp_Flags) & Interp_bIsPlaying);
        if (!live || (!playing && now - w.startMs > 3000.0)) { m_watched.erase(m_watched.begin() + static_cast<std::ptrdiff_t>(i)); continue; }
        ++i;
        if (!playing) continue;
        UObject* data = InterpDataOf(w.op);
        const float len = data && eb.IsLiveObject(data) ? Field<float>(data, InterpData_InterpLength) : 0.0f;
        const float pos = Field<float>(w.op, Interp_Position), rate = Field<float>(w.op, Interp_PlayRate);
        if (!(len > 0.0f) || !(rate > 0.01f && rate < 10.0f)) continue;
        // v0.21.303 (E196-2, 000196): the level of a ladder scene goes right after it; ours, 0.2 s behind, never came to its end, and its light
        // stayed on Joker. It ends a little early here
        if (!w.ended && pos > len - 0.45f && w.path.find("JokerLadder") != std::string::npos) {
            w.ended = true;
            Parms::InterpSetPosition sp{ len - 0.01f, 1u };
            const bool ok = eb.Call(w.op, "SetPosition", "SeqAct_Interp", &sp);
            Log("PortScenes: we watch: " + w.path + " ends here at " + std::to_string(pos) + " of " + std::to_string(len) + " s, before its level goes: " + (ok ? "OK" : "FAILED"));
            continue;
        }
        const auto h = m_hostPace.find(w.hash);
        const bool heard = h != m_hostPace.end() && h->second.atMs > w.arrivedMs;
        char b[200];
        if (heard && h->second.rate <= 0.0f && now - h->second.atMs < 1500.0) {   // v0.21.304: held on the host
            uint32_t& fl = Field<uint32_t>(w.op, Interp_Flags);
            if (!(fl & Interp_bPaused)) {
                Parms::InterpSetPosition sp{ h->second.pos, 1u };
                const bool ok = eb.Call(w.op, "SetPosition", "SeqAct_Interp", &sp);
                fl |= Interp_bPaused;
                snprintf(b, sizeof b, " is held on the host at %.2f s: ours too, from %.2f s: %s", h->second.pos, pos, ok ? "OK" : "FAILED");
                Log("PortScenes: we watch: " + w.path + b);
            }
            w.held = w.placed = true;
            continue;
        }
        if (!w.placed) {
            if (!heard && now - w.arrivedMs < 1000.0) continue;   // v0.21.304 (E200-1): the host's word of where it is comes every 0.5 s
            w.placed = true;
            const float want = heard && now - h->second.atMs < 1500.0 ? h->second.pos + static_cast<float>((now - h->second.atMs) / 1000.0) * h->second.rate
                                                                       : static_cast<float>((now - w.arrivedMs) / 1000.0) * rate;
            if (want < pos + 0.5f || want > len - 1.0f) continue;
            Parms::InterpSetPosition sp{ want, 1u };
            const bool ok = eb.Call(w.op, "SetPosition", "SeqAct_Interp", &sp);
            snprintf(b, sizeof b, " from %.2f s to the host's %.2f of %.1f s: %s, now at %.2f s", pos, want, len, ok ? "OK" : "FAILED", Field<float>(w.op, Interp_Position));
            Log("PortScenes: we watch: a late scene goes forward: " + w.path + b);
            continue;
        }
        FVector at;
        // v0.21.300: 0.8 s without a word of it (one comes every 0.5 s) once the host is in no scene, 3 s otherwise; not when the host's is at its end by now
        const double silent = heard ? now - h->second.atMs : 0.0;
        if (!heard || silent < (PortSquad::Get().HostInCinematic() ? 3000.0 : 800.0) || h->second.pos + static_cast<float>(silent / 1000.0) * h->second.rate > len - 0.3f ||
            pos > len - 0.3f || !PortSquad::Get().RecentPosition(0, at, 500.0)) continue;
        const int stop = InputByName(w.op, "Stop");
        if (stop < 0) continue;
        Parms::ForceActivateInput in{ stop };
        const bool ok = eb.Call(w.op, "ForceActivateInput", "SequenceOp", &in);
        snprintf(b, sizeof b, " at %.1f of %.1f s: the host's was last heard at %.1f s, %.1f s ago: ", pos, len, h->second.pos, (now - h->second.atMs) / 1000.0);
        Log("PortScenes: we watch: the host has left " + w.path + b + (ok ? "ours is stopped" : "the stop FAILED"));
        m_watched.erase(m_watched.begin() + static_cast<std::ptrdiff_t>(--i));
    }
}
// v0.21.304 (E199-1, 000199): CR3_200 starts ScionAttack1 and Scout_Leaves as it loads, holds them at once (input Pause) and lets them go on when Joker
// comes. Neither word reached a client, whose copy ran straight through under the film. While one is held the clients hear so (a pace of 0), and its
// going on is a start for them
void PortScenes::HostHeldTick(Op& o, double now) {
    const uint32_t f = Field<uint32_t>(o.op, Interp_Flags);
    const bool held = (f & Interp_bIsPlaying) && (f & Interp_bPaused);
    auto it = m_hostHeld.find(o.op);
    if (!held && it == m_hostHeld.end()) return;
    if (held && it != m_hostHeld.end() && now - it->second < 500.0) return;
    const std::string where = EngineBridge::Get().FullPath(o.op, 12);
    const float pos = Field<float>(o.op, Interp_Position), rate = Field<float>(o.op, Interp_PlayRate);
    char path[kMaxKismetPath] = {};
    CopyToField(path, where);
    KismetOpSeekPacket p{};
    p.opPathHash = Fnv1a32(path);
    p.position = std::isfinite(pos) && pos > 0.0f ? pos : 0.0f;
    if (held) {
        if (it == m_hostHeld.end()) Log("PortScenes: the attack's scene " + where + " is held by our level at " + std::to_string(pos) + " s");
        m_hostHeld[o.op] = now;
        p.playRate = 0.0f;
        NetManager::Get().Broadcast(CH_WORLD, p, true);
        return;
    }
    m_hostHeld.erase(it);
    if (!(f & Interp_bIsPlaying)) return;   // stopped: its own word goes out
    Log("PortScenes: the attack's scene " + where + " goes on from " + std::to_string(pos) + " s");
    p.playRate = rate > 0.01f && rate < 10.0f ? rate : 1.0f;
    NetManager::Get().Broadcast(CH_WORLD, p, true);   // before its start (no longer held) and after it (where it is)
    HostSendOp(o.op, kKindMatinee, 0, now, true);
    HostSendBindings(o.op);
    if (IsCinematic(o)) NetManager::Get().Broadcast(CH_WORLD, p, true);   // v0.21.305 (E204-1): only one ScenePaceTick goes on telling about
}
void PortScenes::HostWatchedOp(Op& o, uint8_t input, double now) {
    EngineBridge& eb = EngineBridge::Get();
    if (o.conv || o.factory || o.prefab || NetManager::Get().ConnectedClientCount() == 0) return;
    const bool interp = o.interp && !o.toggle;
    if (!interp && !o.modify && !o.movie && !eb.IsA(o.op, "SeqAct_ToggleHidden")) return;
    const std::string where = eb.FullPath(o.op, 12);
    if (!JokerWatchLE2::InAttackLevel(where)) return;
    if (PortGame::GameOver()) {   // v0.21.304 (E200-2): the switches too. v0.21.303 (E189-2, 000189: Joker_CaughtPrat again three times behind the host's mission-failed screen)
        static int s_overLogs = 0;
        if (s_overLogs++ < 20) Log(std::string("PortScenes: the attack's ") + (interp ? "scene " : "switch ") + where + " runs behind our mission-failed screen: not sent");
        return;
    }
    if (interp && where.find("Crt03_PratAttack") != std::string::npos) JokerWatchLE2::EffectsAt(now + 15000.0);   // v0.21.299
    if (interp && eb.WorldInfo()) {   // v0.21.298
        const uint32_t skip = Field<uint32_t>(eb.WorldInfo(), BioWorldInfo_SkipFlags);
        static int s_skipLogs = 0;
        if (s_skipLogs++ < 60) Log("PortScenes: the attack's scene " + where + " starts: the level " + ((skip & 0x20u) ? "forbids" : "allows") + " skipping" + ((skip & 0x10u) ? ", a skip is under way" : ""));
    }
    auto sent = m_lastSentMs.find(o.op);
    if (input != kOpInputUnknown || sent == m_lastSentMs.end() || now - sent->second >= 1500.0) HostSendOp(o.op, interp ? kKindMatinee : kKindOp, input, now);
    if (interp && input == kOpInputUnknown && (Field<uint32_t>(o.op, Interp_Flags) & Interp_bIsPlaying)) HostSendBindings(o.op);
}
#endif

void PortScenes::ClientApplyOpStarts(double now) {
    if (m_starts.empty()) { m_hubHoldMs = 0; return; }
    EngineBridge& eb = EngineBridge::Get();
    const bool hubWorld = !eb.InMission();
#if ME_GAME == 2
    // v0.21.183 (me2-qa 003480, BioP_PtyMtL: the host's Hock.SeqAct_ToggleHidden_0, Toggle_0/_1 and ForceField.SeqAct_ToggleHidden_1
    // were kept here for good, 'still due', 'host ran it 1 times, here 0'): the party map stores its squad, so InMission is false
    // while the tick keeps the world a mission (v0.21.144), and every non-talk start waited as a hub's. Such a world's ops start as
    // a mission's; its talks keep the hub path (the arrival talk's watch, v0.21.176, 003450)
    const bool keptMission = hubWorld && m_missionWorld && eb.InGame();
#else
    const bool keptMission = false;
#endif
    std::vector<PendingStart> keep;
    for (PendingStart& ps : m_starts) {
#if ME_GAME == 2
        if (JokerWatchLE2::Holds(ps.path) || (ps.kind != kKindConv && JokerWatchLE2::InAttackLevel(ps.path))) {   // v0.21.291: only the scenes themselves, and only while we watch
            if (StartWatched(ps, now)) keep.push_back(ps);
            continue;
        }
#endif
        const bool hub = hubWorld && (ps.kind == kKindConv || !keptMission);
        const char* kind = ps.kind == kKindConv ? "conversation op" : ps.kind == kKindOp ? "op" : "cutscene";
#if ME_GAME == 1
        // v0.21.289 (ME1, DECISIONS bc8cb9c4; the 19 Dec session's talk 916 in the Normandy's cargo bay: the host sent it to Alex, whose
        // game didn't have BIOA_NOR10_11_DS1 (another deck), so it waited for that level for 3 minutes and never played): a talk the host
        // sent us that is still running there has its level loaded and shown here; one the host has ended by now isn't started late
        const bool hostTalks = PortTalk::Get().HostTalkActive();
        if (ps.kind == kKindConv && now - ps.arrivedMs > 5000.0 && !hostTalks) {
            Log("PortScenes: the host's conversation op " + ps.path + ": the host's talk ended before it could start here (" +
                std::to_string(static_cast<int>((now - ps.arrivedMs) / 1000.0)) + " s after it came); not started");
            continue;
        }
        if (ps.kind == kKindConv && hostTalks && now - ps.arrivedMs < 60000.0 && now - ps.levelAskMs > 1000.0) {
            const size_t dot = ps.path.find('.');
            const std::string pkg = dot == std::string::npos ? std::string() : ps.path.substr(0, dot);
            const int st = pkg.empty() ? -1 : eb.StreamingLevelState(pkg);
            if (st == 0 || st == 1) {
                ps.levelAskMs = now;
                PortSquad::Get().ShowLevel(pkg, "the host's talk " + ps.path + " runs there and is due here", now);
            }
        }
        // E330-1: with it the room around it (walls, lights); the talk waits for them up to 4 s
        if (ps.kind == kKindConv && hub && hostTalks && now - ps.arrivedMs < 60000.0) {
            const size_t dot = ps.path.find('.');
            std::string missing;
            const bool ask = now - ps.roomAskMs > 1000.0;
            for (const std::string& m : dot == std::string::npos ? std::vector<std::string>() : PortSquad::TalkRoomLevels(ps.path.substr(0, dot))) {
                if (eb.StreamingLevelState(m) == 2) continue;
                missing += (missing.empty() ? "" : ", ") + m;
                if (ask) PortSquad::Get().ShowLevel(m, "the room of the host's talk " + ps.path + ", due here", now);
            }
            if (ask) ps.roomAskMs = now;
            if (!missing.empty() && now - ps.arrivedMs < 4000.0) { ps.roomWaited = true; keep.push_back(ps); continue; }
            if (ps.roomWaited) {
                ps.roomWaited = false;
                Log("PortScenes: the host's talk " + ps.path + ": its room " + (missing.empty() ? "is all here" : "is still missing " + missing) + ", " +
                    std::to_string(static_cast<int>(now - ps.arrivedMs)) + " ms after the talk came");
            }
        }
#endif
#if ME_GAME == 2
        // v0.21.307 (E203-1): its level comes by the host's story states only, which a client in a hub doesn't take over
        const bool debrief = hub && ps.kind == kKindConv && _strnicmp(ps.path.c_str(), "BioD_Nor_122DebriefCR3.", 23) == 0;
        if (debrief && PortTalk::Get().HostTalkActive() && now - ps.levelAskMs > 1000.0) {
            ps.levelAskMs = now;
            const std::string pkg = ps.path.substr(0, ps.path.find('.'));
            if (const int st = eb.StreamingLevelState(pkg); st == 0 || st == 1) {
                PortSquad::Get().ShowLevel(pkg, "the host's debriefing runs there", now);
                m_debriefPkg = pkg; m_debriefSeenMs = now; m_debriefEpoch = eb.WorldEpoch();
            }
        }
        if (debrief && !PortTalk::Get().HostTalkActive() && now - ps.arrivedMs > 5000.0) { Log("PortScenes: the host's debriefing ended before it could start here"); continue; }
#endif
#if ME_GAME == 2
        if (hub && ps.kind == kKindConv && !debrief && FarTalkWaitsLE2(ps, now)) { keep.push_back(ps); continue; }   // v0.21.338 (E357-1)
#endif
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
#if ME_GAME == 2
            // v0.21.213 (me2-qa 003887, Exp1Lvl3: we left the weapons screen 15 s before the host, so our landing films ran first; both were
            // started again for the host's, and our scene ended 6 s after his): a film of ours that ran by itself in the last 3 min, or a
            // cutscene of ours that plays right now, is the host's run
            if (Op* o = FindOp(ps.op); o && !ps.ranJustBefore && NetManager::Get().IsClient() && (ps.input == 0 || ps.input == kOpInputUnknown)) {
                const bool byUs = o->hostStartMs > 0 && o->lastRunMs >= o->hostStartMs && o->lastRunMs - o->hostStartMs < 3000.0;
                const bool film = o->movie && o->lastRunMs > 0 && !byUs && ps.arrivedMs - o->lastRunMs < 180000.0;
                const bool scene = o->interp && !o->toggle && !byUs && ps.kind == kKindMatinee && (Field<uint32_t>(o->op, Interp_Flags) & Interp_bIsPlaying) && IsCinematic(*o);
                if (film || scene) {
                    ps.ranJustBefore = true;
                    Log(std::string("PortScenes: the host's ") + kind + " " + ps.path + (film ? ": ours ran by itself " + std::to_string(static_cast<int>((ps.arrivedMs - o->lastRunMs) / 1000.0)) +
                        " s before it" : std::string(": ours plays already")) + ": not started again");
                }
            }
            // v0.21.214 (me2-qa 003896: our shuttle scene ran 1 to 10 s ahead of the host's and got the host's camera): remember its sequence
            if (Op* o = FindOp(ps.op); o && ps.ranJustBefore && NetManager::Get().IsClient() && o->lastRunMs > 0 &&
                (o->movie || (o->interp && !o->toggle && IsCinematic(*o)))) {
                const bool byUs = o->hostStartMs > 0 && o->lastRunMs >= o->hostStartMs && o->lastRunMs - o->hostStartMs < 3000.0;
                const double lead = ps.arrivedMs - o->lastRunMs;
                UObject* seq = Field<UObject*>(o->op, SeqObj_ParentSequence);
                if (!byUs && lead > 500.0 && seq) {
                    if (seq != m_leadSequence || m_leadEpoch != eb.WorldEpoch())
                        Log("PortScenes: our own " + ps.path + " began " + std::to_string(static_cast<int>(lead)) + " ms before the host's: our own camera while our cutscenes of that sequence play");
                    m_leadSequence = seq;
                    m_leadEpoch = eb.WorldEpoch();
                    m_leadMs = now;
                }
            }
            // v0.21.231 (me2-qa 004002, PtyMtL's RoadB: the host's start came 28 ms before our own run, in a level just streamed in; our scan
            // first saw AIFactory_1 and _2 after that run, so it counted as the baseline and both ran twice): a spawner first seen after the
            // host's start came, that had already run by then, ran for it; each such run stands for one of the host's
            if (Op* o = FindOp(ps.op); o && o->factory && !ps.ranJustBefore && o->unseenRuns > 0 && o->seenMs >= ps.arrivedMs) {
                --o->unseenRuns;
                ps.ranJustBefore = true;
            }
            // v0.21.156 (me2-qa 003332, N7Spdr2: the host's 3rd run of cargo_fight RespawnFactory_1 arrived 1.7 s after we had started its
            // 2nd here and was dropped with no line, so every later spawn there was one ordinal behind): a spawner held here never runs
            // by itself; its last run was a host run we started, not ours, so a host start soon after it is a new run
            // v0.21.158 (me2-qa 003338, N7Spdr2: cargo_fight RespawnFactory_1 isn't held there, its starts wait for our own trigger, so
            // everHeld stayed off and the host's 3rd run, 1.9 s after our start of its 2nd, was 'taken as ours ... ran just before'): the
            // last run here also counts as the host's when it came within 3 s after one of our starts of a host run
            if (Op* o = FindOp(ps.op); o && o->factory && ps.ranJustBefore &&
                ((o->everHeld && o->lastRunMs >= o->firstHeldMs) || (o->hostStartMs > 0 && o->lastRunMs >= o->hostStartMs && o->lastRunMs - o->hostStartMs < 3000.0))) {
                ps.ranJustBefore = false;
                if (m_holdLogs < kMaxHoldLogs) { ++m_holdLogs; Log("PortScenes: the host's next run of spawner " + ps.path + " came " +
                    std::to_string(static_cast<int>(ps.arrivedMs - o->lastRunMs)) + " ms after its last run here (the host's, started by us): kept"); }
            }
#endif
        }
        if (eb.IsPendingKill(ps.op)) { Log(std::string("PortScenes: the host's ") + kind + " " + ps.path + " was unloaded here"); continue; }
#if ME_GAME == 1
        bool liftDrop = false;   // v0.21.381
        if (LiftKeeps(ps, now, liftDrop)) { keep.push_back(ps); continue; }
        if (liftDrop) continue;
        if (m_lateOp && ps.op == m_lateOp) {   // v0.21.345 (cooptest latescene)
            if (now - ps.arrivedMs < m_lateMs) { keep.push_back(ps); continue; }
            LateSceneEnd("its time is up: the host's start is applied now; our lent squadmate is driven for 5 s more");
            m_lateDriveMs = now + 5000.0;   // v0.21.346
        }
#endif
#if ME_GAME == 2
        // v0.21.268 (me2-qa F4291-1, 004291: Fourth_Wave RespawnFactory_1, two host runs 0.13 s apart, the 2nd dropped here): a held spawner's
        // count rises only by the host's runs we start, so it says nothing about our own chain
        const Op* hs = FindOp(ps.op);
        const bool onlyHostRuns = m_holdOn && hs && hs->factory && hs->everHeld && ps.arrivedMs >= hs->firstHeldMs;
#else
        const bool onlyHostRuns = false;
#endif
        if ((!onlyHostRuns && Field<int32_t>(ps.op, SeqOp_ActivateCount) > ps.countAtArrival) || ps.ranJustBefore) {   // ours ran it
#if ME_GAME == 2
            if (Op* to = FindOp(ps.op); to && to->toggle) to->leadTaken = Field<int32_t>(ps.op, SeqOp_ActivateCount);   // v0.21.217
            if (Op* fo = FindOp(ps.op); fo && fo->factory && m_holdLogs < kMaxHoldLogs) {   // v0.21.156: never silent for a spawner
                ++m_holdLogs;
                Log("PortScenes: the host's run of spawner " + ps.path + " taken as ours here (count " + std::to_string(Field<int32_t>(ps.op, SeqOp_ActivateCount)) +
                    ", " + std::to_string(ps.countAtArrival) + " at its arrival" + (ps.ranJustBefore ? ", ran just before" : "") + "): not started");
            }
#endif
            continue;
        }
#if ME_GAME == 1
        if (m_lateTalkMs > 0 && ps.kind == kKindConv && now - ps.arrivedMs < m_lateTalkMs) { keep.push_back(ps); continue; }   // v0.21.412 (probe)
        // v0.21.405: the opening's talk comes from the end of our own film. The host's may come first: it waits for our film and 4 s more for our own
        // chain (dropped above once that ran it), 60 s at most
        if (hub && ps.kind == kKindConv && OpeningLE1::Plays()) {
            if (OurCinematicJustNow()) {
                if (ps.filmMs <= 0) Log("PortScenes: the host's conversation op " + ps.path + " waits: the opening's film still plays here");
                ps.filmMs = now;
            }
            if (now - ps.arrivedMs < 60000.0 && now - std::max(ps.filmMs, ps.arrivedMs) < 4000.0) { keep.push_back(ps); continue; }
        }
#endif
        Op* heldOp = FindOp(ps.op);   // v0.21.99 (ME2): a held spawner can't run here by itself: start the host's run at once
        const bool heldSpawner = heldOp && heldOp->held;
        if (!heldSpawner && now - ps.arrivedMs < (hub ? kHubStartDelayMs : kOpStartDelayMs)) { keep.push_back(ps); continue; }
#if ME_GAME == 2
        // v0.21.217 (me2-qa 003923, Exp1Lvl3's landing: our scene ran ~10 s ahead; its SeqAct_ToggleHidden_1 had run here, was started again
        // for the host's run and led to MovieBink_1, so that film played twice): a toggle in the sequence whose scene or film of ours leads
        // the host's, run here by itself in the last 3 min, is the host's run. Each run of ours stands for one of the host's (leadTaken)
        if (heldOp && heldOp->toggle && !heldOp->factory && NetManager::Get().IsClient() && m_leadSequence && m_leadEpoch == eb.WorldEpoch() &&
            now - m_leadMs < 300000.0 && Field<UObject*>(ps.op, SeqObj_ParentSequence) == m_leadSequence) {
            const int32_t runs = Field<int32_t>(ps.op, SeqOp_ActivateCount);
            const bool byUs = heldOp->hostStartMs > 0 && heldOp->lastRunMs >= heldOp->hostStartMs && heldOp->lastRunMs - heldOp->hostStartMs < 3000.0;
            if (!byUs && runs > heldOp->leadTaken && heldOp->lastRunMs > 0 && ps.arrivedMs - heldOp->lastRunMs < 180000.0) {
                heldOp->leadTaken = runs;
                Log(std::string("PortScenes: the host's ") + kind + " " + ps.path + ": ours ran by itself " +
                    std::to_string(static_cast<int>((ps.arrivedMs - heldOp->lastRunMs) / 1000.0)) + " s before it in our own scene that runs ahead: not started again");
                continue;
            }
        }
#endif
#if ME_GAME == 2
        // v0.21.195 (me2-qa 003676, Exp1Lvl1 400Office: the host ran Fourth_Wave.RespawnFactory_3 twice 0.16 s apart and made two pawns;
        // we started both runs 15 ms apart and made one, so the host's BioPawn_15 was never seen here; RespawnFactory_1 too): a run sets
        // SpawnedCount to 0 and starts the spawn over (SFXSeqAct_AIFactory.Activated, SFXGame.txt), so a second start before the first
        // one's pawn is out replaces it. The next host run waits until the last one we started is over (kSpawnRunCapMs at most)
        const bool retrying = heldOp && heldOp->factory && (Field<uint32_t>(ps.op, SeqOp_Flags) & 0x1u) && Field<int32_t>(ps.op, ActorFactory_SpawnedCount) == 0;
        if (heldOp && heldOp->factory && heldOp->hostStartMs > 0 && now - heldOp->hostStartMs < (retrying ? 10000.0 : kSpawnRunCapMs) &&
            (now - heldOp->hostStartMs < kSpawnRunGapMs || (Field<uint32_t>(ps.op, SeqOp_Flags) & 0x1u) ||
             (Field<uint32_t>(ps.op, ActorFactory_Flags16C) & ActorFactory_bIsSpawning))) {
            if (!ps.spawnWaitLogged) {
                ps.spawnWaitLogged = true;
                if (m_holdLogs < kMaxHoldLogs) { ++m_holdLogs; Log("PortScenes: the host's next run of spawner " + ps.path + " waits: the last one we started is still spawning"); }
            }
            keep.push_back(ps);
            continue;
        }
#endif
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
        // ME1 v0.21.300 (me1-qa 003609, Eden Prime's river ambush: our copy of its cutscene ran 2.3 s behind the host's, so we started the
        // host's SeqAct_ToggleHidden_1 at 1.5 s and our cutscene ran it again as it ended: the ambush's sequence ran twice here): ME1 too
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
#if ME_GAME == 2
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
#if ME_GAME == 2
        if (debrief && DebriefWaitsLE2(ps.op, now - ps.arrivedMs, now)) { keep.push_back(ps); continue; }   // v0.21.308
#endif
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
#if ME_GAME == 1
                const double ttl = (ps.kind == kKindConv && PortTalk::Get().HostTalkActive()) ? 60000.0 : kOpStartTtlMs;   // v0.21.289
#else
                const double ttl = kOpStartTtlMs;
#endif
                if (now - ps.arrivedMs < ttl) { keep.push_back(ps); continue; }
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
            const bool runs = PortGame::ReadConversation(c) && c.active && !c.ended;
            // v0.21.395 (me1-qa RUNT2 000102; ME2 v0.21.330): the host's next talk came while its last one still ran here: it waits for ours to end
            UObject* conv = Field<UObject*>(ps.op, Sdk::StartConversation_Conv);
            const int32_t res = conv && eb.IsLiveObject(conv) && eb.IsA(conv, "BioConversation") ? Field<int32_t>(conv, Sdk::Conversation_ResRefID) : 0;
            const double age = now - ps.arrivedMs;
            if (runs && res && res != c.resRef && age < 20000.0 && (age < 5000.0 || PortTalk::Get().HostTalkIs(res))) {
                if (ps.otherTalkMs <= 0)
                    Log("PortScenes: the host's conversation op " + ps.path + " (resref " + std::to_string(res) + ") waits: our copy of talk " + std::to_string(c.resRef) +
                        " still runs here, at entry " + std::to_string(c.entry));
                ps.otherTalkMs = now;
                keep.push_back(ps);
                continue;
            }
            if (!runs && ps.otherTalkMs > 0) {
                if (now - ps.otherTalkMs < 300.0) { keep.push_back(ps); continue; }   // the last talk's camera and GUI go first
                Log("PortScenes: our last talk has ended: the host's talk " + std::to_string(res) + " can start here, " + std::to_string(static_cast<int>(age)) + " ms after it came");
                ps.otherTalkMs = 0;
            }
#if ME_GAME == 1
            // v0.21.400 (E4541-1): the host left the Mako just before his talk: our PC gets out first, or the talk takes our Mako copy for Shepard
            if (!runs && age < 8000.0 && FallGuardLE1::OutOfHostMakoForTalk() != 0) { keep.push_back(ps); continue; }
#endif
            if (runs) {
                EngineBridge& eb2 = EngineBridge::Get();
                skip = "a conversation is already running here (" + eb2.NameWithNumber(c.conv) + ", resref " + std::to_string(c.resRef) + ", entry " +
                       std::to_string(c.entry) + ", owner " + (c.owner ? eb2.NameWithNumber(c.owner) : std::string("none")) + ")";
            }
        }
        if (!skip.empty()) { Log(std::string("PortScenes: the host's ") + kind + " " + ps.path + ": not started here, " + skip); continue; }
#if ME_GAME == 2
        if (debrief) DebriefStartedLE2(ps.op, now);   // v0.21.309
        if (ps.kind == kKindConv) LaunchTalkStarts(ps.op, ps.path, now);   // v0.21.320
        if (debrief) JokerWatchLE2::OutputsOff(ps.op);   // v0.21.307: after it come a plot transition, re_initJacob and an autosave: the host's
#endif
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
            heldOp->releaseCount = Field<int32_t>(heldOp->op, SeqOp_ActivateCount);   // v0.21.146
            m_holdPollMs = 0;
            ReleaseHold(*heldOp);
            if (m_holdLogs < kMaxHoldLogs) { ++m_holdLogs; Log("PortScenes: the host ran spawner " + ps.path + ": started here"); }
        }
        if (!heldSpawner && g_followForcedSpawners && heldOp && heldOp->factory && !heldOp->prefab && NetManager::Get().IsClient() && !hub && startOp == ps.op) {
            heldOp->followHost = true;   // v0.21.264: held by SpawnHoldTick as soon as this run went by
            heldOp->releaseUntilMs = now + kHostSpawnReleaseMs;
            heldOp->releaseCount = Field<int32_t>(heldOp->op, SeqOp_ActivateCount);
            m_holdPollMs = 0;
        }
        if (NetManager::Get().IsClient() && startOp == ps.op && startInput == 0) via += PrimeRespawnFactory(eb, startOp);   // v0.21.102 (n18)
        if (NetManager::Get().IsClient() && startOp == ps.op && startInput == 0) via += LiftSpawnTests(eb, startOp);   // v0.21.264
#endif
#if ME_GAME == 1
        if (heldSpawner && heldOp->conv) {   // v0.21.277: a story talk held while the host is in the Mako: let the host's run through
            heldOp->releaseUntilMs = now + 3000.0;
            heldOp->releaseCount = Field<int32_t>(heldOp->op, SeqOp_ActivateCount);
            m_convHoldPollMs = 0;
            ReleaseHold(*heldOp);
            via += "; our hold on it let go for this run";
        }
#endif
#if ME_GAME == 1
        // v0.21.290 (ME1, DECISIONS bc8cb9c4, the cutscene half): a host cutscene that starts here late (we came into the host's world
        // while it played: the host sent where it is; or it started here 4 s or more after the host's) plays from the host's position,
        // through SeqAct_Interp.ForceStartPosition (put back by SeekWatchTick); one the host is about to finish isn't started here
        float seekTo = -1.0f;
        std::string seekHow;
        if (isInterp && ps.kind != kKindConv && startOp == ps.op && startInput == 0 && !(Field<uint32_t>(ps.op, Interp_Flags) & (Interp_bLooping | Interp_bIsPlaying))) {
            float rate = Field<float>(ps.op, Interp_PlayRate);
            if (!(rate > 0.01f && rate < 10.0f)) rate = 1.0f;
            auto sk = m_seeks.find(ps.hash);
            if (sk != m_seeks.end() && now - sk->second.atMs < 30000.0) {
                seekTo = sk->second.pos + static_cast<float>((now - sk->second.atMs) / 1000.0) * sk->second.rate;
                seekHow = "the host's position";
                m_seeks.erase(sk);
            } else if (now - ps.arrivedMs > 4000.0) {
                seekTo = static_cast<float>((now - ps.arrivedMs) / 1000.0) * rate;
                seekHow = "the time since the host's start";
            }
            UObject* data = InterpDataOf(ps.op);   // v0.21.294 (003579: "of 0.0"): InterpData is set only once it has played
            const float len = data && eb.IsLiveObject(data) ? Field<float>(data, InterpData_InterpLength) : 0.0f;
            if (seekTo >= 0.0f && len > 0.0f && seekTo > len - 1.0f) {
                char b[96];
                snprintf(b, sizeof b, " (at %.1f of %.1f s by %s)", seekTo, len, seekHow.c_str());
                Log(std::string("PortScenes: the host's ") + kind + " " + ps.path + " is nearly over on the host" + b + ": not started here");
                continue;
            }
            if (seekTo >= 1.5f) {
                SeekWatch w;
                w.op = ps.op; w.want = seekTo; w.startMs = now; w.path = eb.FullPath(ps.op, 4);
                uint32_t& fl = Field<uint32_t>(ps.op, Interp_Flags);
                w.forceFlagWas = fl & Interp_bForceStartPos;
                w.forceWas = Field<float>(ps.op, Interp_ForceStartPosition);
                Field<float>(ps.op, Interp_ForceStartPosition) = seekTo;
                fl |= Interp_bForceStartPos;
                if (m_seekWatch.size() < 8) m_seekWatch.push_back(w);
                char b[96];
                snprintf(b, sizeof b, "; it starts at %.1f s of %.1f (%s)", seekTo, len, seekHow.c_str());
                via += b;
            }
        }
#endif
#if ME_GAME == 1
        // v0.21.291 (me1-qa 003562): the host's late start (it comes with a seek) of a cutscene our copy already plays is ignored
        if (isInterp && ps.kind != kKindConv && startOp == ps.op && startInput == 0 && (Field<uint32_t>(ps.op, Interp_Flags) & Interp_bIsPlaying)) {
            if (auto sk = m_seeks.find(ps.hash); sk != m_seeks.end()) {
                m_seeks.erase(sk);
                char b[48];
                snprintf(b, sizeof b, " (ours at %.1f s)", Field<float>(ps.op, Interp_Position));
                Log(std::string("PortScenes: the host sent its ") + kind + " " + ps.path + " again with where it is, but our copy plays it" + b + ": left as it is");
                continue;
            }
        }
#endif
#if ME_GAME == 1
        if (ps.kind == kKindConv && startOp == ps.op) via += LeaveTalkStations(ps.op) + FillTalkOwner(ps.op) + PlaceTalkStage(ps.op);
        if (ps.kind == kKindConv && startOp == ps.op) via += PortTalk::Get().PrimeStart(ps.op, now);   // v0.21.301
#endif
#if ME_GAME == 2
        if (ps.kind == kKindConv && startOp == ps.op) via += PortTalk::Get().PrimeStartLE2(ps.op, now);   // v0.21.308 (E220-1)
#endif
        Parms::ForceActivateInput f{ startInput };
        const bool called = eb.Call(startOp, "ForceActivateInput", "SequenceOp", &f);
#if ME_GAME == 2
        if (called) if (Op* so = FindOp(startOp); so && (so->factory || so->movie || so->interp || so->toggle)) so->hostStartMs = now;   // v0.21.158; toggles v0.21.217
#endif
        ++m_started;
#if ME_GAME == 2
        // v0.21.151 (me2-qa 003318, N7Spdr1: the host ran RespawnFactory_0 and _5 twice 0.4 s apart; we started the first run here,
        // and the second, queued meanwhile, read that start as our own chain's run and was dropped): a spawner's other queued host
        // runs don't count this start as theirs
        if (called && heldOp && heldOp->factory) {
            int later = 0;
            for (PendingStart& k : m_starts)
                if (&k != &ps && k.op == ps.op && k.countAtArrival >= 0 && k.arrivedMs >= ps.arrivedMs) { ++k.countAtArrival; ++later; }
            if (later) via += "; " + std::to_string(later) + " more run(s) of it from the host queued here";
        }
#endif
#if ME_GAME == 2
        if (called && NetManager::Get().IsClient()) DriveIfOrphaned(startOp, ps.path, now);   // v0.19.129 (O1)
#endif
#if ME_GAME == 1
        // v0.21.357 (me1-qa E4083-1, 004087: Eden Prime's ambush 2.2 s behind the host for all its 22 s, while our camera is the host's):
        // we wait kOpStartDelayMs for our own trigger, then start the scene from its beginning. A jump forward would lose its early events
        if (called && NetManager::Get().IsClient() && ps.kind == kKindMatinee && isInterp && startOp == ps.op && startInput == 0 && seekTo < 1.5f && m_catchUps.size() < 4) {
            Op* co = FindOp(ps.op);
            const float late = static_cast<float>((now - ps.arrivedMs) / 1000.0);
            if (co && late >= 0.8f && late <= 4.0f && IsCinematic(*co)) {
                CatchUp c;
                c.op = ps.op; c.path = eb.FullPath(ps.op, 4); c.lateS = late; c.startMs = now;
                m_catchUps.push_back(c);
            }
        }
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
#if ME_GAME == 1
            if (ps.kind == kKindConv) {   // v0.21.296 (me1-qa 003594): its room stays shown while it plays (PortSquad::KeepTalkLevel)
                const size_t dot = ps.path.find('.');
                if (dot != std::string::npos) PortSquad::Get().KeepTalkLevel(ps.path.substr(0, dot), now + 5000.0);
            }
#endif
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
    bool briefing = !level.empty() && PortGame::IsBriefingLevel(level);
#if ME_GAME == 2
    // v0.21.319 (me2-qa 000279; user decision 4 Nov X1: a mission start pulls every player in): the launch talk of a critical mission lies in the
    // CIC's level, among ordinary talks (BioD_Nor_103CIC GalaxyMap.Handle_Crit_Mission_Launch, norcr3_joker_shuttle_d)
    briefing = briefing || path.find(".Handle_Crit_Mission_Launch.") != std::string::npos;
#endif
#if ME_GAME == 1
    // D2 (the user, 30 Dec): the briefings whose level holds other talks too: the landing bay before Eden Prime, the speech on leaving the
    // Citadel, and the openings of Virmire and Ilos over the galaxy map (BIOA_NOR10_03_DSG Comm_Room_Dialogs, ops 2 and 5)
    const auto ends = [&](const char* e) { const std::string x(e); return path.size() >= x.size() && path.compare(path.size() - x.size(), x.size(), x) == 0; };
    briefing = briefing || path.find(".Pro10LandingDialogs.") != std::string::npos || path.find(".LeavingCitadelSpeech.") != std::string::npos ||
               ends(".Comm_Room_Dialogs.BioSeqAct_StartConversation_2") || ends(".Comm_Room_Dialogs.BioSeqAct_StartConversation_5");
    const bool opening = OpeningLE1::Plays();   // v0.21.405: Joker's talk in the opening is for every player there
#else
    const bool opening = false;
#endif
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
        else if (opening && known) why[s] = std::string("the opening: every player watches it, ") + dist;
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

void PortScenes::NoteClientWorld(uint8_t slot) {
#if ME_GAME == 1
    if (slot == 0 || slot >= kMaxPlayers) return;
    m_clientWorldMs[slot] = EngineBridge::NowMs();
    m_overAskedMs[slot] = EngineBridge::NowMs();   // v0.21.326
    m_overSent[slot].clear();
    m_gatesTold[slot] = false;   // v0.21.329
    if (m_liveTalk.op || m_liveScene.op)
        Log("PortScenes: " + PortSquad::Get().PlayerName(slot) + " is in a new world (its plot table ask) while our " +
            (m_liveScene.op ? "cutscene" : "talk") + " runs: it counts as in our world for it");
#else
    (void)slot;
#endif
}

#if ME_GAME == 1
// v0.21.381 (G13 of the user's session of 27 Dec, me1-qa 004427: the client's own copy of the Citadel's lift went straight to the top; the host's
// SeqAct_Interp_1 and _2, "its trigger didn't run here", then took the car down again and left it half way). Our own game runs the ride once the
// host's use is fired here, at its own pace (it skips the middle, or waits for levels), so its matinees are ours.
void PortScenes::NoteLiftRide(UObject* evt, const std::string& path) {
    EngineBridge& eb = EngineBridge::Get();
    m_lift = LiftRide{};
    UObject* seq = evt && eb.IsLiveObject(evt) ? Field<UObject*>(evt, SeqObj_ParentSequence) : nullptr;
    const size_t dot = path.find_last_of('.');
    if (!NetManager::Get().IsClient() || !seq || dot == std::string::npos) return;
    m_lift.seq = seq;
    m_lift.prefix = path.substr(0, dot + 1);
    m_lift.epoch = eb.WorldEpoch();
    m_lift.atMs = EngineBridge::NowMs();
    for (Op& o : m_ops)
        if (o.interp && !o.toggle && Alive(o) && Field<UObject*>(o.op, SeqObj_ParentSequence) == seq) m_lift.runs.push_back({ o.op, Field<int32_t>(o.op, SeqOp_ActivateCount) });
    APawn* me = PortSquad::Get().PossessedPawn();
    APawn* host = PortSquad::Get().LocalShepard();
    m_lift.withHost = me && host && me != host && (eb.Location(me) - eb.Location(host)).Size() < 1500.0f;
    Log("PortScenes: the host's lift ride " + m_lift.prefix + " runs in our own game (" + std::to_string(m_lift.runs.size()) + " matinees" +
        (m_lift.withHost ? "; we ride with the host)" : "; we don't stand by the host)"));
}

// v0.21.381 (G10 of the user's session of 27 Dec, me1-qa 004428 and RUNT2 000016: the client used the door of the Citadel's clinic, and the host,
// far away, stayed in the cinematic mode for good). BIOA_STA60_00_PLC's door: BioToggleCinematicMode_0 -> CheckChunkStatus_0 (BIOA_STA60_08A_DSG
// loaded and visible?), asked again after a delay until yes, then the mode goes off and the door opens. Host and client: when we sit in the
// cinematic mode with no cutscene of ours and such an op keeps asking, the level it names is shown.
void PortScenes::ChunkWaitTick(double now) {
    EngineBridge& eb = EngineBridge::Get();
    if (!PortGame::IsCinematicMode(eb.CurrentGameMode()) || OurCinematicPlaying(nullptr)) {
        if (m_chunkSinceMs > 0) m_chunkCounts.clear();
        m_chunkSinceMs = 0;
        return;
    }
    if (m_chunkSinceMs <= 0) { m_chunkSinceMs = now; m_chunkCounts.clear(); }
    if (now - m_chunkSinceMs < 1000.0 || now - m_chunkScanMs < 1000.0) return;
    m_chunkScanMs = now;
    UClass* cls = eb.FindClass("BioSeqCond_CheckChunkStatus");
    TArray<UObject*>* objs = eb.GObjects();
    for (int i = 0; cls && objs && objs->Data && i < objs->Count; ++i) {
        UObject* op = objs->Data[i];
        if (!op || eb.ClassOf(op) != cls || strncmp(eb.Name(op), "Default__", 9) == 0 || eb.IsPendingKill(op)) continue;
        const int32_t count = Field<int32_t>(op, SeqOp_ActivateCount);
        auto [it, first] = m_chunkCounts.try_emplace(op, count);
        const bool asks = !first && count > it->second;
        it->second = count;
        if (!asks) continue;
        auto& links = Field<TArray<uint8_t>>(op, SeqOp_VariableLinks);
        for (int l = 0; links.Data && l < std::min(links.Count, 8); ++l) {
            auto& vars = Field<TArray<UObject*>>(links.Data + static_cast<size_t>(l) * SeqVarLink_Stride, SeqVarLink_LinkedVariables);
            for (int v = 0; vars.Data && v < std::min(vars.Count, 8); ++v)
                if (vars.Data[v] && eb.IsLiveObject(vars.Data[v]) && eb.IsA(vars.Data[v], "SeqVar_Name"))
                    PortSquad::Get().ShowLevel(eb.FNameToString(Field<FNameRaw>(vars.Data[v], SeqVarName_NameValue)),
                                               eb.FullPath(op, 6) + " waits for it, and we are held in the cinematic mode until then", now);
        }
    }
}

// True: keep the host's start of a ride's matinee waiting (20 s at most) until our own ride has begun. drop: ours runs, so it isn't started
bool PortScenes::LiftKeeps(PendingStart& ps, double now, bool& drop) {
    drop = false;
    EngineBridge& eb = EngineBridge::Get();
    if (!m_lift.seq || m_lift.epoch != eb.WorldEpoch() || now - m_lift.atMs > 180000.0) return false;
    if (m_lift.outMs <= 0 && ps.path.compare(0, m_lift.prefix.size(), m_lift.prefix) == 0 && ps.path.find("Exit_Elevator") != std::string::npos) m_lift.outMs = now;
    if (!ps.op || Field<UObject*>(ps.op, SeqObj_ParentSequence) != m_lift.seq || !eb.IsA(ps.op, "SeqAct_Interp")) return false;
    for (auto& [op, was] : m_lift.runs)
        if (eb.IsLiveObject(op) && Field<int32_t>(op, SeqOp_ActivateCount) > was) {
            drop = true;
            Log("PortScenes: the host's " + ps.path + " belongs to the lift ride our own game runs (" + eb.NameWithNumber(op) + " ran here): not started");
            return false;
        }
    if (now - ps.arrivedMs >= 20000.0) return false;
    if (!ps.waitLogged) { ps.waitLogged = true; Log("PortScenes: the host's " + ps.path + " waits: our own lift ride hasn't begun yet"); }
    return true;
}

// v0.21.293 (me1-qa 003570: the client that followed the host's load into River Ambush had its Kaidan borrowed by the story, sent no
// transforms, and was never sent the scene): a player is in our world by its transforms, or for 60 s after it told us of a new world
// (until its next transform takes over). sinceMs: when that note came (0 when the transforms decide)
bool PortScenes::InOurWorld(uint8_t s, double now, double& sinceMs) {
    sinceMs = 0;
    if (!NetManager::Get().IsSlotReady(s)) { m_clientWorldMs[s] = 0; return false; }
    const double w = m_clientWorldMs[s];
    if (w > 0 && now - w < 60000.0) sinceMs = w;
    else m_clientWorldMs[s] = 0;
    FVector at;
    return PortSquad::Get().RecentPosition(s, at, 3000.0) || sinceMs > 0;
}

void PortScenes::NoteLiveTalk(UObject* op, uint8_t input, uint8_t forMask, uint8_t gotMask, double now) {
    if (m_liveTalk.op != op) { m_liveTalk = LiveTalk{}; m_liveTalk.op = op; m_liveTalk.input = input; m_liveTalk.atMs = now; }
    m_liveTalk.forMask |= forMask;
    m_liveTalk.gotMask |= gotMask;
}

// v0.21.289 (ME1, DECISIONS bc8cb9c4; the 19 Dec session: a player who wasn't in our world when our talk started sat it out): while
// our talk runs, a player it is for that has been in our world 2.5 s (its transforms come) without having it (it joined, or reloaded:
// no transform for 3 s takes it away) is sent its start and our picks so far; its copy starts late there and catches up (PortTalk)
#if ME_GAME == 1
// v0.21.294 (me1-qa 003580: the host started Chakwas's talk 31 s before the first player joined; nothing watched it, as ops are watched
// only while a player is connected, so the player that loaded beside the host mid-talk never got it): a non-ambient conversation
// that runs with no live talk known is our talk from before; its StartConversation op is the active (latent) one, found once the
// scan has it. In a hub it goes through the hub rules (as a talk that just began; later arrivals by HostLiveTalkTick), in a mission
// it is for every player.
void PortScenes::AdoptRunningTalk(double now) {
    PortGame::ConvState c;
    if (!PortGame::ReadConversation(c) || !c.active || c.ended || c.ambient) { m_adoptTriedRes = 0; return; }
    if (m_adoptTriedRes == c.resRef && now - m_adoptTriedMs < 1000.0) return;
    m_adoptTriedRes = c.resRef;
    m_adoptTriedMs = now;
    EngineBridge& eb = EngineBridge::Get();
    for (HubTalk& t : m_hubTalks) if (eb.IsLiveObject(t.op)) return;   // HostHubTalkTick has one
    UObject* op = nullptr;
    for (Op& o : m_ops)
        if (o.conv && Alive(o) && (Field<uint32_t>(o.op, SeqOp_Flags) & 0x1u) && PortGame::ConversationOpAmbient(o.op) != 1) { op = o.op; break; }
    if (!op) return;   // not scanned yet: asked again in 1 s
    const bool hub = !eb.InMission();
    if (hub) {
        if (m_hubTalks.size() < 16) { m_lastHubTalkMs = now; m_lastHubTalkSent = 0; m_hubTalks.push_back({ op, kOpInputUnknown, now, 0, 0 }); }
    } else {
        NoteLiveTalk(op, kOpInputUnknown, 0xFE, 0, now);
    }
    Log("PortScenes: our " + std::string(hub ? "hub " : "") + "talk " + eb.FullPath(op, 12) + " (resref " + std::to_string(c.resRef) + ", entry " +
        std::to_string(c.entry) + ") was already running when a player joined" + ": its players get it as they come into our world");
}
#endif

#if ME_GAME == 1
// v0.21.381 (G2, the user's session of 27 Dec: Ashley's talk 942, preloaded 80 s before, was found running, and the player beside the host, who has
// to be present 2.5 s, was lent 1.5 s later and never got it): a talk found running counts the time a player was here before it. 0.2 s are left
// for the talk's own send, which marks the player as having it.
void PortScenes::LiveTalkPresence(double now) {
    for (uint8_t s = 1; s < kMaxPlayers; ++s)
        if (m_inWorldMs[s] > 0 && m_liveTalk.presentMs[s] <= 0) m_liveTalk.presentMs[s] = std::max(m_inWorldMs[s], now - 2300.0);
}
#endif

void PortScenes::HostLiveTalkTick(double now) {
#if ME_GAME == 1
    for (uint8_t s = 1; s < kMaxPlayers; ++s) {
        double since = 0;
        if (!InOurWorld(s, now, since)) m_inWorldMs[s] = 0;
        else if (since > 0) m_inWorldMs[s] = since;   // it told us of a new world: from then
        else if (m_inWorldMs[s] <= 0) m_inWorldMs[s] = now;
    }
    if (!m_liveTalk.op) {
        AdoptRunningTalk(now);   // v0.21.294
        if (m_liveTalk.op) LiveTalkPresence(now);
    }
#endif
    if (!m_liveTalk.op) return;
    EngineBridge& eb = EngineBridge::Get();
    PortGame::ConvState c;
    const bool running = PortGame::ReadConversation(c) && c.active && !c.ended && !c.ambient;
    if (!running || !eb.IsLiveObject(m_liveTalk.op) || eb.IsPendingKill(m_liveTalk.op)) {
        if (now - m_liveTalk.atMs > 3000.0 || !eb.IsLiveObject(m_liveTalk.op)) m_liveTalk = LiveTalk{};   // 3 s for the talk to begin
        return;
    }
#if ME_GAME == 1
    // v0.21.299 (me1-qa 003606, the Normandy briefing: Meet_Captain_in_Comm_Room's StartConversation_1 and _2 were activated on Begin
    // PreLoad; their Play came later, on ops already active, which runs no Activated, so we saw only the preload. The player near the host
    // got "Begin PreLoad" and its copy of 206 never played; 240, from the other op, was never offered): the op that started the running
    // talk (its m_pKismetStart) is our live talk, on Play. A talk we noted on another input goes out again on Play to every player it is for.
    if (UObject* ks = c.conv ? Field<UObject*>(c.conv, Conversation_KismetStart) : nullptr; ks && eb.IsLiveObject(ks)) {
        if (ks != m_liveTalk.op) {
            const bool hub = !eb.InMission();
            Log("PortScenes: our running talk (resref " + std::to_string(c.resRef) + ") was started by " + eb.FullPath(ks, 12) + ", not by " +
                eb.FullPath(m_liveTalk.op, 12) + " (its Play came on an op already active): that op is our live talk now, on Play");
            m_liveTalk = LiveTalk{};
            m_liveTalk.op = ks; m_liveTalk.input = 0; m_liveTalk.atMs = now; m_liveTalk.hub = hub;
            if (!hub) m_liveTalk.forMask = 0xFE;
            LiveTalkPresence(now);   // v0.21.381
        } else if (m_liveTalk.input != 0 && m_liveTalk.input != kOpInputUnknown) {
            Log("PortScenes: our live talk " + eb.FullPath(ks, 12) + " (resref " + std::to_string(c.resRef) + ") was sent on input " +
                std::to_string(m_liveTalk.input) + "; it plays now, so its players get it again on Play");
            m_liveTalk.input = 0;
            m_liveTalk.gotMask = 0;
        }
    }
#endif
    NetManager& net = NetManager::Get();
    for (uint8_t s = 1; s < kMaxPlayers; ++s) {
        const uint8_t bit = static_cast<uint8_t>(1u << s);
        double since = 0;
        if (!InOurWorld(s, now, since)) {
            if (m_liveTalk.absentMs[s] <= 0) m_liveTalk.absentMs[s] = now;
            m_liveTalk.presentMs[s] = 0;
            if ((m_liveTalk.gotMask & bit) && now - m_liveTalk.absentMs[s] > 3000.0) {
                m_liveTalk.gotMask &= static_cast<uint8_t>(~bit);
                Log("PortScenes: " + PortSquad::Get().PlayerName(s) + " left our world during our talk (resref " + std::to_string(c.resRef) +
                    "); it gets the talk again when it is back");
            }
            continue;
        }
        m_liveTalk.absentMs[s] = 0;
        if (since > 0 && (m_liveTalk.gotMask & bit) && since > m_liveTalk.atMs) {   // v0.21.293: a new world since it got the talk
            m_liveTalk.gotMask &= static_cast<uint8_t>(~bit);
            m_liveTalk.presentMs[s] = since;
            Log("PortScenes: " + PortSquad::Get().PlayerName(s) + " loaded a new world during our talk (resref " + std::to_string(c.resRef) + "); it gets the talk again");
        }
        if (m_liveTalk.presentMs[s] <= 0) m_liveTalk.presentMs[s] = since > 0 ? since : now;
        if ((m_liveTalk.gotMask & bit) || now - m_liveTalk.presentMs[s] < 2500.0) continue;
        // v0.21.291 (me1-qa 003561: a hub talk the host started with nobody near was never sent to a player who came later): a hub
        // talk's rules are asked again for a player that arrives or comes near while it runs
        if (!(m_liveTalk.forMask & bit) && m_liveTalk.hub && now - m_liveTalk.evalMs[s] >= 1000.0) {
            m_liveTalk.evalMs[s] = now;
            std::string why[kMaxPlayers], nearWhy[kMaxPlayers], notWhy[kMaxPlayers];
            HubTalk ht; ht.op = m_liveTalk.op; ht.input = m_liveTalk.input; ht.atMs = m_liveTalk.atMs; ht.askedBy = m_liveTalk.askedBy;
            const uint8_t mask = static_cast<uint8_t>(HubTalkSlots(m_liveTalk.op, why) | HubNearSlots(ht, nearWhy, notWhy));
            if (mask & bit) {
                m_liveTalk.forMask |= bit;
                Log("PortScenes: our hub talk " + eb.FullPath(m_liveTalk.op, 12) + " is for " + PortSquad::Get().PlayerName(s) + " now (" +
                    (why[s].empty() ? nearWhy[s] : why[s]) + ")");
            }
        }
        if (!(m_liveTalk.forMask & bit)) continue;
        HostSendHubOp(m_liveTalk.op, m_liveTalk.input, s);
#if ME_GAME == 1
        // v0.21.300 (me1-qa 003610: "no vote ...: a hub talk of ours no player watches" 1.5 s after the late player was sent the talk)
        if (m_liveTalk.hub && m_lastHubTalkMs > 0) m_lastHubTalkSent |= bit;
#endif
        const int picks = PortTalk::Get().ResendTalkTo(s, c.resRef);
        PortTalk::Get().ReopenVoteFor(s, c.resRef, now);   // v0.21.292 (me1-qa 003565)
        m_liveTalk.gotMask |= bit;
        m_clientWorldMs[s] = 0;   // v0.21.293: answered
        Log("PortScenes: " + PortSquad::Get().PlayerName(s) + " came into our world " + std::to_string(static_cast<int>((now - m_liveTalk.atMs) / 1000.0)) +
            " s into our talk " + eb.FullPath(m_liveTalk.op, 12) + " (resref " + std::to_string(c.resRef) + ", entry " + std::to_string(c.entry) +
            "): sent it its start and " + std::to_string(picks) + " pick(s) so far, so its copy joins partway");
    }
}

// v0.21.290 (ME1, DECISIONS bc8cb9c4, the cutscene half): while our cinematic matinee plays, a player that has been in our world 2.5 s
// without having it (it joined, or reloaded: no transform for 3 s) is sent its start, its group bindings and where it is now; its
// copy plays from there (ClientApplyOpStarts' ForceStartPosition). A matinee within 2 s of its end isn't sent.
void PortScenes::HostLiveSceneTick(double now) {
    if (!m_liveScene.op) return;
    EngineBridge& eb = EngineBridge::Get();
    UObject* op = m_liveScene.op;
    if (!eb.IsLiveObject(op) || eb.IsPendingKill(op)) { m_liveScene = LiveScene{}; return; }
    const uint32_t f = Field<uint32_t>(op, Interp_Flags);
    if (!(f & Interp_bIsPlaying) || (f & Interp_bLooping)) {
        if (now - m_liveScene.atMs > 3000.0) m_liveScene = LiveScene{};   // 3 s for it to begin
        return;
    }
    UObject* data = Field<UObject*>(op, Interp_InterpData);
    const float len = data && eb.IsLiveObject(data) ? Field<float>(data, InterpData_InterpLength) : 0.0f;
    const float pos = Field<float>(op, Interp_Position);
    float rate = Field<float>(op, Interp_PlayRate);
    if (!(rate > 0.01f && rate < 10.0f)) rate = 1.0f;
    NetManager& net = NetManager::Get();
    for (uint8_t s = 1; s < kMaxPlayers; ++s) {
        const uint8_t bit = static_cast<uint8_t>(1u << s);
        double since = 0;
        if (!InOurWorld(s, now, since)) {
            if (m_liveScene.absentMs[s] <= 0) m_liveScene.absentMs[s] = now;
            m_liveScene.presentMs[s] = 0;
            if ((m_liveScene.gotMask & bit) && now - m_liveScene.absentMs[s] > 3000.0) {
                m_liveScene.gotMask &= static_cast<uint8_t>(~bit);
                // v0.21.291 (me1-qa 003562: logged 4 s into River Ambush while the client played it): a client in its copy of our scene
                // sends no transform either, so this only says what we know; a copy still playing there ignores the start again
                Log("PortScenes: " + PortSquad::Get().PlayerName(s) + " has sent no transform for 3 s during our cutscene " + eb.FullPath(op, 4) +
                    " (in its copy of it, or gone from our world); if it walks in our world again while it plays, it is sent it again");
            }
            continue;
        }
        m_liveScene.absentMs[s] = 0;
        if (since > 0 && (m_liveScene.gotMask & bit) && since > m_liveScene.atMs) {   // v0.21.293: a new world since it got the scene
            m_liveScene.gotMask &= static_cast<uint8_t>(~bit);
            m_liveScene.presentMs[s] = since;
            Log("PortScenes: " + PortSquad::Get().PlayerName(s) + " loaded a new world during our cutscene " + eb.FullPath(op, 4) + "; it gets it again");
        }
        if (m_liveScene.presentMs[s] <= 0) m_liveScene.presentMs[s] = since > 0 ? since : now;
        if ((m_liveScene.gotMask & bit) || now - m_liveScene.presentMs[s] < 2500.0) continue;
        m_liveScene.gotMask |= bit;
        m_clientWorldMs[s] = 0;   // v0.21.293: answered
        char at2[64];
        snprintf(at2, sizeof at2, "%.1f of %.1f s", pos, len);
        if (len > 0.0f && pos > len - 2.0f) {
            Log("PortScenes: " + PortSquad::Get().PlayerName(s) + " came into our world as our cutscene " + eb.FullPath(op, 12) + " ends (" + at2 + "): not sent");
            continue;
        }
        KismetOpStartPacket p{};
        p.kind = KismetOpKind::Matinee;
        p.inputIndex = 0;
        p.hostActivateCount = Field<int32_t>(op, SeqOp_ActivateCount);
        CopyToField(p.path, eb.FullPath(op, 12));
        p.pathHash = Fnv1a32(p.path);
        net.SendToSlot(s, CH_WORLD, p, true);
        HostSendBindings(op);
        KismetOpSeekPacket k{};
        k.opPathHash = p.pathHash;
        k.position = pos;
        k.playRate = rate;
        net.SendToSlot(s, CH_WORLD, k, true);
        ++m_sent;
        Log("PortScenes: " + PortSquad::Get().PlayerName(s) + " came into our world during our cutscene " + eb.FullPath(op, 12) + " (" + at2 +
            "): sent it its start, its bindings and where it is, so its copy joins partway");
    }
}

// v0.21.326 (me1-qa 003838, E3838-1: a client that joined the final fight had the host's replayed BioSeqEvt_TakeDamage run Saren's
// health check in its fresh world: SeqAct_Gate_1, shut on the host since, was open there, and the Joker scene the host had seen played
// for 30 s while the host fought). Host: to a player that came into this world 75 s or more after we did, every cinematic matinee that
// has played to its end here. Not to one that travelled with us: a slower load still sees the arrival's scenes.
void PortScenes::ResetGates() {
    m_gatesMs = m_gateHoldMs = 0;
    m_gatesDone = false;
    m_gatesWanted.clear();
    for (bool& t : m_gatesTold) t = false;
}

bool PortScenes::GateAlive(UObject* op, const GateOp& g) const {
    EngineBridge& eb = EngineBridge::Get();
    TArray<UObject*>* objs = eb.GObjects();
    return objs && g.gobjIndex >= 0 && g.gobjIndex < objs->Count && objs->Data[g.gobjIndex] == op && !eb.IsPendingKill(op);
}

// v0.21.329 (003854): the scene ran through, but its Bink film held the player 22 s, and the replayed hits on Saren also ran the geth
// reinforcements here (E3854-1). Both chains sit behind a SeqAct_Gate that shuts itself after its first pass; a later live hit would do
// the same. So the damage events wait here until the host's shut gates are shut in our fresh world
bool PortScenes::HostGatesKnown(double now) {
    if (m_gatesDone) return true;
    if (m_gateHoldMs <= 0) m_gateHoldMs = now;
    if (now - m_gateHoldMs < 6000.0) return false;
    m_gatesDone = true;
    Log("PortScenes: the host's shut gates aren't known after 6 s; its damage events run here now");
    return true;
}

void PortScenes::HostScenesOverTick(double now) {
    NetManager& net = NetManager::Get();
    for (uint8_t s = 1; s < kMaxPlayers; ++s) {
        if (m_overAskedMs[s] <= 0) continue;
        const bool late = m_overAskedMs[s] - m_worldSinceMs >= 75000.0;
        if (net.IsSlotReady(s) && !m_gatesTold[s]) {   // v0.21.329: once per arrival: a gate that shuts later must not overtake its own event
            m_gatesTold[s] = true;
            KismetOpSeekPacket k{};
            k.position = kSeekOver;
            int shut = 0;
            std::string names;
            for (auto& [op, g] : m_gates) {
                if (!late || shut >= 512 || !g.hash || !GateAlive(op, g)) continue;
                if ((Field<uint32_t>(op, Gate_Flags) & Gate_bOpen) || Field<int32_t>(op, SeqOp_ActivateCount) < 1) continue;
                k.opPathHash = g.hash;
                net.SendToSlot(s, CH_WORLD, k, true);
                if (++shut <= 6) names += (names.empty() ? "" : ", ") + EngineBridge::Get().FullPath(op, 3);
            }
            k.opPathHash = 0;
            net.SendToSlot(s, CH_WORLD, k, true);
            if (late) Log("PortScenes: told " + PortSquad::Get().PlayerName(s) + ", new in our world, that " + std::to_string(shut) + " of our " +
                          std::to_string(m_gates.size()) + " gates are shut" + (shut ? ": " + names + (shut > 6 ? ", ..." : "") : std::string()));
        }
        if (!net.IsSlotReady(s) || !late || now - m_overAskedMs[s] > 10000.0) { m_overAskedMs[s] = 0; continue; }
        std::string names;
        int n = 0;
        for (Op& o : m_ops) {   // for 10 s: our scan may still find some
            if (!o.interp || !Alive(o) || Field<int32_t>(o.op, SeqOp_ActivateCount) < 1) continue;
            if ((Field<uint32_t>(o.op, Interp_Flags) & (Interp_bIsPlaying | Interp_bLooping)) || !IsCinematic(o)) continue;
            UObject* data = InterpDataOf(o.op);
            const float len = data && EngineBridge::Get().IsLiveObject(data) ? Field<float>(data, InterpData_InterpLength) : 0.0f;
            if (!(len > 0.0f) || Field<float>(o.op, Interp_Position) < len - 0.2f) continue;
            const uint32_t h = SceneHash(o.op);
            if (!m_overSent[s].insert(h).second) continue;
            KismetOpSeekPacket k{};
            k.opPathHash = h;
            k.position = kSeekOver;
            net.SendToSlot(s, CH_WORLD, k, true);
            if (++n <= 6) names += (names.empty() ? "" : ", ") + EngineBridge::Get().FullPath(o.op, 3);
        }
        if (n) Log("PortScenes: told " + PortSquad::Get().PlayerName(s) + ", new in our world, that " + std::to_string(n) + " cutscene(s) are over here: " + names + (n > 6 ? ", ..." : ""));
    }
}

// Client: one of those that our own chain starts, and the host hasn't started within a second, plays on at a rate that ends it in about
// a second: its events and its Completed output still run, so what follows it here does too
void PortScenes::ClientScenesOverTick(double now) {
    EngineBridge& eb = EngineBridge::Get();
    for (size_t i = 0; i < m_fastScenes.size();) {
        FastScene& f = m_fastScenes[i];
        if (!eb.IsLiveObject(f.op) || eb.IsPendingKill(f.op)) { m_fastScenes.erase(m_fastScenes.begin() + i); continue; }
        const bool playing = (Field<uint32_t>(f.op, Interp_Flags) & Interp_bIsPlaying) != 0;
        if (f.fast ? (!playing || now - f.seenMs > 8000.0) : (!playing || !m_overAtHost.count(SceneHash(f.op)))) {
            if (f.fast) {
                Field<float>(f.op, Interp_PlayRate) = f.rateWas;
                Log("PortScenes: our late " + eb.FullPath(f.op, 3) + (playing ? " still plays after 8 s: normal speed again" : " is through (normal speed again)"));
            }
            m_fastScenes.erase(m_fastScenes.begin() + i);
            continue;
        }
        if (!f.fast && now - f.seenMs >= 1000.0) {
            UObject* data = InterpDataOf(f.op);
            const float len = data && eb.IsLiveObject(data) ? Field<float>(data, InterpData_InterpLength) : 0.0f;
            const float left = len - Field<float>(f.op, Interp_Position);
            m_overAtHost.erase(SceneHash(f.op));   // once: a later run of it is a new one
            if (left < 2.0f) { m_fastScenes.erase(m_fastScenes.begin() + i); continue; }
            f.rateWas = Field<float>(f.op, Interp_PlayRate);
            f.fast = true;
            Field<float>(f.op, Interp_PlayRate) = std::min(60.0f, left);
            char b[80];
            snprintf(b, sizeof b, " (%.1f of %.1f s left): it runs through at %.0fx", left, len, std::min(60.0f, left));
            Log("PortScenes: our own chain started " + eb.FullPath(f.op, 12) + ", which was over at the host before we came" + b);
        }
        ++i;
    }
    if (m_gatesMs > 0 && now - m_gatesMs < 60000.0 && !m_overAtHost.empty()) {   // v0.21.329: also in a level that streams in a little later
        int shut = 0, already = 0, used = 0;
        std::string names, alreadyNames, usedNames;
        for (auto& [op, g] : m_gates) {
            auto it = m_overAtHost.find(g.hash);
            if (it == m_overAtHost.end() || !GateAlive(op, g)) continue;
            m_overAtHost.erase(it);
            m_gatesWanted.erase(g.hash);
            uint32_t& f = Field<uint32_t>(op, Gate_Flags);
            if (!(f & Gate_bOpen)) {
                if (++already <= 6) alreadyNames += (alreadyNames.empty() ? "" : ", ") + eb.FullPath(op, 3);
                continue;
            }
            // v0.21.381 (G1, the user's session of 27 Dec): our own chain opened it and may still have to pass it (Eden Prime's FirstTimeOnLevel:
            // shut in between, the cinematic mode never ended); it shuts itself as it did at the host
            if (Field<int32_t>(op, SeqOp_ActivateCount) > 0) {
                if (++used <= 6) usedNames += (usedNames.empty() ? "" : ", ") + eb.FullPath(op, 3);
                continue;
            }
            f &= ~Gate_bOpen;
            if (++shut <= 6) names += (names.empty() ? "" : ", ") + eb.FullPath(op, 3);
        }
        if (shut) Log("PortScenes: shut " + std::to_string(shut) + " gate(s) here that are shut at the host: " + names + (shut > 6 ? ", ..." : ""));
        if (used) Log("PortScenes: left " + std::to_string(used) + " gate(s) open that are shut at the host, our own events are at them: " + usedNames + (used > 6 ? ", ..." : ""));
        if (already) Log("PortScenes: " + std::to_string(already) + " gate(s) shut at the host were already shut here: " + alreadyNames + (already > 6 ? ", ..." : ""));
    }
    if (m_gatesMs > 0 && now - m_gatesMs >= 60000.0 && !m_gatesWanted.empty()) {
        Log("PortScenes: " + std::to_string(m_gatesWanted.size()) + " gate(s) shut at the host weren't found here in 60 s");
        m_gatesWanted.clear();
    }
    if (!m_gatesDone && m_gatesMs > 0 && m_scanPasses > 0) {
        m_gatesDone = true;
        Log("PortScenes: the host's gates are known here; its damage events run" + (m_gateHoldMs > 0 ? " (waited " + std::to_string(static_cast<int>(now - m_gateHoldMs)) + " ms)" : std::string()));
    }
    if (m_overAtHost.empty()) return;
    for (Op& o : m_ops) {
        if (!o.interp || o.toggle || !Alive(o)) continue;
        if ((Field<uint32_t>(o.op, Interp_Flags) & (Interp_bIsPlaying | Interp_bLooping)) != Interp_bIsPlaying || !IsCinematic(o)) continue;
        bool known = false;
        for (const FastScene& f : m_fastScenes) known = known || f.op == o.op;
        if (known || !m_overAtHost.count(SceneHash(o.op)) || m_fastScenes.size() >= 8) continue;
        m_fastScenes.push_back({ o.op, now, 1.0f, false });
    }
}

// v0.21.357: client: kCatchUpRate times its own speed until the delay is made up, then its own speed again (also when it ends first)
void PortScenes::CatchUpTick(double now) {
    constexpr float kCatchUpRate = 1.3f;
    EngineBridge& eb = EngineBridge::Get();
    for (size_t i = 0; i < m_catchUps.size();) {
        CatchUp& c = m_catchUps[i];
        bool done = !c.op || !eb.IsLiveObject(c.op) || eb.IsPendingKill(c.op);
        if (!done) {
            const bool playing = (Field<uint32_t>(c.op, Interp_Flags) & Interp_bIsPlaying) != 0;
            float& rate = Field<float>(c.op, Interp_PlayRate);
            if (c.rateSet <= 0) {
                if (playing) {
                    UObject* data = InterpDataOf(c.op);
                    const float len = data && eb.IsLiveObject(data) ? Field<float>(data, InterpData_InterpLength) : 0.0f;
                    const float left = len - Field<float>(c.op, Interp_Position), need = c.lateS / (kCatchUpRate - 1.0f);
                    if (!(rate > 0.01f && rate < 10.0f) || left / rate < need * kCatchUpRate + 1.0f) done = true;   // too short to catch up in
                    else {
                        c.rateWas = rate;
                        c.rateSet = rate * kCatchUpRate;
                        c.lastMs = now;
                        rate = c.rateSet;
                        char b[120];
                        snprintf(b, sizeof b, " started here %.1f s after the host's: at %.1fx for %.1f s", c.lateS, kCatchUpRate, need);
                        Log("PortScenes: " + c.path + b);
                    }
                } else if (now - c.startMs > 3000.0) done = true;
            } else {
                const bool ours = rate == c.rateSet;   // else the level set another speed itself: that one stays
                c.lateS -= static_cast<float>((now - c.lastMs) / 1000.0) * (kCatchUpRate - 1.0f);
                c.lastMs = now;
                if (!playing || !ours || c.lateS <= 0) {
                    if (ours) rate = c.rateWas;
                    char b[120];
                    snprintf(b, sizeof b, "%s, at %.1f s", !playing ? " ended while it caught up" : !ours ? " got another speed from its level" : " is level with the host's: its own speed again",
                             Field<float>(c.op, Interp_Position));
                    Log("PortScenes: " + c.path + b);
                    done = true;
                }
            }
        }
        if (done) { m_catchUps.erase(m_catchUps.begin() + i); continue; }
        ++i;
    }
}

void PortScenes::CatchUpsStop() {
    EngineBridge& eb = EngineBridge::Get();
    for (CatchUp& c : m_catchUps)
        if (c.rateSet > 0 && c.op && eb.IsLiveObject(c.op) && !eb.IsPendingKill(c.op) && eb.IsA(c.op, "SeqAct_Interp") && Field<float>(c.op, Interp_PlayRate) == c.rateSet)
            Field<float>(c.op, Interp_PlayRate) = c.rateWas;
    m_catchUps.clear();
}

// v0.21.290: client: our late start's ForceStartPosition is put back once the matinee plays (or 3 s on); 0.8 s into it, a copy that
// didn't take the start position is moved there with SeqAct_Interp.SetPosition (a jump: no events or sounds on the way)
void PortScenes::SeekWatchTick(double now) {
    EngineBridge& eb = EngineBridge::Get();
    for (size_t i = 0; i < m_seekWatch.size();) {
        SeekWatch& w = m_seekWatch[i];
        if (!w.op || !eb.IsLiveObject(w.op) || eb.IsPendingKill(w.op)) { m_seekWatch.erase(m_seekWatch.begin() + i); continue; }
        uint32_t& f = Field<uint32_t>(w.op, Interp_Flags);
        const bool playing = (f & Interp_bIsPlaying) != 0;
        if (!w.restored && (playing || now - w.startMs > 3000.0)) {
            f = (f & ~Interp_bForceStartPos) | w.forceFlagWas;
            Field<float>(w.op, Interp_ForceStartPosition) = w.forceWas;
            w.restored = true;
        }
        if (!w.checked && (now - w.startMs > 800.0 || (!playing && now - w.startMs > 3000.0))) {
            w.checked = true;
            const float pos = Field<float>(w.op, Interp_Position);
            float rate = Field<float>(w.op, Interp_PlayRate);
            if (!(rate > 0.01f && rate < 10.0f)) rate = 1.0f;
            const float want = w.want + static_cast<float>((now - w.startMs) / 1000.0) * rate;
            char b[200];
            if (!playing) {
                snprintf(b, sizeof b, "PortScenes: our late copy of %s isn't playing %.1f s after its start (at %.1f s)", w.path.c_str(), (now - w.startMs) / 1000.0, pos);
            } else if (pos + 1.0f < want) {
                Parms::InterpSetPosition sp{ want, 1u };
                const bool ok = eb.Call(w.op, "SetPosition", "SeqAct_Interp", &sp);
                snprintf(b, sizeof b, "PortScenes: our late copy of %s plays at %.1f s, not from %.1f s: SetPosition(%.1f, jump) %s", w.path.c_str(), pos, w.want, want, ok ? "OK" : "FAILED");
            } else {
                snprintf(b, sizeof b, "PortScenes: our late copy of %s plays at %.1f s (it started from %.1f s, as the host's)", w.path.c_str(), pos, w.want);
            }
            Log(b);
        }
        if (w.restored && w.checked) { m_seekWatch.erase(m_seekWatch.begin() + i); continue; }
        ++i;
    }
}
#endif

int PortScenes::HostHubTalkState(double now) const {
    if (m_lastHubTalkMs <= 0 || now - m_lastHubTalkMs > 300000.0) return -2;
    if (m_lastHubTalkSent) return 1;
    return now - m_lastHubTalkMs < kHubTalkWaitMs + kPollMs ? -1 : 0;
}

#if ME_GAME == 2
// v0.21.320 (E283-1, 000283; 000281 too): the talk that starts the Collector attack ends into the attack (BioD_Nor_103CIC.txt #550 -> BlackScreen_5
// -> SetInt_1, _0 -> re_Deck2to5BinkPlay): the lift's film and the attack's streaming states. On a client they are the host's: ours unloaded our
// squadmate's level, so the player never got him back. The op's outputs are off while it runs here, and on again once it has been over for 3 s.
// v0.21.321 (000285: they ran all the same): a talk's end sets the output's impulse itself, and the scheduler (exe+0x726347) follows every output
// with an impulse without a look at bDisabled. So each output's list of links counts none meanwhile (the ops stay in their sequence's own list)
static struct { UObject* op = nullptr; int32_t index = -1; int32_t links[32] = {}; double startMs = 0, overMs = 0; } s_launch;
static TArray<uint8_t>& LaunchLinks(TArray<uint8_t>& outs, int i) { return Field<TArray<uint8_t>>(outs.Data + static_cast<size_t>(i) * SeqOutputLink_Stride, SeqOutputLink_Links); }
static void LaunchTalkStarts(UObject* op, const std::string& path, double now) {
    EngineBridge& eb = EngineBridge::Get();
    if (path.find(".Handle_Crit_Mission_Launch.") == std::string::npos) return;
    TArray<UObject*>* objs = eb.GObjects();
    int32_t index = -1;
    for (int32_t i = 0; objs && i < objs->Count; ++i) if (objs->Data[i] == op) { index = i; break; }
    if (index < 0) return;
    if (s_launch.op != op || s_launch.index != index) s_launch = {};   // the same: started again before they were back
    s_launch.op = op; s_launch.index = index; s_launch.startMs = now; s_launch.overMs = 0;
    auto& outs = Field<TArray<uint8_t>>(op, SeqOp_OutputLinks);
    int cut = 0;
    for (int i = 0; outs.Data && i < outs.Count && i < 32; ++i) {
        auto& links = LaunchLinks(outs, i);
        if (links.Count > 0) { s_launch.links[i] = links.Count; links.Count = 0; }
        cut += s_launch.links[i];
    }
    Log("PortScenes: the talk that starts the Collector attack: what comes after it is the host's, " + std::to_string(cut) + " links of " + std::to_string(outs.Count) + " outputs off here");
}
static void LaunchTalkTick(double now) {
    if (!s_launch.op) return;
    EngineBridge& eb = EngineBridge::Get();
    if (!eb.IsLiveAt(s_launch.op, s_launch.index) || eb.IsPendingKill(s_launch.op)) { s_launch = {}; return; }
    PortGame::ConvState c;
    const bool talks = PortGame::ReadConversation(c) && c.active && !c.ended && c.conv == Field<UObject*>(s_launch.op, StartConversation_Conv);
    if (talks || (Field<uint32_t>(s_launch.op, SeqOp_Flags) & 0x1u) || now - s_launch.startMs < 5000.0) { s_launch.overMs = 0; return; }
    if (s_launch.overMs <= 0) { s_launch.overMs = now; return; }
    if (now - s_launch.overMs < 3000.0) return;   // its latent Out comes a moment after the talk
    auto& outs = Field<TArray<uint8_t>>(s_launch.op, SeqOp_OutputLinks);
    for (int i = 0; outs.Data && i < outs.Count && i < 32; ++i)
        if (auto& links = LaunchLinks(outs, i); s_launch.links[i] > 0 && links.Count == 0) links.Count = s_launch.links[i];
    Log("PortScenes: the talk that starts the Collector attack is over here for 3 s: its outputs are on again");
    s_launch = {};
}

// v0.21.307 (E203-1, 000203): the debriefing after the Collector attack starts as the host's Shepard comes back, before the ops of its level are listed,
// so no Activated and no count of it was seen and no player was told (ME1's AdoptRunningTalk, for briefing levels only). Once per talk
void PortScenes::AdoptBriefingLE2(double now) {
    PortGame::ConvState c;
    if (!PortGame::ReadConversation(c) || !c.active || c.ended || c.ambient || !c.conv) { m_briefRes = 0; return; }
    if (m_briefRes == c.resRef || now - m_briefTriedMs < 250.0) return;
    m_briefTriedMs = now;
    EngineBridge& eb = EngineBridge::Get();
    for (HubTalk& t : m_hubTalks) if (eb.IsLiveObject(t.op)) { m_briefRes = c.resRef; return; }   // seen as it started
    for (Op& o : m_ops) {
        if (!o.conv || !Alive(o) || Field<UObject*>(o.op, StartConversation_Conv) != c.conv) continue;
        const std::string path = eb.FullPath(o.op, 12);
        m_briefRes = c.resRef;
        if (!PortGame::IsBriefingLevel(path.substr(0, path.find('.'))) || m_hubTalks.size() >= 16) return;
        m_lastHubTalkMs = now; m_lastHubTalkSent = 0;
        m_hubTalks.push_back({ o.op, 0, now, 0, 0 });
        Log("PortScenes: our briefing " + path + " (resref " + std::to_string(c.resRef) + ", entry " + std::to_string(c.entry) + ") ran before its level's ops were listed: it goes to the players now");
        return;
    }
}

// v0.21.309: the pawn in our world with this tag (looked for twice a second)
static AActor* DebriefPawn(const std::string& tag, double now) {
    struct Seen { UObject* o = nullptr; int32_t index = -1; double ms = -1e9; };
    static std::unordered_map<std::string, Seen> s_seen;
    EngineBridge& eb = EngineBridge::Get();
    UObject* wi = eb.WorldInfo();
    auto fits = [&](UObject* o) { return Field<UObject*>(o, Actor_WorldInfo) == wi && !eb.IsPendingKill(o); };
    if (s_seen.size() > 32) s_seen.clear();
    Seen& s = s_seen[tag];
    if (s.o && eb.IsLiveAt(s.o, s.index) && fits(s.o)) return static_cast<AActor*>(s.o);
    if (now - s.ms < 500.0) return nullptr;
    s = Seen{}; s.ms = now;
    UClass* pawn = eb.FindClass("Pawn");
    TArray<UObject*>* objs = eb.GObjects();
    for (int32_t i = 0; wi && pawn && objs && i < objs->Count; ++i) {
        UObject* o = objs->Data[i];
        if (!o || !eb.IsA(o, pawn) || strncmp(eb.Name(o), "Default__", 9) == 0 || !fits(o) || eb.FNameToString(eb.TagOf(static_cast<AActor*>(o))) != tag) continue;
        s.o = o; s.index = i;
        return static_cast<AActor*>(o);
    }
    return nullptr;
}

// v0.21.309: the actors the talk's tags were cached to by an earlier try are looked up again by the game (exe+0xa260a0 keeps a cached one)
static void DebriefForgetSpeakers(UObject* conv) {
    EngineBridge& eb = EngineBridge::Get();
    auto& list = Field<TArray<uint8_t>>(conv, Conversation_SpeakerList);
    for (int i = 0; list.Data && i < list.Count && i < 16; ++i) {
        UObject*& a = *reinterpret_cast<UObject**>(list.Data + static_cast<size_t>(i) * DialogSpeaker_Size + DialogSpeaker_Actor);
        if (a && (!eb.IsLiveObject(a) || !eb.IsA(a, "Pawn"))) a = nullptr;
    }
}

static struct { UObject* op = nullptr; int32_t index = -1; double ms = 0; int tries = 0; } s_debriefStart;
void PortScenes::DebriefStartedLE2(void* op, double now) {
    if (UObject* conv = Field<UObject*>(op, StartConversation_Conv); conv && EngineBridge::Get().IsLiveObject(conv)) DebriefForgetSpeakers(conv);
    s_debriefStart.op = static_cast<UObject*>(op);
    s_debriefStart.index = Field<int32_t>(op, Object_Index);
    s_debriefStart.ms = now;
    s_debriefStart.tries = 1;
}

// v0.21.309 (E203-1): three builds started this talk 'OK' and it never ran. While the host's goes on, it is tried again up to three times, 1.5 s apart, and
// each time what the game's start asks for is written down: the stage and owner of the op, then speaker, listener, owner and player of the first line
// (exe+0xa2f910 stops without one of them), and the talk the world runs already (exe+0xb0c9b0)
void PortScenes::DebriefRetryLE2(double now) {
    auto& d = s_debriefStart;
    if (!d.op) return;
    EngineBridge& eb = EngineBridge::Get();
    if (!eb.IsLiveAt(d.op, d.index) || eb.IsPendingKill(d.op) || !PortTalk::Get().HostTalkActive()) { d.op = nullptr; return; }
    UObject* conv = Field<UObject*>(d.op, StartConversation_Conv);
    if (!conv || !eb.IsLiveObject(conv)) { d.op = nullptr; return; }
    PortGame::ConvState c;
    const bool any = PortGame::ReadConversation(c) && c.active && !c.ended;
    if (any && c.conv == conv) { Log("PortScenes: the debriefing's talk runs here (start " + std::to_string(d.tries) + ")"); d.op = nullptr; return; }
    if (now - d.ms < 1500.0) return;
    auto who = [&](UObject* a) { return !a ? std::string("none") : !eb.IsLiveObject(a) ? std::string("not live") : eb.NameWithNumber(a); };
    std::string tags;
    auto& list = Field<TArray<uint8_t>>(conv, Conversation_SpeakerList);
    for (int i = 0; list.Data && i < list.Count && i < 16; ++i) {
        const uint8_t* e = list.Data + static_cast<size_t>(i) * DialogSpeaker_Size;
        tags += " " + eb.FNameToString(*reinterpret_cast<const FNameRaw*>(e)) + "=" + who(*reinterpret_cast<UObject* const*>(e + DialogSpeaker_Actor));
    }
    char b[160];
    snprintf(b, sizeof b, "op flags %08x and %08x, run %d times; talk flags %08x, state %08x, entry %d", Field<uint32_t>(d.op, SeqOp_Flags), Field<uint32_t>(d.op, StartConversation_Flags),
             Field<int32_t>(d.op, SeqOp_ActivateCount), Field<uint32_t>(conv, Conversation_Flags38C), Field<uint32_t>(conv, Conversation_State354), Field<int32_t>(conv, Conversation_CurrentEntry));
    Log("PortScenes: the debriefing's talk doesn't run here after start " + std::to_string(d.tries) + ": stage " + who(Field<UObject*>(d.op, StartConversation_Stage)) + ", op's owner " +
        who(Field<UObject*>(d.op, StartConversation_Owner)) + "; speaker " + who(Field<UObject*>(conv, Conversation_Speaker)) + ", listener " + who(Field<UObject*>(conv, Conversation_Listener)) +
        ", owner " + who(Field<UObject*>(conv, Conversation_Owner)) + ", player " + who(Field<UObject*>(conv, Conversation_Player)) + "; tags" + tags + "; another talk " +
        (any ? eb.NameWithNumber(c.conv) + (c.ambient ? " (ambient)" : "") : std::string("none")) + "; " + b);
    if ((any && !c.ambient) || d.tries >= 4 || !m_hubWatch.active) { d.op = nullptr; return; }
    ++d.tries; d.ms = now;
    m_hubWatch.quietSinceMs = 0;   // our squadmate stays let go meanwhile
    DebriefForgetSpeakers(conv);
    const std::string prime = PortTalk::Get().PrimeStartLE2(d.op, now);
    Parms::ForceActivateInput f{ 0 };
    const bool ok = eb.Call(d.op, "ForceActivateInput", "SequenceOp", &f);
    Log("PortScenes: the debriefing's talk is started again" + prime + ": " + (ok ? "OK" : "FAILED"));
}

// v0.21.308 (E203-1, 000217: the talk was started here and never ran): the game drops a talk without a word when the speaker of its first line isn't
// there (MassEffect2.exe+0xa22f60, 'speaker was NULL so stopped conversation'); Miranda's level is loaded by the host's story only. The levels of
// squadmates the host shows are shown here, and the talk waits up to 8 s for all of its speakers.
bool PortScenes::DebriefWaitsLE2(void* opv, double age, double now) {
    EngineBridge& eb = EngineBridge::Get();
    UObject* op = static_cast<UObject*>(opv);
    if (!m_debriefHere) { m_debriefHere = true; m_debriefSeenMs = now; m_debriefEpoch = eb.WorldEpoch(); }   // v0.21.311
    UObject* conv = Field<UObject*>(op, StartConversation_Conv);
    if (!conv || !eb.IsLiveObject(conv) || !eb.IsA(conv, "BioConversation")) return false;
    std::string missing;
    auto& list = Field<TArray<uint8_t>>(conv, Conversation_SpeakerList);
    for (int i = 0; list.Data && i < list.Count && i < 16; ++i) {
        const std::string tag = eb.FNameToString(*reinterpret_cast<const FNameRaw*>(list.Data + static_cast<size_t>(i) * DialogSpeaker_Size));
        // v0.21.309 (000223: no wait; the CIC has an SFXPointOfInterest tagged hench_vixen): a pawn with that tag, as on the host
        if (!tag.empty() && tag != "None" && !DebriefPawn(tag, now)) missing += (missing.empty() ? "" : ", ") + tag;
    }
    static double s_saidMs = 0, s_askMs = 0, s_fromMs = 0, s_checkMs = 0;
    if (now - s_checkMs > 2000.0) { s_fromMs = now; s_saidMs = 0; }   // a new wait
    s_checkMs = now;
    if (missing.empty()) {
        if (s_saidMs > 0) Log("PortScenes: the debriefing's speakers are all here, " + std::to_string(static_cast<int>(age)) + " ms after its start came");
        s_saidMs = 0;
        return false;
    }
    if (s_saidMs <= 0 || now - s_saidMs > 5000.0) { s_saidMs = now; Log("PortScenes: the debriefing waits for its speaker(s) " + missing); }
    if (now - s_askMs > 1000.0) {
        s_askMs = now;
        std::vector<std::string> pkgs;
        UObject* wi = eb.WorldInfo();
        if (!wi) return false;
        auto& levels = Field<TArray<UObject*>>(wi, WorldInfo_StreamingLevels);
        for (int i = 0; levels.Data && i < levels.Count && i < 1024; ++i) {
            UObject* ls = levels.Data[i];
            if (!ls || !eb.IsLiveObject(ls)) continue;
            const uint32_t f = Field<uint32_t>(ls, LevelStreaming_Flags);
            if ((f & LevelStreaming_bShouldBeVisible) && (f & LevelStreaming_bShouldBeLoaded)) continue;
            const std::string pkg = eb.FNameToString(Field<FNameRaw>(ls, LevelStreaming_PackageName));
            std::string lower = pkg;
            for (char& c : lower) c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
            int32_t host[3] = {};
            if (lower.rfind("bioh_", 0) == 0 && StateNet::PeerValue(kSlotHost, "stream." + lower, StateNet::Field::Custom, host) && (host[0] & 2)) pkgs.push_back(pkg);
        }
        for (const std::string& pkg : pkgs)
            if (PortSquad::Get().ShowLevel(pkg, "the host shows it for the debriefing", now) && std::find(m_debriefMates.begin(), m_debriefMates.end(), pkg) == m_debriefMates.end()) {
                m_debriefMates.push_back(pkg);
                m_debriefSeenMs = now; m_debriefEpoch = eb.WorldEpoch();
            }
    }
    if (now - s_fromMs < 8000.0 && age < 11000.0) return true;   // our squadmate is let go within kOpStartTtlMs after this
    Log("PortScenes: the debriefing starts here without " + missing);
    s_saidMs = 0;
    return false;
}

// v0.21.310 (000228: EDI's globe in the comm room, SFXPawn_EDI_3 of BioD_Nor_104Comm, shown on the host before the talk, hidden here all through it):
// while the debriefing runs, she is shown or hidden as on the host; hidden again after it if we showed her
static void DebriefEdiLE2(double now, bool over) {
    static UObject* s_edi = nullptr;
    static int32_t s_index = -1;
    static double s_ms = 0;
    EngineBridge& eb = EngineBridge::Get();
    auto hide = [&](APawn* p, bool hidden) {
        Parms::SetHidden sh{ hidden ? 1u : 0u };
        const bool ok = eb.Call(p, "SetHidden", "Actor", &sh);
        Log("PortScenes: the debriefing: " + eb.FullPath(p, 4) + (hidden ? " hidden" : " shown") + (over ? " again" : ", as on the host") + ": " + (ok ? "OK" : "FAILED"));
    };
    if (over) {
        if (s_edi && eb.IsLiveAt(s_edi, s_index) && !eb.IsPendingKill(s_edi) && Field<UObject*>(s_edi, Actor_WorldInfo) == eb.WorldInfo()) hide(static_cast<APawn*>(s_edi), true);
        s_edi = nullptr;
        return;
    }
    if (now - s_ms < 300.0) return;
    s_ms = now;
    for (const auto& [pawn, id] : PortCombat::Get().IdCache()) {
        if (!pawn || !eb.IsLiveObject(pawn) || eb.IsPendingKill(pawn) || !eb.IsA(pawn, "SFXPawn_EDI") || eb.FullPath(pawn, 6).rfind("BioD_Nor_104Comm.", 0) != 0) continue;
        char name[24];
        snprintf(name, sizeof name, "pawn#%08x", id);
        int32_t host[3] = {};
        if (!StateNet::PeerValue(kSlotHost, name, StateNet::Field::Hidden, host)) continue;
        const bool here = (Field<uint32_t>(pawn, Actor_HiddenFlags) & Actor_bHidden) != 0;
        if (here == (host[0] != 0)) continue;
        hide(pawn, host[0] != 0);
        s_edi = host[0] ? nullptr : static_cast<UObject*>(pawn);
        s_index = Field<int32_t>(pawn, Object_Index);
    }
}

// v0.21.338 (E357-1, RUNT2 000357: a client on the crew deck got the start of the briefing in the CIC, whose level its game doesn't have there, so it
// waited for that level for good and saw only the vote box; the user, 26 Oct: a player watches the host's scenes however far away). The talk's level and
// every Normandy or squadmate level the host shows and we don't are shown here; the talk waits for them up to 6 s. Our own deck stays shown (our
// squadmate is left standing on it), and the borrowed levels go again once we are back on our spot (FarTalkTickLE2).
bool PortScenes::FarTalkWaitsLE2(PendingStart& ps, double now) {
    EngineBridge& eb = EngineBridge::Get();
    const size_t dot = ps.path.find('.');
    if (dot == std::string::npos || !PortTalk::Get().HostTalkActive()) return false;
    const std::string pkg = ps.path.substr(0, dot);
    const int st = eb.StreamingLevelState(pkg);
    if (!ps.roomWaited && st != 0 && st != 1) return false;   // here already, or no such level
    // v0.21.340 (E4724-1, RUNT 004724, RUNT2 000381): after a comm-room talk our own deck was let go as we took our squadmate back, and it fell
    // through the floor. Until that way back is safe only the CIC's mission briefing is brought to a player on another deck; others as up to .337
    if (ps.path.find(".Handle_Crit_Mission_Launch.") == std::string::npos) {
        static uint32_t s_told = 0;
        if (s_told != ps.hash) {
            s_told = ps.hash;
            Log("PortScenes: the host's talk " + ps.path + " is on another deck and no mission briefing: its levels aren't shown here");
        }
        return false;
    }
    if (now - ps.arrivedMs > 60000.0) return false;
    UObject* wi = eb.WorldInfo();
    if (!wi) return false;
    const uint32_t both = LevelStreaming_bShouldBeLoaded | LevelStreaming_bShouldBeVisible;
    const bool first = m_farEpoch != eb.WorldEpoch() || (m_farOwn.empty() && m_farRoom.empty());
    if (first) {
        m_farOwn.clear();
        m_farRoom.clear();
        m_farEpoch = eb.WorldEpoch();
        APawn* me = PortSquad::Get().PossessedPawn();
        if (!me) me = eb.PlayerPawn();
        m_farSpot = me ? eb.Location(me) : FVector{};
    }
    m_farSeenMs = now;
    const bool ask = first || now - ps.roomAskMs > 1000.0;
    std::vector<std::string> want;
    std::string missing;
    auto& levels = Field<TArray<UObject*>>(wi, WorldInfo_StreamingLevels);
    for (int i = 0; levels.Data && i < levels.Count && i < 1024; ++i) {
        UObject* ls = levels.Data[i];
        if (!ls || !eb.IsLiveObject(ls)) continue;
        const std::string name = eb.FNameToString(Field<FNameRaw>(ls, LevelStreaming_PackageName));
        const uint32_t f = Field<uint32_t>(ls, LevelStreaming_Flags);
        if (first && (f & both) == both) m_farOwn.push_back(name);
        if (f & LevelStreaming_bIsVisible) continue;
        std::string lower = name;
        for (char& c : lower) c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
        int32_t host[3] = {};
        const bool talk = _stricmp(name.c_str(), pkg.c_str()) == 0;
        const bool room = (lower.rfind("bioa_nor", 0) == 0 || lower.rfind("biod_nor", 0) == 0 || lower.rfind("bioh_", 0) == 0) &&
                          StateNet::PeerValue(kSlotHost, "stream." + lower, StateNet::Field::Custom, host) && (host[0] & 2);
        if (!talk && !room) continue;
        missing += (missing.empty() ? "" : ", ") + name;
        if (ask) want.push_back(name);
    }
    if (ask) ps.roomAskMs = now;
    for (const std::string& name : want)
        if (PortSquad::Get().ShowLevel(name, "the host's talk " + ps.path + " runs there and is due here", now) &&
            std::find(m_farOwn.begin(), m_farOwn.end(), name) == m_farOwn.end() && std::find(m_farRoom.begin(), m_farRoom.end(), name) == m_farRoom.end())
            m_farRoom.push_back(name);
    ps.roomWaited = true;
    if (!missing.empty() && (now - ps.arrivedMs < 6000.0 || eb.StreamingLevelState(pkg) != 2)) return true;
    Log("PortScenes: the host's talk " + ps.path + " on another deck: its levels " + (missing.empty() ? "are all here" : "are here but for " + missing) + ", " +
        std::to_string(static_cast<int>(now - ps.arrivedMs)) + " ms after the talk came (" + std::to_string(m_farRoom.size()) + " shown for it)");
    ps.roomWaited = false;
    ps.arrivedMs = now;   // the times below (our squadmate let go, the start) count from here
    return false;
}

void PortScenes::FarTalkTickLE2(double now) {
    if (m_farRoom.empty() && m_farOwn.empty()) return;
    EngineBridge& eb = EngineBridge::Get();
    auto forget = [&]() { m_farRoom.clear(); m_farOwn.clear(); };
    if (m_farEpoch != eb.WorldEpoch()) { forget(); return; }
    // v0.21.340 (RUNT 004729): the briefing led into the Collectors' attack, and for 10 s this showed our deck and the watch of the attack hid it again.
    // From there on the watch has the levels: it puts ours back when it ends
    if (JokerWatchLE2::Watching()) {
        Log("PortScenes: we watch the host play Joker now: the levels of the host's talk on another deck are left to that");
        forget();
        return;
    }
    if (now - m_farKeepMs > 1000.0) {   // our deck, which the game may take away while Shepard, on the other one, is our pawn
        m_farKeepMs = now;
        for (const std::string& own : m_farOwn)
            if (eb.StreamingLevelState(own) != 2) PortSquad::Get().ShowLevel(own, "our squadmate stands on this deck while we watch the host's talk", now);
    }
    if (HubWatching() || PortTalk::Get().HostTalkActive()) { m_farSeenMs = now; return; }
    const double over = now - m_farSeenMs;
    APawn* me = PortSquad::Get().PossessedPawn();
    if (over < 3000.0 || (!me && over < 20000.0)) return;   // until our squadmate is ours again
    if (!me) me = eb.PlayerPawn();
    const float away = me ? (eb.Location(me) - m_farSpot).Size() : 1e9f;
    if (away > 1500.0f) {
        Log("PortScenes: the host's talk is over and we are " + std::to_string(static_cast<int>(away)) + " units from where we were: the levels shown for it are left to the game");
        forget();
        return;
    }
    UObject* wi = eb.WorldInfo();
    if (!wi || !eb.PC()) return;
    auto& levels = Field<TArray<UObject*>>(wi, WorldInfo_StreamingLevels);
    for (int i = 0; levels.Data && i < levels.Count && i < 1024; ++i) {
        UObject* ls = levels.Data[i];
        if (!ls || !eb.IsLiveObject(ls)) continue;
        const FNameRaw raw = Field<FNameRaw>(ls, LevelStreaming_PackageName);
        const std::string name = eb.FNameToString(raw);
        if (std::find(m_farRoom.begin(), m_farRoom.end(), name) == m_farRoom.end()) continue;
        bool claimed = false;   // a player's squadmate stays
        for (uint8_t s = 1; s < kMaxPlayers; ++s)
            if (APawn* p = PortSquad::Get().FindCompanion(PortSquad::Get().ClaimOf(s)); p && eb.FullPath(p, 6).rfind(name + ".", 0) == 0) claimed = true;
        if (claimed) continue;
        Parms::UpdateLevelStreaming u{ raw, 0u, 0u, 0u };
        const bool ok = eb.Call(eb.PC(), "ClientUpdateLevelStreamingStatus", "PlayerController", &u);
        Log("PortScenes: the host's talk is over: " + name + ", shown here for it, goes again: " + (ok ? "OK" : "FAILED"));
    }
    forget();
}

void PortScenes::DebriefTickLE2(double now) {
    if (m_debriefPkg.empty() && m_debriefMates.empty() && !m_debriefHere) return;
    EngineBridge& eb = EngineBridge::Get();
    if (m_debriefEpoch != eb.WorldEpoch()) { m_debriefPkg.clear(); m_debriefMates.clear(); m_debriefHere = false; return; }
    PortGame::ConvState c;
    if (PortTalk::Get().HostTalkActive() || (PortGame::ReadConversation(c) && c.active && !c.ended && !c.ambient)) {
        m_debriefSeenMs = now;
        if (DebriefHereLE2()) DebriefEdiLE2(now, false);   // v0.21.310
        return;
    }
    if (now - m_debriefSeenMs < 3000.0) return;
    DebriefEdiLE2(now, true);
    m_debriefHere = false;
    std::vector<std::string> gone;
    if (!m_debriefPkg.empty()) gone.push_back(m_debriefPkg);
    for (const std::string& mate : m_debriefMates) {   // v0.21.308: a player's squadmate stays
        bool claimed = false;
        for (uint8_t s = 1; s < kMaxPlayers; ++s)
            if (APawn* p = PortSquad::Get().FindCompanion(PortSquad::Get().ClaimOf(s)); p && eb.FullPath(p, 6).rfind(mate + ".", 0) == 0) claimed = true;
        if (!claimed) gone.push_back(mate);
    }
    m_debriefPkg.clear();
    m_debriefMates.clear();
    UObject* wi = eb.WorldInfo();
    if (!wi || !eb.PC()) return;
    auto& levels = Field<TArray<UObject*>>(wi, WorldInfo_StreamingLevels);
    for (int i = 0; levels.Data && i < levels.Count && i < 1024; ++i) {
        UObject* ls = levels.Data[i];
        if (!ls || !eb.IsLiveObject(ls)) continue;
        const std::string pkg = eb.FNameToString(Field<FNameRaw>(ls, LevelStreaming_PackageName));
        if (std::none_of(gone.begin(), gone.end(), [&](const std::string& g) { return _stricmp(g.c_str(), pkg.c_str()) == 0; })) continue;
        Parms::UpdateLevelStreaming u{ Field<FNameRaw>(ls, LevelStreaming_PackageName), 0u, 0u, 0u };
        const bool ok = eb.Call(eb.PC(), "ClientUpdateLevelStreamingStatus", "PlayerController", &u);
        Log("PortScenes: the debriefing is over: " + pkg + ", shown here for it, goes again: " + (ok ? "OK" : "FAILED"));
    }
}
#endif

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
#if ME_GAME == 1
        if (talking) {   // v0.21.291 (me1-qa 003561): our hub talk is the live one even when it went to nobody at the start
            NoteLiveTalk(t.op, t.input, 0, 0, now);
            if (m_liveTalk.op == t.op) { m_liveTalk.hub = true; m_liveTalk.askedBy = t.askedBy; }
        }
#endif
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
#if ME_GAME == 1
            NoteLiveTalk(t.op, t.input, t.sentMask, fresh, now);   // v0.21.289: the players it is for get it again after a reload
#endif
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
#if ME_GAME == 1
    // v0.21.413 (E4621-1, RUNT 004621: Kirrahe's talk, Kaidan lent 57 s into it): the talk's stage had put our Shepard on the host's spot long before;
    // turned to face our squadmate beside him, he showed the camera his back. Where the stage has him right, he stays as it placed him
    if (PortSquad::OnTalkStage(shepard)) {
        const float off = (eb.Location(shepard) - hostAt).Size2D();
        Log("PortScenes: our squadmate is lent, and the talk has our Shepard on its stage, " + std::to_string(static_cast<int>(off)) + " units from the host's: " +
            (off < 150.0f ? "he stays as it placed him" : "he is put there"));
        if (off < 150.0f) return;
    }
#endif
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
#if ME_GAME == 2
    if (m_hubWatch.active && JokerWatchLE2::Watching()) {   // v0.21.320 (E283-1): the watch of the attack has our Shepard copy from here on
        m_hubWatch = HubWatch{};
        Log("PortScenes: the host's hub scene is over here: we watch the attack now");
    }
#endif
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
#if ME_GAME == 1
        // v0.21.302 (the drop to Eden Prime moves us 114404 units): a story teleport took us elsewhere (a mission): we stay there
        if (moved > 30000.0f || eb.InMission()) {
            back = "; the story moved us on meanwhile (" + std::to_string(static_cast<int>(moved)) + " units): we stay here";
        } else
#endif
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
#if ME_GAME == 1
    const bool notPlayer = b.actorClass.rfind("SFXPawn_Player", 0) != 0;   // v0.21.294: the host's actor is no player pawn
#endif
    UObject* nearest = nullptr;
    float best = 1500.0f;
    ClassScan ofClass(cls ? cls : eb.FindClass("Actor"));   // v0.21.364
    for (int i = 0; i < objs->Count; ++i) {
        UObject* o = objs->Data[i];
        if (!o || !ofClass.Is(o) || eb.IsPendingKill(o)) continue;
        if (Field<UObject*>(o, Actor_WorldInfo) != eb.WorldInfo()) continue;
        if (std::find(used.begin(), used.end(), o) != used.end()) continue;
#if ME_GAME == 1
        // v0.21.294 (me1-qa 003579: a client that came into the host's world during the river ambush bound RedShirt_=BioPawn_10 (its
        // Kaidan) and Kaiden_=SFXPawn_Player_3 (its Shepard, the scene's player group too): Kaidan's part was skipped, Jenkins was
        // missing): a squadmate the host named is our copy of that squadmate; no other squadmate, and no player pawn for a non-player
        if (eb.IsA(o, "BioPawn")) {
            const uint8_t id = PortSquad::Get().Identify(static_cast<APawn*>(o));
            if (b.squadId && id == b.squadId) { if (dist) *dist = 0.0f; return o; }
            if (id) continue;
        }
        if (b.squadId) continue;
        if (notPlayer && (o == eb.PlayerPawn() || eb.IsA(o, "SFXPawn_Player"))) continue;
#endif
        if (eb.NameWithNumber(o) == leaf && eb.FullPath(o, 12) == b.actorPath) { if (dist) *dist = 0.0f; return o; }
        if (!cls) continue;
        const float d = (eb.Location(static_cast<AActor*>(o)) - b.pos).Size();
        if (d < best) { best = d; nearest = o; }
    }
    if (nearest && dist) *dist = best;
    return nearest;
}

#if ME_GAME == 1
// v0.21.394 (L10): a talk's Owner that only its "player activated" event writes is empty on a client, which starts the op itself
static std::string FillTalkOwner(UObject* op) {
    EngineBridge& eb = EngineBridge::Get();
    UClass* objVar = eb.FindClass("SeqVar_Object");
    UObject* seq = Field<UObject*>(op, SeqObj_ParentSequence);
    if (!objVar || !seq || !eb.IsLiveObject(seq)) return "";
    auto plainVar = [&](UObject* o, const char* desc) -> UObject* {
        auto& links = Field<TArray<uint8_t>>(o, SeqOp_VariableLinks);
        for (int l = 0; links.Data && l < std::min(links.Count, 24); ++l) {
            uint8_t* link = links.Data + static_cast<size_t>(l) * SeqVarLink_Stride;
            if (EngineBridge::FStringToUtf8(Field<FStringRaw>(link, SeqVarLink_LinkDesc)) != desc) continue;
            auto& vars = Field<TArray<UObject*>>(link, SeqVarLink_LinkedVariables);
            UObject* v = vars.Data && vars.Count == 1 ? vars.Data[0] : nullptr;
            return v && eb.IsLiveObject(v) && eb.IsA(v, objVar) && !eb.IsA(v, "SeqVar_ObjectList") && !eb.IsA(v, "SeqVar_Player") ? v : nullptr;
        }
        return nullptr;
    };
    UObject* var = plainVar(op, "Owner");
    if (!var || Field<UObject*>(var, SeqVarObject_ObjValue)) return "";
    UObject* who = nullptr;
    auto& objs = Field<TArray<UObject*>>(seq, Sequence_SequenceObjects);
    for (int i = 0; objs.Data && i < std::min(objs.Count, 4096); ++i) {
        UObject* e = objs.Data[i];
        if (!e || !eb.IsLiveObject(e) || !eb.IsA(e, "BioSeqEvt_OnPlayerActivate") || plainVar(e, "Pawn Activated") != var) continue;
        UObject* a = Field<UObject*>(e, SeqEvent_Originator);
        if (!a || !eb.IsLiveObject(a) || eb.IsPendingKill(a) || !eb.IsA(a, "Actor")) continue;
        if (who && who != a) return "; its speaker is empty here, and its events name more than one";
        who = a;
    }
    if (!who) return "; its speaker is empty here";
    Field<UObject*>(var, SeqVarObject_ObjValue) = who;
    return "; its speaker was empty here: " + eb.NameWithNumber(who) + " put in";
}

// v0.21.419 (E337-1, RUNT2 000337: Nihlus showed the client his back in the comm room; Pressly too, E4624-1): before some talks the level takes a
// person out of the action station he stands at (BioSeqAct_LeaveActionStation; BIOA_NOR10_04_DS1.txt #463 "Yank Nihlus out of AS for dialog"). A
// client that starts the talk op itself never ran that. Only for people the talk's own sequence has such an op for: others belong at their station.
static std::string LeaveTalkStations(UObject* op) {
    EngineBridge& eb = EngineBridge::Get();
    UClass* cls = eb.FindClass("BioSeqAct_LeaveActionStation");
    UObject* seq = Field<UObject*>(op, SeqObj_ParentSequence);
    if (!cls || !seq || !eb.IsLiveObject(seq)) return "";
    std::string out;
    auto& objs = Field<TArray<UObject*>>(seq, Sequence_SequenceObjects);
    for (int i = 0; objs.Data && i < std::min(objs.Count, 4096); ++i) {
        UObject* o = objs.Data[i];
        if (!o || !eb.IsLiveObject(o) || !eb.IsA(o, cls)) continue;
        auto& links = Field<TArray<uint8_t>>(o, SeqOp_VariableLinks);
        for (int l = 0; links.Data && l < std::min(links.Count, 24); ++l) {
            uint8_t* link = links.Data + static_cast<size_t>(l) * SeqVarLink_Stride;
            if (EngineBridge::FStringToUtf8(Field<FStringRaw>(link, SeqVarLink_LinkDesc)) != "Pawn") continue;
            auto& vars = Field<TArray<UObject*>>(link, SeqVarLink_LinkedVariables);
            UObject* v = vars.Data && vars.Count == 1 ? vars.Data[0] : nullptr;
            if (!v || !eb.IsLiveObject(v) || !eb.IsA(v, "SeqVar_Object") || eb.IsA(v, "SeqVar_ObjectList") || eb.IsA(v, "SeqVar_Player")) continue;
            UObject* a = Field<UObject*>(v, SeqVarObject_ObjValue);
            if (!a || !eb.IsLiveObject(a) || eb.IsPendingKill(a) || !eb.IsA(a, "BioPawn") || eb.IsA(a, "SFXPawn_Player")) continue;
            APawn* p = static_cast<APawn*>(a);
            if (p == PortSquad::Get().PossessedPawn() || !PortGame::InActionStation(p)) continue;
            const int how = Field<uint8_t>(o, LeaveStation_ExitMethod);
            if (how < 1 || how > 3) continue;
            out += "; " + eb.NameWithNumber(p) + (PortGame::LeaveActionStation(p, how) ? " asked out of its action station first (as " : " NOT asked out of its action station (as ") + eb.NameWithNumber(o) + ")";
        }
    }
    return out;
}

// v0.21.398 (E4468-1, 004468): the level's own chain says who stands where on the talk's stage (BioSeqAct_OverrideStagePlacement) just before the
// talk; a client that starts the talk op itself never ran that, and its camera showed the wrong person. The nearest one before the talk, for the
// talk's own stage and only if there is exactly one: its script is called by itself, so nothing after it runs.
static std::string PlaceTalkStage(UObject* op) {
    EngineBridge& eb = EngineBridge::Get();
    UClass* cls = eb.FindClass("BioSeqAct_OverrideStagePlacement");
    UClass* talk = eb.FindClass("BioSeqAct_StartConversation");
    UObject* seq = Field<UObject*>(op, SeqObj_ParentSequence);
    if (!cls || !talk || !seq || !eb.IsLiveObject(seq)) return "";
    auto stageOf = [&](UObject* o) -> UObject* {
        auto& links = Field<TArray<uint8_t>>(o, SeqOp_VariableLinks);
        for (int l = 0; links.Data && l < std::min(links.Count, 24); ++l) {
            uint8_t* link = links.Data + static_cast<size_t>(l) * SeqVarLink_Stride;
            if (EngineBridge::FStringToUtf8(Field<FStringRaw>(link, SeqVarLink_LinkDesc)) != "Stage") continue;
            auto& vars = Field<TArray<UObject*>>(link, SeqVarLink_LinkedVariables);
            UObject* v = vars.Data && vars.Count == 1 ? vars.Data[0] : nullptr;
            UObject* s = v && eb.IsLiveObject(v) && eb.IsA(v, "SeqVar_Object") && !eb.IsA(v, "SeqVar_ObjectList") && !eb.IsA(v, "SeqVar_Player")
                             ? Field<UObject*>(v, SeqVarObject_ObjValue) : nullptr;
            return s && eb.IsLiveObject(s) && !eb.IsPendingKill(s) && eb.IsA(s, "BioStage") ? s : nullptr;
        }
        return nullptr;
    };
    UObject* stage = stageOf(op);
    if (!stage) return "";
    auto& objs = Field<TArray<UObject*>>(seq, Sequence_SequenceObjects);
    std::vector<UObject*> level{ op }, seen{ op }, found;
    for (int depth = 0; depth < 3 && !level.empty() && found.empty(); ++depth) {
        std::vector<UObject*> before;
        for (int i = 0; objs.Data && i < std::min(objs.Count, 4096); ++i) {
            UObject* o = objs.Data[i];
            if (!o || !eb.IsLiveObject(o) || !eb.IsA(o, "SequenceOp") || std::find(seen.begin(), seen.end(), o) != seen.end()) continue;
            bool leads = false;
            auto& outs = Field<TArray<uint8_t>>(o, SeqOp_OutputLinks);
            for (int k = 0; !leads && outs.Data && k < std::min(outs.Count, 32); ++k) {
                auto& to = Field<TArray<uint8_t>>(outs.Data + static_cast<size_t>(k) * SeqOutputLink_Stride, SeqOutputLink_Links);
                for (int j = 0; !leads && to.Data && j < std::min(to.Count, 64); ++j) {
                    UObject* t = Field<UObject*>(to.Data + static_cast<size_t>(j) * SeqOutputInputLink_Stride, SeqOutputInputLink_LinkedOp);
                    leads = t && std::find(level.begin(), level.end(), t) != level.end();
                }
            }
            if (!leads) continue;
            seen.push_back(o);
            if (eb.IsA(o, cls)) { if (stageOf(o) == stage) found.push_back(o); }
            else if (!eb.IsA(o, talk)) before.push_back(o);
        }
        level.swap(before);
    }
    if (found.empty()) return "";
    if (found.size() > 1) return "; " + std::to_string(found.size()) + " stage placements lead to it: none taken";
    UObject* place = found[0];
    eb.Call(place, "PublishLinkedVariableValues", "SequenceOp", nullptr);
    if (Field<UObject*>(place, OverrideStage_Stage) != stage) return "; its stage placement " + eb.NameWithNumber(place) + " has no stage here: not run";
    const bool ok = eb.Call(place, "Activated", "BioSeqAct_OverrideStagePlacement", nullptr);
    std::string who;
    for (int n = 0; n < BioStage_PlacementOverrideCount; ++n) {
        UObject* a = Field<UObject*>(stage, BioStage_PlacementOverride + static_cast<size_t>(n) * sizeof(void*));
        if (a && eb.IsLiveObject(a)) who += " " + std::to_string(n) + "=" + eb.NameWithNumber(a);
    }
    return "; its stage placement " + eb.NameWithNumber(place) + (ok ? " run first:" : " FAILED:") + (who.empty() ? " nobody" : who);
}
#endif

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
            // v0.21.364 (me1-qa 004220: 511 ms in one frame as Eden Prime's ambush began: 6 groups, 21 walks over every object): nothing is nearer than this
            if (pickActor && pickDist <= 0.0f) break;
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
#if ME_GAME == 2
        // v0.21.295 (E156-1, 000158): one variable can hang on two links. CollectArrive_Part2's HMM_Joker_ and Lighting share the one that finds
        // Joker; filled with him, it was filled again for Lighting with the nearest other pawn, a hidden woman of the crew
        for (size_t k = open.size(); k-- > 0;) if (*open[k].val == pickActor) open.erase(open.begin() + static_cast<std::ptrdiff_t>(k));
#endif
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
    bool guard = mine != nullptr;
#if ME_GAME == 2
    guard = guard || (net.IsActive() && net.IsClient() && eb.InGame() && !eb.InMission());   // v0.21.279: the Normandy's Joker section only (JokerSwitchSkipped)
#endif
    PortHooks::g_guardPC.store(guard ? static_cast<const void*>(eb.PC()) : nullptr);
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
                                                              "SFXSeqAct_ExplodingPlaceable",
    // v0.21.153 (me2-qa 003321, N7Mmnt4: the client's own copy of Level_Event_Countdown ran out with the host's and its BioSeqAct_KillPawn,
    // a host-only class, ran with its script: the client failed the mission itself and reloaded on its own, an 11 s stall, its enemies
    // hidden after): ME2's KillPawn (Activated calls Pawn.Died, SFXGame #16347) is the host's in a mission, as the damage ops; the host's
    // kills reach us as its deaths, a failure as the host's load
                                                              GameInfo::kGameId == 2 ? "BioSeqAct_KillPawn" : nullptr,
    // v0.21.276 (F4395-1): its script puts our PC's pawn into a cover slot; while that is the squadmate we play, the slot is Shepard's
                                                              GameInfo::kGameId == 2 ? "SFXSeqAct_ForcePlayerIntoCover" : nullptr };
    const bool session = net.IsActive() && net.IsClient() && net.IsHandshaken() && eb.InGame();
    for (int i = 0; i < PortHooks::kSkipOpClasses; ++i) {
        const bool skip = session && kSkip[i] && (i == 2 || eb.InMission()) && (i != 5 || mine);   // v0.21.153: KillPawn not in a stored-squad drive (our own Hammerhead's kill volumes)
        PortHooks::g_skipOpClass[i].store(skip ? static_cast<const void*>(eb.FindClass(kSkip[i])) : nullptr);
    }
    // v0.21.169 (ME2, me2-qa 003402/003406/003407: on BioP_EndGm1 the client's own answer to the SEQ_DEBUG_SetDefaultVariables box ran
    // its 45 BioSeqAct_PMExecuteTransition ops; the plot change restreamed the hench levels under the squadmate we play and the client
    // crashed at +0xbe3e7a within ms, three times; 003408, the client never answering, took the host's plot through PortPlot and ran)
    // v0.21.170 (me2-qa 003411: .169's skip never fired on BioP_EndGm1): in or out of a mission (a debug set-up is never a client's)
    {
        const void* dbg = GameInfo::kGameId == 2 && session ? static_cast<const void*>(eb.FindClass("BioSeqAct_PMExecuteTransition")) : nullptr;
        static const void* s_dbgLogged = nullptr;
        if (dbg != PortHooks::g_debugTransitionClass.load() && dbg != s_dbgLogged) {
            s_dbgLogged = dbg;
            Log(std::string("PortScenes: our own plot transitions in SEQ_DEBUG_* sequences are ") + (dbg ? "skipped here now (the host's plot reaches us)" : "no longer skipped"));
        }
        PortHooks::g_debugTransitionClass.store(dbg);
        // v0.21.171 (me2-qa 003417: with .170's transitions skipped the client still crashed 70 ms after answering box 2: the sequence's
        // FinishSequence fires its Out, Main_Sequence.Mark_Henchmen_Present, which the host already ran, and its hench changes let go of
        // the level of the squadmate we play): the debug sequence's FinishSequence is skipped too
        // SeqAct_FinishSequence is native only (no script Activated in Engine.txt), so it is stopped at its input instead: the engine
        // queues nothing into a bDisabled input link. Per world, at 2, 6 and 15 s after it settled (the P level's ops are loaded then).
        static uint64_t s_finEpoch = 0;
        static int s_finPass = 0;
        static double s_finSettledMs = 0;
        if (!dbg || !eb.WorldSettled()) { if (eb.WorldEpoch() != s_finEpoch) s_finSettledMs = 0; }
        else {
            const double nowMs = EngineBridge::NowMs();
            if (eb.WorldEpoch() != s_finEpoch) { s_finEpoch = eb.WorldEpoch(); s_finPass = 0; s_finSettledMs = nowMs; }
            static const double kAt[3] = { 2000.0, 6000.0, 15000.0 };
            // v0.21.182 (me2-qa 003470): .181 left the other debug ends on, and on BioP_EndGm2 (opened directly: its plot 2776 is
            // false, so Startup runs SetupDebugLoad) the client's SEQ_DEBUG_SetDefaultVariables then ran its own ~50 debug plot
            // transitions: its chain went on to BioD_EndGm2_410HoldTheLine's end huddle (Mission_Complete_Consiquence) and the client
            // crashed (+0xBE3E7A, EndGm1's signature). Every debug end stays off again; arriving from EndGm1 never takes the debug
            // path (PMCheckState 2776 True goes straight to the squad screen), so a direct open's missing squad screen on the client
            // is a test artefact.
            if (s_finPass < 3 && nowMs - s_finSettledMs >= kAt[s_finPass]) {
                ++s_finPass;
                UClass* fin = eb.FindClass("SeqAct_FinishSequence");
                TArray<UObject*>* objs = eb.GObjects();
                int held = 0;
                for (int i = 0; fin && objs && objs->Data && i < objs->Count; ++i) {
                    UObject* o = objs->Data[i];
                    if (!o || Field<void*>(o, Object_Class) != fin || !PortHooks::IsDebugSequenceOp(o)) continue;
                    auto& ins = Field<TArray<uint8_t>>(o, SeqOp_InputLinks);
                    for (int k = 0; ins.Data && k < std::min(ins.Count, 8); ++k) {
                        uint32_t& f = Field<uint32_t>(ins.Data + static_cast<size_t>(k) * SeqInputLink_Stride, SeqInputLink_Flags);
                        if (f & SeqInputLink_bDisabled) continue;
                        f |= SeqInputLink_bDisabled;
                        ++held;
                        Log("PortScenes: " + eb.FullPath(o, 12) + ": its input is off here (a debug sequence's end: what it leads to, "
                            "e.g. Mark_Henchmen_Present, is the host's and ran there)");
                    }
                }
                (void)held;
            }
        }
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
#if ME_GAME == 2
    // v0.21.276: the skipped script fires Success itself (SFXGameContent, Activated): what follows in the level still runs
    if (strcmp(EngineBridge::Get().Name(EngineBridge::Get().ClassOf(op)), "SFXSeqAct_ForcePlayerIntoCover") == 0) {
        auto& outs = Field<TArray<uint8_t>>(op, SeqOp_OutputLinks);
        if (outs.Data && outs.Count > 0) Field<uint32_t>(outs.Data, SeqOutputLink_Flags) |= SeqOutputLink_bHasImpulse;
    }
#endif
    if (m_skippedOpLogs >= 40) return;
    ++m_skippedOpLogs;
    EngineBridge& eb = EngineBridge::Get();
    Log(std::string("PortScenes: our own ") + eb.Name(eb.ClassOf(op)) + " " + eb.FullPath(op, 12) +
        (strstr(eb.Name(eb.ClassOf(op)), "Save") ? ": skipped here (saves are the host's; its Success output still fires)"
         : strstr(eb.Name(eb.ClassOf(op)), "ForcePlayerIntoCover") ? ": skipped here (the cover slot is Shepard's, not the squadmate's we play; its Success output fires)"
         : strstr(eb.Name(eb.ClassOf(op)), "KillPawn") ? ": skipped here (the host's run kills; its deaths and a mission failure reach us from the host)"
         : strstr(eb.Name(eb.ClassOf(op)), "Transition") ? ": skipped here (a debug sequence's plot set-up: the host ran it, its plot reaches us)"
         : strstr(eb.Name(eb.ClassOf(op)), "FinishSequence") ? ": skipped here (a debug sequence's end: what it leads to is the host's, already run there)"
                                                     : ": skipped here (the host's run deals the damage; ours would hurt our copies and be reported to the host again)"));
}

#if ME_GAME == 2
// v0.21.279 (E-CR3-1, by the dump): the Collectors on the Normandy (BioD_Nor_CR3 Main_Sequence.Possess): SeqAct_Possess_0 makes the player Joker and
// keeps the pawn it had as Saved_Shepard; SeqAct_Possess_2 possesses that one again and destroys the pawn it leaves (bKillOldPawn). A client that
// plays a squadmate keeps it through both. One that never became Joker (it joined in between, or got Shepard's copy back since) would have
// its own pawn destroyed by the second: skipped. The op's outputs fire either way.
static bool JokerSwitchSkipped(UObject* action) {
    EngineBridge& eb = EngineBridge::Get();
    if (!eb.IsA(action, "SeqAct_Possess")) return false;
    const std::string path = eb.FullPath(action, 12);
    if (path.rfind("BioD_Nor_CR3.", 0) != 0) return false;
    APawn* mine = PortSquad::Get().PossessedPawn();
    APawn* now = eb.PlayerPawn();
    const bool kills = (Field<uint32_t>(action, SeqActPossess_Flags) & SeqActPossess_bKillOldPawn) != 0;
    const bool own = now && (eb.IsA(now, "SFXPawn_Player") || PortSquad::Get().Identify(now) != 0);   // not Joker (IsPartyPawn says yes to any pawn we hold)
    const bool skip = mine || (kills && own) || JokerWatchLE2::Active();   // v0.21.285: a client that watches never becomes Joker
    Log("PortScenes: our own " + path + (kills ? " (back to Shepard)" : " (to Joker)") + ", we are " + (now ? eb.NameWithNumber(now) : std::string("no pawn")) +
        (skip ? ": skipped, we keep it" : ": runs"));
    return skip;
}
#endif

bool PortScenes::GuardPlayerOp(UObject* object, const void* parms) {
    EngineBridge& eb = EngineBridge::Get();
    UObject* action = *static_cast<UObject* const*>(parms);
    if (!action || !eb.IsLiveObject(action) || !eb.IsA(action, "SequenceAction")) return false;
#if ME_GAME == 2
    if (!eb.InMission()) return JokerSwitchSkipped(action);   // v0.21.279
#endif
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
#if ME_GAME == 1
    // v0.21.381 (G7, G11, the user's session of 27 Dec): a squad pick inside the Citadel runs SeqAct_Possess (the player takes the new Shepard), then
    // destroys the old squad. Skipped, it left our controller on a destroyed squadmate, then on nothing: no PlayerTick, and a talk's start crashed
    // (MassEffect1.exe+0xC7FC57). Every SeqAct_Possess in ME1's maps is such a swap: we hand our squadmate back and let it run.
    if (eb.IsA(action, "SeqAct_Possess")) {
        Log("PortScenes: our own " + eb.FullPath(action, 12) + " gives the player a new Shepard: it runs");
        PortSquad::Get().ReleaseForSquadSwap();
        return false;
    }
#endif
    if (m_playerGuardLogs < 40) {
        ++m_playerGuardLogs;
        Log(std::string("PortScenes: our own ") + eb.Name(eb.ClassOf(action)) + " " + eb.FullPath(action, 12) + " acts on the player (its " +
            link + " is a SeqVar_Player) = the squadmate we play (" + eb.NameWithNumber(PortSquad::Get().PossessedPawn()) +
            "), through " + eb.NameWithNumber(object) + ": skipped (it is meant for Shepard, whose copy follows the host's)");
    }
    return true;
}

#if ME_GAME == 1
// v0.21.351 (E4055-1, me1-qa 004055: in Saren's end scene on Virmire the client saw Kaidan choked in Shepard's part). Two causes: our copy of the
// scene began 1.3 s before the lend, so its PC_ group (SetObject_3 copies SeqVar_Player) got the squadmate we play; and its Kaiden_ group is the
// Instigator of the remote event that starts it (BIOA_JUG80_07_CIN #5500), for which our replay of a host event gives Shepard. The host sends the
// actors of its groups (KismetOpBind): once our copy of a mission's cutscene plays, the groups that hold Shepard's copy or the squadmate we play
// get the host's actor, or none where the host's group has none. Nothing changes when they agree.
namespace {
struct PlaySpot { APawn* pawn = nullptr; uint64_t epoch = 0; FVector at, pivot; };   // where a pawn stood before a matinee took it
PlaySpot s_playSpots[2];                                                               // [0] Shepard's copy, [1] the squadmate we play
bool CastPawn(UObject* p) {
    EngineBridge& eb = EngineBridge::Get();
    return p && eb.IsLiveObject(p) && !eb.IsPendingKill(p) && eb.IsA(p, "BioPawn");
}
bool CastInMatinee(APawn* p) {
    EngineBridge& eb = EngineBridge::Get();
    UObject* b = Field<UObject*>(p, BioPawn_Behavior);
    return b && eb.IsLiveObject(b) && eb.IsA(b, "BioPawnBehavior") && (Field<uint32_t>(b, PawnBehavior_MatineeFlags) & PawnBehavior_bInMatinee);
}
void CastPivot(APawn* p, const FVector& to) {
    const FVector& is = Field<FVector>(p, Actor_PrePivot);
    if (std::fabs(is.X - to.X) < 1.0f && std::fabs(is.Y - to.Y) < 1.0f && std::fabs(is.Z - to.Z) < 1.0f) return;
    Field<FVector>(p, Actor_PrePivot) = to;
    Parms::ForceUpdateComponents u{ 0u, 1u };
    EngineBridge::Get().Call(p, "ForceUpdateComponents", "Actor", &u);
}
void CastPhysics(APawn* p, uint8_t to) { Parms::SetPhysics ph{ to, {} }; EngineBridge::Get().Call(p, "SetPhysics", "Actor", &ph); }
void CastPlace(APawn* p, const FVector& at) { Parms::SetLocation l{ { at.X, at.Y, at.Z }, 0 }; EngineBridge::Get().Call(p, "SetLocation", "Actor", &l); }

// v0.21.374 (E4340-1, me1-qa 004316, 004340: Shepard missing from the client's picture in Virmire's scene before the bomb): the direction a scene
// gives his copy is the one the host sends, once the host's has stood still for 1.5 s at the spot his copy has here. Our own squadmate's, which
// the cast fix copied, follows our view, and our PlayerController (which takes his copy while we are lent) can turn him to it too; the scene's
// animation is relative to the actor, so any turn swings him out of the picture.
struct HostStill { FVector at; FRotator rot; double sinceMs = 0; uint64_t epoch = 0; };
HostStill s_hostStill;
int s_castTurnLogs = 0;
bool YawOff(int32_t a, int32_t b, int32_t units) { return std::abs(static_cast<int>(static_cast<int16_t>((a - b) & 0xFFFF))) > units; }
bool HostShepardRot(APawn* shep, double now, double stillMs, FRotator& rot) {
    EngineBridge& eb = EngineBridge::Get();
    FVector at;
    if (!PortSquad::Get().RecentPosition(0, at, 1000.0) || !PortSquad::Get().RecentRotation(0, rot, 1000.0)) { s_hostStill = HostStill{}; return false; }
    HostStill& h = s_hostStill;
    if (h.sinceMs <= 0 || h.epoch != eb.WorldEpoch() || (h.at - at).SizeSquared() > 25.0f || YawOff(h.rot.Yaw, rot.Yaw, 182)) h = HostStill{ at, rot, now, eb.WorldEpoch() };
    return now - h.sinceMs >= stillMs && (eb.Location(shep) - at).SizeSquared() <= 25.0f;
}
void CastTurnTick(APawn* shep, double now) {
    EngineBridge& eb = EngineBridge::Get();
    FRotator want;
    if (!HostShepardRot(shep, now, 1500.0, want)) return;
    const FRotator is = eb.Rotation(shep);
    if (!YawOff(is.Yaw, want.Yaw, 182)) return;   // 1 degree
    Parms::SetRotation sr{ { want.Pitch, want.Yaw, want.Roll }, 0 };
    eb.Call(shep, "SetRotation", "Actor", &sr);
    if (s_castTurnLogs < 60 && ++s_castTurnLogs) {
        auto deg = [](int32_t u) { return static_cast<double>(static_cast<int16_t>(u & 0xFFFF)) * 360.0 / 65536.0; };
        UObject* pc = eb.PC();
        char b[260];
        snprintf(b, sizeof b, " stood turned in our scene: yaw %.1f, the host's %.1f (our view %.1f, we drive %s, game mode %d): turned back",
                 deg(is.Yaw), deg(want.Yaw), pc ? deg(eb.Rotation(reinterpret_cast<AActor*>(pc)).Yaw) : 0.0,
                 eb.PlayerPawn() == shep ? "him" : "our squadmate", eb.CurrentGameMode());
        Log("PortScenes: " + eb.NameWithNumber(shep) + b);
    }
}
}

// v0.21.353 (E4057-1, me1-qa 004064: in Virmire's Wounded scene Shepard was drawn 88 units too low on the client, out of the picture). A matinee that
// takes a pawn sets its PrePivot.Z to minus its collision height; its end puts that back, with the pawn's anim sets (FinishAnimControl) and physics.
// Here the scene before still played as Wounded began (the host's was over by then), so its end took all of that from Shepard under the running
// scene. While a cutscene of ours that plays holds his copy, a PrePivot he had in it and lost is given back, and his anim control is begun again.
namespace {
struct CastHeld { APawn* pawn = nullptr; uint64_t epoch = 0; FVector pivot, own; bool have = false, put = false; UObject* op = nullptr; int begun = 0; };
CastHeld s_held;
}
void PortScenes::CastHoldTick(APawn* shep) {
    EngineBridge& eb = EngineBridge::Get();
    if (!CastPawn(shep)) { s_held = CastHeld{}; return; }
    if (s_held.pawn != shep || s_held.epoch != eb.WorldEpoch()) { s_held = CastHeld{}; s_held.pawn = shep; s_held.epoch = eb.WorldEpoch(); }
    UObject* holder = nullptr;
    UObject* group = nullptr;
    bool checked = false;
    for (const CastWatch& c : m_castWatch) {   // the one that began last counts
        Op* o = c.epoch == eb.WorldEpoch() ? FindOp(c.op) : nullptr;
        if (!o || o->gobjIndex != c.idx || !Alive(*o) || !(Field<uint32_t>(o->op, Interp_Flags) & Interp_bIsPlaying)) continue;
        auto& groups = Field<TArray<UObject*>>(o->op, Interp_GroupInst);
        for (int i = 0; groups.Data && i < std::min(groups.Count, 48); ++i) {
            UObject* gi = groups.Data[i];
            if (!gi || !IsValidReadPtr(gi, InterpGroupInst_GroupActor + 8) || Field<UObject*>(gi, InterpGroupInst_GroupActor) != shep) continue;
            UObject* g = Field<UObject*>(gi, InterpGroupInst_Group);
            if (!g || !eb.IsLiveObject(g) || eb.IsA(g, "InterpGroupDirector") || Field<TArray<UObject*>>(g, InterpGroup_GroupAnimSets).Count <= 0) continue;
            holder = o->op;
            group = g;
            checked = c.done;
        }
    }
    const FVector pivot = Field<FVector>(shep, Actor_PrePivot);
    if (!holder) {
        if (s_held.put && std::fabs(pivot.Z - s_held.pivot.Z) < 1.0f) {   // ours is still there: his own again
            CastPivot(shep, s_held.own);
            Log("PortScenes: " + eb.NameWithNumber(shep) + " is out of our scenes: his own PrePivot is back");
        }
        s_held.have = s_held.put = false;
        s_held.op = nullptr;
        return;
    }
    if (holder != s_held.op) { s_held.op = holder; s_held.begun = 0; }
    if (checked && !CastInMatinee(shep) && s_held.begun < 5) {
        ++s_held.begun;
        Parms::AnimControlGroup begin{ group };
        const bool ok = eb.Call(shep, "BeginAnimControl", "BioPawn", &begin);
        CastPhysics(shep, Physics_Interpolating);
        if (m_castLogs < 60 && ++m_castLogs)
            Log("PortScenes: an earlier scene's end took " + eb.NameWithNumber(shep) + " out of our " + eb.FullPath(holder, 4) + ": his anim control begun again" + (ok ? "" : " FAILED"));
    }
    if (std::fabs(pivot.Z) > 10.0f) { s_held.pivot = pivot; s_held.have = true; return; }
    if (std::fabs(pivot.Z) >= 1.0f) return;
    if (!s_held.have) {   // v0.21.356 (004072): the earlier scene's end took it before we saw it: what the matinee sets, minus his collision height
        if (!checked || !CastInMatinee(shep)) return;
        UObject* cyl = Field<UObject*>(shep, Pawn_CylinderComponent);
        if (!cyl || !eb.IsLiveObject(cyl) || !eb.IsA(cyl, "CylinderComponent")) return;
        const float height = Field<float>(cyl, CylinderComponent_CollisionHeight);
        if (!(height > 10.0f && height < 200.0f)) return;
        s_held.pivot = FVector(0, 0, -height);
        s_held.have = true;
    }
    if (!s_held.put) s_held.own = s_playSpots[0].pawn == shep && s_playSpots[0].epoch == eb.WorldEpoch() ? s_playSpots[0].pivot : FVector(0, 0, 0);
    s_held.put = true;
    CastPivot(shep, s_held.pivot);
    if (m_castLogs < 60 && ++m_castLogs)
        Log("PortScenes: " + eb.NameWithNumber(shep) + " lost his PrePivot in our " + eb.FullPath(holder, 4) + ": " + std::to_string(static_cast<int>(s_held.pivot.Z)) + " again");
}

void PortScenes::CastFixTick(double now) {
    EngineBridge& eb = EngineBridge::Get();
    PortSquad& sq = PortSquad::Get();
    if (!eb.InGame() || !eb.InMission()) { m_castWatch.clear(); return; }
    APawn* shep = sq.LocalShepard();
    CastHoldTick(shep);
    APawn* played[2] = { shep, sq.PossessedPawn() };
    for (int i = 0; i < 2; ++i) {
        APawn* p = played[i];
        if (!CastPawn(p) || CastInMatinee(p) || Field<uint8_t>(p, Actor_Physics) == Physics_Interpolating) continue;
        s_playSpots[i] = PlaySpot{ p, eb.WorldEpoch(), eb.Location(p), Field<FVector>(p, Actor_PrePivot) };
    }
    for (size_t w = 0; w < m_castWatch.size();) {
        CastWatch& c = m_castWatch[w];
        Op* o = c.epoch == eb.WorldEpoch() ? FindOp(c.op) : nullptr;
        if (!o || o->gobjIndex != c.idx || !Alive(*o) || !(Field<uint32_t>(o->op, Interp_Flags) & Interp_bIsPlaying) || !CastPawn(shep)) {
            m_castWatch.erase(m_castWatch.begin() + static_cast<std::ptrdiff_t>(w));
            continue;
        }
        ++w;
        if (c.done) {   // the lend makes our PC take Shepard's copy, which may set him falling: the matinee moves him again
            if (c.shepIn && CastInMatinee(shep)) CastTurnTick(shep, now);   // v0.21.374
            if (c.shepIn && CastInMatinee(shep) && Field<uint8_t>(shep, Actor_Physics) != Physics_Interpolating) {
                if (c.physics++ < 3) Log("PortScenes: " + eb.NameWithNumber(shep) + " had physics " + std::to_string(Field<uint8_t>(shep, Actor_Physics)) + " in our scene: the matinee moves him again");
                CastPhysics(shep, Physics_Interpolating);
            }
            continue;
        }
        if (now - c.startMs > 4000.0) { c.done = true; continue; }   // no cast from the host: ours stays
        auto bit = m_binds.find(c.hash);
        if (bit == m_binds.end()) continue;
        std::vector<Bind>& binds = bit->second;
        double newest = 0;
        for (const Bind& b : binds) newest = std::max(newest, b.atMs);
        if (newest < c.startMs - 15000.0 || now - newest < 100.0) continue;   // an earlier run's, or still coming in
        c.done = true;
        const std::string path = eb.FullPath(o->op, 12);
        APawn* mine = CastPawn(c.mine) ? c.mine : nullptr;
        struct Part { UObject* inst; UObject* group; std::string name; UObject* cur; UObject* want; bool lost; FVector at, pivot; FRotator rot; };
        std::vector<Part> parts;
        int fresh = 0;
        for (const Bind& b : binds) if (b.atMs >= newest - 2000.0) ++fresh;
        auto& groups = Field<TArray<UObject*>>(o->op, Interp_GroupInst);
        for (int i = 0; groups.Data && i < std::min(groups.Count, 48); ++i) {
            UObject* gi = groups.Data[i];
            if (!gi || !IsValidReadPtr(gi, InterpGroupInst_GroupActor + 8)) continue;
            UObject* g = Field<UObject*>(gi, InterpGroupInst_Group);
            UObject* cur = Field<UObject*>(gi, InterpGroupInst_GroupActor);
            if (!g || !eb.IsLiveObject(g) || !cur || (cur != shep && cur != mine) || eb.IsA(g, "InterpGroupDirector")) continue;
            Part p{ gi, g, eb.FNameToString(Field<FNameRaw>(g, InterpGroup_GroupName)), cur, nullptr, false, eb.Location(static_cast<AActor*>(cur)), Field<FVector>(cur, Actor_PrePivot), Field<FRotator>(cur, Actor_Rotation) };
            const Bind* b = nullptr;
            for (const Bind& x : binds) if (x.group == p.name && x.atMs >= newest - 2000.0) b = &x;
            if (!b) { if (fresh >= 24) p.want = cur; }   // the host sends 24 at most: a longer cast is not judged by what is missing
            else if (b->actorClass.rfind("SFXPawn_Player", 0) == 0) p.want = shep;
            else if (b->squadId) {
                if (mine && sq.Identify(mine) == b->squadId) p.want = mine;
                for (APawn* m : PortGame::SquadMembers()) if (!p.want && CastPawn(m) && sq.Identify(m) == b->squadId) p.want = m;
                p.lost = !p.want;
            } else {
                p.want = ResolveActor(*b, {}, nullptr);
                p.lost = !p.want;
            }
            parts.push_back(p);
        }
        for (Part& p : parts)   // the host's actor isn't here: ours stays, unless it plays another part
            if (p.lost && std::none_of(parts.begin(), parts.end(), [&](const Part& q) { return &q != &p && q.want == p.cur; })) p.want = p.cur;
        std::string changes;
        std::vector<UObject*> touched;
        for (const Part& p : parts) {
            if (p.cur == p.want) continue;
            changes += (changes.empty() ? "" : ", ") + p.name + " " + eb.NameWithNumber(p.cur) + " -> " + (p.want ? eb.NameWithNumber(p.want) : std::string("nobody"));
            Field<UObject*>(p.inst, InterpGroupInst_GroupActor) = p.want;
            for (UObject* a : { p.cur, p.want }) if (CastPawn(a) && std::find(touched.begin(), touched.end(), a) == touched.end()) touched.push_back(a);
        }
        for (UObject* a : touched) {
            APawn* pawn = static_cast<APawn*>(a);
            const Part* now1 = nullptr;
            for (const Part& p : parts) if (p.want == a && (!now1 || p.cur != a)) now1 = &p;
            if (CastInMatinee(pawn)) {
                Parms::AnimControlGroup fin{ now1 ? now1->group : nullptr };
                eb.Call(pawn, "FinishAnimControl", "BioPawn", &fin);
            }
            if (now1) {
                Parms::AnimControlGroup begin{ now1->group };
                if (!eb.Call(pawn, "BeginAnimControl", "BioPawn", &begin)) changes += "; BeginAnimControl FAILED on " + eb.NameWithNumber(a);
                if (now1->cur != a) {   // v0.21.356: his direction too (004065, 004072: turned about the scene's origin, he was drawn far outside the picture)
                    CastPlace(pawn, now1->at);
                    FRotator turn = now1->rot, hosts;
                    if (pawn == shep && now1->cur == mine && HostShepardRot(shep, now, 0.0, hosts)) {   // v0.21.374: ours follows our view
                        if (YawOff(turn.Yaw, hosts.Yaw, 182))
                            changes += "; his direction the host's (yaw " + std::to_string(static_cast<int16_t>(hosts.Yaw & 0xFFFF)) + "), not " +
                                       eb.NameWithNumber(now1->cur) + "'s (" + std::to_string(static_cast<int16_t>(turn.Yaw & 0xFFFF)) + ")";
                        turn = hosts;
                    }
                    Parms::SetRotation sr{ { turn.Pitch, turn.Yaw, turn.Roll }, 0 };
                    eb.Call(pawn, "SetRotation", "Actor", &sr);
                    CastPivot(pawn, now1->pivot);
                }
                CastPhysics(pawn, Physics_Interpolating);
            } else {   // not in the host's scene: out of ours, back where it stood
                CastPhysics(pawn, Physics_Walking);
                for (const PlaySpot& s : s_playSpots)
                    if (s.pawn == pawn && s.epoch == eb.WorldEpoch()) { CastPivot(pawn, s.pivot); CastPlace(pawn, s.at); changes += "; " + eb.NameWithNumber(a) + " is back where it stood"; break; }
            }
        }
        c.shepIn = !touched.empty() && std::any_of(parts.begin(), parts.end(), [&](const Part& p) { return p.want == shep; });
        if (!parts.empty() && m_castLogs < 60 && ++m_castLogs)
            Log("PortScenes: the cast of our " + path + " " + (changes.empty() ? "is the host's (" + std::to_string(parts.size()) + " part(s) checked)" : "set to the host's: " + changes) +
                ", " + std::to_string(static_cast<int>(now - c.startMs)) + " ms in");
    }
}
#endif

#if ME_GAME == 2
// v0.21.215 (me2-qa 003906, the shuttle on Exp1Lvl3: Shepard's close-up showed an empty wall): our copy of the scene began while we still
// played Garrus, so its player group (HMM_PC_) got Garrus: SeqAct_SetObject_3 copies SeqVar_Player, our PC's pawn, to the group's
// SeqVar_Object_5. Such a group goes to our copy of the host's Shepard (ME1 has the same since its v0.21.59)
bool PortScenes::ReadsPlayer(UObject* op, const std::string& group) {
    EngineBridge& eb = EngineBridge::Get();
    UClass* playerVar = eb.FindClass("SeqVar_Player");
    UClass* setObject = eb.FindClass("SeqAct_SetObject");
    if (!playerVar) return false;
    auto linked = [&](UObject* o, const char* desc) {
        std::vector<UObject*> out;
        auto& links = Field<TArray<uint8_t>>(o, SeqOp_VariableLinks);
        for (int l = 0; links.Data && l < std::min(links.Count, 48); ++l) {
            const uint8_t* vl = links.Data + static_cast<size_t>(l) * SeqVarLink_Stride;
            if (EngineBridge::FStringToUtf8(Field<FStringRaw>(vl, SeqVarLink_LinkDesc)) != desc) continue;
            auto& vars = Field<TArray<UObject*>>(vl, SeqVarLink_LinkedVariables);
            for (int v = 0; vars.Data && v < std::min(vars.Count, 8); ++v) if (vars.Data[v]) out.push_back(vars.Data[v]);
        }
        return out;
    };
    const std::vector<UObject*> mine = linked(op, group.c_str());
    for (UObject* v : mine) if (eb.IsA(v, playerVar)) return true;
    UObject* seq = Field<UObject*>(op, SeqObj_ParentSequence);
    if (mine.empty() || !setObject || !seq || !eb.IsLiveObject(seq)) return false;
    auto& objs = Field<TArray<UObject*>>(seq, Sequence_SequenceObjects);
    for (int i = 0; objs.Data && i < std::min(objs.Count, 2048); ++i) {
        UObject* s = objs.Data[i];
        if (!s || !eb.IsLiveObject(s) || !eb.IsA(s, setObject)) continue;
        bool target = false, player = false;
        for (UObject* t : linked(s, "Target")) if (std::find(mine.begin(), mine.end(), t) != mine.end()) target = true;
        if (!target) continue;
        for (UObject* v : linked(s, "Value")) if (eb.IsA(v, playerVar)) player = true;
        if (player) return true;
    }
    return false;
}

// v0.21.222 (me2-qa 003939, 003943: in the shuttle the body of our copy of the host's Shepard was drawn exactly 88 units too low, under his
// bench): a matinee that takes a pawn for its animations sets the pawn's PrePivot.Z to minus its collision height (native
// MassEffect2.exe+0x55e100, the write at +0x55e265), which draws the body that much higher. A pawn we put in a running matinee missed that:
// it gets the PrePivot of the one the matinee took itself; its own comes back once no matinee holds it, unless the game has put another
// there by then. (.221 copied the mesh's Translation, which is the same on both: -88)
struct ScenePivot { APawn* pawn; uint64_t epoch; FVector scene, own; };
static std::vector<ScenePivot> s_scenePivots;
static APawn* s_pivotFrom = nullptr;   // the pawn the matinee took itself, while it keeps a part there
static bool LivePawn(APawn* p) {
    EngineBridge& eb = EngineBridge::Get();
    return p && eb.IsLiveObject(p) && !eb.IsPendingKill(p) && eb.IsA(p, "BioPawn");
}
static bool InMatinee(APawn* p) {
    EngineBridge& eb = EngineBridge::Get();
    UObject* b = Field<UObject*>(p, BioPawn_Behavior);
    return b && eb.IsLiveObject(b) && eb.IsA(b, "BioPawnBehavior") && (Field<uint32_t>(b, PawnBehavior_Flags33C) & 4);
}
static bool SamePivot(const FVector& a, const FVector& b) {
    return std::fabs(a.X - b.X) < 1.0f && std::fabs(a.Y - b.Y) < 1.0f && std::fabs(a.Z - b.Z) < 1.0f;
}
static std::string PivotText(const FVector& v) {
    return "(" + std::to_string(static_cast<int>(v.X)) + " " + std::to_string(static_cast<int>(v.Y)) + " " + std::to_string(static_cast<int>(v.Z)) + ")";
}
static bool SetPivot(APawn* p, const FVector& to) {
    Field<FVector>(p, Actor_PrePivot) = to;
    Parms::ForceUpdateComponents u{ 0u, 1u };   // its components' place only
    return EngineBridge::Get().Call(p, "ForceUpdateComponents", "Actor", &u);
}

void PortScenes::ScenePivotTick() {
    EngineBridge& eb = EngineBridge::Get();
    for (size_t i = 0; i < s_scenePivots.size();) {
        const ScenePivot m = s_scenePivots[i];
        const bool live = m.epoch == eb.WorldEpoch() && LivePawn(m.pawn);
        if (live && InMatinee(m.pawn)) { ++i; continue; }
        if (live) {
            const FVector now = Field<FVector>(m.pawn, Actor_PrePivot);
            const bool left = SamePivot(now, m.scene);
            const bool ok = left && SetPivot(m.pawn, m.own);
            Log("PortScenes: " + eb.NameWithNumber(m.pawn) + " is out of the scene: its PrePivot " + PivotText(now) +
                (left ? " put back to " + PivotText(m.own) + (ok ? ": OK" : ": components NOT updated") : " is the game's again"));
        }
        s_scenePivots.erase(s_scenePivots.begin() + static_cast<std::ptrdiff_t>(i));
    }
}

bool PortScenes::GivePlayerGroupToShepard(Op& o, APawn* mine) {
    EngineBridge& eb = EngineBridge::Get();
    APawn* shep = PortSquad::Get().LocalShepard();
    if (!shep || shep == mine || !eb.IsLiveObject(shep) || eb.IsPendingKill(shep) || !eb.IsA(shep, "BioPawn")) return false;
    UObject* inst = nullptr;
    std::string name;
    bool stays = false;   // our squadmate has a part of its own too
    auto& groups = Field<TArray<UObject*>>(o.op, Interp_GroupInst);
    for (int i = 0; groups.Data && i < std::min(groups.Count, 48); ++i) {
        UObject* gi = groups.Data[i];
        if (!gi || !IsValidReadPtr(gi, InterpGroupInst_GroupActor + 8)) continue;
        UObject* actor = Field<UObject*>(gi, InterpGroupInst_GroupActor);
        if (actor == shep) return false;                      // he has a part already
        if (actor != mine) continue;
        UObject* g = Field<UObject*>(gi, InterpGroupInst_Group);
        const std::string n = g && eb.IsLiveObject(g) ? eb.FNameToString(Field<FNameRaw>(g, InterpGroup_GroupName)) : std::string();
        if (!inst && !n.empty() && ReadsPlayer(o.op, n)) { inst = gi; name = n; }
        else stays = true;
    }
    if (!inst) return false;
    UObject* group = Field<UObject*>(inst, InterpGroupInst_Group);
    const FVector spot = eb.Location(shep), scene = eb.Location(mine);
    const FVector shepPivot = Field<FVector>(shep, Actor_PrePivot);
    const FVector scenePivot = Field<FVector>(mine, Actor_PrePivot);   // the matinee set it as it took our squadmate
    m_copyInScene = true;   // v0.21.216: before he is moved: the move itself takes him out of his stream trigger
    m_copyInSceneEpoch = eb.WorldEpoch();
    Field<UObject*>(inst, InterpGroupInst_GroupActor) = shep;
    if (!stays) {   // our squadmate isn't in the scene: its own anim sets, walking, where Shepard's copy stood
        Parms::FinishAnimControl fin{ group };
        eb.Call(mine, "FinishAnimControl", "BioPawn", &fin);
        Parms::SetPhysics walk{ Physics_Walking, {} };
        eb.Call(mine, "SetPhysics", "Actor", &walk);
        Parms::SetLocation l{ { spot.X, spot.Y, spot.Z }, 0 };
        eb.Call(mine, "SetLocation", "Actor", &l);
    }
    Parms::FinishAnimControl begin{ group };                  // the same one parameter
    const bool begun = eb.Call(shep, "BeginAnimControl", "BioPawn", &begin);
    Parms::SetLocation l{ { scene.X, scene.Y, scene.Z }, 0 };
    eb.Call(shep, "SetLocation", "Actor", &l);
    Parms::SetPhysics ph{ Physics_Interpolating, {} };
    eb.Call(shep, "SetPhysics", "Actor", &ph);
    m_playerGroup = PlayerGroup{ o.op, o.gobjIndex, inst, eb.WorldEpoch(), 0 };
    std::string pivots = "; PrePivot: his " + PivotText(shepPivot) + ", the scene's " + PivotText(scenePivot);
    s_pivotFrom = stays ? mine : nullptr;
    if (!SamePivot(shepPivot, scenePivot)) {
        pivots += SetPivot(shep, scenePivot) ? ", now the scene's" : ", now the scene's (components NOT updated)";
        s_scenePivots.erase(std::remove_if(s_scenePivots.begin(), s_scenePivots.end(),
            [&](const ScenePivot& m) { return m.pawn == shep || m.pawn == mine; }), s_scenePivots.end());
        s_scenePivots.push_back({ shep, eb.WorldEpoch(), scenePivot, shepPivot });
        if (!stays) s_scenePivots.push_back({ mine, eb.WorldEpoch(), scenePivot, shepPivot });   // out of the scene: as a pawn in play
    }
    Log("PortScenes: " + eb.FullPath(o.op, 4) + ": its player group '" + name + "' held our " + eb.NameWithNumber(mine) + "; now our copy of the host's Shepard " +
        eb.NameWithNumber(shep) + (begun ? "" : " (BeginAnimControl FAILED)") + (stays ? "; our squadmate keeps its own part" : "; our squadmate has no part here") + pivots);
    return true;
}

// v0.21.216 (me2-qa 003914, Exp1Lvl3's landing, 2 of 2: moving Shepard's copy into the scene took him out of BioTriggerStream_1; the
// game counts him as a player (his Controller names ours), dropped BioD_Exp1Lvl3_100Landing at once, and the scene keep loaded it again
// from the start: the film's count was 0, so the host's film was started a second time)
bool PortScenes::ShepardCopyInOurScene() const {
    return m_copyInScene && m_copyInSceneEpoch == EngineBridge::Get().WorldEpoch();
}

// The host's lend makes our PC take Shepard's copy during the scene, and that sets him falling: the matinee moves him again
void PortScenes::PlayerGroupTick() {
    ScenePivotTick();
    if (!m_playerGroup.op) {
        if (m_copyInScene && !KeepingSceneLevels()) m_copyInScene = false;
        return;
    }
    EngineBridge& eb = EngineBridge::Get();
    APawn* shep = PortSquad::Get().LocalShepard();
    Op* o = m_playerGroup.epoch == eb.WorldEpoch() ? FindOp(m_playerGroup.op) : nullptr;
    if (!o || o->gobjIndex != m_playerGroup.idx || !Alive(*o) || !(Field<uint32_t>(o->op, Interp_Flags) & Interp_bIsPlaying) || !shep || !eb.IsLiveObject(shep)) {
        m_playerGroup = PlayerGroup{};
        return;
    }
    bool his = false;
    auto& groups = Field<TArray<UObject*>>(o->op, Interp_GroupInst);
    for (int i = 0; groups.Data && i < std::min(groups.Count, 48) && !his; ++i)
        his = groups.Data[i] == m_playerGroup.inst && IsValidReadPtr(m_playerGroup.inst, InterpGroupInst_GroupActor + 8) &&
              Field<UObject*>(m_playerGroup.inst, InterpGroupInst_GroupActor) == shep;
    if (!his) { m_playerGroup = PlayerGroup{}; return; }
    // v0.21.222: the matinee may set the PrePivot of the one it took only after our hand-over
    if (s_pivotFrom && s_pivotFrom != shep && LivePawn(s_pivotFrom) && InMatinee(s_pivotFrom) && InMatinee(shep)) {
        const FVector want = Field<FVector>(s_pivotFrom, Actor_PrePivot), have = Field<FVector>(shep, Actor_PrePivot);
        const bool known = std::any_of(s_scenePivots.begin(), s_scenePivots.end(), [&](const ScenePivot& m) { return m.pawn == shep; });
        if (!known && !SamePivot(want, have)) {
            const bool ok = SetPivot(shep, want);
            s_scenePivots.push_back({ shep, eb.WorldEpoch(), want, have });
            Log("PortScenes: " + eb.NameWithNumber(shep) + "'s PrePivot in our scene " + PivotText(have) + " set to the scene's " + PivotText(want) + (ok ? ": OK" : ": components NOT updated"));
        }
    }
    const int was = Field<uint8_t>(shep, Actor_Physics);
    if (was == Physics_Interpolating) return;
    Parms::SetPhysics ph{ Physics_Interpolating, {} };
    eb.Call(shep, "SetPhysics", "Actor", &ph);
    if (m_playerGroup.fixes++ < 5) Log("PortScenes: " + eb.NameWithNumber(shep) + " had physics " + std::to_string(was) + " in our scene: the matinee moves him again");
}
#endif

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
#if ME_GAME == 2
            if (IsCinematic(o)) GivePlayerGroupToShepard(o, mine);
#endif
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
        // v0.21.229 (me2-qa 003987: 'took the squadmate we control (Jacob); detached it from BlockingVolume_4' 3 s before his fall out of
        // the level; the op let a truck's crew go and never named him): a detach takes nobody, and one who walks stands on his floor
        // ME1 too since v0.21.341: all 74 cases in its logs were ops that name others (props for ICE20's and STA30's people)
        if ((Field<uint32_t>(o.op, AttachToActor_Flags) & AttachToActor_bDetach) || Field<uint8_t>(mine, Actor_Physics) == Physics_Walking) return;
        const int hisPhys = Field<uint8_t>(mine, Actor_Physics);
        Parms::SetBase b{};
        eb.Call(mine, "SetBase", "Actor", &b);
        Parms::SetPhysics ph{ Parms::PHYS_Falling, {} };
        eb.Call(mine, "SetPhysics", "Actor", &ph);
        what = "detached it from " + eb.NameWithNumber(base) + ", physics " + std::to_string(hisPhys);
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

#if ME_GAME == 2
// v0.21.270 (S1; me2-qa 004267, 004320, 004321: a client's cutscene starts 1 to 2 s late, by our 1.5 s wait for its own trigger or by its longer
// load, and stays that much late to its end, while its camera is the host's). The host sends twice a second where its cutscenes are
// (KismetOpSeek, as for the car chase). A copy more than 0.3 s behind plays kPaceRate times its own speed until it is level. It never
// jumps (a jump would lose the events on the way) and never waits; one that is ahead stays as it is
bool g_scenePace = true;   // probe scenepace 0|1
bool g_sceneOwnCam = true;   // v0.21.273: probe ownscenecam 0|1
bool PortScenes::OurSceneApart(std::string* name, float* position) {
    if (!g_sceneOwnCam || m_paceEpoch != EngineBridge::Get().WorldEpoch()) return false;
    for (const Pace& k : m_paces) {
        if (!k.apart) continue;
        const Op* o = FindOp(k.op);
        if (!o || !Alive(*o) || !(Field<uint32_t>(k.op, Interp_Flags) & Interp_bIsPlaying)) continue;
        if (name) *name = k.path;
        if (position) *position = Field<float>(k.op, Interp_Position);
        return true;
    }
    return false;
}
void PortScenes::HandleScenePace(const KismetOpSeekPacket& p) {
    if (!std::isfinite(p.position) || p.position < 0.0f || p.position > 3600.0f || !std::isfinite(p.playRate) || (p.playRate < 0.01f && p.playRate != 0.0f) || p.playRate > 10.0f) return;   // 0: held (v0.21.304)
    if (m_hostPace.size() > 64) m_hostPace.clear();
    m_hostPace[p.opPathHash] = HostPace{ p.position, p.playRate, EngineBridge::NowMs() };
}

void PortScenes::ScenePaceTick(double now) {
    constexpr float kPaceRate = 1.3f, kPaceFrom = 0.3f, kPaceLevel = 0.05f, kPaceMost = 10.0f;   // seconds of the scene as it is played
    EngineBridge& eb = EngineBridge::Get();
    NetManager& net = NetManager::Get();
    if (m_paceEpoch != eb.WorldEpoch()) { m_paceEpoch = eb.WorldEpoch(); m_paces.clear(); m_hostPace.clear(); }   // the old world's matinees went with it
    for (Pace& k : m_paces) k.seen = false;
    const bool send = net.IsHost() && net.ConnectedClientCount() > 0 && now >= m_paceSendMs;
    if (send) m_paceSendMs = now + 500.0;
    for (auto& o : m_ops) {
        if (!o.interp || o.toggle || !Alive(o)) continue;
        if ((Field<uint32_t>(o.op, Interp_Flags) & (Interp_bIsPlaying | Interp_bPaused | Interp_bLooping)) != Interp_bIsPlaying || !IsCinematic(o)) continue;
        Pace* k = nullptr;
        for (Pace& e : m_paces) if (e.op == o.op) k = &e;
        if (!k) {
            if (m_paces.size() >= 16) continue;
            char path[kMaxKismetPath] = {};
            CopyToField(path, eb.FullPath(o.op, 12));   // as KismetOpStart's hash: of the path as the packet holds it
            Pace e;
            e.op = o.op; e.hash = Fnv1a32(path); e.path = eb.FullPath(o.op, 4); e.atMs = now;
            m_paces.push_back(e);
            k = &m_paces.back();
        }
        k->seen = true;
        float& rate = Field<float>(o.op, Interp_PlayRate);
        const float pos = Field<float>(o.op, Interp_Position);
        if (net.IsHost()) {
            if (!send || !std::isfinite(pos) || !(rate > 0.01f && rate < 10.0f)) continue;
            KismetOpSeekPacket p{};
            p.opPathHash = k->hash;
            p.position = pos;
            p.playRate = rate;
            net.Broadcast(CH_WORLD, p, true);
            continue;
        }
        if (k->rateSet > 0 && rate != k->rateSet) {   // the level set another speed itself: that one stays
            k->rateSet = 0;
            k->left = true;
            Log("PortScenes: scene pace: " + k->path + " got another speed from its level");
        }
        const auto h = m_hostPace.find(k->hash);
        if (k->left || h == m_hostPace.end() || h->second.rate <= 0.0f) continue;   // held: WatchedTick
        const float own = k->rateSet > 0 ? k->rateWas : rate;
        UObject* data = InterpDataOf(o.op);
        const float len = data && eb.IsLiveObject(data) ? Field<float>(data, InterpData_InterpLength) : 0.0f;
        if (!(own > 0.01f && own < 10.0f) || !(len > 0.0f)) continue;
        const float hostAt = std::min(len, h->second.pos + static_cast<float>((now - h->second.atMs) / 1000.0) * h->second.rate);
        // v0.21.273 (F4378-1): once not level, its own camera to its end (level again both show the same). Either way round: ours ahead too
        if (!k->apart && now - h->second.atMs < 1500.0 && std::fabs(hostAt - pos) / own > 0.12f && hostAt < len) {
            k->apart = true;
            char a[120];
            snprintf(a, sizeof a, " at %.2f s, the host's at %.2f s: not level, so its own camera belongs to it", pos, hostAt);
            Log("PortScenes: " + k->path + a);
        }
        const bool stale = now - h->second.atMs > 1500.0 && hostAt < len - 0.1f;   // near its end the host's has ended, and ours still has to come level
        const float behind = (hostAt - pos) / own;
        char b[140];
        if (k->rateSet > 0) {
            if (behind > kPaceLevel && !stale && g_scenePace) continue;
            rate = k->rateWas;
            k->rateSet = 0;
            snprintf(b, sizeof b, " at %.1f of %.1f s: its own speed again after %.1f s (%s, %.2f s behind the host's)", pos, len, (now - k->atMs) / 1000.0,
                     stale ? "nothing more of the host's" : behind <= kPaceLevel ? "level" : "switched off", behind);
            Log("PortScenes: scene pace: " + k->path + b);
        } else if (g_scenePace && !stale && behind > kPaceFrom && behind < kPaceMost && now - h->second.atMs < 1500.0 && (len - pos) / own > 1.0f) {
            k->rateWas = rate;
            k->rateSet = rate * kPaceRate;
            rate = k->rateSet;
            k->atMs = now;
            snprintf(b, sizeof b, " at %.1f of %.1f s is %.2f s behind the host's: at %.1f times its speed until it is level", pos, len, behind, kPaceRate);
            Log("PortScenes: scene pace: " + k->path + b);
        }
    }
    for (size_t i = 0; i < m_paces.size();) {
        Pace& k = m_paces[i];
        if (k.seen) { ++i; continue; }
        if (k.rateSet > 0) {   // ended while it caught up: its next run at its own speed
            const Op* o = FindOp(k.op);
            const bool there = o && Alive(*o);
            if (there && Field<float>(k.op, Interp_PlayRate) == k.rateSet) Field<float>(k.op, Interp_PlayRate) = k.rateWas;
            Log("PortScenes: scene pace: " + k.path + (there ? " ended or stopped while it caught up: its own speed again" : " went with its level while it caught up"));
        }
        m_hostPace.erase(k.hash);
        m_paces.erase(m_paces.begin() + i);
    }
}

void PortScenes::ScenePaceStop() {
    if (m_paceEpoch == EngineBridge::Get().WorldEpoch())
        for (Pace& k : m_paces) {
            const Op* o = k.rateSet > 0 ? FindOp(k.op) : nullptr;
            if (o && Alive(*o) && Field<float>(k.op, Interp_PlayRate) == k.rateSet) Field<float>(k.op, Interp_PlayRate) = k.rateWas;
        }
    m_paces.clear();
    m_hostPace.clear();
}
#endif

// S1, measuring only: once a second, where each cutscene that plays here is. Both copies on one PC share the clock, so the two logs give
// how far apart the screens are (docs/COORDINATOR/LESSONS_other_mod_2026-12-26.md)
void PortScenes::ScenePosTick(double now) {
    EngineBridge& eb = EngineBridge::Get();
    if (m_scenePosEpoch != eb.WorldEpoch()) { m_scenePosEpoch = eb.WorldEpoch(); m_scenePos.clear(); }
    for (size_t i = 0; i < m_scenePos.size();) {   // every poll: the end's time
        ScenePos& s = m_scenePos[i];
        const Op* o = FindOp(s.op);
        const bool gone = !o || !Alive(*o);
        if (!gone && (Field<uint32_t>(s.op, Interp_Flags) & Interp_bIsPlaying)) { s.pos = Field<float>(s.op, Interp_Position); ++i; continue; }
        char b[80];
        snprintf(b, sizeof b, " ended at %.3f s%s", gone ? s.pos : Field<float>(s.op, Interp_Position), gone ? " (its level went)" : "");
        Log("PortScenes: scene position: " + s.path + b);
        m_scenePos.erase(m_scenePos.begin() + i);
    }
    if (now < m_scenePosMs || m_scenePosLogs >= 2000) return;
    m_scenePosMs = now + 1000.0;
    for (auto& o : m_ops) {
        if (!o.interp || o.toggle || !Alive(o)) continue;
        if ((Field<uint32_t>(o.op, Interp_Flags) & (Interp_bIsPlaying | Interp_bLooping)) != Interp_bIsPlaying || !IsCinematic(o)) continue;
        char b[80];
        UObject* data = InterpDataOf(o.op);
        snprintf(b, sizeof b, " at %.3f of %.1f s, rate %.2f", Field<float>(o.op, Interp_Position),
                 data && eb.IsLiveObject(data) ? Field<float>(data, InterpData_InterpLength) : 0.0f, Field<float>(o.op, Interp_PlayRate));
        ScenePos* s = nullptr;
        for (ScenePos& k : m_scenePos) if (k.op == o.op) s = &k;
        if (!s) {
            if (m_scenePos.size() >= 16) continue;
            m_scenePos.push_back({ o.op, eb.FullPath(o.op, 12), 0.0f });
            s = &m_scenePos.back();
        }
        Log("PortScenes: scene position: " + s->path + b);
        if (++m_scenePosLogs >= 2000) return;
    }
}

bool PortScenes::OurSceneLeads(std::string* name, float* position) {
    EngineBridge& eb = EngineBridge::Get();
    if (!m_leadSequence || m_leadEpoch != eb.WorldEpoch() || EngineBridge::NowMs() - m_leadMs > 300000.0) return false;
    for (auto& o : m_ops) {
        if (!o.interp || o.toggle || !Alive(o)) continue;
        if (!(Field<uint32_t>(o.op, Interp_Flags) & Interp_bIsPlaying) || Field<UObject*>(o.op, SeqObj_ParentSequence) != m_leadSequence || !IsCinematic(o)) continue;
        if (name) *name = eb.FullPath(o.op, 4);
        if (position) *position = Field<float>(o.op, Interp_Position);
        return true;
    }
    return false;
}

bool PortScenes::OurCinematicAt(std::string* name, float* position) {
    for (auto& o : m_ops) {
        if (!o.interp || o.toggle || !Alive(o)) continue;
        if (!(Field<uint32_t>(o.op, Interp_Flags) & Interp_bIsPlaying) || !IsCinematic(o)) continue;
        if (name) *name = EngineBridge::Get().NameWithNumber(o.op);
        if (position) *position = Field<float>(o.op, Interp_Position);
        return true;
    }
    return false;
}

#if ME_GAME == 1
// v0.21.376 (E4190-1 again, me1-qa 004371): a cutscene stops playing a few frames before the events of its end run. The host's event that arrived
// in between was fired here, and the next scene began under the end of ours
bool PortScenes::PlaysCinematic(Op& o) {
    if (!o.interp || o.toggle || !Alive(o)) return false;
    return (Field<uint32_t>(o.op, Interp_Flags) & (Interp_bIsPlaying | Interp_bLooping)) == Interp_bIsPlaying && IsCinematic(o);
}
void PortScenes::PlayedTick(double now) {
    m_played.erase(std::remove_if(m_played.begin(), m_played.end(), [&](const std::pair<UObject*, double>& p) { return now - p.second > 600.0; }), m_played.end());
    for (auto& o : m_ops) {
        if (!PlaysCinematic(o)) continue;
        const auto it = std::find_if(m_played.begin(), m_played.end(), [&](const std::pair<UObject*, double>& p) { return p.first == o.op; });
        if (it != m_played.end()) it->second = now;
        else m_played.push_back({ o.op, now });
    }
}
bool PortScenes::OurCinematicJustNow() const {
    const double now = EngineBridge::NowMs();
    for (const auto& p : m_played) if (now - p.second <= 600.0) return true;
    return false;
}

// v0.21.352 (E4053-1): a cutscene of ours of level `pkg` that plays its last `withinS` seconds here
bool PortScenes::OurSceneNearEnd(const std::string& pkg, float withinS, std::string* name) {
    EngineBridge& eb = EngineBridge::Get();
    for (auto& o : m_ops) {
        if (!o.interp || o.toggle || !Alive(o)) continue;
        const uint32_t f = Field<uint32_t>(o.op, Interp_Flags);
        if ((f & Interp_bLooping) || !IsCinematic(o)) continue;
        float within = withinS;
        if (!(f & Interp_bIsPlaying)) {   // v0.21.376: over a moment ago, at its end
            const double now = EngineBridge::NowMs();
            if (std::none_of(m_played.begin(), m_played.end(), [&](const std::pair<UObject*, double>& p) { return p.first == o.op && now - p.second <= 600.0; })) continue;
            within = 0.05f;
        }
        UObject* data = InterpDataOf(o.op);
        if (!data || Field<float>(data, InterpData_InterpLength) - Field<float>(o.op, Interp_Position) > within) continue;
        const std::string path = eb.FullPath(o.op, 12);
        if (path.compare(0, pkg.size() + 1, pkg + ".") != 0) continue;
        if (name) *name = path;
        return true;
    }
    return false;
}
#endif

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
#if ME_GAME == 1
        if (Field<uint32_t>(o.op, Interp_Flags) & Interp_bLooping) continue;   // v0.21.300: an ambient loop never completes
#endif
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
// v0.21.131: the world's streaming level object for a package and its flags (kNoLevel: none)
static constexpr uint32_t kNoLevel = 0xFFFFFFFFu;
static UObject* SceneLevelObject(const std::string& pkg) {
    EngineBridge& eb = EngineBridge::Get();
    UObject* wi = eb.WorldInfo();
    if (!wi || pkg.empty()) return nullptr;
    auto& levels = Field<TArray<UObject*>>(wi, WorldInfo_StreamingLevels);
    for (int i = 0; levels.Data && i < levels.Count && i < 1024; ++i)
        if (levels.Data[i] && _stricmp(eb.FNameToString(Field<FNameRaw>(levels.Data[i], LevelStreaming_PackageName)).c_str(), pkg.c_str()) == 0)
            return levels.Data[i];
    return nullptr;
}
static uint32_t SceneLevelFlags(const std::string& pkg) {
    UObject* ls = SceneLevelObject(pkg);
    return ls ? Field<uint32_t>(ls, LevelStreaming_Flags) : kNoLevel;
}

void PortScenes::SceneLevelKeepTick(double now) {
    EngineBridge& eb = EngineBridge::Get();
    std::vector<std::pair<std::string, std::string>> want;   // package, why
    for (const PendingStart& ps : m_starts) {
        if (ps.kind == kKindConv) continue;
#if ME_GAME == 2
        if (JokerWatchLE2::InAttackLevel(ps.path)) continue;   // v0.21.292: the watch decides what is loaded and shown there
#endif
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
        const uint32_t was = SceneLevelFlags(pkg);
        const bool against = was != kNoLevel && !((was & LevelStreaming_bShouldBeLoaded) && (was & LevelStreaming_bShouldBeVisible));
        if (PortSquad::Get().ShowLevel(pkg, why, now) && against && !m_sceneReShown.count(pkg)) m_sceneReShown[pkg] = eb.WorldEpoch();   // v0.21.131
    }
    HandSceneLevelsBack(done);   // v0.21.131
}

// v0.21.131: a level a scene keep showed against our game's own streaming, with no reason left to hold it, follows the host's
// streaming where the host has it hidden (its StateNet stream.<package> value: a = should load + 2 * should show). Without a host
// value (ME1 reports none) or with the host showing it, the level is left to our game as before.
void PortScenes::HandSceneLevelsBack(const std::vector<std::string>& kept) {
    if (m_sceneReShown.empty()) return;
    EngineBridge& eb = EngineBridge::Get();
    for (auto it = m_sceneReShown.begin(); it != m_sceneReShown.end();) {
        const std::string pkg = it->first;
        if (it->second != eb.WorldEpoch()) { it = m_sceneReShown.erase(it); continue; }
        if (std::find(kept.begin(), kept.end(), pkg) != kept.end()) { ++it; continue; }
        it = m_sceneReShown.erase(it);
        std::string lower = pkg;
        for (char& c : lower) c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
        int32_t host[3] = {};
        if (!StateNet::PeerValue(kSlotHost, "stream." + lower, StateNet::Field::Custom, host)) {
            Log("PortScenes: " + pkg + " is no longer kept for a scene; no host streaming state for it here, left to our game");
            continue;
        }
        if (host[0] & 2) { Log("PortScenes: " + pkg + " is no longer kept for a scene; the host shows it too"); continue; }
        UObject* pc = eb.PC();
        UObject* ls = SceneLevelObject(pkg);
        if (!pc || !ls) continue;
        Parms::UpdateLevelStreaming u{ Field<FNameRaw>(ls, LevelStreaming_PackageName), (host[0] & 1) ? 1u : 0u, 0u, 0u };
        const bool called = eb.Call(pc, "ClientUpdateLevelStreamingStatus", "PlayerController", &u);
        Log("PortScenes: " + pkg + " is no longer kept for a scene, and the host has it " + ((host[0] & 1) ? "loaded, hidden" : "out") +
            ": the same here " + (called ? "(OK)" : "FAILED"));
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
        else if (JokerWatchLE2::InAttackLevel(d.path) && !(JokerWatchLE2::Watching() && JokerWatchLE2::LevelInWorld(d.path))) why = "we don't watch any more, or its level isn't shown";   // v0.21.292 (E145-1)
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

#if ME_GAME == 2
bool PortScenes::CatchUpSpawner(UObject* op, std::string& why) {   // v0.21.269
    const Op* o = FindOp(op);
    if (!o || !o->factory || o->prefab || !Alive(*o)) { why = "not a spawner we watch"; return false; }
    KismetOpStartPacket p{};
    p.kind = KismetOpKind::Op;
    p.inputIndex = 0;
    CopyToField(p.path, EngineBridge::Get().FullPath(op, 12));
    p.pathHash = Fnv1a32(p.path);
    for (const PendingStart& s : m_starts)
        if (s.op == op || s.hash == p.pathHash) { why = "a start of the host's waits here"; return false; }
    const double last = std::max(o->hostStartMs, o->lastRunMs);
    if (last > 0 && EngineBridge::NowMs() - last < 5000.0) { why = "it ran here just now"; return false; }
    if ((Field<uint32_t>(op, SeqOp_Flags) & SeqOp_bActive) || (Field<uint32_t>(op, ActorFactory_Flags16C) & ActorFactory_bIsSpawning)) {
        why = "it is still spawning";
        return false;
    }
    HandleOpStart(p);
    return true;
}
#endif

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
