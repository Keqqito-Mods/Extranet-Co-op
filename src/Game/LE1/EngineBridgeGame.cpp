// v0.16.0 (ME1/ME2 port, step 2): Mass Effect's (ME1) half of EngineBridge. v0.19.0: the game helpers the co-op modules
// in src/Game/Port use, from the LE1 SDK and the Stage 1 probe results (docs/RESEARCH_LE1.md, TESTING.md "ME1"). ME1
// keeps health, shields and the squad on the pawn's behavior (BioPawn.m_oBehavior), freezes an AI by swapping its
// controller (ChangeAI(BioAI_Inactive) / RestoreAI), and loads a save by name through the console as its QuickLoad does.
#include "EngineBridge.hpp"
#include "ClassScan.hpp"

#include <algorithm>
#include <cmath>
#include <cstdlib>
#include <cstdio>
#include <cstring>
#include <cwctype>
#include <unordered_map>
#include <unordered_set>
#include <vector>

#include "Core/CrashDump.hpp"
#include "Core/Hooks.hpp"
#include "Core/Log.hpp"
#include "EngineHook.hpp"
#include "GameState.hpp"
#include "Network/NetManager.hpp"
#include "PortGame.hpp"
#include "PortHooks.hpp"
#include "PortHud.hpp"
#include "PortBorrow.hpp"
#include "PortCombat.hpp"
#include "PortSquad.hpp"
#include "StoreLE1.hpp"
#include "CoverLE1.hpp"
#include "CommandMenuLE1.hpp"
#include "GalaxyLE1.hpp"

