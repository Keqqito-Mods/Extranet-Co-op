// v0.16.0 (ME1/ME2 port, step 2): Mass Effect 2's half of EngineBridge. v0.19.0: the game helpers the co-op modules in
// src/Game/Port use (health, AI, puppets, damage, saves, the main menu), built from the LE2 SDK and the Stage 1 probe
// results (docs/RESEARCH_LE2.md, TESTING.md "ME2 Stage 1").
#include "EngineBridge.hpp"

#include <algorithm>
#include <cmath>
#include <cstdlib>
#include <cstdio>
#include <cstring>
#include <unordered_map>
#include <unordered_set>
#include <vector>

#include "Core/Log.hpp"
#include "EngineHook.hpp"
#include "GameState.hpp"
#include "PortGame.hpp"
#include "PortHooks.hpp"
#include "PortSquad.hpp"
#include "PortBorrow.hpp"
#include "Network/NetManager.hpp"
#include "PowerWheelRoute.hpp"
#include "LevelKeep.hpp"
#include "RankHelperLE2.hpp"
#include "FireBlock.hpp"

namespace ME3Coop {

using namespace Sdk;

// v0.21.327 (E305-1, RUNT2 000305: the 410 gunship's copy turned by itself up to 80.8 degrees, its AI off but in FiringWeapon): a level's
// SFXSeqAct_FireWeaponAt runs in the client's own chain too. Its event FireWeapon(target) sets the AI's Focus and pushes FiringWeapon on top of
// Disabled (SFXGame.txt:195656, :71384), so the copy aims and fires for itself beside the host's replayed shots. For a pawn whose AI we keep off
// (our bit; clients' copies only) the event is skipped; the op then ends by its own time-out (fTimeOut) and its outputs still fire
extern std::atomic<bool> g_gunshipFlies;               // PortCombat, v0.21.329
namespace PortGame { void GunshipAfterCamera(); void GunshipAtEvent(UObject* object, const FNameRaw& event); }
namespace PortGame { void ClothesAtOp(UObject* op, const FNameRaw& event); }   // TalkStageLE2.cpp, v0.21.337
static std::atomic<uint32_t> s_fireWeaponName{ 0xFFFFFFFFu };
static bool s_aiFireSkip = true;   // probe `aifire skip|run`
namespace PortGame {
bool AiFireSkipOn() { return s_aiFireSkip; }
void AiFireNameTick() {   // game thread, once a second (AIOffWatchTick)
    static int s_tries = 0;
    if (s_fireWeaponName.load() != 0xFFFFFFFFu || s_tries >= 30) return;
    ++s_tries;
    FNameRaw n{};
    if (EngineBridge::Get().FindName("FireWeapon", n)) s_fireWeaponName.store(n.Index);
}
} // namespace PortGame
static bool DropAiFire(UObject* op, const FNameRaw& fname) {
    if (fname.Index != s_fireWeaponName.load(std::memory_order_relaxed) || !s_aiFireSkip) return false;
    EngineBridge& eb = EngineBridge::Get();
    if (!eb.IsOnGameThread() || !NetManager::Get().IsClient() || !eb.IsA(op, "SFXSeqAct_FireWeaponAt")) return false;
    APawn* pawn = Field<APawn*>(op, FireWeaponAt_Pawn);
    if (!pawn || !eb.IsLiveObject(pawn)) return false;
    AController* ai = eb.ControllerOf(pawn);
    if (!ai || !eb.IsLiveObject(ai) || !eb.IsA(ai, "SFXAI_NativeBase") || !(Field<int32_t>(ai, SFXAI_EnabledFlags) & AIRequester_Coop)) return false;
    static int s_lines = 0;
    if (s_lines < 40) { ++s_lines; Log("PortGame (ME2): the level's fire order for " + eb.NameWithNumber(pawn) + " skipped here (" + eb.FullPath(op) + "): the host's shots are shown"); }
    return true;
}
namespace PortGame {
void AiFireProbe(const std::string& arg) {
    if (arg.rfind("skip", 0) == 0) s_aiFireSkip = true; else if (arg.rfind("run", 0) == 0) s_aiFireSkip = false;
    Log(std::string("Probe: aifire ") + (s_aiFireSkip ? "skip: a level's fire order for a copy is skipped on a client" : "run: it runs, as before v0.21.327"));
}
} // namespace PortGame

namespace EngineHook {
void GameDetour(UObject* object, UFunction* function, void* parms, void* result) {
    if (function && object) {
        const FNameRaw fname = Field<FNameRaw>(function, Object_Name);
        if (g_gunshipFlies.load(std::memory_order_relaxed)) PortGame::GunshipAtEvent(object, fname);   // v0.21.331 (E305-1)
        if (IsPlayerTick(function, fname)) {
            float dt = parms ? *reinterpret_cast<float*>(parms) : 0.016f;
            EngineBridge::Get().OnPlayerTick(object, dt);
        }
        ObserveForProbes(object, function);
        if (!PortHooks::Allow(object, fname, parms)) return;   // v0.19.0: a client's own wheel pick (the host picks)
        if (DropAiFire(object, fname)) return;                 // v0.21.327 (E305-1): a level's fire order for a client's copy
        PortGame::ClothesAtOp(object, fname);                  // v0.21.337 (E4680-1): "the player" is dressed: our Shepard, not the squadmate we play
        if (FireBlockLE2::Drop(object, function)) return;      // v0.19.67 (ME3 v0.18.47): the host's Shepard copy fires on our input
        if (ClientEndGameLE2::Drop(object, function)) return;  // v0.19.67 (ME3 v0.18.21 S2): a client's own game over
        if (LevelKeepLE2::IsWatched(fname) && LevelKeepLE2::HoldTriggerEvent(object, fname, parms)) return;   // v0.19.133
        if (RankHelperLE2::HoldDeactivated(object, fname)) return;   // v0.21.81 (002404): the level-up helper stays after the Powers screen
        const bool wheelRoute = PowerWheelRoute::IsWatched(fname);    // v0.19.25 (item 7): power orders, casts, the wheel
        const bool playerTick = IsPlayerTick(function, fname);
        g_origProcessEvent(object, function, parms, result);
        if (playerTick && EngineBridge::Get().IsOnGameThread()) PowerWheelRoute::GuardWheelController("after the game's PlayerTick");   // v0.21.167 (003402)
        PortHooks::After(object, fname, parms);                        // v0.19.11: the host's cutscene camera on a client
        if (g_gunshipFlies.load(std::memory_order_relaxed) && fname.Index == PortHooks::g_updateCameraName.load(std::memory_order_relaxed))
            PortGame::GunshipAfterCamera();                            // v0.21.329 (E305-1)
        if (wheelRoute) PowerWheelRoute::OnAfter(object, fname, parms);
        if (LevelKeepLE2::IsWatched(fname)) LevelKeepLE2::AfterEvent(object, fname, parms);   // v0.19.59 (000662)
        return;
    }
    g_origProcessEvent(object, function, parms, result);
}
} // namespace EngineHook

// v0.19.0: the FName the detour compares (resolved once on the game thread; the pool never moves a name).
void EngineBridge::RefreshGameHooks() {
    // v0.19.0: the names and classes the detour compares (resolved once on the game thread; names never move).
    static bool s_classesDone = false;
    static double s_nextTryMs = 0;
    if (s_classesDone && PortHooks::g_handleEventName.load() != 0xFFFFFFFFu && PortHooks::g_selectResponseName.load() != 0xFFFFFFFFu &&
        PortHooks::g_activatedName.load() != 0xFFFFFFFFu && PortHooks::g_updateCameraName.load() != 0xFFFFFFFFu &&
        PortHooks::g_inputEventName.load() != 0xFFFFFFFFu && PortHooks::g_galaxyHandlerClass.load()) return;
    if (NowMs() < s_nextTryMs) return;   // a name not in the pools yet costs a whole walk: once every 2 s
    s_nextTryMs = NowMs() + 2000.0;
    if (PortHooks::g_selectResponseName.load() == 0xFFFFFFFFu) {
        FNameRaw n{};
        if (FindName("SelectResponse", n)) PortHooks::g_selectResponseName.store(n.Index);
    }
    if (PortHooks::g_handleEventName.load() == 0xFFFFFFFFu) {
        FNameRaw n{};
        if (FindName("HandleEvent", n)) PortHooks::g_handleEventName.store(n.Index);
    }
    if (PortHooks::g_activatedName.load() == 0xFFFFFFFFu) {   // v0.19.1 (R1.2)
        FNameRaw n{};
        if (FindName("Activated", n)) {
            PortHooks::g_activatedName.store(n.Index);
            Log("EngineBridge: watching SequenceOp.Activated (which input a Kismet op ran on)");
        }
    }
    if (PortHooks::g_inputEventName.load() == 0xFFFFFFFFu) {   // v0.19.157: the galaxy map's input (a client pilot's Land)
        FNameRaw n{};
        if (FindName("HandleInputEvent", n)) PortHooks::g_inputEventName.store(n.Index);
    }
    if (!PortHooks::g_galaxyHandlerClass.load())
        if (UClass* c = FindClass("BioSFHandler_PCGalaxyMap")) PortHooks::g_galaxyHandlerClass.store(c);   // loaded with the Normandy's GUI
    if (PortHooks::g_updateCameraName.load() == 0xFFFFFFFFu) {   // v0.19.11 (Track 3 item 8)
        FNameRaw n{};
        if (FindName("UpdateCamera", n)) PortHooks::g_updateCameraName.store(n.Index);
    }
    if (!s_classesDone) {
        if (UClass* c = FindClass("BioSFHandler_Conversation")) {
            PortHooks::g_convHandlerClass.store(c);
            PortHooks::g_pcConvHandlerClass.store(FindClass("BioSFHandler_PCConversation"));   // ME2's wheel (none in ME1)
            s_classesDone = true;
        }
    }
}

static UObject* PlayerSquadOf(EngineBridge& eb) {
    UObject* wi = eb.WorldInfo();
    return (wi && eb.IsA(wi, "BioWorldInfo")) ? Field<UObject*>(wi, BioWorldInfo_PlayerSquad) : nullptr;
}

// v0.21.147 (me2-qa 003303): the world in which DetectInMission last found a squadmate (0: none yet)
static uint64_t s_missionWorldEpoch = 0;
// True while this world had a squad of a mission once: N7 Hammerhead maps store the squad for the drive (the level's
// store_the_henchmen_in_the_squad), which DetectInMission reads as "no mission"; the fight goes on (LE2 only)
namespace PortGame {
bool LE2MissionWorldNow() { return s_missionWorldEpoch != 0 && s_missionWorldEpoch == EngineBridge::Get().WorldEpoch(); }
} // namespace PortGame

// v0.19.0: "in a mission" for ME2 co-op = the player's squad has a squadmate in this world (missions and hubs with a
// following squad: Omega, Illium...). The Normandy has Shepard alone (TESTING.md ME2 Stage 1: 1 member).
bool EngineBridge::DetectInMission() {
    // v0.21.334 (E4666-1, me2-qa 004666, Kasumi's gunship): the story borrowed our Kasumi 0.7 s into the landing scene; she wasn't in the squad
    // before we took her, so the hand-back left Shepard alone in it, the mission read as a hub and the host's camera and our level handling
    // stopped for the rest of the scene. A mission stays one while our squadmate is lent
    if (m_inMission && s_missionWorldEpoch == WorldEpoch() && NetManager::Get().IsClient() && PortBorrow::Get().MineLent()) return true;
    UObject* squad = PlayerSquadOf(*this);
    if (!squad) return false;
    auto& members = Field<TArray<uint8_t>>(squad, BioBaseSquad_Members);
    if (!members.Data || members.Count < 2 || members.Count > 16) return false;
    for (int i = 0; i < members.Count; ++i) {
        APawn* p = Field<APawn*>(members.Data + static_cast<size_t>(i) * MemberData_Size, MemberData_SquadMember);
        if (!p || !IsA(p, "SFXPawn_Henchman")) continue;
        // v0.21.231 (me2-qa 004002, F4002-1): Kasumi's mission has one squadmate; the client that plays her found nobody else in the squad, so
        // its mission counted as a hub and none of the host's events ran there. The one we play counts too, in a world that was a mission before
        if (p == PlayerPawn() && s_missionWorldEpoch != WorldEpoch()) continue;
        s_missionWorldEpoch = WorldEpoch();
        return true;
    }
    return false;
}

// BioPlayerController.GameModeManager2 -> SFXGameModeManager.CurrentMode (LE2 numbering; SdkLayout.hpp).
int EngineBridge::CurrentGameMode() {
    if (!m_pc || !IsA(m_pc, "BioPlayerController")) return -1;
    UObject* mgr = Field<UObject*>(m_pc, BioPC_GameModeManager2);
    return mgr ? Field<uint8_t>(mgr, GameModeManager_CurrentMode) : -1;
}

// The main menu is EntryMenu in all three games (TESTING.md ME2-S0: map `entrymenu` at the title).
void EngineBridge::ReturnToMainMenu(const std::string& why, bool force) {
    if (!force && !GameState::Get().Settings().menuOnSessionEnd.load()) return;
    if (!m_pc || !m_worldInfo || m_mapName == "None") return;
    std::string lower = m_mapName;
    std::transform(lower.begin(), lower.end(), lower.begin(), ::tolower);
    if (lower == "entrymenu") return;
    SetInputLocked(false);
    Log("EngineBridge: returning to the main menu (" + why + ")");
    GameState::Get().SetStatus(why + " Returning to the main menu...");
    if (!ExecuteConsoleCommand(L"open EntryMenu")) Log("EngineBridge: 'open EntryMenu' could not be issued");
}

bool EngineBridge::AtTitleScreen() { return false; }   // ME2 loads from the title screen (TESTING.md G1)

// v0.19.0: no fixed list; the squad decides (DetectInMission).
bool EngineBridge::IsCombatMissionMap(const std::string& mapName) {
    std::string lower = mapName;
    std::transform(lower.begin(), lower.end(), lower.begin(), ::tolower);
    return !lower.empty() && lower != "none" && lower != "entrymenu" && lower.rfind("biop_nor", 0) != 0;
}

// ---- Puppets and AI --------------------------------------------------------------------------------------------------
// As ME3: SetLocation/SetRotation through Call (indexed natives), velocity and acceleration for the animation, walk flag
// and BioPawn.fMoveMag; LE2 keeps the anim speed snapshot on the pawn's behavior.
// v0.19.99 (P98-1, 000852: the host's copy of a played hub squadmate moved at 294-402 u/s with velocity flickering 400 / 0, and
// its BioAnimNodeLocomotion never left Start / Stop / Idle for Moving; m_fDesiredMaxSpeed alone didn't help): ME1's v0.20.44 /
// v0.20.51 puppet speed. When the velocity we are given is about 0 while the pawn moves, its movement over the last ~0.3 s of
// samples gives it (smoothed), ignoring teleports and gaps over 0.25 s.
namespace {
struct PuppetSample { FVector pos; double ms; };
struct PuppetTrack {
    std::vector<PuppetSample> hist; FVector vel; double lastLogMs = 0;
    // v0.21.325: the yaw we set last, what the pawn turned by itself since, and its AI's focus
    bool haveYaw = false; int32_t yaw = 0; double yawMs = 0, turnFromMs = 0, turnMax = 0, turnSum = 0; int turns = 0, applies = 0, flips = 0, lastSign = 0;
    FVector focal; AActor* focalBase = nullptr; AActor* focus = nullptr; double focalMs = 0;
};
std::unordered_map<APawn*, PuppetTrack> s_puppetTrack;
uint64_t s_puppetTrackEpoch = 0;
int s_derivedLogs = 0;
}

static UObject* LocomotionModuleOf(EngineBridge& eb, APawn* p);   // v0.19.124 (O2), below

// v0.21.84 (me2-qa 002432, 002449: after the host loaded an older save the client's own Miranda stood where the host's Jacob stood, and the
// client's Jacob a few steps off; both games refused the other's move, as the spot was taken, until the player walked): once a world, in the
// first 5 s of its puppets, when a copy's spot is taken by the squadmate we play and it hasn't moved, the two change places here: the copy is
// lifted off its spot, ours goes there, the copy goes to its own. Our new position then goes to the host as always.
// v0.21.140 (me2-qa 003257, Unc1Explore landing: the client's copies of Jacob and Miranda each stood on the other's spot, both refused 253
// units off; the client took Miranda 6 s after the first puppet, past the 5 s): the 5 s also run from each new possession (the one try
// is per possession), and SwapCopies below does the same for two copies of the host's squadmates.
static uint64_t s_swapEpoch = 0;
static double s_swapFromMs = 0;
static bool s_swapped = false;
static APawn* s_swapMe = nullptr;
static double s_swapMeFromMs = 0;
static std::unordered_set<APawn*> s_pairTried;
static bool SwapPlaces(APawn* copy, const FVector& spot, const FVector& at) {
    EngineBridge& eb = EngineBridge::Get();
    const double now = EngineBridge::NowMs();
    APawn* me = PortSquad::Get().PossessedPawn();
    if (me != s_swapMe) { s_swapMe = me; s_swapMeFromMs = now; s_swapped = false; }
    if (s_swapped || !NetManager::Get().IsClient() || (now - s_swapFromMs > 5000.0 && now - s_swapMeFromMs > 5000.0)) return false;
    if (!me || me == copy || me != eb.PlayerPawn() || !eb.IsLiveObject(me) || !eb.IsA(me, "SFXPawn_Henchman") || !eb.IsA(copy, "SFXPawn_Henchman")) return false;
    const FVector mine = eb.Location(me);
    const FVector d = mine - spot;
    if (d.Size2D() > 90.0f || std::fabs(d.Z) > 120.0f || (spot - at).Size() > 800.0f || Field<FVector>(me, Actor_Velocity).Size2D() > 5.0f) return false;
    s_swapped = true;   // one try a world
    auto put = [&eb](APawn* p, float x, float y, float z) {
        Parms::SetLocation l{ { x, y, z }, 0 };
        return eb.Call(p, "SetLocation", "Actor", &l) && l.ReturnValue;
    };
    std::string how;
    if (!put(copy, at.X, at.Y, at.Z + 300.0f) && !put(copy, at.X, at.Y, at.Z + 150.0f)) how = "no room above the copy";
    else if (!put(me, at.X, at.Y, at.Z)) { how = "ours can't stand there"; put(copy, at.X, at.Y, at.Z); }
    else if (!put(copy, spot.X, spot.Y, spot.Z)) { put(me, mine.X, mine.Y, mine.Z); put(copy, at.X, at.Y, at.Z); how = "the copy still can't stand at its spot"; }
    COOP_EXPECT_MSG(how.empty(), "V284.swap", "our " + eb.NameWithNumber(me) + " and " + eb.NameWithNumber(copy) + " stay swapped: " + how);
    if (how.empty()) Log("Puppet: our " + eb.NameWithNumber(me) + " stood on " + eb.NameWithNumber(copy) + "'s spot after the load: they changed places");
    return how.empty();
}

// v0.21.140: two copies on each other's spots (003257). In the first 10 s of a world's puppets, a refused copy whose spot is held by
// another copy that wants this copy's spot: this one is lifted off, the other goes to its spot, this one to its own. One try a copy.
static bool SwapCopies(APawn* copy, const FVector& spot, const FVector& at) {
    EngineBridge& eb = EngineBridge::Get();
    if (!NetManager::Get().IsClient() || EngineBridge::NowMs() - s_swapFromMs > 10000.0 || s_pairTried.count(copy)) return false;
    if ((spot - at).Size() > 800.0f || !eb.IsA(copy, "SFXPawn_Henchman")) return false;
    APawn* me = PortSquad::Get().PossessedPawn();
    for (auto& kv : s_puppetTrack) {
        APawn* o = kv.first;
        if (o == copy || o == me || kv.second.hist.empty() || !eb.IsLiveObject(o) || !eb.IsA(o, "SFXPawn_Henchman")) continue;
        if (Field<uint32_t>(o, Actor_HiddenFlags) & Actor_bHidden) continue;
        const FVector oat = eb.Location(o), want = kv.second.hist.back().pos;
        const FVector d1 = oat - spot, d2 = want - at;
        if (d1.Size2D() > 90.0f || std::fabs(d1.Z) > 120.0f || d2.Size2D() > 90.0f || std::fabs(d2.Z) > 120.0f) continue;
        s_pairTried.insert(copy);
        s_pairTried.insert(o);
        auto put = [&eb](APawn* p, const FVector& v) {
            Parms::SetLocation l{ { v.X, v.Y, v.Z }, 0 };
            return eb.Call(p, "SetLocation", "Actor", &l) && l.ReturnValue;
        };
        std::string how;
        if (!put(copy, FVector(at.X, at.Y, at.Z + 300.0f)) && !put(copy, FVector(at.X, at.Y, at.Z + 150.0f))) how = "no room above " + eb.NameWithNumber(copy);
        else if (!put(o, want)) { how = eb.NameWithNumber(o) + " can't stand at its spot"; put(copy, at); }
        else if (!put(copy, spot)) { put(o, oat); put(copy, at); how = eb.NameWithNumber(copy) + " still can't stand at its spot"; }
        COOP_EXPECT_MSG(how.empty(), "V284.swapcopies", eb.NameWithNumber(copy) + " and " + eb.NameWithNumber(o) + " stay swapped: " + how);
        if (how.empty()) Log("Puppet: " + eb.NameWithNumber(copy) + " and " + eb.NameWithNumber(o) + " stood on each other's spots: they changed places");
        return how.empty();
    }
    return false;
}

// v0.21.275 (F4395-1, me2-qa 004395: our Garrus was sent the very spot our Shepard stood on; refused there and 50 and 120 units higher, he
// stayed 1423 units away for good): when a party member stands on a squadmate's spot, the copy goes 80 units beside it, where the way
// from the spot is free and there is a floor. Every later move tries the spot itself first. Two tries a second and copy
static bool PlaceBeside(APawn* copy, const FVector& spot, const FVector& at) {
    EngineBridge& eb = EngineBridge::Get();
    if (!eb.IsA(copy, "SFXPawn_Henchman")) return false;
    static std::unordered_map<APawn*, double> s_tried;
    const double now = EngineBridge::NowMs();
    if (s_tried.size() > 64) s_tried.clear();
    double& tried = s_tried[copy];
    if (tried > 0 && now - tried < 500.0) return false;
    tried = now;
    APawn* on = nullptr;
    for (APawn* p : eb.CollectPawns()) {
        if (p == copy || !PortGame::IsPartyPawn(p) || (Field<uint32_t>(p, Actor_HiddenFlags) & Actor_bHidden)) continue;
        const FVector d = eb.Location(p) - spot;
        if (d.Size2D() < 75.0f && std::fabs(d.Z) < 120.0f) { on = p; break; }
    }
    UObject* pc = eb.PC();
    if (!on || !pc) return false;
    auto hits = [&](const FVector& a, const FVector& b) {
        Parms::ActorTrace t{};
        t.TraceStart = { a.X, a.Y, a.Z };
        t.TraceEnd = { b.X, b.Y, b.Z };
        t.bTraceActors = 0;
        return !eb.Call(pc, "Trace", "Actor", &t) || t.ReturnValue != nullptr;
    };
    const double from = std::atan2(at.Y - spot.Y, at.X - spot.X);   // the side it comes from first, then alternating round
    for (int i = 0; i < 8; ++i) {
        const double a = from + ((i + 1) / 2) * ((i & 1) ? 1 : -1) * 0.7853981633974483;
        const FVector side(spot.X + static_cast<float>(std::cos(a)) * 80.0f, spot.Y + static_cast<float>(std::sin(a)) * 80.0f, spot.Z);
        if (hits(spot, side) || !hits(side, FVector(side.X, side.Y, side.Z - 250.0f))) continue;
        for (float dz : { 0.0f, 50.0f }) {
            Parms::SetLocation l{ { side.X, side.Y, side.Z + dz }, 0 };
            if (!eb.Call(copy, "SetLocation", "Actor", &l) || !l.ReturnValue) continue;
            static int s_logs = 0;
            if (s_logs < 20 && ++s_logs) Log("Puppet: " + eb.NameWithNumber(copy) + ": " + eb.NameWithNumber(on) + " stands on its spot: placed 80 units beside it");
            return true;
        }
    }
    return false;
}

bool EngineBridge::ApplyPuppetTransform(APawn* pawn, const FVector& pos, const FRotator& rot, const FVector& velIn) {
    if (!pawn) return false;
    FVector vel = velIn;
    if (s_puppetTrackEpoch != m_worldEpoch) { s_puppetTrackEpoch = m_worldEpoch; s_puppetTrack.clear(); s_derivedLogs = 0; }
    {
        const double now = NowMs();
        PuppetTrack& t = s_puppetTrack[pawn];
        if (!t.hist.empty()) {
            const PuppetSample& last = t.hist.back();
            FVector d = pos - last.pos; d.Z = 0;
            const double dt = (now - last.ms) / 1000.0;
            if (dt > 0.25 || (dt > 0.0005 && d.Size() / dt > 1500.0)) { t.hist.clear(); t.vel = FVector(0, 0, 0); }   // a gap or a teleport
        }
        t.hist.push_back({ pos, now });
        while (t.hist.size() > 2 && now - t.hist[1].ms >= 300.0) t.hist.erase(t.hist.begin());
        if (t.hist.size() > 64) t.hist.erase(t.hist.begin());
        FVector derived(0, 0, 0);
        const PuppetSample& first = t.hist.front();
        const double span = (now - first.ms) / 1000.0;
        if (t.hist.size() >= 2 && span >= 0.05) {
            FVector d = pos - first.pos; d.Z = 0;
            const FVector raw(static_cast<float>(d.X / span), static_cast<float>(d.Y / span), 0.0f);
            derived = FVector(t.vel.X * 0.7f + raw.X * 0.3f, t.vel.Y * 0.7f + raw.Y * 0.3f, 0.0f);
        }
        t.vel = derived;
        if (velIn.Size2D() < 5.0f && derived.Size2D() > 15.0f) {
            vel = FVector(derived.X, derived.Y, velIn.Z);
            if (s_derivedLogs < 12) {
                ++s_derivedLogs;
                char line[160];
                snprintf(line, sizeof line, " moves at %.0f u/s (over %.2f s) with no velocity given; velocity set from its movement", derived.Size2D(), span);
                Log("Puppet: " + NameWithNumber(pawn) + line);
            }
        }
        // v0.19.99: what the engine left of our last velocity (physics between our applies), every 2 s per puppet, 15 lines
        static int s_velLogs = 0, s_velMode = -1;
        if (s_velMode != m_puppetMode) { s_velMode = m_puppetMode; s_velLogs = 0; }   // v0.19.100: 15 more for each puppet mode tried
        if (s_velLogs < 15 && now - t.lastLogMs >= 2000.0 && (velIn.Size2D() > 15.0f || derived.Size2D() > 15.0f)) {
            t.lastLogMs = now;
            ++s_velLogs;
            char line[200];
            snprintf(line, sizeof line, ": given velocity %.0f, ours %.0f, found %.0f (left since our last), moved %.0f u/s, physics %u, puppet mode %d",
                     velIn.Size2D(), vel.Size2D(), Field<FVector>(pawn, Actor_Velocity).Size2D(), derived.Size2D(), Field<uint8_t>(pawn, Actor_Physics), m_puppetMode);
            Log("Puppet: " + NameWithNumber(pawn) + line);
        }
        if (s_puppetTrack.size() > 64) s_puppetTrack.clear();
    }
    // v0.19.103 (P102-1, 000869: velocity, acceleration, fMoveMag and DesiredRotation all set, the copy's BioAnimNodeLocomotion
    // still reads Idle; a PlayerController or a real AI move drives it, our disabled SFXAI_Henchman doesn't): puppetmode 32, an
    // experiment. A puppet 30 to 400 units from its target is moved by its own controller (SFXAI_NativeBase.MoveTowardLocation)
    // instead of our SetLocation; nearer it holds, farther it is placed as before.
    // v0.19.105 (000877: with its AI disabled the controller never moved the copy; it stood and snapped every ~400 units):
    // puppetmode 64 is mode 32 with the copy's AI switched on while its player moves (off again at rest or when the mode goes)
    static std::unordered_set<APawn*> s_aiOnForMove;
    if (!(m_puppetMode & 64) && s_aiOnForMove.erase(pawn)) SetAIEnabled(pawn, false);
    if ((m_puppetMode & (32 | 64)) && IsA(pawn, "BioPawn")) {
        AController* ctrl = ControllerOf(pawn);
        const float d = (pos - Location(pawn)).Size2D();
        // v0.19.104 (000875: interpolation kept the copy within 30 units, so the 30-400 window never opened): whenever its
        // player moves, toward a point ~0.5 s ahead along the move (up to 400 units off; farther it is placed)
        if (ctrl && IsA(ctrl, "SFXAI_NativeBase") && vel.Size2D() > 15.0f && d <= 400.0f) {
            if ((m_puppetMode & 64) && s_aiOnForMove.insert(pawn).second) {
                const bool on = SetAIEnabled(pawn, true);
                Log("Puppet: " + NameWithNumber(pawn) + ": its AI on while its player moves (puppet mode 64): " + (on ? "OK" : "FAILED"));
            }
            const FVector lead(pos.X + vel.X * 0.5f, pos.Y + vel.Y * 0.5f, pos.Z);
            Parms::MoveTowardLocation mt{ { lead.X, lead.Y, lead.Z }, 0.0f };
            const bool ok = Call(ctrl, "MoveTowardLocation", "SFXAI_NativeBase", &mt);
            static int s_moveLogs = 0;
            if (s_moveLogs < 10) {
                ++s_moveLogs;
                char line[120];
                snprintf(line, sizeof line, ": its controller moves it toward a point 0.5 s ahead (target %.0f units away, puppet mode 32): %s", d, ok ? "OK" : "FAILED");
                Log("Puppet: " + NameWithNumber(pawn) + line);
            }
            if (ok) { Parms::SetRotation r{ { 0, rot.Yaw, 0 }, 0 }; Call(pawn, "SetRotation", "Actor", &r); return true; }
        } else if (ctrl && d < 30.0f && vel.Size2D() < 15.0f) {
            if (s_aiOnForMove.erase(pawn)) SetAIEnabled(pawn, false);   // v0.19.105: at rest, ours again
            return true;   // there, and its player stands: leave it to its idle
        }
    }
    if (m_puppetMode & 1) Field<uint8_t>(pawn, Actor_Physics) = Physics_Walking;
    {   // v0.21.84 (SwapPlaces): when this world's first puppet was placed
        if (WorldEpoch() != s_swapEpoch) { s_swapEpoch = WorldEpoch(); s_swapFromMs = NowMs(); s_swapped = false; s_swapMe = nullptr; s_pairTried.clear(); }
    }
    Parms::SetLocation loc{ { pos.X, pos.Y, pos.Z }, 0 };
    // v0.21.199 (me2-qa 003705: Shepard's copy stood 59 units too high and 35 off beside the host's for the first 19 s of Liara's talk): a
    // scene may stand Shepard where his cylinder touches the world. SetLocation (MassEffect2.exe+0x57ab10) looks for a free spot near
    // the target when bCollideWorld or bCollideWhenPlacing is set (+0x57ac03) and moved the copy there at every apply. In a talk or scene
    // Shepard's copy (PortSquad's mirror) is put exactly on the host's spot; the flags come back right after the move.
    // v0.21.200 (me2-qa 003716, 003717: it never ran in two other talks): .199 asked for actor collision off, as the mirror sets it, but
    // the copy was refused a spot in the middle of Liara's end talk (003700), which with it off only the world check does: the scene most
    // likely turns it on again. Any mirror now, whatever its actor collision; its flags are logged when they change in a scene
    uint32_t& collide = Field<uint32_t>(pawn, Actor_CollideFlags);
    const uint32_t worldBits = collide & (Actor_bCollideWorld | Actor_bCollideWhenPlacing);
    const int sceneMode = CurrentGameMode();
    const bool sceneMirror = NetManager::Get().IsClient() && pawn == PortSquad::Get().ShepardMirror() && !IsA(pawn, "Vehicle") &&
                             (PortGame::IsConversationMode(sceneMode) || PortGame::IsCinematicMode(sceneMode));
    if (sceneMirror) {
        static uint64_t s_flagEpoch = 0;
        static uint32_t s_flagsSeen = 0;
        static int s_flagLogs = 0;
        constexpr uint32_t kShown = Actor_bCollideWorld | Actor_bCollideWhenPlacing | Actor_bCollideActors | Actor_bBlockActors;
        if (s_flagEpoch != WorldEpoch()) { s_flagEpoch = WorldEpoch(); s_flagsSeen = ~0u; s_flagLogs = 0; }
        if ((collide & kShown) != s_flagsSeen && s_flagLogs < 12) {
            s_flagsSeen = collide & kShown;
            ++s_flagLogs;
            auto on = [&](uint32_t bit) { return (collide & bit) ? "on" : "off"; };
            Log("Puppet: " + NameWithNumber(pawn) + " in a scene (game mode " + std::to_string(sceneMode) + "): collision world " + on(Actor_bCollideWorld) +
                ", when placing " + on(Actor_bCollideWhenPlacing) + ", actors " + on(Actor_bCollideActors) + ", blocking " + on(Actor_bBlockActors) +
                ", physics " + std::to_string(Field<uint8_t>(pawn, Actor_Physics)));
        }
    }
    const bool exact = sceneMirror && worldBits;
    if (exact) collide &= ~worldBits;
    Call(pawn, "SetLocation", "Actor", &loc);
    if (exact) {
        collide |= worldBits;
        static uint64_t s_exactEpoch = 0;
        if (s_exactEpoch != WorldEpoch()) {
            s_exactEpoch = WorldEpoch();
            Log("Puppet: " + NameWithNumber(pawn) + ": a scene runs here: placed exactly on the host's spot, without the world's collision (first in this world)" + (loc.ReturnValue ? "" : ": refused"));
        }
    }
    // v0.21.61 (me2-qa 002124: after the host's goto teleported its Shepard 4146 units, the client's copy stopped 1132 units short and
    // stayed there 90 s while the host stood still, 'DIVERGE player1 location'): a refused SetLocation (the spot overlaps the world for
    // this copy's cylinder) left the copy at its last accepted spot. A refusal more than 100 units off is tried 50 and 120 units
    // higher (as the probe's goto does); the first 20 refusals are logged with the outcome.
    // v0.21.62 (me2-qa 002142: the host's copy of Player 2's Hammerhead used all 20 lines on the lava drive and was lifted 120 units):
    // vehicles are left as before (no retry; HammerLE2 places them); the log cap is 5 lines per pawn
    // v0.21.62 (me2-qa 002147: 20 lines at the squad screen's launch, Garrus and Legion parked under the map at z -79809): nor a pawn
    // parked far under the world or hidden
    if (!loc.ReturnValue && !IsA(pawn, "Vehicle") && pos.Z > -50000.0f && !(pos.X == 0.0f && pos.Y == 0.0f && pos.Z == 0.0f) && !(Field<uint32_t>(pawn, Actor_HiddenFlags) & Actor_bHidden)) {
        const FVector at = Location(pawn);
        const float off = (pos - at).Size();
        bool placed = false;
        float up = 0.0f;
        const bool swapped = off > 100.0f && (SwapPlaces(pawn, pos, at) || SwapCopies(pawn, pos, at));
        if (off > 100.0f && !swapped) {
            for (float dz : { 50.0f, 120.0f }) {
                Parms::SetLocation l2{ { pos.X, pos.Y, pos.Z + dz }, 0 };
                if (Call(pawn, "SetLocation", "Actor", &l2) && l2.ReturnValue) { placed = true; up = dz; break; }
            }
        }
        const bool beside = off > 100.0f && !swapped && !placed && PlaceBeside(pawn, pos, at);   // v0.21.275
        static std::unordered_map<APawn*, int> s_refusals;
        if (s_refusals.size() > 64) s_refusals.clear();
        if (off > 100.0f && !swapped && !beside && s_refusals[pawn] < 5) {
            ++s_refusals[pawn];
            char line[200];
            snprintf(line, sizeof line, ": SetLocation refused at (%.0f %.0f %.0f), %.0f units from where it stands: %s", pos.X, pos.Y, pos.Z, off,
                     placed ? (up < 100.0f ? "placed 50 units higher" : "placed 120 units higher") : "left where it was");
            Log("Puppet: " + NameWithNumber(pawn) + line);
        }
    }
    // v0.21.325 (the user, 30 Dec: characters swing back and forth, "as if trying to look at two places at once"): a pawn's AI, off or not, turns it to
    // its focal point every tick (JokerWatchLE2, v0.21.290), and we turn it to its player's or the host's yaw. A focus that stays the same for 2 s is
    // left over from before we took the pawn, and is taken away; a newer one can be a power's (SFXGame.txt:69874). Puppet mode 256 leaves it, to compare
    {
        PuppetTrack& t = s_puppetTrack[pawn];
        const double tnow = NowMs();
        AController* ai = ControllerOf(pawn);
        if (ai && (!IsLiveObject(ai) || !IsA(ai, "SFXAI_NativeBase"))) ai = nullptr;
        if (t.haveYaw && tnow - t.yawMs < 250.0) {
            const double own = static_cast<double>(static_cast<int16_t>((Rotation(pawn).Yaw - t.yaw) & 0xFFFF)) * 360.0 / 65536.0;
            ++t.applies;
            t.turnMax = std::max(t.turnMax, std::fabs(own)); t.turnSum += std::fabs(own);
            if (std::fabs(own) > 1.0) {
                ++t.turns;
                const int sign = own > 0 ? 1 : -1;
                if (t.lastSign && sign != t.lastSign) ++t.flips;
                t.lastSign = sign;
            }
        }
        if (t.turnFromMs <= 0) t.turnFromMs = tnow;
        if (tnow - t.turnFromMs >= 5000.0) {
            static int s_turnLogs = 0;
            if (t.turns > 0 && s_turnLogs < 300) {
                ++s_turnLogs;
                const FVector fp = ai ? Field<FVector>(ai, Controller_FocalPosition) : FVector(0, 0, 0);
                char b[320];
                snprintf(b, sizeof b, " turned by itself between our turns: %d of %d times over 1 degree in 5 s, most %.1f, %.1f on average, %d changes of side; speed %.0f, physics %u, AI %s, focal point (%.0f, %.0f, %.0f)%s%s, puppet mode %d",
                         t.turns, t.applies, t.turnMax, t.applies ? t.turnSum / t.applies : 0.0, t.flips, vel.Size2D(), Field<uint8_t>(pawn, Actor_Physics), ai ? "yes" : "none", fp.X, fp.Y, fp.Z,
                         ai && Field<AActor*>(ai, Controller_FocalBase) ? ", a base" : "", ai && Field<AActor*>(ai, Controller_Focus) ? ", a focus" : "", m_puppetMode);
                Log("Puppet: " + NameWithNumber(pawn) + b);
            }
            t.turnFromMs = tnow; t.turnMax = t.turnSum = 0; t.turns = t.applies = t.flips = t.lastSign = 0;
        }
        if (ai && !(m_puppetMode & 256)) {
            FVector& point = Field<FVector>(ai, Controller_FocalPosition);
            AActor*& base = Field<AActor*>(ai, Controller_FocalBase);
            AActor*& focus = Field<AActor*>(ai, Controller_Focus);
            const bool any = point.X != 0.0f || point.Y != 0.0f || point.Z != 0.0f || base || focus;
            if (!any) t.focalMs = 0;
            else if (t.focalMs <= 0 || focus != t.focus || base != t.focalBase || (point - t.focal).Size() > 1.0f) { t.focalMs = tnow; t.focal = point; t.focalBase = base; t.focus = focus; }
            else {   // v0.21.326 (000301): at the next tick, no longer after 2 s: a replayed cast sets one (UsePowerOnTarget, SFXGame.txt:69874), and the yaw is the host's in a cast too
                static int s_focalLogs = 0;
                if (s_focalLogs < 40) {
                    ++s_focalLogs;
                    char b[200];
                    snprintf(b, sizeof b, "'s AI is off but had a focal point (%.0f, %.0f, %.0f)%s%s: taken away", point.X, point.Y, point.Z, base ? ", a base" : "", focus ? ", a focus" : "");
                    Log("Puppet: " + NameWithNumber(pawn) + b);
                }
                point = FVector(0, 0, 0); base = nullptr; focus = nullptr; t.focalMs = 0;
            }
        }
        t.haveYaw = true; t.yaw = rot.Yaw; t.yawMs = tnow;
    }
    Parms::SetRotation r{ { rot.Pitch, rot.Yaw, rot.Roll }, 0 };
    Call(pawn, "SetRotation", "Actor", &r);
    Field<FVector>(pawn, Actor_Velocity) = vel;
    // v0.19.100 (P99-1, 000858: we write velocity 308 and find 0 at the next apply while the copy moves 397 u/s, so the
    // locomotion speed node reads 0): probe `puppetmode <bits>` tries the ways out in a session. 1 PHYS_Walking at each move,
    // 2 no acceleration, 4 acceleration toward the move at 1500 (ME1 bodymove 4), 8 PHYS_None while moving (no walking physics
    // to brake it; walking again at rest)
    // v0.19.102 (P101-1, 000865: fielddiff of the client's really walking Jacob against the host's copy): the walker's
    // Acceleration is its input acceleration, about 5x its velocity, its fMoveMag 1.0, its speed snapshot untouched, its
    // bIsWalking untouched and bDesiredRotationSet on while it moves. The default (mode 0) now does the same; mode 16 is the
    // old way (acceleration = velocity, fMoveMag speed/250, the snapshot and bIsWalking written).
    const bool legacy = (m_puppetMode & 16) != 0;
    if ((m_puppetMode & 4) && vel.Size2D() > 15.0f) {
        const float k = 1500.0f / vel.Size2D();
        Field<FVector>(pawn, Actor_Acceleration) = FVector(vel.X * k, vel.Y * k, 0.0f);
    } else if (!legacy && !(m_puppetMode & 2)) {
        const float s = vel.Size2D();
        Field<FVector>(pawn, Actor_Acceleration) = s > 15.0f ? FVector(vel.X * (2048.0f / s), vel.Y * (2048.0f / s), 0.0f) : FVector(0, 0, 0);
    } else if (!(m_puppetMode & 2)) Field<FVector>(pawn, Actor_Acceleration) = vel;
    if (m_puppetMode & 8) Field<uint8_t>(pawn, Actor_Physics) = vel.Size2D() > 15.0f ? Physics_None : Physics_Walking;
    // v0.19.113 (the user's 6 Nov decision, ME3 v0.18.76: fast-turn jitter): the rotation physics turns a pawn toward
    // DesiredRotation every tick, and it followed ours only while the copy moved, so a fast turn on the spot was pulled back
    if (IsA(pawn, "Pawn")) Field<FRotator>(pawn, Pawn_DesiredRotation) = FRotator(0, rot.Yaw, 0);
    if (IsA(pawn, "BioPawn")) {
        const float speed = vel.Size2D();
        uint32_t& walkFlags = Field<uint32_t>(pawn, Pawn_Flags5DC);
        UObject* beh = Field<UObject*>(pawn, BioPawn_Behavior);
        if (beh && !IsA(beh, "BioPawnBehavior")) beh = nullptr;
        uint32_t& rotFlags = Field<uint32_t>(pawn, Pawn_Flags5E0);
        if (speed > 15.0f) {
            if (legacy) {
                if (speed < 280.0f) walkFlags |= Pawn_bIsWalking; else walkFlags &= ~Pawn_bIsWalking;
                Field<float>(pawn, BioPawn_fMoveMag) = std::min(1.0f, speed / 250.0f);
                if (beh) Field<float>(beh, PawnBehavior_AnimMoveSpeedSnapshot) = speed;
            } else {
                Field<float>(pawn, BioPawn_fMoveMag) = 1.0f;
                Field<FRotator>(pawn, Pawn_DesiredRotation) = FRotator(0, rot.Yaw, 0);
                rotFlags |= Pawn_bDesiredRotationSet;
            }
            if (beh) Field<float>(beh, PawnBehavior_DesiredMaxSpeed) = 1.0f;   // v0.19.98: as a walking pawn's (ME1 v0.20.48)
        } else {
            Field<float>(pawn, BioPawn_fMoveMag) = 0.0f;
            if (!legacy) rotFlags &= ~Pawn_bDesiredRotationSet;
            if (beh) {
                if (legacy) Field<float>(beh, PawnBehavior_AnimMoveSpeedSnapshot) = 0.0f;
                Field<float>(beh, PawnBehavior_DesiredMaxSpeed) = 0.0f;
            }
        }
    }
    // v0.19.124 (O2): the locomotion module gets the move (puppet mode 128 leaves it out, to compare)
    if (!(m_puppetMode & 128) && IsA(pawn, "BioPawn")) {
        if (UObject* loco = LocomotionModuleOf(*this, pawn)) {
            const FVector a = Field<FVector>(pawn, Actor_Acceleration);
            Parms::LocomotionSetAcceleration sa{ { a.X, a.Y, a.Z } };
            const bool okA = Call(loco, "SetAcceleration", "SFXModule_Locomotion", &sa);
            Parms::LocomotionSetDesiredRotation sr{ { 0, rot.Yaw, 0 } };
            const bool okR = Call(loco, "SetDesiredRotation", "SFXModule_Locomotion", &sr);
            static int s_locoLogs = 0;
            if (s_locoLogs < 12 && a.Size2D() > 1.0f) {
                ++s_locoLogs;
                char line[200];
                snprintf(line, sizeof line, ": its SFXModule_Locomotion gets acceleration %.0f (%s) and yaw %d (%s); state %u, physics %u",
                         a.Size2D(), okA ? "OK" : "FAILED", rot.Yaw, okR ? "OK" : "FAILED", Field<uint8_t>(loco, LocomotionModule_CurrentState),
                         Field<uint8_t>(pawn, Actor_Physics));
                Log("Puppet: " + NameWithNumber(pawn) + line);
            }
        }
    }
    Field<uint32_t>(pawn, Actor_Flags280) &= ~Actor_bJustTeleported;
    return loc.ReturnValue != 0;
}

// SFXAI_NativeBase.EnableAI(bEnable, 64): our own requester bit (RESEARCH_LE2 B5: flags 0 -> 64, state Disabled).
bool EngineBridge::SetAIEnabled(APawn* pawn, bool enabled) {
    AController* ctrl = ControllerOf(pawn);
    if (!ctrl || !IsA(ctrl, "SFXAI_NativeBase")) return false;
    Parms::EnableAI p{ enabled ? 1u : 0u, AIRequester_Coop, 0 };
    return Call(ctrl, "EnableAI", "SFXAI_NativeBase", &p);
}

// ---- Health ----------------------------------------------------------------------------------------------------------
// Reads through BioPawn's events (C1: they agree with the fields). LE2 has no setters: SFXModule_Damage.CurrentHealth and
// the shield's CurrentShields are written directly (C2: they read back; regeneration continues from there).
static float FloatEvent(EngineBridge& eb, APawn* p, const char* fn) {
    if (!p || !eb.IsA(p, "BioPawn")) return -1.0f;
    Parms::FloatReturn r{ -1.0f };
    return eb.Call(p, fn, "BioPawn", &r) ? r.ReturnValue : -1.0f;
}
float EngineBridge::GetHealth(APawn* p) { return FloatEvent(*this, p, "GetCurrentHealth"); }
float EngineBridge::GetMaxHealth(APawn* p) { return FloatEvent(*this, p, "GetMaxHealth"); }
float EngineBridge::GetShields(APawn* p) { return FloatEvent(*this, p, "GetCurrentShields"); }
float EngineBridge::GetMaxShields(APawn* p) { return FloatEvent(*this, p, "GetMaxShields"); }

// v0.19.124 (O2, research by the native code, docs/LE2/RESULTS_O2_native_2026-11-08.md): a BioPawn's explore locomotion node
// (BioAnimNodeLocomotion, TickAnim at RVA 0x9ebc30) blends to the child its SFXModule_Locomotion's CurrentState (+0xF8) names,
// and that module's update (0xb9e690) leaves Idle only when its OWN PawnAcceleration (+0x78) is not zero or its
// PawnDesiredRotation's yaw is off the pawn's. Those are set only through the module's natives SetAcceleration /
// SetDesiredRotation (the controller's movement code), never from the pawn's own Acceleration field, so a puppet with its AI
// off stayed Idle and slid whatever we wrote to the pawn.
static UObject* LocomotionModuleOf(EngineBridge& eb, APawn* p) {
    auto& modules = Field<TArray<UObject*>>(p, Actor_Modules);
    for (int i = 0; modules.Data && i < modules.Count && i < 32; ++i)
        if (modules.Data[i] && eb.IsA(modules.Data[i], "SFXModule_Locomotion")) return modules.Data[i];
    return nullptr;
}

static UObject* DamageModuleOf(EngineBridge& eb, APawn* p) {
    auto& modules = Field<TArray<UObject*>>(p, Actor_Modules);
    for (int i = 0; modules.Data && i < modules.Count && i < 32; ++i)
        if (modules.Data[i] && eb.IsA(modules.Data[i], "SFXModule_Damage")) return modules.Data[i];
    return nullptr;
}

bool EngineBridge::SetHealth(APawn* p, float value) {
    if (!p || !IsA(p, "BioPawn")) return false;
    UObject* dm = DamageModuleOf(*this, p);
    if (!dm) return false;
    Field<float>(dm, ModuleDamage_CurrentHealth) = std::max(0.0f, value);
    return true;
}

// v0.21.233 (me2-qa 004009, F4009-1: Hock's gunship went from 2127 to 51249 shields under a client's fire): an enemy can wear several
// protections, each its own SFXShield_Base in the inventory (gunship and heavy mech: shield + armour; Vasir and the Praetorian: barrier +
// armour; BioPawn.GenerateInventoryFromLoadout). GetCurrentShields/GetMaxShields add them all up, GetShields gives the first only, and
// the total was written into that first one: every write added the others' points again. `value` is the total, so it is spread:
// a drop is taken from them in the inventory's order, as SFXInventoryManager.ProcessDamage (#26665) passes a hit on, a rise fills each up
// to its maximum in the same order. What no maximum holds goes to the first (a copy's own maximum can be below the host's).
bool EngineBridge::SetShields(APawn* p, float value) {
    if (!p || !IsA(p, "BioPawn")) return false;
    UObject* inv = Field<UObject*>(p, Pawn_InvManager);
    if (!inv || !IsLiveObject(inv) || IsPendingKill(inv)) return false;
    UObject* layers[8];
    int n = 0;
    UObject* it = Field<UObject*>(inv, InvManager_InventoryChain);
    for (int i = 0; it && IsLiveObject(it) && i < 64 && n < 8; ++i, it = Field<UObject*>(it, Inventory_Next))
        if (IsA(it, "SFXShield_Base")) layers[n++] = it;
    if (!n) return false;
    value = std::max(0.0f, value);
    if (n == 1) { Field<float>(layers[0], Shield_CurrentShields) = value; return true; }
    float before[8], total = 0.0f;
    for (int i = 0; i < n; ++i) total += before[i] = std::max(0.0f, Field<float>(layers[i], Shield_CurrentShields));
    float left = value - total;   // below 0: to take off; above 0: to add
    for (int i = 0; i < n; ++i) {
        float now = before[i];
        if (left < 0.0f) { const float d = std::min(now, -left); now -= d; left += d; }
        else if (left > 0.0f) { const float d = std::clamp(Field<float>(layers[i], Shield_MaxShieldsValue) - now, 0.0f, left); now += d; left -= d; }
        Field<float>(layers[i], Shield_CurrentShields) = now;
    }
    if (left > 0.0f) Field<float>(layers[0], Shield_CurrentShields) += left;
    static std::unordered_set<const void*> s_logged;   // once per pawn
    if (s_logged.size() < 60 && s_logged.insert(p).second) {
        std::string line = "EngineBridge: " + NameWithNumber(p) + " wears " + std::to_string(n) + " protections, set together:";
        for (int i = 0; i < n; ++i) {
            char part[160];
            snprintf(part, sizeof(part), "%s %s %.0f -> %.0f (max %.0f)", i ? "," : "", Name(ClassOf(layers[i])), before[i],
                     Field<float>(layers[i], Shield_CurrentShields), Field<float>(layers[i], Shield_MaxShieldsValue));
            line += part;
        }
        Log(line);
    }
    return true;
}

// v0.21.234: PortCombat's room for a hit on a copy with a maximum of 1 (the value only; a bonus recompute puts the level's own back)
bool EngineBridge::SetMaxHealth(APawn* p, float value) {
    if (!p || !IsA(p, "BioPawn") || value < 1.0f) return false;
    UObject* dm = DamageModuleOf(*this, p);
    if (!dm) return false;
    Field<float>(dm, ModuleDamage_MaxHealthValue) = value;
    return true;
}

// v0.19.181 (QA 001290/001297: "damage report ... dropped: the host's Shepard is dead" while the host drove its Hammerhead): the
// PlayerPawn is then a vehicle, not a BioPawn, and BioPawn's bIsDead bit read another field of it. A non-BioPawn isn't dead here.
bool EngineBridge::IsDead(const APawn* p) const {
    if (!p || !const_cast<EngineBridge*>(this)->IsA(p, "BioPawn")) return false;
    return (Field<uint32_t>(p, BioPawn_FlagsA94) & BioPawn_bIsDead) != 0;
}

// A squadmate at 0 health lies in state Downed until revived (BioPawn.Died with CheckGameOver false); Pawn.IsDead
// (native, health <= 0) covers that and real deaths.
bool EngineBridge::IsDownOrDead(APawn* p) {
    if (!p) return false;
    if (IsA(p, "BioPawn") && IsDead(p)) return true;
    Parms::BoolReturn r{ 0 };
    if (Call(p, "IsDead", "Pawn", &r) && r.ReturnValue) return true;
    return false;
}

// BioActorBehavior m_bMin1Health + m_bMin1HealthOverride (0x14C): what the game's Min1Health cheat sets (C3: Shepard
// stayed at 1 HP under 2 minutes of mech fire).
void EngineBridge::SetMin1Health(APawn* p, bool enabled) {
    if (!p || !IsA(p, "BioPawn")) return;
    UObject* beh = Field<UObject*>(p, BioPawn_Behavior);
    if (!beh || !IsA(beh, "BioActorBehavior")) return;
    uint32_t& f = Field<uint32_t>(beh, Behavior_Flags14C);
    const uint32_t bits = Behavior_bMin1Health | Behavior_bMin1HealthOverride;
    if (enabled) f |= bits; else f &= ~bits;
}

bool EngineBridge::ApplyDamage(APawn* victim, float amount, APawn* instigatorPawn, const char* damageType) {
    if (!victim || amount <= 0.0f) return false;
    Parms::TakeDamage d{};
    d.Damage = amount;
    d.InstigatedBy = instigatorPawn ? ControllerOf(instigatorPawn) : nullptr;
    const FVector loc = Location(victim);
    d.HitLocation = { loc.X, loc.Y, loc.Z };
    // SFXModule_Damage.SFXTakeDamage uses SFXDamageType_Default when the type isn't an SFXDamageType.
    d.DamageType = FindClass(damageType && strcmp(damageType, "SFXDamageType") != 0 ? damageType : "SFXDamageType_Default");
    if (!d.DamageType) d.DamageType = FindClass("DamageType");
    d.DamageCauser = instigatorPawn;
    return Call(victim, "TakeDamage", "Pawn", &d);
}

bool EngineBridge::GetAIDamageScale(float&) { return false; }
bool EngineBridge::SetAIDamageScale(float) { return false; }

int EngineBridge::GetMedigel(APawn*) { return -1; }   // not shared in the ME2 port yet
bool EngineBridge::AdjustMedigel(APawn*, int) { return false; }
int EngineBridge::GetDifficulty() { return -1; }
bool EngineBridge::SetDifficulty(int) { return false; }
const char* EngineBridge::DifficultyName(int level) {
    static const char* kNames[] = { "Casual", "Normal", "Veteran", "Hardcore", "Insanity" };
    return (level >= 0 && level <= 4) ? kNames[level] : "unknown";
}

int EngineBridge::GetPlotBool(int index) {
    UObject* wi = m_worldInfo;
    UObject* table = (wi && IsA(wi, "BioWorldInfo")) ? Field<UObject*>(wi, BioWorldInfo_GlobalVariables) : nullptr;
    if (!table) return -1;
    Parms::PlotGetBool g{ index, 0 };
    return Call(table, "GetBool", "BioGlobalVariableTable", &g) ? (g.ReturnValue ? 1 : 0) : -1;
}

// ---- Saves (v0.16.1, Stage 1 probes: saveinfo, loadsave) -----------------------------------------------------------
// LE2's SFXEngine is GEngine: the one non-default SFXEngine object.
UObject* EngineBridge::SfxEngine() {
    static UObject* s_engine = nullptr;
    if (!s_engine || IsPendingKill(s_engine)) {
        s_engine = nullptr;
        UClass* engineClass = FindClass("SFXEngine");
        TArray<UObject*>* objs = GObjects();
        if (!engineClass || !objs) return nullptr;
        for (int32_t i = 0; i < objs->Count; ++i) {
            UObject* o = objs->Data[i];
            if (o && ClassOf(o) == engineClass && strncmp(Name(o), "Default__", 9) != 0) { s_engine = o; break; }
        }
    }
    return s_engine;
}

UObject* EngineBridge::CurrentSaveGame() {
    UObject* engine = SfxEngine();
    return engine ? Field<UObject*>(engine, SFXEngine_CurrentSaveGame) : nullptr;
}

std::string EngineBridge::CurrentSaveFilename() {
    UObject* save = CurrentSaveGame();
    return save ? FStringToUtf8(Field<FStringRaw>(save, SaveGame_Filename)) : std::string();
}

bool EngineBridge::CanSave(std::string* reason) {
    if (!m_pc || !IsA(m_pc, "BioPlayerController")) { if (reason) *reason = "no BioPlayerController"; return false; }
    Parms::CanSave p{};
    if (!Call(m_pc, "CanSave", "BioPlayerController", &p)) { if (reason) *reason = "CanSave not found"; return false; }
    if (reason) *reason = FStringToUtf8(p.Reason);
    return p.ReturnValue != 0;
}

bool EngineBridge::QuickSave() {
    if (!m_pc || !IsA(m_pc, "BioPlayerController")) return false;
    Parms::NoParms p{};
    Log("EngineBridge: (ME2) BioPlayerController.QuickSave");
    return Call(m_pc, "QuickSave", "BioPlayerController", &p);
}

// Save file name -> SFXSaveDescriptor: Save_0012 = manual #12, AutoSave/QuickSave/ChapterSave = their type.
static bool DescribeSaveFile(const std::string& file, uint8_t& type, int32_t& index, std::wstring& stem) {
    std::string base = file;
    const size_t dot = base.find_last_of('.');
    if (dot != std::string::npos) base = base.substr(0, dot);
    stem.assign(base.begin(), base.end());
    std::string lower = base;
    std::transform(lower.begin(), lower.end(), lower.begin(), ::tolower);
    index = 0;
    if (lower.rfind("save_", 0) == 0) { type = SaveGameType_Manual; index = std::atoi(lower.c_str() + 5); return index > 0; }
    if (lower == "autosave") { type = SaveGameType_Auto; return true; }
    if (lower == "quicksave") { type = SaveGameType_Quick; return true; }
    if (lower == "chaptersave") { type = SaveGameType_Chapter; return true; }
    return false;
}

// What LE2's Load menu does (SFXSFHandler_Load.Callback_ConfirmLoadGame): QueueSaveGameCommand(1 = load, descriptor,
// a UI callback). The native command loads; no callback is needed (LE2 has no LoadSaveFromCallback).
bool EngineBridge::LoadSaveFile(const std::string& career, const std::string& file) {
    UObject* engine = SfxEngine();
    if (!engine) { Log("EngineBridge: LoadSaveFile: no SFXEngine"); return false; }
    uint8_t type = 0; int32_t index = 0; std::wstring stem;
    if (!DescribeSaveFile(file, type, index, stem)) { Log("EngineBridge: LoadSaveFile: can't describe '" + file + "'"); return false; }
    std::vector<wchar_t> careerBuf(career.begin(), career.end()); careerBuf.push_back(L'\0');
    std::vector<wchar_t> nameBuf(stem.begin(), stem.end()); nameBuf.push_back(L'\0');
    Parms::QueueSaveGameCommand q{};
    q.Action = 1;                                   // ESFXSaveGameAction load
    q.SaveDescriptor.Career = { careerBuf.data(), static_cast<int32_t>(careerBuf.size()), static_cast<int32_t>(careerBuf.size()) };
    q.SaveDescriptor.SaveName = { nameBuf.data(), static_cast<int32_t>(nameBuf.size()), static_cast<int32_t>(nameBuf.size()) };
    q.SaveDescriptor.Index = index;
    q.SaveDescriptor.Type = type;
    Log("EngineBridge: (ME2) loading " + career + "/" + file + " (type " + std::to_string(type) + ", index " + std::to_string(index) +
        ") via SFXEngine.QueueSaveGameCommand(1)");
    SetInputLocked(false);
    return Call(engine, "QueueSaveGameCommand", "SFXEngine", &q);
}

} // namespace ME3Coop

