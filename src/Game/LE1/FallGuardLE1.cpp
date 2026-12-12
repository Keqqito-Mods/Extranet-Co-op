// v0.20.133: see FallGuardLE1.hpp. Dump references (E:\ME LE 1 Dump): SFXGame.txt BioVehicleBase.SetExitingSquadLocation #24671 and
// BioVehicleBehaviorBase.SquadExit #24511 (native: the host's own unload), Engine.txt Pawn.FellOutOfWorld #17997; SDK LE1
// Engine_classes.h AActor bCollideWorld (0x274, 0x20000000), AZoneInfo.KillZ (0x28C).
#include "FallGuardLE1.hpp"

#include <cmath>
#include <cstdio>
#include <string>
#include <utility>
#include <vector>

#include "Core/Log.hpp"
#include "GameState.hpp"
#include "Network/NetManager.hpp"
#include "PortSquad.hpp"
#include "MakoGunnerLE1.hpp"
#include "PortGame.hpp"
#include "SdkLayout.hpp"

namespace ME3Coop {
using namespace Sdk;

namespace FallGuardLE1 {
namespace {
constexpr uint32_t kCollideWorld = 0x20000000;   // AActor.bCollideWorld in the word at Actor_CollideFlags (SDK LE1)
static_assert(Actor_CollideFlags == 0x0274, "AActor collision word (LE1)");
constexpr float kFarBelowHost = 2500.0f;         // falling this far below the host's Shepard counts as lost
constexpr double kLostForMs = 3000.0;            // "after a few seconds" (the user's 48da736d)

double s_lostSinceMs = 0;
double s_cooldownUntilMs = 0;
int s_logs = 0;
void FLog(const std::string& s) { if (s_logs < 80 && ++s_logs) Log("FallGuardLE1: " + s); }

std::string Fmt(const char* f, double a, double b, double c) {
    char buf[96];
    snprintf(buf, sizeof(buf), f, a, b, c);
    return buf;
}

// The floor under `at` (from 400 above to 2000 below); false = none found
bool FloorUnder(const FVector& at, FVector& floor) {
    EngineBridge& eb = EngineBridge::Get();
    UObject* pc = eb.PC();
    if (!pc) return false;
    Parms::ActorTrace t{};
    t.TraceStart = { at.X, at.Y, at.Z + 400.0f };
    t.TraceEnd = { at.X, at.Y, at.Z - 2000.0f };
    t.bTraceActors = 0;
    if (!eb.Call(pc, "Trace", "Actor", &t) || !t.ReturnValue) return false;
    floor = FVector(t.HitLocation.X, t.HitLocation.Y, t.HitLocation.Z);
    return true;
}

// Our pawn on the floor beside the host's Shepard (as mirrored here), its world collision and physics back. True = placed.
bool PlaceBesideHost(APawn* pawn, const char* why) {
    EngineBridge& eb = EngineBridge::Get();
    APawn* host = PortSquad::Get().LocalShepard();
    if (!pawn || !host || host == pawn) { FLog(std::string("can't place our pawn (") + why + "): no host's Shepard here"); return false; }
    const FVector hp = eb.Location(host);
    // v0.21.128 (me1-qa 001788: our pawn was put at (-150, -120, 0): the host's copy stood at the origin, parked for a scene)
    if (std::fabs(hp.X) < 1.0f && std::fabs(hp.Y) < 1.0f && std::fabs(hp.Z) < 1.0f) { FLog(std::string("can't place our pawn (") + why + "): the host's Shepard here stands at the origin (parked)"); return false; }
    const double yaw = eb.Rotation(host).Yaw * (3.14159265358979 / 32768.0);
    // v0.20.136 (ME1 QA 001267: Wrex was put inside the Mako the host had just left): spots around the host's Shepard (behind
    // left first, as before), each needing a clear line from the host with actors on, so a vehicle beside the host is skipped
    static const float kSpots[][2] = { { 150, 120 }, { 150, -120 }, { 250, 0 }, { -150, 120 }, { -150, -120 }, { 0, 220 }, { 0, -220 } };
    FVector spot = hp;
    bool clear = false;
    UObject* pc = eb.PC();
    for (const auto& k : kSpots) {
        const FVector c(hp.X - static_cast<float>(std::cos(yaw) * k[0] - std::sin(yaw) * k[1]),
                        hp.Y - static_cast<float>(std::sin(yaw) * k[0] + std::cos(yaw) * k[1]), hp.Z);
        Parms::ActorTrace t{};
        t.TraceStart = { hp.X, hp.Y, hp.Z };
        t.TraceEnd = { c.X, c.Y, c.Z };
        t.bTraceActors = 1;
        UObject* hit = nullptr;
        if (pc && eb.Call(pc, "Trace", "Actor", &t)) hit = static_cast<UObject*>(t.ReturnValue);
        if (hit && hit != pawn && hit != host) continue;
        spot = c;
        clear = true;
        break;
    }
    if (!clear) FLog("no clear spot around the host's Shepard; the first one is used");
    if (!clear) spot = FVector(hp.X - static_cast<float>(std::cos(yaw) * 150.0 - std::sin(yaw) * 120.0),
                               hp.Y - static_cast<float>(std::sin(yaw) * 150.0 + std::cos(yaw) * 120.0), hp.Z);
    FVector floor;
    const bool haveFloor = FloorUnder(spot, floor) || (FloorUnder(hp, floor) && ((spot = hp), true));
    if (haveFloor) spot.Z = floor.Z + 100.0f;   // a standing pawn's half height above the floor, the walk settles it
    {
        Parms::SetBase b{};
        eb.Call(pawn, "SetBase", "Actor", &b);
    }
    Field<uint32_t>(pawn, Actor_CollideFlags) |= kCollideWorld;
    Parms::SetCollision c{ 1, 1, 0 };
    eb.Call(pawn, "SetCollision", "Actor", &c);
    if (Field<uint32_t>(pawn, Actor_HiddenFlags) & Actor_bHidden) {
        Parms::SetHidden h{ 0 };
        eb.Call(pawn, "SetHidden", "Actor", &h);
    }
    Parms::SetLocation loc{ { spot.X, spot.Y, spot.Z }, 0 };
    eb.Call(pawn, "SetLocation", "Actor", &loc);
    Field<FVector>(pawn, Actor_Velocity) = FVector(0, 0, 0);
    Parms::SetPhysics ph{ Physics_Falling, {} };
    eb.Call(pawn, "SetPhysics", "Actor", &ph);
    FLog(std::string("our ") + eb.NameWithNumber(pawn) + " put beside the host's Shepard (" + why + "): " +
         Fmt("(%.0f, %.0f, %.0f)", spot.X, spot.Y, spot.Z) + (loc.ReturnValue ? "" : " (SetLocation refused)") +
         (haveFloor ? "" : " (no floor found under it)"));
    return loc.ReturnValue != 0;
}
} // namespace

// v0.20.136 (ME1 QA 001267): see PortGame::OwnShepard. Our PC held our copy of the host's Mako when we took our squadmate, so
// that copy stood for our Shepard (the host's Shepard's transforms, weapon and holster went to it). Once the host has sent no Mako
// state for 1.5 s (it sends one a second while it drives), our Shepard is the Mako's driver, its in-vehicle state cleared.
// v0.21.33 (the 17 Nov G3: the host clicked "return to the Normandy" and cancelled; its Mako state stopped a moment, our Shepard became
// the Mako's driver, and when the host drove on it stayed the driver for good, "Shepard repeating an animation in the Mako's place"):
// the switch is remembered, and when the host's Mako state is back, the driver goes back into our copy of the Mako, which is our
// Shepard again
APawn* s_switchVeh = nullptr;
APawn* s_switchDriver = nullptr;
uint64_t s_switchEpoch = 0;
APawn* OwnShepardLE1(APawn* pawn) {
    EngineBridge& eb = EngineBridge::Get();
    if (pawn && pawn == s_switchDriver && NetManager::Get().IsClient() && MakoGunnerLE1::MsSinceHostInMako() < 1500.0) {
        APawn* v = s_switchVeh;
        const bool vOk = v && s_switchEpoch == eb.WorldEpoch() && eb.IsLiveObject(v) && !eb.IsPendingKill(v) && eb.IsA(v, "BioVehicleBase");
        s_switchDriver = nullptr; s_switchVeh = nullptr;
        if (vOk) {
            Parms::SetPhysics ph{ 0, {} };
            eb.Call(pawn, "SetPhysics", "Actor", &ph);
            Field<uint32_t>(pawn, Actor_CollideFlags) &= ~kCollideWorld;
            Parms::SetBase b{};
            b.NewBase = v;
            eb.Call(pawn, "SetBase", "Actor", &b);
            Parms::SetHidden h{ 1 };
            eb.Call(pawn, "SetHidden", "Actor", &h);
            FLog("the host is in the Mako again: our Shepard is our copy of it, " + eb.NameWithNumber(v) + ", again (its driver " + eb.NameWithNumber(pawn) + " back inside)");
            return v;
        }
    }
    if (!pawn || !NetManager::Get().IsClient() || !eb.IsA(pawn, "BioVehicleBase") || MakoGunnerLE1::MsSinceHostInMako() < 1500.0) return pawn;
    APawn* d = Field<APawn*>(pawn, Vehicle_Driver);
    if (!d || d == pawn || !eb.IsLiveObject(d) || eb.IsPendingKill(d) || !eb.IsA(d, "BioPawn")) {
        static APawn* s_noted = nullptr;
        if (s_noted != pawn) { s_noted = pawn; FLog("our Shepard is " + eb.NameWithNumber(pawn) + ", a vehicle with no driver: kept"); }
        return pawn;
    }
    const uint32_t col = Field<uint32_t>(d, Actor_CollideFlags);
    FLog("our Shepard was " + eb.NameWithNumber(pawn) + " (our copy of the host's Mako); now its driver " + eb.NameWithNumber(d) + " (physics " +
         std::to_string(Field<uint8_t>(d, Actor_Physics)) + ", collide world " + ((col & kCollideWorld) ? "on" : "off") + ", hidden " +
         ((Field<uint32_t>(d, Actor_HiddenFlags) & Actor_bHidden) ? "yes" : "no") + "): it mirrors the host's Shepard");
    Parms::SetBase b{};
    eb.Call(d, "SetBase", "Actor", &b);
    Field<uint32_t>(d, Actor_CollideFlags) |= kCollideWorld;
    if (Field<uint32_t>(d, Actor_HiddenFlags) & Actor_bHidden) {
        Parms::SetHidden h{ 0 };
        eb.Call(d, "SetHidden", "Actor", &h);
    }
    Field<FVector>(d, Actor_Velocity) = FVector(0, 0, 0);
    Parms::SetPhysics ph{ Physics_Walking, {} };
    eb.Call(d, "SetPhysics", "Actor", &ph);
    s_switchVeh = pawn; s_switchDriver = d; s_switchEpoch = eb.WorldEpoch();   // v0.21.33: for the way back
    return d;
}
const bool s_ownShepardRegistered = (PortGame::RegisterOwnShepard(&OwnShepardLE1), true);

// v0.21.54 (F2, me1-qa 001557: after the Eden Ashley intro our Kaidan, lent to the host's scene while our own copy of it played,
// stood in an A-pose with its anim times frozen): before we take our squadmate, a matinee's anim control left on it
// (BioPawnBehavior.m_bInMatinee still set, so FinishAnimControl never ran for it) is finished the game's way, and its paused
// anims are let go. Logged with its anim sets either way, so a leftover the game cleared itself still shows.
static int s_matineeLogs = 0;
static void MatineeLeftover(APawn* pawn) {
    EngineBridge& eb = EngineBridge::Get();
    if (!eb.IsA(pawn, "BioPawn")) return;
    UObject* beh = Field<UObject*>(pawn, BioPawn_Behavior);
    if (beh && (!eb.IsLiveObject(beh) || !eb.IsA(beh, "BioPawnBehavior"))) beh = nullptr;
    UObject* mesh = Field<UObject*>(pawn, Pawn_Mesh);
    if (mesh && (!eb.IsLiveObject(mesh) || !eb.IsA(mesh, "SkeletalMeshComponent"))) mesh = nullptr;
    const bool inMatinee = beh && (Field<uint32_t>(beh, PawnBehavior_MatineeFlags) & PawnBehavior_bInMatinee) != 0;
    const uint32_t meshFlags = mesh ? Field<uint32_t>(mesh, SkelMeshComp_Flags438) : 0;
    const bool paused = (meshFlags & SkelMeshComp_bPauseAnims) != 0;
    auto sets = [&](UObject* o, size_t off) {
        if (!o) return std::string("-");
        auto& a = Field<TArray<UObject*>>(o, off);
        std::string out = std::to_string(a.Data ? a.Count : 0);
        for (int i = 0; a.Data && i < a.Count && i < 4; ++i) out += std::string(i ? ", " : " [") + (a.Data[i] && eb.IsLiveObject(a.Data[i]) ? eb.NameWithNumber(a.Data[i]) : std::string("?"));
        if (a.Data && a.Count > 0) out += a.Count > 4 ? ", ...]" : "]";
        return out;
    };
    const std::string state = std::string("in matinee ") + (inMatinee ? "YES" : "no") + ", anims paused " + (paused ? "YES" : "no") + ", skel when not rendered " +
                              ((meshFlags & SkelMeshComp_bUpdateSkelWhenNotRendered) ? "on" : "off") + ", anim sets " + sets(mesh, SkelMeshComp_AnimSets) +
                              ", backup " + sets(beh, PawnBehavior_BackupAnimSets);
    if (!inMatinee && !paused) {
        if (s_matineeLogs < 40) { ++s_matineeLogs; FLog("before we take " + eb.NameWithNumber(pawn) + ": " + state); }
        return;
    }
    bool finished = false;
    if (inMatinee) {
        Parms::AnimControlGroup g{ nullptr };
        finished = eb.Call(pawn, "FinishAnimControl", "BioPawn", &g);
    }
    if (paused && mesh) Field<uint32_t>(mesh, SkelMeshComp_Flags438) &= ~SkelMeshComp_bPauseAnims;
    const bool still = beh && (Field<uint32_t>(beh, PawnBehavior_MatineeFlags) & PawnBehavior_bInMatinee) != 0;
    if (s_matineeLogs < 40) {
        ++s_matineeLogs;
        Log("FallGuardLE1: before we take " + eb.NameWithNumber(pawn) + ": a scene's anim control was left on it (" + state + "): " +
             (inMatinee ? std::string("FinishAnimControl ") + (finished ? "called" : "FAILED") + (still ? " (still in matinee)" : "") : std::string("")) +
             (paused ? std::string(inMatinee ? "; " : "") + "anims unpaused" : std::string("")) + "; anim sets now " + sets(mesh, SkelMeshComp_AnimSets));
    }
}

void OutOfVehicle(APawn* pawn) {
    EngineBridge& eb = EngineBridge::Get();
    if (!pawn || !NetManager::Get().IsClient() || !eb.InMission() || eb.IsA(pawn, "BioVehicleBase")) return;
    MatineeLeftover(pawn);   // v0.21.54 (F2)
    const uint32_t col = Field<uint32_t>(pawn, Actor_CollideFlags);
    const bool hidden = (Field<uint32_t>(pawn, Actor_HiddenFlags) & Actor_bHidden) != 0;
    const uint8_t phys = Field<uint8_t>(pawn, Actor_Physics);
    AActor* base = Field<AActor*>(pawn, Actor_Base);
    const bool onVehicle = base && eb.IsLiveObject(base) && eb.IsA(base, "BioVehicleBase");
    const bool worldOff = (col & kCollideWorld) == 0;
    const bool physOff = phys != Physics_Walking && phys != Physics_Falling;
    FLog("before we take " + eb.NameWithNumber(pawn) + ": physics " + std::to_string(phys) + ", collide world " + (worldOff ? "off" : "on") +
         ", actors " + ((col & Actor_bCollideActors) ? "on" : "off") + ", hidden " + (hidden ? "yes" : "no") + ", base " +
         (base && eb.IsLiveObject(base) ? eb.NameWithNumber(base) : std::string("none")) +
         Fmt(", at (%.0f, %.0f, %.0f)", eb.Location(pawn).X, eb.Location(pawn).Y, eb.Location(pawn).Z));
    if (!(onVehicle || worldOff || physOff || hidden)) return;
    // v0.21.128 (B8, the 25 Nov session: after Opold's talk "the character was placed on a pedestal in the room's centre it can't
    // get off"; P2 22:40:36: the talk left Garrus in physics 0 with no base, and this put him beside the host's Shepard, still on the
    // talk's stage spot): only a Mako unload moves our pawn (on a vehicle, or the host in the Mako within 30 s); else its walking
    // physics, world collision and visibility come back where it stands
    const bool mako = onVehicle || MakoGunnerLE1::MsSinceHostInMako() < 30000.0;
    if (!mako) {
        if (worldOff) Field<uint32_t>(pawn, Actor_CollideFlags) |= kCollideWorld;
        if (hidden) { Parms::SetHidden h{ 0 }; eb.Call(pawn, "SetHidden", "Actor", &h); }
        if (physOff) { Parms::SetPhysics ph{ Physics_Falling, {} }; eb.Call(pawn, "SetPhysics", "Actor", &ph); }
        // v0.21.166 (automation item 5, the v0.21.128 B8 fix): after a talk our pawn can move again where it stands
        {
            const uint8_t ph2 = Field<uint8_t>(pawn, Actor_Physics);
            const bool free = (Field<uint32_t>(pawn, Actor_CollideFlags) & kCollideWorld) && !(Field<uint32_t>(pawn, Actor_HiddenFlags) & Actor_bHidden) &&
                              (ph2 == Physics_Walking || ph2 == Physics_Falling);
            COOP_EXPECT_MSG(free, "B8.talkrestore", eb.NameWithNumber(pawn) + " still physics " + std::to_string(ph2) + ", collide world " +
                            std::to_string((Field<uint32_t>(pawn, Actor_CollideFlags) & kCollideWorld) ? 1 : 0) + " after the restore");
        }
        FLog("our " + eb.NameWithNumber(pawn) + " is left where it stands (no Mako here): " + (physOff ? "physics back, " : "") +
             (worldOff ? "world collision back, " : "") + (hidden ? "shown, " : "") + "not moved");
        return;
    }
    PlaceBesideHost(pawn, "still in the vehicle's state here: the host's Mako unloaded the squad");
}

// v0.21.127 (B7, the 25 Nov session: "the elevator doesn't arrive for P2 or P3, so they fall down an empty shaft"; the host's
// elevator is the host's, and its summon chain didn't run on clients, P2 22:33:20): ME1 has no jumping, so our possessed squadmate
// falling more than 350 units outside a scene is put back where it stood on the ground at least 1 s before, and told why
namespace {
struct GroundSpot { FVector pos; double ms; };
GroundSpot s_ground[8];
int s_groundN = 0;
double s_groundLastMs = 0, s_fallStartMs = 0;
float s_fallStartZ = 0;
APawn* s_groundPawn = nullptr;
uint64_t s_groundEpoch = 0;
constexpr float kShaftDrop = 350.0f;
// v0.21.166 (automation item 5, the v0.21.127/128 B7 fix): 1.4 s after a catch the pawn stands near the spot it was put back on (not
// falling again, not moved off by a scene)
double s_caughtCheckMs = 0;
FVector s_caughtAt{};
APawn* s_caughtPawn = nullptr;
void CaughtCheck(double now) {
    if (s_caughtCheckMs <= 0 || now < s_caughtCheckMs) return;
    s_caughtCheckMs = 0;
    EngineBridge& eb = EngineBridge::Get();
    APawn* me = s_caughtPawn;
    if (!me || me != PortSquad::Get().PossessedPawn() || !eb.IsLiveObject(me) || s_groundEpoch != eb.WorldEpoch()) return;   // gone or a new world: no verdict
    const FVector at = eb.Location(me);
    const float off = (at - s_caughtAt).Size();
    COOP_EXPECT_MSG(off < 300.0f && Field<uint8_t>(me, Actor_Physics) != Physics_Falling, "B7.shaftcatch",
                    eb.NameWithNumber(me) + Fmt(" %.0f units from the catch spot 1.4 s later, physics %.0f, z %.0f", off, static_cast<double>(Field<uint8_t>(me, Actor_Physics)), at.Z));
}
bool ShaftCatch(APawn* me, double now) {
    EngineBridge& eb = EngineBridge::Get();
    if (me != s_groundPawn || s_groundEpoch != eb.WorldEpoch()) { s_groundPawn = me; s_groundEpoch = eb.WorldEpoch(); s_groundN = 0; s_fallStartMs = 0; }
    UObject* beh = Field<UObject*>(me, BioPawn_Behavior);
    const bool matinee = beh && eb.IsLiveObject(beh) && (Field<uint32_t>(beh, PawnBehavior_MatineeFlags) & PawnBehavior_bInMatinee);
    const int mode = eb.CurrentGameMode();
    if (matinee || PortGame::IsCinematicMode(mode) || PortGame::IsConversationMode(mode) || eb.IsA(me, "BioVehicleBase")) { s_fallStartMs = 0; s_groundN = 0; return false; }
    const uint8_t phys = Field<uint8_t>(me, Actor_Physics);
    const FVector at = eb.Location(me);
    if (phys == Physics_Walking && Field<AActor*>(me, Actor_Base)) {
        s_fallStartMs = 0;
        if (now - s_groundLastMs >= 250.0) {   // a ring of ground spots, one each 250 ms
            // v0.21.128 (me1-qa 001788: a scene's give-back moved the pawn 7000 units, and the catch took it back to its 23.9 s old
            // pre-scene spot): a jump over 800 units or a gap over 1 s since the last spot starts the ring again
            if (s_groundN > 0 && ((at - s_ground[s_groundN - 1].pos).Size() > 800.0f || now - s_ground[s_groundN - 1].ms > 1000.0)) s_groundN = 0;
            s_groundLastMs = now;
            if (s_groundN == 8) { for (int i = 1; i < 8; ++i) s_ground[i - 1] = s_ground[i]; --s_groundN; }
            s_ground[s_groundN++] = { at, now };
        }
        return false;
    }
    if (phys != Physics_Falling) { s_fallStartMs = 0; return false; }
    if (s_fallStartMs <= 0) { s_fallStartMs = now; s_fallStartZ = at.Z; return false; }
    if (s_fallStartZ - at.Z < kShaftDrop) return false;
    const GroundSpot* safe = nullptr;
    for (int i = s_groundN - 1; i >= 0 && !safe; --i) if (now - s_ground[i].ms >= 1000.0) safe = &s_ground[i];
    if (!safe && s_groundN > 0) safe = &s_ground[0];
    // v0.21.128 (001788): only a recent spot near the fall (5 s, 1500 units across); else the older guard (KillZ, far below) decides
    if (!safe || now - safe->ms > 5000.0 || FVector(safe->pos.X - at.X, safe->pos.Y - at.Y, 0).Size() > 1500.0f) { s_fallStartMs = 0; return false; }
    const FVector back = safe->pos;
    Parms::SetLocation loc{ { back.X, back.Y, back.Z + 10.0f }, 0 };
    eb.Call(me, "SetLocation", "Actor", &loc);
    Field<FVector>(me, Actor_Velocity) = FVector(0, 0, 0);
    s_fallStartMs = 0;
    s_groundN = 0;
    s_cooldownUntilMs = now + 1500.0;
    s_caughtCheckMs = now + 1400.0; s_caughtAt = back; s_caughtPawn = me;   // v0.21.166: B7's check, just before the cooldown ends
    FLog(eb.NameWithNumber(me) + Fmt(" fell %.0f units (from z %.0f) outside a scene: put back where it stood %.1f s ago", s_fallStartZ - at.Z, s_fallStartZ, (now - safe->ms) / 1000.0) +
         (loc.ReturnValue ? "" : " (SetLocation refused)"));
    GameState::Get().SetStatus("You were caught before a long fall. If it's an elevator shaft, the elevator is the host's: wait for the host to ride it.");
    PortGame::ShowNotice("CAUGHT", "You were caught before a long fall. An elevator is the host's to call: wait for the host to ride it.", 8000.0);
    return true;
}
} // namespace

// v0.21.191 (me1-qa 002273, n29 G.4: after the host left the Mako our Wrex was put beside the host's Shepard, but the host's other
// squadmate Tali stayed hidden here for the rest of the run, 'DIVERGE ... hidden host=0 client=1'): our Mako is a mirror, so the game's
// SquadExit never runs for any squad copy here; OutOfVehicle undid it only for the one we possess. From 1.5 s to 30 s after the host's
// last Mako seat state, every other squad copy still in the vehicle's state (hidden, no physics, no world collision) within 3000 units
// of the host's Shepard is shown with its world collision and walking physics back; its place comes from the host's snapshots.
namespace {
uint64_t s_unloadEpoch = 0;
double s_unloadLastMs = 0;
int s_unloadLogs = 0;
// v0.21.203 (E2424-1, me1-qa 002424: the host got out and back in; Tali, whom UnloadOthers had shown, went back inside, but Wrex, whom this
// client plays, stayed outside): our Mako is a mirror, so the game's SquadEnter never runs here. When the host's section starts, every
// squad copy still visible goes into our Mako once, ours too (PortSquad hands it back in the same tick), as ClientFootBackIn does after
// L; not one whose player is on foot. Waits (10 s at most) until our Shepard is the Mako and our squadmate is handed back.
uint8_t s_sectionWas = 0;
double s_boardUntilMs = 0;
void SquadIntoMako() {
    EngineBridge& eb = EngineBridge::Get();
    PortSquad& squad = PortSquad::Get();
    APawn* mako = squad.LocalShepard();
    if (!mako || !eb.IsLiveObject(mako) || !eb.IsA(mako, "BioVehicleBase")) return;
    const uint8_t me = NetManager::Get().MySlot();
    if (squad.PossessedPawn() && !PortGame::OnFootInSpecial(me)) return;   // handed back first
    s_boardUntilMs = 0;
    const FVector at = eb.Location(mako);
    const uint32_t footMask = MakoGunnerLE1::HostFootMask();
    for (APawn* p : PortGame::SquadMembers()) {   // the squad only: a squadmate who just stands in the level stays
        if (!p || p == mako || p == squad.PossessedPawn() || !eb.IsLiveObject(p) || eb.IsPendingKill(p) || !eb.IsA(p, "BioPawn")) continue;
        const uint8_t id = PortGame::Identify(p);
        if (!id || eb.IsA(p, "SFXPawn_Player") || eb.IsA(p, "BioVehicleBase")) continue;
        if (Field<uint32_t>(p, Actor_HiddenFlags) & Actor_bHidden) continue;   // inside already, or parked
        bool onFoot = false;
        for (uint8_t s = 1; s < kMaxPlayers; ++s) onFoot = onFoot || (squad.ClaimOf(s) == id && (((footMask >> s) & 1u) || PortGame::OnFootInSpecial(s)));
        if (onFoot) continue;
        Parms::SetPhysics ph{ 0, {} };
        eb.Call(p, "SetPhysics", "Actor", &ph);
        Field<uint32_t>(p, Actor_CollideFlags) &= ~kCollideWorld;
        Parms::SetCollision c{ 0, 0, 0 };
        eb.Call(p, "SetCollision", "Actor", &c);
        Parms::SetLocation sl{ { at.X, at.Y, at.Z }, 0 };
        eb.Call(p, "SetLocation", "Actor", &sl);
        Parms::SetBase sb{};
        sb.NewBase = mako;
        eb.Call(p, "SetBase", "Actor", &sb);
        Parms::SetHidden h{ 1 };
        eb.Call(p, "SetHidden", "Actor", &h);
        const bool in = (Field<uint32_t>(p, Actor_HiddenFlags) & Actor_bHidden) != 0;
        Log("FallGuardLE1: the host got in the Mako: " + eb.NameWithNumber(p) + " (" + eb.FNameToString(eb.TagOf(p)) + ") goes inside here too" + (in ? "" : " (SetHidden FAILED)"));
    }
}
}
static void UnloadOthers(double now) {
    EngineBridge& eb = EngineBridge::Get();
    if (!NetManager::Get().IsClient() || !eb.InMission()) return;
    const double since = MakoGunnerLE1::MsSinceHostInMako();
    if (s_unloadEpoch != eb.WorldEpoch()) { s_unloadEpoch = eb.WorldEpoch(); s_unloadLogs = 0; s_sectionWas = 0; s_boardUntilMs = 0; }
    // v0.21.202 (E2407-1, me1-qa 002407: the host's return-to-Normandy box is game mode GUI, so its seat state stopped and Tali and Wrex
    // were put out of the Mako it still sat in): the host's section keeps "the Mako" through a menu or a box (PortSquad::HostTick), so
    // nobody is unloaded before it ends
    const uint8_t section = PortSquad::Get().HostSpecialMode();
    if (section != s_sectionWas) { s_boardUntilMs = section ? now + 10000.0 : 0; s_sectionWas = section; }
    if (section != 0) {
        if (now < s_boardUntilMs && since < 1500.0) SquadIntoMako();
        return;
    }
    if (since < 1500.0 || since > 30000.0 || now - s_unloadLastMs < 500.0) return;
    s_unloadLastMs = now;
    APawn* host = PortSquad::Get().LocalShepard();
    if (!host || !eb.IsLiveObject(host)) return;
    const FVector hostAt = eb.Location(host);
    APawn* mine = PortSquad::Get().PossessedPawn();
    for (APawn* p : eb.CollectPawns()) {
        if (!p || p == mine || p == host || !eb.IsLiveObject(p) || eb.IsPendingKill(p) || !PortGame::Identify(p)) continue;
        if (eb.IsA(p, "SFXPawn_Player") || eb.IsA(p, "BioVehicleBase")) continue;
        const bool hidden = (Field<uint32_t>(p, Actor_HiddenFlags) & Actor_bHidden) != 0;
        const uint8_t phys = Field<uint8_t>(p, Actor_Physics);
        const uint32_t col = Field<uint32_t>(p, Actor_CollideFlags);
        if (!hidden || phys != 0 || (col & kCollideWorld)) continue;
        if ((eb.Location(p) - hostAt).Size() > 3000.0f) continue;
        AActor* base = Field<AActor*>(p, Actor_Base);
        if (base) { Parms::SetBase sb{}; eb.Call(p, "SetBase", "Actor", &sb); }
        Field<uint32_t>(p, Actor_CollideFlags) |= kCollideWorld;
        Parms::SetHidden h{ 0 };
        eb.Call(p, "SetHidden", "Actor", &h);
        Parms::SetPhysics ph{ Physics_Walking, {} };
        eb.Call(p, "SetPhysics", "Actor", &ph);
        const bool shown = !(Field<uint32_t>(p, Actor_HiddenFlags) & Actor_bHidden);
        Parms::SetCollision sc{ 1, 1, 0 };
        eb.Call(p, "SetCollision", "Actor", &sc);   // v0.21.203: SquadIntoMako turned it off
        if (s_unloadLogs < 12) {
            ++s_unloadLogs;
            Log("FallGuardLE1: the host's " + eb.NameWithNumber(p) + " (" + eb.FNameToString(eb.TagOf(p)) + ") still had the Mako's state here " +
                std::to_string(static_cast<int>(since)) + " ms after the host left it: " + (shown ? "shown" : "SetHidden FAILED") +
                ", world collision and walking physics back" + (base ? ", off its base" : ""));
        }
    }
}

void Tick() {
    EngineBridge& eb = EngineBridge::Get();
    const double now = EngineBridge::NowMs();
    // v0.21.33 (G3): we play no squadmate and our PC holds the Mako's driver we switched to, while the host drives again: our PC takes
    // our copy of the Mako back
    if (s_switchDriver && NetManager::Get().IsClient() && !PortSquad::Get().PossessedPawn() && eb.PlayerPawn() == s_switchDriver &&
        MakoGunnerLE1::MsSinceHostInMako() < 1500.0) {
        APawn* d = s_switchDriver;
        APawn* v = OwnShepardLE1(d);
        if (v && v != d) {
            const bool ok = eb.PossessWithPlayerController(v);
            FLog("our PC takes our copy of the host's Mako back (" + eb.NameWithNumber(v) + "): " + (ok ? "OK" : "Possess FAILED"));
        }
    }
    CaughtCheck(now);   // v0.21.166 (B7)
    UnloadOthers(now);  // v0.21.191 (G.4)
    APawn* me = PortSquad::Get().PossessedPawn();
    if (!me || !NetManager::Get().IsClient() || !eb.InMission() || !eb.IsLiveObject(me) || now < s_cooldownUntilMs) { s_lostSinceMs = 0; return; }
    if (ShaftCatch(me, now)) return;   // v0.21.127 (B7)
    UObject* wi = eb.WorldInfo();
    APawn* host = PortSquad::Get().LocalShepard();
    const FVector at = eb.Location(me);
    const float killZ = wi ? Field<float>(wi, ZoneInfo_KillZ) : -1e30f;
    const bool belowKillZ = at.Z < killZ;
    // v0.21.44 (ME1 QA 001516: on foot by choice, sliding down a slope below the host's Mako, pulled back 3 times): not while we are on
    // foot during the host's drive (the host is the Mako, wherever it goes); the level's KillZ still counts
    const bool farBelow = host && host != me && !PortGame::OnFootInSpecial(NetManager::Get().MySlot()) &&
                          Field<uint8_t>(me, Actor_Physics) == Physics_Falling && eb.Location(host).Z - at.Z > kFarBelowHost;
    if (!belowKillZ && !farBelow) { s_lostSinceMs = 0; return; }
    if (s_lostSinceMs <= 0) {
        s_lostSinceMs = now;
        FLog(eb.NameWithNumber(me) + (belowKillZ ? " is below the level's KillZ" : " is falling far below the host's Shepard") +
             Fmt(" (z %.0f, KillZ %.0f, host z %.0f): back beside the host in 3 s", at.Z, killZ, host ? eb.Location(host).Z : 0.0));
        return;
    }
    if (now - s_lostSinceMs < kLostForMs) return;
    s_lostSinceMs = 0;
    s_cooldownUntilMs = now + 5000.0;
    if (PlaceBesideHost(me, belowKillZ ? "fell out of the level" : "fell far below the host"))
        GameState::Get().SetStatus("You fell out of the level; you're back beside the host.");
}

} // namespace FallGuardLE1
} // namespace ME3Coop