namespace ME3Coop {

using namespace Sdk;

// v0.20.52 (ME1 QA's 000757: the end of Gianna's talk crashes a client at MassEffect1.exe+0xc856f6 in game script, every time):
// the game thread's ProcessEvent calls in progress and the last ones entered, written into the .crash.txt (CrashDump::SetReportExtra)
namespace {
struct PeCall { UObject* obj; UFunction* fn; };
constexpr int kPeStack = 48, kPeRing = 32;
PeCall s_peStack[kPeStack];
int s_peDepth = 0;
PeCall s_peRing[kPeRing];
unsigned s_peRingPos = 0;
DWORD s_peThread = 0;

void PeLine(std::FILE* f, const char* lead, const PeCall& c) {
    EngineBridge& eb = EngineBridge::Get();
    const bool okFn = c.fn && !IsBadReadPtr(c.fn, 0x60);
    const bool okObj = c.obj && !IsBadReadPtr(c.obj, 0x60);
    const char* fn = okFn ? eb.Name(c.fn) : "?";
    const char* cls = okObj ? eb.Name(eb.ClassOf(c.obj)) : "?";
    const char* obj = okObj ? eb.Name(c.obj) : "?";
    std::fprintf(f, "%s%s.%s on %s (%p)\n", lead, cls ? cls : "?", fn ? fn : "?", obj ? obj : "?", static_cast<void*>(c.obj));
}

// v0.21.98 (001711: the host's copy of a client's Garrus got weapon switches to empty slot 0 at 21.3 and 22.1 s with no input on
// either side): the calls in progress (outermost first, the last 6), for a log line
std::string PeChain() {
    EngineBridge& eb = EngineBridge::Get();
    std::string s;
    const int depth = std::min(s_peDepth, kPeStack);
    for (int i = std::max(0, depth - 6); i < depth; ++i) {
        const PeCall& c = s_peStack[i];
        const bool okFn = c.fn && !IsBadReadPtr(c.fn, 0x60);
        const bool okObj = c.obj && !IsBadReadPtr(c.obj, 0x60);
        const char* fn = okFn ? eb.Name(c.fn) : "?";
        const char* cls = okObj ? eb.Name(eb.ClassOf(c.obj)) : "?";
        s += std::string(s.empty() ? "" : " > ") + (cls ? cls : "?") + "." + (fn ? fn : "?");
    }
    return s.empty() ? std::string("none") : s;
}

void PeReport(std::FILE* f) {
    std::fprintf(f, "ProcessEvent calls in progress on the game thread (innermost first): %d\n", s_peDepth);
    for (int i = std::min(s_peDepth, kPeStack) - 1; i >= 0; --i) PeLine(f, "  ", s_peStack[i]);
    std::fflush(f);
    std::fprintf(f, "the last %d entered (oldest first):\n", kPeRing);
    for (int k = 0; k < kPeRing; ++k) {
        const PeCall& c = s_peRing[(s_peRingPos + k) % kPeRing];
        if (c.fn) PeLine(f, "  ", c);
    }
}
} // namespace

// v0.20.87 (the 8 Nov people session: 7 of the client's 9 crashes at MassEffect1.exe+0xbd82a5, reading 0x4C0, every one inside
// BioPawn.FadeOutHolsterAnim). The script forwards to the native BioActiveSelectWeapon.FadeOutHolsterAnim, which casts
// m_oEquipment->m_QuickSlotArray[m_eWeaponToSwitchTo] and reads +0x4C0 of it with no null check (dump disassembly +0xbc88b2 ->
// +0xbd8290). A switch aimed at an empty quick slot (a squadmate rarely fills all four; our draws, swaps and re-takes after a K-window
// change can aim at one) crashes. Before the event runs: an empty or non-ranged target is moved to the slot in hand, else the first
// filled one; with none, the call is skipped (logged).
namespace {
std::atomic<uint32_t> s_fadeHolsterName{ 0xFFFFFFFFu };
std::atomic<uint32_t> s_showMenuGuiName{ 0xFFFFFFFFu };   // v0.21.52: the +0x9e6e36 guard
std::atomic<uint32_t> s_beginAnimName{ 0xFFFFFFFFu };     // v0.21.56: F2's second BeginAnimControl
std::atomic<uint32_t> s_showShopGuiName{ 0xFFFFFFFFu };   // v0.21.60: a second shop panel over a first (StoreLE1)
std::atomic<uint32_t> s_sellAllJunkName{ 0xFFFFFFFFu };   // v0.21.2: BioSFHandler_Shop.SellAllJunk (StoreLE1)
std::atomic<uint32_t> s_clearPathName{ 0xFFFFFFFFu };     // v0.21.6: BioSquadPlayer.ClearPathHistory (the +0xc856f6 guard)
std::atomic<uint32_t> s_touchName{ 0xFFFFFFFFu };         // v0.21.11: Actor.Touch / UnTouch (the trigger-stream storm)
std::atomic<uint32_t> s_untouchName{ 0xFFFFFFFFu };
std::atomic<uint32_t> s_resurrectName{ 0xFFFFFFFFu };     // v0.21.331: BioBaseSquad.Resurrect
std::atomic<uint32_t> s_isMin1Name{ 0xFFFFFFFFu };        // v0.21.330: BioActorBehavior.IsMin1Health
std::atomic<void*> s_triggerStreamClass{ nullptr };       // BioTriggerStream
// v0.21.233 (KNOWN_ISSUES "after the Eden Prime scene with Ashley, a co-op player's fire clicks fired the host's Shepard", the 23 Nov
// session F2): BioPawn.Tick (SFXGame.txt #5782, no pawn class overrides it, fire handling is all it does) starts BioActiveShoot on any
// pawn whose Controller is a local PlayerController while Controller.bFire is 1. Possess never clears the old pawn's Controller field
// (§5z85), so the client's copy of the host's Shepard (and whichever pawn a scene's borrow possessed and gave back) still names our PC
// and fired on our clicks whenever its gun was out (ME3 had the same, v0.18.47). Every tick, the BioPawns other than our PC's own pawn
// whose Controller is our PC are listed; around each one's Tick our PC's bFire reads 0, so it never starts on our input and stops a shot
// already running. Replayed shots of the host (PortFx) don't go through bFire. Game thread only.
std::atomic<uint32_t> s_pawnTickName{ 0xFFFFFFFFu };
// v0.21.240 (me1-qa 002932: our PC came to drive the host's Shepard copy after a scene's give-back with no line of ours): every
// Controller.Possess on our PlayerController is logged with its script callers (innermost first), capped
std::atomic<uint32_t> s_possessName{ 0xFFFFFFFFu };
int s_possessLogs = 0;
constexpr int kFireMuteMax = 4;
UObject* s_fireMute[kFireMuteMax] = {};
int s_fireMuteCount = 0;
UObject* s_fireMutePc = nullptr;
int s_fireMuteHeld[kFireMuteMax] = {};   // ticks with our fire held kept from that pawn (logged when it leaves the list)
int s_fireMuteLogs = 0;

void FireMuteRefresh() {
    EngineBridge& eb = EngineBridge::Get();
    UObject* pc = eb.PC();
    UObject* mine = pc ? Field<UObject*>(pc, Controller_Pawn) : nullptr;
    UObject* next[kFireMuteMax] = {};
    int n = 0;
    if (pc && s_pawnTickName.load(std::memory_order_relaxed) != 0xFFFFFFFFu) {
        for (APawn* p : eb.CollectPawns()) {
            if (n >= kFireMuteMax) break;
            if (!p || p == mine || Field<UObject*>(p, Pawn_Controller) != pc || !eb.IsA(p, "BioPawn")) continue;
            next[n++] = p;
        }
    }
    int held[kFireMuteMax] = {};
    for (int i = 0; i < s_fireMuteCount; ++i) {   // left the list: say how many held-fire ticks it was kept from
        bool still = false;
        for (int j = 0; j < n; ++j) if (next[j] == s_fireMute[i]) { still = true; held[j] = s_fireMuteHeld[i]; }
        if (!still && s_fireMuteLogs < 40 && ++s_fireMuteLogs)
            Log("EngineBridge: fire guard ended for a pawn (" + std::to_string(s_fireMuteHeld[i]) + " tick(s) of our held fire kept from it)");
    }
    for (int j = 0; j < n; ++j) {
        bool was = false;
        for (int i = 0; i < s_fireMuteCount; ++i) if (s_fireMute[i] == next[j]) was = true;
        if (!was && s_fireMuteLogs < 40 && ++s_fireMuteLogs)
            Log("EngineBridge: " + eb.NameWithNumber(next[j]) + " still names our PlayerController (we play " +
                (mine ? eb.NameWithNumber(mine) : std::string("nobody")) + "): its BioPawn.Tick sees our fire let go, so it won't fire on our clicks");
    }
    for (int j = 0; j < kFireMuteMax; ++j) { s_fireMute[j] = next[j]; s_fireMuteHeld[j] = j < n ? held[j] : 0; }
    s_fireMuteCount = n;
    s_fireMutePc = pc;
}

int FireMuteIndex(const UObject* object) {
    for (int i = 0; i < s_fireMuteCount; ++i) if (s_fireMute[i] == object) return i;
    return -1;
}
// v0.21.165 (me1-qa, automation: recipes waited a fixed 2 x 20 s after the PRESS ANY KEY Return, since nothing logged between it and
// coopload/join): the events that follow it, both called by the engine (so they pass ProcessEvent): BioPlayerController.NotifyProfileLoaded
// (SFXGame.txt #28509) and BioSFHandler_MainMenu.SetupMainMenu (#21674; it asks BioWorldInfo.SaveGamesExist, so the profile and save
// list are in). One line each, at most 10 per launch; recipes wait for 'Profile: main menu up'.
std::atomic<uint32_t> s_profileLoadedName{ 0xFFFFFFFFu };
std::atomic<uint32_t> s_setupMainMenuName{ 0xFFFFFFFFu };
// v0.21.251 (me1-qa 003090/003095/003097: a client with no claim in the host's Mako got CRITICAL MISSION FAILURE at Therum's
// Armatures, though .249/.250 kept the Mako copy and its occupant alive): the game over is BioPlayerSquad.OnDeath (a squad member
// dying, SFXGame.txt #16740) -> BioWorldInfo.OnPlayerSquadDeath -> EndGame (#25403: game mode 7, bTriggeredGameOver, a timer for
// BioSPGame.SpawnGameOverGUI #23960), all script calls; the timer's call passes ProcessEvent. A client's own game never ends the
// game: the host decides (PortRevive's death line, the host's reload, which every client follows). So on a client the failure screen
// is skipped, EndGame's GUI mode taken off again and bTriggeredGameOver cleared; the line names every squad member and our pawn,
// dead or not, so the death behind it can be found.
std::atomic<uint32_t> s_spawnGameOverName{ 0xFFFFFFFFu };
// v0.21.393 (E2066-1, me1-qa RUNT2 000066, 000069, 000097: Shepard's copy died on a far client as Saren's scene on Virmire ended, health untouched, hidden,
// physics off): Engine Pawn.OutsideWorldBounds (Engine.txt #17998, native-called) runs KilledBy(Self), SetPhysics(0), SetHidden(TRUE) and LifeSpan 1 on a pawn
// a PlayerController holds. On a client the host's transforms place that body and only the host's game decides its death (ME3: v0.21.171). True = refused.
std::atomic<uint32_t> s_outOfBoundsName{ 0xFFFFFFFFu };
bool RefuseShepardOutOfBounds(UObject* pawn) {
    EngineBridge& eb = EngineBridge::Get();
    if (!eb.IsOnGameThread() || !NetManager::Get().IsClient() || !eb.IsA(pawn, "SFXPawn_Player")) return false;
    static int s_logs = 0;
    static double s_lastMs = -1e9;
    const double now = EngineBridge::NowMs();
    if (now - s_lastMs > 1000.0 && s_logs < 40 && ++s_logs) {
        s_lastMs = now;
        const FVector at = eb.Location(static_cast<APawn*>(pawn));
        const FVector v = Field<FVector>(pawn, Actor_Velocity);
        char line[200];
        snprintf(line, sizeof line, " is outside the world's bounds here: at (%.0f, %.0f, %.0f), velocity (%.0f, %.0f, %.0f), physics %u; its death is refused on a client",
                 at.X, at.Y, at.Z, v.X, v.Y, v.Z, static_cast<unsigned>(Field<uint8_t>(pawn, Actor_Physics)));
        Log("EngineBridge: " + eb.NameWithNumber(pawn) + line);
    }
    return true;
}
// v0.21.257 (me1-qa 003101: the client's skipped failure screen named our copy of the host's Mako at hp -1, its HUD icon red after;
// bCanBeDamaged off doesn't stop it: BioSiegePulseScript.OnImpact, SFXGameContent_Powers.txt #1189, calls EffectTakeDamage directly,
// and the replayed pulse's projectile impact matched no fake cast, so PortCastFx let it through): on a client a power script's
// OnImpact on our copy of the host's vehicle is skipped (returns FALSE): the host decides that vehicle's health.
// v0.21.260 (me1-qa 003145: .259's catch named nobody dead; EndGame came 0.2 s before the host's pulse, as our Mako copy jumped with
// the host's teleport): BIOA_LAV00's Main_Sequence.LevelBoundary.* sequences are SeqEvent_Touch -> BioSeqAct_EndGame (dump BIOA_LAV00
// #50-#55, #1323): our copy crossing a boundary volume here ended our game. A client never runs a Kismet EndGame: the host's own
// boundary decides, and its game over reaches us as its reload. The op's path is logged.
void ClientEndGameOpSkipped(UObject* op) {
    EngineBridge& eb = EngineBridge::Get();
    static int s_logs = 0;
    if (s_logs >= 20 || !++s_logs) return;
    std::string chain;
    UObject* o = Field<UObject*>(op, Object_Outer);
    for (int i = 0; o && i < 5; ++i, o = Field<UObject*>(o, Object_Outer)) chain = eb.NameWithNumber(o) + (chain.empty() ? "" : "." + chain);
    APawn* me = eb.PlayerPawn();
    const FVector at = me ? eb.Location(me) : FVector(0, 0, 0);
    char pos[64];
    snprintf(pos, sizeof pos, " at (%.0f, %.0f, %.0f)", at.X, at.Y, at.Z);
    Log("EngineBridge: our Kismet asked for the game's end (" + chain + "." + eb.NameWithNumber(op) + "): skipped on a client, the host decides "
        "the game over; our pawn " + (me ? eb.NameWithNumber(me) : std::string("none")) + pos);
}
bool ClientVehicleImpact(UObject* script, void* parms) {
    EngineBridge& eb = EngineBridge::Get();
    if (!parms || !eb.IsA(script, "BioPowerScript")) return false;
    auto* p = static_cast<Parms::OnImpact*>(parms);
    APawn* v = static_cast<APawn*>(p->oImpacted);
    if (!v || !eb.IsLiveObject(v) || !eb.IsA(v, "BioVehicleBase") || PortGame::IsOwnVehicle(v)) return false;
    p->ReturnValue = 0;
    static int s_logs = 0;
    if (s_logs < 10 && ++s_logs) {
        UObject* c = static_cast<UObject*>(p->oCaster);
        Log("EngineBridge: " + eb.NameWithNumber(script) + " (" + eb.Name(eb.ClassOf(script)) + ") hit our copy of the host's vehicle " + eb.NameWithNumber(v) +
            " (caster " + (c && eb.IsLiveObject(c) ? eb.NameWithNumber(c) : std::string("none")) + ", hp " + std::to_string(static_cast<int>(eb.GetHealth(v))) +
            "): skipped on a client, the host decides its damage");
    }
    return true;
}
// v0.21.271 (me1-qa 003283: the host's Mako destroyed, CRITICAL MISSION FAILURE on the host; the client stayed 39 s in its Mako with the
// "You're watching" banner, told nothing, until the host loaded): when the host's own failure screen comes (BioSPGame.SpawnGameOverGUI,
// the same for a Mako death and a death on foot), the host says so in the co-op chat (ChatMessage, no wire change). Once per 20 s.
void HostGameOverSpawned() {
    static double s_lastMs = -1e9;
    const double now = EngineBridge::NowMs();
    if (now - s_lastMs < 20000.0) return;
    s_lastMs = now;
    EngineBridge& eb = EngineBridge::Get();
    APawn* me = eb.PlayerPawn();
    const bool vehicle = me && eb.IsLiveObject(me) && eb.IsA(me, "BioVehicleBase");   // the host drives (it possesses the Mako)
    Log(std::string("EngineBridge: the host's game over (failure screen") + (vehicle ? ", in the Mako" : "") + "): co-op players told in the chat");
    PortHud::Get().SendChat(vehicle ? "Mission failed: the Mako was destroyed. Wait while the host loads a save."
                                    : "Mission failed. Wait while the host loads a save.");
}
void ClientGameOverSkipped(UObject* game) {
    static int s_logs = 0;
    EngineBridge& eb = EngineBridge::Get();
    std::string who;
    for (APawn* m : PortGame::SquadMembers())
        who += (who.empty() ? "" : ", ") + eb.NameWithNumber(m) + (eb.IsDead(m) ? " DEAD" : "") + " hp " + std::to_string(static_cast<int>(eb.GetHealth(m)));
    APawn* me = eb.PlayerPawn();
    const int modeBefore = eb.CurrentGameMode();
    UObject* wi = eb.WorldInfo();
    if (wi && eb.IsA(wi, "BioWorldInfo")) Field<uint32_t>(wi, BioWorldInfo_FlagsC88) &= ~BioWorldInfo_bTriggeredGameOver;
    UObject* pc = eb.PC();
    UObject* mgr = (pc && eb.IsA(pc, "BioPlayerController")) ? Field<UObject*>(pc, BioPC_GameModeManager) : nullptr;
    bool off = false;
    if (modeBefore == 7 && mgr && eb.IsLiveObject(mgr)) {   // 7 = GUI, the mode EndGame enables
        Parms::EnableMode m{};
        m.Mode = 7;
        off = eb.Call(mgr, "DisableMode", "SFXGameModeManager", &m);
    }
    if (s_logs < 20 && ++s_logs)
        Log("EngineBridge: our game asked for its failure screen (" + eb.NameWithNumber(game) + ".SpawnGameOverGUI): skipped on a client, the host decides "
            "the game over; squad [" + who + "], our pawn " + (me ? eb.NameWithNumber(me) + (eb.IsDead(me) ? " DEAD" : "") : std::string("none")) +
            ", game mode " + std::to_string(modeBefore) + (modeBefore == 7 ? (off ? " -> " + std::to_string(eb.CurrentGameMode()) + " (DisableMode(GUI))" : " (DisableMode FAILED)") : std::string()));
}
void NoteProfileEvent(UObject* object, bool mainMenu) {
    static int s_logs = 0;
    if (++s_logs > 10) return;
    EngineBridge& eb = EngineBridge::Get();
    Log(std::string(mainMenu ? "Profile: main menu up (BioSFHandler_MainMenu.SetupMainMenu on " : "Profile: the game says the profile loaded (BioPlayerController.NotifyProfileLoaded on ") +
        eb.NameWithNumber(object) + ", map " + eb.MapName() + ")" + (mainMenu ? "; the start screen is passed" : ""));
}

// v0.21.11 (ME1 QA 001392: a client stalled 22 s in END80; its call list was one AI-off copy, moved each tick by its host transform,
// cycling BioTriggerStream.Touch/UnTouch -> BioAI_Inactive.OnEnteringStasis with BaseChange and GravityVolume touches; the 13 Nov
// elevator stall had the same native stack): a level-streaming trigger's touch by a pawn whose controller is BioAI_Inactive (our
// puppets on either side, and nothing that walks by itself) doesn't run. Streaming follows the players' own pawns.
// v0.21.214 (E2450-1): a client's copy of the host's Shepard keeps its actor collision on (no blocking; PortSquad::SetShepardMirror),
// since with it off his body leaves the collision hash and renders black. Its script touches don't run here at all: the host's
// Shepard touches the host's triggers (area transitions, save volumes, streaming, stasis). The native Kismet touch events stay as the
// other puppets' (player-only ones are off on clients, PortKismet::TouchBlock).
int s_mirrorTouchSkips = 0;
int s_streamTouchSkips = 0;
} // namespace
// v0.21.215 (me1-qa n55, 002574: no off/on lit him with his touches skipped; in 002529, before the skip, it did): the probe
// `shepcopy touchlet <trigger name>|all|none` lets that trigger's Touch/UnTouch by the mirror run (game thread only)
std::string g_mirrorTouchLet;
static bool FrozenByUs(APawn* pawn);   // v0.21.300: SetAIEnabled(false) made its controller BioAI_Inactive (below)
namespace {
// v0.21.328 (E3836-1; me1-qa 003842/003848/003850: each screen drew black the squadmate it only mirrors, its light environment no longer
// updated; its tick was on, and only DoStasis(true) of the trigger it stood in lit it): the game keeps, per pawn, the streaming triggers
// it stands in (Pawn_StreamTriggers), and with the touches skipped a mirrored squadmate kept those of where it was last played here.
// DoStasis adds or removes the trigger, updates the pawn's components, then decides on stasis only for a pawn with bCollideWorld
// (+0xCD4CC0): that flag is off during the call, so the table follows the body and OnEnteringStasis (the 22 s stall, 001392) can't run
bool HasStreamTrigger(APawn* pawn, const FNameRaw& name) {
    const auto& map = Field<TArray<uint8_t>>(pawn, Pawn_StreamTriggers);
    const uint32_t* bits = Field<uint32_t*>(pawn, Pawn_StreamTriggersBits + 0x10);
    if (!bits) bits = &Field<uint32_t>(pawn, Pawn_StreamTriggersBits);
    for (int i = 0; map.Data && i < std::min(map.Count, 128); ++i) {
        if (!(bits[i / 32] & (1u << (i % 32)))) continue;
        const FNameRaw& k = Field<FNameRaw>(map.Data + static_cast<size_t>(i) * StreamTriggerEntry_Size, 0);
        if (k.Index == name.Index && k.Number == name.Number) return true;
    }
    return false;
}
// v0.21.335 (E3919-1; me1-qa 003919: on the host a client's downed squadmate was pitch black): a death turns the pawn's collision off
// (BioPawnBehavior.ReactToDeath, SFXGame.txt #5144: m_bIsDead, then SetCollision(FALSE, TRUE, TRUE)), which untouches the trigger it lies in.
// The game's own UnTouch (#24341) leaves a dead pawn's table alone, and so do we now. Up again somewhere else it would keep that trigger
// (E3836-1's stale entry), so the kept ones are looked at again at its next touch, and go if it doesn't stand in them
struct KeptTrigger { APawn* pawn; UObject* trigger; FNameRaw name; uint64_t epoch; };
std::vector<KeptTrigger> s_keptTriggers;
bool TouchesActor(APawn* pawn, const UObject* actor) {
    const auto& touching = Field<TArray<UObject*>>(pawn, Actor_Touching);
    for (int i = 0; touching.Data && i < std::min(touching.Count, 64); ++i) if (touching.Data[i] == actor) return true;
    return false;
}
void KeepStreamTriggers(UObject* trigger, APawn* pawn, bool touch) {
    EngineBridge& eb = EngineBridge::Get();
    static int s_keptLogs = 0;
    if (!touch && eb.IsDead(pawn)) {
        if (!HasStreamTrigger(pawn, Field<FNameRaw>(trigger, Object_Name))) return;
        for (const KeptTrigger& k : s_keptTriggers) if (k.pawn == pawn && k.trigger == trigger && k.epoch == eb.WorldEpoch()) return;
        s_keptTriggers.push_back({ pawn, trigger, Field<FNameRaw>(trigger, Object_Name), eb.WorldEpoch() });
        if (s_keptLogs++ < 40) Log("EngineBridge: " + eb.NameWithNumber(trigger) + " stays in the streaming triggers of our copy of " + eb.NameWithNumber(pawn) + ": it is dead or down (its light stays)");
        return;
    }
    if (touch && !s_keptTriggers.empty() && !eb.IsDead(pawn)) {
        std::vector<KeptTrigger> mine;
        for (auto it = s_keptTriggers.begin(); it != s_keptTriggers.end();) {
            const bool stale = it->epoch != eb.WorldEpoch();
            if (!stale && it->pawn != pawn) { ++it; continue; }
            if (!stale && it->trigger != trigger) mine.push_back(*it);
            it = s_keptTriggers.erase(it);
        }
        for (const KeptTrigger& k : mine) {
            if (!eb.IsLiveObject(k.trigger) || !eb.IsA(k.trigger, "BioTriggerStream")) continue;
            const FNameRaw& n = Field<FNameRaw>(k.trigger, Object_Name);
            if (n.Index != k.name.Index || n.Number != k.name.Number || TouchesActor(pawn, k.trigger)) continue;
            if (s_keptLogs++ < 40) Log("EngineBridge: " + eb.NameWithNumber(pawn) + " is up again outside " + eb.NameWithNumber(k.trigger));
            KeepStreamTriggers(k.trigger, pawn, false);   // it adds itself again if the pawn's touch of it is still to come
        }
    }
    if (HasStreamTrigger(pawn, Field<FNameRaw>(trigger, Object_Name)) == touch) return;
    uint32_t& flags = Field<uint32_t>(pawn, Actor_CollideFlags);
    const uint32_t was = flags & Actor_bCollideWorld;
    flags &= ~Actor_bCollideWorld;
    Parms::DoStasis ds{ pawn, touch ? 1u : 0u };
    const bool ok = eb.Call(trigger, "DoStasis", "BioTriggerStream", &ds);
    flags |= was;
    static int s_logs = 0;
    if (s_logs < 40 || s_logs % 500 == 0)
        Log("EngineBridge: " + eb.NameWithNumber(trigger) + (touch ? " added to" : " taken from") + " the streaming triggers of our copy of " + eb.NameWithNumber(pawn) +
            " " + eb.FNameToString(eb.TagOf(pawn)) + " (its light follows it; no streaming, no stasis; " + std::to_string(s_logs + 1) + " so far)" + (ok ? "" : " (DoStasis FAILED)"));
    ++s_logs;
}
// v0.21.387 (E4460-1, me1-qa 004460): our squadmate is lent to a scene, so our copy of the host's Shepard is our PlayerController's pawn and streams for us.
// A scene parks him at the world's origin and puts him back at its end; on the way our copy touched an elevator's streaming trigger far off: 4 s of
// loading, the scene's own levels gone, its end never run here. In Cinematic such a touch counts only where the host's Shepard really is
bool MisplacedSceneCopy(UObject* trigger, APawn* mirror, bool touch) {
    EngineBridge& eb = EngineBridge::Get();
    static std::vector<UObject*> s_skipped;
    static uint64_t s_epoch = 0;
    if (s_epoch != eb.WorldEpoch()) { s_epoch = eb.WorldEpoch(); s_skipped.clear(); }
    const auto it = std::find(s_skipped.begin(), s_skipped.end(), trigger);
    const bool paired = !touch && it != s_skipped.end();
    if (it != s_skipped.end()) s_skipped.erase(it);
    bool wrong = false;
    const FVector at = eb.Location(mirror);
    FVector host = at;
    if (PortBorrow::Get().MineLent() && PortGame::IsCinematicMode(eb.CurrentGameMode()))
        wrong = at.Size() < 500.0f || (PortSquad::Get().RecentPosition(0, host, 3000.0) && (at - host).Size() > 2000.0f);
    if (!wrong && !paired) return false;
    if (touch) s_skipped.push_back(trigger);
    static int s_logs = 0;
    if (s_logs < 40 || s_logs % 200 == 0) {
        char b[200];
        snprintf(b, sizeof b, " skipped: our copy of the host's Shepard is at (%.0f, %.0f, %.0f) in a scene, he at (%.0f, %.0f, %.0f)%s (%d so far)", at.X, at.Y, at.Z, host.X, host.Y, host.Z,
                 paired ? "; its touch was skipped too" : "", s_logs + 1);
        Log("EngineBridge: " + eb.NameWithNumber(trigger) + (touch ? "'s streaming touch" : "'s streaming untouch") + b);
    }
    ++s_logs;
    return true;
}
bool StreamTouchAllowed(UObject* trigger, const Sdk::FNameRaw& fname, const void* parms) {
    if (!parms) return true;
    EngineBridge& eb = EngineBridge::Get();
    if (APawn* mirror = PortSquad::Get().ShepardMirror(); mirror && *static_cast<UObject* const*>(parms) == mirror) {
        if (!g_mirrorTouchLet.empty() && (g_mirrorTouchLet == "all" || g_mirrorTouchLet == eb.NameWithNumber(trigger))) {
            Log("EngineBridge: " + eb.NameWithNumber(trigger) + "'s touch by our copy of the host's Shepard LET THROUGH (probe touchlet " + g_mirrorTouchLet + ")");
            return true;
        }
        // v0.21.216 (me1-qa n56, 002580: only BioTriggerStream_20's touch lit him): a streaming trigger's Touch also brings the pawn
        // out of stasis (DoStasis(Other, true); UnTouch: DoStasis(Other, false) unless dead), and a pawn left in stasis is drawn
        // black. That part runs here; DoTouch/DoUntouch (the streaming, IsPlayerPawn) stays the host's.
        void* streamCls = s_triggerStreamClass.load(std::memory_order_relaxed);
        if (streamCls && eb.IsA(trigger, static_cast<const UClass*>(streamCls))) {
            const bool touch = fname.Index == s_touchName.load(std::memory_order_relaxed);
            Parms::DoStasis ds{ mirror, touch ? 1u : 0u };
            const bool ok = eb.Call(trigger, "DoStasis", "BioTriggerStream", &ds);
            static int s_stasisLogs = 0;
            if (s_stasisLogs < 20 || s_stasisLogs % 200 == 0)
                Log("EngineBridge: " + eb.NameWithNumber(trigger) + (touch ? ": our copy of the host's Shepard out of stasis" : ": our copy of the host's Shepard left it (stasis)") +
                    " (its streaming skipped)" + (ok ? "" : " (DoStasis FAILED)"));
            ++s_stasisLogs;
        }
        // v0.21.276 (me1-qa 003359/003350, Virmire: a client watching the host's Mako streamed nothing along the road, its world a void,
        // and 003350's client crashed at the camp): with no squadmate of its own (none claimed, or handed back for the Mako) our
        // PlayerController plays this copy, which rides in our copy of the host's Mako, so it is our view and IsPlayerPawn: its
        // streaming touches run (BioTriggerStream.Touch/UnTouch -> DoTouch/DoUntouch, SFXGame.txt #24337/#24341). While we play a
        // squadmate it still names our PC (CLAUDE.md), and the skip below stays: our streaming follows the squadmate then
        if (streamCls && eb.IsA(trigger, static_cast<const UClass*>(streamCls)) && eb.PlayerPawn() == mirror) {
            if (MisplacedSceneCopy(trigger, mirror, fname.Index == s_touchName.load(std::memory_order_relaxed))) return false;   // v0.21.387
            static int s_ownViewLogs = 0;
            if (s_ownViewLogs < 40 || s_ownViewLogs % 200 == 0)
                Log("EngineBridge: " + eb.NameWithNumber(trigger) + (fname.Index == s_touchName.load(std::memory_order_relaxed) ? "'s touch" : "'s untouch") +
                    " by our copy of the host's Shepard runs: we play that copy (no squadmate of our own), so our streaming follows it (" + std::to_string(s_ownViewLogs + 1) + " so far)");
            ++s_ownViewLogs;
            return true;
        }
        if (s_mirrorTouchSkips < 20 || s_mirrorTouchSkips % 200 == 0)
            Log("EngineBridge: " + eb.NameWithNumber(trigger) + "'s touch by our copy of the host's Shepard skipped (the host's Shepard touches the host's; " +
                std::to_string(s_mirrorTouchSkips + 1) + " so far)");
        ++s_mirrorTouchSkips;
        return false;
    }
    void* cls = s_triggerStreamClass.load(std::memory_order_relaxed);
    if (!cls) return true;
    if (!eb.IsA(trigger, static_cast<const UClass*>(cls))) return true;
    UObject* other = *static_cast<UObject* const*>(parms);
    if (!other || !eb.IsLiveObject(other) || !eb.IsA(other, "BioPawn")) return true;
    UObject* c = Field<UObject*>(other, Pawn_Controller);
    if (!c || !eb.IsLiveObject(c) || !eb.IsA(c, "BioAI_Inactive")) return true;
    // v0.21.300 (me1-qa 003590/003595/003609: Eden Prime's river ambush drones, npch_ambushdrone_1.._3, stood in MoveToObject for good on
    // the host and never fought): the level's scene switches them on with BioAI_Inactive controllers of the game's own, and their touch
    // of BioTriggerStream_45 in that moment was skipped here. For a pawn no player drives, that touch only runs DoStasis(Other, true):
    // it takes the pawn out of stasis (SFXGame.txt #24337). Off a client, only our own frozen pawns and the squad's copies are skipped
    if (!NetManager::Get().IsClient() && !FrozenByUs(static_cast<APawn*>(other)) && PortSquad::Get().Identify(static_cast<APawn*>(other)) == 0) {
        static int s_gameInactiveLogs = 0;
        if (s_gameInactiveLogs < 20 && ++s_gameInactiveLogs)
            Log("EngineBridge: " + eb.NameWithNumber(trigger) + (fname.Index == s_touchName.load(std::memory_order_relaxed) ? "'s touch by " : "'s untouch by ") +
                eb.NameWithNumber(other) + " " + eb.FNameToString(eb.TagOf(static_cast<APawn*>(other))) + " runs: the game's own " + eb.NameWithNumber(c) +
                ", not frozen by us (it takes the pawn in or out of stasis)");
        return true;
    }
    if (PortSquad::Get().Identify(static_cast<APawn*>(other)) != 0)   // v0.21.328
        KeepStreamTriggers(trigger, static_cast<APawn*>(other), fname.Index == s_touchName.load(std::memory_order_relaxed));
    if (s_streamTouchSkips < 20 || s_streamTouchSkips % 500 == 0)
        Log("EngineBridge: " + eb.NameWithNumber(trigger) + "'s touch by " + eb.NameWithNumber(other) + " (AI off, " + eb.NameWithNumber(c) +
            ") skipped: streaming triggers follow the players' own pawns (" + std::to_string(s_streamTouchSkips + 1) + " so far)");
    ++s_streamTouchSkips;
    return false;
}

// v0.21.6 (session 13 Nov: +0xc856f6 five times on clients, the doorman and Opold's shop; 5 Nov Gianna, 8 Nov Eden Prime). The
// crash (dump 20261113_204701): as a conversation ends, native code (MassEffect1.exe+0xc85690..) calls the squad's
// ClearPathHistory, then walks the squad's members and, for each, casts its Pawn.Controller (+0x400) to an AI class and calls
// a virtual on it with no null check. A squadmate our PlayerController possesses fails the cast: a read of 0. So right after
// ClearPathHistory, our possessed squadmate's Controller field names the AI it had (PortSquad's kept AI) until the next tick.
struct ConvEndGuard { APawn* pawn = nullptr; UObject* pc = nullptr; UObject* ai = nullptr; };
ConvEndGuard s_convGuard;
int s_convGuardLogs = 0;
void ConvEndGuardRestore(const char* when) {
    if (!s_convGuard.pawn) return;
    EngineBridge& eb = EngineBridge::Get();
    const bool live = eb.IsLiveObject(s_convGuard.pawn);
    const bool ours = live && Field<UObject*>(s_convGuard.pawn, Pawn_Controller) == s_convGuard.ai;
    if (ours) Field<UObject*>(s_convGuard.pawn, Pawn_Controller) = s_convGuard.pc;
    if (s_convGuardLogs < 40) {
        ++s_convGuardLogs;
        Log(std::string("EngineBridge: conversation-end guard: ") + (live ? eb.NameWithNumber(s_convGuard.pawn) : std::string("our squadmate")) +
            "'s Controller back to our PlayerController (" + when + (ours ? ")" : "; it had changed meanwhile, left as it is)"));
    }
    s_convGuard = ConvEndGuard{};
}
// v0.21.411 (RUNT 004606: +0xc856f6 again, 'BioPawn_5 has no live AI of its own to show the squad walk'): a squadmate taken while its AI was the
// parked BioAI_Inactive has no AI left a while later (the game frees it), so there was nothing to show. The virtual the walk calls is
// BioAiController.PushFollowSquadLeader (+0xae8, exe 0xc5ff40), which returns at once for an AI that follows already, and every other squad member's AI gets
// that call from the same walk: one of theirs stands in. With none in the squad, any other pawn's AI: that one may be told to follow, but the game doesn't crash.
UObject* StandInAI(APawn* notThis, UObject* pc, bool& mate) {
    EngineBridge& eb = EngineBridge::Get();
    auto aiOf = [&](APawn* p) -> UObject* {
        if (!p || p == notThis || !eb.IsLiveObject(p) || eb.IsPendingKill(p)) return nullptr;
        UObject* c = Field<UObject*>(p, Pawn_Controller);
        return c && c != pc && eb.IsLiveObject(c) && !eb.IsPendingKill(c) && eb.IsA(c, "BioAiController") ? c : nullptr;
    };
    mate = true;
    for (APawn* p : PortGame::SquadMembers()) if (UObject* c = aiOf(p)) return c;
    mate = false;
    for (APawn* p : eb.CollectPawns()) if (UObject* c = aiOf(p)) return c;
    return nullptr;
}
void ConvEndGuardArm(UObject* squad) {
    ConvEndGuardRestore("a second squad walk");
    EngineBridge& eb = EngineBridge::Get();
    APawn* p = PortSquad::Get().PossessedPawn();
    UObject* pc = eb.PC();
    // v0.21.8 (ME1 QA 001360: no guard line at all): the first 20 squad walks say what the guard found
    static int s_seen = 0;
    if (s_seen < 20) {
        ++s_seen;
        UObject* c = p && eb.IsLiveObject(p) ? Field<UObject*>(p, Pawn_Controller) : nullptr;
        Log("EngineBridge: conversation-end guard: " + eb.NameWithNumber(squad) + ".ClearPathHistory ran (" + std::to_string(s_seen) + "); our squadmate " +
            (p ? eb.NameWithNumber(p) : std::string("none")) + ", its Controller " + (c ? eb.NameWithNumber(c) : std::string("none")) +
            (p && c == pc ? " (ours: the guard arms)" : " (not ours: nothing to do)"));
    }
    if (!p || !pc || !eb.IsLiveObject(p) || Field<UObject*>(p, Pawn_Controller) != pc) return;
    UObject* ai = PortSquad::Get().CompanionAI();
    if (!ai || !eb.IsLiveObject(ai) || !eb.IsA(ai, "BioAiController")) {   // v0.21.411: the class the walk casts to
        bool mate = false;
        ai = StandInAI(p, pc, mate);
        if (ai && s_convGuardLogs < 40) {
            ++s_convGuardLogs;
            Log("EngineBridge: conversation-end guard: " + eb.NameWithNumber(p) + "'s own AI is gone; " + eb.NameWithNumber(ai) +
                (mate ? ", another squad member's," : ", of a pawn outside the squad,") + " stands in for the squad walk");
        }
    }
    if (!ai) {
        if (s_convGuardLogs < 40) { ++s_convGuardLogs; Log("EngineBridge: conversation-end guard: " + eb.NameWithNumber(p) + " has no live AI of its own to show the squad walk (" + eb.NameWithNumber(squad) + "); left as it is"); }
        return;
    }
    Field<UObject*>(p, Pawn_Controller) = ai;
    s_convGuard = ConvEndGuard{ p, pc, ai };
    if (s_convGuardLogs < 40) {
        ++s_convGuardLogs;
        Log("EngineBridge: conversation-end guard: " + eb.NameWithNumber(squad) + ".ClearPathHistory ran; " + eb.NameWithNumber(p) +
            "'s Controller shows " + eb.NameWithNumber(ai) + " for the squad walk (until the next tick)");
    }
}
int s_switchFixLogs = 0;
// v0.21.52 (the 23 Nov session's host crash, J1: holster/unholster while walking, then Escape): ShowMenuGui -> the native
// ShowBrowserWheel reached BioEquipment.ActivateCurrentQuickSlot (native, never through ProcessEvent), which sets
// m_bIsQuickSlotActive and calls m_QuickSlotArray[m_eQuickSlotCurrent]'s vtable +0x860 with no null check: the current slot was
// empty (null read at +0x9e6e36; code from the dump). A current slot with no live ranged weapon is moved to a filled one
// (the one in hand first). Returns whether it had to.
bool QuickSlotCurrentSafe(UObject* pawn, const char* why) {
    EngineBridge& eb = EngineBridge::Get();
    if (!pawn || !eb.IsLiveObject(pawn) || !eb.IsA(pawn, "BioPawn")) return false;
    UObject* beh = Field<UObject*>(pawn, BioPawn_Behavior);
    if (!beh || !eb.IsLiveObject(beh) || !eb.IsA(beh, "BioPawnBehavior")) return false;
    UObject* equip = Field<UObject*>(beh, PawnBehavior_Equipment);
    if (!equip || !eb.IsLiveObject(equip)) return false;
    auto usable = [&](int slot) {
        if (slot < 0 || slot >= 4) return false;
        UObject* w = Field<UObject*>(equip, Equipment_QuickSlots + 8 * static_cast<size_t>(slot));
        return w && eb.IsLiveObject(w) && !eb.IsPendingKill(w) && eb.IsA(w, "BioWeaponRanged");
    };
    uint8_t& cur = Field<uint8_t>(equip, Equipment_QuickSlotCurrent);
    if (usable(cur)) return false;
    int pick = -1;
    UObject* inHand = Field<UObject*>(pawn, Pawn_Weapon);
    for (int k = 0; k < 4 && pick < 0 && inHand; ++k)
        if (usable(k) && Field<UObject*>(equip, Equipment_QuickSlots + 8 * static_cast<size_t>(k)) == inHand) pick = k;
    for (int k = 0; k < 4 && pick < 0; ++k) if (usable(k)) pick = k;
    if (pick < 0) return false;   // nothing to point at (no ranged weapon at all): the game's own state, left alone
    const int was = cur;
    cur = static_cast<uint8_t>(pick);
    if (s_switchFixLogs < 40) {
        ++s_switchFixLogs;
        Log("EngineBridge: " + eb.NameWithNumber(pawn) + "'s current quick slot " + std::to_string(was) + " holds no ranged weapon (" + why +
            "); set to slot " + std::to_string(pick) + " (the game's ActivateCurrentQuickSlot would crash)");
    }
    return true;
}
// v0.21.56 (F2, me1-qa 001564: after the Eden Ashley intro our Kaidan's anim sets were [Kaiden, HMM_CB_PistolDraw], the backup only
// [Kaiden]; after the ambush scene they were 15 / 14): BioPawn.BeginAnimControl (SFXGame.txt #5895) backs up the mesh's AnimSets
// and sets m_bInMatinee, FinishAnimControl puts the backup back. A second Begin while the first is still on backs up the scene's
// own sets, and the Finish then leaves those on (the A-pose). A pawn already in a matinee keeps its first backup: the second Begin
// is skipped (its sets are the scene's already).
int s_beginAnimLogs = 0;
// v0.21.58 (me1-qa 001572: the skip fired 0.04 s before our copy of the Ashley scene took Kaidan, so something else began first):
// every BeginAnimControl on a squad pawn is logged with its interp group's path (the group's outers name the matinee's data)
UObject* s_beginPawn = nullptr;
std::string s_beginGroup;
// v0.21.59 (me1-qa 001576: the Ashley intro's PC_ group (InterpGroup_12, BIOA_PRO10_05_DSG #1399) came to our Kaidan on top of his own
// Kaiden_ group: the matinee's player variable (SeqVar_Player) names the pawn our PC holds, the squadmate we play): a group our
// squadmate got second, through a SeqVar_Player link, goes to our copy of the host's Shepard, whose anim control it then begins
UObject* s_swapGroup = nullptr;
UObject* s_swapPawn = nullptr;
double s_swapSinceMs = 0;
void PlayerGroupSwapTick() {
    if (!s_swapGroup) return;
    EngineBridge& eb = EngineBridge::Get();
    const double now = EngineBridge::NowMs();
    if (now - s_swapSinceMs > 2000.0 || !eb.IsLiveObject(s_swapGroup)) { Log("EngineBridge: player group swap: no playing matinee holds that group (given up)"); s_swapGroup = nullptr; return; }
    UClass* interpCls = eb.FindClass("SeqAct_Interp");
    UClass* playerVar = eb.FindClass("SeqVar_Player");
    TArray<UObject*>* objs = eb.GObjects();
    if (!interpCls || !playerVar || !objs || !objs->Data) return;
    ClassScan interps(interpCls);   // v0.21.365: every tick, up to 2 s
    for (int i = 0; i < objs->Count; ++i) {
        UObject* op = objs->Data[i];
        if (!op || !interps.Is(op) || eb.IsPendingKill(op) || !(Field<uint32_t>(op, Interp_Flags) & Interp_bIsPlaying)) continue;
        auto& insts = Field<TArray<UObject*>>(op, Interp_GroupInst);
        for (int g = 0; insts.Data && g < std::min(insts.Count, 64); ++g) {
            UObject* gi = insts.Data[g];
            if (!gi || !eb.IsLiveObject(gi) || Field<UObject*>(gi, InterpGroupInst_Group) != s_swapGroup) continue;
            UObject* group = s_swapGroup;
            s_swapGroup = nullptr;
            const std::string name = eb.FNameToString(Field<FNameRaw>(group, InterpGroup_GroupName));
            bool viaPlayer = false;
            auto& links = Field<TArray<uint8_t>>(op, SeqOp_VariableLinks);
            for (int l = 0; links.Data && l < std::min(links.Count, 24) && !viaPlayer; ++l) {
                const uint8_t* vl = links.Data + static_cast<size_t>(l) * SeqVarLink_Stride;
                if (EngineBridge::FStringToUtf8(Field<FStringRaw>(vl, SeqVarLink_LinkDesc)) != name) continue;
                auto& vars = Field<TArray<UObject*>>(vl, SeqVarLink_LinkedVariables);
                for (int v = 0; vars.Data && v < std::min(vars.Count, 8); ++v) if (vars.Data[v] && eb.IsA(vars.Data[v], playerVar)) viaPlayer = true;
            }
            UObject* actor = Field<UObject*>(gi, InterpGroupInst_GroupActor);
            APawn* shep = PortSquad::Get().LocalShepard();
            if (!viaPlayer || actor != s_swapPawn || !shep || static_cast<UObject*>(shep) == s_swapPawn || !eb.IsLiveObject(shep)) {
                Log("EngineBridge: player group swap: " + eb.FullPath(op, 12) + " group '" + name + "' left as it is (" +
                    (!viaPlayer ? "not a player link" : actor != s_swapPawn ? "it holds another actor" : "no Shepard copy here") + ")");
                return;
            }
            Field<UObject*>(gi, InterpGroupInst_GroupActor) = shep;
            Parms::AnimControlGroup ag{ group };
            const bool begun = eb.Call(shep, "BeginAnimControl", "BioPawn", &ag);
            Log("EngineBridge: player group swap: " + eb.FullPath(op, 12) + " group '" + name + "' (a SeqVar_Player link) held our " +
                eb.NameWithNumber(s_swapPawn) + "; now our copy of the host's Shepard " + eb.NameWithNumber(shep) + (begun ? ", its anim control begun" : ", BeginAnimControl FAILED"));
            return;
        }
    }
}
bool HolsterSwitchSafe(UObject* pawn);
bool BeginAnimControlAllowed(UObject* pawn, void* parms) {
    EngineBridge& eb = EngineBridge::Get();
    if (!eb.IsLiveObject(pawn) || !eb.IsA(pawn, "BioPawn")) return true;
    UObject* beh = Field<UObject*>(pawn, BioPawn_Behavior);
    if (!beh || !eb.IsLiveObject(beh) || !eb.IsA(beh, "BioPawnBehavior")) return true;
    UObject* group = parms ? *static_cast<UObject**>(parms) : nullptr;
    const std::string gpath = group && eb.IsLiveObject(group) ? eb.FullPath(group, 12) : std::string("None");
    // v0.21.124 (the 25 Nov session's Player 3 crash, 23:44:51: a null read at +0x9e6e36 inside BioPawn.BeginAnimControl on the
    // possessed Kaidan as the Ashley intro began): the scene's anim control finishes the pawn's pending weapon switch natively
    // (BioActiveSelectWeapon's holster swap +0xbf00c0: ChangeToQuickSlot(m_eWeaponToSwitchTo), then ActivateCurrentQuickSlot +0x9e6e20,
    // which calls the slot's weapon with no null check), never through FadeOutHolsterAnim's ProcessEvent. The switch is pointed at a
    // filled slot first; a pawn with no ranged weapon in any slot keeps its pending switch and skips this anim control (a crash otherwise).
    if (!HolsterSwitchSafe(pawn)) {
        static int s_skipLogs = 0;
        if (s_skipLogs < 20 && ++s_skipLogs)
            Log("EngineBridge: " + eb.NameWithNumber(pawn) + ".BeginAnimControl(" + gpath + ") skipped: its pending weapon switch aims at an empty slot and no slot holds a ranged weapon (the game would crash)");
        return false;
    }
    QuickSlotCurrentSafe(pawn, "at BeginAnimControl");
    const bool party = PortGame::IsPartyPawn(static_cast<APawn*>(pawn));
    if (!(Field<uint32_t>(beh, PawnBehavior_MatineeFlags) & PawnBehavior_bInMatinee)) {
        if (party && s_beginAnimLogs < 60) { ++s_beginAnimLogs; Log("EngineBridge: " + eb.NameWithNumber(pawn) + ".BeginAnimControl(" + gpath + ")"); }
        s_beginPawn = pawn; s_beginGroup = gpath;
        return true;
    }
    if (group && pawn == PortSquad::Get().PossessedPawn() && NetManager::Get().IsClient()) { s_swapGroup = group; s_swapPawn = pawn; s_swapSinceMs = EngineBridge::NowMs(); }   // v0.21.59
    if (s_beginAnimLogs < 60) {
        ++s_beginAnimLogs;
        Log("EngineBridge: " + eb.NameWithNumber(pawn) + ".BeginAnimControl(" + gpath + ") while it is already in a matinee" +
            (s_beginPawn == pawn ? " (from " + s_beginGroup + ")" : std::string("")) + ": skipped (its first one keeps the anim sets it backed up)");
    }
    return false;
}
// v0.21.143 (J4, me1-qa 001833): the game's wheel step (SFXGameModeDefault.NextWeapon / PrevWeapon) takes GetPrimaryWeaponIndex +-1,
// and that index is SFXPawn_Player's only (SFXGame.txt #26485): for a squadmate we play it is -1, so the step always aims at slot 0
// (next) or 3 (prev), whatever is in hand. On a wheel step (Hooks::LastWheel, the game window's WM_MOUSEWHEEL; the probe's
// `holster prev|next` too) the switch it made is pointed at the next / previous filled quick slot from the one that was in hand:
// the pending switch's target (a weapon out) or, holstered, the slot itself (ChangeToQuickSlot).
void WheelStepTick(UObject* pawn) {
    EngineBridge& eb = EngineBridge::Get();
    static unsigned long long s_usedMs = 0;
    static int s_lastCur = -1;
    static UObject* s_pawn = nullptr;
    if (!pawn || !eb.IsLiveObject(pawn) || !eb.IsA(pawn, "BioPawn")) return;
    UObject* beh = Field<UObject*>(pawn, BioPawn_Behavior);
    if (!beh || !eb.IsLiveObject(beh) || !eb.IsA(beh, "BioPawnBehavior")) return;
    UObject* equip = Field<UObject*>(beh, PawnBehavior_Equipment);
    if (!equip || !eb.IsLiveObject(equip) || !eb.IsA(equip, "BioEquipment")) return;
    const int cur = Field<uint8_t>(equip, Equipment_QuickSlotCurrent);
    if (pawn != s_pawn) { s_pawn = pawn; s_lastCur = cur; }
    const int before = s_lastCur;
    s_lastCur = cur;
    if (eb.IsA(pawn, "SFXPawn_Player")) return;   // the game's own index works for Shepard
    unsigned long long wms = 0;
    const int dir = Hooks::LastWheel(wms);
    if (dir == 0 || wms == s_usedMs || GetTickCount64() - wms > 600) return;
    UObject* act = Field<UObject*>(beh, Behavior_CurrentModalActive);
    const bool switching = act && eb.IsLiveObject(act) && eb.IsA(act, "BioActiveSelectWeapon");
    if (!switching && cur == before) return;   // the step hasn't acted yet
    s_usedMs = wms;
    if (before < 0 || before > 3) return;
    auto usable = [&](int slot) {
        UObject* w = Field<UObject*>(equip, Equipment_QuickSlots + 8 * static_cast<size_t>(slot));
        return w && eb.IsLiveObject(w) && !eb.IsPendingKill(w) && eb.IsA(w, "BioWeaponRanged");
    };
    int pick = -1;
    for (int step = 1; step < 4 && pick < 0; ++step) { const int s = (before + (dir < 0 ? 4 - step : step)) % 4; if (usable(s)) pick = s; }
    if (pick < 0) return;
    if (switching) {
        uint8_t& to = Field<uint8_t>(act, ActiveSelectWeapon_SwitchTo);
        if (to == pick) return;
        Log("EngineBridge: " + eb.NameWithNumber(pawn) + "'s wheel step (" + (dir < 0 ? "prev" : "next") + ") from quick slot " + std::to_string(before) +
            " aimed at " + std::to_string(to) + " (the game's index is Shepard's only): switched to " + std::to_string(pick));
        to = static_cast<uint8_t>(pick);
    } else if (cur != pick) {
        UObject* ii = Field<UObject*>(beh, PawnBehavior_ItemInterface);
        if (!ii || !eb.IsA(ii, "BioPawnItemInterface")) return;
        Parms::ChangeQuickSlot c{ static_cast<uint8_t>(pick) };
        const bool ok = eb.Call(ii, "ChangeToQuickSlot", "BioPawnItemInterface", &c);
        s_lastCur = pick;
        Log("EngineBridge: " + eb.NameWithNumber(pawn) + "'s wheel step (" + (dir < 0 ? "prev" : "next") + ", holstered) from quick slot " +
            std::to_string(before) + " went to " + std::to_string(cur) + ": quick slot " + std::to_string(pick) + (ok ? "" : " (ChangeToQuickSlot FAILED)"));
    }
}
bool HolsterSwitchSafe(UObject* pawn) {
    EngineBridge& eb = EngineBridge::Get();
    if (!eb.IsLiveObject(pawn) || !eb.IsA(pawn, "BioPawn")) return true;
    UObject* beh = Field<UObject*>(pawn, BioPawn_Behavior);
    if (!beh || !eb.IsLiveObject(beh)) return true;
    UObject* act = Field<UObject*>(beh, Behavior_CurrentModalActive);
    if (!act || !eb.IsLiveObject(act) || !eb.IsA(act, "BioActiveSelectWeapon")) return true;   // the script only warns then
    UObject* equip = Field<UObject*>(act, ActiveSelectWeapon_Equipment);
    uint8_t& to = Field<uint8_t>(act, ActiveSelectWeapon_SwitchTo);
    auto usable = [&](int slot) {
        if (!equip || slot < 0 || slot >= 4) return false;
        UObject* w = Field<UObject*>(equip, Equipment_QuickSlots + 8 * static_cast<size_t>(slot));
        return w && eb.IsLiveObject(w) && !eb.IsPendingKill(w) && eb.IsA(w, "BioWeaponRanged");
    };
    if (usable(to)) return true;
    int pick = -1;
    // v0.21.6 (session 13 Nov B4: a squadmate's scroll wheel and power-menu switches aimed at slot 0 and came back to the same gun,
    // 70 times on the host): with a weapon out, a switch to an empty slot goes to the next filled slot after the one in hand (a
    // cycle); with none out (a draw), to the one in hand as before
    const int cur = equip ? Field<uint8_t>(equip, Equipment_QuickSlotCurrent) : -1;
    // v0.21.32 (the 17 Nov session's B4: the scroll still went back to the first weapon, the log saying "switched to slot 2 (the one in
    // hand)" again): the quick-slot active flag was clear for the squadmate we play with a gun out, so this counted as a draw. A ranged
    // weapon in the pawn's hands counts as drawn too
    UObject* inHand = Field<UObject*>(pawn, Pawn_Weapon);
    const bool held = inHand && eb.IsLiveObject(inHand) && eb.IsA(inHand, "BioWeaponRanged");
    const bool drawn = equip && ((Field<uint32_t>(equip, Equipment_Flags) & Equipment_bQuickSlotActive) != 0 || held);
    // v0.21.140 (the 25 Nov session's J4: "the scroll doesn't wrap round the weapon list"): the game's PrevWeapon wraps from slot 0
    // to 3 (SFXGameModeDefault, SFXGame script), but an empty slot was then cycled forward from the one in hand, so scrolling back
    // from the first weapon gave the second. Now the cycle keeps the switch's direction: a switch to the slot just before the
    // one in hand searches backwards from there, any other forwards from the slot it aimed at.
    if (drawn && cur >= 0 && cur < 4 && to < 4) {
        const int dir = to == (cur + 3) % 4 ? 3 : 1;   // +3 mod 4 = one back
        for (int step = 0; step < 4 && pick < 0; ++step) {
            const int s = (to + dir * step) % 4;
            if (s != cur && usable(s)) pick = s;
        }
    }
    if (drawn && cur >= 0 && cur < 4)
        for (int step = 1; step < 4 && pick < 0; ++step) if (usable((cur + step) % 4)) pick = (cur + step) % 4;
    if (pick < 0 && usable(cur)) pick = cur;
    for (int k = 0; k < 4 && pick < 0; ++k) if (usable(k)) pick = k;
    const uint8_t was = to;
    if (pick >= 0) to = static_cast<uint8_t>(pick);
    QuickSlotCurrentSafe(pawn, "at a weapon switch");   // v0.21.52
    if (s_switchFixLogs < 40) {
        ++s_switchFixLogs;
        Log("EngineBridge: " + eb.NameWithNumber(pawn) + "'s weapon switch aimed at quick slot " + std::to_string(was) + ", which holds no ranged weapon" +
            (drawn ? std::string(" (a weapon out)") : std::string(" (none out: a draw)")) +
            (pick >= 0 ? "; switched to slot " + std::to_string(pick) + (pick != cur ? " (the next filled one after " + std::to_string(cur) + ")" : std::string(" (the one in hand)")) +
                         " instead (the game's FadeOutHolsterAnim would crash)"
                       : std::string(equip ? "; no slot holds one: FadeOutHolsterAnim skipped" : "; no equipment: FadeOutHolsterAnim skipped")) +
            "; calls in progress: " + PeChain() + "; its controller " + (Field<UObject*>(pawn, Pawn_Controller) ? eb.NameWithNumber(Field<UObject*>(pawn, Pawn_Controller)) : std::string("none")));
    }
    return pick >= 0;
}
} // namespace

// v0.20.107 (D2, the Mako gunner seat; probe `mako aim ... split`): 001083/001084 showed the Mako's turret aims natively along the
// driver's controller rotation, and the camera follows that rotation too. While g_pc is set, the controller holds the host's own
// rotation during PlayerTick (the mouse lands there) and each Camera.UpdateCamera (the host's view), and the gunner's aim at all
// other times (the vehicle's tick: the turret and its shots). Game thread only.
// v0.20.108 (001085: with the host's rotation in both, the turret kept the host's aim): g_camOnly runs PlayerTick with the gunner's
// rotation (the mouse's turn this frame is moved over to the host's own) and gives only UpdateCamera the host's.
namespace MakoSplit {
std::atomic<UObject*> g_pc{ nullptr };
FRotator g_host, g_gunner;
bool g_camOnly = false;
// v0.20.109 (D2, the user's option B, 10 Nov ~22:58: decouple the host's camera from the turret): `mako vpwatch <frames>` logs
// every GetPlayerViewPoint on our controller (a script event, so native callers reach ProcessEvent) with its native callers
// (exe RVAs) and the enclosing script call, to find a call site that is the turret's aim rather than the renderer's view.
std::atomic<int> g_vpFrames{ 0 };
std::atomic<uint32_t> g_vpName{ 0xFFFFFFFFu };
int g_vpFrame = 0, g_vpCalls = 0;
// v0.20.110 (001087, D2-5): every frame the turret's native aim (exe+b4c4bd, reached through exe+307173, the same path our
// SetDesiredTurretAimPoint call took) and, after a cannon shot, its fire aim (exe+b43161) read GetPlayerViewPoint (the thunk
// returns to exe+2baae9); the renderer's and camera's calls come from other sites. While g_viewPc is set, only those two get
// the gunner's view (its rotation, and the host's camera location turned about the vehicle by the yaw difference).
// The addresses are MassEffect1.exe 2.0.0.48602's (the only version the mod runs on).
std::atomic<UObject*> g_viewPc{ nullptr };
FVector g_vehLoc;
int g_viewTurret = 0, g_viewCannon = 0, g_viewOther = 0;
// v0.20.111 (001089, D2-7: the shots still went to the reticle): every bullet and shell asks BioWeaponRanged.GetAdjustedAim(StartFireLoc)
// (SFXGame.txt #10693; native callers reach ProcessEvent). For the Mako's own weapons its ReturnValue (+0x0C) becomes the rotation
// from StartFireLoc (+0x00) to the gunner's aim point (no aim error).
std::atomic<uint32_t> g_adjAimName{ 0xFFFFFFFFu };
UObject* g_weapons[4] = {};
FVector g_aimPoint;
int g_viewShots = 0;
int g_shotsBy[4] = {};   // ME1 v0.21.2 (DECISIONS 2683d765 item 2): the shots counted above, per weapon (g_weapons index)
// v0.20.113 (D2, the gunner seat; MakoGunnerLE1.cpp): the Mako's guns fire from Controller.bFire and BioPlayerController.bFireCannon,
// read in BioVehicleBase.Tick (SFXGame.txt; a script event, so it reaches ProcessEvent). Around g_fireVeh's Tick, g_firePc's bits are
// the gunner's (mode 1, the host: it only drives) or zero (mode 2, a client: its copy of the host's Mako never fires), and the
// controller's own bits are put back after it, so its held keys are still known.
std::atomic<uint32_t> g_tickName{ 0xFFFFFFFFu };
UObject* g_fireVeh = nullptr;
UObject* g_firePc = nullptr;
int g_fireMode = 0;
uint8_t g_fireBits = 0;
int g_fireTicks = 0;
// v0.21.94 (G9): a client on foot: its copy of the host's Mako fires the host's keys (MakoGunnerLE1::ClientFootFire), and the
// shots of g_weapons go to g_aimPoint without a view PC (the copy has no player controller then)
bool g_footAim = false;
}

namespace {
constexpr uintptr_t kVpThunkRet = 0x2baae9, kVpAimHelperRet = 0x307173, kTurretAimRet = 0xb4c4bd, kCannonAimRet = 0xb43161;

// 1 = the turret's aim, 2 = the cannon's fire aim, 0 = anything else (the renderer, the camera, the HUD)
int ViewPointCaller() {
    static uintptr_t s_base = reinterpret_cast<uintptr_t>(GetModuleHandleW(nullptr));
    void* frames[8] = {};
    const USHORT n = CaptureStackBackTrace(0, 8, frames, nullptr);
    for (USHORT i = 0; i + 1 < n; ++i) {
        if (reinterpret_cast<uintptr_t>(frames[i]) - s_base != kVpThunkRet) continue;
        const uintptr_t a1 = reinterpret_cast<uintptr_t>(frames[i + 1]) - s_base;
        const uintptr_t a2 = i + 2 < n ? reinterpret_cast<uintptr_t>(frames[i + 2]) - s_base : 0;
        if (a1 == kVpAimHelperRet && a2 == kTurretAimRet) return 1;
        if (a1 == kCannonAimRet) return 2;
        return 0;
    }
    return 0;
}

void GiveGunnerView(void* parms) {
    auto* loc = static_cast<float*>(parms);
    auto* rot = reinterpret_cast<int32_t*>(static_cast<uint8_t*>(parms) + 0x0C);
    const double d = static_cast<int16_t>((MakoSplit::g_gunner.Yaw - rot[1]) & 0xFFFF) * (3.14159265358979 / 32768.0);
    const double dx = loc[0] - MakoSplit::g_vehLoc.X, dy = loc[1] - MakoSplit::g_vehLoc.Y;
    loc[0] = MakoSplit::g_vehLoc.X + static_cast<float>(dx * std::cos(d) - dy * std::sin(d));
    loc[1] = MakoSplit::g_vehLoc.Y + static_cast<float>(dx * std::sin(d) + dy * std::cos(d));
    rot[0] = MakoSplit::g_gunner.Pitch;
    rot[1] = MakoSplit::g_gunner.Yaw;
}
} // namespace

namespace {
void LogViewPointCall(UObject* object, const void* parms) {
    if (MakoSplit::g_vpCalls >= 200) return;   // a cap on the lines
    static uintptr_t s_base = 0, s_size = 0;
    if (!s_base) {
        s_base = reinterpret_cast<uintptr_t>(GetModuleHandleW(nullptr));
        const auto* dos = reinterpret_cast<const IMAGE_DOS_HEADER*>(s_base);
        const auto* nt = reinterpret_cast<const IMAGE_NT_HEADERS*>(s_base + dos->e_lfanew);
        s_size = nt->OptionalHeader.SizeOfImage;
    }
    void* frames[12] = {};
    const USHORT n = CaptureStackBackTrace(1, 12, frames, nullptr);
    std::string trace;
    for (USHORT i = 0; i < n; ++i) {
        const uintptr_t a = reinterpret_cast<uintptr_t>(frames[i]);
        char b[32];
        if (a >= s_base && a < s_base + s_size) snprintf(b, sizeof b, " exe+%llx", static_cast<unsigned long long>(a - s_base));
        else snprintf(b, sizeof b, " %llx", static_cast<unsigned long long>(a));
        trace += b;
    }
    EngineBridge& eb = EngineBridge::Get();
    std::string parent = "none";
    if (s_peDepth > 0 && s_peDepth <= kPeStack) {
        const PeCall& c = s_peStack[s_peDepth - 1];
        if (c.fn && c.obj) parent = std::string(eb.Name(eb.ClassOf(c.obj))) + "." + eb.Name(c.fn);
    }
    const auto* loc = static_cast<const float*>(parms);
    const auto* rot = reinterpret_cast<const int32_t*>(static_cast<const uint8_t*>(parms) + 0x0C);
    char head[200];
    snprintf(head, sizeof head, "Probe: mako vpwatch: frame %d call %d on %s: out (%.0f, %.0f, %.0f) rot (%d, %d); in script %s (depth %d); callers",
             MakoSplit::g_vpFrame, ++MakoSplit::g_vpCalls, eb.NameWithNumber(object).c_str(), loc[0], loc[1], loc[2], rot[0], rot[1],
             parent.c_str(), s_peDepth);
    Log(head + trace);
}
} // namespace

std::string ScriptNowLE1() {   // v0.21.195 (StanceTraceLE1.cpp): the innermost ProcessEvent running now
    if (s_peDepth <= 0 || s_peDepth > kPeStack) return "none";
    const PeCall& c = s_peStack[s_peDepth - 1];
    EngineBridge& eb = EngineBridge::Get();
    return c.fn && c.obj ? std::string(eb.Name(eb.ClassOf(c.obj))) + "." + eb.Name(c.fn) + " on " + eb.NameWithNumber(c.obj) : std::string("none");
}

namespace EngineHook {
void GameDetour(UObject* object, UFunction* function, void* parms, void* result) {
    if (function && object) {
        const FNameRaw fname = Field<FNameRaw>(function, Object_Name);
        UObject* splitPc = MakoSplit::g_pc.load(std::memory_order_relaxed);
        const bool playerTick = IsPlayerTick(function, fname);
        if (playerTick) {
            float dt = parms ? *reinterpret_cast<float*>(parms) : 0.016f;
            if (!s_peThread) { s_peThread = GetCurrentThreadId(); CrashDump::SetReportExtra(&PeReport); }
            ConvEndGuardRestore("the next tick");   // v0.21.6
            EngineBridge::Get().OnPlayerTick(object, dt);
            PlayerGroupSwapTick();   // v0.21.59
            // v0.21.124 (the P3 crash above): our own pawn's and our Shepard copy's pending weapon switch never aims at an empty slot,
            // whatever native path finishes it
            if (APawn* own = EngineBridge::Get().PlayerPawn()) { WheelStepTick(own); HolsterSwitchSafe(own); }   // v0.21.143: the wheel first
            if (APawn* shep = PortSquad::Get().LocalShepard(); shep && shep != EngineBridge::Get().PlayerPawn()) HolsterSwitchSafe(shep);
            FireMuteRefresh();   // v0.21.233
            splitPc = MakoSplit::g_pc.load(std::memory_order_relaxed);   // the probe may have started or stopped it just now
        }
        // v0.20.107: the host's own rotation in for its input and its camera, the gunner's back out after
        const bool split = splitPc && ((playerTick && object == splitPc) ||
                                       (fname.Number == 0 && fname.Index == PortHooks::g_updateCameraName.load(std::memory_order_relaxed)));
        if (split) Field<FRotator>(splitPc, Actor_Rotation) = (playerTick && MakoSplit::g_camOnly) ? MakoSplit::g_gunner : MakoSplit::g_host;
        ObserveForProbes(object, function);
        if (fname.Number == 0 && (fname.Index == s_setupMainMenuName.load(std::memory_order_relaxed) || fname.Index == s_profileLoadedName.load(std::memory_order_relaxed)))
            NoteProfileEvent(object, fname.Index == s_setupMainMenuName.load(std::memory_order_relaxed));   // v0.21.165
        if (fname.Number == 0 && fname.Index == s_outOfBoundsName.load(std::memory_order_relaxed) && RefuseShepardOutOfBounds(object)) return;   // v0.21.393
        if (fname.Number == 0 && fname.Index == s_spawnGameOverName.load(std::memory_order_relaxed) && NetManager::Get().IsClient() &&
            EngineBridge::Get().IsA(object, "BioSPGame")) { ClientGameOverSkipped(object); return; }   // v0.21.251
        if (fname.Number == 0 && fname.Index == s_spawnGameOverName.load(std::memory_order_relaxed) && NetManager::Get().IsHost() &&
            EngineBridge::Get().IsA(object, "BioSPGame")) HostGameOverSpawned();   // v0.21.271
        if (fname.Number == 0 && fname.Index == PortHooks::g_onImpactName.load(std::memory_order_relaxed) && NetManager::Get().IsClient() &&
            ClientVehicleImpact(object, parms)) return;   // v0.21.257
        if (fname.Number == 0 && fname.Index == PortHooks::g_activatedName.load(std::memory_order_relaxed) && NetManager::Get().IsClient() &&
            EngineBridge::Get().IsA(object, "BioSeqAct_EndGame")) { ClientEndGameOpSkipped(object); return; }   // v0.21.260
        // v0.20.57 (ME1 review O1): a client's store buy or sell waits for the host (StoreLE1)
        if (parms && fname.Number == 0 && fname.Index == PortHooks::g_handleEventName.load(std::memory_order_relaxed) &&
            StoreLE1::g_shopClass && Field<const void*>(object, Object_Class) == StoreLE1::g_shopClass &&
            !StoreLE1::AllowShopEvent(object, *static_cast<const uint8_t*>(parms))) return;
        if (fname.Number == 0 && fname.Index == s_fadeHolsterName.load(std::memory_order_relaxed) && !HolsterSwitchSafe(object)) return;   // v0.20.87
        if (fname.Number == 0 && fname.Index == s_beginAnimName.load(std::memory_order_relaxed) && !BeginAnimControlAllowed(object, parms)) return;   // v0.21.56 (F2)
        if (fname.Number == 0 && fname.Index == s_showMenuGuiName.load(std::memory_order_relaxed))   // v0.21.52 (J1's +0x9e6e36)
            QuickSlotCurrentSafe(EngineBridge::Get().PlayerPawn(), "the menu opens");
        if (fname.Number == 0 && fname.Index == s_showShopGuiName.load(std::memory_order_relaxed)) StoreLE1::BeforeShowShop(object);   // v0.21.60
        if (fname.Number == 0 && (fname.Index == s_touchName.load(std::memory_order_relaxed) || fname.Index == s_untouchName.load(std::memory_order_relaxed)) &&
            !StreamTouchAllowed(object, fname, parms)) return;   // v0.21.11
        // v0.21.2 (DECISIONS 2683d765 item 5): a client's "sell all junk" goes through the host (StoreLE1)
        if (fname.Number == 0 && fname.Index == s_sellAllJunkName.load(std::memory_order_relaxed) && StoreLE1::g_shopClass &&
            Field<const void*>(object, Object_Class) == StoreLE1::g_shopClass && !StoreLE1::AllowSellAllJunk(object)) return;
        // v0.20.94 (001025): a client's command-menu pick of its own squadmate's power is asked of the host (CommandMenuLE1)
        if (parms && fname.Number == 0 && fname.Index == PortHooks::g_handleEventName.load(std::memory_order_relaxed) &&
            CommandMenuLE1::g_hudClass && (Field<const void*>(object, Object_Class) == CommandMenuLE1::g_hudClass ||
                                           Field<const void*>(object, Object_Class) == CommandMenuLE1::g_pcHudClass) &&
            !CommandMenuLE1::AllowHudEvent(object, parms)) return;
        // v0.21.236 (H1, diagnostic): the galaxy map panel's commands (Land, Zoom Out, Scan...) logged
        if (parms && fname.Number == 0 && fname.Index == PortHooks::g_handleEventName.load(std::memory_order_relaxed) &&
            Field<void*>(object, Object_Class) == GalaxyLE1::g_handlerClass.load(std::memory_order_relaxed)) GalaxyLE1::NoteHandleEvent(object, parms);
        if (!PortHooks::Allow(object, fname, parms)) return;   // v0.19.0: a client's own wheel pick (the host picks)
        // v0.20.120 (galaxy-map control R5): the galaxy map's travel/land confirm (logged; later a client's goes to the host)
        if (parms && fname.Number == 0 && fname.Index == GalaxyLE1::g_travelConfirmName.load(std::memory_order_relaxed) &&
            !GalaxyLE1::OnTravelConfirm(object, parms)) return;
        // v0.20.126: a client's Land press on its own galaxy map (the landing is the host's)
        if (parms && fname.Number == 0 && fname.Index == GalaxyLE1::g_handleInputName.load(std::memory_order_relaxed) &&
            Field<void*>(object, Object_Class) == GalaxyLE1::g_handlerClass.load(std::memory_order_relaxed) && !GalaxyLE1::OnHandleInput(object, parms)) return;
        // v0.20.125: a client's own galaxy-map planet ops (its reward skipped; a pilot's survey asked of the host)
        if (fname.Number == 0 && fname.Index == PortHooks::g_activatedName.load(std::memory_order_relaxed)) {
            void* cls = Field<void*>(object, Object_Class);
            if (cls && (cls == GalaxyLE1::g_evtClass.load(std::memory_order_relaxed) || cls == GalaxyLE1::g_pmClass.load(std::memory_order_relaxed) ||
                        cls == GalaxyLE1::g_areaClass.load(std::memory_order_relaxed) || cls == GalaxyLE1::g_msgClass.load(std::memory_order_relaxed)) &&
                !GalaxyLE1::OnActivated(object, cls)) return;
        }
        const bool track = s_peThread && GetCurrentThreadId() == s_peThread;
        // v0.20.113 (D2): the gunner's fire bits (or none) for the Mako's Tick, the controller's own back after it
        UObject* firePc = nullptr;
        uint8_t ownGun = 0, ownCannon = 0;
        if (MakoSplit::g_fireMode && object == MakoSplit::g_fireVeh && fname.Number == 0 &&
            fname.Index == MakoSplit::g_tickName.load(std::memory_order_relaxed) && track && MakoSplit::g_firePc &&
            MakoSplit::g_firePc == EngineBridge::Get().PC()) {
            firePc = MakoSplit::g_firePc;
            ownGun = Field<uint8_t>(firePc, Controller_bFire);
            ownCannon = Field<uint8_t>(firePc, BioPC_FireCannon);
            // v0.21.4: mode 3 = a seated gunner's client: its own copy fires its own keys (the look; reports held, MakoGunnerLE1)
            const uint8_t bits = (MakoSplit::g_fireMode == 1 || MakoSplit::g_fireMode == 3) ? MakoSplit::g_fireBits : 0;
            Field<uint8_t>(firePc, Controller_bFire) = (bits & kMakoFireGun) ? 1 : 0;
            Field<uint8_t>(firePc, BioPC_FireCannon) = (bits & kMakoFireCannon) ? 1 : 0;
            if (MakoSplit::g_fireMode == 1 && bits) ++MakoSplit::g_fireTicks;
        }
        if (parms && track && fname.Number == 0 && fname.Index == s_possessName.load(std::memory_order_relaxed) && object == EngineBridge::Get().PC() &&
            s_possessLogs < 40) {
            ++s_possessLogs;
            EngineBridge& eb = EngineBridge::Get();
            UObject* to = *static_cast<UObject* const*>(parms);
            std::string callers;
            for (int i = std::min(s_peDepth, kPeStack) - 1, k = 0; i >= 0 && k < 6; --i, ++k) {
                const PeCall& c = s_peStack[i];
                if (c.fn && c.obj) callers += std::string(k ? " < " : "") + eb.Name(eb.ClassOf(c.obj)) + "." + eb.Name(c.fn) + " on " + eb.NameWithNumber(c.obj);
            }
            Log("EngineBridge: our PlayerController.Possess(" + (to && eb.IsLiveObject(to) ? eb.NameWithNumber(to) : std::string("?")) + ") from " +
                (callers.empty() ? std::string("native code (no script caller)") : callers) + "; we drive " +
                (eb.PlayerPawn() ? eb.NameWithNumber(eb.PlayerPawn()) : std::string("nobody")) + " now");
        }
        // v0.21.233: a pawn that still names our PC sees our fire let go during its own BioPawn.Tick (FireMuteRefresh above)
        if (!firePc && s_fireMuteCount && track && fname.Number == 0 && fname.Index == s_pawnTickName.load(std::memory_order_relaxed) &&
            s_fireMutePc && s_fireMutePc == EngineBridge::Get().PC()) {
            if (const int k = FireMuteIndex(object); k >= 0) {
                firePc = s_fireMutePc;
                ownGun = Field<uint8_t>(firePc, Controller_bFire);
                ownCannon = Field<uint8_t>(firePc, BioPC_FireCannon);
                if (ownGun) ++s_fireMuteHeld[k];
                Field<uint8_t>(firePc, Controller_bFire) = 0;
            }
        }
        if (track) {
            if (s_peDepth < kPeStack) s_peStack[s_peDepth] = PeCall{ object, function };
            ++s_peDepth;
            s_peRing[s_peRingPos++ % kPeRing] = PeCall{ object, function };
        }
        g_origProcessEvent(object, function, parms, result);
        if (track && s_peDepth > 0) --s_peDepth;
        // v0.21.331 (002357: Tali, dead at the host, was up on the client before the host's revive, 'Resurrect refused here'): log only, when
        // the engine gets a whole squad up in a session, and whom the host still has down then
        if (fname.Number == 0 && fname.Index == s_resurrectName.load(std::memory_order_relaxed) && GetCurrentThreadId() == s_peThread &&
            NetManager::Get().IsActive() && EngineBridge::Get().IsA(object, "BioBaseSquad")) {
            static int s_logs = 0;
            if (s_logs < 40 && ++s_logs) {
                EngineBridge& eb = EngineBridge::Get();
                std::string who;
                for (APawn* p : PortGame::SquadMembers())
                    who += (who.empty() ? "" : ", ") + eb.NameWithNumber(p) + (eb.IsDownOrDead(p) ? " down" : " up") + (PortCombat::Get().HostSaysDead(p) ? " (the host has it down)" : "");
                Log("EngineBridge: the engine ran " + eb.NameWithNumber(object) + ".Resurrect here: " + (who.empty() ? std::string("no members") : who));
            }
        }
        // v0.21.330 (003838, 003864: a late joiner's Saren carried our 1-HP floor, so each hit at 60 % or less met the Joker scene's
        // condition, IsMin1Health; the host's had lost its own when the scene ended): Kismet's question about a copy gets the host's
        // answer. The damage code asks from script to script, which never comes here, so the floor still holds
        if (parms && fname.Number == 0 && fname.Index == s_isMin1Name.load(std::memory_order_relaxed) && GetCurrentThreadId() == s_peThread &&
            NetManager::Get().IsClient()) {
            bool host = false;
            uint32_t& ret = *static_cast<uint32_t*>(parms);
            if (PortCombat::Get().HostMin1Health(object, host) && (ret != 0) != host) {
                static int s_logs = 0;
                if (s_logs < 20 && ++s_logs)
                    Log("EngineBridge: IsMin1Health of " + EngineBridge::Get().NameWithNumber(object) + " asked here: " + (host ? "yes" : "no") + ", as at the host (ours says " + (ret ? "yes" : "no") + ")");
                ret = host ? 1u : 0u;
            }
        }
        // v0.21.6 (+0xc856f6, five client crashes 13 Nov): the squad walk after ClearPathHistory casts each member's Controller
        if (track && fname.Number == 0 && fname.Index == s_clearPathName.load(std::memory_order_relaxed)) ConvEndGuardArm(object);
        // v0.21.244 (15 Dec people session note 1): a streaming trigger's touch that ran may have asked a player's body's room away;
        // asked back before the engine's streaming update unloads it (PortSquad::KeepBodyLevelsNow)
        if (track && fname.Number == 0 && (fname.Index == s_touchName.load(std::memory_order_relaxed) || fname.Index == s_untouchName.load(std::memory_order_relaxed)))
            if (void* sc = s_triggerStreamClass.load(std::memory_order_relaxed); sc && EngineBridge::Get().IsA(object, static_cast<const UClass*>(sc)))
                PortSquad::Get().KeepBodyLevelsNow("a streaming trigger's touch");
        if (firePc) { Field<uint8_t>(firePc, Controller_bFire) = ownGun; Field<uint8_t>(firePc, BioPC_FireCannon) = ownCannon; }
        if (UObject* vpc = MakoSplit::g_viewPc.load(std::memory_order_relaxed); vpc && object == vpc && parms && fname.Number == 0 &&
            fname.Index == MakoSplit::g_vpName.load(std::memory_order_relaxed) && GetCurrentThreadId() == s_peThread) {
            const int who = ViewPointCaller();   // v0.20.110: the turret's and the cannon's reads get the gunner's view
            if (who == 1) { ++MakoSplit::g_viewTurret; GiveGunnerView(parms); }
            else if (who == 2) { ++MakoSplit::g_viewCannon; GiveGunnerView(parms); }
            else ++MakoSplit::g_viewOther;
        }
        if (parms && (MakoSplit::g_viewPc.load(std::memory_order_relaxed) || MakoSplit::g_footAim) && fname.Number == 0 &&
            fname.Index == MakoSplit::g_adjAimName.load(std::memory_order_relaxed) && GetCurrentThreadId() == s_peThread) {
            bool ours = false;   // v0.20.111: one of the Mako's weapons (the probe lists them each tick)
            int which = -1;
            for (int k = 0; k < 4; ++k) if (MakoSplit::g_weapons[k] && MakoSplit::g_weapons[k] == object) { ours = true; which = k; }
            if (ours) {
                const auto* start = static_cast<const float*>(parms);
                auto* ret = reinterpret_cast<int32_t*>(static_cast<uint8_t*>(parms) + 0x0C);
                const double dx = MakoSplit::g_aimPoint.X - start[0], dy = MakoSplit::g_aimPoint.Y - start[1], dz = MakoSplit::g_aimPoint.Z - start[2];
                ret[0] = static_cast<int32_t>(std::atan2(dz, std::sqrt(dx * dx + dy * dy)) * (32768.0 / 3.14159265358979)) & 0xFFFF;
                ret[1] = static_cast<int32_t>(std::atan2(dy, dx) * (32768.0 / 3.14159265358979)) & 0xFFFF;
                ret[2] = 0;
                ++MakoSplit::g_viewShots;
                if (which >= 0) ++MakoSplit::g_shotsBy[which];
            }
        }
        if (MakoSplit::g_vpFrames.load(std::memory_order_relaxed) > 0) {   // v0.20.109: the probe's view-point watch
            if (playerTick && object == EngineBridge::Get().PC()) {
                ++MakoSplit::g_vpFrame;
                if (MakoSplit::g_vpFrames.fetch_sub(1) == 1) Log("Probe: mako vpwatch: done (" + std::to_string(MakoSplit::g_vpCalls) + " calls)");
            } else if (parms && fname.Number == 0 && fname.Index == MakoSplit::g_vpName.load(std::memory_order_relaxed) &&
                       GetCurrentThreadId() == s_peThread) {
                LogViewPointCall(object, parms);
            }
        }
        if (split && MakoSplit::g_pc.load(std::memory_order_relaxed) == splitPc) {
            if (playerTick && MakoSplit::g_camOnly) {   // v0.20.108: the turn the tick made to the gunner's rotation goes to the host's
                const FRotator now = Field<FRotator>(splitPc, Actor_Rotation);
                MakoSplit::g_host.Yaw = (MakoSplit::g_host.Yaw + static_cast<int16_t>(now.Yaw - MakoSplit::g_gunner.Yaw)) & 0xFFFF;
                MakoSplit::g_host.Pitch = (MakoSplit::g_host.Pitch + static_cast<int16_t>(now.Pitch - MakoSplit::g_gunner.Pitch)) & 0xFFFF;
            } else if (playerTick) {
                MakoSplit::g_host = Field<FRotator>(splitPc, Actor_Rotation);   // the mouse's turn this frame
            }
            Field<FRotator>(splitPc, Actor_Rotation) = MakoSplit::g_gunner;
        }
        PortHooks::After(object, fname, parms);                        // v0.19.11: the host's cutscene camera on a client
        if (playerTick && track && object == EngineBridge::Get().PC()) CoverLE1::AfterPlayerTick();   // v0.21.118 (D5): after PlayerMove
        return;
    }
    g_origProcessEvent(object, function, parms, result);
}
} // namespace EngineHook

void EngineBridge::RefreshGameHooks() {
    // v0.19.0: the names and classes the detour compares (resolved once on the game thread; names never move).
    static bool s_classesDone = false;
    static double s_nextTryMs = 0;
    if (s_classesDone && PortHooks::g_handleEventName.load() != 0xFFFFFFFFu && PortHooks::g_selectResponseName.load() != 0xFFFFFFFFu &&
        PortHooks::g_activatedName.load() != 0xFFFFFFFFu && PortHooks::g_updateCameraName.load() != 0xFFFFFFFFu &&
        PortHooks::g_sfUpdateName.load() != 0xFFFFFFFFu && s_fadeHolsterName.load() != 0xFFFFFFFFu && s_showMenuGuiName.load() != 0xFFFFFFFFu && s_showShopGuiName.load() != 0xFFFFFFFFu && s_beginAnimName.load() != 0xFFFFFFFFu && s_sellAllJunkName.load() != 0xFFFFFFFFu && s_pawnTickName.load() != 0xFFFFFFFFu && s_possessName.load() != 0xFFFFFFFFu &&
        GalaxyLE1::g_travelConfirmName.load() != 0xFFFFFFFFu && s_clearPathName.load() != 0xFFFFFFFFu && s_touchName.load() != 0xFFFFFFFFu && s_isMin1Name.load() != 0xFFFFFFFFu && s_resurrectName.load() != 0xFFFFFFFFu &&
        s_triggerStreamClass.load() != nullptr && s_setupMainMenuName.load() != 0xFFFFFFFFu && s_profileLoadedName.load() != 0xFFFFFFFFu &&
        s_spawnGameOverName.load() != 0xFFFFFFFFu && s_outOfBoundsName.load() != 0xFFFFFFFFu) return;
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
    if (PortHooks::g_sfUpdateName.load() == 0xFFFFFFFFu) {   // v0.20.57 (review O4): the wheel handler's Update event
        FNameRaw n{};
        if (FindName("Update", n)) PortHooks::g_sfUpdateName.store(n.Index);
    }
    if (s_sellAllJunkName.load() == 0xFFFFFFFFu) {   // v0.21.2 (DECISIONS 2683d765 item 5)
        FNameRaw n{};
        if (FindName("SellAllJunk", n)) s_sellAllJunkName.store(n.Index);
    }
    if (s_clearPathName.load() == 0xFFFFFFFFu) {   // v0.21.6: the +0xc856f6 guard
        FNameRaw n{};
        if (FindName("ClearPathHistory", n)) s_clearPathName.store(n.Index);
    }
    if (s_touchName.load() == 0xFFFFFFFFu) {   // v0.21.11: the trigger-stream storm guard
        FNameRaw n{};
        if (FindName("Touch", n)) s_touchName.store(n.Index);
        if (FindName("UnTouch", n)) s_untouchName.store(n.Index);
    }
    if (!s_triggerStreamClass.load()) s_triggerStreamClass.store(FindClass("BioTriggerStream"));
    if (s_setupMainMenuName.load() == 0xFFFFFFFFu) {   // v0.21.165: the start screen passed
        FNameRaw n{};
        if (FindName("SetupMainMenu", n)) s_setupMainMenuName.store(n.Index);
    }
    if (s_profileLoadedName.load() == 0xFFFFFFFFu) {
        FNameRaw n{};
        if (FindName("NotifyProfileLoaded", n)) s_profileLoadedName.store(n.Index);
    }
    if (s_outOfBoundsName.load() == 0xFFFFFFFFu) {   // v0.21.393
        FNameRaw n{};
        if (FindName("OutsideWorldBounds", n)) {
            s_outOfBoundsName.store(n.Index);
            Log("EngineBridge: watching OutsideWorldBounds (a client's copy of the host's Shepard doesn't die of it)");
        }
    }
    if (s_spawnGameOverName.load() == 0xFFFFFFFFu) {   // v0.21.251
        FNameRaw n{};
        if (FindName("SpawnGameOverGUI", n)) s_spawnGameOverName.store(n.Index);
    }
    if (s_fadeHolsterName.load() == 0xFFFFFFFFu) {   // v0.20.87: the +0xbd82a5 guard
        FNameRaw n{};
        if (FindName("FadeOutHolsterAnim", n)) s_fadeHolsterName.store(n.Index);
    }
    if (s_showMenuGuiName.load() == 0xFFFFFFFFu) {   // v0.21.52
        FNameRaw n{};
        if (FindName("ShowMenuGui", n)) s_showMenuGuiName.store(n.Index);
    }
    if (s_showShopGuiName.load() == 0xFFFFFFFFu) {   // v0.21.60
        FNameRaw n{};
        if (FindName("ShowShopGui", n)) s_showShopGuiName.store(n.Index);
    }
    if (s_pawnTickName.load() == 0xFFFFFFFFu) {   // v0.21.233: the fire guard
        FNameRaw n{};
        if (FindName("Tick", n)) s_pawnTickName.store(n.Index);
    }
    if (s_resurrectName.load() == 0xFFFFFFFFu) {   // v0.21.331
        FNameRaw n{};
        if (FindName("Resurrect", n)) s_resurrectName.store(n.Index);
    }
    if (s_isMin1Name.load() == 0xFFFFFFFFu) {   // v0.21.330
        FNameRaw n{};
        if (FindName("IsMin1Health", n)) s_isMin1Name.store(n.Index);
    }
    if (s_possessName.load() == 0xFFFFFFFFu) {   // v0.21.240
        FNameRaw n{};
        if (FindName("Possess", n)) s_possessName.store(n.Index);
    }
    if (s_beginAnimName.load() == 0xFFFFFFFFu) {   // v0.21.56
        FNameRaw n{};
        if (FindName("BeginAnimControl", n)) s_beginAnimName.store(n.Index);
    }
    if (GalaxyLE1::g_travelConfirmName.load() == 0xFFFFFFFFu) {   // v0.20.120 (galaxy-map control R5)
        FNameRaw n{};
        if (FindName("TravelConfirm", n)) GalaxyLE1::g_travelConfirmName.store(n.Index);
    }
    if (PortHooks::g_updateCameraName.load() == 0xFFFFFFFFu) {   // v0.19.11 (Track 3 item 8)
        FNameRaw n{};
        if (FindName("UpdateCamera", n)) PortHooks::g_updateCameraName.store(n.Index);
    }
    if (!s_classesDone) {
        if (UClass* c = FindClass("BioSFHandler_Conversation")) {
            PortHooks::g_convHandlerClass.store(c);
            PortHooks::g_pcConvHandlerClass.store(FindClass("BioSFHandler_PCConversation"));   // ME2's wheel (none in ME1)
            StoreLE1::g_shopClass = FindClass("BioSFHandler_Shop");   // v0.20.57 (stores through the host)
            CommandMenuLE1::g_hudClass = FindClass("BioSFHandler_HUD");   // v0.20.94 (command-menu picks)
            // v0.20.95 (QA 001029): the PC's HUD is the subclass; its HandleEvent passes command 3 to Super script-to-script
            CommandMenuLE1::g_pcHudClass = FindClass("BioSFHandler_PCHUD");
            s_classesDone = true;
        }
    }
}

static UObject* PlayerSquadOf(EngineBridge& eb) {
    UObject* wi = eb.WorldInfo();
    return (wi && eb.IsA(wi, "BioWorldInfo")) ? Field<UObject*>(wi, BioWorldInfo_PlayerSquad) : nullptr;
}

// v0.19.0: "in a mission" for ME1 co-op = the player's squad has a second member here (missions, the Citadel). Members
// are BioSquadPlayer entries at stride 0x74 (TESTING.md ME1 Stage 1).
// A client that plays the only squadmate (Kaidan after Jenkins' death) is still in a mission: Shepard's copy is a BioPawn too
// and counts here (003830). ME2's check takes henchmen only, so it needed its own rule (LE2 v0.21.231).
bool EngineBridge::DetectInMission() {
    UObject* squad = PlayerSquadOf(*this);
    if (!squad) return false;
    auto& members = Field<TArray<uint8_t>>(squad, BioBaseSquad_Members);
    if (!members.Data || members.Count < 2 || members.Count > 16) return false;
    for (int i = 0; i < members.Count; ++i) {
        APawn* p = Field<APawn*>(members.Data + static_cast<size_t>(i) * 0x74, MemberData_SquadMember);
        if (p && p != PlayerPawn() && IsA(p, "BioPawn")) return true;
    }
    return false;
}

// BioPlayerController.GameModeManager -> SFXGameModeManager.CurrentMode (LE1 numbering; SdkLayout.hpp).
int EngineBridge::CurrentGameMode() {
    if (!PC() || !IsA(m_pc, "BioPlayerController")) return -1;
    UObject* mgr = Field<UObject*>(m_pc, BioPC_GameModeManager);
    return mgr ? Field<uint8_t>(mgr, GameModeManager_CurrentMode) : -1;
}

void EngineBridge::ReturnToMainMenu(const std::string& why, bool force) {
    if (!force && !GameState::Get().Settings().menuOnSessionEnd.load()) return;
    if (!PC() || !m_worldInfo || m_mapName == "None") return;
    std::string lower = m_mapName;
    std::transform(lower.begin(), lower.end(), lower.begin(), ::tolower);
    if (lower == "entrymenu") return;
    SetInputLocked(false);
    Log("EngineBridge: returning to the main menu (" + why + ")");
    GameState::Get().SetStatus(why + " Returning to the main menu...");
    if (!ExecuteConsoleCommand(L"open EntryMenu")) Log("EngineBridge: 'open EntryMenu' could not be issued");
}

bool EngineBridge::AtTitleScreen() { return false; }

bool EngineBridge::IsCombatMissionMap(const std::string& mapName) {
    std::string lower = mapName;
    std::transform(lower.begin(), lower.end(), lower.begin(), ::tolower);
    return !lower.empty() && lower != "none" && lower != "entrymenu" && lower.rfind("bioa_nor", 0) != 0;
}

// ---- Puppets and AI --------------------------------------------------------------------------------------------------
// v0.20.44 (ME1 QA's 000698, F2): a hub body moved by position alone kept Velocity 0, so its anim tree stayed on its standing
// Posture child and it slid (the tree went to Fall the moment the engine gave it velocity). The velocity we are given is often 0
// (our hidden walker's, or a client's sent one), so when it is, the pawn's own movement since the last move gives it: position
// change over time, smoothed, ignoring jumps (teleports) and gaps over 0.25 s.
// v0.20.51 (the 5 Nov people session, A2/A3/A4: Kaidan's walk restarted every step, his run rarely registered and the host
// body slid; the derived speed jumped 201 -> 131 u/s between updates): the speed is the movement over the last ~0.3 s of
// samples (not one tick's), smoothed again, so the walk blend sees a steady speed.
namespace {
struct PuppetSample { FVector pos; double ms; };
struct PuppetTrack { std::vector<PuppetSample> hist; FVector vel; double movingSinceMs = 0, lastMovingMs = 0, seenLogMs = 0; FVector setVel; int seenLogs = 0; bool weSetNone = false; double stepMovedMs = 0; bool stopLogged = false;
                     bool haveYaw = false; int32_t yaw = 0;
                     double yawLogMs = 0; int32_t lastRecvYaw = 0; bool haveRecv = false; int yawLogs = 0, yawJumpLogs = 0; };   // v0.21.47: the L3 yaw log   // v0.21.33: the yaw we last set (the idle dead band)   // v0.20.97: the move times; v0.20.100: what we set
std::unordered_map<APawn*, PuppetTrack> s_puppetTrack;
} // namespace
FVector g_vehLastPlace, g_vehLastPlaceAt;   // v0.21.28 (me1-qa 001459): our last vehicle placement, its target and where it stood right after
double g_vehLastPlaceMs = 0;
APawn* g_vehLastPlaced = nullptr;
namespace {
uint64_t s_puppetTrackEpoch = 0;
// N1 (30 Dec): the switched-off AIs of copies we hold on a yaw (AController.ForcedRotation), by address and object index
struct ForcedTurn { int32_t index; double ms; };
std::unordered_map<UObject*, ForcedTurn> s_forced;
int s_derivedLogs = 0;
}
// v0.20.48 (ME1 QA's 000723, F2): in PHYS_Walking the body's NonCombatSpeed (BioAnimNodeBlendSpeed, native) read speed 0 at velocity
// 53-151 while a really walking Shepard's reads his velocity; only PHYS_Falling passed it through. The walker's behavior holds
// m_fDesiredMaxSpeed 1 and m_fAnimMoveStartSpeedSnapshot 1 while it moves (000711), a BioAI_Inactive body 0. Probe `bodymove <bits>`:
// 1 desired max speed 1 while moving (default), 2 start snapshot 1 too, 4 acceleration toward the move at the walker's 1500,
// 8 acceleration 0 (the engine's walking physics doesn't push the body), 16 PHYS_Walking at each move.
// v0.20.97 (ME1 QA's 001036/001038, problem 7: MoveStart flips Default/Starting and its start anim never ends; move start 0.00):
// 32 m_fMoveStartElapsedTime = the seconds since the body began moving (0 when it stops), 64 the body counts as moving through
// dips under 15 u/s shorter than 300 ms. Both off by default (probe `bodymove 97` = 1 + 32 + 64).
// v0.20.98 (QA 001042: MoveStartSpeed holds start 400 = its run speed for an 80 u/s walk, so it plays the run start): 128 the
// desired max speed as a fraction of the pawn's GroundSpeed (speed / GroundSpeed, 0.05-1) instead of 1, 256 the start speed
// snapshot = the speed itself. Off by default (`bodymove 129`, `bodymove 385`).
// v0.20.100 (QA 001051: game pawns' speed nodes read their velocity, ours read 0 while Velocity reads 80 right after our write):
// 2048 logs, twice a second per body, the velocity, acceleration and physics found at our next write (what the pawn's own tick
// and the anim tick left of what we set); 512 PHYS_None while we move a body (no physics to rework our velocity), PHYS_Walking
// again when it stops. Off by default.
// v0.20.101 (QA 001055: with 512 the found velocity = the set one, MoveStart Default at once, NonCombatSpeed = velocity, Walk):
// 512 is on by default; it only takes a body out of PHYS_Walking and gives back only the PHYS_Walking it took (falls, ragdolls
// and the game's own PHYS_None are left alone).
int g_le1BodyMoveBits = 1 | 512 | 4096 | 8192 | 16384 | 32768 | 65536 | 262144;   // v0.21.97: 65536 (J2, CoverLE1: a copy's AmbientTwitches held still); v0.21.47: 4096 (L3); v0.21.48: 8192 (the aim direction); v0.21.50: 16384 (CoverLE1: a copy's combat twitches held on idle); v0.21.51: 32768 (its aim nodes on yaw 0)

bool EngineBridge::ApplyPuppetTransform(APawn* pawn, const FVector& posIn, const FRotator& rot, const FVector& velIn) {
    if (!pawn) return false;
    const FVector pos = posIn;
    FVector vel = velIn;
    if (s_puppetTrackEpoch != m_worldEpoch) { s_puppetTrackEpoch = m_worldEpoch; s_puppetTrack.clear(); s_forced.clear(); }
    {
        const double now = NowMs();
        PuppetTrack& t = s_puppetTrack[pawn];
        // v0.20.134 (the 8 Nov session's A3: the host's Shepard copy ran in place a moment when the host stopped): the speed of this
        // step. The velocity derived over the last 300 ms outlives a stop; it is used only while the body still moves now.
        float stepSpeed = 0.0f;
        if (!t.hist.empty()) {
            const PuppetSample& last = t.hist.back();
            FVector d = pos - last.pos; d.Z = 0;
            const double dt = (now - last.ms) / 1000.0;
            if (dt > 0.0005) stepSpeed = static_cast<float>(d.Size() / dt);
            if (stepSpeed > 15.0f) { t.stepMovedMs = now; t.stopLogged = false; }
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
        // a step or two with no move (a repeated position) doesn't stop the walk: moved within 120 ms
        // v0.21.125 (J1/L3, the 25 Nov session "the host was generally sliding"; me1-qa 001775: at every stop the host's copy still
        // moved 77-318 u/s with velocity 0 and anim speed 0, the interpolation catching up after the host's velocity was already 0): a
        // body that still moves gets its own movement's speed whenever the given velocity is under half of it, not only under 5 u/s
        if (derived.Size2D() > 15.0f && now - t.stepMovedMs < 120.0 && velIn.Size2D() < derived.Size2D() * 0.5f) {
            vel = FVector(derived.X, derived.Y, velIn.Z);
            if (s_derivedLogs < 12) {
                ++s_derivedLogs;
                char b[160];
                snprintf(b, sizeof b, " moves at %.0f u/s (over %.2f s) with %.0f u/s given; velocity set from its movement", derived.Size2D(), span, velIn.Size2D());
                Log("Puppet: " + NameWithNumber(pawn) + b);
            }
        } else if (velIn.Size2D() < 5.0f && derived.Size2D() > 15.0f && !t.stopLogged) {   // v0.20.136: once per stop (001267)
            t.stopLogged = true;
            static int s_stopLogs = 0;
            if (s_stopLogs < 12 && ++s_stopLogs) {
                char b[160];
                snprintf(b, sizeof b, " stopped (no move for %.0f ms, %.0f u/s over the last %.2f s): standing, no velocity from its movement",
                         now - t.stepMovedMs, derived.Size2D(), span);
                Log("Puppet: " + NameWithNumber(pawn) + b);
            }
        }
        if (s_puppetTrack.size() > 64) {   // v0.20.101: a body we hold in PHYS_None keeps its entry
            for (auto it = s_puppetTrack.begin(); it != s_puppetTrack.end();) it = it->second.weSetNone ? std::next(it) : s_puppetTrack.erase(it);
        }
    }
    if (g_le1BodyMoveBits & 2048) {   // v0.20.100: the state the last tick left, before we write again
        PuppetTrack& lt = s_puppetTrack[pawn];
        const double tnow = NowMs();
        if (tnow - lt.seenLogMs >= 500.0 && lt.seenLogs < 120 && (lt.setVel.Size2D() > 15.0f || vel.Size2D() > 15.0f)) {
            lt.seenLogMs = tnow;
            ++lt.seenLogs;
            const FVector fv = Field<FVector>(pawn, Actor_Velocity), fa = Field<FVector>(pawn, Actor_Acceleration);
            char sb[220];
            snprintf(sb, sizeof sb, ": we set velocity %.0f last time; found velocity %.0f, acceleration %.0f, physics %u; setting %.0f now",
                     lt.setVel.Size2D(), fv.Size2D(), fa.Size2D(), Field<uint8_t>(pawn, Actor_Physics), vel.Size2D());
            Log("Puppet: " + NameWithNumber(pawn) + sb);
        }
        lt.setVel = vel;
    }
    if (g_le1BodyMoveBits & 512) {   // v0.20.100: PHYS_None while moving (v0.20.101: only from walking, and back only what we took)
        PuppetTrack& nt = s_puppetTrack[pawn];
        uint8_t& phys = Field<uint8_t>(pawn, Actor_Physics);
        // v0.20.102 (QA 001069): a body stuck in PHYS_Falling though its sender isn't falling (it hit a step and sat in it 17 s)
        // is taken out of it: its position is the sender's anyway. A real fall (the sent velocity's Z) is left alone.
        if (phys == Physics_Falling && std::fabs(velIn.Z) < 50.0f) {
            phys = Physics_Walking;
            static int s_fallLogs = 0;
            if (s_fallLogs < 20 && ++s_fallLogs) Log("Puppet: " + NameWithNumber(pawn) + " was falling while its sender isn't: walking again");
        }
        // v0.20.102 (QA 001069/001070): the engine applies a crouch or stand-up in the pawn's walking physics, so while one is
        // pending (bWantsToCrouch != bIsCrouched) the body keeps PHYS_Walking for that tick and the change lands mid-walk.
        const uint32_t cb = Field<uint32_t>(pawn, Pawn_CrouchFlags);
        const bool crouchPending = ((cb & Pawn_bWantsToCrouch) != 0) != ((cb & Pawn_bIsCrouched) != 0);
        if (vel.Size2D() > 15.0f && !crouchPending) { if (phys == Physics_Walking) { phys = 0; nt.weSetNone = true; } }
        else if (nt.weSetNone) { if (phys == 0) phys = Physics_Walking; nt.weSetNone = false; }
    }
    else if ((m_puppetMode & 1) || (g_le1BodyMoveBits & 16)) Field<uint8_t>(pawn, Actor_Physics) = Physics_Walking;
    // v0.21.27 (me1-qa 001455/001457: OnTeleport's SetRBPosition(Location) left the copy ~500 units off along its heading, and
    // v0.21.26's learned offset diverged): a vehicle copy is taken out of its rigid-body physics while we place it (PHYS_None, as
    // OnTeleport's own first step, SFXGame.txt #24702), so the actor stands where SetLocation puts it and its body follows the actor
    const bool vehicle = IsA(pawn, "BioVehicleBase");
    if (vehicle && Field<uint8_t>(pawn, Actor_Physics) != 0) {
        Parms::SetPhysics ph{ 0, {} };
        Call(pawn, "SetPhysics", "Actor", &ph);
        static int s_vehNoneLogs = 0;
        if (s_vehNoneLogs < 3 && ++s_vehNoneLogs)
            Log("Puppet: " + NameWithNumber(pawn) + " is a vehicle: its physics is off while we place it (was rigid body), so it stands where we put it");
    }
    // v0.21.29 (me1-qa 001463: the target was the host's sample, yet the copy stood ~+560 in world X right after SetLocation, once the
    // Mako had driven): SetLocation fits an actor that collides with the world into a free spot, which moved the copy; its actor
    // collision is already off (the Shepard mirror), and now its world collision too while we place it
    if (vehicle && (Field<uint32_t>(pawn, Actor_CollideFlags) & Actor_bCollideWorld)) {
        Field<uint32_t>(pawn, Actor_CollideFlags) &= ~Actor_bCollideWorld;
        static int s_vehCwLogs = 0;
        if (s_vehCwLogs < 3 && ++s_vehCwLogs) Log("Puppet: " + NameWithNumber(pawn) + ": world collision off while we place it, so SetLocation doesn't fit it elsewhere");
    }
    const FVector place = pos;
    Parms::SetLocation loc{ { place.X, place.Y, place.Z }, 0 };
    Call(pawn, "SetLocation", "Actor", &loc);
    // v0.21.151 (G6, me1-qa 001896/001911: the host's copy of a client's on-foot Wrex stayed where HostFootOut put it, 560 units off,
    // while the client stood ~190 units from the Mako): HostFootOut turns the copy's actor and world collision on, and SetLocation
    // refuses a spot that encroaches on the host's Mako. A walking copy refused there is placed again with blocking off for that move
    // (the game's own SetCollision both ways, so the collision hash stays right).
    // v0.21.152 (me1-qa 001924: 'refused again' with blocking off, 559 units off, the copy held 30 s): then the same spot raised 50 and
    // 120 units (the sender's floor can sit a little under ours: a world-colliding cylinder there is refused), and last the move with
    // world collision off (as the vehicle copies above), each step only if the one before was refused; the log names the step that took
    if (!loc.ReturnValue && !vehicle) {
        const uint32_t cf = Field<uint32_t>(pawn, Actor_CollideFlags);
        const uint32_t colActors = (cf & Actor_bCollideActors) ? 1u : 0u;
        const bool blocks = (cf & Actor_bBlockActors) != 0;
        if (blocks) { Parms::SetCollision off{ colActors, 0u, 0u }; Call(pawn, "SetCollision", "Actor", &off); }
        const char* how = nullptr;
        Parms::SetLocation again{ { place.X, place.Y, place.Z }, 0 };
        Call(pawn, "SetLocation", "Actor", &again);
        if (again.ReturnValue) how = blocks ? "with blocking off" : "on a second try";
        for (float lift : { 50.0f, 120.0f }) {
            if (how) break;
            Parms::SetLocation up{ { place.X, place.Y, place.Z + lift }, 0 };
            Call(pawn, "SetLocation", "Actor", &up);
            if (up.ReturnValue) how = lift < 100.0f ? "raised 50 units" : "raised 120 units";
        }
        if (!how && (cf & Actor_bCollideWorld)) {
            Field<uint32_t>(pawn, Actor_CollideFlags) &= ~Actor_bCollideWorld;
            Parms::SetLocation free{ { place.X, place.Y, place.Z }, 0 };
            Call(pawn, "SetLocation", "Actor", &free);
            Field<uint32_t>(pawn, Actor_CollideFlags) |= Actor_bCollideWorld;
            if (free.ReturnValue) how = "with world collision off for the move";
        }
        if (blocks) { Parms::SetCollision back{ colActors, 1u, 0u }; Call(pawn, "SetCollision", "Actor", &back); }
        // v0.21.164 (automation item 5): the v0.21.152 G6 fix (E2252-1) stays checked: a refused copy is placed by one of the steps
        // (every step refused = the copy held in place, 001924's 559 units)
        COOP_EXPECT_MSG(how != nullptr, "E2252-1", NameWithNumber(pawn) + " placed nowhere, " + std::to_string(static_cast<int>((Location(pawn) - place).Size())) + " units from its target");
        static int s_refusedLogs = 0;
        static double s_refusedLogMs = -1e9;
        const double tnow = NowMs();
        if (s_refusedLogs < 30 && tnow - s_refusedLogMs > 2000.0) {
            ++s_refusedLogs;
            s_refusedLogMs = tnow;
            const FVector at = Location(pawn);
            char b[220];
            snprintf(b, sizeof b, " refused: placed %s, %.0f units from the target (collide world %d, block actors %d, physics %u)",
                     how ? how : "nowhere (every try refused)", (at - place).Size(), (cf & Actor_bCollideWorld) ? 1 : 0, blocks ? 1 : 0,
                     Field<uint8_t>(pawn, Actor_Physics));
            Log("Puppet: " + NameWithNumber(pawn) + "'s SetLocation" + b);
        }
    }
    // v0.21.33 (the 17 Nov L3: "the host's and the client's models jitter left and right at idle", on both screens): a standing copy
    // keeps its yaw through turns under ~3 degrees (the sender's small idle turns; each one turned it and could start a turn in place)
    int32_t yawSet = rot.Yaw;
    const bool bioPawn = IsA(pawn, "BioPawn");
    if (bioPawn) {
        PuppetTrack& yt = s_puppetTrack[pawn];
        const bool standing = vel.Size2D() < 15.0f;
        const int32_t d = static_cast<int16_t>((rot.Yaw - yt.yaw) & 0xFFFF);
        const bool held = yt.haveYaw && standing && std::abs(d) < 546;
        if (held) yawSet = yt.yaw;   // 546 = 3 degrees
        // v0.21.47 (L3, me1-qa 001531: the client's Kaidan copy on the host faced away at idle, feet still, no input on either copy):
        // what turned it. Once a second per standing copy: the yaw received, the yaw it had since our last set (its own tick's
        // turn), the yaw we set, whether the band held, and its controller's yaw, focus and DesiredRotation. A received turn over
        // 20 degrees in one step, or a turn of the copy's own over 20 degrees since our last set, is logged at once (capped).
        const double tnow = NowMs();
        const int32_t found = Rotation(pawn).Yaw;
        const int32_t own = yt.haveYaw ? static_cast<int16_t>((found - yt.yaw) & 0xFFFF) : 0;
        const int32_t recvStep = yt.haveRecv ? static_cast<int16_t>((rot.Yaw - yt.lastRecvYaw) & 0xFFFF) : 0;
        UObject* ctrl = Field<UObject*>(pawn, Pawn_Controller);
        if (ctrl && !IsLiveObject(ctrl)) ctrl = nullptr;
        auto deg = [](int32_t u) { return static_cast<double>(static_cast<int16_t>(u & 0xFFFF)) * 360.0 / 65536.0; };
        auto yawLine = [&](const char* why) {
            UObject* focus = ctrl ? Field<UObject*>(ctrl, Controller_Focus) : nullptr;
            if (focus && !IsLiveObject(focus)) focus = nullptr;
            const FVector ad = Field<FVector>(pawn, BioPawn_AimDirection);
            const double aimYaw = std::atan2(ad.Y, ad.X) * 180.0 / 3.14159265358979;
            char yb[500];
            snprintf(yb, sizeof yb, " yaw (%s): received %.1f (step %.1f), found %.1f (its own turn %.1f since our set), set %.1f (band %s), speed %.0f, "
                     "physics %u, desired %.1f, aim found %.1f (z %.2f), cover %u/%u/%u, controller %s yaw %.1f focus %s",
                     why, deg(rot.Yaw), deg(recvStep), deg(found), deg(own), deg(yawSet), held ? "held" : "passed", vel.Size2D(),
                     Field<uint8_t>(pawn, Actor_Physics), deg(Field<FRotator>(pawn, Actor_DesiredRotation).Yaw), aimYaw, ad.Z,
                     Field<uint8_t>(pawn, BioPawn_CoverState), Field<uint8_t>(pawn, BioPawn_CoverType), Field<uint8_t>(pawn, BioPawn_CoverAction),
                     ctrl ? NameWithNumber(ctrl).c_str() : "none", ctrl ? deg(Field<FRotator>(ctrl, Actor_Rotation).Yaw) : 0.0,
                     focus ? NameWithNumber(focus).c_str() : "none");
            Log("Puppet: " + NameWithNumber(pawn) + yb);
        };
        static int s_yawLogs = 0, s_yawJumpLogs = 0;
        // v0.21.418 (me1-qa): counted per pawn and world too, so that one that turns a lot leaves lines for the others
        if (standing && tnow - yt.yawLogMs >= 1000.0 && yt.yawLogs < 300 && s_yawLogs < 6000) { ++yt.yawLogs; ++s_yawLogs; yt.yawLogMs = tnow; yawLine("1/s"); }
        else if ((std::abs(recvStep) > 3641 || std::abs(own) > 3641) && yt.yawJumpLogs < 60 && s_yawJumpLogs < 1200) {   // 3641 = 20 degrees
            ++yt.yawJumpLogs; ++s_yawJumpLogs; yawLine(std::abs(recvStep) > 3641 ? "received turn" : "own turn");
        }
        yt.lastRecvYaw = rot.Yaw; yt.haveRecv = true;
        yt.yaw = yawSet; yt.haveYaw = true;
    }
    Parms::SetRotation r{ { rot.Pitch, yawSet, rot.Roll }, 0 };
    Call(pawn, "SetRotation", "Actor", &r);
    // v0.21.47 (L3): a copy's own physics turns it toward its DesiredRotation, and toward its AI controller's rotation, between our
    // sets; both are given the yaw we set (probe `bodymove` bit 4096, on by default), so the copy has nowhere else to turn to
    if (bioPawn && (g_le1BodyMoveBits & 4096)) {
        Field<FRotator>(pawn, Actor_DesiredRotation) = FRotator(rot.Pitch, yawSet, rot.Roll);
        UObject* ctrl = Field<UObject*>(pawn, Pawn_Controller);
        if (ctrl && IsLiveObject(ctrl) && !IsA(ctrl, "PlayerController")) Field<FRotator>(ctrl, Actor_Rotation).Yaw = yawSet;
    }
    // N1 (30 Dec, me1-qa: a standing copy found 20 to 35 degrees off at each of our sets, for up to 42 s): the AI's own turn (AController's
    // UpdatePawnRotation, +0x339f40) goes by its ForcedRotation first, and with one it writes just that into its own and the pawn's
    // DesiredRotation; without, a leftover Focus or the AI's own DesiredRotation (often 0) wins over what we wrote. Only for a switched-off
    // AI (BioAI_Inactive) and out of cover, as the game does; taken back when we stop moving the copy (LE1BodyPhysicsSweep). bodymove 262144
    if (bioPawn && (g_le1BodyMoveBits & 262144)) {
        UObject* ctrl = Field<UObject*>(pawn, Pawn_Controller);
        if (ctrl && IsLiveObject(ctrl) && IsA(ctrl, "BioAI_Inactive") && Field<APawn*>(ctrl, Controller_Pawn) == pawn) {
            if (Field<uint8_t>(pawn, BioPawn_CoverState) == 0) {
                const int32_t y = yawSet & 0xFFFF;
                const FRotator f(0, y ? y : 1, 0);   // all zero means none
                Field<FRotator>(ctrl, Controller_ForcedRotation) = f;
                Field<FRotator>(ctrl, Actor_DesiredRotation) = f;
                s_forced[ctrl] = { Field<int32_t>(ctrl, Object_Index), NowMs() };
            } else if (s_forced.erase(ctrl)) Field<FRotator>(ctrl, Controller_ForcedRotation) = FRotator(0, 0, 0);
        }
    }
    // v0.21.48 (L3, me1-qa 001534): a copy's aim direction follows the yaw we set, as the game's PlayerMoveCombat does for the player's
    // own pawn (Vector(Rotation)); left alone it kept (1, 0, 0), world yaw 0, and the body's aim layer looked there (bodymove bit 8192,
    // on by default). Never for a pawn our own PlayerController drives.
    // v0.21.98 (001709: the client's copy of the host's Shepard, drawn, had its StandingGunAiming target at -0.785 (the 45-degree
    // limit) and a CB_IdleLeftTurn at the draw): that copy names our PlayerController (Possess leaves it, §5z85), so "a pawn a
    // PlayerController drives" skipped it and its aim stayed on world yaw 0. Only the pawn our PC really plays is skipped now.
    if (bioPawn && (g_le1BodyMoveBits & 8192)) {
        UObject* ctrl = Field<UObject*>(pawn, Pawn_Controller);
        const bool ours = pawn == PlayerPawn() || (ctrl && IsLiveObject(ctrl) && IsA(ctrl, "PlayerController") && Field<APawn*>(ctrl, Controller_Pawn) == pawn);
        if (!ours) {
            const double yr = static_cast<double>(static_cast<int16_t>(yawSet & 0xFFFF)) * 3.14159265358979 / 32768.0;
            // v0.21.133 (K2, the 25 Nov session: "vertical aim isn't synced either way: the host and client aim forward while they shoot at
            // the floor"): a player's copy aims at its sender's view pitch too (clamped to +-60 degrees), so its gun-aim nodes tilt
            double pr = 0.0;
            int32_t ap = 0;
            if (PortGame::PuppetAimPitch(ap)) pr = std::clamp(static_cast<double>(static_cast<int16_t>(ap & 0xFFFF)) * 3.14159265358979 / 32768.0, -1.047, 1.047);
            Field<FVector>(pawn, BioPawn_AimDirection) = FVector(static_cast<float>(std::cos(pr) * std::cos(yr)), static_cast<float>(std::cos(pr) * std::sin(yr)), static_cast<float>(std::sin(pr)));
            // v0.21.135 (K2, me1-qa 001814: a squadmate copy's henchman aim nodes read pitch 0 every tick, our node write v0.21.134 was
            // recomputed before the blend): their aim follows the pawn's base aim rotation, an AI controller's Rotation, whose yaw we set
            // above; its pitch now follows the sender's view too
            if (UObject* actl = Field<UObject*>(pawn, Pawn_Controller); actl && IsLiveObject(actl) && !IsA(actl, "PlayerController")) {
                const int32_t before = Field<FRotator>(actl, Actor_Rotation).Pitch;
                Field<FRotator>(actl, Actor_Rotation).Pitch = static_cast<int32_t>(pr * 32768.0 / 3.14159265358979) & 0xFFFF;
                // v0.21.136 (K2, me1-qa 001816: the controller's pitch didn't reach the henchman aim nodes either): with no Focus, an AI
                // pawn aims at its controller's FocalPosition, so that point is set 2000 units out along the copy's aim direction
                const FVector at = Location(pawn), ad = Field<FVector>(pawn, BioPawn_AimDirection);
                const FVector fp(at.X + ad.X * 2000.0f, at.Y + ad.Y * 2000.0f, at.Z + ad.Z * 2000.0f);
                UObject* focus = Field<UObject*>(actl, Controller_Focus);
                if (!focus) {
                    uint8_t* bp = reinterpret_cast<uint8_t*>(actl) + Controller_FocalPosition;
                    *reinterpret_cast<FVector*>(bp + BasedPos_Position) = fp;
                    *reinterpret_cast<FVector*>(bp + BasedPos_CachedTrans) = fp;
                    *reinterpret_cast<UObject**>(bp + BasedPos_Base) = nullptr;
                }
                static int s_k2Logs = 0;
                static double s_k2LogMs = 0;
                if (s_k2Logs < 20 && NowMs() - s_k2LogMs > 2000.0 && std::fabs(ad.Z) > 0.1f) {
                    ++s_k2Logs; s_k2LogMs = NowMs();
                    char kb[220];
                    snprintf(kb, sizeof kb, ": aim z %.2f; controller pitch %d -> %d; focus %s; focal point set %s (%.0f, %.0f, %.0f)", ad.Z, static_cast<int>(static_cast<int16_t>(before & 0xFFFF)),
                             static_cast<int>(static_cast<int16_t>(Field<FRotator>(actl, Actor_Rotation).Pitch & 0xFFFF)), focus ? NameWithNumber(focus).c_str() : "none", focus ? "no" : "yes", fp.X, fp.Y, fp.Z);
                    Log("Puppet: " + NameWithNumber(pawn) + " K2" + kb);
                }
            }
        }
    }
    // v0.21.25: the first 12 placements of a vehicle copy that don't land are logged; it is given no velocity (v0.21.24/26 used
    // OnTeleport and a learned offset here: 001453/001457)
    if (vehicle) {
        const FVector at = Location(pawn);
        g_vehLastPlace = pos; g_vehLastPlaceAt = at; g_vehLastPlaceMs = NowMs(); g_vehLastPlaced = pawn;   // v0.21.28: for `mako seat pos`
        static int s_vehMissLogs = 0;
        if ((at - pos).Size() > 50.0f && s_vehMissLogs < 12 && ++s_vehMissLogs) {
            char vb[200];
            snprintf(vb, sizeof vb, ": placed for (%.0f, %.0f, %.0f) but stands at (%.0f, %.0f, %.0f) right after (SetLocation %s, physics %u)",
                     pos.X, pos.Y, pos.Z, at.X, at.Y, at.Z, loc.ReturnValue ? "ok" : "REFUSED", Field<uint8_t>(pawn, Actor_Physics));
            Log("Puppet: " + NameWithNumber(pawn) + vb);
        }
        vel = FVector(0, 0, 0);
    }
    Field<FVector>(pawn, Actor_Velocity) = vel;
    if (g_le1BodyMoveBits & 8) Field<FVector>(pawn, Actor_Acceleration) = FVector(0, 0, 0);
    else if ((g_le1BodyMoveBits & 4) && vel.Size2D() > 15.0f) {
        const float k = 1500.0f / vel.Size2D();
        Field<FVector>(pawn, Actor_Acceleration) = FVector(vel.X * k, vel.Y * k, 0.0f);
    } else if (!(m_puppetMode & 2)) Field<FVector>(pawn, Actor_Acceleration) = vel;
    if (IsA(pawn, "BioPawn")) {
        const float speed = vel.Size2D();
        PuppetTrack& mt = s_puppetTrack[pawn];   // v0.20.97: bits 32/64
        const double tnow = NowMs();
        bool moving = speed > 15.0f;
        if (moving) { if (mt.movingSinceMs == 0) mt.movingSinceMs = tnow; mt.lastMovingMs = tnow; }
        else if ((g_le1BodyMoveBits & 64) && mt.movingSinceMs != 0 && tnow - mt.lastMovingMs < 300.0) moving = true;
        else mt.movingSinceMs = 0;
        uint32_t& walkFlags = Field<uint32_t>(pawn, Pawn_WalkFlags);
        UObject* beh = Field<UObject*>(pawn, BioPawn_Behavior);
        if (beh && !IsA(beh, "BioPawnBehavior")) beh = nullptr;
        if (moving) {
            if (speed < 280.0f) walkFlags |= Pawn_bIsWalking; else walkFlags &= ~Pawn_bIsWalking;
            if (beh) {
                Field<float>(beh, PawnBehavior_AnimMoveSpeedSnapshot) = speed;
                if (g_le1BodyMoveBits & 1) {
                    float desired = 1.0f;
                    const float ground = Field<float>(pawn, Pawn_GroundSpeed);
                    if ((g_le1BodyMoveBits & 128) && ground > 1.0f) desired = std::min(1.0f, std::max(0.05f, speed / ground));
                    Field<float>(beh, PawnBehavior_DesiredMaxSpeed) = desired;
                }
                if (g_le1BodyMoveBits & 2) Field<float>(beh, PawnBehavior_StartSpeedSnapshot) = (g_le1BodyMoveBits & 256) ? speed : 1.0f;
                else if (g_le1BodyMoveBits & 256) Field<float>(beh, PawnBehavior_StartSpeedSnapshot) = speed;
                if (g_le1BodyMoveBits & 32) Field<float>(beh, PawnBehavior_MoveStartElapsed) = static_cast<float>((tnow - mt.movingSinceMs) / 1000.0);
            }
        } else if (beh) {
            Field<float>(beh, PawnBehavior_AnimMoveSpeedSnapshot) = 0.0f;
            if (g_le1BodyMoveBits & 1) Field<float>(beh, PawnBehavior_DesiredMaxSpeed) = 0.0f;
            if (g_le1BodyMoveBits & 2) Field<float>(beh, PawnBehavior_StartSpeedSnapshot) = 0.0f;
            if (g_le1BodyMoveBits & 32) Field<float>(beh, PawnBehavior_MoveStartElapsed) = 0.0f;
        }
        if (beh && (g_le1BodyMoveBits & 131072)) Field<float>(beh, PawnBehavior_StartSpeedSnapshot) = 0.0f;   // v0.21.394 (L8's test, off by default)
    }
    Field<uint32_t>(pawn, Actor_TeleportFlags) &= ~Actor_bJustTeleported;
    return loc.ReturnValue != 0;
}

// v0.20.101: a body we took out of PHYS_Walking (bodymove 512) gets it back once we stop moving it (no transform for 250 ms: handed
// back to its AI, the puppet dropped, a talk took it) or once our PlayerController possesses it. Game thread, every tick (ProbeTick).
void LE1BodyPhysicsSweep() {
    EngineBridge& eb = EngineBridge::Get();
    const double now = EngineBridge::NowMs();
    if (s_puppetTrackEpoch != eb.WorldEpoch()) s_forced.clear();
    for (auto it = s_forced.begin(); it != s_forced.end();) {   // N1: a talk, a scene or its own AI turns it from here on
        if (now - it->second.ms <= 250.0 && (g_le1BodyMoveBits & 262144)) { ++it; continue; }
        if (eb.IsLiveAt(it->first, it->second.index) && eb.IsLiveObject(it->first)) Field<FRotator>(it->first, Controller_ForcedRotation) = FRotator(0, 0, 0);
        it = s_forced.erase(it);
    }
    for (auto& [pawn, t] : s_puppetTrack) {
        if (!t.weSetNone) continue;
        if (!eb.IsLiveObject(pawn) || eb.IsPendingKill(pawn)) { t.weSetNone = false; continue; }
        const bool idle = t.hist.empty() || now - t.hist.back().ms > 250.0;
        const bool ours = pawn == eb.PlayerPawn();   // v0.21.396 (L8, RUNT2 000106): not its Controller field, which on the host's Shepard copy still names our PC
        if (!idle && !ours) continue;
        uint8_t& phys = Field<uint8_t>(pawn, Actor_Physics);
        if (phys == 0) phys = Physics_Walking;
        t.weSetNone = false;
        static int s_logs = 0;
        if (s_logs < 20 && ++s_logs)
            Log("Puppet: " + eb.NameWithNumber(pawn) + " walks under its own physics again (" + (ours ? "we control it now" : "no longer moved by us") + ")");
    }
}

// RESEARCH_LE1 B4: ChangeAI(BioAI_Inactive, TRUE) freezes a pawn (the squadmate stays put, still in the squad) and
// RestoreAI on the inactive controller gives the cached one back. Only pawns we froze are restored (turrets and others
// the game made inactive stay so).
static std::unordered_set<APawn*> s_frozen;
static uint64_t s_frozenEpoch = 0;
static bool FrozenByUs(APawn* pawn) { return s_frozenEpoch == EngineBridge::Get().WorldEpoch() && s_frozen.count(pawn) != 0; }

bool EngineBridge::SetAIEnabled(APawn* pawn, bool enabled) {
    if (s_frozenEpoch != m_worldEpoch) { s_frozenEpoch = m_worldEpoch; s_frozen.clear(); }
    AController* c = ControllerOf(pawn);
    if (!c || !IsA(c, "BioAiController")) return false;
    const bool inactive = IsA(c, "BioAI_Inactive");
    if (!enabled) {
        if (inactive) return true;
        UClass* cls = FindClass("BioAI_Inactive");
        if (!cls) return false;
        Parms::ChangeAI ch{ cls, 1 };
        const bool ok = Call(c, "ChangeAI", "BioAiController", &ch);
        if (ok) s_frozen.insert(pawn);
        return ok;
    }
    if (!inactive || !s_frozen.count(pawn)) return !inactive;
    if (s_forced.erase(c)) Field<FRotator>(c, Controller_ForcedRotation) = FRotator(0, 0, 0);   // N1
    Parms::NoParms n{};
    const bool ok = Call(c, "RestoreAI", "BioAiController", &n);
    s_frozen.erase(pawn);
    return ok;
}

// ---- Health (behavior: BioEpicPawnBehavior.GetCurrentHealth/GetMaxHealth/SetCurrentHealth; shields on m_oShield) ----
static UObject* BehaviorOf(EngineBridge& eb, const APawn* p) {
    if (!p || !eb.IsA(p, "BioPawn")) return nullptr;
    UObject* beh = Field<UObject*>(p, BioPawn_Behavior);
    return (beh && eb.IsA(beh, "BioEpicPawnBehavior")) ? beh : nullptr;
}
static UObject* ShieldAttrOf(EngineBridge& eb, const APawn* p) {
    UObject* beh = BehaviorOf(eb, p);
    UObject* shield = beh ? Field<UObject*>(beh, Behavior_Shield) : nullptr;
    if (!shield || !eb.IsLiveObject(shield)) return nullptr;
    UObject* attr = Field<UObject*>(shield, Shield_Attributes);
    return (attr && eb.IsLiveObject(attr) && eb.IsA(attr, "BioAttributesShield")) ? attr : nullptr;
}

float EngineBridge::GetHealth(APawn* p) {
    UObject* beh = BehaviorOf(*this, p);
    Parms::FloatReturn r{ -1.0f };
    return beh && Call(beh, "GetCurrentHealth", "BioEpicPawnBehavior", &r) ? r.ReturnValue : -1.0f;
}
float EngineBridge::GetMaxHealth(APawn* p) {
    UObject* beh = BehaviorOf(*this, p);
    Parms::FloatReturn r{ -1.0f };
    return beh && Call(beh, "GetMaxHealth", "BioEpicPawnBehavior", &r) ? r.ReturnValue : -1.0f;
}
float EngineBridge::GetShields(APawn* p) {
    UObject* attr = ShieldAttrOf(*this, p);
    return attr ? Field<float>(attr, ShieldAttr_DamageCapacity) : -1.0f;
}
float EngineBridge::GetMaxShields(APawn* p) {
    UObject* beh = BehaviorOf(*this, p);
    Parms::TwoInts r{ -1, -1 };
    return beh && Call(beh, "GetHealthAndShieldsCapacities", "BioEpicPawnBehavior", &r) ? static_cast<float>(r.B) : -1.0f;
}
bool EngineBridge::SetHealth(APawn* p, float value) {
    UObject* beh = BehaviorOf(*this, p);
    Parms::FloatParm v{ std::max(0.0f, value) };
    return beh && Call(beh, "SetCurrentHealth", "BioEpicPawnBehavior", &v);
}
bool EngineBridge::SetShields(APawn* p, float value) {
    UObject* attr = ShieldAttrOf(*this, p);
    if (!attr) return false;
    Field<float>(attr, ShieldAttr_DamageCapacity) = std::max(0.0f, value);
    return true;
}
bool EngineBridge::SetMaxHealth(APawn*, float) { return false; }

bool EngineBridge::IsDead(const APawn* p) const {
    // v0.21.6 (session 13 Nov, host crash +0x11bcb1): in the Mako PC.Pawn is BioVehicleWheeled_0, whose +0x7d4 isn't a Behavior
    if (!p || !const_cast<EngineBridge*>(this)->IsA(p, "BioPawn")) return false;
    UObject* beh = Field<UObject*>(p, BioPawn_Behavior);
    return beh && const_cast<EngineBridge*>(this)->IsA(beh, "BioActorBehavior") && (Field<uint32_t>(beh, Behavior_Flags274) & Behavior_bIsDead) != 0;
}

bool EngineBridge::IsDownOrDead(APawn* p) {
    if (!p) return false;
    if (IsA(p, "BioPawn") && IsDead(p)) return true;
    Parms::BoolReturn r{ 0 };
    return Call(p, "IsDead", "Pawn", &r) && r.ReturnValue;
}

// BioActorBehavior 0x274: m_bMin1HealthOverride 0x10 + m_bMin1Health 0x20 (RESEARCH_LE1 C3).
void EngineBridge::SetMin1Health(APawn* p, bool enabled) {
    if (!p || !IsA(p, "BioPawn")) return;
    UObject* beh = Field<UObject*>(p, BioPawn_Behavior);
    if (!beh || !IsA(beh, "BioActorBehavior")) return;
    uint32_t& f = Field<uint32_t>(beh, Behavior_Flags274);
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
    d.DamageType = FindClass(damageType && strcmp(damageType, "SFXDamageType") != 0 ? damageType : "BioDamageType");
    if (!d.DamageType) d.DamageType = FindClass("DamageType");
    d.DamageCauser = instigatorPawn;
    // ME1's behavior scales damage by its damage object's attributes (BioActorBehavior.ProxyTakeDamage): without one our
    // hit did nothing (run 000080). The type's default object stands in for a weapon's instance.
    if (d.DamageType) d.pDamage = FindDefaultObject(static_cast<UClass*>(d.DamageType));
    return Call(victim, "TakeDamage", "Pawn", &d);
}

bool EngineBridge::GetAIDamageScale(float&) { return false; }
bool EngineBridge::SetAIDamageScale(float) { return false; }
int EngineBridge::GetMedigel(APawn*) { return -1; }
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

// ---- Saves -----------------------------------------------------------------------------------------------------------
// LE1's SFXEngine is a standalone object (SFXEngine.GetEngine()): the one non-default instance.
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
    return save && IsLiveObject(save) ? FStringToUtf8(Field<FStringRaw>(save, SaveGame_Filename)) : std::string();
}

// BioBasePlayerController.QuickSave asks BioWorldInfo.IsAbleToSave first (combat, no-save volumes, cutscenes).
bool EngineBridge::CanSave(std::string* reason) {
    UObject* wi = m_worldInfo;
    if (!wi || !IsA(wi, "BioWorldInfo")) { if (reason) *reason = "no BioWorldInfo"; return false; }
    Parms::IsAbleToSave p{};
    if (!Call(wi, "IsAbleToSave", "BioWorldInfo", &p)) { if (reason) *reason = "IsAbleToSave not found"; return false; }
    if (reason) *reason = FStringToUtf8(p.sReason);
    return p.ReturnValue != 0;
}

// The game's own quick save: "quicksavegame <character>_QuickSave" through the console, next frame.
bool EngineBridge::QuickSave() {
    if (!PC() || !IsA(m_pc, "BioBasePlayerController")) return false;
    Parms::NoParms p{};
    Log("EngineBridge: (ME1) BioBasePlayerController.QuickSave");
    return Call(m_pc, "QuickSave", "BioBasePlayerController", &p);
}

// v0.20.19 (ME1 QA 000549): a joiner's save in a career folder this game had never seen (written after it started) was
// never loaded by `loadgame <name>` (dropped 3 times). ME1's BioSaveGame (BioWorldInfo.CurrentGame, else any live one) lists a
// career's saves through GetSaveRecords, what the Load Game screen calls; it may also make the game see the new folder.
static UObject* BioSaveGameObject(EngineBridge& eb) {
    UObject* wi = eb.WorldInfo();
    UObject* save = (wi && eb.IsA(wi, "BioWorldInfo")) ? Field<UObject*>(wi, BioWorldInfo_CurrentGame) : nullptr;
    if (save && eb.IsLiveObject(save)) return save;
    auto* objs = eb.GObjects();
    for (int32_t i = 0; objs && i < objs->Count; ++i) {
        UObject* o = objs->Data[i];
        if (o && eb.IsA(o, "BioSaveGame") && strncmp(eb.Name(o), "Default__", 9) != 0 && !eb.IsPendingKill(o)) return o;
    }
    return nullptr;
}

// The career's saves as the game lists them: count, whether `stem` (a file name without .pcsav) is one, and the names.
// Returns -1 when no BioSaveGame or the call failed. The record array is engine-allocated and left alone (a small leak per call).
int LE1SaveRecords(const std::string& career, const std::string& stem, bool* found, std::string* names) {
    EngineBridge& eb = EngineBridge::Get();
    if (found) *found = false;
    UObject* save = BioSaveGameObject(eb);
    if (!save) return -1;
    std::vector<wchar_t> buf(career.begin(), career.end());
    buf.push_back(L'\0');
    Parms::GetSaveRecords p{};
    p.sCharacterID = { buf.data(), static_cast<int32_t>(buf.size()), static_cast<int32_t>(buf.size()) };
    p.i_bShowAllSaveGames = career.empty() ? 1u : 0u;
    if (!eb.Call(save, "GetSaveRecords", "BioSaveGame", &p)) return -1;
    const int n = p.Records.Data ? p.Records.Count : 0;
    for (int i = 0; i < n && i < 400; ++i) {
        const uint8_t* rec = static_cast<const uint8_t*>(p.Records.Data) + static_cast<size_t>(i) * SaveGameRecord_Size;
        std::string fn = EngineBridge::FStringToUtf8(*reinterpret_cast<const FStringRaw*>(rec + SaveGameRecord_Filename));
        const size_t slash = fn.find_last_of("\\/");
        std::string base = slash == std::string::npos ? fn : fn.substr(slash + 1);
        const size_t dot = base.find_last_of('.');
        if (dot != std::string::npos) base = base.substr(0, dot);
        if (found && _stricmp(base.c_str(), stem.c_str()) == 0) *found = true;
        if (names && i < 12) *names += (i ? ", " : "") + base;
    }
    return n;
}

// What ME1's QuickLoad does (BioBasePlayerController.QuickLoad): "nextframedefer loadgame <save name> DevId=-1", with the
// save's file name without .pcsav (ME1 names saves <Career>_NN, <Career>_QuickSave, <Career>_AutoSave; the career is the
// name's prefix, so `career` only checks the pairing).
bool EngineBridge::LoadSaveFile(const std::string& career, const std::string& file) {
    std::string stem = file;
    const size_t dot = stem.find_last_of('.');
    if (dot != std::string::npos) stem = stem.substr(0, dot);
    if (stem.empty() || stem.find_first_of(" \"\\/") != std::string::npos) { Log("EngineBridge: LoadSaveFile: bad save name '" + file + "'"); return false; }
    if (!career.empty() && stem.compare(0, career.size(), career) != 0)
        Log("EngineBridge: (ME1) note: save " + stem + " doesn't start with its folder's name " + career + "; ME1 finds saves by name");
    {   // v0.20.19: does the game know this save? If not, its career's newest save (ours, just written) by LoadMostRecentSaveRecord
        bool found = false;
        std::string names;
        const int n = LE1SaveRecords(career, stem, &found, &names);
        // v0.20.21 (000558 E39-2): on slot 2 GetSaveRecords lists 0 saves for every career, John04 too, so v0.20.19 took
        // LoadMostRecentSaveRecord for a known career, and the game's "newest" (by its own date) was another save, not the
        // John04_20 just written. LoadMostRecentSaveRecord is now used only when our save is the only one in its career's
        // folder (000549's new John03 folder; then the newest can only be ours); otherwise loadgame as before v0.20.19.
        int others = -1;
        if (!career.empty()) {
            const std::wstring dir = SaveGameDirectoryW() + L"\\" + std::wstring(career.begin(), career.end());
            WIN32_FIND_DATAW fd{};
            HANDLE h = FindFirstFileW((dir + L"\\*.pcsav").c_str(), &fd);
            if (h != INVALID_HANDLE_VALUE) {
                others = 0;
                const std::wstring ours = std::wstring(stem.begin(), stem.end()) + L".pcsav";
                do { if (!(fd.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) && _wcsicmp(fd.cFileName, ours.c_str()) != 0) ++others; } while (FindNextFileW(h, &fd));
                FindClose(h);
            }
        }
        Log("EngineBridge: (ME1) the game lists " + (n < 0 ? std::string("? (GetSaveRecords not called)") : std::to_string(n)) + " save(s) for career " +
            career + (n > 0 ? " (" + names + ")" : std::string()) + "; " + stem + (found ? " is among them" : " is NOT among them") +
            "; its folder holds " + (others < 0 ? std::string("? (not read)") : std::to_string(others)) + " other save(s)");
        // v0.20.22 (000564 E41-2: John00_QuickSave, the only save in a new John00 folder, was dropped 3 times by
        // LoadMostRecentSaveRecord, LoadGameResult 0 each time; 000549's John03 was dropped 3 times by loadgame): when our save
        // is the career's only one, PortSave's retries of the same save alternate the two ways (1st and 3rd LoadMostRecent, 2nd loadgame).
        static std::string s_lastKey;
        static int s_tries = 0;
        static double s_lastMs = 0.0;
        const std::string key = career + "/" + stem;
        const double nowMs = NowMs();
        s_tries = (key == s_lastKey && nowMs - s_lastMs < 180000.0) ? s_tries + 1 : 1;
        s_lastKey = key;
        s_lastMs = nowMs;
        // v0.21.307 (me1-qa 003646: a new career's first join waited out PortSave's 30 s check: LoadMostRecentSaveRecord said success and
        // the game dropped it; CoopTest17/18, where it said fail, went to loadgame after ScanSaveData below and loaded at once): loadgame
        // with the rescan goes first now, LoadMostRecentSaveRecord on the 2nd try
        const bool alone = n >= 0 && !found && !career.empty() && others == 0;
        if (alone && s_tries % 2 == 1)
            Log("EngineBridge: (ME1) try " + std::to_string(s_tries) + " of " + key + ", its career's only save: by loadgame, after a rescan of the saves");
        if (alone && s_tries % 2 == 0) {
            UObject* save = BioSaveGameObject(*this);
            std::vector<wchar_t> buf(career.begin(), career.end());
            buf.push_back(L'\0');
            Parms::LoadMostRecentSaveRecord p{};
            p.sCharacterID = { buf.data(), static_cast<int32_t>(buf.size()), static_cast<int32_t>(buf.size()) };
            SetInputLocked(false);
            const bool called = save && Call(save, "LoadMostRecentSaveRecord", "BioSaveGame", &p);
            Log("EngineBridge: (ME1) so, as ours is its only save, loading career " + career + "'s newest save by LoadMostRecentSaveRecord: called " + std::to_string(called) +
                ", LoadGameResult " + std::to_string(p.ReturnValue) + " (0 success, 1 fail, 2 initial chunk)");
            if (called && p.ReturnValue != 1) return true;
            Log("EngineBridge: (ME1) that failed; trying 'loadgame' anyway");
        }
    }
    {   // v0.20.87 (the 8 Nov session, problem 3: every failed client load logged "is NOT among them"; a host save, or a whole
        // career, written into the folder after the game started isn't in the engine's save list, and loadgame drops it). The
        // engine's own rescan, SFXEngine.ScanSaveData, runs when ours isn't listed (it may finish after this load: PortSave's retry of
        // a dropped load then finds it). GetSaveRecordByFilename is logged before it as a check of the engine's own list.
        UObject* engine = SfxEngine();
        if (engine) {
            const std::string fileName = stem + ".pcsav";
            std::vector<wchar_t> fb(fileName.begin(), fileName.end());
            fb.push_back(L'\0');
            Parms::GetSaveRecordByFilename q{};
            q.Filename = { fb.data(), static_cast<int32_t>(fb.size()), static_cast<int32_t>(fb.size()) };
            const bool asked = Call(engine, "GetSaveRecordByFilename", "SFXEngine", &q);
            const bool listed = asked && q.ReturnValue != 0;
            if (!listed) {
                // v0.21.297 (me1-qa 003599: a client crashed in IsLiveObject reading GObjects' slot, Data unmapped, from the convwatch
                // probe's OnPeWatch on an event inside this native; 002710 crashed inside it on a thread of the game's): most likely a
                // worker of the scan grows GObjects meanwhile (the slot read hit a freed array), so the probes that read every call (convwatch, functrace) are off during it
                const bool peWatch = EngineHook::g_peWatch.exchange(false), funcTrace = EngineHook::g_funcTrace.exchange(false);
                const bool scanned = Call(engine, "ScanSaveData", "SFXEngine", nullptr);
                EngineHook::g_peWatch.store(peWatch);
                EngineHook::g_funcTrace.store(funcTrace);
                if (peWatch || funcTrace) Log("EngineBridge: (ME1) the probes' every-call watch (convwatch/functrace) was off during ScanSaveData");
                Log("EngineBridge: (ME1) " + fileName + " isn't in the engine's save list (GetSaveRecordByFilename " +
                    (asked ? std::string("no") : std::string("not called")) + "): asked the engine to scan its saves again (ScanSaveData " +
                    (scanned ? "called" : "NOT called") + ")");
            } else {
                Log("EngineBridge: (ME1) " + fileName + " is in the engine's save list");
            }
        }
    }
    {   // v0.20.50 (the 5 Nov people session: "The save cannot currently be accessed", gone on a retry): can the file be read now?
        const std::wstring path = SaveGameDirectoryW() + L"\\" + std::wstring(career.begin(), career.end()) + L"\\" + std::wstring(stem.begin(), stem.end()) + L".pcsav";
        const DWORD attr = GetFileAttributesW(path.c_str());
        HANDLE f = CreateFileW(path.c_str(), GENERIC_READ, FILE_SHARE_READ, nullptr, OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr);
        const DWORD err = f == INVALID_HANDLE_VALUE ? GetLastError() : 0;
        LARGE_INTEGER size{};
        if (f != INVALID_HANDLE_VALUE) { GetFileSizeEx(f, &size); CloseHandle(f); }
        // v0.20.87 (ME1 QA's reading of the 8 Nov session: Player 2's saves are under OneDrive, and only new files failed): an open
        // with no sharing at all fails (32) while another process (a sync client) holds the file; the path says whether it is
        // OneDrive's
        HANDLE x = CreateFileW(path.c_str(), GENERIC_READ, 0, nullptr, OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr);
        const DWORD xerr = x == INVALID_HANDLE_VALUE ? GetLastError() : 0;
        if (x != INVALID_HANDLE_VALUE) CloseHandle(x);
        std::wstring lowerW = path;
        for (wchar_t& ch : lowerW) ch = static_cast<wchar_t>(towlower(ch));
        Log(std::string("EngineBridge: (ME1) the save file opened with no sharing: ") + (x != INVALID_HANDLE_VALUE ? "yes (nothing else holds it)" :
            "NO, error " + std::to_string(xerr) + " (32 = another process holds it)") +
            (lowerW.find(L"onedrive") != std::wstring::npos ? "; the save folder is under OneDrive" : "") +
            ((attr != INVALID_FILE_ATTRIBUTES && (attr & (FILE_ATTRIBUTE_OFFLINE | 0x00400000u /*RECALL_ON_DATA_ACCESS*/))) ? "; the file is a cloud placeholder" : ""));
        char b[200];
        snprintf(b, sizeof b, "attributes 0x%lx, %s (size %lld, open error %lu: 32 = in use elsewhere, 5 = denied, 2 = missing)",
                 static_cast<unsigned long>(attr), f != INVALID_HANDLE_VALUE ? "opens alone for reading" : "does NOT open for reading",
                 static_cast<long long>(size.QuadPart), static_cast<unsigned long>(err));
        Log("EngineBridge: (ME1) the save file before the load: " + std::string(b));
    }
    Log("EngineBridge: (ME1) loading " + career + "/" + file + " via 'loadgame " + stem + " DevId=-1'");
    SetInputLocked(false);
    std::wstring cmd = L"nextframedefer loadgame ";
    cmd.append(stem.begin(), stem.end());
    cmd += L" DevId=-1";
    return ExecuteConsoleCommand(cmd);
}

} // namespace ME3Coop