// v0.21.325 (the user, 30 Dec: characters "occasionally oscillate back and forth, as if trying to look at two places at once"; me2-qa T1). Probe `turnwatch on`:
// every tick, the 12 pawns nearest our view: the body's yaw and the head's against the body. A turn back is a change of side by more than 4 (body) or 8 (head)
// degrees; two within 2 s are logged with who moves the pawn, once in 5 s per pawn. Off unless asked for. Reads only.
namespace ME3Coop {
namespace PortGame {
namespace {
struct Swing {
    bool have = false; double top = 0, low = 0, last = 0, cur = 0; int dir = 0; std::vector<double> backs; int count = 0;
    void Reset() { have = false; dir = 0; backs.clear(); }
    // `cur` runs on without a wrap at 180 degrees
    bool Add(double deg, double band, double now) {
        if (!have) { have = true; cur = top = low = last = deg; dir = 0; return false; }
        double d = std::fmod(deg - last, 360.0);
        if (d > 180.0) d -= 360.0;
        if (d < -180.0) d += 360.0;
        last = deg; cur += d;
        top = std::max(top, cur); low = std::min(low, cur);
        bool back = false;
        if (dir >= 0 && cur < top - band) { back = dir > 0; if (back) lastSpan = std::fabs(top - turnAt); turnAt = top; dir = -1; low = cur; }
        else if (dir <= 0 && cur > low + band) { back = dir < 0; if (back) lastSpan = std::fabs(turnAt - low); turnAt = low; dir = 1; top = cur; }
        if (!back) return false;
        ++count;
        backs.push_back(now);
        while (!backs.empty() && now - backs.front() > 2000.0) backs.erase(backs.begin());
        return backs.size() >= 2;
    }
    double lastSpan = 0, turnAt = 0;   // the whole swing that just ended, from one turning point to the next
};
struct Turner { APawn* pawn = nullptr; Swing body, head; int axis = -1; double logMs = 0; int logs = 0; std::string name; };
bool s_turnOn = false;
std::vector<Turner> s_turners;
uint64_t s_turnEpoch = 0;
double s_turnListMs = 0, s_turnCostMs = 0;
int s_turnTicks = 0, s_turnLines = 0;
struct QuatParms { Sdk::FNameRaw BoneName; int32_t Space; int32_t Pad; float X, Y, Z, W; };
static_assert(sizeof(QuatParms) == 0x20 && offsetof(QuatParms, X) == 0x10, "GetBoneQuaternion layout (LE2 SDK Engine_f_structs.h)");
double Deg(int32_t u) { return static_cast<double>(static_cast<int16_t>(u & 0xFFFF)) * 360.0 / 65536.0; }

bool HeadYaw(EngineBridge& eb, Turner& t, double& out) {
    static Sdk::FNameRaw s_head{};
    static bool s_found = false;
    if (!s_found) s_found = eb.FindName("Head", s_head);
    UObject* mesh = Field<UObject*>(t.pawn, Sdk::Pawn_Mesh);
    if (!s_found || !mesh || !eb.IsLiveObject(mesh)) return false;
    QuatParms q{ s_head, 0, 0, 0, 0, 0, 0 };
    if (!eb.Call(mesh, "GetBoneQuaternion", "SkeletalMeshComponent", &q)) return false;
    const double x = q.X, y = q.Y, z = q.Z, w = q.W;
    if (std::fabs(x) + std::fabs(y) + std::fabs(z) < 1e-6) return false;   // no such bone
    const double ax[3][2] = { { 1 - 2 * (y * y + z * z), 2 * (x * y + z * w) }, { 2 * (x * y - z * w), 1 - 2 * (x * x + z * z) }, { 2 * (x * z + y * w), 2 * (y * z - x * w) } };
    if (t.axis < 0) {   // the bone's flattest axis at the start turns as the head does
        double best = 0;
        for (int i = 0; i < 3; ++i) { const double l = std::hypot(ax[i][0], ax[i][1]); if (l > best) { best = l; t.axis = i; } }
    }
    if (std::hypot(ax[t.axis][0], ax[t.axis][1]) < 0.3) return false;
    out = std::atan2(ax[t.axis][1], ax[t.axis][0]) * 180.0 / 3.14159265358979;
    return true;
}

void TurnLine(EngineBridge& eb, Turner& t, const char* what, const Swing& s, double now) {
    AController* c = eb.ControllerOf(t.pawn);
    if (c && !eb.IsLiveObject(c)) c = nullptr;
    const auto it = s_puppetTrack.find(t.pawn);
    const bool ours = it != s_puppetTrack.end() && it->second.haveYaw && now - it->second.yawMs < 250.0;
    int module = 999;
    auto& modules = Field<TArray<UObject*>>(t.pawn, Sdk::Actor_Modules);
    for (int i = 0; modules.Data && i < modules.Count && i < 32; ++i)
        if (modules.Data[i] && eb.IsA(modules.Data[i], "SFXModule_Locomotion")) { module = static_cast<int>(Deg(Field<FRotator>(modules.Data[i], Sdk::LocomotionModule_DesiredRotation).Yaw)); break; }
    const bool ai = c && eb.IsA(c, "SFXAI_NativeBase");
    AActor* focus = ai ? Field<AActor*>(c, Sdk::Controller_Focus) : nullptr;
    if (focus && !eb.IsLiveObject(focus)) focus = nullptr;
    char b[460];
    snprintf(b, sizeof b, "TurnWatch: %s's %s turned back %d times in 2 s, %.1f degrees the last time; %s; speed %.0f, physics %u, game mode %d; body yaw %.1f, wanted %.1f, module's %d, ours %s; controller %s, focus %s; %d so far",
             t.name.c_str(), what, static_cast<int>(s.backs.size()), s.lastSpan, c && c == eb.PC() ? "played here" : ours ? "a copy we turn" : "turned by the game", eb.Velocity(t.pawn).Size2D(),
             Field<uint8_t>(t.pawn, Sdk::Actor_Physics), static_cast<int>(eb.CurrentGameMode()), Deg(eb.Rotation(t.pawn).Yaw), Deg(Field<FRotator>(t.pawn, Sdk::Pawn_DesiredRotation).Yaw), module,
             ours ? std::to_string(static_cast<int>(Deg(it->second.yaw))).c_str() : "none", c ? eb.NameWithNumber(c).c_str() : "none", focus ? eb.NameWithNumber(focus).c_str() : "none", s.count);
    Log(b);
}
} // namespace

void TurnWatchTick() {
    if (!s_turnOn) return;
    EngineBridge& eb = EngineBridge::Get();
    const double now = EngineBridge::NowMs();
    if (!eb.InGame() || !eb.WorldSettled() || !eb.PC()) { s_turners.clear(); s_turnListMs = 0; return; }
    if (s_turnEpoch != eb.WorldEpoch()) { s_turnEpoch = eb.WorldEpoch(); s_turners.clear(); s_turnListMs = 0; }
    if (now - s_turnListMs >= 1000.0) {
        s_turnListMs = now;
        Sdk::Parms::GetPlayerViewPoint vp{};
        if (!eb.Call(eb.PC(), "GetPlayerViewPoint", "Controller", &vp)) return;
        const FVector eye(vp.out_Location.X, vp.out_Location.Y, vp.out_Location.Z);
        std::vector<std::pair<float, APawn*>> near_;
        for (APawn* p : eb.CollectPawns()) {
            if (!eb.IsA(p, "BioPawn") || (Field<uint32_t>(p, Sdk::Actor_HiddenFlags) & Sdk::Actor_bHidden) || eb.IsDownOrDead(p)) continue;
            const float d = (eb.Location(p) - eye).Size();
            if (d < 3000.0f) near_.push_back({ d, p });
        }
        std::sort(near_.begin(), near_.end());
        if (near_.size() > 12) near_.resize(12);
        std::vector<Turner> next;
        for (auto& n : near_) {
            auto it = std::find_if(s_turners.begin(), s_turners.end(), [&](const Turner& t) { return t.pawn == n.second; });
            if (it != s_turners.end() && it->name == eb.NameWithNumber(n.second)) next.push_back(*it);
            else { Turner t; t.pawn = n.second; t.name = eb.NameWithNumber(n.second); next.push_back(t); }
        }
        s_turners.swap(next);
    }
    for (Turner& t : s_turners) {
        if (!eb.IsLiveObject(t.pawn) || eb.IsPendingKill(t.pawn)) { t.body.Reset(); t.head.Reset(); continue; }
        const double body = Deg(eb.Rotation(t.pawn).Yaw);
        double head = 0;
        const bool b = t.body.Add(body, 4.0, now);
        const bool h = HeadYaw(eb, t, head) && t.head.Add(head - body, 8.0, now);
        if ((b || h) && now - t.logMs >= 5000.0 && s_turnLines < 400) { t.logMs = now; ++s_turnLines; TurnLine(eb, t, b ? "body" : "head", b ? t.body : t.head, now); }
    }
    ++s_turnTicks; s_turnCostMs += EngineBridge::NowMs() - now;
}

void TurnWatchProbe(const std::string& arg) {
    if (arg.rfind("on", 0) == 0) { s_turnOn = true; s_turners.clear(); s_turnListMs = 0; s_turnTicks = 0; s_turnCostMs = 0; }
    else if (arg.rfind("off", 0) == 0) s_turnOn = false;
    char b[200];
    snprintf(b, sizeof b, "TurnWatch: %s, %d ticks, %.3f ms each, %d lines", s_turnOn ? "on" : "off", s_turnTicks, s_turnTicks ? s_turnCostMs / s_turnTicks : 0.0, s_turnLines);
    Log(b);
    // v0.21.326 (me2-qa, T1b): the played pawn at rest, on request
    EngineBridge& eb = EngineBridge::Get();
    APawn* me = eb.PlayerPawn();
    if (me && eb.PC() && eb.IsLiveObject(me) && eb.IsA(me, "BioPawn")) {
        std::string module = "none";
        auto& modules = Field<TArray<UObject*>>(me, Sdk::Actor_Modules);
        for (int i = 0; modules.Data && i < modules.Count && i < 32; ++i)
            if (modules.Data[i] && eb.IsA(modules.Data[i], "SFXModule_Locomotion")) { module = std::to_string(static_cast<int>(Deg(Field<FRotator>(modules.Data[i], Sdk::LocomotionModule_DesiredRotation).Yaw))); break; }
        char m[320];
        snprintf(m, sizeof m, "TurnWatch: we play %s: body yaw %.1f, view %.1f, wanted %.1f, module's %s; facing LOCKED: %s; in cover: %s; speed %.0f, physics %u, game mode %d", eb.NameWithNumber(me).c_str(),
                 Deg(eb.Rotation(me).Yaw), Deg(Field<FRotator>(eb.PC(), Sdk::Actor_Rotation).Yaw), Deg(Field<FRotator>(me, Sdk::Pawn_DesiredRotation).Yaw), module.c_str(),
                 (Field<uint32_t>(me, Sdk::Pawn_Flags5E0) & Sdk::Pawn_bLockDesiredRotation) ? "yes" : "no", Field<UObject*>(me, Sdk::BioPawn_CurrentLink) ? "yes" : "no", eb.Velocity(me).Size2D(),
                 Field<uint8_t>(me, Sdk::Actor_Physics), static_cast<int>(eb.CurrentGameMode()));
        Log(m);
    }
    for (const Turner& t : s_turners) Log("TurnWatch: " + t.name + ": body turned back " + std::to_string(t.body.count) + " times, head " + std::to_string(t.head.count) + (t.axis < 0 ? " (no head bone read)" : ""));
}
} // namespace PortGame
} // namespace ME3Coop
