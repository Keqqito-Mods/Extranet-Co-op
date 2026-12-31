#include "ClientDeathLE2.hpp"

#include <algorithm>
#include <cmath>
#include <cstddef>
#include <cstdio>
#include <string>
#include <vector>

#include "Core/Log.hpp"
#include "EngineBridge.hpp"
#include "GameState.hpp"
#include "Network/NetManager.hpp"
#include "PortGame.hpp"
#include "PortScenes.hpp"
#include "PortWorld.hpp"
#include "PortSquad.hpp"
#include "HammerLE2.hpp"
#include "LevelKeep.hpp"
#include "SdkLayout.hpp"
#include "StateNetLE2.hpp"

namespace ME3Coop {
namespace ClientDeathLE2 {

using namespace Sdk;

namespace {
constexpr double kGetUpMs = 4000.0;        // the user: "after a few seconds"
constexpr double kRetryMs = 2000.0;        // a revive that didn't take is tried again
constexpr int kMaxTries = 5;

struct ResurrectParms { float PercentOfHealthRegained; uint32_t bIsInstantaneous; uint32_t ReturnValue; uint8_t pad[0x10]; };
static_assert(offsetof(ResurrectParms, ReturnValue) == 0x08, "BioPawn.Resurrect parms (ABioPawn_eventResurrect_Parms, SDK LE2)");
struct ModeParms { uint8_t Mode; uint8_t pad0[3]; FNameRaw ModeSpecifier; uint8_t pad[0x10]; };
static_assert(offsetof(ModeParms, ModeSpecifier) == 0x04, "SFXGameModeManager.DisableMode parms (SDK LE2)");
constexpr uint8_t kModeGui = 7;            // EGameModes.GameMode_GUI (SFXGame_classes.h LE2)
// v0.21.58: AInventoryManager_execSetupFor_Parms (Engine_f_structs.h LE2), ABioPawn_execGetPawnLoadout_Parms / _execCreateWeapons_Parms
// (SFXGame_f_structs.h LE2; locals padded)
struct SetupForParms { void* P; uint8_t pad[0x10]; };
struct LoadoutParms { void* ReturnValue; uint8_t pad[0x10]; };
struct CreateWeaponsParms { void* ChkLoadout; uint8_t pad[0x10]; };
// v0.21.60: AInventoryManager_execSwitchToBestWeapon_Parms (Engine_f_structs.h LE2; local BestWeapon padded)
struct BestWeaponParms { uint32_t bForceADifferentWeapon; uint8_t pad[0x14]; };
static_assert(offsetof(SetupForParms, pad) == 0x08 && offsetof(CreateWeaponsParms, pad) == 0x08, "SetupFor / CreateWeapons parms (SDK LE2)");
bool s_invDone = false;                    // v0.21.58: this death's inventory looked at

// v0.21.213 (me2-qa 003887, Exp1Lvl3's landing: our own copy of the scene ended 6 s after the host's, took the given-back Garrus back to
// the world's origin and left him there; he fell out of the world, and so did the Shepard copy our PC sat on meanwhile: every get-up
// 'beside the host's Shepard' came from that copy, dead at once, 5 min of black): the host's own position, as it sends it
constexpr float kFarFromHost = 3000.0f;    // PortSquad's kMaxCompanionStartDistance
bool FarFromHost(APawn* p, float& dist) {
    EngineBridge& eb = EngineBridge::Get();
    PortSquad& sq = PortSquad::Get();
    TransformSample s;
    if (!p || !eb.InMission() || !sq.HostInMission() || sq.HostSpecialMode() != 0 || !sq.RemoteSample(0, EngineBridge::NowMs(), s)) return false;
    dist = (eb.Location(p) - FVector(s.pos[0], s.pos[1], s.pos[2])).Size();
    return dist > kFarFromHost;
}
bool PutAtHost(APawn* p, float back, float side) {
    TransformSample s;
    if (!PortSquad::Get().RemoteSample(0, EngineBridge::NowMs(), s)) return false;
    const double yaw = s.yaw * (6.283185307179586 / 65536.0);
    Parms::SetLocation loc{ { s.pos[0] - static_cast<float>(std::cos(yaw) * back - std::sin(yaw) * side),
                              s.pos[1] - static_cast<float>(std::sin(yaw) * back + std::cos(yaw) * side), s.pos[2] + 20.0f }, 0 };
    Field<FVector>(p, Actor_Velocity) = FVector(0, 0, 0);
    return EngineBridge::Get().Call(p, "SetLocation", "Actor", &loc) && loc.ReturnValue;
}
void KeepBodyAtHost(double now) {   // the Shepard copy our PC sits on while our squadmate is down
    static double s_lastMs = 0;
    static int s_logs = 0;
    EngineBridge& eb = EngineBridge::Get();
    APawn* body = eb.PlayerPawn();
    float d = 0;
    if (now - s_lastMs < 500.0 || !body || !eb.IsLiveObject(body) || eb.IsA(body, "Vehicle") || body != PortSquad::Get().LocalShepard()) return;
    s_lastMs = now;
    if (!FarFromHost(body, d)) return;
    const bool ok = PutAtHost(body, 0.0f, 0.0f);
    if (s_logs++ < 20) Log("ClientDeathLE2: the Shepard copy we look from was " + std::to_string(static_cast<int>(d)) + " units from the host's Shepard: put where he is: " + (ok ? "OK" : "REFUSED"));
}

APawn* s_last = nullptr;                   // our last live pawn (a BioPawn, not a vehicle)
APawn* s_dead = nullptr;                   // the one that died here
double s_deadSinceMs = 0;
double s_nextTryMs = 0;
int s_tries = 0;
bool s_revived = false;                    // v0.19.167: phase 1 done (Resurrect), phase 2 places and possesses it once it's up
double s_possessAtMs = 0;
// v0.21.163 (me2-qa 003384: 214 deaths 4 s apart on ShipWreck, each ~50 ms after getting up "where it fell", a deadly spot): the last
// spot a pawn of ours stood on, alive and walking, for 2 s; a death within 2 s of our own get-up there puts the next one on it
FVector s_safeAt{};
bool s_haveSafe = false;
double s_walkSinceMs = 0;
double s_upAtMs = 0;           // our last get-up
FVector s_upWhere{};
bool s_upFell = false;         // that get-up was "where it fell"
int s_quickDeaths = 0;
std::string s_map;

std::string Nm(UObject* o) {
    EngineBridge& eb = EngineBridge::Get();
    return o && eb.IsLiveObject(o) ? eb.NameWithNumber(o) : std::string("none");
}

void Reset() { s_dead = nullptr; s_deadSinceMs = 0; s_nextTryMs = 0; s_tries = 0; s_revived = false; s_possessAtMs = 0; s_invDone = false; }
struct GotoStateParms { FNameRaw NewState; FNameRaw Label; uint32_t bForceEvents; uint32_t bKeepStack; };
static_assert(offsetof(GotoStateParms, bForceEvents) == 0x10, "Object.GotoState parms (UObject_execGotoState_Parms, SDK LE2)");
std::string StateOf(UObject* o) {
    EngineBridge& eb = EngineBridge::Get();
    if (!o || !eb.IsLiveObject(o)) return "-";
    Parms::NameReturn r{};
    return eb.Call(o, "GetStateName", "Object", &r) ? eb.FNameToString(r.ReturnValue) : std::string("?");
}
// v0.19.168 (QA 001242: Possess failed on every resurrected pawn, and the dead squadmate "left the world" 25 s after its death):
// Pawn.Dying (Engine.txt #18107) set LifeSpan 25 and detached or destroyed its controller, and an instant Resurrect never leaves
// that state. So after Resurrect: LifeSpan 0, out of Dying (GotoState Auto), and a Controller field that no longer names a live
// controller of ours cleared.
void UnDying(APawn* p) {
    EngineBridge& eb = EngineBridge::Get();
    const std::string before = StateOf(p);
    Field<float>(p, Actor_LifeSpan) = 0.0f;
    // v0.19.170 (QA 001245: Possess ran (EngineBridge's guard put our PC back each time) and lost the pawn at once): BioPawn.PlayDying
    // sets bTearOff, and PlayerController.ClientRestart (Engine.txt #4083, run by every Possess) does `if (Pawn.bTearOff) { UnPossess();
    // Pawn = None; GotoState('WaitingForPawn') }`. Resurrect never clears it.
    const bool tornOff = (Field<uint32_t>(p, Actor_Flags278) & Actor_bTearOff) != 0;
    Field<uint32_t>(p, Actor_Flags278) &= ~Actor_bTearOff;
    if (before == "Dying") {
        GotoStateParms g{};
        FNameRaw autoName{};
        if (eb.FindName("Auto", autoName)) { g.NewState = autoName; eb.Call(p, "GotoState", "Object", &g); }
    }
    AController* c = eb.ControllerOf(p);
    const bool stale = c && (!eb.IsLiveObject(c) || eb.IsPendingKill(c) || (c != eb.PC() && Field<APawn*>(c, Controller_Pawn) != p));
    if (stale) Field<AController*>(p, Pawn_Controller) = nullptr;
    // v0.19.174 (QA 001259/001264 P165-1: TryToDrive refused after the get-up): Pawn.Died left Engine's Health <= 0 and Resurrect
    // restores only the damage module; Pawn.StartDriving returns at once and Vehicle.DriverEnter drops a driver with Health <= 0
    // (Engine.txt #18125, #26138). Give it back its HealthMax (at least 1).
    const int32_t oldHealth = Field<int32_t>(p, Pawn_Health);
    if (oldHealth <= 0) {
        const int32_t hm = Field<int32_t>(p, Pawn_HealthMax);
        Field<int32_t>(p, Pawn_Health) = hm > 0 ? hm : 1;
    }
    Log("ClientDeathLE2: " + Nm(p) + " state " + before + " -> " + StateOf(p) + ", life span off" + (tornOff ? ", bTearOff cleared" : "") +
        (stale ? ", its stale controller field cleared" : "") +
        (oldHealth <= 0 ? ", Pawn.Health " + std::to_string(oldHealth) + " -> " + std::to_string(Field<int32_t>(p, Pawn_Health)) : ""));
}
constexpr uint8_t kPhysRigidBody = 10;
// v0.19.172: out of a ragdoll (ME3's EngineBridge::EndRagdoll, here for ME2: dump SFXGame.txt #8253 BioPawn.TermRagdoll, #8381
// InRagdoll.ForceEndRagdoll, #8613 Downed.ForceEndRagdoll, #8362 BioPawn.ForceEndRagdoll)
bool EndRagdollLE2(APawn* p, std::string& how) {
    EngineBridge& eb = EngineBridge::Get();
    auto still = [&] { return Field<uint8_t>(p, Actor_Physics) == kPhysRigidBody; };
    Parms::BoolReturn r{};
    const bool called = eb.Call(p, "TermRagdoll", "BioPawn", &r);
    how = std::string("TermRagdoll ") + (called && r.ReturnValue ? "ok" : "refused");
    for (const char* owner : { "InRagdoll", "Downed", "BioPawn" }) {
        if (!still()) break;
        UFunction* f = eb.FindFunction("ForceEndRagdoll", owner);
        if (!f) continue;
        uint8_t parms[0x20] = {};
        eb.Call(p, f, parms);
        how += std::string(", ") + owner + ".ForceEndRagdoll";
    }
    return !still();
}     // EPhysics.PHYS_RigidBody: still in the ragdoll of a non-instant Resurrect
constexpr double kHenchUpMs = 2500.0;      // a henchman's get-up out of its ragdoll before we take it

// v0.21.58 (me2-qa 002104: after `selfdie` in the Hammerhead section the client's Shepard copy had no SFXInventoryManager, so no
// weapon ("has no SFXWeapon_HandCannon in its inventory here") and no resources, for the rest of the level): Pawn.Died ->
// InventoryManager.OwnerDied destroys the pawn's inventory and clears Pawn.InvManager (Engine.txt #16402); a player's death in the
// game is a game over, so nothing makes a new one. As Pawn.PostBeginPlay: Spawn(InventoryManagerClass, pawn), SetupFor(pawn); then the
// pawn's loadout (BioPawn.CreateWeapons(GetPawnLoadout()), as SFXSaveGame's load) and the party's resources as StateNetLE2 last read them.
// v0.21.61 (me2-qa 002134, V260-1 FAIL: SwitchToBestWeapon after CreateWeapons still left 'weapon now none' at all three get-ups; the
// weapon came 60-84 s later from the weapon mirror): a pawn with no weapon in hand takes its inventory's first non-heavy SFXWeapon with
// BioPawn.SetWeaponImmediately (detach, hand socket, Active; as HeavyLE2's mirror does), at once and then each tick for up to kArmMs
APawn* s_arm = nullptr;
double s_armUntilMs = 0;
int s_armTries = 0;
constexpr double kArmMs = 5000.0;
bool ArmNow(APawn* p, std::string& how) {
    EngineBridge& eb = EngineBridge::Get();
    UObject* held = Field<UObject*>(p, Pawn_Weapon);
    if (held) { how = "holds " + Nm(held); return true; }
    UObject* inv = Field<UObject*>(p, Pawn_InvManager);
    UObject* it = inv && eb.IsLiveObject(inv) && !eb.IsPendingKill(inv) ? Field<UObject*>(inv, InvManager_InventoryChain) : nullptr;
    UClass* cls = nullptr;
    int n = 0;
    for (int i = 0; it && eb.IsLiveObject(it) && i < 32; ++i, it = Field<UObject*>(it, Inventory_Next)) {
        if (eb.IsPendingKill(it)) continue;
        ++n;
        if (!cls && eb.IsA(it, "SFXWeapon") && !eb.IsA(it, "SFXHeavyWeapon")) cls = eb.ClassOf(it);
    }
    if (!cls) { how = std::to_string(n) + " item(s) in its inventory, no weapon among them"; return false; }
    Parms::SetWeaponImmediately s{};
    s.cWeapon = cls;
    const bool ok = eb.Call(p, "SetWeaponImmediately", "BioPawn", &s) && s.ReturnValue;
    how = std::string("SetWeaponImmediately ") + eb.Name(cls) + (ok ? ": ok, holds " + Nm(Field<UObject*>(p, Pawn_Weapon)) : std::string(": refused"));
    return ok && Field<UObject*>(p, Pawn_Weapon);
}

void RestoreInventory(APawn* p) {
    EngineBridge& eb = EngineBridge::Get();
    UObject* inv = Field<UObject*>(p, Pawn_InvManager);
    if (inv && eb.IsLiveObject(inv) && !eb.IsPendingKill(inv) && eb.IsA(inv, "InventoryManager")) return;
    void* cls = Field<void*>(p, Pawn_InventoryManagerClass);
    if (!cls || !eb.IsLiveObject(static_cast<UObject*>(cls))) { Log("ClientDeathLE2: " + Nm(p) + " has no inventory and no InventoryManagerClass"); return; }
    const FVector l = eb.Location(p);
    Parms::ActorSpawn sp{};
    sp.SpawnClass = cls;
    sp.SpawnOwner = p;
    sp.SpawnLocation = { l.X, l.Y, l.Z };
    sp.bNoCollisionFail = 1;
    UObject* m = eb.Call(p, "Spawn", "Actor", &sp) ? static_cast<UObject*>(sp.ReturnValue) : nullptr;
    if (!m || !eb.IsLiveObject(m)) { Log("ClientDeathLE2: " + Nm(p) + " has no inventory; spawning " + Nm(static_cast<UObject*>(cls)) + " FAILED"); return; }
    Field<UObject*>(p, Pawn_InvManager) = m;
    SetupForParms su{};
    su.P = p;
    const bool setup = eb.Call(m, "SetupFor", "InventoryManager", &su);
    LoadoutParms lo{};
    const bool gotLoadout = eb.Call(p, "GetPawnLoadout", "BioPawn", &lo) && lo.ReturnValue;
    bool weapons = false;
    if (gotLoadout) {
        CreateWeaponsParms cw{};
        cw.ChkLoadout = lo.ReturnValue;
        weapons = eb.Call(p, "CreateWeapons", "BioPawn", &cw);
    }
    // v0.21.60 (me2-qa 002116: both get-ups logged 'weapon now none'; Jack armed 60 s later at the next scene, the Shepard copy 80 s
    // later by the host's next switch): CreateWeapons only fills the inventory, so the best weapon is taken at once
    bool best = false;
    if (weapons && !Field<UObject*>(p, Pawn_Weapon)) {
        BestWeaponParms bw{};
        bw.bForceADifferentWeapon = 1;
        best = eb.Call(m, "SwitchToBestWeapon", "InventoryManager", &bw);
    }
    std::string armed;
    if (weapons && !ArmNow(p, armed)) { s_arm = p; s_armUntilMs = EngineBridge::NowMs() + kArmMs; s_armTries = 0; armed += "; tried again each tick up to 5 s"; }
    const std::string res = StateNetLE2::RestoreResources(p, m);
    Log("ClientDeathLE2: " + Nm(p) + " had no inventory after its death: new " + Nm(m) + (setup ? "" : " (SetupFor FAILED)") + ", weapons " +
        (weapons ? "from " + Nm(static_cast<UObject*>(lo.ReturnValue)) : gotLoadout ? std::string("NOT made") : std::string("NOT made (no loadout)")) +
        ", weapon now " + Nm(Field<UObject*>(p, Pawn_Weapon)) + (best ? " (SwitchToBestWeapon)" : "") + (armed.empty() ? std::string() : " (" + armed + ")") + "; resources: " + res);
}

bool GetUp(APawn* p, double now) {
    EngineBridge& eb = EngineBridge::Get();
    // phase 1: Resurrect. A henchman the game's own way (SFXPawn_Henchman.Revive = Resurrect(1.0, false): out of its downed ragdoll;
    // QA 001241: Jack went down, and the instant Resurrect left him in a state Possess refused)
    if (!s_revived) {
        const bool hench = eb.IsA(p, "SFXPawn_Henchman");
        ResurrectParms r{};
        r.PercentOfHealthRegained = 1.0f;
        r.bIsInstantaneous = hench ? 0 : 1;
        const bool called = eb.Call(p, "Resurrect", "BioPawn", &r);
        UnDying(p);
        s_revived = true;
        s_possessAtMs = now + (hench ? kHenchUpMs : 0.0);
        Log("ClientDeathLE2: " + Nm(p) + (called ? (r.ReturnValue ? " resurrected" : " not resurrected (Resurrect false)") : " Resurrect FAILED") +
            (hench ? " (a henchman: out of its ragdoll first)" : "") + "; alive " + (eb.IsDownOrDead(p) ? "no" : "yes") + ", physics " +
            std::to_string(Field<uint8_t>(p, Actor_Physics)));
        float gone = 0;
        if (hench && !eb.IsDownOrDead(p) && FarFromHost(p, gone)) {   // v0.21.213: out of the void before it dies there again
            std::string how = "no ragdoll";
            const bool out = Field<uint8_t>(p, Actor_Physics) != kPhysRigidBody || EndRagdollLE2(p, how);
            const bool put = PutAtHost(p, 150.0f, 120.0f);
            Log("ClientDeathLE2: " + Nm(p) + " fell " + std::to_string(static_cast<int>(gone)) + " units from the host's Shepard: ragdoll " + (out ? "ended" : "did NOT end") +
                " (" + how + "), moved beside him: " + (put ? "OK" : "REFUSED"));
            if (out && put) s_possessAtMs = now + 300.0;
        }
        if (hench) return false;
    }
    if (now < s_possessAtMs) return false;
    const bool alive = !eb.IsDownOrDead(p);
    if (alive && Field<uint8_t>(p, Actor_Physics) == kPhysRigidBody) {   // still a ragdoll
        // v0.19.172 (QA 001254 P165-1: the Shepard copy's instant Resurrect left it at physics 10, so every try waited here and it gave
        // up): a henchman gets its own get-up time first; after that (or for any other pawn) we end the ragdoll ourselves
        if (eb.IsA(p, "SFXPawn_Henchman") && s_tries < 2) return false;
        std::string how;
        const bool out = EndRagdollLE2(p, how);
        Log("ClientDeathLE2: " + Nm(p) + "'s ragdoll " + (out ? "ended (" + how + ")" : "did NOT end"));
        if (!out) return false;
    }
    // phase 2: our PC on it again, also when it still names it (QA 001233: it did, but its PC stayed in its death state: a dark view,
    // no HUD, and TryToDrive refused); ME2: the AI off first (PortGame::BeforePossess). A failed Possess puts our PC back (EngineBridge).
    bool possessed = false;
    if (alive && !s_invDone) { s_invDone = true; RestoreInventory(p); }   // v0.21.58
    if (alive) {
        if (StateOf(p) == "Dying" || (Field<uint32_t>(p, Actor_Flags278) & Actor_bTearOff)) UnDying(p);
        // v0.19.169 (QA 001243: Possess(Jack) left our PC on the Shepard copy, unchanged: PlayerController.Possess's first check,
        // Engine.txt #3626, is `if (!PlayerReplicationInfo.bOnlySpectator)`; the death may leave it set)
        UObject* pri = eb.PC() ? Field<UObject*>(eb.PC(), Controller_PRI) : nullptr;
        if (pri && eb.IsLiveObject(pri) && (Field<uint32_t>(pri, PRI_Flags360) & PRI_bOnlySpectator)) {
            Field<uint32_t>(pri, PRI_Flags360) &= ~PRI_bOnlySpectator;
            Log("ClientDeathLE2: our PlayerReplicationInfo " + Nm(pri) + " was bOnlySpectator: cleared");
        }
        PortGame::BeforePossess(p);
        const std::string pcBefore = StateOf(eb.PC());
        possessed = eb.PossessWithPlayerController(p) && eb.PlayerPawn() == p;
        if (!possessed)
            Log("ClientDeathLE2: Possess " + Nm(p) + " refused: its state " + StateOf(p) + ", its controller " + Nm(eb.ControllerOf(p)) +
                ", our PC's state " + pcBefore + " -> " + StateOf(eb.PC()) + ", our pawn now " + Nm(eb.PlayerPawn()) +
                ", bOnlySpectator " + (pri && eb.IsLiveObject(pri) && (Field<uint32_t>(pri, PRI_Flags360) & PRI_bOnlySpectator) ? "on" : pri ? "off" : "(no PRI)"));
    }
    // beside the host's Shepard copy (when we play a squadmate it's PortSquad's LocalShepard)
    std::string where = "where it fell";
    if (alive && s_quickDeaths > 0 && s_haveSafe) {   // v0.21.163: it died again right after getting up where it fell
        Parms::SetLocation loc{ { s_safeAt.X, s_safeAt.Y, s_safeAt.Z + 20.0f }, 0 };
        if (eb.Call(p, "SetLocation", "Actor", &loc))
            where = "on our last safe spot (" + std::to_string(static_cast<int>(s_safeAt.X)) + ", " + std::to_string(static_cast<int>(s_safeAt.Y)) +
                    ", " + std::to_string(static_cast<int>(s_safeAt.Z)) + "; it died within 2 s of getting up where it fell)";
    }
    APawn* host = PortSquad::Get().LocalShepard();
    if (alive && host == p) {   // v0.19.165: we are the host's Shepard copy (the Hammerhead's driver): beside the host's vehicle copy
        if (APawn* copy = HammerLE2::HostCopy()) { HammerLE2::PlaceBeside(p, copy, 450.0f); where = "beside the host's Hammerhead"; }
        host = nullptr;
    }
    float off = 0;
    if (alive && host && host != p && eb.IsLiveObject(host) && FarFromHost(host, off)) {   // v0.21.213: our copy of him isn't where he is
        const bool put = PutAtHost(p, 150.0f, 120.0f);
        where = "beside the host's own position (our copy of his Shepard is " + std::to_string(static_cast<int>(off)) + " units off): " + (put ? "OK" : "REFUSED");
        host = nullptr;
    }
    if (alive && host && host != p && eb.IsLiveObject(host)) {
        const FVector h = eb.Location(host);
        const FRotator hr = eb.Rotation(host);
        const double yaw = (hr.Yaw & 0xFFFF) * (6.283185307179586 / 65536.0);
        const FVector at(h.X - static_cast<float>(std::cos(yaw) * 150.0 - std::sin(yaw) * 120.0),
                         h.Y - static_cast<float>(std::sin(yaw) * 150.0 + std::cos(yaw) * 120.0), h.Z + 20.0f);
        Parms::SetLocation loc{ { at.X, at.Y, at.Z }, 0 };
        if (eb.Call(p, "SetLocation", "Actor", &loc)) where = "beside the host's Shepard (" + Nm(host) + ")";
    }
    // the game-over's GUI mode, with no panel in it (QA 001224), off
    bool modeOff = false;
    if (alive && eb.CurrentGameMode() == kModeGui) {
        UObject* pc = eb.PC();
        UObject* mgr = (pc && eb.IsA(pc, "BioPlayerController")) ? Field<UObject*>(pc, BioPC_GameModeManager2) : nullptr;
        if (mgr && eb.IsLiveObject(mgr)) {
            ModeParms m{};
            m.Mode = kModeGui;
            modeOff = eb.Call(mgr, "DisableMode", "SFXGameModeManager", &m);
        }
    }
    Log("ClientDeathLE2: " + Nm(p) + (alive ? ": alive" : ": still dead") + (possessed ? ", ours" : ", NOT ours") + ", " + where +
        (modeOff ? ", the game-over GUI mode off" : "") + "; game mode now " + std::to_string(eb.CurrentGameMode()) +
        " (try " + std::to_string(s_tries) + ")");
    if (!alive && eb.IsA(p, "SFXPawn_Henchman")) s_revived = false;   // v0.21.213: dead again since the Resurrect: once more
    if (alive && possessed) { s_upAtMs = now; s_upWhere = eb.Location(p); s_upFell = where == "where it fell"; }
    return alive && possessed;
}
// v0.21.213 (003887): our own scene that ends after our squadmate was given back leaves it where the scene had it. Once our own scene is
// over (10 s at most after it), a squadmate we play that far from the host, who is in play, goes beside him.
// v0.21.218 (me2-qa 003924, Exp1Lvl4's opening: Garrus was given back 0.14 s before our own copy of the scene ended; its end put him from
// the origin to (-2123 582 -1539), where nothing holds him, and he fell 1027 units before the fall rule took him): the scene counts from
// before we have him back too, and a squadmate that falls after it with no floor within 1000 units under it goes beside the host at once
bool NoFloorBelow(APawn* p, bool falling = true) {
    EngineBridge& eb = EngineBridge::Get();
    UObject* pc = eb.PC();
    if (!pc || (falling && Field<uint8_t>(p, Actor_Physics) != Parms::PHYS_Falling)) return false;
    const FVector at = eb.Location(p);
    Parms::ActorTrace t{};
    t.TraceStart = { at.X, at.Y, at.Z + 40.0f };
    t.TraceEnd = { at.X, at.Y, at.Z - 1000.0f };
    return eb.Call(pc, "Trace", "Actor", &t) && !t.ReturnValue;   // world only: no pawn under us counts as a floor
}
// v0.21.220 (me2-qa 003935: moved beside the host 0.5 s after the scene he fell again: the floor's own levels, BioA_Exp1Lvl4_051/_060/_080,
// had gone here (003924's reading 1.3 s into the fall) and came back as he touched BioTriggerStream_6 again): put beside the host he is held
// still, the stream triggers he stands in are touched again, and he walks once there is a floor under him, or after 8 s
struct FloorWait { APawn* pawn = nullptr; uint64_t epoch = 0; double fromMs = 0, checkMs = 0; };
FloorWait s_floorWait;
void FloorWaitTick(double now) {
    FloorWait& w = s_floorWait;
    if (!w.pawn || now - w.checkMs < 50.0) return;
    w.checkMs = now;
    EngineBridge& eb = EngineBridge::Get();
    const int mode = static_cast<int>(eb.CurrentGameMode());
    if (w.epoch != eb.WorldEpoch() || !eb.IsLiveObject(w.pawn) || eb.IsPendingKill(w.pawn)) { w.pawn = nullptr; return; }
    const bool gone = PortSquad::Get().PossessedPawn() != w.pawn || eb.PlayerPawn() != w.pawn || eb.IsDownOrDead(w.pawn) ||
                      PortGame::IsCinematicMode(mode) || PortGame::IsConversationMode(mode);
    const bool floor = !gone && !NoFloorBelow(w.pawn, false), late = now - w.fromMs > 8000.0;
    if (!gone && !floor && !late) {
        if (Field<uint8_t>(w.pawn, Actor_Physics) != Physics_None) {
            Parms::SetPhysics none{ Physics_None, {} };
            eb.Call(w.pawn, "SetPhysics", "Actor", &none);
        }
        Field<FVector>(w.pawn, Actor_Velocity) = FVector(0, 0, 0);
        return;
    }
    if (Field<uint8_t>(w.pawn, Actor_Physics) == Physics_None) {
        Parms::SetPhysics walk{ Physics_Walking, {} };
        eb.Call(w.pawn, "SetPhysics", "Actor", &walk);
    }
    Log("ClientDeathLE2: our " + Nm(w.pawn) + " walks again after " + std::to_string(static_cast<int>(now - w.fromMs)) + " ms: " +
        (gone ? "it is in a scene or no longer ours" : floor ? "there is a floor under it" : "still NO floor under it"));
    w.pawn = nullptr;
}
// v0.21.340 (E4724-1, RUNT 004724, 004728, RUNT2 000381): on the Normandy our game let the deck go under a squadmate we had just taken back after a
// talk or the attack; the deck came again 1-2 s later, and he had fallen 270 units, to where nothing leads out. For 10 s after we take him (.337 fell after 2.4 to 3.4 s, RUNT 004733): falling with
// no floor within 200 units, he goes back to where he last stood and is held still, the levels that were shown here are asked for again, and he walks
// once there is a floor, or after 6 s at the latest. Once for each time we take him.
struct HandBack {
    APawn* pawn = nullptr;
    uint64_t epoch = 0;
    double takenMs = 0, heldMs = 0, askMs = 0, listMs = 0;
    bool done = true;
    FVector stood{};
    std::vector<std::string> shown;   // here before we took him, and as we did
};
HandBack s_back;
bool FloorNear(APawn* p) {
    EngineBridge& eb = EngineBridge::Get();
    const FVector at = eb.Location(p);
    Parms::ActorTrace t{};
    t.TraceStart = { at.X, at.Y, at.Z + 40.0f };
    t.TraceEnd = { at.X, at.Y, at.Z - 200.0f };
    UObject* pc = eb.PC();
    return !pc || !eb.Call(pc, "Trace", "Actor", &t) || t.ReturnValue;   // no answer: not our case
}
void HandBackTick(double now) {
    EngineBridge& eb = EngineBridge::Get();
    HandBack& b = s_back;
    if (b.epoch != eb.WorldEpoch()) { b = HandBack{}; b.epoch = eb.WorldEpoch(); }
    if (!eb.InGame() || eb.InMission() || !eb.WorldSettled()) { b.pawn = nullptr; b.done = true; b.heldMs = 0; return; }
    APawn* me = PortSquad::Get().PossessedPawn();
    if (!me) {
        if (b.heldMs > 0) Log("ClientDeathLE2: the squadmate we held for its floor is no longer ours");
        b.pawn = nullptr; b.done = true; b.heldMs = 0;
        if (now - b.listMs > 250.0) { b.listMs = now; b.shown = PortWorld::Get().VisibleLevelList(); }
        return;
    }
    if (me != b.pawn) {
        b.pawn = me; b.takenMs = now; b.heldMs = 0; b.askMs = 0; b.done = false;
        b.stood = eb.Location(me);
        for (const std::string& l : PortWorld::Get().VisibleLevelList())
            if (std::find(b.shown.begin(), b.shown.end(), l) == b.shown.end()) b.shown.push_back(l);
    }
    if (b.done) return;
    const int mode = static_cast<int>(eb.CurrentGameMode());
    const bool gone = !eb.IsLiveObject(me) || eb.IsPendingKill(me) || eb.PlayerPawn() != me || eb.IsDownOrDead(me) ||
                      PortGame::IsCinematicMode(mode) || PortGame::IsConversationMode(mode);
    if (b.heldMs <= 0) {
        if (gone || now - b.takenMs > 10000.0) { b.done = true; return; }
        const uint8_t ph = Field<uint8_t>(me, Actor_Physics);
        if (ph == Physics_Walking) { b.stood = eb.Location(me); return; }
        if (ph != Parms::PHYS_Falling || FloorNear(me)) return;
        b.heldMs = now;
        const float fell = b.stood.Z - eb.Location(me).Z;
        Parms::SetLocation sl{ { b.stood.X, b.stood.Y, b.stood.Z }, 0 };
        eb.Call(me, "SetLocation", "Actor", &sl);
        Log("ClientDeathLE2: the floor went under our " + Nm(me) + " " + std::to_string(static_cast<int>(now - b.takenMs)) + " ms after we took it back, " +
            std::to_string(static_cast<int>(fell)) + " units down: back where it stood: " + (sl.ReturnValue ? "OK" : "SetLocation refused") + "; held until there is a floor");
    }
    const bool floor = !gone && FloorNear(me), late = now - b.heldMs > 6000.0;
    if (!gone && !floor && !late) {
        if (Field<uint8_t>(me, Actor_Physics) != Physics_None) {
            Parms::SetPhysics none{ Physics_None, {} };
            eb.Call(me, "SetPhysics", "Actor", &none);
        }
        Field<FVector>(me, Actor_Velocity) = FVector(0, 0, 0);
        if (now - b.askMs > 1000.0) {
            b.askMs = now;
            const std::vector<std::string> vis = PortWorld::Get().VisibleLevelList();
            for (const std::string& l : b.shown)
                if ((_strnicmp(l.c_str(), "BioA_Nor", 8) == 0 || _strnicmp(l.c_str(), "BioD_Nor", 8) == 0) && std::find(vis.begin(), vis.end(), l) == vis.end())
                    PortSquad::Get().ShowLevel(l, "the floor went under our squadmate as we took it back", now);
        }
        return;
    }
    if (!eb.IsPendingKill(me) && Field<uint8_t>(me, Actor_Physics) == Physics_None) {
        Parms::SetPhysics walk{ Physics_Walking, {} };
        eb.Call(me, "SetPhysics", "Actor", &walk);
    }
    Log("ClientDeathLE2: our " + Nm(me) + " walks again after " + std::to_string(static_cast<int>(now - b.heldMs)) + " ms: " +
        (gone ? "it is in a scene or no longer ours" : floor ? "there is a floor under it" : "FINDING: still NO floor under it"));
    b.done = true;
    b.heldMs = 0;
}
// v0.21.220: which levels stop or start being shown here within 5 s of a scene, to the frame
void SceneLevelsLog(double now, double sceneMs) {
    static std::vector<std::string> s_shown;
    static int s_logs = 0;
    static uint64_t s_epoch = 0;
    EngineBridge& eb = EngineBridge::Get();
    if (s_epoch != eb.WorldEpoch()) { s_epoch = eb.WorldEpoch(); s_logs = 0; s_shown.clear(); }
    if (sceneMs <= 0 || now - sceneMs > 5000.0 || s_logs >= 20) { s_shown.clear(); return; }
    std::vector<std::string> shown = PortWorld::Get().VisibleLevelList();
    if (!s_shown.empty()) {
        std::string gone, come;
        for (const auto& s : s_shown) if (std::find(shown.begin(), shown.end(), s) == shown.end()) gone += " " + s;
        for (const auto& s : shown) if (std::find(s_shown.begin(), s_shown.end(), s) == s_shown.end()) come += " " + s;
        if (!gone.empty() || !come.empty()) {
            ++s_logs;
            Log("ClientDeathLE2: levels around a scene here:" + (gone.empty() ? std::string() : " no longer shown:" + gone) + (come.empty() ? std::string() : " shown now:" + come));
        }
    }
    s_shown.swap(shown);
}
void AfterOwnSceneTick(double now) {
    static double s_checkMs = 0, s_sceneMs = 0, s_levelsMs = 0;
    static uint64_t s_epoch = 0;
    static int s_logs = 0;
    EngineBridge& eb = EngineBridge::Get();
    FloorWaitTick(now);
    if (eb.WorldSettled()) {
        if (PortGame::IsCinematicMode(static_cast<int>(eb.CurrentGameMode()))) s_levelsMs = now;
        SceneLevelsLog(now, s_levelsMs);
    }
    if (s_floorWait.pawn) return;
    if (now - s_checkMs < 200.0) return;
    s_checkMs = now;
    if (s_epoch != eb.WorldEpoch()) { s_epoch = eb.WorldEpoch(); s_sceneMs = 0; s_logs = 0; }
    APawn* me = PortSquad::Get().PossessedPawn();
    if (!eb.WorldSettled()) { s_sceneMs = 0; return; }
    const int mode = static_cast<int>(eb.CurrentGameMode());
    if (PortGame::IsCinematicMode(mode) || PortScenes::Get().OurCinematicPlaying(nullptr)) { s_sceneMs = now; return; }   // v0.21.218: lent or not
    if (!me || !eb.IsLiveObject(me) || eb.IsPendingKill(me) || eb.PlayerPawn() != me) return;
    if (s_sceneMs <= 0 || PortSquad::Get().HostInCinematic()) return;
    if (now - s_sceneMs > 10000.0) { s_sceneMs = 0; return; }
    float d = 0;
    if (eb.IsDownOrDead(me)) return;
    const bool far_ = FarFromHost(me, d);
    if (!far_ && (d <= 0.0f || !NoFloorBelow(me))) return;   // d 0: the host's place isn't known
    const bool ok = PutAtHost(me, 150.0f, 120.0f) || PutAtHost(me, 0.0f, 0.0f);
    std::string held;
    if (ok) {
        const bool noFloor = NoFloorBelow(me, false);
        Parms::SetPhysics ph{ noFloor ? Physics_None : Physics_Walking, {} };
        eb.Call(me, "SetPhysics", "Actor", &ph);
        s_sceneMs = 0;
        if (noFloor) {
            s_floorWait = FloorWait{ me, eb.WorldEpoch(), now, now };
            LevelKeepLE2::StopHolding("our squadmate has no floor after a scene");
            const std::string touched = LevelKeepLE2::TouchTriggersAround(me);
            held = "; no floor there either: held still, stream triggers touched again: " + (touched.empty() ? std::string("none around it") : touched);
        }
    }
    if (s_logs++ < 10) Log("ClientDeathLE2: our own scene ended with our " + Nm(me) + " " + std::to_string(static_cast<int>(d)) +
                           " units from the host's Shepard, who is in play" + (far_ ? "" : ", falling with no floor under it") + ": moved beside him: " + (ok ? "OK" : "REFUSED") + held);
}
} // namespace

void Tick() {
    EngineBridge& eb = EngineBridge::Get();
    NetManager& net = NetManager::Get();
    if (eb.MapName() != s_map) { s_map = eb.MapName(); s_last = nullptr; s_arm = nullptr; Reset(); }
    if (!net.IsClient() || !net.IsHandshaken() || !eb.WorldInfo()) { if (s_dead) Reset(); return; }   // not InGame(): a dead pawn may leave us none
    const double now = EngineBridge::NowMs();
    if (!s_dead) HandBackTick(now);        // v0.21.340
    if (!s_dead) AfterOwnSceneTick(now);   // v0.21.213
    {   // v0.21.63 (me2-qa 002156: after the launch the client's possessed Garrus held no weapon, with a rifle, a sniper rifle and the
        // NukeLauncher in its inventory): a possessed squadmate on foot, alive, outside scenes, empty-handed for 3 s takes its first weapon
        static APawn* s_emptyPawn = nullptr;
        static double s_emptySinceMs = 0;
        static int s_emptyLogs = 0;
        static double s_sceneMs = 0;   // v0.21.68: the last tick in a conversation or cinematic mode
        static double s_menuMs = 0;    // v0.21.117: the last tick in a menu mode (the pre-mission Powers / Squad Weapons screens)
        // v0.21.79 (me2-qa 002381: V263.armed 3 s after the join's claim of Miranda, who held nothing when we took her): a squadmate taken less
        // than 5 s ago is armed after 1 s, and that is no fault when it works
        static APawn* s_takenPawn = nullptr;
        static double s_takenMs = 0;
        APawn* mine = PortSquad::Get().PossessedPawn();
        if (mine != s_takenPawn) { s_takenPawn = mine; s_takenMs = now; }
        const int mode = eb.CurrentGameMode();
        if (PortGame::IsCinematicMode(mode) || PortGame::IsConversationMode(mode)) s_sceneMs = now;
        if (PortGame::IsMenuMode(mode)) s_menuMs = now;
        // v0.21.71 (me2-qa 002299: V263.armed at 15:13:02, 3 s after the launch's arrival matinee let our Garrus go with the game mode
        // never Cinematic): a matinee holding our pawn (PHYS_Interpolating) is a scene too; its weapon tracks
        // (SFXInterpTrackSetWeaponInstant) and anim control can leave it empty-handed
        if (mine && eb.IsLiveObject(mine) && Field<uint8_t>(mine, Actor_Physics) == Physics_Interpolating) s_sceneMs = now;
        const bool watch = mine && mine == eb.PlayerPawn() && !s_dead && !s_arm && eb.IsLiveObject(mine) && !eb.IsPendingKill(mine) &&
                           !eb.IsA(mine, "Vehicle") && !eb.IsDownOrDead(mine) && Field<UObject*>(mine, Pawn_InvManager) &&
                           Field<uint8_t>(mine, Actor_Physics) != Physics_Interpolating &&   // v0.21.71: not while a matinee holds it
                           !PortGame::IsCinematicMode(mode) && !PortGame::IsConversationMode(mode) && eb.InGame() && eb.InMission();   // hubs carry none
        if (!watch || Field<UObject*>(mine, Pawn_Weapon)) { s_emptyPawn = nullptr; s_emptySinceMs = 0; }
        else if (mine != s_emptyPawn) {
            s_emptyPawn = mine; s_emptySinceMs = now;
            // v0.21.68 (me2-qa 002208/002269: V263.armed 3 s after each host conversation that borrowed our squadmate): ME2's
            // conversations put their participants' weapons away (BioConversation.m_bRemoveWeapons, native; SFXGame.txt #6654), and the
            // client's copy of the host's talk ends without the game's own end (it is given back and cleared), so nothing draws it
            // again. Empty-handed within 5 s of a scene's end is that case: armed at once, not a fault. Otherwise the 3 s net below.
            // v0.21.117 (me2-qa 002956, Jacob's loyalty mission: V263.armed 3 s after the client closed its pre-mission Powers and
            // Squad Weapons screens, game mode back to 0 at 21:04:46.8; Shepard's copy was empty-handed at the same moment): closing
            // the squad weapons screen re-equips the squad and leaves our possessed squadmate holding nothing. Within 5 s of a menu
            // mode it is armed at once too.
            const bool afterScene = s_sceneMs > 0 && now - s_sceneMs < 5000.0;
            const bool afterMenu = s_menuMs > 0 && now - s_menuMs < 5000.0;
            if (afterScene || afterMenu) {
                std::string how;
                const bool armed = ArmNow(mine, how);
                if (s_emptyLogs < 10) { ++s_emptyLogs; Log("ClientDeathLE2: our " + Nm(mine) + " holds no weapon as " + (afterScene ? "a scene ends (the conversation put it away): " : "a menu closes (the squad weapons screen re-equips): ") + how + (armed ? "" : " (NOT armed; the 3 s net follows)")); }
            }
        }
        else if (s_emptySinceMs > 0 && now - s_emptySinceMs >= (s_emptySinceMs - s_takenMs < 5000.0 ? 1000.0 : 3000.0)) {
            const bool justTaken = s_emptySinceMs - s_takenMs < 5000.0;
            const std::string spell = justTaken ? "1 s after we took control" : "3 s in a mission";
            s_emptySinceMs = 0;   // once per empty spell
            std::string how;
            const bool armed = ArmNow(mine, how);
            const bool none = how.find("no weapon among them") != std::string::npos;   // nothing to hold: not this fault
            COOP_EXPECT_MSG(none || (justTaken && armed), "V263.armed", Nm(mine) + " (ours) held no weapon for " + spell + ": " + how);
            if (s_emptyLogs < 10) { ++s_emptyLogs; Log("ClientDeathLE2: our " + Nm(mine) + " held no weapon for " + spell + ": " + how + (armed ? "" : " (NOT armed)")); }
        }
    }
    {   // v0.21.75 (me2-qa 002337: our Miranda fell to z -172,000 for 50 s; the floor's level was never shown, its stream trigger being held
        // back for a scene): our squadmate, falling fast and 1000 units down, out of scenes, is put beside the host and no trigger is
        // held for 15 s. The floor there may still be loading: it falls again and is put back again, 5 times; then every 10 s.
        static APawn* s_fallPawn = nullptr;
        static double s_groundMs = 0, s_nextPutMs = 0;
        static float s_topZ = 0;
        static int s_puts = 0, s_putLogs = 0;
        APawn* mine = PortSquad::Get().PossessedPawn();
        const int mode = eb.CurrentGameMode();
        const bool falling = mine && mine == eb.PlayerPawn() && !s_dead && eb.IsLiveObject(mine) && !eb.IsPendingKill(mine) && !eb.IsA(mine, "Vehicle") &&
                             Field<uint8_t>(mine, Actor_Physics) == Parms::PHYS_Falling && eb.InMission() && eb.WorldSettled() &&
                             !PortGame::IsCinematicMode(mode) && !PortGame::IsConversationMode(mode);
        if (!falling) {
            s_fallPawn = nullptr;
            if (s_groundMs <= 0) s_groundMs = now;
            if (now - s_groundMs > 3000.0) { s_puts = 0; s_nextPutMs = 0; }
        } else {
            s_groundMs = 0;
            const float z = eb.Location(mine).Z;
            if (mine != s_fallPawn || z > s_topZ) { s_fallPawn = mine; s_topZ = z; }
            TransformSample hs;
            APawn* host = PortSquad::Get().LocalShepard();
            // v0.21.166 (me2-qa 003398): with the host on another map its samples are that map's: our last safe spot instead
            const bool otherMap = !PortWorld::Get().HostMap().empty() && !PortWorld::Get().SameMapAsHost();
            if (otherMap && s_topZ - z > 1000.0f && eb.Velocity(mine).Z < -800.0f && now >= s_nextPutMs) {
                s_nextPutMs = now + 10000.0;
                bool ok = false;
                if (s_haveSafe) {
                    Parms::SetLocation loc{ { s_safeAt.X, s_safeAt.Y, s_safeAt.Z + 20.0f }, 0 };
                    ok = eb.Call(mine, "SetLocation", "Actor", &loc) && loc.ReturnValue;
                    if (ok) Field<FVector>(mine, Actor_Velocity) = FVector(0, 0, 0);
                }
                s_fallPawn = nullptr;
                if (s_putLogs < 20) { ++s_putLogs; Log("ClientDeathLE2: our " + Nm(mine) + " fell " + std::to_string(static_cast<int>(s_topZ - z)) +
                    " units with the host on another map: " + (s_haveSafe ? (ok ? "put on our last safe spot" : "our last safe spot REFUSED") : std::string("no safe spot known"))); }
            } else if (!otherMap && s_topZ - z > 1000.0f && eb.Velocity(mine).Z < -800.0f && now >= s_nextPutMs && host && host != mine && eb.IsLiveObject(host) &&
                PortSquad::Get().RemoteSample(0, now, hs) && hs.vel[2] > -500.0f) {   // not while the host falls too
                LevelKeepLE2::StopHolding("our squadmate falls out of the level");
                const float fell = s_topZ - z;
                const FVector fellAt = eb.Location(mine);   // v0.21.229
                const double yaw = (hs.yaw & 0xFFFF) * (6.283185307179586 / 65536.0);
                const double back = (hs.flags & MovementFlags::HostVehicle) ? 450.0 : 150.0;
                Parms::SetLocation loc{ { hs.pos[0] - static_cast<float>(std::cos(yaw) * back - std::sin(yaw) * 120.0),
                                          hs.pos[1] - static_cast<float>(std::sin(yaw) * back + std::cos(yaw) * 120.0), hs.pos[2] + 20.0f }, 0 };
                bool ok = eb.Call(mine, "SetLocation", "Actor", &loc) && loc.ReturnValue;
                if (!ok) {   // no room there: the host's own spot
                    loc = Parms::SetLocation{ { hs.pos[0], hs.pos[1], hs.pos[2] + 20.0f }, 0 };
                    ok = eb.Call(mine, "SetLocation", "Actor", &loc) && loc.ReturnValue;
                }
                if (ok) Field<FVector>(mine, Actor_Velocity) = FVector(0, 0, 0);
                s_fallPawn = nullptr;
                ++s_puts;
                s_nextPutMs = now + (!ok ? 1000.0 : s_puts >= 5 ? 10000.0 : 0.0);
                COOP_EXPECT_MSG(false, "V275.fell", "our " + Nm(mine) + " fell " + std::to_string(static_cast<int>(fell)) + " units out of the level");
                if (s_putLogs < 20) {
                    ++s_putLogs;
                    Log("ClientDeathLE2: our " + Nm(mine) + " fell " + std::to_string(static_cast<int>(fell)) + " units (z " + std::to_string(static_cast<int>(z)) +
                        ", at " + std::to_string(static_cast<int>(fellAt.X)) + ", " + std::to_string(static_cast<int>(fellAt.Y)) + "): put beside the host: " + (ok ? "OK" : "REFUSED") + " (" + std::to_string(s_puts) + ")");
                }
            }
        }
    }
    {   // v0.21.64 (me2-qa 002165: the probe's shoot read 'controller state PlayerFalling' while our possessed Garrus stood on the floor;
        // PlayerFalling leaves it to PlayerWalking only on Landed): our PlayerController in PlayerFalling for 2 s while our possessed
        // squadmate walks (PHYS_Walking) is put in PlayerWalking; COOP_EXPECT V264.pcstate fails each time it is needed
        static double s_nextMs = 0, s_fallSinceMs = 0;
        static int s_pcLogs = 0;
        APawn* mine = PortSquad::Get().PossessedPawn();
        UObject* pc = eb.PC();
        if (now >= s_nextMs) {
            s_nextMs = now + 500.0;
            const bool walking = mine && mine == eb.PlayerPawn() && pc && eb.IsLiveObject(mine) && !eb.IsA(mine, "Vehicle") &&
                                 Field<uint8_t>(mine, Actor_Physics) == Physics_Walking;
            // v0.21.70 (me2-qa 002282: 'its state BioPawn' 3 s after a room move): BioPawn.FallingState.BeginState calls
            // BioPlayerController.PawnFalling, and only LandingState.EndState calls PawnLanded (SFXGame.txt #8200, #8208). A pawn that
            // leaves FallingState straight for its default state (the room move's teleport) never lands for us. A walking pawn in
            // neither FallingState nor LandingState under a PlayerFalling controller is that missed landing: walked at once, logged,
            // not a fault. The 2 s net (V264.pcstate) stays for a pawn still in one of those states.
            const std::string pcState = walking ? StateOf(pc) : std::string();
            const std::string pawnState = pcState == "PlayerFalling" ? StateOf(mine) : std::string();
            const bool missedLanding = pcState == "PlayerFalling" && pawnState != "FallingState" && pawnState != "LandingState";
            if (pcState != "PlayerFalling") s_fallSinceMs = 0;
            else if (!missedLanding && s_fallSinceMs == 0) s_fallSinceMs = now;
            else if (missedLanding || now - s_fallSinceMs >= 2000.0) {
                s_fallSinceMs = 0;
                GotoStateParms g{};
                FNameRaw walk{};
                const bool ok = eb.FindName("PlayerWalking", walk) && (g.NewState = walk, eb.Call(pc, "GotoState", "Object", &g));
                const std::string after = StateOf(pc);
                if (missedLanding) {
                    if (s_pcLogs < 10) { ++s_pcLogs; Log("ClientDeathLE2: our PlayerController was left in PlayerFalling while " + Nm(mine) + " walks in state " + pawnState + " (it left FallingState without landing for us): GotoState PlayerWalking " + (ok ? "called, now " + after : std::string("FAILED"))); }
                } else {
                    COOP_EXPECT_MSG(false, "V264.pcstate", "our PlayerController stayed in PlayerFalling 2 s while " + Nm(mine) + " walked (its state " + pawnState + "); now " + after);
                    if (s_pcLogs < 10) { ++s_pcLogs; Log("ClientDeathLE2: our PlayerController was in PlayerFalling for 2 s while " + Nm(mine) + " walked (its state " + pawnState + "): GotoState PlayerWalking " + (ok ? "called, now " + after : std::string("FAILED"))); }
                }
            }
        }
    }
    if (s_arm) {   // v0.21.61
        std::string how;
        ++s_armTries;
        if (!eb.IsLiveObject(s_arm) || eb.IsPendingKill(s_arm) || eb.IsDownOrDead(s_arm)) {
            Log("ClientDeathLE2: arming the got-up pawn given up: gone or down again");
            s_arm = nullptr;
        } else if (ArmNow(s_arm, how)) {
            Log("ClientDeathLE2: " + Nm(s_arm) + " armed after " + std::to_string(s_armTries) + " tick(s): " + how);
            s_arm = nullptr;
        } else if (now > s_armUntilMs) {
            Log("ClientDeathLE2: " + Nm(s_arm) + " still holds no weapon after " + std::to_string(s_armTries) + " tick(s): " + how);
            s_arm = nullptr;
        }
    }
    APawn* me = eb.PlayerPawn();
    if (me && eb.IsLiveObject(me) && !eb.IsA(me, "Vehicle") && eb.IsA(me, "BioPawn") && !eb.IsDownOrDead(me)) {
        // v0.19.171 (QA 001249 P165-1: the Hammerhead's driver is still our pawn after its death, so this fired right after Resurrect and
        // phase 2 (Possess, mode 7 off) never ran: the death view stayed): only before our own revive; after it, phase 2 decides
        if (s_dead && me == s_dead && !s_revived) { Log("ClientDeathLE2: " + Nm(me) + " is up again"); Reset(); }
        s_last = me;
        // v0.21.163: a safe spot is one we stood on, walking, for 2 s, away from our last get-up spot
        if (!s_dead) {
            if (Field<uint8_t>(me, Actor_Physics) != Physics_Walking) s_walkSinceMs = 0;
            else if (s_walkSinceMs == 0) s_walkSinceMs = now;
            else if (now - s_walkSinceMs >= 2000.0) { s_safeAt = eb.Location(me); s_haveSafe = true; }
            if (s_quickDeaths > 0 && s_upAtMs > 0 && now - s_upAtMs > 10000.0) s_quickDeaths = 0;
        }
        if (!s_dead) return;
    }
    // dead here: our pawn, or (unpossessed by its death) the last one we had
    APawn* p = (me && !eb.IsA(me, "Vehicle")) ? me : s_last;
    if (!s_dead) {
        if (!p || !eb.IsLiveObject(p) || eb.IsPendingKill(p) || !eb.IsA(p, "BioPawn") || !eb.IsDownOrDead(p)) return;
        s_dead = p;
        s_deadSinceMs = now;
        s_tries = 0;
        s_walkSinceMs = 0;
        if (s_upFell && s_upAtMs > 0 && now - s_upAtMs < 2000.0) {   // v0.21.163
            if (s_quickDeaths++ < 3)
                Log("ClientDeathLE2: died again " + std::to_string(static_cast<int>(now - s_upAtMs)) + " ms after getting up where it fell; " +
                    (s_haveSafe ? "the next get-up is on our last safe spot" : "no safe spot known yet"));
        } else s_quickDeaths = 0;
        Log("ClientDeathLE2: our " + Nm(p) + " died on our screen (game mode " + std::to_string(eb.CurrentGameMode()) + "); up again beside the host in " +
            std::to_string(static_cast<int>(kGetUpMs / 1000)) + " s (the host's copy never died)");
        GameState::Get().SetStatus("You went down on your screen. You get up beside the host in a few seconds.");
        // v0.19.166 (QA 001239: the client crashed ~50 ms after a possessed squadmate's death, MassEffect2.exe+0xac7eab, a native
        // reading Controller.Pawn (+0x294) and that pawn's +0x480 with no None check): the death took our PC off the pawn. Our PC gets
        // the host's Shepard copy at once (in this tick, before the next native reads it); the dead one is ours again when it gets up.
        if (!eb.PlayerPawn() || eb.PlayerPawn() == p) {
            APawn* shep = PortSquad::Get().LocalShepard();
            if (shep && shep != p && eb.IsLiveObject(shep) && !eb.IsPendingKill(shep) && !eb.IsDownOrDead(shep)) {
                const bool ok = eb.PossessWithPlayerController(shep) && eb.PlayerPawn() == shep;
                Log("ClientDeathLE2: our PlayerController " + std::string(ok ? "on" : "could NOT be put on") + " the host's Shepard copy " + Nm(shep) +
                    " meanwhile (it had " + (eb.PlayerPawn() ? Nm(eb.PlayerPawn()) : std::string("no pawn")) + ")");
            }
        }
        return;
    }
    if (!eb.IsLiveObject(s_dead) || eb.IsPendingKill(s_dead)) {
        Log("ClientDeathLE2: our dead " + Nm(s_dead) + " is gone; nothing to get up (PortSquad takes the squadmate again when it's there)");
        Reset();
        return;
    }
    KeepBodyAtHost(now);   // v0.21.213
    if (now - s_deadSinceMs < kGetUpMs || now < s_nextTryMs) return;
    if (s_revived && now < s_possessAtMs) return;
    s_nextTryMs = now + (s_revived ? kRetryMs : 250.0);
    if (s_revived) ++s_tries;
    if (GetUp(s_dead, now)) {
        GameState::Get().SetStatus("You're up again beside the host.");
        Reset();
        return;
    }
    if (s_tries >= kMaxTries) {
        Log("ClientDeathLE2: " + Nm(s_dead) + " didn't get up after " + std::to_string(s_tries) + " tries; left as it is");
        GameState::Get().SetStatus("Your character couldn't get up here. Leave and rejoin the session to come back.");
        Reset();
    }
}

void ProbeSelfDie(const std::string& arg) {
    EngineBridge& eb = EngineBridge::Get();
    APawn* me = eb.PlayerPawn();
    if (!NetManager::Get().IsClient() && arg != "force") { Log("ClientDeathLE2: selfdie is for a client (`selfdie force` here really kills our pawn)"); return; }
    if (!me || !eb.IsA(me, "BioPawn")) { Log("ClientDeathLE2: selfdie: our pawn " + Nm(me) + " is no BioPawn"); return; }
    eb.SetMin1Health(me, false);
    // v0.19.165 (QA 001233: a 1e6 hit left Jack at full bars): the game's own death, BioPawn.Died, as PortRevive's co-op death does
    eb.SetHealth(me, 0.0f);
    Parms::Died d{};
    d.DamageType = eb.FindClass("SFXDamageType_Default");
    const FVector l = eb.Location(me);
    d.HitLocation = { l.X, l.Y, l.Z };
    const bool ok = eb.Call(me, "Died", "BioPawn", &d);
    Log("ClientDeathLE2: selfdie: " + Nm(me) + " Died (" + (ok ? "called" : "FAILED") + "); dead " +
        (eb.IsDownOrDead(me) ? "yes" : "no") + ", game mode " + std::to_string(eb.CurrentGameMode()));
}

} // namespace ClientDeathLE2
} // namespace ME3Coop
