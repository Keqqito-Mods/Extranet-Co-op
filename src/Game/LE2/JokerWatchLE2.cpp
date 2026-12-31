#include "JokerWatchLE2.hpp"
#include "PortTalk.hpp"

#include <algorithm>
#include <cctype>
#include <cmath>
#include <cstring>
#include <map>
#include <vector>

#include "Core/Log.hpp"
#include "EngineBridge.hpp"
#include "Network/NetManager.hpp"
#include "PortGame.hpp"
#include "PortSquad.hpp"
#include "PortWorld.hpp"
#include "SdkLayout.hpp"
#include "StateNet.hpp"

namespace ME3Coop { namespace PortGame { void HoldLevelLE2(const std::string& pkg, const std::string& why); bool HostFailedLE2(); } }   // PortGameLE2.cpp

namespace ME3Coop {
namespace JokerWatchLE2 {

using namespace Sdk;

namespace {
constexpr double kLevelMs = 200.0, kCheckMs = 1000.0;
constexpr double kCalmMs = 1000.0;       // our own scene or talk has been over this long before we start
constexpr double kReturnMs = 10000.0;    // the way back: our own decks get this long to show again
constexpr double kLoadWaitMs = 20000.0;  // the attack's first levels get this long to load before we go there all the same
constexpr double kMateWaitMs = 15000.0;  // our squadmate gets this long to be back after the lend
constexpr double kHoldMs = 300000.0;     // our squadmate's level is held this long after the section at most
constexpr int kMaxAsks = 12;             // a level our game changes back again and again is left alone

struct Level {
    bool wasLoad = false, wasShow = false;   // as our game had it
    bool brought = false;                    // it wasn't shown here: its events are off
    bool prepared = false;
    int asks = 0;                            // since the host's last change of it
    int32_t hostSaid = -1;
    double askMs = 0;
    UObject* level = nullptr;                // v0.21.312: the one whose events went off
    int32_t levelIndex = -1;
};
struct Event { UObject* evt; int32_t index; int32_t count; bool wasOn; std::string path; };
struct CutOp { UObject* op; int32_t index; uint32_t mask; bool told = false; double atMs = 0; };   // v0.21.291: the output links we switched off
struct Untagged { UObject* pawn; int32_t index; FNameRaw tag; };   // v0.21.294
struct Placed { APawn* pawn; int32_t index; bool off; int seen = -1; double shownMs = 0; };   // seen: -1 not yet, 0 hidden, 1 shown (v0.21.314)

bool s_on = true;                // v0.21.324 (step 6): on by default; the probe's `jokerwatch off` switches it off for a test
enum class Phase { Idle, Loading, Watching, Returning };
Phase s_phase = Phase::Idle;
uint64_t s_epoch = 0;
double s_sinceMs = 0, s_levelMs = 0, s_checkMs = 0, s_busyMs = 0, s_moveLogMs = 0;
std::map<std::string, Level> s_levels;   // by package, lower case
// v0.21.310 (E229-1, 000229: BioA_Nor_200 to 230, 310 and 320DLC stayed shown after watching, a wall in the debriefing's picture): what our game had
// loaded and shown as the watch began. A level's first difference from the host comes later: by then our pawn, with the host's Joker, had entered
// the lower decks' triggers, and their rooms were taken for ours
std::map<std::string, std::pair<bool, bool>> s_before;
std::vector<Event> s_events;
std::vector<Placed> s_placed;
std::vector<CutOp> s_cut;
std::vector<Untagged> s_untagged;
struct WatchedDoor { UObject* door; int32_t index; uint8_t type; };   // v0.21.296
std::vector<WatchedDoor> s_doors;
double s_doorsMs = 0;
double s_watchMs = 0, s_actorsMs = 0;   // v0.21.293: since when we watch; the last look at the scenes' actors
int s_actorLogs = 0;
int s_ftlTries = 0;                // v0.21.291
double s_ftlMs = 0;
APawn* s_body = nullptr;
int32_t s_bodyIndex = -1;
FVector s_home;
uint32_t s_homeCollide = 0;
bool s_homeHidden = false, s_bodyFree = true;
APawn* s_dressed = nullptr;       // v0.21.301: our Shepard copy, in the armour because of us (v0.21.300)
int32_t s_dressedIndex = -1;
bool s_dressTried = false;
bool s_bodyPlays = false;         // v0.21.299: a scene has our pawn
int s_ranLogs = 0, s_reEnabled = 0, s_moves = 0, s_refused = 0;
std::string s_waitWhy;
APawn* s_mate = nullptr;         // the squadmate we played last, and its level
int32_t s_mateIndex = -1;
std::string s_matePkg;
bool s_mateHid = false, s_holding = false;
double s_holdMs = 0;             // since when nothing but the hold is left (0: we still watch)
APawn* s_joker = nullptr;        // the placed Joker the host plays (BioD_Nor_CR3's BioPawn_4)
int32_t s_jokerIndex = -1;
UObject* s_sel = nullptr;        // our PC's BioPlayerSelection while it is switched off, and what it had
int32_t s_selIndex = -1;
float s_selFar = 0, s_selClose = 0;
uint8_t s_selMode = 1;
double s_selMs = 0;
bool s_selOff = false;
uint64_t s_mateEpoch = 0;
double s_mateWaitMs = 0;         // since when only our squadmate is missing to start

std::string LowerOf(std::string s) {
    for (char& c : s) c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
    return s;
}
bool OurFamily(const std::string& pkg) {
    return pkg.rfind("biod_nor", 0) == 0 || pkg.rfind("bioa_nor", 0) == 0 || pkg.rfind("biosnd_nor", 0) == 0;
}
bool AttackLevel(const std::string& pkg) { return pkg.rfind("biod_nor_cr3", 0) == 0; }

// v0.21.293 (E150-1): the squadmates' own levels, but for ours (PortGame::HoldLevelLE2 keeps that one)
bool MateLevel(const std::string& pkg) { return pkg.rfind("bioh_", 0) == 0; }

int32_t IndexOf(const UObject* o) {
    TArray<UObject*>* objs = EngineBridge::Get().GObjects();
    for (int32_t i = 0; o && objs && i < objs->Count; ++i) if (objs->Data[i] == o) return i;
    return -1;
}
bool BodyLives() {
    EngineBridge& eb = EngineBridge::Get();
    return s_body && eb.IsLiveAt(s_body, s_bodyIndex) && !eb.IsPendingKill(s_body);
}

template <class F> void EachLevel(F f) {
    EngineBridge& eb = EngineBridge::Get();
    UObject* wi = eb.WorldInfo();
    if (!wi) return;
    const std::string ours = LowerOf(s_matePkg);
    auto& levels = Field<TArray<UObject*>>(wi, WorldInfo_StreamingLevels);
    for (int i = 0; levels.Data && i < levels.Count && i < 1024; ++i) {
        UObject* ls = levels.Data[i];
        if (!ls || !eb.IsLiveObject(ls)) continue;
        const std::string pkg = LowerOf(eb.FNameToString(Field<FNameRaw>(ls, LevelStreaming_PackageName)));
        if (OurFamily(pkg) || (MateLevel(pkg) && pkg != ours)) f(ls, pkg);
    }
}

bool Ask(UObject* ls, bool load, bool show) {
    EngineBridge& eb = EngineBridge::Get();
    Parms::UpdateLevelStreaming u{ Field<FNameRaw>(ls, LevelStreaming_PackageName), load ? 1u : 0u, show ? 1u : 0u, 0u };
    return eb.PC() && eb.Call(eb.PC(), "ClientUpdateLevelStreamingStatus", "PlayerController", &u);
}

// Every Kismet event of these loaded levels off, before they are shown: nothing in them starts by itself (level loaded, touch, use, remote).
void Prepare(const std::map<UObject*, std::string>& loaded) {
    EngineBridge& eb = EngineBridge::Get();
    UClass* evtCls = eb.FindClass("SequenceEvent");
    UClass* pawnCls = eb.FindClass("Pawn");
    TArray<UObject*>* objs = eb.GObjects();
    if (!evtCls || !pawnCls || !objs) return;
    std::map<UObject*, int> events, pawns;
    for (int32_t i = 0; i < objs->Count; ++i) {
        UObject* o = objs->Data[i];
        if (!o) continue;
        const bool evt = eb.IsA(o, evtCls);
        if (!evt && !eb.IsA(o, pawnCls)) continue;
        UObject* level = nullptr;
        UObject* up = o;
        for (int d = 0; d < 16 && up && !level; ++d) {
            up = Field<UObject*>(up, Object_Outer);
            if (up && loaded.count(up)) level = up;
        }
        if (!level) continue;
        if (evt) {
            uint32_t& fl = Field<uint32_t>(o, SeqEvent_Flags);
            s_events.push_back({ o, i, Field<int32_t>(o, SeqEvent_TriggerCount), (fl & SeqEvent_bEnabled) != 0, eb.FullPath(o, 12) });
            fl &= ~SeqEvent_bEnabled;
            ++events[level];
        } else if (AttackLevel(loaded.at(level))) {
            s_placed.push_back({ static_cast<APawn*>(o), i, false });
            ++pawns[level];
        }
    }
    for (const auto& l : loaded)
        Log("JokerWatchLE2: " + l.second + " is loaded, not shown yet: " + std::to_string(events[l.first]) + " Kismet events off" +
            (pawns[l.first] ? ", " + std::to_string(pawns[l.first]) + " placed pawns" : std::string()));
}

// the host has CR3_Start loaded, and ours isn't in yet; v0.21.301 (E179-2, 000179: CR3_100 went before the attack's sounds, the watch began after 12.8 s): nor its sounds
bool StartLevelDue() {
    bool due = false;
    EachLevel([&](UObject* ls, const std::string& pkg) {
        int32_t host[3] = {};
        if ((pkg == "biod_nor_cr3_start" || pkg == "biosnd_norcrit3") && !Field<UObject*>(ls, LevelStreaming_LoadedLevel) && StateNet::PeerValue(kSlotHost, "stream." + pkg, StateNet::Field::Custom, host) && (host[0] & 3)) due = true;
    });
    return due;
}
// v0.21.301 (E179-1, 000179: the crewmen of CollectArrive_1_3 in front of stars for 1.8 s): the host's word that it shows the room comes that late; the
// scene's own word is here at once, and the room is loaded by then
double s_roomMs = -1e9;
bool RoomDue(const std::string& pkg, double now) { return now - s_roomMs < 4000.0 && (pkg == "bioa_nor_350" || pkg == "bioa_nor_305" || pkg == "bioa_nor_110"); }
// v0.21.312 (000244): NoStreaming's second after a scene counted only from a trigger event in the scene, so without one there was none
double s_sceneMs = -1e9;
void NoteHostScene(double now) {
    if (PortSquad::Get().HostInCinematic() || PortWorld::Get().HostInCinematic()) s_sceneMs = now;
}
void LevelsTick(double now) {
    NoteHostScene(now);
    if (now - s_levelMs < kLevelMs) return;
    s_levelMs = now;
    std::map<UObject*, std::string> fresh;
    EachLevel([&](UObject* ls, const std::string& pkg) {
        int32_t host[3] = {};
        if (!StateNet::PeerValue(kSlotHost, "stream." + pkg, StateNet::Field::Custom, host)) return;   // the host said nothing of it lately
        const bool hostLoad = (host[0] & 1) != 0, hostShow = (host[0] & 2) != 0 || RoomDue(pkg, now);
        const uint32_t f = Field<uint32_t>(ls, LevelStreaming_Flags);
        const bool load = (f & LevelStreaming_bShouldBeLoaded) != 0, show = (f & LevelStreaming_bShouldBeVisible) != 0;
        const bool loading = s_phase == Phase::Loading;   // ours stays as it is, the host's are only loaded
        auto it = s_levels.find(pkg);
        if (it == s_levels.end()) {
            // v0.21.303 (E196-1): a level of the attack is always ours to look after, also one our own game loads or shows; after the attack none stays
            const bool attack = AttackLevel(pkg) && (load || show || hostLoad || hostShow);
            if (!attack && loading && (load || !(hostLoad || hostShow))) return;
            if (!attack && hostShow == show && (hostShow || !hostLoad || load)) return;   // ours is as the host's: the game's own
            Level l;
            const auto b = s_before.find(pkg);
            l.wasLoad = (b != s_before.end() ? b->second.first : load) && !attack;
            l.wasShow = (b != s_before.end() ? b->second.second : show) && !attack;
            l.brought = attack || (!show && !(f & LevelStreaming_bIsVisible));
            l.prepared = !l.brought;
            if (attack && (load || show)) Log("JokerWatchLE2: " + pkg + ": our own game " + (show ? "shows" : "loads") + " it: taken over");
            it = s_levels.emplace(pkg, l).first;
        }
        Level& l = it->second;
        if (host[0] != l.hostSaid) { l.hostSaid = host[0]; l.asks = 0; }
        UObject* level = Field<UObject*>(ls, LevelStreaming_LoadedLevel);
        // v0.21.312 (000244): our game let go of BioD_Nor_CR3_300 after JokerLadder2 and loaded it again: a new level, its events on. Joker's touch
        // started Hostiles_Exit_Engineroom's scene here with its outputs
        if (l.brought && l.prepared && (!level || level != l.level || !EngineBridge::Get().IsLiveAt(level, l.levelIndex))) {
            l.prepared = false;
            l.asks = 0;
            Log("JokerWatchLE2: " + pkg + (level ? " was loaded again" : " was unloaded here") + ": its events go off again");
        }
        if (l.brought && !l.prepared && level && !(f & LevelStreaming_bHasLoadRequestPending)) {
            l.prepared = true;
            l.level = level;
            l.levelIndex = IndexOf(level);
            fresh[level] = pkg;
            return;   // its events go off now; it is shown in the next pass
        }
        // v0.21.298 (E156-2, 000162 to 000164): our game loads one level after another, and CR3_100 (4 to 6 s) went before CR3_Start, which the first
        // scene plays in: the host's scene began 7 s into the section, we went there after 12.7 s
        if (!load && pkg == "biod_nor_cr3_100" && !hostShow && now - s_sinceMs < kLoadWaitMs && StartLevelDue()) return;
        const bool wantLoad = l.wasLoad || hostLoad || hostShow || load;   // nothing is unloaded while we watch
        const bool wantShow = loading ? show : hostShow && l.prepared;
        if ((load == wantLoad && show == wantShow) || l.asks >= kMaxAsks || now - l.askMs < 500.0) return;
        l.askMs = now;
        ++l.asks;
        const bool ok = Ask(ls, wantLoad, wantShow);
        Log("JokerWatchLE2: " + pkg + (wantShow ? ": shown, as on the host" : wantLoad && !load ? ": loading, hidden" : ": hidden, as on the host") +
            (ok ? "" : " (the call FAILED)") + (l.asks > 1 ? " [" + std::to_string(l.asks) + "]" : "") + (l.asks == kMaxAsks ? "; from here on left to our game" : ""));
    });
    if (!fresh.empty()) Prepare(fresh);
}

// Did anything run in the levels we brought in? Events are kept off, counts are compared, the pawns' AI is off.
int s_collideLogs = 0;   // v0.21.296
void SetCollide(APawn* p, bool actors, bool block);
// v0.21.314 (E242-1, 000251: the deck 4 Scion, shown by the host's switch, was there and not hidden, but never drawn, nor its shadow): how a pawn
// the level shows stands 1.5 s later; a mesh that isn't attached or is away from its pawn is updated once
std::string BodyState(APawn* p) {
    EngineBridge& eb = EngineBridge::Get();
    UObject* m = Field<UObject*>(p, Pawn_Mesh);
    const FVector at = eb.Location(p);
    char b[320];
    if (!m || !eb.IsLiveObject(m)) return "no mesh";
    const float* o = &Field<float>(m, PrimComp_Bounds);
    UObject* wi = eb.WorldInfo();
    const float age = wi ? Field<float>(wi, WorldInfo_TimeSeconds) - Field<float>(m, PrimComp_LastRenderTime) : -1.0f;
    snprintf(b, sizeof b, "at (%.0f, %.0f, %.0f), mesh (%.0f, %.0f, %.0f), component 0x%X, primitive 0x%X, drawn %.1f s ago, physics %d, no tick %d, stasis %d, hidden %d, model %s", at.X, at.Y, at.Z, o[0], o[1], o[2],
             Field<uint32_t>(m, ActorComp_Flags), Field<uint32_t>(m, PrimComp_Flags), age, static_cast<int>(Field<uint8_t>(p, Actor_Physics)), (Field<uint32_t>(p, Actor_Flags280) & Actor_bNoTick) ? 1 : 0,
             (Field<uint32_t>(p, Actor_HiddenFlags) & Actor_bTickIsDisabled) ? 1 : 0, (Field<uint32_t>(p, Actor_HiddenFlags) & Actor_bHidden) ? 1 : 0, Field<UObject*>(m, SkelMeshComp_SkeletalMesh) ? "yes" : "NO");
    return b;
}
void SetPhysicsTo(APawn* p, uint8_t to);
bool MoveTo(APawn* p, const FVector& at);
struct Woken { APawn* pawn; int32_t index; FVector stood; double ms; };
std::vector<Woken> s_woken;   // v0.21.317: must not fall or walk off: checked for 5 s
void WokenTick(double now) {
    EngineBridge& eb = EngineBridge::Get();
    for (size_t i = 0; i < s_woken.size();) {
        Woken& w = s_woken[i];
        const bool live = eb.IsLiveAt(w.pawn, w.index) && !eb.IsPendingKill(w.pawn) && Field<UObject*>(w.pawn, Actor_WorldInfo) == eb.WorldInfo();
        if (live && Field<uint8_t>(w.pawn, Actor_Physics) != Physics_Interpolating && (eb.Location(w.pawn) - w.stood).Size() > 60.0f) {
            const FVector at = eb.Location(w.pawn);
            SetPhysicsTo(w.pawn, Physics_None);
            const bool ok = MoveTo(w.pawn, w.stood);
            char b[200];
            snprintf(b, sizeof b, " left its place after we woke it, at (%.0f, %.0f, %.0f): back to (%.0f, %.0f, %.0f) without physics: %s", at.X, at.Y, at.Z, w.stood.X, w.stood.Y, w.stood.Z, ok ? "OK" : "FAILED");
            Log("JokerWatchLE2: " + eb.FullPath(w.pawn, 6) + b);
        } else if (live && now - w.ms < 5000.0) { ++i; continue; }
        s_woken.erase(s_woken.begin() + static_cast<std::ptrdiff_t>(i));
    }
}
// v0.21.318 (E270-1, E275-1; 000270 and 000275): the engine puts a pawn that stands in no streaming trigger it knows of into stasis (bTickIsDisabled:
// out of its level's list of ticked actors, SetTickIsDisabled exe+0x3fb550; SetActive only looks at bNoTick and doesn't put it back). Here the host's
// levels are shown without their triggers, so the Scion stayed dark, its mesh never attached, and our Joker kept a scene's last pose or wasn't drawn.
// Out of it, once shown, near the host's Joker (elsewhere the floor may not be loaded), and not in a scene
bool OutOfStasis(APawn* p) {
    EngineBridge& eb = EngineBridge::Get();
    const uint8_t phys = Field<uint8_t>(p, Actor_Physics);
    if (!(Field<uint32_t>(p, Actor_HiddenFlags) & Actor_bTickIsDisabled) || phys == Physics_Interpolating || phys == Physics_RigidBody) return false;
    const std::string before = BodyState(p);
    Parms::BoolParm off{ 0u };
    const bool ok = eb.Call(p, "SetTickIsDisabled", "Actor", &off);
    static int s_stasisLogs = 0;
    if (s_stasisLogs++ < 60)
        Log("JokerWatchLE2: " + eb.FullPath(p, 6) + " was in stasis here (" + before + "): tick " +
            (!ok ? "call FAILED" : (Field<uint32_t>(p, Actor_HiddenFlags) & Actor_bTickIsDisabled) ? "still off" : "on"));
    return ok;
}
void StasisTick(double now) {
    EngineBridge& eb = EngineBridge::Get();
    if (s_phase != Phase::Watching || !s_joker || !eb.IsLiveAt(s_joker, s_jokerIndex)) return;
    const FVector near_ = eb.Location(s_joker);
    for (Placed& p : s_placed) {
        if (p.pawn == s_joker || !eb.IsLiveAt(p.pawn, p.index) || eb.IsPendingKill(p.pawn) || Field<UObject*>(p.pawn, Actor_WorldInfo) != eb.WorldInfo()) continue;
        if ((Field<uint32_t>(p.pawn, Actor_HiddenFlags) & Actor_bHidden) || (eb.Location(p.pawn) - near_).Size() > 2000.0f) continue;
        const FVector stood = eb.Location(p.pawn);
        if (OutOfStasis(p.pawn)) s_woken.push_back({ p.pawn, p.index, stood, now });
    }
}
void ShownTick(double now) {
    EngineBridge& eb = EngineBridge::Get();
    WokenTick(now);
    StasisTick(now);
    static int s_logs = 0;
    for (Placed& p : s_placed) {
        if (!eb.IsLiveAt(p.pawn, p.index) || eb.IsPendingKill(p.pawn) || Field<UObject*>(p.pawn, Actor_WorldInfo) != eb.WorldInfo()) continue;
        const bool hidden = (Field<uint32_t>(p.pawn, Actor_HiddenFlags) & Actor_bHidden) != 0;
        if (hidden) { p.seen = 0; p.shownMs = 0; continue; }
        if (p.seen == 0) p.shownMs = now;
        if (p.seen != 2) p.seen = 1;   // 2: attached again by us, looked at once more
        if (p.shownMs <= 0 || now - p.shownMs < 1500.0) continue;
        p.shownMs = 0;
        UObject* m = Field<UObject*>(p.pawn, Pawn_Mesh);
        const std::string before = BodyState(p.pawn);
        bool updated = false;
        // v0.21.317 (E270-1, 000270: the Scion was nearly black here, without a shadow, its mesh still waiting for its place): it sleeps, no physics or
        // no tick, as Joker's body did (.287, .297), so its light isn't updated. The host's is woken by the level's own events, which are off here
        if (p.seen != 2 && Field<uint8_t>(p.pawn, Actor_Physics) != Physics_Interpolating && eb.IsA(p.pawn, "BioPawn") && p.pawn != s_joker &&
            (Field<uint8_t>(p.pawn, Actor_Physics) == Physics_None || (Field<uint32_t>(p.pawn, Actor_Flags280) & Actor_bNoTick))) {
            const FVector stood = eb.Location(p.pawn);
            Parms::BoolParm on{ 1u };
            const bool ran = eb.Call(p.pawn, "SetActive", "Actor", &on);
            Field<uint32_t>(p.pawn, Actor_Flags280) &= ~Actor_bNoTick;
            if (Field<uint8_t>(p.pawn, Actor_Physics) == Physics_None && !eb.IsA(p.pawn, "SFXPawn_EDI")) SetPhysicsTo(p.pawn, Physics_Walking);   // EDI's globe hangs in the air
            eb.SetAIEnabled(p.pawn, false);
            s_woken.push_back({ p.pawn, p.index, stood, now });
            Log("JokerWatchLE2: " + eb.FullPath(p.pawn, 6) + " slept: SetActive " + (ran ? "ran" : "FAILED") + ", physics " + std::to_string(static_cast<int>(Field<uint8_t>(p.pawn, Actor_Physics))) + ", AI off");
        }
        // v0.21.315 (000264): the Scion and deck 3's EDI, never drawn, still had bNeedsReattach 1.5 s after they were shown; the drawn ones didn't
        if (m && eb.IsLiveObject(m) && (Field<uint32_t>(m, ActorComp_Flags) & 0x4u) && p.seen != 2) {
            Parms::ReattachComponent r{ m };
            updated = eb.Call(p.pawn, "ReattachComponent", "Actor", &r);
            p.seen = 2; p.shownMs = now;
        } else if (m && eb.IsLiveObject(m) && Field<uint8_t>(p.pawn, Actor_Physics) != Physics_Interpolating) {   // a scene moves its own
            const float* o = &Field<float>(m, PrimComp_Bounds);
            if (!(Field<uint32_t>(m, ActorComp_Flags) & 1u) || (FVector(o[0], o[1], o[2]) - eb.Location(p.pawn)).Size() > 200.0f) {
                Field<uint32_t>(m, SkelMeshComp_Flags440) |= 0x4u;   // bUpdateSkelWhenNotRendered
                Parms::ForceUpdate u{ 0 };
                updated = eb.Call(m, "ForceUpdate", "ActorComponent", &u);
            }
        }
        if (s_logs++ < 40) Log("JokerWatchLE2: " + eb.FullPath(p.pawn, 6) + " was shown here: " + before + (updated ? "; its mesh updated: " + BodyState(p.pawn) : std::string()));
    }
}
// v0.21.319 (E278-1, 000278: the AI core's console without its orange screens here): a console prefab switches its two emitters on as the player
// enters its volume (BioA_Nor_200.txt #2509, ComputerConsole01_Type_Prefab_Seq_0.SeqEvent_Touch_1; its sequence holds only gates and toggles). The
// levels' events are off while we watch, so this one is fired as Joker comes near its volume and leaves it, and is off again after it
void ConsoleTick() {
    EngineBridge& eb = EngineBridge::Get();
    static std::map<UObject*, int32_t> s_lit;   // the event -> its GObjects slot
    static int s_consoleLogs = 0;
    if (s_events.empty()) s_lit.clear();
    if (s_phase != Phase::Watching || !s_joker || !eb.IsLiveAt(s_joker, s_jokerIndex)) return;
    const FVector j = eb.Location(s_joker);
    for (Event& e : s_events) {
        if (!e.wasOn || e.path.find("ComputerConsole01_Type_Prefab_Seq") == std::string::npos || !eb.IsLiveAt(e.evt, e.index) || !eb.IsA(e.evt, "SeqEvent_Touch")) continue;
        UObject* vol = Field<UObject*>(e.evt, SeqEvent_Originator);
        if (!vol || !eb.IsLiveObject(vol) || eb.IsPendingKill(vol)) continue;
        const FVector d = j - eb.Location(static_cast<AActor*>(vol));
        const auto it = s_lit.find(e.evt);
        const bool lit = it != s_lit.end() && it->second == e.index;
        const float reach = lit ? 200.0f : 150.0f;
        const bool near_ = std::sqrt(d.X * d.X + d.Y * d.Y) < reach && std::fabs(d.Z) < 200.0f;
        if (near_ == lit) continue;
        uint32_t& fl = Field<uint32_t>(e.evt, SeqEvent_Flags);
        fl |= SeqEvent_bEnabled;
        int32_t out = near_ ? 0 : 1;   // Touched, UnTouched
        const bool ran = PortGame::ActivateEvent(e.evt, static_cast<AActor*>(vol), eb.PlayerPawn(), &out, 1);
        fl &= ~SeqEvent_bEnabled;
        e.count = Field<int32_t>(e.evt, SeqEvent_TriggerCount);
        if (near_) s_lit[e.evt] = e.index; else s_lit.erase(e.evt);
        if (s_consoleLogs++ < 40) Log("JokerWatchLE2: Joker " + std::string(near_ ? "comes to" : "leaves") + " a console: " + e.path + (ran ? " ran" : " did NOT run"));
    }
}
void CheckTick(double now) {
    if (now - s_checkMs < kCheckMs) return;
    s_checkMs = now;
    ShownTick(now);
    ConsoleTick();
    EngineBridge& eb = EngineBridge::Get();
    for (Event& e : s_events) {
        if (!eb.IsLiveAt(e.evt, e.index)) continue;
        uint32_t& fl = Field<uint32_t>(e.evt, SeqEvent_Flags);
        if (fl & SeqEvent_bEnabled) {
            fl &= ~SeqEvent_bEnabled;
            if (s_reEnabled++ < 10) Log("JokerWatchLE2: " + e.path + " was switched on again: off");
        }
        const int32_t c = Field<int32_t>(e.evt, SeqEvent_TriggerCount);
        if (c == e.count) continue;
        if (s_ranLogs++ < 40) Log("JokerWatchLE2: FINDING: " + e.path + " ran here (count " + std::to_string(e.count) + " -> " + std::to_string(c) + ")");
        e.count = c;
    }
    // v0.21.296 (E161-1, 000160 and 000161: Joker stopped 61 units from the scenes' origin, where the woken Praetorian plays, and was then put up in
    // the air): nobody the attack's levels placed needs collision here; the host's game decides who stands in whose way
    if (s_phase == Phase::Watching)
        for (Placed& p : s_placed) {
            if (!eb.IsLiveAt(p.pawn, p.index) || eb.IsPendingKill(p.pawn) || Field<UObject*>(p.pawn, Actor_WorldInfo) != eb.WorldInfo()) continue;
            if (!(Field<uint32_t>(p.pawn, Actor_CollideFlags) & (Actor_bCollideActors | Actor_bBlockActors))) continue;
            // v0.21.297 (E162-1, 000162): not Joker. A scene turns his collision on again; taken off a second into CollectArrive_Part2, he came out of it
            // with physics None, and his mesh stayed where the scene had it: never drawn in play. JokerTick takes his collision off once, as before
            if (p.pawn == s_joker || LowerOf(eb.FullPath(p.pawn, 6)) == "biod_nor_cr3.theworld.persistentlevel.biopawn_4") continue;
            SetCollide(p.pawn, false, false);
            if (s_collideLogs++ < 30)
                Log("JokerWatchLE2: " + eb.FullPath(p.pawn, 6) + ": its collision is off" +
                    ((Field<uint32_t>(p.pawn, Actor_CollideFlags) & (Actor_bCollideActors | Actor_bBlockActors)) ? " (FAILED)" : ""));
        }
    for (Placed& p : s_placed) {
        if (p.off || !eb.IsLiveAt(p.pawn, p.index) || eb.IsPendingKill(p.pawn)) continue;
        if (!eb.SetAIEnabled(p.pawn, false)) continue;   // no AI controller (yet)
        p.off = true;
        Log("JokerWatchLE2: " + eb.FullPath(p.pawn, 6) + ": its AI is off");
    }
}

// Every level the host shows is loaded here.
// v0.21.291 (me2-qa 000139): the attack's start sends re_FTLOff, seconds before we watch: the host's windows are dark, ours kept the blue
// of the faster-than-light flight. That event's one effect on the ship is this switch (no outputs), so we run it as we begin.
// Not put back at the end: the host's stays off too.
void FtlTick(double now) {
    if (s_ftlTries <= 0 || now - s_ftlMs < kCheckMs) return;
    s_ftlMs = now;
    --s_ftlTries;
    EngineBridge& eb = EngineBridge::Get();
    UObject* op = eb.FindObjectByPath("BioA_Nor_105.TheWorld.PersistentLevel.Main_Sequence.SeqAct_Toggle_0", "SeqAct_Toggle");
    if (!op) {
        if (s_ftlTries == 0) Log("JokerWatchLE2: FINDING: the switch of the flight's blue light isn't here; the windows may stay blue");
        return;
    }
    s_ftlTries = 0;
    Parms::ForceActivateInput in{ 1 };   // Turn Off
    const bool ok = eb.Call(op, "ForceActivateInput", "SequenceOp", &in);
    Log(std::string("JokerWatchLE2: the flight's blue light outside the windows: ") + (ok ? "switched off, as on the host" : "FINDING: the switch refused"));
}

// v0.21.293 (E150-1, me2-qa 000150, 000151: exe+0x573085, a scene's group still held Mordin after BioH_Professor_00 was gone): an actor whose
// level our game lets go of leaves the scene before the engine frees it.
void ActorsTick(double now) {
    if (s_cut.empty() || now - s_actorsMs < 100.0) return;
    s_actorsMs = now;
    EngineBridge& eb = EngineBridge::Get();
    UObject* wi = eb.WorldInfo();
    if (!wi) return;
    std::map<std::string, bool> stays;   // streaming level -> loaded, and to stay so
    auto& levels = Field<TArray<UObject*>>(wi, WorldInfo_StreamingLevels);
    for (const CutOp& c : s_cut) {
        if (!eb.IsLiveAt(c.op, c.index) || eb.IsPendingKill(c.op) || !eb.IsA(c.op, "SeqAct_Interp")) continue;
        auto& groups = Field<TArray<UObject*>>(c.op, Interp_GroupInst);
        for (int g = 0; groups.Data && g < groups.Count && g < 64; ++g) {
            if (!groups.Data[g] || !eb.IsLiveObject(groups.Data[g])) continue;
            UObject*& actor = Field<UObject*>(groups.Data[g], InterpGroupInst_GroupActor);
            if (!actor) continue;
            std::string what = "an actor that is gone";
            bool keep = eb.IsLiveObject(actor) && !eb.IsPendingKill(actor);
            if (keep) {
                if (stays.empty())
                    for (int i = 0; levels.Data && i < levels.Count && i < 1024; ++i)
                        if (levels.Data[i] && eb.IsLiveObject(levels.Data[i]))
                            stays[LowerOf(eb.FNameToString(Field<FNameRaw>(levels.Data[i], LevelStreaming_PackageName)))] =
                                (Field<uint32_t>(levels.Data[i], LevelStreaming_Flags) & LevelStreaming_bShouldBeLoaded) != 0;
                what = eb.FullPath(actor, 6);
                auto it = stays.find(LowerOf(what.substr(0, what.find('.'))));
                keep = it == stays.end() || it->second;
            }
            if (keep) continue;
            actor = nullptr;
            if (s_actorLogs++ < 20) Log("JokerWatchLE2: " + what + " leaves the scene " + eb.FullPath(c.op, 12) + ": its level goes");
        }
    }
}

// v0.21.294 (E156-1, 000156: Joker's chair was empty in CollectArrive_Part2): the scenes find Joker by the tag hench_joker. The host has let go of the
// ship's own decks by then; ours are still loaded, hidden, and BioD_Nor_101Cockpit's Joker carries that tag too.
void HideOtherJokers() {
    EngineBridge& eb = EngineBridge::Get();
    UClass* pawnCls = eb.FindClass("Pawn");
    TArray<UObject*>* objs = eb.GObjects();
    for (int32_t i = 0; pawnCls && objs && i < objs->Count; ++i) {
        UObject* o = objs->Data[i];
        if (!o || !eb.IsA(o, pawnCls) || eb.IsPendingKill(o)) continue;
        FNameRaw& tag = Field<FNameRaw>(o, Actor_Tag);
        if (LowerOf(eb.FNameToString(tag)) != "hench_joker") continue;
        const std::string path = eb.FullPath(o, 6);
        if (path.find(".TheWorld.") == std::string::npos || AttackLevel(LowerOf(path.substr(0, path.find('.'))))) continue;
        s_untagged.push_back({ o, i, tag });
        tag = FNameRaw{};
        Log("JokerWatchLE2: " + path + " also has the tag hench_joker: taken off while we watch");
    }
}
void TagsBack() {
    EngineBridge& eb = EngineBridge::Get();
    int back = 0;
    for (const Untagged& u : s_untagged) if (eb.IsLiveAt(u.pawn, u.index) && !eb.IsPendingKill(u.pawn)) { Field<FNameRaw>(u.pawn, Actor_Tag) = u.tag; ++back; }
    if (!s_untagged.empty()) Log("JokerWatchLE2: the tag hench_joker is back on " + std::to_string(back) + " of " + std::to_string(s_untagged.size()));
    s_untagged.clear();
}

// v0.21.298: has the film sent its sound's Wwise event (the film step's own m_bFiredBinkStartEvent)? Whether it is heard, only a person can tell
void FilmTick(double now) {
    EngineBridge& eb = EngineBridge::Get();
    for (CutOp& c : s_cut) {
        if (c.told || !eb.IsLiveAt(c.op, c.index) || eb.IsPendingKill(c.op) || !eb.IsA(c.op, "BioSeqAct_MovieBink")) continue;
        const bool cue = (Field<uint32_t>(c.op, MovieBink_Flags) & 1u) != 0;
        if (!cue && now - c.atMs < 3000.0) continue;
        c.told = true;
        Log("JokerWatchLE2: the film " + eb.FullPath(c.op, 12) + (cue ? ": its sound's event went out " : ": no sound event yet ") + std::to_string(static_cast<int>(now - c.atMs)) +
            " ms after its start, game mode " + std::to_string(static_cast<int>(eb.CurrentGameMode())));
    }
}

// Who really plays in a scene here, once, a second into it.
void TellActors() {
    EngineBridge& eb = EngineBridge::Get();
    for (CutOp& c : s_cut) {
        if (c.told || !eb.IsLiveAt(c.op, c.index) || eb.IsPendingKill(c.op) || !eb.IsA(c.op, "SeqAct_Interp")) continue;
        if (!(Field<uint32_t>(c.op, Interp_Flags) & Interp_bIsPlaying) || Field<float>(c.op, Interp_Position) < 1.0f) continue;
        c.told = true;
        auto& groups = Field<TArray<UObject*>>(c.op, Interp_GroupInst);
        std::string who;
        for (int g = 0; groups.Data && g < groups.Count && g < 64; ++g) {
            UObject* gi = groups.Data[g];
            UObject* a = gi && eb.IsLiveObject(gi) ? Field<UObject*>(gi, InterpGroupInst_GroupActor) : nullptr;
            if (!a || !eb.IsLiveObject(a) || !eb.IsA(a, "Pawn")) continue;
            const FVector at = eb.Location(static_cast<AActor*>(a));
            char b[120];
            snprintf(b, sizeof b, " (%.0f, %.0f, %.0f) physics %d%s%s", at.X, at.Y, at.Z, static_cast<int>(Field<uint8_t>(a, Actor_Physics)),
                     (Field<uint32_t>(a, Actor_HiddenFlags) & Actor_bHidden) ? ", hidden" : "", (Field<uint32_t>(a, Actor_Flags280) & Actor_bNoTick) ? ", NO TICK" : "");
            who += (who.empty() ? "" : "; ") + std::to_string(g) + "=" + eb.FullPath(a, 6) + b;
        }
        Log("JokerWatchLE2: who plays in " + eb.FullPath(c.op, 12) + ": " + (who.empty() ? "no pawn" : who));
    }
}

// v0.21.296 (E160-1, 000160: SFXDoor_4 opened and shut by itself): a door of type Proximity, AutoEntrance or AutoExit looks for somebody near it every
// tick (ASFXDoor's tick, exe+0xb26750, m_DoorType at +0x3CE); our hidden body doesn't count, so it shut, and ApplyDoors opened it again every 3 s.
// As Manual it only does what the host's door does.
void DoorsTick(double now) {
    if (now - s_doorsMs < 1500.0) return;
    s_doorsMs = now;
    EngineBridge& eb = EngineBridge::Get();
    int fresh = 0;
    for (const auto& d : PortGame::Doors()) {
        uint8_t& type = Field<uint8_t>(d.door, Door_Type);
        if (type == 0 || !InAttackLevel(eb.FullPath(d.door, 6))) continue;
        s_doors.push_back({ d.door, IndexOf(d.door), type });
        type = 0;
        ++fresh;
    }
    if (fresh) Log("JokerWatchLE2: " + std::to_string(fresh) + " doors of the attack open and shut only as the host's do now");
}
void DoorsBack() {
    EngineBridge& eb = EngineBridge::Get();
    int back = 0;
    for (const WatchedDoor& d : s_doors) if (eb.IsLiveAt(d.door, d.index) && !eb.IsPendingKill(d.door)) { Field<uint8_t>(d.door, Door_Type) = d.type; ++back; }
    if (!s_doors.empty()) Log("JokerWatchLE2: " + std::to_string(back) + " of " + std::to_string(s_doors.size()) + " doors of the attack work by themselves again");
    s_doors.clear();
}

// The scenes that still play here end with the watch, before their levels and their actors' go.
void StopScenes() {
    EngineBridge& eb = EngineBridge::Get();
    for (const CutOp& c : s_cut) {
        if (!eb.IsLiveAt(c.op, c.index) || eb.IsPendingKill(c.op) || !eb.IsA(c.op, "SeqAct_Interp") || !(Field<uint32_t>(c.op, Interp_Flags) & Interp_bIsPlaying)) continue;
        Parms::ForceActivateInput in{ 2 };   // Stop
        const bool ok = eb.Call(c.op, "ForceActivateInput", "SequenceOp", &in);
        Log("JokerWatchLE2: " + eb.FullPath(c.op, 12) + " still played here: " + (ok ? "stopped" : "the stop FAILED"));
    }
}

bool LevelsIn() {
    bool in = true;
    EachLevel([&](UObject* ls, const std::string& pkg) {
        int32_t host[3] = {};
        if (in && !MateLevel(pkg) && pkg.rfind("biosnd_", 0) != 0 && StateNet::PeerValue(kSlotHost, "stream." + pkg, StateNet::Field::Custom, host) && (host[0] & 2) &&
            !Field<UObject*>(ls, LevelStreaming_LoadedLevel)) in = false;
    });
    return in;
}

void SetCollide(APawn* p, bool actors, bool block) {
    Parms::SetCollision sc{ actors ? 1u : 0u, block ? 1u : 0u, 0u };
    EngineBridge::Get().Call(p, "SetCollision", "Actor", &sc);
}
void SetHiddenTo(APawn* p, bool hidden) {
    Parms::SetHidden sh{ hidden ? 1u : 0u };
    EngineBridge::Get().Call(p, "SetHidden", "Actor", &sh);
}
// v0.21.300 (E174-1, 000174): the attack's start puts the host's Shepard back into the armour (CR3_Start SFXSeqAct_ToggleAppearance_0), which doesn't run here
void Dress(APawn* who, bool casual) {
    EngineBridge& eb = EngineBridge::Get();
    const double from = EngineBridge::NowMs();
    uint32_t& f = Field<uint32_t>(who, PlayerPawn_FlagsDB0);
    f = casual ? (f | PlayerPawn_bUseCasualAppearance) : (f & ~PlayerPawn_bUseCasualAppearance);
    const bool ok = eb.Call(who, "UpdateAppearance", "SFXPawn_Player", nullptr);
    Log(std::string("JokerWatchLE2: our Shepard copy ") + (casual ? "wears the ship's clothes again" : "wears the armour while we watch, as the host's") + (ok ? "" : ": UpdateAppearance FAILED") + ", " +
        std::to_string(static_cast<int>(EngineBridge::NowMs() - from)) + " ms");
}
void ArmourOn(APawn* who) {
    EngineBridge& eb = EngineBridge::Get();
    if (!who || who == s_dressed || !eb.IsLiveObject(who) || eb.IsPendingKill(who) || !eb.IsA(who, "SFXPawn_Player") ||
        !(Field<uint32_t>(who, PlayerPawn_FlagsDB0) & PlayerPawn_bUseCasualAppearance)) return;
    s_dressedIndex = IndexOf(who);
    if (s_dressedIndex < 0) return;
    s_dressed = who;
    Dress(who, false);
}
void ArmourOff() {
    EngineBridge& eb = EngineBridge::Get();
    if (s_dressed && eb.IsLiveAt(s_dressed, s_dressedIndex) && !eb.IsPendingKill(s_dressed)) Dress(s_dressed, true);
    s_dressed = nullptr; s_dressedIndex = -1;
}
void SetPhysicsTo(APawn* p, uint8_t to) {
    if (Field<uint8_t>(p, Actor_Physics) == to) return;
    Parms::SetPhysics ph{ to, {} };
    EngineBridge::Get().Call(p, "SetPhysics", "Actor", &ph);
}
bool MoveTo(APawn* p, const FVector& at) {
    Parms::SetLocation l{ { at.X, at.Y, at.Z }, 0 };
    Field<FVector>(p, Actor_Velocity) = FVector(0, 0, 0);
    return EngineBridge::Get().Call(p, "SetLocation", "Actor", &l) && l.ReturnValue;
}

void NoteMate() {   // while we play it
    EngineBridge& eb = EngineBridge::Get();
    APawn* p = PortSquad::Get().PossessedPawn();
    if (!p || p == s_mate) return;
    s_mate = p;
    s_mateIndex = IndexOf(p);
    const std::string path = eb.FullPath(p, 6);
    s_matePkg = path.substr(0, path.find('.'));
}
// The squadmate we claim, as it is in this world now (none for some seconds after each lend, and its pawn may be another one then).
APawn* MateNow() {
    const uint8_t id = PortSquad::Get().ClaimOf(NetManager::Get().MySlot());
    APawn* p = id ? PortSquad::Get().FindCompanion(id) : nullptr;
    if (p && p != s_mate) {
        s_mate = p;
        s_mateIndex = IndexOf(p);
        const std::string path = EngineBridge::Get().FullPath(p, 6);
        s_matePkg = path.substr(0, path.find('.'));
    }
    return p;
}
bool MateLives() {
    EngineBridge& eb = EngineBridge::Get();
    return s_mate && eb.IsLiveAt(s_mate, s_mateIndex) && !eb.IsPendingKill(s_mate);
}
void EndHold(const char* why) {
    if (!s_holding) return;
    s_holding = false;
    PortGame::HoldLevelLE2("", why);
}

// v0.21.288 (E122-1, me2-qa RUNT2 000122): the woken Joker stands right before our camera, and the game offered 'Joker / Talk' all the time.
// We only watch: nothing here is ours to use. With both ranges at 0 the game drops the target it has (and its prompt) by itself; then the
// mode goes to inactive, so that it looks for none.
void SelectionOff(double now) {
    EngineBridge& eb = EngineBridge::Get();
    if (!s_sel) {
        UObject* pc = eb.PC();
        UObject* sel = pc && eb.IsA(pc, "BioPlayerController") ? Field<UObject*>(pc, BioPC_PlayerSelection) : nullptr;
        if (!sel || !eb.IsLiveObject(sel)) return;
        s_sel = sel;
        s_selIndex = IndexOf(sel);
        s_selFar = Field<float>(sel, PlayerSelection_FarRange);
        s_selClose = Field<float>(sel, PlayerSelection_CloseRange);
        s_selMode = Field<uint8_t>(sel, PlayerSelection_Mode);
        s_selMs = now;
        s_selOff = false;
    }
    if (!eb.IsLiveAt(s_sel, s_selIndex)) { s_sel = nullptr; return; }
    Field<float>(s_sel, PlayerSelection_FarRange) = 0.0f;
    Field<float>(s_sel, PlayerSelection_CloseRange) = 0.0f;
    UObject*& target = Field<UObject*>(s_sel, PlayerSelection_CurrentTarget);
    if (!s_selOff) {
        if (target && now - s_selMs < 1000.0) return;
        s_selOff = true;
        char b[200];
        snprintf(b, sizeof b, "JokerWatchLE2: nothing to use while we watch: ranges %.0f and %.0f, mode %d off after %d ms%s", s_selFar, s_selClose, static_cast<int>(s_selMode),
                 static_cast<int>(now - s_selMs), target ? ", FINDING: the game still had a target; cleared by us" : "");
        Log(b);
    }
    target = nullptr;
    Field<uint8_t>(s_sel, PlayerSelection_Mode) = 0;   // the power and weapon wheels set it to normal again
}
void SelectionBack() {
    EngineBridge& eb = EngineBridge::Get();
    if (s_sel && eb.IsLiveAt(s_sel, s_selIndex)) {
        Field<float>(s_sel, PlayerSelection_FarRange) = s_selFar;
        Field<float>(s_sel, PlayerSelection_CloseRange) = s_selClose;
        Field<uint8_t>(s_sel, PlayerSelection_Mode) = s_selMode;
        Log("JokerWatchLE2: the game looks for things to use again");
    }
    s_sel = nullptr; s_selIndex = -1; s_selOff = false;
}

void TakeBody() {
    EngineBridge& eb = EngineBridge::Get();
    // E113-1: without collision our pawn leaves the stream triggers it stood in, and with them goes the level of the squadmate we lent
    if (MateLives() && _strnicmp(s_matePkg.c_str(), "BioH_", 5) == 0) {
        s_holding = true;
        s_holdMs = 0;
        PortGame::HoldLevelLE2(s_matePkg, "we watch the host play Joker");
        s_mateHid = !(Field<uint32_t>(s_mate, Actor_HiddenFlags) & Actor_bHidden);
        if (s_mateHid) SetHiddenTo(s_mate, true);   // the host's deck has none of him
    } else Log("JokerWatchLE2: no squadmate's level to hold (" + (s_matePkg.empty() ? std::string("we played none") : s_matePkg) + (MateLives() ? "" : ", its pawn is gone") + ")");
    s_home = eb.Location(s_body);
    s_homeCollide = Field<uint32_t>(s_body, Actor_CollideFlags);
    s_homeHidden = (Field<uint32_t>(s_body, Actor_HiddenFlags) & Actor_bHidden) != 0;
    s_bodyFree = false;
    SetCollide(s_body, false, false);
    Field<uint32_t>(s_body, Actor_CollideFlags) &= ~Actor_bCollideWorld;   // Joker's tunnels are lower than Shepard
    SetHiddenTo(s_body, true);
    SetPhysicsTo(s_body, Physics_None);
    ArmourOn(s_body);   // if it isn't on yet: now, while it is hidden (a new mesh drops the running animation)
}

// v0.21.289 (E132-1, RUNT2 000132: standing, he began a turning step again and again): what the engine made of his body since our last write.
// A line at each change of the state, and one a second while he steps on the spot; 60 a watch.
int s_locoLines = 0, s_locoState = -1, s_focusLines = 0;
double s_locoMs = 0;
void LocoLog(const TransformSample& s, float speedWas) {
    EngineBridge& eb = EngineBridge::Get();
    UObject* loco = nullptr;
    auto& modules = Field<TArray<UObject*>>(s_joker, Actor_Modules);
    int found = 0;
    for (int i = 0; modules.Data && i < modules.Count && i < 32; ++i)
        if (modules.Data[i] && eb.IsA(modules.Data[i], "SFXModule_Locomotion") && ++found == 1) loco = modules.Data[i];
    const int state = loco ? Field<uint8_t>(loco, LocomotionModule_CurrentState) : 99;
    const double now = EngineBridge::NowMs();
    if (s_locoLines >= 60 || (state == s_locoState && !(state != 2 && state != 3 && now - s_locoMs >= 1000.0))) return;
    ++s_locoLines; s_locoState = state; s_locoMs = now;
    const FRotator at = Field<FRotator>(s_joker, Actor_Rotation), want = Field<FRotator>(s_joker, Pawn_DesiredRotation);
    const FRotator mod = loco ? Field<FRotator>(loco, LocomotionModule_DesiredRotation) : FRotator(0, 0, 0);
    char b[380];
    snprintf(b, sizeof b, "JokerWatchLE2: Joker walks: state %d (%d modules; 1 moving, 2 idle, 3 start, 4 stop, 5 turn), yaw his %d, wanted %d, the module's %d, the host's %d; module acceleration %.0f, DesiredSpeed %.2f, the host's speed %.0f; physics %u, %.0f units above the host's",
             state, found, at.Yaw & 0xFFFF, want.Yaw & 0xFFFF, mod.Yaw & 0xFFFF, s.yaw & 0xFFFF, loco ? Field<FVector>(loco, LocomotionModule_Acceleration).Size2D() : 0.0f, speedWas,
             FVector(s.vel[0], s.vel[1], s.vel[2]).Size2D(), Field<uint8_t>(s_joker, Actor_Physics), eb.Location(s_joker).Z - s.pos[2]);
    Log(b);
}

// The placed Joker goes where the host's is, once the host plays him (its state stream_cr3, on from re_possessJoker's stage).
// v0.21.296 (E161-1): what stands between our Joker and the host's, when he stays behind for a second
void BlockedLog(const TransformSample& s) {
    static double s_since = 0, s_told = 0;
    EngineBridge& eb = EngineBridge::Get();
    const double now = EngineBridge::NowMs();
    const FVector to(s.pos[0], s.pos[1], s.pos[2]), at = eb.Location(s_joker);
    if ((to - at).Size() < 40.0f) { s_since = 0; return; }
    if (s_since <= 0) s_since = now;
    if (now - s_since < 1000.0 || now - s_told < 3000.0 || !eb.PC()) return;
    s_told = now;
    Parms::ActorTrace t{};
    t.TraceStart = { at.X, at.Y, at.Z };
    t.TraceEnd = { to.X, to.Y, to.Z };
    t.Extent = { 21.0f, 21.0f, 60.0f };
    t.bTraceActors = 1;
    const bool ran = eb.Call(eb.PC(), "Trace", "Actor", &t);
    UObject* hit = ran ? static_cast<UObject*>(t.ReturnValue) : nullptr;
    char b[260];
    snprintf(b, sizeof b, "JokerWatchLE2: Joker stays behind: he (%.0f, %.0f, %.0f), the host's (%.0f, %.0f, %.0f), physics %d, his collision flags 0x%X; between them: ", at.X, at.Y, at.Z, to.X, to.Y, to.Z,
             static_cast<int>(Field<uint8_t>(s_joker, Actor_Physics)), Field<uint32_t>(s_joker, Actor_CollideFlags));
    std::string what = !ran ? "the trace FAILED" : hit ? eb.FullPath(hit, 6) : "nothing";
    if (hit) {
        char c[90];
        const FVector h = eb.Location(static_cast<AActor*>(hit));
        snprintf(c, sizeof c, ", itself at (%.0f, %.0f, %.0f), collision flags 0x%X", h.X, h.Y, h.Z, Field<uint32_t>(hit, Actor_CollideFlags));
        what += c;
    }
    Log(b + what);
}
bool PlaysIn(const UObject* pawn);
void JokerTick(const TransformSample& s) {
    EngineBridge& eb = EngineBridge::Get();
    // v0.21.308 (E217-1, 000217: he stayed on the lower deck during the console's talk): since .307 such a talk counts as the host's scene, but no matinee
    // of ours moves him in it
    const bool talkOnly = PortTalk::Get().HostTalkActive() && !(s_joker && eb.IsLiveAt(s_joker, s_jokerIndex) && PlaysIn(s_joker));
    if (!PortWorld::Get().HostStreamStateOn("stream_cr3") || (PortSquad::Get().HostInCinematic() && !talkOnly)) return;
    if (!s_joker) {
        for (const Placed& p : s_placed)
            if (eb.IsLiveAt(p.pawn, p.index) && !eb.IsPendingKill(p.pawn) && LowerOf(eb.FullPath(p.pawn, 6)) == "biod_nor_cr3.theworld.persistentlevel.biopawn_4") {
                s_joker = p.pawn; s_jokerIndex = p.index;
            }
        if (!s_joker) return;
        const bool hid = (Field<uint32_t>(s_joker, Actor_HiddenFlags) & Actor_bHidden) != 0;
        // v0.21.287 (me2-qa RUNT2 000118: he was nearly black here): the level places him without a tick, so neither his light nor his
        // animation is updated. The host's gets SetActive right after its SeqAct_Possess (BioSeqAct_ModifyPropertyPawn_4); so does ours.
        const bool slept = (Field<uint32_t>(s_joker, Actor_Flags280) & Actor_bNoTick) != 0;
        Parms::BoolParm on{ 1u };
        const bool called = eb.Call(s_joker, "SetActive", "Actor", &on);
        const bool still = (Field<uint32_t>(s_joker, Actor_Flags280) & Actor_bNoTick) != 0;
        if (still) Field<uint32_t>(s_joker, Actor_Flags280) &= ~Actor_bNoTick;
        eb.SetAIEnabled(s_joker, false);
        if (eb.IsA(s_joker, "BioPawn")) {   // v0.21.288 (000123): his head follows nobody, as the head of a pawn a player plays
            uint32_t& bf = Field<uint32_t>(s_joker, BioPawn_FlagsA94);
            bf = (bf & ~BioPawn_bAutoLookAtPlayer) | BioPawn_bDisableLookAtNotice;
        }
        SetCollide(s_joker, false, false);
        Log(std::string("JokerWatchLE2: Joker's body ") + (slept ? "had no tick" : "ticked") + ": SetActive " + (!called ? "FAILED" : "ran") + (still ? ", tick set by us" : "") + ", AI off");
        if (hid) SetHiddenTo(s_joker, false);
        Log("JokerWatchLE2: the host plays " + eb.FullPath(s_joker, 6) + " (tag " + eb.FNameToString(eb.TagOf(s_joker)) + (hid ? ", was hidden" : "") + "): ours goes where the host's does");
    }
    if (!eb.IsLiveAt(s_joker, s_jokerIndex) || eb.IsPendingKill(s_joker)) { s_joker = nullptr; return; }
    BlockedLog(s);
    OutOfStasis(s_joker);   // v0.21.318 (E275-1)
    {   // where the host's stands far from his last place, 0.5 s later, and every 10 s: how ours stands and is drawn (me2-qa)
        static FVector s_last;
        static double s_dueMs = 0, s_stateMs = 0;
        static int s_stateLogs = 0;
        const double t = EngineBridge::NowMs();
        const FVector to(s.pos[0], s.pos[1], s.pos[2]);
        if ((to - s_last).Size() > 300.0f) s_dueMs = t + 500.0;
        s_last = to;
        if (((s_dueMs > 0 && t >= s_dueMs) || t - s_stateMs >= 10000.0) && s_stateLogs < 120) {
            ++s_stateLogs; s_dueMs = 0; s_stateMs = t;
            Log("JokerWatchLE2: Joker's body: yaw " + std::to_string(eb.Rotation(s_joker).Yaw & 0xFFFF) + ", the host's " + std::to_string(s.yaw & 0xFFFF) + "; " + BodyState(s_joker));
        }
    }
    const uint32_t tickWas = Field<uint32_t>(s_joker, Actor_Flags280);   // v0.21.306 (E209-1)
    if ((tickWas & Actor_bNoTick) || Field<uint8_t>(s_joker, Actor_Physics) == Physics_None) {
        Parms::BoolParm on{ 1u };
        const bool called = eb.Call(s_joker, "SetActive", "Actor", &on);
        const uint32_t tickNow = Field<uint32_t>(s_joker, Actor_Flags280);
        Field<uint32_t>(s_joker, Actor_Flags280) &= ~Actor_bNoTick;
        static int s_wakeLogs = 0;
        if (s_wakeLogs++ < 20) {
            char b[200];
            snprintf(b, sizeof b, "JokerWatchLE2: Joker's body %s: SetActive %s, flags %08x -> %08x%s", (tickWas & Actor_bNoTick) ? "sleeps again (no tick)" : "ticks, but has no physics",
                     called ? "ran" : "FAILED", tickWas, tickNow, (tickNow & Actor_bNoTick) ? ", tick set by us" : "");
            Log(b);
        }
    }
    if (Field<uint8_t>(s_joker, Actor_Physics) == Physics_None) {   // v0.21.297 (E162-1): without physics his mesh doesn't follow him
        SetPhysicsTo(s_joker, Physics_Walking);
        static int s_physLogs = 0;
        if (s_physLogs++ < 10) Log("JokerWatchLE2: Joker's body had no physics while the host plays him: walking, now " + std::to_string(static_cast<int>(Field<uint8_t>(s_joker, Actor_Physics))));
    }
    // v0.21.289 (E132-1: he glided): the walk (SFXModule_Locomotion's update, exe+0xb9e690) leaves Idle only while the pawn's speed is above 1, and
    // for a pawn no player plays that is its ground speed times DesiredSpeed (exe+0xaa5710): 0 in Default__BioPawn until something moves it
    const float speedWas = Field<float>(s_joker, Pawn_DesiredSpeed);
    if (eb.IsA(s_joker, "BioPawn")) {
        LocoLog(s, speedWas);
        if (!(speedWas > 0.0f)) Field<float>(s_joker, Pawn_DesiredSpeed) = 1.0f;
        // v0.21.290 (RUNT2 000136: after a walk he turned on the spot without end, the walk's yaw half a turn off): his AI, off or not, turns him to
        // its focal point every tick, and Controller.Possess (Engine.txt:6602) puts that 512 units ahead of where he stood: once past it, he looks back
        AController* ai = eb.ControllerOf(s_joker);
        if (ai && eb.IsLiveObject(ai) && ai != eb.PC() && eb.IsA(ai, "SFXAI_NativeBase")) {
            FVector& point = Field<FVector>(ai, Controller_FocalPosition);
            AActor*& base = Field<AActor*>(ai, Controller_FocalBase);
            AActor*& focus = Field<AActor*>(ai, Controller_Focus);
            if (point.X != 0.0f || point.Y != 0.0f || point.Z != 0.0f || base || focus) {
                if (s_focusLines < 10) {
                    ++s_focusLines;
                    char b[240];
                    snprintf(b, sizeof b, "JokerWatchLE2: Joker's AI gets no focal point: it had (%.0f, %.0f, %.0f)%s%s, he goes to (%.0f, %.0f, %.0f)", point.X, point.Y, point.Z,
                             base ? ", with a base" : "", focus ? ", and a focus" : "", s.pos[0], s.pos[1], s.pos[2]);
                    Log(b);
                }
                point = FVector(0, 0, 0); base = nullptr; focus = nullptr;
            }
        }
    }
    // v0.21.308 (E209-1, 000215: one pose, mid-step, half his height too high): SetLocation looks for a free spot near the target while a pawn collides
    // with the world or when placed (.199, Shepard's copy in talks): it put him 72 units up at every apply, and he fell from there without end. He goes
    // exactly where the host's stands
    {
        uint32_t& collide = Field<uint32_t>(s_joker, Actor_CollideFlags);
        const uint32_t worldBits = collide & (Actor_bCollideWorld | Actor_bCollideWhenPlacing);
        collide &= ~worldBits;
        eb.ApplyPuppetTransform(s_joker, FVector(s.pos[0], s.pos[1], s.pos[2]), FRotator(s.pitch, s.yaw, s.roll), FVector(s.vel[0], s.vel[1], s.vel[2]));
        collide |= worldBits;
    }
    constexpr uint8_t kFalling = 2;   // EPhysics PHYS_Falling
    if (Field<uint8_t>(s_joker, Actor_Physics) == kFalling && std::fabs(s.vel[2]) < 50.0f) {   // the host's doesn't fall
        SetPhysicsTo(s_joker, Physics_Walking);
        static int s_fallLogs = 0;
        if (++s_fallLogs <= 20 || s_fallLogs % 500 == 0) {
            const FVector at = eb.Location(s_joker);
            char b[200];
            snprintf(b, sizeof b, "JokerWatchLE2: Joker's body fell while the host's stands or walks (%d times): walking again, physics now %u, at height %.0f, the host's %.0f",
                     s_fallLogs, Field<uint8_t>(s_joker, Actor_Physics), at.Z, s.pos[2]);
            Log(b);
        }
    }
    // v0.21.299 (E167-2, 000167: 20 s at his old spot after the host's goto, every SetLocation refused): the host's Joker stands there, so ours can
    const FVector there(s.pos[0], s.pos[1], s.pos[2]), left = eb.Location(s_joker);
    // v0.21.302 (E187-1, 000187: 43 units behind for 50 s): while the host's stands still, a small gap counts too, along the floor only
    const bool stands = std::fabs(s.vel[0]) < 1.0f && std::fabs(s.vel[1]) < 1.0f;
    const bool nearby = stands && std::hypot(there.X - left.X, there.Y - left.Y) > 10.0f;
    if ((nearby || (there - left).Size() > 50.0f) && !PlaysIn(s_joker)) {
        const uint32_t was = Field<uint32_t>(s_joker, Actor_CollideFlags);
        SetCollide(s_joker, false, false);
        Field<uint32_t>(s_joker, Actor_CollideFlags) &= ~Actor_bCollideWorld;
        const bool ok = MoveTo(s_joker, there);
        Field<uint32_t>(s_joker, Actor_CollideFlags) |= was & Actor_bCollideWorld;
        SetCollide(s_joker, (was & Actor_bCollideActors) != 0, (was & Actor_bBlockActors) != 0);
        static int s_jumpLogs = 0;
        if (s_jumpLogs++ < 20) {
            const FVector at = eb.Location(s_joker);
            char b[220];
            snprintf(b, sizeof b, "JokerWatchLE2: Joker was left at (%.0f, %.0f, %.0f), the host's at (%.0f, %.0f, %.0f): moved without the check: %s, now (%.0f, %.0f, %.0f)",
                     left.X, left.Y, left.Z, there.X, there.Y, there.Z, ok ? "OK" : "REFUSED", at.X, at.Y, at.Z);
            Log(b);
        }
    }
}

// v0.21.294 (E156-3, 000157's turn1: our camera stood ahead of Joker, the host's behind him): how far the camera is from him, and what is behind him
void CameraTick(double now) {
    static double s_next = 0, s_last = -1000;
    static int s_lines = 0;
    static float s_dist = -1000.0f;
    if (s_watchMs != s_last) { s_last = s_watchMs; s_lines = 0; s_dist = -1000.0f; }
    if (now < s_next || s_lines >= 40) return;
    s_next = now + 500.0;
    EngineBridge& eb = EngineBridge::Get();
    FVector cam; FRotator rot; float fov = 0;
    if (!s_joker || PortSquad::Get().HostInCinematic() || !eb.IsLiveAt(s_joker, s_jokerIndex) || eb.IsPendingKill(s_joker) || !eb.PC() || !eb.GetCameraPOV(cam, rot, fov)) return;
    const FVector at = eb.Location(s_joker);
    const float yaw = static_cast<float>(rot.Yaw & 0xFFFF) * 6.2831853f / 65536.0f, fx = std::cos(yaw), fy = std::sin(yaw);
    const float behind = (at.X - cam.X) * fx + (at.Y - cam.Y) * fy;   // below 0: the camera is ahead of him
    if (std::fabs(behind - s_dist) < 40.0f) return;
    s_dist = behind;
    ++s_lines;
    Parms::ActorTrace t{};
    t.TraceStart = { at.X, at.Y, at.Z + 50.0f };
    t.TraceEnd = { at.X - fx * 300.0f, at.Y - fy * 300.0f, at.Z + 50.0f };
    t.Extent = { 10.0f, 10.0f, 10.0f };
    t.bTraceActors = 1;
    const bool ran = eb.Call(eb.PC(), "Trace", "Actor", &t);
    UObject* hit = ran ? static_cast<UObject*>(t.ReturnValue) : nullptr;
    char b[300];
    snprintf(b, sizeof b, "JokerWatchLE2: our camera is %.0f behind Joker (camera (%.0f, %.0f, %.0f), he (%.0f, %.0f, %.0f), yaw %d); behind him within 300: ", behind, cam.X, cam.Y, cam.Z, at.X, at.Y, at.Z, rot.Yaw & 0xFFFF);
    std::string what = !ran ? "the trace FAILED" : hit ? eb.FullPath(hit, 6) : "nothing";
    if (hit) {
        const float dx = t.HitLocation.X - at.X, dy = t.HitLocation.Y - at.Y;
        what += " at " + std::to_string(static_cast<int>(std::sqrt(dx * dx + dy * dy))) + ((Field<uint32_t>(hit, Actor_HiddenFlags) & Actor_bHidden) ? ", hidden" : "");
    }
    Log(b + what);
}
// v0.21.299: a scene that runs here has this pawn among its actors
bool PlaysIn(const UObject* pawn) {
    EngineBridge& eb = EngineBridge::Get();
    for (const CutOp& c : s_cut) {
        if (!eb.IsLiveAt(c.op, c.index) || eb.IsPendingKill(c.op) || !eb.IsA(c.op, "SeqAct_Interp") || !(Field<uint32_t>(c.op, Interp_Flags) & Interp_bIsPlaying)) continue;
        auto& groups = Field<TArray<UObject*>>(c.op, Interp_GroupInst);
        for (int g = 0; groups.Data && g < groups.Count && g < 64; ++g) {
            UObject* gi = groups.Data[g];
            if (gi && eb.IsLiveObject(gi) && Field<UObject*>(gi, InterpGroupInst_GroupActor) == pawn) return true;
        }
    }
    return false;
}
void BodyTick(double now) {
    EngineBridge& eb = EngineBridge::Get();
    TransformSample s;
    if (!PortSquad::Get().RemoteSample(0, now, s)) return;
    const bool nowhere = PortGame::HostFailedLE2() ||   // v0.21.304 (E200-2): we stay until the host's next world
                         FVector(s.pos[0], s.pos[1], s.pos[2]).Size() < 1.0f;   // a scene of the host's holds its pawn at (0, 0, 0): we stay
    // v0.21.299 (E167-1, 000167: no Shepard in CollectArrive_1_1): the scene plays the host's Shepard on our pawn, which we hid and held still
    const bool plays = PlaysIn(s_body);
    if (plays != s_bodyPlays) {
        s_bodyPlays = plays;
        if (plays) {
            SetHiddenTo(s_body, false);
            if (Field<uint8_t>(s_body, Actor_Physics) == Physics_None) SetPhysicsTo(s_body, Physics_Interpolating);
        }
        Log("JokerWatchLE2: " + eb.NameWithNumber(s_body) + (plays ? " plays in the scene: shown" : " is out of the scene: hidden again") + ", physics " + std::to_string(static_cast<int>(Field<uint8_t>(s_body, Actor_Physics))));
    }
    if (!plays) {
        SetPhysicsTo(s_body, Physics_None);
        if (!(Field<uint32_t>(s_body, Actor_HiddenFlags) & Actor_bHidden)) SetHiddenTo(s_body, true);
    }
    const FVector to(s.pos[0], s.pos[1], s.pos[2]);
    if (!nowhere && !plays && (to - eb.Location(s_body)).Size() > 1.0f) { ++s_moves; if (!MoveTo(s_body, to)) ++s_refused; }
    if (!nowhere) {
        JokerTick(s);
        if (UObject* pc = eb.PC(); pc && !PortSquad::Get().HostInCinematic()) {   // our view turns as the host's
            FRotator& view = Field<FRotator>(pc, Actor_Rotation);
            view.Pitch = s.aimPitch;
            view.Yaw = s.aimYaw;
        }
    }
    if (now - s_moveLogMs > 10000.0) {
        s_moveLogMs = now;
        const FVector is = eb.Location(s_body);
        const FVector j = s_joker && eb.IsLiveAt(s_joker, s_jokerIndex) ? eb.Location(s_joker) : FVector(0, 0, 0);
        FVector cam; FRotator cr; float fov = 0;
        const bool have = eb.GetCameraPOV(cam, cr, fov);
        char b[420];
        snprintf(b, sizeof b, "JokerWatchLE2: the host is at (%.0f, %.0f, %.0f), we at (%.0f, %.0f, %.0f), Joker's body at (%.0f, %.0f, %.0f); the host's view yaw %d, our camera's %d; "
                 "host scene %d; moved %d times, %d refused; game mode %d; our squadmate %s; events that ran here: %d",
                 to.X, to.Y, to.Z, is.X, is.Y, is.Z, j.X, j.Y, j.Z, s.aimYaw & 0xFFFF, have ? cr.Yaw & 0xFFFF : -1, PortSquad::Get().HostInCinematic() ? 1 : 0, s_moves, s_refused,
                 static_cast<int>(eb.CurrentGameMode()), MateLives() ? "is here" : "is GONE", s_ranLogs);
        Log(b);
    }
}

void OutputsBack() {
    EngineBridge& eb = EngineBridge::Get();
    int back = 0;
    for (const CutOp& c : s_cut) {
        if (!eb.IsLiveAt(c.op, c.index) || eb.IsPendingKill(c.op)) continue;
        // v0.21.309 (me1-code): the debriefing's talk may still be to run or running: its outputs stay off until its level goes
        if (eb.FullPath(c.op, 12).rfind("BioD_Nor_122DebriefCR3.", 0) == 0) continue;
        auto& outs = Field<TArray<uint8_t>>(c.op, SeqOp_OutputLinks);
        for (int i = 0; outs.Data && i < outs.Count && i < 32; ++i)
            if (c.mask & (1u << i)) Field<uint32_t>(outs.Data + static_cast<size_t>(i) * SeqOutputLink_Stride, SeqOutputLink_Flags) &= ~SeqOutputLink_bDisabled;
        ++back;
    }
    if (!s_cut.empty()) Log("JokerWatchLE2: " + std::to_string(s_cut.size()) + " of the host's scenes and switches ran here; the outputs of " + std::to_string(back) + " are on again");
    s_cut.clear();
}

void Forget() {
    s_phase = Phase::Idle;
    s_levels.clear(); s_events.clear(); s_placed.clear(); s_before.clear(); s_woken.clear();
    s_body = nullptr; s_bodyIndex = -1; s_bodyFree = true;
    s_dressed = nullptr; s_dressedIndex = -1; s_dressTried = false;
    s_cut.clear();   // a new world: its ops are gone (ReturnTick puts them back)
    s_untagged.clear();
    s_doors.clear();
    s_joker = nullptr; s_jokerIndex = -1;
    s_locoLines = 0; s_locoState = -1; s_focusLines = 0;
    s_waitWhy.clear();
    s_mateWaitMs = 0;
    SelectionBack();   // a new world: only if that object still lives
}

void Leave(const std::string& why) {
    EngineBridge& eb = EngineBridge::Get();
    s_phase = Phase::Returning;
    s_sinceMs = EngineBridge::NowMs();
    SelectionBack();
    StopScenes();   // v0.21.293
    TagsBack();
    DoorsBack();
    int shown = 0, gone = 0;
    EachLevel([&](UObject* ls, const std::string& pkg) {
        auto it = s_levels.find(pkg);
        if (it == s_levels.end()) {   // v0.21.310: a room our own triggers changed together with the host's
            const auto b = s_before.find(pkg);
            const uint32_t f = Field<uint32_t>(ls, LevelStreaming_Flags);
            if (b == s_before.end() || pkg.rfind("bioa_nor", 0) != 0 ||
                b->second == std::make_pair((f & LevelStreaming_bShouldBeLoaded) != 0, (f & LevelStreaming_bShouldBeVisible) != 0)) return;
            if (Ask(ls, b->second.first, b->second.second)) ++(b->second.second ? shown : gone);
            else Log("JokerWatchLE2: " + pkg + ": the call to put it back FAILED");
            return;
        }
        const bool ok = Ask(ls, it->second.wasLoad, it->second.wasShow);
        if (ok) ++(it->second.wasShow ? shown : gone);
        else Log("JokerWatchLE2: " + pkg + ": the call to put it back FAILED");
    });
    std::string body = s_body ? "our pawn is gone" : "our pawn wasn't taken yet";
    if (s_mateHid && MateLives()) SetHiddenTo(s_mate, false);
    s_mateHid = false;
    s_holdMs = s_sinceMs;
    ArmourOff();
    if (BodyLives()) {
        // back where it stood, held until it has a floor; collision last: its touches pick our own levels again
        const bool ok = MoveTo(s_body, s_home);
        Field<uint32_t>(s_body, Actor_CollideFlags) |= s_homeCollide & Actor_bCollideWorld;
        SetCollide(s_body, (s_homeCollide & Actor_bCollideActors) != 0, (s_homeCollide & Actor_bBlockActors) != 0);
        SetHiddenTo(s_body, s_homeHidden);
        body = eb.NameWithNumber(s_body) + (ok ? " is back at its spot" : " could NOT be moved back to its spot");
    } else s_bodyFree = true;
    Log("JokerWatchLE2: watching ends (" + why + "): " + std::to_string(shown) + " of our levels shown again, " + std::to_string(gone) + " put away; " + body +
        "; our squadmate " + (MateLives() ? "is here" : s_mate ? "is GONE" : "wasn't played") + "; events that ran here: " + std::to_string(s_ranLogs) + ", switched on again: " + std::to_string(s_reEnabled));
}

bool FloorBelow(APawn* p) {
    EngineBridge& eb = EngineBridge::Get();
    const FVector at = eb.Location(p);
    Parms::ActorTrace t{};
    t.TraceStart = { at.X, at.Y, at.Z + 40.0f };
    t.TraceEnd = { at.X, at.Y, at.Z - 400.0f };
    return eb.PC() && eb.Call(eb.PC(), "Trace", "Actor", &t) && t.ReturnValue;
}

void ReturnTick(double now) {
    EngineBridge& eb = EngineBridge::Get();
    const bool late = now - s_sinceMs > kReturnMs;
    if (!s_bodyFree) {
        const bool floor = BodyLives() && FloorBelow(s_body);
        if (!BodyLives()) s_bodyFree = true;
        else if (floor || late || eb.PlayerPawn() != s_body) {
            SetPhysicsTo(s_body, Physics_Walking);
            s_bodyFree = true;
            Log("JokerWatchLE2: " + eb.NameWithNumber(s_body) + " stands on its own again after " + std::to_string(static_cast<int>(now - s_sinceMs)) + " ms" +
                (floor ? "" : late ? ", with NO floor found under it" : ": we play another pawn"));
        } else Field<FVector>(s_body, Actor_Velocity) = FVector(0, 0, 0);
    }
    // v0.21.287 (000118): once we play our squadmate again, our game picks the levels by where he stands, not as Shepard's copy had them
    const bool mateNow = PortSquad::Get().PossessedPawn() != nullptr;
    std::string notBack;
    EachLevel([&](UObject* ls, const std::string& pkg) {
        auto it = s_levels.find(pkg);
        if (it == s_levels.end()) return;
        const bool vis = (Field<uint32_t>(ls, LevelStreaming_Flags) & LevelStreaming_bIsVisible) != 0;
        if (vis != it->second.wasShow) notBack += " " + pkg + (vis ? "(still shown)" : "(not shown)");
    });
    if ((!notBack.empty() || !s_bodyFree) && !late && !mateNow) return;
    if (!s_bodyFree && BodyLives()) SetPhysicsTo(s_body, Physics_Walking);
    OutputsBack();   // v0.21.291
    // a level our game had loaded, hidden, before: its events are the game's again
    int on = 0;
    for (const Event& e : s_events) if (e.wasOn && eb.IsLiveAt(e.evt, e.index)) { Field<uint32_t>(e.evt, SeqEvent_Flags) |= SeqEvent_bEnabled; ++on; }
    Log("JokerWatchLE2: our own Normandy is back after " + std::to_string(static_cast<int>(now - s_sinceMs)) + " ms; " + std::to_string(on) + " events on again" +
        (notBack.empty() ? std::string("; every level as before") : mateNow ? "; we play our squadmate again, the levels are our game's now; other than before:" + notBack : "; FINDING: not as before:" + notBack));
    Forget();
}

// Empty: we can watch now.
std::string CantStart(double now) {
    EngineBridge& eb = EngineBridge::Get();
    PortSquad& sq = PortSquad::Get();
    const int mode = static_cast<int>(eb.CurrentGameMode());
    if (PortGame::IsCinematicMode(mode) || PortGame::IsConversationMode(mode)) s_busyMs = now;
    if (!eb.InGame() || !eb.WorldSettled() || !PortWorld::Get().SameMapAsHost()) return "our world isn't ready";
    if (sq.PossessedPawn()) return "we still play our squadmate";
    APawn* p = eb.PlayerPawn();
    if (!p || !eb.IsLiveObject(p) || eb.IsPendingKill(p) || p != sq.LocalShepard() || !eb.IsA(p, "SFXPawn_Player")) return "our pawn isn't Shepard's copy";
    if (now - s_busyMs < kCalmMs) return "a scene or talk of our own";
    if (Field<uint8_t>(p, Actor_Physics) == Physics_Interpolating) return "a scene of ours moves our pawn";
    TransformSample s;
    if (!sq.RemoteSample(0, now, s)) return "no position from the host";
    return "";
}
} // namespace

bool Active() { return s_phase != Phase::Idle; }
bool Watching() { return s_phase == Phase::Watching; }
// v0.21.309 (E226-1, 000226: on its way to the place of the host's JokerLadder2 our pawn entered the CIC's triggers _7 and _4; our game let go of
// the shaft's rooms, BioA_Nor_200 to 230, and they were back 6.7 s later: Joker in front of stars). While the host is in a scene, and 1 s after it,
// the levels go by the host's alone (LevelsTick)
bool NoStreaming() {
    if (s_phase != Phase::Watching) return false;
    const double now = EngineBridge::NowMs();
    NoteHostScene(now);
    return now - s_sceneMs < 1000.0;
}
bool HoldsMate() { return s_holding; }

// E145-1 (000145): a ToggleHidden run in a loaded, hidden level crashed the client: its actors' WorldInfo (+0x1B0) is null there and
// SetForcedInitialReplicatedProperty (exe+0x3FA830) reads its NetMode.
bool LevelInWorld(const std::string& objectPath) {
    const std::string want = LowerOf(objectPath.substr(0, objectPath.find('.')));
    bool in = false;
    EachLevel([&](UObject* ls, const std::string& pkg) {
        if (pkg == want) in = Field<UObject*>(ls, LevelStreaming_LoadedLevel) && (Field<uint32_t>(ls, LevelStreaming_Flags) & LevelStreaming_bIsVisible);
    });
    return in;
}

bool MatesShown() {
    if (EngineBridge::NowMs() - s_watchMs > 3000.0) return true;
    bool in = true;
    EachLevel([&](UObject* ls, const std::string& pkg) {
        int32_t host[3] = {};
        if (in && MateLevel(pkg) && StateNet::PeerValue(kSlotHost, "stream." + pkg, StateNet::Field::Custom, host) && (host[0] & 2) &&
            !(Field<uint32_t>(ls, LevelStreaming_Flags) & LevelStreaming_bIsVisible)) in = false;
    });
    return in;
}

bool InAttackLevel(const std::string& objectPath) { return AttackLevel(LowerOf(objectPath.substr(0, objectPath.find('.')))); }

// The host's scenes are played here as pictures only: what follows one in the level (Joker's switch, the failure, a save, the next scene) is
// the host's. The links are switched off, not cut: they hold the only references to the ops behind them.
bool ActorsBusy(void* interp, double waitedMs) {
    EngineBridge& eb = EngineBridge::Get();
    UObject* op = static_cast<UObject*>(interp);
    UClass* objVar = eb.FindClass("SeqVar_Object");
    auto& links = Field<TArray<uint8_t>>(op, SeqOp_VariableLinks);
    std::vector<UObject*> mine;
    for (int l = 0; objVar && links.Data && l < links.Count && l < 32; ++l) {
        auto& vars = Field<TArray<UObject*>>(links.Data + static_cast<size_t>(l) * SeqVarLink_Stride, SeqVarLink_LinkedVariables);
        for (int v = 0; vars.Data && v < vars.Count && v < 8; ++v) {
            UObject* var = vars.Data[v];
            UObject* a = var && eb.IsA(var, objVar) ? Field<UObject*>(var, SeqVarObject_ObjValue) : nullptr;
            if (a && eb.IsLiveObject(a) && eb.IsA(a, "Pawn")) mine.push_back(a);
        }
    }
    for (const CutOp& c : s_cut) {
        if (c.op == op || !eb.IsLiveAt(c.op, c.index) || eb.IsPendingKill(c.op) || !eb.IsA(c.op, "SeqAct_Interp")) continue;
        const bool playing = (Field<uint32_t>(c.op, Interp_Flags) & Interp_bIsPlaying) != 0;
        if (!playing && !(Field<uint32_t>(c.op, SeqOp_Flags) & SeqOp_bActive)) continue;
        auto& groups = Field<TArray<UObject*>>(c.op, Interp_GroupInst);
        for (int g = 0; groups.Data && g < groups.Count && g < 64; ++g) {
            UObject* gi = groups.Data[g];
            UObject* a = gi && eb.IsLiveObject(gi) ? Field<UObject*>(gi, InterpGroupInst_GroupActor) : nullptr;
            if (!a || std::find(mine.begin(), mine.end(), a) == mine.end()) continue;
            static UObject* s_told = nullptr;
            static double s_toldMs = 0;
            const double now = EngineBridge::NowMs();
            const bool tell = s_told != op || now - s_toldMs > 5000.0;
            if (tell) { s_told = op; s_toldMs = now; Log("JokerWatchLE2: " + eb.FullPath(op, 12) + " waits: " + eb.FullPath(c.op, 12) + " still has " + eb.FullPath(a, 6)); }
            if (waitedMs > 1500.0) { Log("JokerWatchLE2: " + eb.FullPath(op, 12) + " starts all the same, 1.5 s on"); return false; }
            if (waitedMs > 500.0 && playing) {
                Parms::ForceActivateInput in{ 2 };   // Stop
                const bool ok = eb.Call(c.op, "ForceActivateInput", "SequenceOp", &in);
                Log("JokerWatchLE2: " + eb.FullPath(c.op, 12) + (ok ? " is stopped for it" : ": the stop FAILED"));
            }
            return true;
        }
    }
    return false;
}
void OutputsOff(void* sequenceOp) {
    EngineBridge& eb = EngineBridge::Get();
    UObject* op = static_cast<UObject*>(sequenceOp);
    if (const double now = EngineBridge::NowMs(); eb.FullPath(op, 12).find(".ANIMCUTSCENE_Crit03_CollectArrive_1_3.") != std::string::npos && now - s_roomMs > 30000.0) {
        s_roomMs = now; s_levelMs = 0;   // the levels are looked at right away
        Log("JokerWatchLE2: CollectArrive_1_3 begins: its room (BioA_Nor_350, 305, 110) is shown now, without waiting for the host's word of it");
    }
    auto& outs = Field<TArray<uint8_t>>(op, SeqOp_OutputLinks);
    uint32_t mask = 0;
    for (int i = 0; outs.Data && i < outs.Count && i < 32; ++i) {
        uint32_t& f = Field<uint32_t>(outs.Data + static_cast<size_t>(i) * SeqOutputLink_Stride, SeqOutputLink_Flags);
        if (f & SeqOutputLink_bDisabled) continue;
        f |= SeqOutputLink_bDisabled;
        mask |= 1u << i;
    }
    if (outs.Count > 32) Log("JokerWatchLE2: " + eb.FullPath(op, 12) + " has " + std::to_string(outs.Count) + " outputs; only 32 are off");
    if (mask) s_cut.push_back({ op, IndexOf(op), mask, false, EngineBridge::NowMs() });
}

bool Holds(const std::string& objectPath) {
    if (s_phase == Phase::Idle) return false;
    auto it = s_levels.find(LowerOf(objectPath.substr(0, objectPath.find('.'))));
    return it != s_levels.end() && it->second.brought;
}

void Tick() {
    if (!s_on && s_phase == Phase::Idle && !s_holding) return;
    EngineBridge& eb = EngineBridge::Get();
    const double now = EngineBridge::NowMs();
    if (s_mate && s_mateEpoch != eb.WorldEpoch()) { EndHold("a new world"); s_mate = nullptr; s_mateIndex = -1; s_matePkg.clear(); s_mateHid = false; }
    s_mateEpoch = eb.WorldEpoch();
    NoteMate();
    if (s_holding && PortSquad::Get().PossessedPawn()) EndHold("we play our squadmate again");
    else if (s_holding && s_holdMs > 0 && now - s_holdMs > kHoldMs) EndHold("5 minutes after the host's section");
    if (s_phase != Phase::Idle && s_epoch != eb.WorldEpoch()) {
        Log("JokerWatchLE2: a new world here: watching is over, nothing to put back");
        Forget();
    }
    NetManager& net = NetManager::Get();
    const bool hostJoker = net.IsClient() && net.IsHandshaken() && PortSquad::Get().HostPlaysJoker();
    if (s_phase == Phase::Returning) { ActorsTick(now); ReturnTick(now); return; }
    if (s_phase == Phase::Watching) {
        APawn* p = eb.PlayerPawn();
        std::string why;
        if (!s_on) why = "switched off";
        else if (!hostJoker) why = "the host's Joker section is over";
        else if (!BodyLives()) why = "FINDING: our pawn is gone";
        else if (PortSquad::Get().PossessedPawn()) why = "we play our squadmate again";
        else if (p != s_body) why = "FINDING: our player is " + (p ? eb.FullPath(p, 6) : std::string("no pawn")) + " now";
        if (!why.empty()) { Leave(why); return; }
        LevelsTick(now);
        CheckTick(now);
        FtlTick(now);
        ActorsTick(now);
        TellActors();
        FilmTick(now);
        BodyTick(now);
        CameraTick(now);
        DoorsTick(now);
        SelectionOff(now);
        return;
    }
    if (s_phase == Phase::Loading && (!hostJoker || !s_on)) { Leave(!s_on ? "switched off" : "the host's Joker section is over"); return; }
    if (!hostJoker || !s_on) { s_waitWhy.clear(); return; }
    if (s_phase == Phase::Idle) {   // the attack's levels load while we still play or watch a scene
        if (!eb.InGame() || !eb.WorldSettled() || !PortWorld::Get().SameMapAsHost()) return;
        Forget();
        s_phase = Phase::Loading;
        s_epoch = eb.WorldEpoch();
        s_sinceMs = now; s_levelMs = s_checkMs = s_moveLogMs = 0;
        s_ranLogs = s_reEnabled = s_moves = s_refused = 0;
        EachLevel([](UObject* ls, const std::string& pkg) {   // v0.21.310
            const uint32_t f = Field<uint32_t>(ls, LevelStreaming_Flags);
            s_before[pkg] = std::make_pair((f & LevelStreaming_bShouldBeLoaded) != 0, (f & LevelStreaming_bShouldBeVisible) != 0);
        });
        Log("JokerWatchLE2: the host plays Joker: the attack's levels load here, hidden");
    }
    LevelsTick(now);
    if (!s_dressTried && now - s_sinceMs > 300.0) { s_dressTried = true; ArmourOn(PortSquad::Get().LocalShepard()); }   // v0.21.301 (E183-1)
    CheckTick(now);
    std::string why = CantStart(now);
    // v0.21.322 (E287-1, 000287: the first scene an empty hangar): LevelsIn asks for what the host shows, and as the attack begins that is nothing of it yet.
    // A client that saw the launch talk is free at once, so the first scene's level and its sounds are waited for too
    if (why.empty() && now - s_sinceMs < kLoadWaitMs && (!LevelsIn() || StartLevelDue())) why = "the attack's levels aren't in yet";
    if (why.empty() && PortSquad::Get().ClaimOf(net.MySlot())) {   // v0.21.287
        APawn* mate = MateNow();
        if (s_mateWaitMs <= 0) s_mateWaitMs = now;
        const std::string waited = std::to_string(static_cast<int>(now - s_mateWaitMs)) + " ms";
        if (!mate && now - s_mateWaitMs < kMateWaitMs) why = "our squadmate isn't back after the lend yet";
        else Log("JokerWatchLE2: before we go there: our squadmate " + (mate ? eb.NameWithNumber(mate) + " is here, in " + s_matePkg : std::string("is NOT here, and we go without it")) + ", waited " + waited);
    } else s_mateWaitMs = 0;
    if (!why.empty()) {
        if (why != s_waitWhy) { s_waitWhy = why; Log("JokerWatchLE2: the host plays Joker; we can't watch yet: " + why); }
        return;
    }
    s_body = eb.PlayerPawn();
    s_bodyPlays = false;
    s_bodyIndex = IndexOf(s_body);
    if (s_bodyIndex < 0) { s_body = nullptr; return; }
    s_waitWhy.clear();
    s_phase = Phase::Watching;
    s_ftlTries = 10; s_ftlMs = 0;   // v0.21.291
    s_watchMs = now; s_actorLogs = 0;
    HideOtherJokers();
    TakeBody();
    char b[200];
    snprintf(b, sizeof b, "JokerWatchLE2: watching the host play Joker, %.1f s after it began: %s hidden, without collision, from (%.0f, %.0f, %.0f) to the host",
             (now - s_sinceMs) / 1000.0, eb.NameWithNumber(s_body).c_str(), s_home.X, s_home.Y, s_home.Z);
    Log(b);
}

void Probe(const std::string& arg) {
    if (arg.rfind("on", 0) == 0) s_on = true;
    else if (arg.rfind("off", 0) == 0) s_on = false;
    static const char* kPhase[] = { "not watching", "loading the levels", "watching", "on the way back" };
    Log(std::string("JokerWatchLE2: ") + (s_on ? "on" : "off") + ", " + kPhase[static_cast<int>(s_phase)] + "; host plays Joker: " +
        (PortSquad::Get().HostPlaysJoker() ? "yes" : "no") + "; levels changed " + std::to_string(s_levels.size()) + ", events off " + std::to_string(s_events.size()) +
        ", placed pawns " + std::to_string(s_placed.size()) + ", events that ran here " + std::to_string(s_ranLogs) + ", switched on again " + std::to_string(s_reEnabled) +
        (s_waitWhy.empty() ? "" : "; waiting: " + s_waitWhy));
}

// v0.21.299 (E166-1: the room behind the glass is orange on the host, often blue here): what the five effects of CR3_100 do, on both screens
static double s_fxMs = 0;
void EffectsAt(double when) { s_fxMs = when; }
void EffectsTick(double now) {
    if (s_fxMs <= 0 || now < s_fxMs) return;
    s_fxMs = 0;
    EngineBridge& eb = EngineBridge::Get();
    for (int i : { 0, 2, 3, 4, 5 }) {
        const std::string name = "BioD_Nor_CR3_100.TheWorld.PersistentLevel.Emitter_" + std::to_string(i);
        UObject* e = eb.FindObjectByPath(name, "Emitter");
        if (!e || eb.IsPendingKill(e)) { Log("JokerWatchLE2: effect Emitter_" + std::to_string(i) + ": not here"); continue; }
        UObject* pc = Field<UObject*>(e, Emitter_Component);
        if (!pc || !eb.IsLiveObject(pc)) { Log("JokerWatchLE2: effect Emitter_" + std::to_string(i) + ": no component"); continue; }
        UObject* t = Field<UObject*>(pc, Particle_Template);
        const FVector at = eb.Location(static_cast<AActor*>(e));
        char b[160];
        snprintf(b, sizeof b, " at (%.0f, %.0f, %.0f), hidden %d, component flags 0x%X", at.X, at.Y, at.Z, (Field<uint32_t>(e, Actor_HiddenFlags) & Actor_bHidden) ? 1 : 0, Field<uint32_t>(pc, Particle_Flags));
        Log("JokerWatchLE2: effect Emitter_" + std::to_string(i) + " (" + (t && eb.IsLiveObject(t) ? eb.Name(t) : std::string("none")) + ")" + b);
    }
}
// v0.21.302 (step 4): PortCombat keeps enemies level in missions only, and the Normandy is none
bool FightHere() {
    NetManager& net = NetManager::Get();
    return net.IsHost() ? PortSquad::Get().HostPlaysJoker() : net.IsClient() && s_phase == Phase::Watching;
}
std::string FaceThere(void* pawn, int32_t yaw) {
    EngineBridge& eb = EngineBridge::Get();
    APawn* p = static_cast<APawn*>(pawn);
    FRotator& want = Field<FRotator>(p, Pawn_DesiredRotation);
    std::string was = "physics " + std::to_string(static_cast<int>(Field<uint8_t>(p, Actor_Physics))) + ", wanted yaw " + std::to_string(want.Yaw & 0xFFFF);
    want = FRotator(0, yaw, 0);
    auto& modules = Field<TArray<UObject*>>(p, Actor_Modules);
    for (int i = 0; modules.Data && i < modules.Count && i < 32; ++i) {
        UObject* m = modules.Data[i];
        if (!m || !eb.IsA(m, "SFXModule_Locomotion")) continue;
        FRotator& mod = Field<FRotator>(m, LocomotionModule_DesiredRotation);
        was += ", the module's " + std::to_string(mod.Yaw & 0xFFFF);
        mod = FRotator(0, yaw, 0);
    }
    // v0.21.317 (000270: both back within 0.5 s): as Joker's in .290, his AI, off or not, turns him to its focal point every tick, and Controller.Possess
    // (our hand-back) puts that 512 units ahead of where he stood then
    AController* ai = eb.ControllerOf(p);
    if (ai && eb.IsLiveObject(ai) && ai != eb.PC() && eb.IsA(ai, "SFXAI_NativeBase")) {
        FVector& point = Field<FVector>(ai, Controller_FocalPosition);
        AActor*& base = Field<AActor*>(ai, Controller_FocalBase);
        AActor*& focus = Field<AActor*>(ai, Controller_Focus);
        if (point.X != 0.0f || point.Y != 0.0f || point.Z != 0.0f || base || focus) {
            const FVector at = eb.Location(p);
            char b[200];
            snprintf(b, sizeof b, ", his AI's focal point (%.0f, %.0f, %.0f)%s%s with him at (%.0f, %.0f, %.0f): taken away", point.X, point.Y, point.Z, base ? ", a base" : "", focus ? ", a focus" : "", at.X, at.Y, at.Z);
            was += b;
            point = FVector(0, 0, 0); base = nullptr; focus = nullptr;
        }
    }
    return was;
}
void PutThere(void* pawn, float x, float y, float z) {
    EngineBridge& eb = EngineBridge::Get();
    APawn* p = static_cast<APawn*>(pawn);
    const FVector there(x, y, z), left = eb.Location(p);
    if ((there - left).Size() <= 50.0f) return;
    const uint32_t was = Field<uint32_t>(p, Actor_CollideFlags);
    SetCollide(p, false, false);
    Field<uint32_t>(p, Actor_CollideFlags) &= ~Actor_bCollideWorld;
    const bool ok = MoveTo(p, there);
    Field<uint32_t>(p, Actor_CollideFlags) |= was & Actor_bCollideWorld;
    SetCollide(p, (was & Actor_bCollideActors) != 0, (was & Actor_bBlockActors) != 0);
    static int s_logs = 0;
    if (s_logs++ < 40) {
        const FVector at = eb.Location(p);
        char b[200];
        snprintf(b, sizeof b, " was left at (%.0f, %.0f, %.0f), the host's at (%.0f, %.0f, %.0f): moved without the check: %s, now (%.0f, %.0f, %.0f)",
                 left.X, left.Y, left.Z, there.X, there.Y, there.Z, ok ? "OK" : "REFUSED", at.X, at.Y, at.Z);
        Log("JokerWatchLE2: " + eb.FullPath(p, 6) + b);
    }
}
// PortCombat hides pawns the host doesn't have: the ship's crew must never be among those it looks at
bool OthersPawn(void* pawn) {
    EngineBridge& eb = EngineBridge::Get();
    APawn* p = static_cast<APawn*>(pawn);
    const std::string path = eb.FullPath(p, 6);
    return !InAttackLevel(path) || p == s_joker || LowerOf(path) == "biod_nor_cr3.theworld.persistentlevel.biopawn_4" || PlaysIn(p);
}
} // namespace JokerWatchLE2
} // namespace ME3Coop
