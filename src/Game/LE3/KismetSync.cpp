#include "KismetSync.hpp"
#include <vector>
#include "CutsceneWatch.hpp"
#include "CombatSync.hpp"
#include "ClassScan.hpp"
#include "NameScan.hpp"
#include "CoopHud.hpp"
#include "HostJoin.hpp"

#include <algorithm>
#include <functional>
#include <cctype>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <unordered_set>

#include "Core/Log.hpp"
#include "Network/NetManager.hpp"
#include "Network/PacketInject.hpp"
#include "Util/KeyNames.hpp"
#include "Util/Validation.hpp"
#include "GameState.hpp"
#include "Gamepad.hpp"
#include "PadCombos.hpp"
#include "LootSync.hpp"
#include "MissionIntro.hpp"
#include "SquadManager.hpp"
#include "WalkBodies.hpp"
#include "WorldSync.hpp"
#include "WorldOrder.hpp"

namespace ME3Coop {

using namespace Sdk;

namespace {
constexpr int kScanSlice = 30000;          // GObjects entries examined per frame
constexpr double kOutputSettleMs = 150.0;  // host: wait this long after a fire before reading outputs
constexpr double kPendingTtlMs = 20000.0;  // client: give up on an event not found after this
constexpr double kRetryMs = 500.0;
constexpr int kMaxLoggedPerWorld = 400;    // fired/applied lines per world before going quiet (v0.15.0: was 200)
constexpr int kMaxProblemLogs = 300;       // v0.15.0: refused/dropped lines per world, counted apart from the rest
constexpr float kBenchNoteUnits = 300.0f;  // v0.15.0: a client this close to a blocked weapon bench is told why
constexpr double kApplyDelayMs = 500.0;    // client: let our own Kismet catch up first (downstream events)

// Stage 3 run 3: events the game fires by itself on every machine, or that only the sequence
// itself can activate. Mirroring them fires them twice (level-live events start spawners) or is
// refused (SequenceActivated). Conversation nodes follow the local conversation, which now
// takes the host's replies (WorldSync::ApplyDialogueChoices, v0.4.5).
bool IsLocalOnlyEvent(const char* cls) {
    static const char* kSkip[] = { "SeqEvent_SequenceActivated", "SeqEvent_LevelLoaded", "SeqEvent_LevelStartup",
                                   "SeqEvent_LevelBeginning", "LevelIsLive", "PersistentLevelStarted",
                                   "BioSeqEvt_ConvNode" };
    for (const char* k : kSkip) if (strstr(cls, k)) return true;
    return false;
}

std::string LowerCopy(std::string s) {
    std::transform(s.begin(), s.end(), s.begin(), [](unsigned char c) { return static_cast<char>(tolower(c)); });
    return s;
}
bool SameMapName(const std::string& a, const std::string& b) {
    return !a.empty() && LowerCopy(a) == LowerCopy(b);
}

// v0.15.0 (3-player session fixes 6/7): the screen a use opens, from the Kismet actions it leads to. Walks the
// output links up to 6 ops deep and into sequence references (their SequenceActivated events), as a Mars
// datapad goes Used -> SequenceReference (REF_DATAPAD_04) -> SequenceActivated -> CompareBool -> ShowMessage.
// v0.18.0: the walk itself, shared by the screen and the award lookups; visit() returns true to stop.
void WalkUseChain(UObject* evt, const std::function<bool(UObject*)>& visit) {
    EngineBridge& eb = EngineBridge::Get();
    UClass* seqRef = eb.FindClass("SequenceReference");
    UClass* seqCls = eb.FindClass("Sequence");
    UClass* activated = eb.FindClass("SeqEvent_SequenceActivated");
    std::vector<std::pair<UObject*, int>> todo{ { evt, 0 } };
    std::vector<UObject*> seen;
    while (!todo.empty() && seen.size() < 96) {
        auto [op, depth] = todo.back();
        todo.pop_back();
        if (!op || std::find(seen.begin(), seen.end(), op) != seen.end()) continue;
        seen.push_back(op);
        if (op != evt && visit(op)) return;
        if (depth >= 6 || !IsValidReadPtr(op, SeqOp_OutputLinks + sizeof(TArray<uint8_t>))) continue;
        // A sequence (or a reference to one) as the target: carry on from its SequenceActivated events.
        UObject* inner = nullptr;
        if (seqRef && eb.IsA(op, seqRef)) inner = Field<UObject*>(op, SeqRef_oSequenceReference);
        else if (op != evt && seqCls && eb.IsA(op, seqCls)) inner = op;
        if (inner && activated && IsValidReadPtr(inner, Sequence_SequenceObjects + sizeof(TArray<UObject*>))) {
            auto& objs = Field<TArray<UObject*>>(inner, Sequence_SequenceObjects);
            for (int i = 0; objs.Data && i < std::min(objs.Count, 256); ++i)
                if (objs.Data[i] && eb.IsA(objs.Data[i], activated)) todo.emplace_back(objs.Data[i], depth + 1);
        }
        auto& outs = Field<TArray<uint8_t>>(op, SeqOp_OutputLinks);
        for (int i = 0; outs.Data && i < std::min(outs.Count, 16); ++i) {
            auto& targets = Field<TArray<uint8_t>>(outs.Data + static_cast<size_t>(i) * SeqOutputLink_Stride, SeqOutputLink_Links);
            for (int k = 0; targets.Data && k < std::min(targets.Count, 16); ++k)
                todo.emplace_back(Field<UObject*>(targets.Data + static_cast<size_t>(k) * SeqOutputInputLink_Stride, SeqOutputInputLink_LinkedOp), depth + 1);
        }
    }
}

// v0.18.6 (WORKLIST_2026-10-21 T4.1, the 16:47 airlock: Player 2 opened SFXDoor_7 alone and Airlock_and_Helmet ran
// without Shepard; the inner door then locked): what a door's interaction chain does besides opening it. "" = a plain door.
std::string StoryChainOf(UObject* evt) {
    EngineBridge& eb = EngineBridge::Get();
    static const char* kStory[] = { "SFXSeqAct_SetObjective", "SFXSeqAct_EndObjective", "BioSeqAct_SetStreamingState", "SFXSeqAct_ToggleHelmet",
                                    "SFXSeqAct_StartConversation", "BioSeqAct_StartConversation", "SFXSeqAct_HenchmanUseInteractionPoint",
                                    "SeqAct_ToggleInput", "BioSeqAct_BlackScreen" };
    std::string found;
    WalkUseChain(evt, [&](UObject* op) {
        for (const char* k : kStory) if (eb.IsA(op, k)) { found = eb.Name(eb.ClassOf(op)); return true; }
        if (eb.IsA(op, "SeqAct_Interp")) {           // a cinematic (director track): a story scene, not a door's animation
            UObject* data = Field<UObject*>(op, Interp_InterpData);
            if (!data) return false;
            auto& groups = Field<TArray<UObject*>>(data, InterpData_InterpGroups);
            for (int i = 0; groups.Data && i < std::min(groups.Count, 64); ++i)
                if (groups.Data[i] && eb.IsA(groups.Data[i], "InterpGroupDirector")) { found = "a cutscene"; return true; }
        }
        return false;
    });
    return found;
}

std::string ScreenChainOf(UObject* evt, bool skipMessage = false) {
    EngineBridge& eb = EngineBridge::Get();
    static const struct { const char* cls; const char* screen; } kScreens[] = {
        { "SFXSeqAct_StoreGUI", "store" }, { "SFXSeqAct_LaunchWeaponSelection", "weapon bench" },
        { "SFXSeqAct_OpenWeaponSelection", "weapon bench" }, { "BioSeqAct_ShowMessage", "message" },
        { "SFXSeqAct_ShowCharacterRecordGUI", "character record" },
        // v0.18.4 (WORKLIST_2026-10-20d S4.3, the Citadel's poi_elevator_* asked a host 14,000 units away): the elevator
        // screen is personal too, as on the Normandy: each player rides on its own
        { "SFXSeqAct_ElevatorGUI", "elevator" },
    };
    constexpr int kCount = static_cast<int>(sizeof(kScreens) / sizeof(kScreens[0]));
    UClass* classes[kCount] = {};
    for (int i = 0; i < kCount; ++i) classes[i] = eb.FindClass(kScreens[i].cls);
    std::string found;
    WalkUseChain(evt, [&](UObject* op) {
        for (int i = 0; i < kCount; ++i) {
            if (!classes[i] || !eb.IsA(op, classes[i])) continue;
            if (skipMessage && !strcmp(kScreens[i].screen, "message")) continue;
            found = kScreens[i].screen;
            return true;
        }
        return false;
    });
    return found;
}

// v0.18.0 (P4.1, P3 20:39:59: locker rewards (gauntlets, a chestplate) stayed with the client because the use shows a
// message): the actions in a use's chain that give the squad something. Those run on the host (the shared save).
std::vector<UObject*> AwardOpsOf(UObject* evt) {
    EngineBridge& eb = EngineBridge::Get();
    static const char* kAwards[] = { "SFXSeqAct_AwardTreasure", "SFXSeqAct_AwardResource", "SFXSeqAct_GiveWeapon",
                                     "SFXSeqAct_GivePlotWeapon", "SFXSeqAct_AwardGAWAsset" };
    UClass* classes[5] = {};
    for (int i = 0; i < 5; ++i) classes[i] = eb.FindClass(kAwards[i]);
    std::vector<UObject*> out;
    WalkUseChain(evt, [&](UObject* op) {
        for (int i = 0; i < 5; ++i) if (classes[i] && eb.IsA(op, classes[i])) { if (out.size() < 8) out.push_back(op); break; }
        return false;
    });
    return out;
}

// v0.11.0 (two-PC: a client's weapon bench and datapad opened on the host's screen): uses that open a
// personal screen run only for the player who used them, never on the host. Matched on the names of the
// event's sequences (not the level: "230Lockers" is a map name) and of its originator and its class.
// Returns the matching word, or "" for a world use (doors, lifts, consoles), which the host fires.
// v0.21.191 (Q4245-1, me3-qa 004245, Citadel II's reception door): a door event's message is what it says while the plot keeps the door
// locked (its UsedWhenPlotLocked output). It made the whole door personal, so a client's press on it unlocked never reached the host.
// A door's message counts only while the door is plot-locked; anyState: as if it were (for the cache in ScreenOf).
bool DoorPlotLocked(UObject* evt) {
    EngineBridge& eb = EngineBridge::Get();
    UObject* door = Field<UObject*>(evt, SeqEvent_Originator);
    return door && !eb.IsPendingKill(door) && eb.IsA(door, "SFXDoor") && Field<uint8_t>(door, Door_CurrentDoorState) == EDS_PlotLocked;
}

std::string PersonalUseWhy(UObject* evt, bool anyState = false) {
    EngineBridge& eb = EngineBridge::Get();
    static const char* kPersonal[] = { "weaponbench", "bench", "datapad", "pda", "locker", "store", "shop", "kiosk",
                                       "armor", "armour", "email", "codex", "journal", "upgrade" };
    std::string text;
    UObject* seq = Field<UObject*>(evt, SeqObj_ParentSequence);
    for (int depth = 0; seq && depth < 4; ++depth, seq = Field<UObject*>(seq, SeqObj_ParentSequence))
        text += " " + std::string(eb.Name(seq));
    if (UObject* orig = Field<UObject*>(evt, SeqEvent_Originator))
        if (!eb.IsPendingKill(orig)) text += " " + std::string(eb.Name(orig)) + " " + eb.Name(eb.ClassOf(orig));
    text = LowerCopy(text);
    // v0.15.0: a keyword must start a word ("store" in "restore", "pda" in "update", "shop" in "workshop" don't count).
    for (const char* k : kPersonal)
        for (size_t at = text.find(k); at != std::string::npos; at = text.find(k, at + 1))
            if (at == 0 || !std::isalpha(static_cast<unsigned char>(text[at - 1]))) return k;
    if (eb.IsA(evt, "SFXSeqEvt_SFXDoorInteraction")) {   // v0.21.191: any other screen first, then the message
        const std::string other = ScreenChainOf(evt, true);
        return !other.empty() ? other : anyState || DoorPlotLocked(evt) ? ScreenChainOf(evt) : std::string();
    }
    return ScreenChainOf(evt);   // v0.15.0 (fix 7: Mars datapads matched no name): what the use opens
}
} // namespace

KismetSync& KismetSync::Get() {
    static KismetSync instance;
    return instance;
}

void KismetSync::Initialize() {
    NetManager::Get().RegisterHandler(PacketType::KismetEventFired, [this](uint8_t, const uint8_t* d, size_t n) {
        if (!NetManager::Get().IsClient()) return;
        if (CutsceneWatch::Get().LagHold(d, n)) return;   // v0.18.74 (probe oplag)
        KismetEventPacket p;
        memcpy(&p, d, sizeof(p));
        p.path[kMaxKismetPath - 1] = 0;
        CutsceneWatch::Get().NoteHostEvent(p.path);   // v0.21.77 (E.3): a door event in an airlock arms the far-player pull
        HandleEvent(p);
    });
    NetManager::Get().RegisterHandler(PacketType::KismetOpResult, [this](uint8_t, const uint8_t* d, size_t) {   // v0.18.92 (C2)
        if (!NetManager::Get().IsClient()) return;
        KismetOpResultPacket p;
        memcpy(&p, d, sizeof(p));
        p.path[kMaxKismetPath - 1] = 0;
        OnOpResult(p);
    });
    NetManager::Get().RegisterHandler(PacketType::KismetUseRequest, [this](uint8_t slot, const uint8_t* d, size_t) {
        if (!NetManager::Get().IsHost()) return;
        KismetUseRequestPacket p;
        memcpy(&p, d, sizeof(p));
        p.path[kMaxKismetPath - 1] = 0;
        p.originator[kMaxKismetPath - 1] = 0;
        HandleUseRequest(slot, p);
    });
    // v0.17.0 (protocol 430): the host started a cutscene matinee or conversation op (CutsceneWatch starts it here).
    NetManager::Get().RegisterHandler(PacketType::KismetOpStart, [](uint8_t, const uint8_t* d, size_t n) {
        if (!NetManager::Get().IsClient()) return;
        if (CutsceneWatch::Get().LagHold(d, n)) return;   // v0.18.73/74 (probe oplag)
        KismetOpStartPacket p;
        memcpy(&p, d, sizeof(p));
        p.path[kMaxKismetPath - 1] = 0;
        CutsceneWatch::Get().HandleOpStart(p);
    });
    // v0.18.0 (protocol 431): the actor a host matinee group plays on.
    NetManager::Get().RegisterHandler(PacketType::KismetOpBind, [](uint8_t, const uint8_t* d, size_t n) {
        if (!NetManager::Get().IsClient()) return;
        if (CutsceneWatch::Get().LagHold(d, n)) return;   // v0.18.74 (probe oplag)
        KismetOpBindPacket p;
        memcpy(&p, d, sizeof(p));
        CutsceneWatch::Get().HandleOpBind(p);
    });
    // v0.18.2 (protocol 433, P6): the host's answer to our hub use; the host's hub scene started / ended.
    NetManager::Get().RegisterHandler(PacketType::HubUseResult, [this](uint8_t, const uint8_t* d, size_t) {
        if (!NetManager::Get().IsClient()) return;
        HubUseResultPacket p;
        memcpy(&p, d, sizeof(p));
        HandleHubUseResult(p);
    });
    NetManager::Get().RegisterHandler(PacketType::HubScene, [](uint8_t, const uint8_t* d, size_t) {
        if (!NetManager::Get().IsClient()) return;
        HubScenePacket p;
        memcpy(&p, d, sizeof(p));
        CutsceneWatch::Get().HandleHubScene(p);
    });
}

void KismetSync::ResetWorld() {
    m_events.clear();
    m_opResults.clear();   // v0.18.92 (C2): results name the old world's ops
    m_overRuns.clear();    // v0.18.100
    m_ownRuns.clear();
    m_touchBlocked = 0;   // v0.11.0: the events went with the world
    m_byPtr.clear();
    m_byHash.clear();
    m_slots.Clear();
    m_scanCursor = 0;
    m_fullPassDone = false;
    m_logged = 0;
    m_pending.clear();
    m_firedChecks.clear();   // v0.21.97
    m_ownerCache.clear();
    m_blockedUses = 0;                  // the world's events are gone with it
    m_useGated = 0;                     // v0.17.0
    m_byNorm.clear();
    m_byNormFor = static_cast<size_t>(-1);
    m_dupNotOurs.clear();
    m_benchBlocked = 0;
    m_arenaEndBlocked = 0;
    m_problemLogs = 0;
    m_quietLogged = false;
    m_shipBlockLogged = false;
    m_hubGated = 0;                     // v0.18.2: the events went with the world
    m_hubSortLogs = 0;
    m_guardPath.clear();
}

bool KismetSync::Alive(const Entry& e) const {
    EngineBridge& eb = EngineBridge::Get();
    TArray<UObject*>* objs = eb.GObjects();
    if (!objs || e.gobjIndex < 0 || e.gobjIndex >= objs->Count) return false;
    if (objs->Data[e.gobjIndex] != e.evt) return false;            // freed (GC after a level unload)
    if (eb.IsPendingKill(e.evt)) return false;
    return eb.IsA(e.evt, m_seqEventClass);                          // slot reused by another object
}

void KismetSync::SnapshotDownstream(Entry& e) const {
    e.downstreamCounts.clear();
    auto& outs = Field<TArray<uint8_t>>(e.evt, SeqOp_OutputLinks);
    if (!outs.Data || outs.Count <= 0 || outs.Count > 32) return;
    for (int i = 0; i < outs.Count; ++i) {
        uint8_t* link = outs.Data + static_cast<size_t>(i) * SeqOutputLink_Stride;
        auto& targets = Field<TArray<uint8_t>>(link, SeqOutputLink_Links);
        int32_t sum = 0;
        for (int k = 0; targets.Data && k < targets.Count && k < 64; ++k) {
            UObject* op = Field<UObject*>(targets.Data + static_cast<size_t>(k) * SeqOutputInputLink_Stride, SeqOutputInputLink_LinkedOp);
            if (op && IsValidReadPtr(op, SeqOp_ActivateCount + 4)) sum += Field<int32_t>(op, SeqOp_ActivateCount);
        }
        e.downstreamCounts.push_back(sum);
    }
}

uint32_t KismetSync::FiredOutputs(const Entry& e) const {
    Entry now = e;
    SnapshotDownstream(now);
    uint32_t mask = 0;
    for (size_t i = 0; i < now.downstreamCounts.size() && i < e.downstreamCounts.size() && i < 32; ++i)
        if (now.downstreamCounts[i] > e.downstreamCounts[i]) mask |= 1u << i;
    return mask;
}

uint32_t KismetSync::ImpulseMask(const Entry& e) const {
    auto& outs = Field<TArray<uint8_t>>(e.evt, SeqOp_OutputLinks);
    uint32_t mask = 0;
    for (int i = 0; outs.Data && i < outs.Count && i < 32; ++i)
        if (Field<uint32_t>(outs.Data + static_cast<size_t>(i) * SeqOutputLink_Stride, SeqOutputLink_Flags) & SeqOutputLink_bHasImpulse)
            mask |= 1u << i;
    return mask;
}

void KismetSync::ScanSlice() {
    EngineBridge& eb = EngineBridge::Get();
    TArray<UObject*>* objs = eb.GObjects();
    if (!objs || !objs->Data) return;
    if (!m_seqEventClass) m_seqEventClass = eb.FindClass("SequenceEvent");
    if (!m_seqEventClass) return;
    if (m_scanCursor >= objs->Count) {
        m_scanCursor = 0;
        m_fullPassDone = true;
        // Compact: drop events that were freed with their level.
        std::vector<Entry> keep;
        keep.reserve(m_events.size());
        for (auto& e : m_events) if (e.evt && Alive(e)) keep.push_back(std::move(e));
        m_events.swap(keep);
        m_byPtr.clear();
        m_byHash.clear();
        m_byNormFor = static_cast<size_t>(-1);   // v0.17.0: indices changed
        for (size_t i = 0; i < m_events.size(); ++i) {
            m_byPtr[m_events[i].evt] = i;
            m_byHash.emplace(m_events[i].hash, i);
        }
    }
    if (m_scanCursor == 0) m_slots.BeginPass(objs->Count);
    const int end = std::min(objs->Count, m_scanCursor + kScanSlice);
    ClassScan events(m_seqEventClass);   // v0.21.186: the class test once per class
    for (int i = m_scanCursor; i < end; ++i) {
        UObject* o = objs->Data[i];
        if (!m_slots.Look(i, o) || !o || !events.Is(o)) continue;   // v0.21.189
        // v0.21.190 (C189-1, me1-code): the address of an event freed since the last clean-up, now in another slot: a new event, taken at the
        // next pass. A UI-world entry (-1) is made during a pass and cleared at its end, so a hit on one is always such an old address.
        const auto known = m_byPtr.find(o);
        if (known != m_byPtr.end()) {
            if (known->second >= m_events.size() || m_events[known->second].gobjIndex != i) m_slots.Forget(i);
            continue;
        }
        if (strncmp(eb.Name(o), "Default__", 9) == 0) continue;
        Entry e;
        e.evt = o;
        e.gobjIndex = i;
        e.lastCount = Field<int32_t>(o, SeqEvent_TriggerCount);   // baseline: only new fires count
        e.isUsed = eb.IsA(o, "SeqEvent_Used");
        e.isTouch = eb.IsA(o, "SeqEvent_Touch");
        e.isDoor = eb.IsA(o, "SFXSeqEvt_SFXDoorInteraction");   // v0.18.0 (P2.4)
        e.isDamage = eb.IsA(o, "SeqEvent_TakeDamage");          // v0.18.74 (O3)
        e.path = eb.FullPath(o, 12);
        // v0.18.4 (WORKLIST_2026-10-20d S2.3): the UI world (menus, the character screen) is each PC's own
        if (e.path.rfind("BIOG_UIWorld", 0) == 0) { m_byPtr[o] = static_cast<size_t>(-1); continue; }
        e.hash = Fnv1a32(e.path.c_str());
        SnapshotDownstream(e);
        m_byPtr[o] = m_events.size();
        m_byHash.emplace(e.hash, m_events.size());
        m_events.push_back(std::move(e));
    }
    m_scanCursor = end;
}

void KismetSync::Tick() {
    WorldOrder::Get().Tick(EngineBridge::NowMs());   // v0.21.205
    EngineBridge& eb = EngineBridge::Get();
    RestoreSwitchOutputs();                                 // v0.18.92 (C2): RandomSwitch links we turned off for one run
    RestoreHeldEvents();                                    // v0.21.99 (003229): remote events we held back for one run
    OverRunTick(EngineBridge::NowMs());                     // v0.18.100
    if (eb.WorldEpoch() != m_epoch) { m_epoch = eb.WorldEpoch(); ResetWorld(); m_talkEndedMs = 0; }
    TalkEndHudCheck(EngineBridge::NowMs());                 // v0.21.65
    NetManager& net = NetManager::Get();
    const bool enabled = GameState::Get().Settings().kismetSync.load();
    const bool active = m_watch || m_scanAlways || (enabled && net.IsActive());
    // v0.9.0 (5.5): while a client walks the Normandy (or a hub) with bodies, its own uses stay off.
    // v0.18.2 (P6): that is now the "all off" mode; "sorted" (the default) is below, "off" leaves every use ours.
    const int hubMode = GameState::Get().Settings().hubUseMode.load();
    const bool missionWalk = net.IsClient() && WalkBodies::Get().MissionWalk();   // v0.21.251: London's forward base has a mission's rules
    const bool hubClient = net.IsClient() && WalkBodies::Get().Active() && !missionWalk && eb.InGame() && eb.WorldSettled();
    const bool shipBlock = hubClient && hubMode == 1;
    if (shipBlock) { if (m_hubGated) HubGate(false); ScanSlice(); ShipUseBlock(true); ShipElevatorWatch(EngineBridge::NowMs()); return; }
    if (m_blockedUses) ShipUseBlock(false);
    // v0.15.0 (fix 6): a client's weapon bench uses stay off while it is in a session (missions and hubs).
    // v0.16.8 (Cowork 2026-10-17: 146 off/on cycles in 74 s on Mars): the "back on" branch ran on every tick between two
    // 500 ms scans. Uses go back on only when the session ends; a new world clears the count (ResetWorld).
    const bool inSession = net.IsClient() && net.IsHandshaken();
    const bool benchBlock = inSession && eb.InGame() && eb.WorldSettled();
    if (benchBlock && EngineBridge::NowMs() >= m_benchNextMs) { m_benchNextMs = EngineBridge::NowMs() + 500.0; ScanSlice(); BenchBlock(true, EngineBridge::NowMs()); ArenaEndBlock(true); }
    else if (!inSession && m_benchBlocked) BenchBlock(false, EngineBridge::NowMs());
    if (!inSession && m_arenaEndBlocked) ArenaEndBlock(false);   // v0.21.222
    // v0.18.2 (P6): a client's hub uses sorted by effect; story and mission ones go to the host with a prompt.
    if (hubClient && hubMode == 0 && inSession) {
        ScanSlice();
        HubClientTick(EngineBridge::NowMs());
        ShipElevatorWatch(EngineBridge::NowMs());
        return;
    }
    // v0.18.80 (QA 000836: after the host's hub scene the client's Aria use ran locally): a scene or a load can make WorldSettled flicker,
    // and that gave every gated use back to our game; they go back only when we are really no hub client any more
    const bool stillHubClient = net.IsClient() && inSession && !eb.InMission() && hubMode == 0;
    if (m_hubGated && !stillHubClient) HubGate(false);
    if (net.IsHost() && WalkBodies::Get().Active() && !eb.InMission() && eb.InGame()) HostHubTick(EngineBridge::NowMs());
    else if (net.IsHost() && eb.InMission() && m_prompt.open) HostHubTick(EngineBridge::NowMs());   // v0.18.6 (T4.1): story doors
    // v0.21.200 (me3-qa 004281, and 004277: the fall's Touch_0 ran its chain again 4 s into the scene; ME1's E4276-1): while our squadmate
    // is lent we are behind our copy of the host's Shepard, whose touches passed as a player's; the host sends its own
    const bool touchesOff = SquadManager::Get().IsPossessing() || SquadManager::Get().ClientLent() || missionWalk;
    if (m_touchBlocked && (!active || !net.IsClient() || !touchesOff)) PlayerTouchBlock(false);   // v0.11.0
    if (!active || !eb.InGame() || !eb.WorldSettled()) return;
    if (!m_watch && !eb.InMission()) return;

    ScanSlice();
    const double now = EngineBridge::NowMs();
    if (net.IsClient()) {
        if (now >= m_touchBlockNextMs) {   // v0.11.0, twice a second (streamed-in levels add events)
            m_touchBlockNextMs = now + 500.0;
            PlayerTouchBlock(touchesOff && GameState::Get().Settings().hostOnlyTriggers.load());
        }
        // v0.17.0 (P2.1): route our Use through the host while we control a squadmate here.
        const bool gate = SquadManager::Get().IsPossessing() && net.IsHandshaken() && GameState::Get().Settings().kismetSync.load();
        // v0.21.251: walking in the forward base, our uses are off and not asked for either (the talks there are the host's)
        if ((gate || missionWalk) && now >= m_useGateNextMs) { m_useGateNextMs = now + 500.0; UseGate(true); }
        else if (!gate && !missionWalk && m_useGated) UseGate(false);
        if (gate || (missionWalk && net.IsHandshaken() && GameState::Get().Settings().kismetSync.load())) ClientUsePress(now);   // v0.21.258: doors, walking
        ClientApplyPending(now);
        FiredCheckTick(now);                                     // v0.21.97
        ClientReportUses(now);
    }
    else if (m_useGated) UseGate(false);
    else if (m_watch || net.IsActive()) HostPoll(now);   // v0.13.0: storywatch alone only scans
}

UObject* KismetSync::FindActiveOpUsing(const std::vector<UObject*>& objs, const std::function<bool(UObject*)>& accept) {
    EngineBridge& eb = EngineBridge::Get();
    if (objs.empty()) return nullptr;
    UClass* objVar = eb.FindClass("SeqVar_Object");
    if (!objVar) return nullptr;
    std::unordered_set<UObject*> seen;
    for (const Entry& e : m_events) {
        if (!e.evt || !Alive(e)) continue;
        UObject* seq = Field<UObject*>(e.evt, SeqObj_ParentSequence);
        for (int depth = 0; seq && depth < 8 && seen.insert(seq).second; ++depth, seq = Field<UObject*>(seq, SeqObj_ParentSequence)) {
            if (!IsValidReadPtr(seq, Sequence_ActiveSequenceOps + sizeof(TArray<UObject*>))) break;
            auto& ops = Field<TArray<UObject*>>(seq, Sequence_ActiveSequenceOps);
            if (!ops.Data || ops.Count <= 0 || ops.Count > 128) continue;
            for (int i = 0; i < ops.Count; ++i) {
                UObject* op = ops.Data[i];
                if (!op || !IsValidReadPtr(op, SeqOp_Flags + 4)) continue;
                auto& links = Field<TArray<uint8_t>>(op, SeqOp_VariableLinks);
                if (!links.Data || links.Count <= 0 || links.Count > 32) continue;
                for (int l = 0; l < links.Count; ++l) {
                    auto& vars = Field<TArray<UObject*>>(links.Data + static_cast<size_t>(l) * SeqVarLink_Stride, SeqVarLink_LinkedVariables);
                    if (!vars.Data || vars.Count <= 0 || vars.Count > 32) continue;
                    for (int v = 0; v < vars.Count; ++v) {
                        UObject* var = vars.Data[v];
                        if (!var || !eb.IsA(var, objVar)) continue;
                        UObject* val = Field<UObject*>(var, SeqVarObject_ObjValue);
                        if (val && std::find(objs.begin(), objs.end(), val) != objs.end() && (!accept || accept(op))) return op;
                    }
                }
            }
        }
    }
    return nullptr;
}

// v0.11.0: see KismetSync.hpp. Applied to every touch event the scan finds, so streamed-in levels are
// covered; undone when the client stops controlling a squadmate or the setting goes off.
void KismetSync::PlayerTouchBlock(bool on) {
    int changed = 0;
    for (auto& e : m_events) {
        if (!e.isTouch || !e.evt || !Alive(e)) continue;
        uint8_t& who = Field<uint8_t>(e.evt, SeqEvent_WhoTriggers);
        if (on && e.savedWho < 0 && (who == WT_PlayerOnly || who == WT_PlayerOnlyLocal)) {
            e.savedWho = static_cast<int8_t>(who);
            who = WT_TagList;
            ++m_touchBlocked;
            ++changed;
        } else if (!on && e.savedWho >= 0) {
            if (who == WT_TagList) who = static_cast<uint8_t>(e.savedWho);
            e.savedWho = -1;
            ++changed;
        }
    }
    if (!on && changed) {
        Log("KismetSync: our " + std::to_string(changed) + " player-only touch events trigger for us again");
        m_touchBlocked = 0;
    } else if (on && changed && m_logged < kMaxLoggedPerWorld) {
        ++m_logged;
        Log("KismetSync: " + std::to_string(changed) + " more player-only touch events only fire from the host now (" +
            std::to_string(m_touchBlocked) + " in all; the squadmate you control would trigger Shepard's story triggers here)");
    }
}

// v0.9.0 (5.5, walkaround phase 3): a client's own uses on the ship would start conversations, terminals
// or the galaxy map in its game only (KismetSync sees a use after it has fired). While bodies are on,
// disable its SeqEvent_Used events except the ones that only move the player (elevator, doors, ladders),
// and put them back when that ends. The host's game keeps the ship's story.
// v0.14.0 (stage 9 F1): a use whose Kismet chain opens a store screen stays on (purchases go through the host).
// v0.15.0: generalised to every personal screen (ScreenChainOf above).
std::string KismetSync::ScreenUseOf(UObject* evt) { return ScreenChainOf(evt); }

const std::string& KismetSync::ScreenOf(Entry& e) {
    if (!e.screenChecked) { e.screen = PersonalUseWhy(e.evt, true); e.screenChecked = 1; }   // names, then the chain
    static const std::string kNone;
    if (e.isDoor && e.screen == "message" && !DoorPlotLocked(e.evt)) return kNone;   // v0.21.191: the door's state now
    return e.screen;
}

void KismetSync::ShipUseBlock(bool on) {
    EngineBridge& eb = EngineBridge::Get();
    static const char* kAllowed[] = { "elev", "door", "lift", "ladder", "stair" };
    int newlyBlocked = 0, restored = 0;
    std::string names;
    for (auto& e : m_events) {
        if (!e.isUsed || !e.evt || !Alive(e)) continue;
        uint32_t& flags = Field<uint32_t>(e.evt, SeqEvent_Flags);
        if (!on) {
            if (e.blockedByUs) { flags |= SeqEvent_bEnabled; e.blockedByUs = false; ++restored; }
            continue;
        }
        if (e.blockedByUs || !(flags & SeqEvent_bEnabled)) continue;
        std::string what = e.path;
        if (UObject* orig = Field<UObject*>(e.evt, SeqEvent_Originator))
            if (!eb.IsPendingKill(orig)) what += std::string(" ") + eb.Name(orig);
        for (char& ch : what) ch = static_cast<char>(std::tolower(static_cast<unsigned char>(ch)));
        bool allowed = false;
        for (const char* k : kAllowed) if (what.find(k) != std::string::npos) allowed = true;
        if (!allowed && !e.screenChecked && ScreenOf(e) == "store")   // v0.14.0: stores stay usable (purchases go through the host)
            Log("KismetSync: " + e.path + " opens a store; left on for us (purchases go through the host)");
        if (!allowed && ScreenOf(e) == "store") allowed = true;
        if (allowed) continue;
        flags &= ~SeqEvent_bEnabled;
        e.blockedByUs = true;
        ++newlyBlocked;
        if (names.size() < 600) {   // v0.11.0: which ones (two-PC: the elevator didn't work for the client)
            UObject* parent = Field<UObject*>(e.evt, SeqObj_ParentSequence);
            UObject* orig = Field<UObject*>(e.evt, SeqEvent_Originator);
            names += std::string(names.empty() ? " [" : ", ") + (parent ? eb.Name(parent) : "?") + "/" + (orig && !eb.IsPendingKill(orig) ? eb.Name(orig) : "?");
        }
    }
    if (on) {
        m_blockedUses += newlyBlocked;
        // v0.10.1 (Cowork fix 6): every increase is logged, as "+N (total)", so the "back on" count matches.
        if (newlyBlocked) {
            Log("KismetSync: " + std::to_string(newlyBlocked) + " more use events off on this ship for us (" + std::to_string(m_blockedUses) + " in all" +
                (m_shipBlockLogged ? std::string(")") : std::string("; the host's game keeps its story; elevator and doors still work)")) +
                (names.empty() ? std::string() : names + "]"));
            m_shipBlockLogged = true;
        }
    } else if (m_blockedUses) {
        Log("KismetSync: our " + std::to_string(restored) + " ship use events are back on" +
            (restored < m_blockedUses ? " (" + std::to_string(m_blockedUses - restored) + " of the " + std::to_string(m_blockedUses) + " went with their unloaded levels)" : std::string()));
        m_blockedUses = 0;
        m_shipBlockLogged = false;
    }
}

// v0.15.0 (3-player session fix 6; user decision 2026-10-17: co-op players change their squadmate's weapons only in
// the overlay's Squad -> Loadout). Player 3 used a weapon bench on Mars: it opened on Shepard's data in its own game
// ("Shepard must have ...") and soft-locked it. A client's bench uses are off while it is in a session.
void KismetSync::BenchBlock(bool on, double now) {
    EngineBridge& eb = EngineBridge::Get();
    int changed = 0;
    std::string names;
    AActor* nearBench = nullptr;
    APawn* me = eb.PlayerPawn();
    for (auto& e : m_events) {
        if (!e.isUsed || !e.evt || !Alive(e)) continue;
        uint32_t& flags = Field<uint32_t>(e.evt, SeqEvent_Flags);
        if (!on) {
            if (e.benchBlocked) { flags |= SeqEvent_bEnabled; e.benchBlocked = false; ++changed; }
            continue;
        }
        if (!e.benchBlocked) {
            const std::string& why = ScreenOf(e);
            const bool bench = why == "weapon bench" || why == "weaponbench" || why == "bench";
            if (!bench || !(flags & SeqEvent_bEnabled)) continue;
            flags &= ~SeqEvent_bEnabled;
            e.benchBlocked = true;
            ++changed;
            if (names.size() < 600) names += (names.empty() ? "" : ", ") + e.path;   // v0.16.8: one line per change
        }
        UObject* orig = Field<UObject*>(e.evt, SeqEvent_Originator);
        if (me && orig && !eb.IsPendingKill(orig) && eb.IsA(orig, "Actor") &&
            (eb.Location(static_cast<AActor*>(orig)) - eb.Location(me)).Size() < kBenchNoteUnits)
            nearBench = static_cast<AActor*>(orig);
    }
    if (on && changed) {
        m_benchBlocked += changed;
        Log("KismetSync: " + std::to_string(changed) + " weapon bench use(s) off for us, " + std::to_string(m_benchBlocked) +
            " in all (co-op players change weapons in the overlay: Squad -> Loadout) [" + names + "]");
    }
    else if (!on && changed) { Log("KismetSync: our " + std::to_string(changed) + " weapon bench uses are back on"); m_benchBlocked = 0; }
    // v0.21.21 (me3-qa 001873, V2120-1: the note sat on top of the intro's cover while the loadout waited): not under the cover.
    // v0.21.22 (me3-qa 001876: still posted 3.7 s before the loadout opened, in the uncovered gap after our squad screen's
    // launch): not during any part of our mission intro (loading, squad screen, launch, the loadout wait)
    if (nearBench && now - m_benchNoteMs > 20000.0 && !MissionIntro::Get().ClientIntroBusy() && !MissionIntro::Get().CoverScreen()) {
        m_benchNoteMs = now;
        GameState::Get().SetStatus("Weapon benches are Shepard's. Change your squadmate's weapons in the overlay: Squad -> Loadout.");
    }
}

// v0.21.222 (E41-1): see IsArenaMatchEvent. Our own wave can count as done too, and then our level ends the match here by itself: the
// 'Challenge Summary' box, and after it the black screen, the loading picture and the teleport. The host's end reaches us by its state.
void KismetSync::ArenaEndBlock(bool on) {
    static const char* kEnds[] = { "BioD_CitSim_Loader.TheWorld.PersistentLevel.Main_Sequence.SeqEvent_RemoteEvent_7",     // RE_Challenge_Complete
                                   "BioD_CitSim_Loader.TheWorld.PersistentLevel.Main_Sequence.SeqEvent_RemoteEvent_3" };   // RE_END_JACK_ROMANCE
    for (auto& e : m_events) {
        if (on ? e.arenaEndBlocked : !e.arenaEndBlocked) continue;
        if (on && e.path != kEnds[0] && e.path != kEnds[1]) continue;
        if (!e.evt || !Alive(e)) continue;
        uint32_t& flags = Field<uint32_t>(e.evt, SeqEvent_Flags);
        if (on) {
            if (!(flags & SeqEvent_bEnabled)) continue;
            flags &= ~SeqEvent_bEnabled;
            e.arenaEndBlocked = true;
            ++m_arenaEndBlocked;
            Log("KismetSync: our own " + e.path + " is off (the host's game ends the arena's match)");
        } else {
            flags |= SeqEvent_bEnabled;
            e.arenaEndBlocked = false;
            Log("KismetSync: our own " + e.path + " is back on");
        }
    }
    if (!on) m_arenaEndBlocked = 0;
}

void KismetSync::HostPoll(double now) {
    EngineBridge& eb = EngineBridge::Get();
    NetManager& net = NetManager::Get();
    const bool send = net.IsHost() && net.ConnectedClientCount() > 0 && eb.InMission();
    for (auto& e : m_events) {
        if (!e.evt || !Alive(e)) { e.evt = nullptr; continue; }
        const int32_t c = Field<int32_t>(e.evt, SeqEvent_TriggerCount);
        if (c < e.lastCount) { e.lastCount = c; SnapshotDownstream(e); continue; }   // Reset()
        if (c > e.lastCount && e.pendingSinceMs <= 0) {
            e.pendingSinceMs = now;
            e.pendingCount = c;
            e.impulseMask = ImpulseMask(e);
        }
        if (e.pendingSinceMs > 0 && now - e.pendingSinceMs >= kOutputSettleMs) {
            const uint32_t mask = e.impulseMask | FiredOutputs(e);
            e.lastCount = std::max(c, e.pendingCount);
            const double since = now - e.pendingSinceMs;                  // v0.21.205
            e.pendingSinceMs = 0;
            SnapshotDownstream(e);
            bool localOnly = IsLocalOnlyEvent(eb.Name(eb.ClassOf(e.evt))) ||
                             e.path.find(".Seq_KillStreak_Poppup.") != std::string::npos;   // v0.21.235 (E4533-1): each game cleans up its own popups
            // v0.15.0 (3-player session fix 6: the host's own weapon bench opened on both clients): a use that opens
            // a personal screen stays with the player who used it.
            if (send && !localOnly && e.isUsed) {
                const std::string personal = PersonalUseWhy(e.evt);
                if (!personal.empty()) {
                    localOnly = true;
                    if (m_logged < kMaxLoggedPerWorld) { ++m_logged; Log("KismetSync: our use of " + e.path + " opens a personal screen (" + personal + "); not sent"); }
                }
            }
            if (send && !localOnly) {
                KismetEventPacket p{};
                p.triggerCount = e.lastCount;
                p.outputMask = mask;
                p.pathHash = e.hash;
                CopyToField(p.path, e.path);
                if (UObject* orig = Field<UObject*>(e.evt, SeqEvent_Originator))
                    if (!eb.IsPendingKill(orig)) CopyToField(p.originator, OriginatorName(e.path, orig));   // v0.21.234
                net.Broadcast(CH_WORLD, p, true);
                WorldOrder::Get().Sent(WorldOrder::Event, e.path, now - since);   // v0.21.205
                ++m_sent;
            }
            if (((send && !localOnly) || m_watch) && m_logged < kMaxLoggedPerWorld) {
                ++m_logged;
                char line[64];
                snprintf(line, sizeof(line), " (count %d, outputs 0x%X)", e.lastCount, mask);
                Log(std::string("KismetSync: ") + (send ? "sent " : "fired ") + e.path + line);
            }
        }
    }
}

void KismetSync::ClientReportUses(double now) {
    EngineBridge& eb = EngineBridge::Get();
    NetManager& net = NetManager::Get();
    const bool send = net.IsHandshaken() && eb.InMission() && SameMapName(WorldSync::Get().HostMap(), eb.MapName());
    for (auto& e : m_events) {
        if ((!e.isUsed && !e.isDamage) || !e.evt || !Alive(e)) continue;   // v0.18.74 (O3): our own shot's TakeDamage events too
        const int32_t c = Field<int32_t>(e.evt, SeqEvent_TriggerCount);
        if (c < e.lastCount) { e.lastCount = c; SnapshotDownstream(e); continue; }
        if (c > e.lastCount && e.pendingSinceMs <= 0) {      // Activate() (host events) already moved lastCount
            e.pendingSinceMs = now;
            e.pendingCount = c;
            e.impulseMask = ImpulseMask(e);
        }
        if (e.pendingSinceMs <= 0 || now - e.pendingSinceMs < kOutputSettleMs) continue;
        const uint32_t mask = e.impulseMask | FiredOutputs(e);
        e.lastCount = std::max(c, e.pendingCount);
        e.pendingSinceMs = 0;
        SnapshotDownstream(e);
        if (!send) continue;
        if (e.helmLocal) continue;           // v0.18.125: our own galaxy map, flown under the helm, is never the host's
        if (e.isDamage) {   // v0.18.74 (QA review O3): the host fires it too (Kismet glass: the Mars window), with our squadmate
            // not for pawns: damage to the host's characters goes as damage reports, and the host's own TakeDamage fires those
            UObject* dOrig = Field<UObject*>(e.evt, SeqEvent_Originator);
            if (!dOrig || eb.IsPendingKill(dOrig) || eb.IsA(dOrig, "Pawn")) continue;
            KismetUseRequestPacket d{};
            d.flags = kUseFlagDamage;
            d.triggerCount = e.lastCount;
            d.outputMask = mask;
            d.pathHash = e.hash;
            CopyToField(d.path, e.path);
            if (UObject* orig = Field<UObject*>(e.evt, SeqEvent_Originator))
                if (!eb.IsPendingKill(orig)) CopyToField(d.originator, OriginatorName(e.path, orig));   // v0.21.234
            net.SendToHost(CH_WORLD, d, true);
            if (m_logged < kMaxLoggedPerWorld) { ++m_logged; Log("KismetSync: our damage fired " + e.path + "; asked the host to fire it too"); }
            continue;
        }
        const std::string personal = PersonalUseWhy(e.evt);   // v0.11.0: benches, datapads, lockers... stay ours
        if (!personal.empty()) {
            // v0.18.0 (P4.1): our screen stays ours, but what the use gives (armor, a weapon, credits) is the squad's.
            const auto awards = AwardOpsOf(e.evt);
            if (!awards.empty() && personal != "store" && personal != "weapon bench") {
                KismetUseRequestPacket a{};
                a.flags = kUseFlagAward;
                a.triggerCount = e.lastCount;
                a.pathHash = e.hash;
                CopyToField(a.path, e.path);
                if (UObject* orig = Field<UObject*>(e.evt, SeqEvent_Originator))
                    if (!eb.IsPendingKill(orig)) CopyToField(a.originator, eb.FullPath(orig, 12));
                net.SendToHost(CH_WORLD, a, true);
                Log("KismetSync: we used " + e.path + ": a personal screen (" + personal + ") that gives the squad " +
                    std::to_string(awards.size()) + " item(s) (" + eb.Name(eb.ClassOf(awards[0])) + "...); asked the host to award them");
                continue;
            }
            if (m_logged < kMaxLoggedPerWorld) { ++m_logged; Log("KismetSync: we used " + e.path + ": a personal screen (" + personal + "), not sent to the host"); }
            continue;
        }
        KismetUseRequestPacket p{};
        p.triggerCount = e.lastCount;
        p.outputMask = mask;
        p.pathHash = e.hash;
        CopyToField(p.path, e.path);
        if (UObject* orig = Field<UObject*>(e.evt, SeqEvent_Originator))
            if (!eb.IsPendingKill(orig)) CopyToField(p.originator, eb.FullPath(orig, 12));
        net.SendToHost(CH_WORLD, p, true);
        char line[64];
        snprintf(line, sizeof(line), " (count %d, outputs 0x%X)", e.lastCount, mask);
        std::string origDesc;   // v0.11.0: what was used (for the personal-screen list)
        if (UObject* orig = Field<UObject*>(e.evt, SeqEvent_Originator))
            if (!eb.IsPendingKill(orig)) origDesc = " [" + eb.NameWithNumber(orig) + ", " + eb.Name(eb.ClassOf(orig)) + "]";
        Log("KismetSync: we used " + e.path + origDesc + line + "; asked the host to fire it");
    }
}

// v0.21.275 (E657-1; the user, 30 Dec: only where they can't travel separately safely): the mission lifts a use starts and nobody can call back
// (docs/LE3/research/LIFTS.md). A player's press on one waits until Shepard stands on the platform; else the lift left the host below
struct OneWayLift { const char* event; const char* platform; float lo[3] = {}; float hi[3] = {}; };   // no platform: the cabin's box
static const OneWayLift kOneWayLifts[] = {
    { "biod_cat003_230cseclift.theworld.persistentlevel.main_sequence.elevator.seqevent_used_0", "biod_cat003_230cseclift.theworld.persistentlevel.interpactor_1" },
    { "biod_gth002_210tower.theworld.persistentlevel.main_sequence.elevator.seqevent_used_1", "biod_gth002_210tower.theworld.persistentlevel.interpactor_5",
      { 79226.0f, -23100.0f, 2150.0f }, { 79804.0f, -22430.0f, 2500.0f } },   // v0.21.277 (E708-1): at the bottom one stands on BlockingVolume_17, which fills its floor
    { "biod_gth001_560gethries.theworld.persistentlevel.main_sequence.levelevents.seqevent_used_0", "biod_gth001_560gethries.theworld.persistentlevel.interpactor_3",
      { -716.0f, 34939.0f, 16590.0f }, { -195.0f, 36073.0f, 16930.0f } },       // v0.21.277: the same, BlockingVolume_43
    { "biod_lev002_100shuttledrop.theworld.persistentlevel.main_sequence.elevator.seqevent_used_0", "biod_lev002_100shuttledrop.theworld.persistentlevel.interpactor_6" },
    { "biod_lev002_300elevator.theworld.persistentlevel.main_sequence.seqevent_used_0", "biod_lev002_300elevator.theworld.persistentlevel.interpactor_8" },
    { "biod_cit004_250elevator.theworld.persistentlevel.main_sequence.seqevent_used_1", "biod_cit004_250elevator.theworld.persistentlevel.interpactor_4" },
    { "biod_cermir_725trans.theworld.persistentlevel.main_sequence.father_confrontation.seqevent_used_0", "biod_cermir_725trans.theworld.persistentlevel.interpactor_4",
      { 22640.0f, -6340.0f, 470.0f }, { 23000.0f, -5900.0f, 800.0f } },         // v0.21.277: the same, 700ThirdFlr_B's BlockingVolume_34
    { "biod_lev003_050global.theworld.persistentlevel.main_sequence.elevator_secondfloor.seqevent_used_0", "bioa_lev003_160collectorship.theworld.persistentlevel.interpactor_18",
      { 9540.0f, 15065.0f, 28740.0f }, { 9920.0f, 15465.0f, 29100.0f } },     // v0.21.278: 050Global's BlockingVolume_1; the platform's size, the volume is wider
    // its cabin stands still while the next floor streams in: between its doors (y 450 and 1050) and its blocking volumes
    { "biod_citsam_710elvt.theworld.persistentlevel.main_sequence.04_elevator.seqevent_used_1", nullptr, { -450.0f, 440.0f, -10200.0f }, { 330.0f, 1030.0f, -9850.0f } },
    // v0.21.279 (E408-1): the same button's second event; it ran on every press that waited, and blocks saving until the ride
    { "biod_citsam_710elvt.theworld.persistentlevel.main_sequence.01_stream_actors.seqevent_used_0", nullptr, { -450.0f, 440.0f, -10200.0f }, { 330.0f, 1030.0f, -9850.0f } },
};

bool KismetSync::LiftWaitsForShepard(uint8_t slot, const std::string& path) {
    const OneWayLift* lift = nullptr;
    for (const auto& l : kOneWayLifts) if (_stricmp(path.c_str(), l.event) == 0) lift = &l;
    if (!lift) return false;
    EngineBridge& eb = EngineBridge::Get();
    std::string on;
    AActor* a = eb.PlayerPawn();
    if (lift->hi[0] > lift->lo[0] && a) {   // v0.21.277: a box, alone or beside the platform
        const FVector at = eb.Location(a);
        if (at.X > lift->lo[0] && at.X < lift->hi[0] && at.Y > lift->lo[1] && at.Y < lift->hi[1] && at.Z > lift->lo[2] && at.Z < lift->hi[2]) {
            Log("KismetSync: Player " + std::to_string(slot + 1) + " used the lift " + path + ": it goes, our Shepard is inside the cabin's box");   // v0.21.279
            return false;
        }
        char b[80];
        snprintf(b, sizeof(b), "(%.0f, %.0f, %.0f), outside the cabin", at.X, at.Y, at.Z);
        on = b;
    }
    for (int i = 0; lift->platform && i < 8 && a && eb.IsLiveObject(a); ++i) {
        a = Field<AActor*>(a, Actor_Base);
        if (!a || !eb.IsLiveObject(a)) break;
        const std::string name = eb.FullPath(a, 12);
        if (_stricmp(name.c_str(), lift->platform) == 0) {
            const FVector at = eb.Location(eb.PlayerPawn());
            char b[80];
            snprintf(b, sizeof(b), " at (%.0f, %.0f, %.0f)", at.X, at.Y, at.Z);
            Log("KismetSync: Player " + std::to_string(slot + 1) + " used the lift " + path + ": it goes, our Shepard stands on its platform" + b);   // v0.21.279
            return false;
        }
        on += (on.empty() ? "" : " on ") + eb.NameWithNumber(a);
    }
    const std::string who = "Player " + std::to_string(slot + 1);
    Log("KismetSync: " + who + " used the lift " + path + ": it waits, our Shepard isn't aboard (stands on " + (on.empty() ? std::string("nothing known") : on) + ")");
    const double now = EngineBridge::NowMs();
    if (slot < kMaxPlayers && now - m_liftToldMs[slot] >= 5000.0) {
        m_liftToldMs[slot] = now;
        CoopHud::Get().SendChat("[co-op] " + who + " is at the lift. It waits for Shepard: the host steps aboard and presses the button.");
    }
    return true;
}

// v0.21.279 (E4742-1): a button the level has switched off (SFXSeqAct_SetTargetable) can't be selected or used by the host's own player either
static bool UsedUp(UObject* button) {
    EngineBridge& eb = EngineBridge::Get();
    if (!button || !eb.IsLiveObject(button) || !eb.IsA(button, "SFXPointOfInterest")) return false;
    auto& mods = Field<TArray<UObject*>>(button, Actor_Modules);
    for (int i = 0; mods.Data && i < std::min(mods.Count, 64); ++i)
        if (mods.Data[i] && eb.IsLiveObject(mods.Data[i]) && eb.IsA(mods.Data[i], "SFXSimpleUseModule"))
            return !(Field<uint32_t>(mods.Data[i], SelectionModule_Flags) & (SelectionModule_bTargetable | SelectionModule_bCombatTargetable));
    return false;
}

static bool IsOneWayLift(const std::string& path);   // below, by the lifts

void KismetSync::HandleUseRequest(uint8_t slot, const KismetUseRequestPacket& p) {
    EngineBridge& eb = EngineBridge::Get();
    const std::string who = "Player " + std::to_string(slot + 1);
    if (p.flags & kUseFlagHub) { HandleHubUse(slot, p); return; }   // v0.18.2 (protocol 433, P6.3): asked first (HubUses.cpp)
    if (!GameState::Get().Settings().kismetSync.load() || !eb.InMission()) return;
    const std::string path = p.path;
    Entry* e = FindEvent(p.pathHash, path, std::string(p.originator), 0x7FFFFFFF);   // v0.21.234
    if (!e || (!e->isUsed && !e->isDoor && !e->isDamage)) { Log("KismetSync: " + who + " used " + path + ": no such Used event here, ignored"); return; }
    const int32_t here = Field<int32_t>(e->evt, SeqEvent_TriggerCount);
    // v0.18.74 (QA review O3): a client's own shot fired this TakeDamage event (Kismet glass); fire it here with its squadmate
    if (p.flags & kUseFlagDamage) {
        if (!e->isDamage) { Log("KismetSync: " + who + "'s damage event " + path + " isn't a TakeDamage event here; ignored"); return; }
        if (here >= p.triggerCount) { Log("KismetSync: " + who + "'s damage fired " + path + ": already fired here"); return; }
        APawn* compD = SquadManager::Get().FindCompanion(SquadManager::Get().ClaimOf(slot));
        const bool okD = Activate(*e, p.outputMask, (who + " damage").c_str(), std::string(p.originator), compD);
        Log("KismetSync: " + who + "'s damage fired " + path + (okD ? "; fired here too" : "; REFUSED here"));
        return;
    }
    if (p.flags & kUseFlagAward) {                       // v0.18.0 (protocol 431, P4.1): only the awards, no screen here
        if (here >= p.triggerCount) { Log("KismetSync: " + who + " used " + path + ": its awards were given here already"); return; }
        int started = 0;
        std::string names;
        for (UObject* op : AwardOpsOf(e->evt)) {
            Parms::ForceActivateInput f{ 0 };
            if (eb.Call(op, "ForceActivateInput", "SequenceOp", &f)) { ++started; if (names.size() < 160) names += (names.empty() ? "" : ", ") + eb.NameWithNumber(op); }
        }
        Field<int32_t>(e->evt, SeqEvent_TriggerCount) = std::max(here, p.triggerCount);   // ours can't give it a second time
        e->lastCount = Field<int32_t>(e->evt, SeqEvent_TriggerCount);
        Log("KismetSync: " + who + " used " + path + " (a personal screen there): started its " + std::to_string(started) + " award(s) here" +
            (names.empty() ? "" : " (" + names + ")"));
        return;
    }
    const bool press = (p.flags & kUseFlagPress) != 0;   // v0.17.0 (protocol 430): a Use press, not a count the client reached
    if (press) {
        double& last = m_lastPressFrom[std::to_string(slot) + "|" + path];
        const double nowMs = EngineBridge::NowMs();
        if (nowMs - last < 400.0) return;                 // one fire per press (P4.6: the ladder was sent ~6 times a second)
        last = nowMs;
    } else if (here >= p.triggerCount) { Log("KismetSync: " + who + " used " + path + ": already fired here"); return; }
    const std::string personal = PersonalUseWhy(e->evt);   // v0.11.0: never open a client's screen on the host
    if (!personal.empty()) { Log("KismetSync: " + who + " used " + path + ": a personal screen (" + personal + "), not fired here"); return; }
    // The client may only use what its squadmate stands next to (the host's copy of it is there too).
    UObject* originator = ResolveOriginator(*e, std::string(p.originator));
    APawn* comp = SquadManager::Get().FindCompanion(SquadManager::Get().ClaimOf(slot));
    AActor* stands = comp;
    if (WalkBodies::Get().MissionWalk()) { stands = WalkBodies::Get().VisibleBodyFor(slot); comp = nullptr; }   // v0.21.258 (E211-1)
    if (originator && stands && eb.IsA(originator, "Actor")) {
        // v0.17.0: a press was selectable in the client's game, so its squadmate stood in reach there; ours lags by a beat.
        const float useDist = e->isUsed ? Field<float>(e->evt, SeqEventUsed_InteractDistance) : 200.0f;   // door events have no distance
        const float reach = press ? std::max(useDist * 3.0f, 1200.0f) : std::max(useDist * 2.0f, 400.0f);
        const float dist = (eb.Location(stands) - eb.Location(static_cast<AActor*>(originator))).Size();
        if (dist > reach) {
            char line[200];
            snprintf(line, sizeof(line), ": refused, %s is %.0f units from it here (reach %.0f)", eb.NameWithNumber(stands).c_str(), dist, reach);
            Log("KismetSync: " + who + " used " + path + line);
            return;
        }
    }
    // v0.18.0 (P2.4): a door press opens the host's door the game's way (SFXDoor.OnUse fires its interaction and state
    // events here, which every client then gets as host events).
    if (e->isDoor) {
        if (!originator || !eb.IsA(originator, "SFXDoor")) { Log("KismetSync: " + who + " used door event " + path + ": its door isn't here"); return; }
        // v0.18.6 (T4.1): a door whose interaction runs a story step (an airlock, decontamination, a sealed door) needs the
        // host within 15 m and the host's OK, as hub story uses do.
        const std::string story = StoryChainOf(e->evt);
        if (!story.empty()) {
            const std::string what = "open " + eb.NameWithNumber(originator) + " (it starts a story step)";
            APawn* me = eb.PlayerPawn();
            const float d = me ? (eb.Location(me) - eb.Location(static_cast<AActor*>(originator))).Size() : 1e9f;
            if (d > CutsceneWatch::kHubWatchUnits) {
                SendHubResult(slot, HubUseResultCode::TooFar, HubUseGroup::Story, p.pathHash, what);
                Log("KismetSync: " + who + " used " + eb.NameWithNumber(originator) + ": its interaction runs " + story + "; our Shepard is " +
                    std::to_string(static_cast<int>(d)) + " units away: told them to bring the host");
                return;
            }
            if (m_prompt.open || CutsceneWatch::LocalSceneRunning()) {
                SendHubResult(slot, HubUseResultCode::Busy, HubUseGroup::Story, p.pathHash, what);
                Log("KismetSync: " + who + " used story door " + eb.NameWithNumber(originator) + "; busy");
                return;
            }
            m_prompt = HubPrompt{};
            m_prompt.open = true;
            m_prompt.door = true;
            m_prompt.slot = slot;
            m_prompt.group = HubUseGroup::Story;
            m_prompt.hash = p.pathHash;
            m_prompt.sinceMs = EngineBridge::NowMs();
            m_prompt.path = e->path;
            m_prompt.originator = SafeString(p.originator);
            m_prompt.what = what;
            ApplyPromptHold();                       // v0.18.30 (C1)
            SendHubResult(slot, HubUseResultCode::Asking, HubUseGroup::Story, p.pathHash, what);
            const CoopSettings& c = GameState::Get().Settings();
            Log("KismetSync: " + who + " used story door " + eb.NameWithNumber(originator) + " (its interaction runs " + story + "); asking the host: " +
                KeyName(c.keyHubAccept.load()) + " accepts, " + KeyName(c.keyHubDecline.load()) + " declines (" +
                std::to_string(static_cast<int>(m_prompt.lengthMs / 1000.0)) + " s)");
            // v0.18.22 (WORKLIST_2026-10-27 S10: only the asking client saw "Waiting for the host..."): every player gets a line
            CoopHud::Get().SendChat("[co-op] " + who + " asked the host to open a story door; waiting for the host's answer.");
            return;
        }
        OpenDoorForClient(slot, originator, who);
        return;
    }
    if (press && here > 0 && UsedUp(originator)) {   // v0.21.279 (E4742-1)
        Log("KismetSync: " + who + " used " + path + ": used here already (" + std::to_string(here) + "x) and the level has taken " + eb.NameWithNumber(originator) +
            " away since; not run again");
        return;
    }
    if (LiftWaitsForShepard(slot, e->path)) return;   // v0.21.275 (E657-1); v0.21.277: a use by a client without a squadmate too
    const bool ok = Activate(*e, p.outputMask, (who + " use").c_str(), std::string(p.originator), comp);   // v0.11.0: comp as instigator too
    // v0.17.0 (P2.2): a press the game refused here still runs (the client's game allowed it): start its outputs directly;
    // the count rises, so every client gets the event as usual.
    if (!ok && press) ForceOutputs(*e, p.outputMask ? p.outputMask : 1u, here + 1);
    // v0.21.285 (E367-1): both moved lastCount, so HostPoll never sent the press and the lift started up to 4.75 s late on the clients
    if (IsOneWayLift(e->path) && Field<int32_t>(e->evt, SeqEvent_TriggerCount) > here) {
        e->lastCount = here;
        Log("KismetSync: " + who + "'s press on the lift " + path + " goes to every player, like our own");
    }
}

bool KismetSync::OpenDoorForClient(uint8_t slot, UObject* originator, const std::string& who) {
    EngineBridge& eb = EngineBridge::Get();
    APawn* comp = WalkBodies::Get().MissionWalk() ? nullptr : SquadManager::Get().FindCompanion(SquadManager::Get().ClaimOf(slot));   // v0.21.258
    {
        Parms::DoorOnUse u{ comp ? static_cast<void*>(comp) : static_cast<void*>(SquadManager::Get().LocalShepard()) };
        const uint8_t before = Field<uint8_t>(originator, Door_CurrentDoorState);
        const bool called = eb.Call(originator, "OnUse", "SFXDoor", &u);
        // v0.18.1 (Cowork X8 "0 -> 0"): a door without m_bOpenWhenInteractedWhileUnlocked is opened by its Kismet (the
        // interaction event's output), not by OnUse, so its state changes later.
        const bool selfOpening = (Field<uint32_t>(originator, Door_Flags3D4) & Door_bOpenWhenInteracted) != 0;
        Log("KismetSync: " + who + " used " + eb.NameWithNumber(originator) + " (door state " + std::to_string(before) + " -> " +
            std::to_string(Field<uint8_t>(originator, Door_CurrentDoorState)) + "): " +
            (called ? std::string("SFXDoor.OnUse called; ") + (selfOpening ? "the door opens itself" : "its Kismet opens it (the interaction event ran)")
                    : std::string("OnUse FAILED")));
        return called;
    }
}

std::string KismetSync::NormalizePath(const std::string& path) {
    static const char* kRuntime[] = { "SequenceReference_", "PrefabSequence_", "PrefabInstance_" };
    std::string out;
    size_t start = 0;
    while (start <= path.size()) {
        size_t dot = path.find('.', start);
        if (dot == std::string::npos) dot = path.size();
        std::string part = path.substr(start, dot - start);
        const size_t dup = part.find("_AttachDup_");
        if (dup != std::string::npos) part = part.substr(0, dup + 11) + "#";
        for (const char* k : kRuntime)
            if (part.rfind(k, 0) == 0) { part = std::string(k) + "#"; break; }
        out += (out.empty() ? "" : ".") + part;
        start = dot + 1;
    }
    return out;
}

void KismetSync::IndexNormalized() {
    if (m_byNormFor == m_events.size()) return;         // rebuilt whenever the event list changed
    m_byNorm.clear();
    for (size_t i = 0; i < m_events.size(); ++i) {
        const std::string n = NormalizePath(m_events[i].path);
        if (n != m_events[i].path) m_byNorm.emplace(n, i);
    }
    m_byNormFor = m_events.size();
}

// v0.21.234: what an event fired on, for the other side: an enemy an attached copy hangs on by its net id (spawned pawns' names differ)
std::string KismetSync::OriginatorName(const std::string& path, UObject* orig) {
    EngineBridge& eb = EngineBridge::Get();
    if (path.find("_AttachDup_") != std::string::npos && eb.IsA(orig, "BioPawn") && !SquadManager::Get().IsPartyPawn(static_cast<APawn*>(orig)))
    {
        const std::string leaf = path.substr(path.rfind('.') + 1);   // v0.21.235: the event's own name too, the path may be cut
        return "@" + std::to_string(CombatSync::Get().NetIdOf(static_cast<APawn*>(orig))) + " " + leaf.substr(0, leaf.find("_AttachDup_"));
    }
    return eb.FullPath(orig, 12);
}

// v0.21.234 (E4519-2, me3-qa 004519): the host's event here. A copy made by "attach to event" goes by what it is attached to, not by its number
KismetSync::Entry* KismetSync::FindEvent(uint32_t hash, const std::string& path, const std::string& originator, int32_t hostCount) {
    EngineBridge& eb = EngineBridge::Get();
    Entry* byName = FindByHash(hash, path);
    auto ownerOf = [&](Entry& e) -> UObject* {
        UObject* o = Field<UObject*>(e.evt, SeqEvent_Originator);
        return o && eb.IsLiveObject(o) && !eb.IsPendingKill(o) ? o : nullptr;
    };
    if (originator.empty() || (originator[0] != '@' && path.find("_AttachDup_") == std::string::npos)) {
        if (byName) return byName;
    } else if (originator[0] == '@') {
        const uint32_t id = static_cast<uint32_t>(std::strtoul(originator.c_str() + 1, nullptr, 10));
        Entry* best = nullptr;
        Entry* loose = nullptr;                          // a copy no standing pawn owns, not fired yet
        std::vector<size_t> copies;
        if (path.size() + 1 >= static_cast<size_t>(kMaxKismetPath)) {   // v0.21.235 (E4533-1): cut in the packet
            const size_t sp = originator.find(' ');
            const std::string leaf = sp == std::string::npos ? std::string() : "." + originator.substr(sp + 1) + "_AttachDup_";
            for (size_t i = 0; !leaf.empty() && i < m_events.size(); ++i)
                if (m_events[i].path.compare(0, path.size(), path) == 0 && m_events[i].path.find(leaf) != std::string::npos) copies.push_back(i);
        } else {
            IndexNormalized();
            auto range = m_byNorm.equal_range(NormalizePath(path));
            for (auto it = range.first; it != range.second; ++it) if (it->second < m_events.size()) copies.push_back(it->second);
        }
        for (const size_t i : copies) {
            Entry& e = m_events[i];
            if (!e.evt || !Alive(e)) continue;
            UObject* o = ownerOf(e);
            if (!o || !eb.IsA(o, "BioPawn") || CombatSync::Get().NetIdOf(static_cast<APawn*>(o)) != id) {
                const bool stands = o && eb.IsA(o, "BioPawn") && !eb.IsDownOrDead(static_cast<APawn*>(o));
                if (!stands && !loose && Field<int32_t>(e.evt, SeqEvent_TriggerCount) < hostCount) loose = &e;
                continue;
            }
            if (&e == byName) return byName;
            if (!best || Field<int32_t>(e.evt, SeqEvent_TriggerCount) < Field<int32_t>(best->evt, SeqEvent_TriggerCount)) best = &e;
        }
        if (best) {
            if (m_logged < kMaxLoggedPerWorld) { ++m_logged; Log("KismetSync: host event " + path + " is " + best->path + " here (attached to the same enemy)"); }
            return best;
        }
        UObject* o = byName ? ownerOf(*byName) : nullptr;
        if (byName && (!o || !eb.IsA(o, "BioPawn") || eb.IsDownOrDead(static_cast<APawn*>(o)))) return byName;
        if (loose) return loose;                         // that enemy isn't here: its count still has to go on
        if (byName && m_dupNotOurs.size() < 64 && m_dupNotOurs.insert(path).second)
            Log("KismetSync: host event " + path + " is for enemy " + originator.substr(1) + "; here that number is " + eb.NameWithNumber(o) + "'s, not fired");
        return nullptr;
    } else if (byName) {
        UObject* o = ownerOf(*byName);
        if (o && eb.FullPath(o, 12) == originator) return byName;
        if (Entry* e = FindAttachDup(path, originator)) return e;
        return byName;
    }
    if (Entry* e = FindAttachDup(path, originator)) return e;
    return FindNormalized(path, originator, hostCount);
}

KismetSync::Entry* KismetSync::FindNormalized(const std::string& path, const std::string& originatorPath, int32_t hostCount) {
    const std::string norm = NormalizePath(path);
    if (norm == path) return nullptr;                   // nothing runtime-numbered in it: the exact lookup already failed
    IndexNormalized();
    EngineBridge& eb = EngineBridge::Get();
    const std::string normOrig = originatorPath.empty() ? std::string() : NormalizePath(originatorPath);
    Entry* best = nullptr;
    int bestScore = -1;
    auto range = m_byNorm.equal_range(norm);
    for (auto it = range.first; it != range.second; ++it) {
        if (it->second >= m_events.size()) continue;
        Entry& e = m_events[it->second];
        if (!e.evt || !Alive(e)) continue;
        int score = 0;
        if (!normOrig.empty()) {
            UObject* o = Field<UObject*>(e.evt, SeqEvent_Originator);
            if (o && !eb.IsPendingKill(o) && NormalizePath(eb.FullPath(o, 12)) == normOrig) score += 2;
        }
        if (Field<int32_t>(e.evt, SeqEvent_TriggerCount) < hostCount) score += 1;   // not fired here yet
        if (score > bestScore) { bestScore = score; best = &e; }
    }
    if (best && m_logged < kMaxLoggedPerWorld) { ++m_logged; Log("KismetSync: host event " + path + " is " + best->path + " here (runtime copy)"); }
    return best;
}

void KismetSync::ShipElevatorWatch(double now) {
    EngineBridge& eb = EngineBridge::Get();
    for (auto& e : m_events) {
        if (!e.isUsed || !e.evt || !Alive(e)) continue;
        const int32_t c = Field<int32_t>(e.evt, SeqEvent_TriggerCount);
        if (c <= e.lastCount) { if (c < e.lastCount) e.lastCount = c; continue; }
        e.lastCount = c;
        std::string what = e.path;
        if (UObject* orig = Field<UObject*>(e.evt, SeqEvent_Originator)) if (!eb.IsPendingKill(orig)) what += std::string(" ") + eb.Name(orig);
        for (char& ch : what) ch = static_cast<char>(std::tolower(static_cast<unsigned char>(ch)));
        if (what.find("elev") == std::string::npos && what.find("lift") == std::string::npos) continue;
        Log("KismetSync: we used the ship's elevator (" + e.path + ", count " + std::to_string(c) + ")" +
            (now < m_elevTraceUntilMs ? "" : "; logging its calls for 30 s"));
        if (now >= m_elevTraceUntilMs) {
            m_elevTraceUntilMs = now + 30000.0;
            eb.StartFuncTrace(30.0, "elev");
        }
    }
}

void KismetSync::ProbeAwardUse() {
    EngineBridge& eb = EngineBridge::Get();
    for (auto& e : m_events) {
        if (!e.isUsed || !e.evt || !Alive(e)) continue;
        const auto awards = AwardOpsOf(e.evt);
        if (awards.empty()) continue;
        const int32_t count = Field<int32_t>(e.evt, SeqEvent_TriggerCount);
        const std::string line = "kismetuse path=" + e.path + " award=1 count=" + std::to_string(count + 1);
        Log("KismetSync: awarduse: " + e.path + " (screen: " + (ScreenOf(e).empty() ? std::string("none") : ScreenOf(e)) + ") awards " +
            std::to_string(awards.size()) + " (" + eb.Name(eb.ClassOf(awards[0])) + "...); inject " + line);
        InjectSpec spec;
        std::string why;
        if (!BuildInjectPacket(line, spec, why) || !NetManager::Get().InjectPacket(spec.fromSlot, spec.bytes, why)) Log("KismetSync: awarduse refused: " + why);
        return;
    }
    Log("KismetSync: awarduse: no Used event here leads to an award (" + std::to_string(m_events.size()) + " events scanned)");
}

void KismetSync::UseGate(bool on) {
    int changed = 0;
    for (auto& e : m_events) {
        // v0.18.0 (P2.4, 20:59:01 and 20:41:53: a client's own door interaction ran Cover_Movement_Tutorial and the helmet
        // matinee before the host): door interaction events are the host's too.
        if ((!e.isUsed && !e.isDoor) || !e.evt || !Alive(e)) continue;
        uint32_t& flags = Field<uint32_t>(e.evt, SeqEvent_Flags);
        if (!on) {
            if (e.useGated) { flags |= SeqEvent_bEnabled; e.useGated = false; ++changed; }
            continue;
        }
        if (e.useGated && e.isDoor && !ScreenOf(e).empty()) {   // v0.21.191: locked by the plot since: its message is ours again
            flags |= SeqEvent_bEnabled;
            e.useGated = false;
            if (m_useGated > 0) --m_useGated;
            continue;
        }
        if (e.useGated || e.benchBlocked || e.blockedByUs || !(flags & SeqEvent_bEnabled)) continue;
        if (!ScreenOf(e).empty()) continue;            // personal screens (datapads, stores) stay ours
        flags &= ~SeqEvent_bEnabled;
        e.useGated = true;
        ++changed;
    }
    if (on && changed) {
        m_useGated += changed;
        Log("KismetSync: " + std::to_string(changed) + " more use events go through the host for us (" + std::to_string(m_useGated) +
            " in all; Use asks the host, its event runs here; as a walk body for doors only)");
    } else if (!on && changed) {
        Log("KismetSync: our " + std::to_string(changed) + " use events are ours again");
        m_useGated = 0;
    }
}

int KismetSync::ClientUsePress(double now, UObject* forced) {   // v0.18.28 (A4): forced = the probe's `use <actor>`
    EngineBridge& eb = EngineBridge::Get();
    if (!forced) {
        const CoopSettings& c = GameState::Get().Settings();
        const bool down = Gamepad::KeyDown(LootSync::UseKey()) || PadCombo::Single(c.padUse.load());
        const bool pressed = down && !m_useWasDown;
        m_useWasDown = down;
        if (!pressed || now - m_lastPressMs < 400.0) return 0;
    }
    const int mode = eb.CurrentGameMode();
    if (mode == 3 || mode == 4 || mode == 5 || (mode >= 7 && mode <= 11)) return 0;   // wheels, conversations, menus
    UObject* pc = eb.PC();
    UObject* sel = (pc && eb.IsA(pc, "BioPlayerController")) ? Field<UObject*>(pc, BioPC_PlayerSelection) : nullptr;
    UObject* target = forced ? forced : sel ? Field<UObject*>(sel, PlayerSelection_CurrentTarget) : nullptr;
    // v0.18.8b (WORKLIST_2026-10-22c M3: Player 3's Liara pressed at the Mars airlock twice with "target none" while
    // Player 2's Kaidan got the door as its target): with no selection, the nearest door whose use goes through the host,
    // within 250 units in front of the squadmate we control, is the target
    bool fallback = false;
    if (!target || eb.IsPendingKill(target)) {
        APawn* me = WalkBodies::Get().MissionWalk() ? eb.PlayerPawn() : SquadManager::Get().PossessedPawn();   // v0.21.258
        if (!me || !eb.IsLiveObject(me)) return 0;
        const FVector at = eb.Location(me);
        const double yaw = eb.Rotation(me).Yaw * (6.283185307179586 / 65536.0);
        float best = 250.0f;
        for (auto& e : m_events) {
            if (!e.useGated || !e.isDoor || !e.evt || !Alive(e)) continue;
            UObject* orig = Field<UObject*>(e.evt, SeqEvent_Originator);
            if (!orig) orig = ResolveOriginator(e, std::string());
            if (!orig || eb.IsPendingKill(orig) || !eb.IsA(orig, "Actor")) continue;
            // v0.21.200 (me3-qa 004287: a use of an open story door still asked the host to open it): Use is the run and cover key too
            if (eb.IsA(orig, "SFXDoor") && Field<uint8_t>(orig, Door_CurrentDoorState) == EDS_Open) continue;
            FVector d = eb.Location(static_cast<AActor*>(orig)) - at;
            const float dist = d.Size();
            if (dist >= best) continue;
            d.Z = 0.0f;
            const float len = d.Size2D();
            if (len > 1.0f && (d.X * static_cast<float>(std::cos(yaw)) + d.Y * static_cast<float>(std::sin(yaw))) / len < 0.3f) continue;
            best = dist;
            target = orig;
        }
        if (!target) return 0;
        fallback = true;
    }
    int sent = 0;
    const bool walking = WalkBodies::Get().MissionWalk();   // v0.21.258 (E211-1): a walk body asks for doors only
    bool doorSent = false;                         // v0.18.0: one OnUse per press, however many events the door has
    Entry* notAsked = nullptr;                     // v0.21.264
    for (auto& e : m_events) {
        if (!e.useGated || !e.evt || !Alive(e)) continue;
        UObject* orig = Field<UObject*>(e.evt, SeqEvent_Originator);
        if (!orig) orig = ResolveOriginator(e, std::string());
        if (orig != target) continue;
        if (walking && !e.isDoor) { notAsked = &e; continue; }
        if (e.isDoor && doorSent) continue;
        doorSent = doorSent || e.isDoor;
        KismetUseRequestPacket r{};
        r.flags = kUseFlagPress;
        r.triggerCount = Field<int32_t>(e.evt, SeqEvent_TriggerCount);
        r.pathHash = e.hash;
        CopyToField(r.path, e.path);
        CopyToField(r.originator, eb.FullPath(target, 12));
        NetManager::Get().SendToHost(CH_WORLD, r, true);
        Log("KismetSync: we pressed Use on " + eb.NameWithNumber(target) + (fallback ? " (not our selection: the nearest host door in front of us)" : "") +
            "; asked the host to fire " + e.path);
        ++sent;
    }
    if (!sent && notAsked) {                       // v0.21.264 (me3-qa RUNT2 000258, 000262): the press said nothing
        std::string why, what;
        HubGroupOf(notAsked->evt, why, what, target);
        m_answerLine = OwnSquadmateUse(notAsked->path, target) ? "That's the squadmate you play."
                       : what.find("talk to ") != std::string::npos ? "Only the host can start this talk."
                                                               : "Only the host can use this.";
        m_answerUntilMs = now + 4000.0;
        m_lastPressMs = now;
        Log("KismetSync: we pressed Use on " + eb.NameWithNumber(target) + " as a walk body (" + notAsked->path + "): nothing asked; on screen: " + m_answerLine);
        return 0;
    }
    if (sent) {
        m_lastPressMs = now;
        // v0.18.53 (3 Nov session: "Using SFXPointOfInterest_3..." stayed up after the host refused the use): no "..." (a wait
        // pop-up stays up until the status changes, and a refused mission use sends nothing back); a plain 4 s line
        GameState::Get().SetStatus("Using " + eb.NameWithNumber(target) + " through the host.");
    }
    return sent;
}

void KismetSync::ProbeUse(UObject* target) {
    EngineBridge& eb = EngineBridge::Get();
    if (!target || !eb.IsLiveObject(target) || !eb.IsA(target, "Actor")) { Log("KismetSync: use: no such actor"); return; }
    const double now = EngineBridge::NowMs();
    NetManager& net = NetManager::Get();
    std::string route = "none of ours";
    if (net.IsClient() && net.IsHandshaken()) {
        ScanSlice();
        if (m_hubGated) route = HubClientUsePress(now, target) ? "a hub request to the host" : "no hub request (see the line above)";
        else if (m_useGated) {
            const int n = ClientUsePress(now, target);
            route = n ? std::to_string(n) + " request(s) to the host" : "no request: none of the host-routed uses has it as its originator";
        }
    }
    UObject* pc = eb.PC();
    if (net.IsHost()) CutsceneWatch::Get().NoteHostUse(target);   // v0.18.31 (D1): a talk it starts is the host's own
    Parms::TryUse tu{ target, 0 };
    const bool called = pc && eb.IsA(pc, "BioPlayerController") && eb.Call(pc, "TryUse", "BioPlayerController", &tu);
    APawn* me = eb.PlayerPawn();
    const float d = me ? (eb.Location(static_cast<AActor*>(target)) - eb.Location(me)).Size() : -1.0f;
    Log("KismetSync: use " + eb.FullPath(target, 8) + " (" + std::to_string(static_cast<int>(d)) + " units from our " +
        (me ? eb.NameWithNumber(me) : std::string("pawn")) + "): our route: " + route + "; the game's TryUse: " +
        (!called ? std::string("not called") : tu.ReturnValue ? "used" : "refused (CanUse says no)"));
}

KismetSync::Entry* KismetSync::FindByHash(uint32_t hash, const std::string& path) {
    auto range = m_byHash.equal_range(hash);
    for (auto it = range.first; it != range.second; ++it) {
        if (it->second >= m_events.size()) continue;
        Entry& e = m_events[it->second];
        // v0.21.235 (E4533-1): the hash is the whole name's; a name that fills the packet's field was cut there
        const bool same = e.path == path || (path.size() + 1 >= static_cast<size_t>(kMaxKismetPath) && e.path.compare(0, path.size(), path) == 0);
        if (e.evt && same && Alive(e)) return &e;
    }
    return nullptr;
}

// v0.11.0 (two-PC: 16 "host event not found here" for ...SequenceReference_N.REF_PlayerCoverLocationMonitor.
// SFXSeqEvt_Touch_AttachDup_18): Kismet's "attach to event" copies an event at runtime and numbers the copy
// in creation order, so the number differs between machines. Match the path without the number, and the
// originator the host sent.
KismetSync::Entry* KismetSync::FindAttachDup(const std::string& path, const std::string& originatorPath) {
    const size_t cut = path.rfind("_AttachDup_");
    if (cut == std::string::npos) return nullptr;
    const std::string base = path.substr(0, cut + 11);   // "..._AttachDup_"
    EngineBridge& eb = EngineBridge::Get();
    Entry* best = nullptr;
    for (auto& e : m_events) {
        if (!e.evt || e.path.size() <= base.size() || e.path.compare(0, base.size(), base) != 0 || !Alive(e)) continue;
        if (!originatorPath.empty()) {
            UObject* o = Field<UObject*>(e.evt, SeqEvent_Originator);
            if (!o || eb.IsPendingKill(o) || eb.FullPath(o, 12) != originatorPath) continue;
        }
        if (!best || Field<int32_t>(e.evt, SeqEvent_TriggerCount) < Field<int32_t>(best->evt, SeqEvent_TriggerCount)) best = &e;
    }
    if (best && m_logged < kMaxLoggedPerWorld) { ++m_logged; Log("KismetSync: host event " + path + " is " + best->path + " here (attached copy)"); }
    return best;
}

// v0.21.280: only lifts whose button's event is loaded; the search by path walks every object, so a found platform is kept
void KismetSync::LiftSpotsHere(std::vector<LiftSpot>& out) {
    EngineBridge& eb = EngineBridge::Get();
    static std::unordered_map<std::string, UObject*> found;
    static std::unordered_map<std::string, double> nextTry;   // its level may not be here yet
    for (const auto& l : kOneWayLifts) {
        if (!l.platform) continue;
        if (std::none_of(m_events.begin(), m_events.end(), [&](const Entry& e) { return _stricmp(e.path.c_str(), l.event) == 0 && Alive(e); })) continue;
        UObject*& p = found[l.platform];
        if (!p || !eb.IsLiveObject(p) || _stricmp(eb.FullPath(p, 12).c_str(), l.platform) != 0) {
            p = nullptr;
            double& next = nextTry[l.platform];
            if (EngineBridge::NowMs() < next) continue;
            next = EngineBridge::NowMs() + 15000.0;
            p = eb.FindObjectByPath(l.platform, "InterpActor");
        }
        if (!p) continue;
        LiftSpot s;
        s.path = l.event;
        s.platform = p;
        s.box = l.hi[0] > l.lo[0];
        s.lo = FVector(l.lo[0], l.lo[1], l.lo[2]);
        s.hi = FVector(l.hi[0], l.hi[1], l.hi[2]);
        out.push_back(s);
    }
}

static bool IsOneWayLift(const std::string& path) {
    for (const auto& l : kOneWayLifts) if (_stricmp(path.c_str(), l.event) == 0) return true;
    return false;
}

void KismetSync::HandleEvent(const KismetEventPacket& p) {
    if (IsOneWayLift(p.path)) HostJoin::Get().NoteHostLift(p.path);   // v0.21.280 (E383-1)
    if (!GameState::Get().Settings().kismetSync.load()) return;
    const double now = EngineBridge::NowMs();
    m_pending.push_back({ p, now, now + kApplyDelayMs, 0 });
    m_pending.back().order = WorldOrder::Get().Arrived(WorldOrder::Event, p.path);   // v0.21.205 (S3, log only)
    // v0.17.0 (P3.1, two-PC 22:15:36: the host's spawn start for 220MeleeHall never showed on the client): never grow
    // without bound, but drop the oldest touch event first (cover-monitor touches come by the hundred), and say so.
    if (m_pending.size() > 2048) {
        auto victim = std::find_if(m_pending.begin(), m_pending.end(), [](const Pending& pd) { return std::strstr(pd.pkt.path, "Touch") != nullptr; });
        if (victim == m_pending.end()) victim = m_pending.begin();
        if (m_problemLogs < kMaxProblemLogs) { ++m_problemLogs; Log("KismetSync: too many host events waiting; dropped " + std::string(victim->pkt.path)); }
        m_pending.erase(victim);
    }
}

// v0.21.178 (E4117-1): the arena's match is the host's: its start and end chains (black screen, loading picture, pawn swap, teleports)
// hang on these four events of BioD_CitSim_Loader (dump: RE_SHOW_CHALLENGE, RE_END_JACK_ROMANCE, RE_Challenge_Complete,
// RE_UPDATE_LOADER). A client gets the levels, the pawns and the way back from the host's own state.
static bool IsArenaMatchEvent(const std::string& path) {
    static const std::string kPre = "BioD_CitSim_Loader.TheWorld.PersistentLevel.Main_Sequence.SeqEvent_RemoteEvent_";
    if (path.compare(0, kPre.size(), kPre) != 0) return false;
    const std::string n = path.substr(kPre.size());
    return n == "2" || n == "3" || n == "7" || n == "8";
}

void KismetSync::ClientApplyPending(double now) {
    EngineBridge& eb = EngineBridge::Get();
    m_waitingEvts.clear();
    // v0.21.178 (E4117-1, me3-qa 004117): in the arena we are "in mission" only once we have our squadmate, a minute into the match. The
    // events held until then ran at once: RE_SHOW_CHALLENGE started the arena's loading sequence again (its picture stayed up to the end)
    // and its pawn swap made our own Shepard a combat pawn for good. Our levels ran their own chains meanwhile
    const double hubFight = SquadManager::Get().HubFightSinceMs();
    if (hubFight > 0 && hubFight != m_hubFightDropped && eb.InMission()) {
        m_hubFightDropped = hubFight;
        if (!m_pending.empty()) Log("KismetSync: " + std::to_string(m_pending.size()) + " host events from before we joined the fight here dropped");
        m_pending.clear();
    }
    if (m_pending.empty()) return;
    if (!SameMapName(WorldSync::Get().HostMap(), eb.MapName())) return;   // not in the host's mission yet
    std::vector<Pending> keep;
    for (auto& pd : m_pending) {
        const std::string path = pd.pkt.path;
        if (IsArenaMatchEvent(path)) {                                    // v0.21.178 (E4117-1)
            Log("KismetSync: host event " + path + " runs the arena's match; not fired here");
            continue;
        }
        Entry* e = pd.ourPath.empty() ? nullptr : FindByHash(pd.ourHash, pd.ourPath);   // v0.21.234: found on an earlier tick
        if (!e) e = FindEvent(pd.pkt.pathHash, path, std::string(pd.pkt.originator), pd.pkt.triggerCount);
        if (e && pd.ourPath.empty()) { pd.ourHash = e->hash; pd.ourPath = e->path; }
        if (!e) {
            // v0.17.0 (P3.1): an event in a level that is still streaming in here waits for it (2 min at most).
            const std::string pkg = path.substr(0, path.find('.'));
            const int lvl = eb.StreamingLevelState(pkg);
            const double ttl = (lvl == 0 || lvl == 1) ? 120000.0 : kPendingTtlMs;
            if ((lvl == 0 || lvl == 1) && !pd.waitLogged && m_problemLogs < kMaxProblemLogs) {
                pd.waitLogged = true;
                ++m_problemLogs;
                Log("KismetSync: host event " + path + " waits for " + pkg + " to stream in here");
            }
            if (m_fullPassDone && now - pd.firstMs > ttl) {
                if (m_problemLogs < kMaxProblemLogs) {
                    ++m_problemLogs;
                    Log("KismetSync: host event not found here, dropped after " + std::to_string(static_cast<int>(ttl / 1000)) + " s: " + path +
                        (lvl < 0 ? " (its level isn't a streaming level here)" : lvl == 2 ? " (its level is loaded: a runtime copy?)" : " (its level never came in)"));
                }
                continue;
            }
            keep.push_back(pd);
            continue;
        }
        const int32_t local = Field<int32_t>(e->evt, SeqEvent_TriggerCount);
        e->hostCount = std::max(e->hostCount, pd.pkt.triggerCount);        // v0.18.99: the host's latest count
        if (local >= pd.pkt.triggerCount) {                                 // our own Kismet already fired it
            if (!e->isTouch && m_logged < kMaxLoggedPerWorld) {            // v0.17.0 (P3.1): say so (it was silent)
                ++m_logged;
                Log("KismetSync: host event " + path + ": already fired here (count " + std::to_string(local) + ", host " +
                    std::to_string(pd.pkt.triggerCount) + ")");
            }
            continue;
        }
        if (e->isUsed) {                                                  // v0.15.0 (fix 6): never open the host's screens here
            const std::string personal = PersonalUseWhy(e->evt);
            if (!personal.empty()) {
                if (m_problemLogs < kMaxProblemLogs) { ++m_problemLogs; Log("KismetSync: host event " + path + " opens a personal screen (" + personal + "); not fired here"); }
                continue;
            }
        }
        if (now < pd.nextTryMs) {                                         // waiting for a retry slot
            if (!e->isTouch && m_waitingEvts.size() < 32) m_waitingEvts.push_back(e->evt);   // v0.21.95
            keep.push_back(pd);
            continue;
        }
        // v0.21.194: an event that still runs only queues the next firing, and the queue would run every output later (see OnlyOutputs):
        // one more tick, for at most half a second
        if (pd.pkt.outputMask != 0 && (Field<uint32_t>(e->evt, SeqOp_Flags) & SeqOp_bActive) &&
            Field<TArray<uint8_t>>(e->evt, SeqOp_OutputLinks).Count > 1) {
            if (pd.activeSinceMs <= 0) pd.activeSinceMs = now;
            if (now - pd.activeSinceMs < 500.0) {
                if (!e->isTouch && m_waitingEvts.size() < 32) m_waitingEvts.push_back(e->evt);
                keep.push_back(pd);
                continue;
            }
        }
        if (Activate(*e, pd.pkt.outputMask, "host", std::string(pd.pkt.originator))) {
            e->firedForHost = true;
            WorldOrder::Get().Applied(pd.order);                         // v0.21.205
            CutsceneWatch::Get().NoteStartedHere(e->evt, now);           // v0.21.96 (003200)
            NoteHostFired(*e, pd.pkt.outputMask, pd.pkt.triggerCount, now);   // v0.21.97 (003205)
            continue;
        }
        if (++pd.tries < 3) {                                             // ReTriggerDelay, still busy...
            pd.nextTryMs = now + kRetryMs;
            if (!e->isTouch && m_waitingEvts.size() < 32) m_waitingEvts.push_back(e->evt);   // v0.21.95
            keep.push_back(pd);
        } else if (!e->isTouch) {   // touches (cover tutorial monitors) are positional: refusing them is normal
            WorldOrder::Get().Applied(pd.order);                          // v0.21.205
            ForceOutputs(*e, pd.pkt.outputMask, pd.pkt.triggerCount);     // v0.15.0: the host's game ran it, so its outputs run
            // v0.21.96 (me3-qa 003200: the last resort came 1483 ms after the host's Toggle_0 start, the event left the waiting
            // list, and its chain reached Toggle_0 71 ms later; a start due in between had nothing to wait for)
            CutsceneWatch::Get().NoteStartedHere(e->evt, now);
        }
    }
    m_pending.swap(keep);
    std::vector<uint32_t> waiting;                                        // v0.21.205
    for (const Pending& pd : m_pending) waiting.push_back(pd.order);
    WorldOrder::Get().Settle(WorldOrder::Event, waiting);
}

// v0.21.97 (me3-qa 003205: 525 Combat.SFXSeqEvt_Touch_2 and 550 wormsign.SFXSeqEvt_Touch_0 "fired" here, OpNet host 1 /
// here 0 for the events and their next ops). See KismetSync.hpp.
void KismetSync::NoteHostFired(Entry& e, uint32_t outputMask, int32_t hostCount, double now) {
    EngineBridge& eb = EngineBridge::Get();
    FiredCheck c;
    c.hash = e.hash;
    c.path = e.path;
    c.evt = e.evt;
    c.epoch = eb.WorldEpoch();
    // v0.21.102 (me3-qa 003229/003237/003244, Tuchanka's wormsign: the host's Touch_1 started SeqAct_Interp_1 in the frame its
    // radio conversation started; here the check's 1.5 s put Interp_1 1.9 s after the radio's first line, and the radio's second
    // line never played here, in all three runs): a player-only touch we block never ran its Activated here in any run since
    // 003205 (every check line says "never ran"), so its check gives up after 400 ms; other events keep 1.5 s
    // v0.21.195 (me3-qa 004255: the reception door's next op came 1.5 s late on the client that used it): a use or door event we keep
    // off for our own pawn never fired in Activate, so there is nothing to wait for
    c.waitMs = !m_activateFired ? 0.0 : e.savedWho >= 0 ? 400.0 : 1500.0;
    c.untilMs = now + c.waitMs;
    c.mask = outputMask ? outputMask : 1u;
    c.hostCount = hostCount;
    c.evtCount = Field<int32_t>(e.evt, SeqOp_ActivateCount);
    auto& outs = Field<TArray<uint8_t>>(e.evt, SeqOp_OutputLinks);
    for (int i = 0; outs.Data && i < std::min(outs.Count, 32); ++i) {
        if (!(c.mask & (1u << i))) continue;
        auto& targets = Field<TArray<uint8_t>>(outs.Data + static_cast<size_t>(i) * SeqOutputLink_Stride, SeqOutputLink_Links);
        for (int k = 0; targets.Data && k < std::min(targets.Count, 16); ++k) {
            UObject* op = Field<UObject*>(targets.Data + static_cast<size_t>(k) * SeqOutputInputLink_Stride, SeqOutputInputLink_LinkedOp);
            if (op && !eb.IsPendingKill(op)) c.next.emplace_back(op, Field<int32_t>(op, SeqOp_ActivateCount));
        }
    }
    if (c.next.empty()) return;                  // nothing linked: nothing to check
    // a player-only touch we block for our own pawn keeps the host's WhoTriggers until the check (Activate put TagList back)
    if (e.savedWho >= 0) { Field<uint8_t>(e.evt, SeqEvent_WhoTriggers) = static_cast<uint8_t>(e.savedWho); c.reblock = true; }
    // the same event twice (two host firings close together): the newer check replaces the older
    for (auto it = m_firedChecks.begin(); it != m_firedChecks.end(); ++it)
        if (it->evt == c.evt) { m_firedChecks.erase(it); break; }
    if (m_firedChecks.size() < 64) m_firedChecks.push_back(std::move(c));
}

void KismetSync::FiredCheckTick(double now) {
    if (m_firedChecks.empty()) return;
    EngineBridge& eb = EngineBridge::Get();
    std::vector<FiredCheck> keep;
    for (FiredCheck& c : m_firedChecks) {
        if (c.epoch != eb.WorldEpoch() || !eb.IsLiveObject(c.evt) || eb.IsPendingKill(c.evt)) continue;   // went with its world
        bool nextRan = false;
        for (const auto& n : c.next)
            if (eb.IsLiveObject(n.first) && Field<int32_t>(n.first, SeqOp_ActivateCount) > n.second) { nextRan = true; break; }
        const bool evtRan = Field<int32_t>(c.evt, SeqOp_ActivateCount) > c.evtCount;
        if (!nextRan && now < c.untilMs) { keep.push_back(c); continue; }
        Entry* e = FindByHash(c.hash, c.path);
        if (e && e->evt != c.evt) e = nullptr;
        uint8_t& who = Field<uint8_t>(c.evt, SeqEvent_WhoTriggers);
        const unsigned whoAtCheck = who;
        if (c.reblock && e && e->savedWho >= 0) who = WT_TagList;   // blocked for our pawn again
        if (nextRan) continue;
        // v0.21.102 (me3-qa 003245, 820bossBridge: the host's Banter.StartConversation_3 start ran here 128 ms before the host's
        // Touch_0 came; 1.5 s later this check started Touch_0's next ops and the conversation ran a second time here): the host's
        // own start of an op this chain leads to already ran here, so its chain is the host's already
        if (UObject* ran = CutsceneWatch::Get().StartedHereFrom(c.evt, now, 5000.0)) {
            // v0.21.201 (E4292-1): the scene behind it takes "the player" for Shepard, and that is our squadmate until the host's story borrows
            // it (004281: 87 ms after the event ran here, 3 ms before the scene's first step): wait for that, at most kLendWaitMs
            constexpr double kLendWaitMs = 900.0;
            if (c.lendUntilMs <= 0) c.lendUntilMs = now + kLendWaitMs;
            if (now < c.lendUntilMs && SquadManager::Get().IsPossessing() && CutsceneWatch::Get().HostSceneBehind(c.evt)) { keep.push_back(c); continue; }
            // v0.21.201 (E4292-1, me3-qa 004292: Grunt's mission, the fall's Touch_0 -> ... -> PMExecuteTransition_3 -> StartConversation_0 and
            // ChangeCollision_2 -> EnableAI_0 -> BioToggleCinematicMode_1 -> ToggleHidden_8 -> ... -> the scene): the talk came first as the
            // host's start, then only the steps the host reports, so our game was never in cutscene mode (helmet and Tech Armor in the
            // scene; up to v0.21.199 our copy of Shepard ran the trigger again by chance). The rest of the chain runs as a chain
            if (e && e->isTouch) {
                std::string names;
                for (const auto& [op, input] : CutsceneWatch::Get().RestOfChain(c.evt, ran, now)) {
                    Parms::ForceActivateInput f{ input };
                    if (!eb.Call(op, "ForceActivateInput", "SequenceOp", &f)) continue;
                    CutsceneWatch::Get().NoteStartedHere(op, now);
                    names += (names.empty() ? "" : ", ") + eb.NameWithNumber(op);
                }
                if (!names.empty()) {
                    if (m_firedCheckLogs < 60) {
                        ++m_firedCheckLogs;
                        Log("KismetSync: host event " + c.path + " fired here after the host's start of " + eb.NameWithNumber(ran) +
                            "; started the rest of its chain (" + names + ")" + (SquadManager::Get().IsPossessing() ? "; our squadmate isn't lent" : ""));
                    }
                    continue;
                }
            }
            if (m_firedCheckLogs < 60) {
                ++m_firedCheckLogs;
                Log("KismetSync: host event " + c.path + " fired here, its next ops didn't run, but the host's start of " + eb.NameWithNumber(ran) +
                    " (which its chain leads to) already ran here; not started again");
            }
            CutsceneWatch::Get().ChainWontRun(c.evt, now);   // v0.21.172 (E3984-1)
            continue;
        }
        UObject* parent = Field<UObject*>(c.evt, SeqObj_ParentSequence);
        const bool parentOn = parent && (Field<uint32_t>(parent, Sequence_Flags) & Sequence_bEnabled);
        const bool evtOn = (Field<uint32_t>(c.evt, SeqEvent_Flags) & SeqEvent_bEnabled) != 0;
        if (m_firedCheckLogs < 60) {
            ++m_firedCheckLogs;
            char line[200];
            snprintf(line, sizeof(line), " (event Activated %s, count %d/%d, who %u%s, event %s, parent %s %s)",
                     evtRan ? "ran" : "never ran", Field<int32_t>(c.evt, SeqEvent_TriggerCount), Field<int32_t>(c.evt, SeqEvent_MaxTriggerCount),
                     whoAtCheck, c.reblock ? " (a player-only touch we block)" : "", evtOn ? "enabled" : "DISABLED",
                     parent ? eb.NameWithNumber(parent).c_str() : "None", parent ? (parentOn ? "enabled" : "DISABLED") : "-");
            Log("KismetSync: host event " + c.path + " fired here, but none of its " + std::to_string(c.next.size()) +
                " next ops ran in " + std::to_string(static_cast<int>(c.waitMs)) + " ms" + line + (e ? "; starting them directly" : "; its entry is gone, left alone"));
        }
        if (e) {
            CutsceneWatch::Get().NoteStartedHere(c.evt, now);    // the chain wait counts it from now
            ForceOutputs(*e, c.mask, c.hostCount, "fired here but its next ops didn't run");
        }
    }
    m_firedChecks.swap(keep);
}

// v0.15.0 (3-player session: host uses of Environmental_Control_Station and Truck_Lift were refused on both clients
// with every check passing: enabled, count 0/0, no retrigger delay, Shepard 56 units away). After the third refusal,
// the ops the host's event fired are started directly (SequenceOp.ForceActivateInput on each linked op's input),
// and the event's count is set to the host's so our own Kismet doesn't run it a second time.
void KismetSync::ForceOutputs(Entry& e, uint32_t outputMask, int32_t hostCount, const char* why) {
    EngineBridge& eb = EngineBridge::Get();
    auto& outs = Field<TArray<uint8_t>>(e.evt, SeqOp_OutputLinks);
    if (!outs.Data || outs.Count <= 0) return;
    const uint32_t mask = outputMask ? outputMask : 1u;   // unknown: the first output, as Activate does
    int started = 0;
    std::string names;
    for (int i = 0; i < std::min(outs.Count, 32); ++i) {
        if (!(mask & (1u << i))) continue;
        auto& targets = Field<TArray<uint8_t>>(outs.Data + static_cast<size_t>(i) * SeqOutputLink_Stride, SeqOutputLink_Links);
        for (int k = 0; targets.Data && k < std::min(targets.Count, 16); ++k) {
            uint8_t* link = targets.Data + static_cast<size_t>(k) * SeqOutputInputLink_Stride;
            UObject* op = Field<UObject*>(link, SeqOutputInputLink_LinkedOp);
            if (!op || eb.IsPendingKill(op)) continue;
            Parms::ForceActivateInput f{ Field<int32_t>(link, SeqOutputInputLink_InputLinkIdx) };
            if (eb.Call(op, "ForceActivateInput", "SequenceOp", &f)) {
                ++started;
                if (names.size() < 200) names += (names.empty() ? "" : ", ") + eb.NameWithNumber(op);
            }
        }
    }
    if (started) {
        Field<int32_t>(e.evt, SeqEvent_TriggerCount) = std::max(Field<int32_t>(e.evt, SeqEvent_TriggerCount), hostCount);
        e.lastCount = Field<int32_t>(e.evt, SeqEvent_TriggerCount);
        ++m_applied;
    }
    if (m_problemLogs < kMaxProblemLogs) {
        ++m_problemLogs;
        Log("KismetSync: host event " + e.path + " " + (why ? why : "refused 3 times here") + "; " +
            (started ? "started its " + std::to_string(started) + " next ops directly (" + names + ")" : std::string("nothing linked to start")));
    }
}

// v0.21.194 (E4252-1, me3-qa 004252: the host opened Citadel II's reception door, sent output 4 only, and the client's copy ran output 3
// too, a "locked" message box that stayed up): CheckActivate's ActivateIndices never arrive through ProcessEvent. Read in the game's code:
// execCheckActivate (RVA 0x7505D0) reads the array with a null result pointer, and execNativeParm (0xE2E60) returns at once for one, before
// it sets GPropAddr. Without a list ActivateEvent (0x71A9D0) gives every output an impulse, except those with bDisabled. So the outputs the
// host did not name are disabled for the call.
class OnlyOutputs {
public:
    OnlyOutputs(UObject* evt, uint32_t mask) : m_evt(evt) {
        auto& outs = Field<TArray<uint8_t>>(evt, SeqOp_OutputLinks);
        if (!mask || !outs.Data || outs.Count < 2 || outs.Count > 32) return;
        if (!(mask & (outs.Count == 32 ? 0xFFFFFFFFu : (1u << outs.Count) - 1u))) return;   // names none of them: as before
        m_data = outs.Data;
        m_count = outs.Count;
        for (int i = 0; i < m_count; ++i) {
            uint32_t& f = Field<uint32_t>(m_data + static_cast<size_t>(i) * SeqOutputLink_Stride, SeqOutputLink_Flags);
            if ((mask & (1u << i)) || (f & SeqOutputLink_bDisabled)) continue;
            f |= SeqOutputLink_bDisabled;
            m_set |= 1u << i;
        }
    }
    ~OnlyOutputs() {
        if (!m_set) return;
        auto& outs = Field<TArray<uint8_t>>(m_evt, SeqOp_OutputLinks);
        if (outs.Data != m_data || outs.Count != m_count) return;
        for (int i = 0; i < m_count; ++i)
            if (m_set & (1u << i)) Field<uint32_t>(m_data + static_cast<size_t>(i) * SeqOutputLink_Stride, SeqOutputLink_Flags) &= ~SeqOutputLink_bDisabled;
    }
    OnlyOutputs(const OnlyOutputs&) = delete;
    OnlyOutputs& operator=(const OnlyOutputs&) = delete;

private:
    UObject* m_evt = nullptr;
    uint8_t* m_data = nullptr;
    int m_count = 0;
    uint32_t m_set = 0;
};

bool KismetSync::Activate(Entry& e, uint32_t outputMask, const char* why, const std::string& originatorPath, APawn* user) {
    EngineBridge& eb = EngineBridge::Get();
    auto& outs = Field<TArray<uint8_t>>(e.evt, SeqOp_OutputLinks);
    const int nOut = outs.Data ? outs.Count : 0;
    int32_t indices[32];
    int nIdx = 0;
    if (outputMask != 0) {
        for (int i = 0; i < nOut && i < 32; ++i) if (outputMask & (1u << i)) indices[nIdx++] = i;
    } else if (nOut > 1) {
        indices[nIdx++] = 0;               // unknown: the first output (Touched, Used, ...) is the usual one
    }

    // Instigator: the local Shepard (Kismet expects the player), else our pawn, else the originator.
    UObject* originator = ResolveOriginator(e, originatorPath);
    // v0.11.0 (two-PC: every client use with an SFXPointOfInterest originator was refused; those POIs are
    // used through an SFXSimpleUseModule with a 512-unit range, and the host's Shepard was far away because
    // the client walked ahead): the client's own character on the host, standing where it used it, is tried too.
    APawn* candidates[4] = { SquadManager::Get().LocalShepard(), eb.PlayerPawn(), user, originator };
    // v0.17.0 (P2.2, two-PC 22:04: the airlock was refused because Shepard stood 2,471 units away; the client's Kaidan was
    // 890): a client's request is tried with that client's squadmate first.
    if (user) { candidates[0] = user; candidates[2] = SquadManager::Get().LocalShepard(); }
    // A Used event also checks that the instigator stands within InteractDistance of the originator
    // and maybe aims at it. The host's player did; our mirror of the host's Shepard may lag behind,
    // and in the single-PC probe Shepard is elsewhere. Lift both checks for this one activation.
    const bool isUsed = eb.IsA(e.evt, "SeqEvent_Used");
    const int8_t blockedWho = e.savedWho;   // v0.11.0: a player-only touch we block locally fires for the host here
    if (blockedWho >= 0) Field<uint8_t>(e.evt, SeqEvent_WhoTriggers) = static_cast<uint8_t>(blockedWho);
    float savedDistance = 0.0f; uint32_t savedUsedFlags = 0;
    if (isUsed) {
        savedDistance = Field<float>(e.evt, SeqEventUsed_InteractDistance);
        savedUsedFlags = Field<uint32_t>(e.evt, SeqEventUsed_Flags);
        Field<float>(e.evt, SeqEventUsed_InteractDistance) = 1.0e7f;
        Field<uint32_t>(e.evt, SeqEventUsed_Flags) = savedUsedFlags & ~SeqEventUsed_bAimToInteract;
    }
    uint32_t& flags = Field<uint32_t>(e.evt, SeqEvent_Flags);
    const bool wasEnabled = (flags & SeqEvent_bEnabled) != 0;
    const int32_t countBefore = Field<int32_t>(e.evt, SeqEvent_TriggerCount);
    bool ok = false;
    // v0.18.74 (QA review O3): a TakeDamage event fires the game's way (HandleDamage: its damage types, threshold and the
    // "Damaged Actor" variable the glass sequence reads), with enough damage to pass; CheckActivate below if that doesn't fire
    if (e.isDamage && originator && !eb.IsPendingKill(originator) && eb.IsA(originator, "Actor")) {
        auto& types = Field<TArray<UObject*>>(e.evt, SeqEvtTakeDamage_DamageTypes);
        UObject* dmgType = types.Data && types.Count > 0 ? types.Data[0] : nullptr;
        const float need = std::max(Field<float>(e.evt, SeqEvtTakeDamage_DamageThreshold) - Field<float>(e.evt, SeqEvtTakeDamage_CurrentDamage),
                                    Field<float>(e.evt, SeqEvtTakeDamage_MinDamageAmount));
        const FVector at = eb.Location(static_cast<AActor*>(originator));
        for (int attempt = 0; attempt < 4 && !ok; ++attempt) {
            APawn* instigator = candidates[attempt];
            if (!instigator) continue;
            const int32_t before = Field<int32_t>(e.evt, SeqEvent_TriggerCount);
            Parms::SeqTakeDamageHandle h{ originator, instigator, dmgType, std::max(need, 1.0f) + 1.0f, { at.X, at.Y, at.Z }, nullptr };
            eb.Call(e.evt, "HandleDamage", "SeqEvent_TakeDamage", &h);
            ok = Field<int32_t>(e.evt, SeqEvent_TriggerCount) > before;
        }
    }
    for (int attempt = 0; attempt < 5 && !ok; ++attempt) {
        APawn* instigator = attempt < 4 ? candidates[attempt] : (candidates[0] ? candidates[0] : user);
        if (attempt < 4 && !instigator) continue;
        if (attempt == 4) flags |= SeqEvent_bEnabled;      // last try: the host's Kismet enabled it, ours didn't
        Parms::CheckActivate p{};
        p.inOriginator = originator;
        p.inInstigator = instigator;
        p.bTest = 0;
        p.ActivateIndices = { nIdx ? indices : nullptr, nIdx, nIdx };
        p.bPushTop = 0;
        p.bSFXForceThisFrame = 1;
        const OnlyOutputs only(e.evt, outputMask);   // v0.21.194
        eb.Call(e.evt, "CheckActivate", "SequenceEvent", &p);
        ok = p.ReturnValue != 0;
    }
    // v0.18.80 (QA 000836): a hub use gated for the host goes off again after the host's firing ran it here, too
    if (!wasEnabled && (flags & SeqEvent_bEnabled) && (!ok || e.hubGated)) flags &= ~SeqEvent_bEnabled;
    // The game's own path for actor events (BioPlayerController.TryUse -> Selection.TriggerEventClass
    // (class'SeqEvent_Used', Pawn)): ask the originator actor to trigger its events of this class.
    if (!ok && originator && !eb.IsPendingKill(originator) && eb.IsA(originator, "Actor")) {
        APawn* users[2] = { candidates[0] ? candidates[0] : eb.PlayerPawn(), user };   // v0.11.0: then the client's character
        for (int u = 0; u < 2 && !ok; ++u) {
            if (!users[u]) continue;
            const int32_t before = Field<int32_t>(e.evt, SeqEvent_TriggerCount);
            Parms::TriggerEventClass t{};
            t.InEventClass = eb.ClassOf(e.evt);
            t.inInstigator = users[u];
            t.ActivateIndex = nIdx == 1 ? indices[0] : -1;
            t.bTest = 0;
            eb.Call(originator, "TriggerEventClass", "Actor", &t);
            ok = t.ReturnValue != 0 && Field<int32_t>(e.evt, SeqEvent_TriggerCount) > before;
            if (ok && m_logged < kMaxLoggedPerWorld)
                Log("KismetSync: fired through " + eb.NameWithNumber(originator) + ".TriggerEventClass (instigator " + eb.NameWithNumber(users[u]) + ")");
        }
    }
    if (blockedWho >= 0) Field<uint8_t>(e.evt, SeqEvent_WhoTriggers) = WT_TagList;   // v0.11.0: blocked for our pawn again
    if (e.useGated) flags &= ~SeqEvent_bEnabled;   // v0.17.0 (P2.1): ours stays off; the next press goes to the host again
    if (isUsed) {
        Field<float>(e.evt, SeqEventUsed_InteractDistance) = savedDistance;
        Field<uint32_t>(e.evt, SeqEventUsed_Flags) = savedUsedFlags;
    }
    if (!ok && m_problemLogs < kMaxProblemLogs) {
        ++m_problemLogs;
        UObject* parent = Field<UObject*>(e.evt, SeqObj_ParentSequence);
        char line[256];
        snprintf(line, sizeof(line), "KismetSync: refused: originator %s, parent %s (%s), count %d/%d, retrigger %.1f s, activated at %.1f, who %u",
                 originator ? eb.NameWithNumber(originator).c_str() : "None",
                 parent ? eb.NameWithNumber(parent).c_str() : "None",
                 parent ? ((Field<uint32_t>(parent, Sequence_Flags) & Sequence_bEnabled) ? "enabled" : "DISABLED") : "-",
                 Field<int32_t>(e.evt, SeqEvent_TriggerCount), Field<int32_t>(e.evt, SeqEvent_MaxTriggerCount),
                 Field<float>(e.evt, SeqEvent_ReTriggerDelay), Field<float>(e.evt, SeqEvent_ActivationTime),
                 Field<uint8_t>(e.evt, SeqEvent_WhoTriggers));
        std::string dists;   // v0.11.0: how far each instigator stood from the originator
        if (originator && eb.IsA(originator, "Actor")) {
            const FVector at = eb.Location(static_cast<AActor*>(originator));
            for (APawn* c : { candidates[0], user })
                if (c) dists += ", " + eb.NameWithNumber(c) + " " + std::to_string(static_cast<int>((eb.Location(c) - at).Size())) + " units away";
        }
        Log(line + dists);
    }
    // v0.21.195: CheckActivate answers true for a disabled event without firing it (RVA 0x72477B); a real firing raises TriggerCount
    m_activateFired = Field<int32_t>(e.evt, SeqEvent_TriggerCount) > countBefore;
    if (ok) {
        ++m_applied;
        e.lastCount = Field<int32_t>(e.evt, SeqEvent_TriggerCount);
    }
    if (m_logged < kMaxLoggedPerWorld || !ok) {
        if (ok) ++m_logged;
        char line[96];
        snprintf(line, sizeof(line), " (outputs 0x%X%s) -> %s", outputMask, wasEnabled ? "" : ", was disabled here",
                 ok ? "fired" : "refused");
        if (ok || m_problemLogs <= kMaxProblemLogs) Log(std::string("KismetSync: ") + why + " event " + e.path + line);
    } else if (!m_quietLogged) {
        m_quietLogged = true;
        Log("KismetSync: " + std::to_string(kMaxLoggedPerWorld) + " event lines on this map; fired events aren't logged any more here "
            "(refusals and drops still are; " + std::to_string(m_applied) + " applied so far)");
    }
    return ok;
}

UObject* KismetSync::ResolveOriginator(Entry& e, const std::string& originatorPath) {
    EngineBridge& eb = EngineBridge::Get();
    UObject* o = Field<UObject*>(e.evt, SeqEvent_Originator);
    if (o && !eb.IsPendingKill(o)) return o;
    auto cached = m_ownerCache.find(e.evt);
    if (cached != m_ownerCache.end() && cached->second && !eb.IsPendingKill(cached->second)) return cached->second;
    if (!originatorPath.empty() && originatorPath[0] == '@')   // v0.21.234: an enemy's net id
        o = CombatSync::Get().PawnByNetId(static_cast<uint32_t>(std::strtoul(originatorPath.c_str() + 1, nullptr, 10)));
    else
        o = originatorPath.empty() ? nullptr : FindObjectByPath(originatorPath);
    if (!o) o = FindOwnerActor(e.evt);
    m_ownerCache[e.evt] = o;
    if (o && m_logged < kMaxLoggedPerWorld) { ++m_logged; Log("KismetSync: originator of " + e.path + " is " + eb.FullPath(o, 12)); }
    return o;
}

UObject* KismetSync::FindObjectByPath(const std::string& path) {
    EngineBridge& eb = EngineBridge::Get();
    TArray<UObject*>* objs = eb.GObjects();
    if (!objs || !objs->Data) return nullptr;
    // v0.21.196 (me3-qa 004257: 40 to 60 ms each, three in one frame): most remote events have the map's WorldInfo as their originator
    if (UObject* wi = eb.WorldInfo()) if (!eb.IsPendingKill(wi) && eb.FullPath(wi, 12) == path) return wi;
    NameScan named(NameScan::LeafOf(path));
    for (int i = 0; i < objs->Count; ++i) {
        UObject* o = objs->Data[i];
        if (!o || !named.Is(o) || eb.IsPendingKill(o)) continue;
        if (eb.FullPath(o, 12) == path) return o;
    }
    return nullptr;
}

UObject* KismetSync::FindOwnerActor(UObject* evt) {
    EngineBridge& eb = EngineBridge::Get();
    TArray<UObject*>* objs = eb.GObjects();
    UClass* actorClass = eb.FindClass("Actor");
    if (!objs || !objs->Data || !actorClass) return nullptr;
    ClassScan actors(actorClass);   // v0.21.196
    for (int i = 0; i < objs->Count; ++i) {
        UObject* o = objs->Data[i];
        if (!o || !actors.Is(o) || eb.IsPendingKill(o)) continue;
        auto& gen = Field<TArray<UObject*>>(o, Actor_GeneratedEvents);
        if (!gen.Data || gen.Count <= 0 || gen.Count > 256) continue;
        for (int k = 0; k < gen.Count; ++k) if (gen.Data[k] == evt) return o;
    }
    return nullptr;
}

// ---------------------------------------------------------------------------
// Diagnostics (single-PC probe)
// ---------------------------------------------------------------------------
void KismetSync::List(const std::string& filter) {
    const std::string f = LowerCopy(filter);
    int shown = 0, fired = 0;
    for (auto& e : m_events) {
        if (!e.evt || !Alive(e)) continue;
        const int32_t c = Field<int32_t>(e.evt, SeqEvent_TriggerCount);
        if (c > 0) ++fired;
        if (!f.empty() && LowerCopy(e.path).find(f) == std::string::npos) continue;
        if (f.empty() && c == 0) continue;
        if (shown++ >= 150) continue;
        const bool en = (Field<uint32_t>(e.evt, SeqEvent_Flags) & SeqEvent_bEnabled) != 0;
        auto& outs = Field<TArray<uint8_t>>(e.evt, SeqOp_OutputLinks);
        char line[96];
        snprintf(line, sizeof(line), " | count %d/%d | %s | outputs %d", c, Field<int32_t>(e.evt, SeqEvent_MaxTriggerCount),
                 en ? "enabled" : "disabled", outs.Data ? outs.Count : 0);
        Log("KismetSync:   " + e.path + line);
    }
    Log("KismetSync: " + std::to_string(m_events.size()) + " events known (" + std::to_string(fired) + " fired at least once, " +
        std::to_string(shown) + " matched '" + filter + "'; scan " + (m_fullPassDone ? "complete" : "in progress") + ")");
}

void KismetSync::FireLocal(const std::string& filter) {
    const std::string f = LowerCopy(filter);
    for (auto& e : m_events) {
        if (!e.evt || !Alive(e)) continue;
        if (LowerCopy(e.path).find(f) == std::string::npos) continue;
        Activate(e, 0, "probe");
        return;
    }
    Log("KismetSync: probe: no event matches '" + filter + "'");
}

// ---------------------------------------------------------------------------------------------------------------------
// v0.18.92 (docs/LE3/WORKLIST_2026-11-07_census.md C2, protocol 455): checks and random picks follow the host in missions.
// A host event replayed here runs our copy of its chain, and the checks in it asked about our own player (25 Oct §5,
// §10.1), random picks used our own numbers. The host sends the outputs each of these ops fired; our copy takes them.
// Script ops (their outputs are set in their script Activated) are skipped and given the host's outputs; RandomSwitch picks
// natively among its enabled links, so for one run only the host's links stay enabled.
namespace {
constexpr double kOpResultKeepMs = 10000.0;   // a host result older than this is dropped (our chain didn't come)
constexpr size_t kOpResultQueue = 16;         // per op
// v0.18.93 (QA 000929: a looping ambient RandomSwitch ran here 2.35 s before the host's, which was then kept and taken by our
// next loop, one run late): a host result that comes this soon after a run of ours that had none belongs to that run; dropped.
constexpr double kOwnRunPairMs = 4000.0;
}

int KismetSync::ResultKind(UObject* op) {
    if (!op) return 0;
    EngineBridge& eb = EngineBridge::Get();
    static const char* kScript[] = { "BioSeqAct_CheckIfInVolume", "SFXSeqCond_IsVolumeEmpty", "SFXSeqAct_ConeCheck", "BioSeqAct_SwitchWeighted" };
    for (const char* k : kScript) if (eb.IsA(op, k)) return 1;
    if (eb.IsA(op, "SeqAct_RandomSwitch")) return 2;
    return 0;
}

// v0.21.104 (me3-qa 003278, v0.21.103, Tuchanka's 3_Sec cutscene 4.7 s late here): 850bossroad 3_Sec_Cutscene.SFXSeqEvt_Touch_1
// -> BioSeqAct_PMCheckState_0 (bool 20513, "3sec bridge?"; only False is linked) -> PMExecuteTransition_1 (sets 20513) -> ...
// -> SeqAct_Interp_1. Its touch is player-only, so here the fired check started PMCheckState_0 ~1 s after the host's run, by
// when PlotSync had already set 20513 to the host's new 1: our check took the empty True branch and CutsceneWatch's 3 s chain
// wait started the scene late. A plot check a mirrored event fires directly is answered by the host's outputs, like a
// random pick: the host sends the outputs it fired (KismetOpResult); our copy takes them (PMCheckState is native: its
// impulses are set before its script event, the 'already' path).
// v0.21.106 (me3-qa 003296, v0.21.105, Tuchanka's Hammers_Rise thumpers 4 s late here): 850bossroad Hammers_Rise.SFXSeqEvt_Touch_1
// -> BioSeqAct_ToggleSave_0 -> BioSeqAct_PMCheckState_12 (bool 19098; only False is linked) -> PMExecuteTransition_0 -> SeqAct_Interp_0.
// The same race one op further down: a check up to kFedCheckHops ops after a mirrored event (through any op) is answered by the host.
bool KismetSync::EventFedCheck(UObject* op) {
    EngineBridge& eb = EngineBridge::Get();
    if (!op) return false;
    const double now = EngineBridge::NowMs();
    const uint64_t epoch = eb.WorldEpoch();
    if (epoch != m_fedChecksEpoch || m_events.size() != m_fedChecksFor || now - m_fedChecksMs > 5000.0) {
        m_fedChecks.clear();
        m_fedChecksEpoch = epoch;
        m_fedChecksFor = m_events.size();
        m_fedChecksMs = now;
        std::unordered_set<UObject*> seen;
        std::vector<UObject*> level, next;
        for (const Entry& e : m_events) {
            if (e.evt && Alive(e) && seen.insert(e.evt).second) level.push_back(e.evt);
        }
        for (int hop = 0; hop < kFedCheckHops && !level.empty() && seen.size() < 20000; ++hop) {
            next.clear();
            for (UObject* from : level) {
                auto& outs = Field<TArray<uint8_t>>(from, SeqOp_OutputLinks);
                for (int l = 0; outs.Data && l < std::min(outs.Count, 16); ++l) {
                    auto& targets = Field<TArray<uint8_t>>(outs.Data + static_cast<size_t>(l) * SeqOutputLink_Stride, SeqOutputLink_Links);
                    for (int k = 0; targets.Data && k < std::min(targets.Count, 16); ++k) {
                        UObject* to = Field<UObject*>(targets.Data + static_cast<size_t>(k) * SeqOutputInputLink_Stride, SeqOutputInputLink_LinkedOp);
                        if (!to || !eb.IsLiveObject(to) || !eb.IsA(to, "SequenceOp") || !seen.insert(to).second) continue;
                        if (eb.IsA(to, "BioSeqAct_PMCheckState")) m_fedChecks.insert(to);
                        next.push_back(to);
                    }
                }
            }
            level.swap(next);
        }
    }
    return m_fedChecks.count(op) != 0;
}

int KismetSync::ResultOpKind(UObject* op) {
    const int kind = ResultKind(op);
    if (kind || !op) return kind;
    return EngineBridge::Get().IsA(op, "BioSeqAct_PMCheckState") && EventFedCheck(op) ? 2 : 0;
}

void KismetSync::OnOpResult(const KismetOpResultPacket& p) {
    if (!p.outputMask) return;
    const double now = EngineBridge::NowMs();
    auto own = m_ownRuns.find(p.pathHash);
    if (own != m_ownRuns.end()) {
        auto& runs = own->second;
        while (!runs.empty() && now - runs.front() > kOwnRunPairMs) runs.erase(runs.begin());
        if (!runs.empty()) {
            const double ahead = now - runs.front();
            runs.erase(runs.begin());
            if (runs.empty()) m_ownRuns.erase(own);
            if (m_resultLogs < 60) {
                ++m_resultLogs;
                char line[64];
                snprintf(line, sizeof(line), "%.2f s after our own run of it", ahead / 1000.0);
                Log(std::string("KismetSync: the host's result for ") + SafeString(p.path) + " came " + line + "; it was that run's, dropped");
            }
            return;
        }
        m_ownRuns.erase(own);
    }
    auto& q = m_opResults[p.pathHash];
    while (!q.empty() && (q.size() >= kOpResultQueue || now - q.front().ms > kOpResultKeepMs)) q.erase(q.begin());
    q.push_back(HostOpResult{ p.outputMask, now, WorldOrder::Get().Arrived(WorldOrder::Result, SafeString(p.path)) });
    if (m_resultLogs < 30) {
        ++m_resultLogs;
        char mask[16];
        snprintf(mask, sizeof(mask), "0x%X", p.outputMask);
        Log(std::string("KismetSync: the host's result for ") + SafeString(p.path) + ": outputs " + mask + " (kept 10 s for our copy)");
    }
}

void KismetSync::OnResultOpActivated(UObject* op) {
    NetManager& net = NetManager::Get();
    EngineBridge& eb = EngineBridge::Get();
    if (!op || !net.IsHost() || net.ConnectedClientCount() <= 0 || !eb.InMission() || !GameState::Get().Settings().kismetSync.load()) return;
    const int kind = ResultOpKind(op);   // v0.21.104
    if (!kind) return;
    auto& outs = Field<TArray<uint8_t>>(op, SeqOp_OutputLinks);
    const int n = outs.Data ? std::min(outs.Count, 32) : 0;
    uint32_t mask = 0;
    for (int i = 0; i < n; ++i)
        if (Field<uint32_t>(outs.Data + static_cast<size_t>(i) * SeqOutputLink_Stride, SeqOutputLink_Flags) & SeqOutputLink_bHasImpulse) mask |= 1u << i;
    const std::string path = NormalizePath(eb.FullPath(op, 12));
    if (!mask) {
        // a RandomSwitch whose native pick comes after its script event shows nothing yet: logged so a run tells
        if (m_resultSendLogs < 40) { ++m_resultSendLogs; Log("KismetSync: " + path + " (" + eb.Name(eb.ClassOf(op)) + ") ran here with no output set yet; nothing sent"); }
        return;
    }
    KismetOpResultPacket p{};
    CopyToField(p.path, path);
    p.pathHash = Fnv1a32(p.path);
    p.outputMask = mask;
    net.Broadcast(CH_WORLD, p, true);
    WorldOrder::Get().Sent(WorldOrder::Result, path, EngineBridge::NowMs());   // v0.21.205
    ++m_resultsSent;
    if (m_resultSendLogs < 40) {
        ++m_resultSendLogs;
        char m[16];
        snprintf(m, sizeof(m), "0x%X", mask);
        Log("KismetSync: told clients " + path + " (" + eb.Name(eb.ClassOf(op)) + ") fired outputs " + m + " (" + std::to_string(m_resultsSent) + " results sent)");
    }
}

bool KismetSync::OnResultOpActivating(UObject* op) {
    NetManager& net = NetManager::Get();
    EngineBridge& eb = EngineBridge::Get();
    if (!op || !net.IsClient() || !eb.InMission() || !GameState::Get().Settings().kismetSync.load()) return true;
    const int kind = ResultOpKind(op);   // v0.21.104
    if (!kind) return true;
    const double now = EngineBridge::NowMs();
    const std::string path = NormalizePath(eb.FullPath(op, 12));
    uint32_t mask = 0;
    auto it = m_opResults.find(Fnv1a32(path.c_str()));
    if (it != m_opResults.end()) {
        auto& q = it->second;
        while (!q.empty() && now - q.front().ms > kOpResultKeepMs) q.erase(q.begin());
        if (!q.empty()) { mask = q.front().mask; WorldOrder::Get().Applied(q.front().order); q.erase(q.begin()); }
        if (q.empty()) m_opResults.erase(it);
    }
    const std::string cls = eb.Name(eb.ClassOf(op));
    if (!mask) {
        auto& runs = m_ownRuns[Fnv1a32(path.c_str())];       // v0.18.93: the host's result for this run may still come
        while (!runs.empty() && (runs.size() >= kOpResultQueue || now - runs.front() > kOwnRunPairMs)) runs.erase(runs.begin());
        runs.push_back(now);
        ++m_resultsMissed;
        if (m_resultMissLogs < 30) { ++m_resultMissLogs; Log("KismetSync: our " + path + " (" + cls + ") ran with no host result here; it decides for itself (" + std::to_string(m_resultsMissed) + " so far)"); }
        return true;
    }
    auto& outs = Field<TArray<uint8_t>>(op, SeqOp_OutputLinks);
    const int n = outs.Data ? std::min(outs.Count, 32) : 0;
    if (n <= 0 || (n < 32 && (mask >> n))) {
        if (m_resultMissLogs < 30) { ++m_resultMissLogs; Log("KismetSync: the host's outputs for " + path + " don't fit our copy's " + std::to_string(n) + " outputs; it decides for itself"); }
        return true;
    }
    auto flagsOf = [&](int i) -> uint32_t& { return Field<uint32_t>(outs.Data + static_cast<size_t>(i) * SeqOutputLink_Stride, SeqOutputLink_Flags); };
    ++m_resultsTaken;
    char m[16];
    snprintf(m, sizeof(m), "0x%X", mask);
    bool already = false;                                     // RandomSwitch: did the native pick run before its event?
    for (int i = 0; i < n; ++i) if (flagsOf(i) & SeqOutputLink_bHasImpulse) already = true;
    if (kind == 1 || already) {
        for (int i = 0; i < n; ++i) {
            if (mask & (1u << i)) flagsOf(i) |= SeqOutputLink_bHasImpulse;
            else flagsOf(i) &= ~SeqOutputLink_bHasImpulse;
        }
        if (m_resultLogs < 60) { ++m_resultLogs; Log("KismetSync: our " + path + " (" + cls + ") takes the host's outputs " + m + (kind == 1 ? " (its script skipped)" : " (set over its own pick)")); }
        return kind != 1;
    }
    SwitchRestore r;
    r.op = op;
    r.epoch = eb.WorldEpoch();
    for (int i = 0; i < n; ++i) {
        uint32_t& f = flagsOf(i);
        if (!(mask & (1u << i)) && !(f & SeqOutputLink_bDisabled)) { f |= SeqOutputLink_bDisabled; r.links.push_back(i); }
    }
    if (!r.links.empty()) m_switchRestore.push_back(r);
    if (m_resultLogs < 60) { ++m_resultLogs; Log("KismetSync: our " + path + " (" + cls + ") picks the host's links " + m + " (" + std::to_string(r.links.size()) + " others off for this run)"); }
    return true;
}

void KismetSync::RestoreHeldEvents() {
    if (m_heldEvents.empty()) return;
    EngineBridge& eb = EngineBridge::Get();
    for (const HeldEvent& h : m_heldEvents) {
        if (h.epoch != eb.WorldEpoch() || !eb.IsLiveObject(h.evt) || eb.IsPendingKill(h.evt)) continue;   // went with its world
        auto& outs = Field<TArray<uint8_t>>(h.evt, SeqOp_OutputLinks);
        for (int i : h.links)
            if (outs.Data && i < outs.Count)
                Field<uint32_t>(outs.Data + static_cast<size_t>(i) * SeqOutputLink_Stride, SeqOutputLink_Flags) &= ~(SeqOutputLink_bDisabled | SeqOutputLink_bHasImpulse);
    }
    m_heldEvents.clear();
}

void KismetSync::RestoreSwitchOutputs() {
    if (m_switchRestore.empty()) return;
    EngineBridge& eb = EngineBridge::Get();
    for (const SwitchRestore& r : m_switchRestore) {
        if (r.epoch != eb.WorldEpoch() || !eb.IsLiveObject(r.op) || !eb.IsA(r.op, "SeqAct_RandomSwitch")) continue;   // went with its world
        auto& outs = Field<TArray<uint8_t>>(r.op, SeqOp_OutputLinks);
        for (int i : r.links)
            if (outs.Data && i < outs.Count)
                Field<uint32_t>(outs.Data + static_cast<size_t>(i) * SeqOutputLink_Stride, SeqOutputLink_Flags) &= ~SeqOutputLink_bDisabled;
    }
    m_switchRestore.clear();
}

// v0.18.99 (QA 000949). On a client, an event the host mirrors (hostCount > 0) whose own TriggerCount passes the host's latest count
// has run here more often than on the host: either our own chain fired it after the host's mirror did (a double run), or the host's
// next fire is still on its way. Logged with the output impulses seen here, which tells whether a fix can hold such a run back at
// this point. Diagnostic only: nothing is changed.
void KismetSync::OnEventActivated(UObject* evt) {
    NetManager& net = NetManager::Get();
    EngineBridge& eb = EngineBridge::Get();
    if (!evt || !net.IsClient() || !eb.InMission()) return;
    auto it = m_byPtr.find(evt);
    if (it == m_byPtr.end() || it->second >= m_events.size()) return;
    Entry& e = m_events[it->second];
    if (e.evt != evt || e.hostCount <= 0) return;
    const int32_t local = Field<int32_t>(evt, SeqEvent_TriggerCount);
    if (local <= e.hostCount) return;
    // v0.21.99 (me3-qa 003229): our own chain fired a remote event the host's run of which we already applied here: a double run.
    // Its outputs get their impulses after Activated (003229: none yet here), so with the links off this run reaches nothing.
    // v0.21.101 (me3-qa 003239, 600memorial: our own Combat.RemoteEvent_1 ran as the host's did, so the host's came as "already
    // fired here"; the host's second Touch_2 then ran it again here only, and Load_Mordin_Wrex_Wreav twice): any remote event the
    // host gave us a count for, not only one we fired for it
    if (eb.IsA(evt, "SeqEvent_RemoteEvent")) {
        // v0.21.252 (E188-1, me3-qa 000191): the squad selection inside a map: our own chain opens the gate behind this event only now, and
        // the host's run of it came before that. Every remote event in this sequence goes into such a gate, so a second run does nothing
        if (MissionIntro::Get().InMapSelection() && e.path.find(".REF_SelectAndLoadHenchmen.") != std::string::npos) {
            Field<int32_t>(evt, SeqEvent_TriggerCount) = e.hostCount;
            if (m_heldLogs < 30) { ++m_heldLogs; Log("KismetSync: our own " + e.path + " fired past the host's count of it; let through (the squad selection's own chain)"); }
            return;
        }
        HeldEvent h;
        h.evt = evt;
        h.epoch = eb.WorldEpoch();
        auto& houts = Field<TArray<uint8_t>>(evt, SeqOp_OutputLinks);
        for (int i = 0; houts.Data && i < std::min(houts.Count, 32); ++i) {
            uint32_t& fl = Field<uint32_t>(houts.Data + static_cast<size_t>(i) * SeqOutputLink_Stride, SeqOutputLink_Flags);
            if (!(fl & SeqOutputLink_bDisabled)) { fl |= SeqOutputLink_bDisabled; h.links.push_back(i); }
        }
        Field<int32_t>(evt, SeqEvent_TriggerCount) = e.hostCount;   // the host's next fire of it is still "not fired here"
        if (!h.links.empty() && m_heldEvents.size() < 64) m_heldEvents.push_back(h);
        if (m_heldLogs < 30) {
            ++m_heldLogs;
            Log("KismetSync: our own " + e.path + " fired past the host's count of it (here " + std::to_string(local) +
                ", host " + std::to_string(e.hostCount) + (e.firedForHost ? ", the host's run was applied here" : ", the host's came as already fired here") +
                "); held back: its " + std::to_string(h.links.size()) + " output links are off for this run (the host's own next fire still runs here)");
        }
        return;
    }
    if (local <= e.overLogged) return;
    e.overLogged = local;
    auto& outs = Field<TArray<uint8_t>>(evt, SeqOp_OutputLinks);
    uint32_t mask = 0;
    for (int i = 0; outs.Data && i < std::min(outs.Count, 32); ++i)
        if (Field<uint32_t>(outs.Data + static_cast<size_t>(i) * SeqOutputLink_Stride, SeqOutputLink_Flags) & SeqOutputLink_bHasImpulse) mask |= 1u << i;
    if (m_overRuns.size() < 64) m_overRuns.push_back(OverRun{ evt, it->second, local, mask, EngineBridge::NowMs() });   // v0.18.100: checked in 3 s
}

void KismetSync::OverRunTick(double now) {
    if (m_overRuns.empty()) return;
    std::vector<OverRun> keep;
    for (const OverRun& o : m_overRuns) {
        if (now - o.atMs < 3000.0) { keep.push_back(o); continue; }
        if (o.index >= m_events.size() || m_events[o.index].evt != o.evt) continue;   // gone with its world
        const Entry& e = m_events[o.index];
        if (e.hostCount >= o.local) continue;   // the host's own run came after all (it was on its way)
        static int s_logs = 0;
        if (s_logs >= 60) continue;
        ++s_logs;
        char m[16];
        snprintf(m, sizeof(m), "0x%X", o.mask);
        Log("KismetSync: our own " + e.path + " fired past the host's count (here " + std::to_string(o.local) + ", host " + std::to_string(e.hostCount) +
            " 3 s later" + (e.firedForHost ? "; we fired it for the host before" : "; never fired for the host here") + "; outputs with impulse then " + m +
            "): it ran here more often than on the host");
    }
    m_overRuns.swap(keep);
}

// v0.18.92 (C4, user decision 7 Nov ~18:35, option a). SeqAct_Teleport calls OnTeleport (through ProcessEvent) on each of its
// targets. "The player" here is our PC, or the squadmate it plays: a host scene's teleport of Shepard put our squadmate on
// Shepard's spot. Our Shepard copy follows the host's Shepard anyway, so a teleport that reaches our squadmate only as the
// player is skipped; one whose own variables name our squadmate (a henchman teleport) still runs.
bool KismetSync::OnTeleportHandler(UObject* target, void* parms) {
    NetManager& net = NetManager::Get();
    EngineBridge& eb = EngineBridge::Get();
    if (!target || !parms || !net.IsClient() || !eb.InMission()) return true;
    APawn* mine = SquadManager::Get().PossessedPawn();
    if (!mine) return true;
    UObject* pc = eb.PC();
    if (target != mine && target != pc) return true;
    UObject* action = *static_cast<UObject**>(parms);
    if (!action || !eb.IsLiveObject(action) || !eb.IsA(action, "SeqAct_Teleport")) return true;
    std::vector<UObject*> objs;
    bool player = false;
    CutsceneWatch::LinkObjects(action, "Target", objs, player);
    for (UObject* o : objs) {
        if (o == mine) return true;                                                  // a henchman teleport of our squadmate
        if (o != pc && eb.IsA(o, "Controller") && Field<APawn*>(o, Controller_Pawn) == mine) return true;
    }
    if (target == mine && !player) return true;                                  // reached it some other way: leave it
    if (m_teleportLogs < 30) {
        ++m_teleportLogs;
        Log("KismetSync: our " + eb.FullPath(action, 10) + " would move " + eb.NameWithNumber(mine) + " as the player; skipped (" +
            (target == pc ? "our controller" : "our squadmate") + "; our Shepard copy follows the host's)");
    }
    return false;
}

} // namespace ME3Coop
