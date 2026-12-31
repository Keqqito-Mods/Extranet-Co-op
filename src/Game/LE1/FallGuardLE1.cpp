// v0.20.133: see FallGuardLE1.hpp. Dump references (E:\ME LE 1 Dump): SFXGame.txt BioVehicleBase.SetExitingSquadLocation #24671 and
// BioVehicleBehaviorBase.SquadExit #24511 (native: the host's own unload), Engine.txt Pawn.FellOutOfWorld #17997; SDK LE1
// Engine_classes.h AActor bCollideWorld (0x274, 0x20000000), AZoneInfo.KillZ (0x28C).
#include "PortRevive.hpp"
#include "PortScenes.hpp"
#include "FallGuardLE1.hpp"

#include <algorithm>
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
// v0.21.381: where a scene parks the host's Shepard: the origin itself, or near it while his scene runs (our copy settles a little beside it)
bool ParkedAt(const FVector& p) {
    const float r = PortSquad::Get().HostInCinematic() ? 300.0f : 1.0f;
    return std::fabs(p.X) < r && std::fabs(p.Y) < r && std::fabs(p.Z) < r;
}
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

// v0.21.361 (E4184-1, me1-qa 004184, 004150: the client got out alone with L; the first spot, 190 units from the Mako's centre, filled its picture
// with a wheel): while the host's Shepard is the Mako here, or sits in it, a spot clear of the hull and of the camera behind us: the sides first,
// each with floor near the Mako's height and nothing but the Mako between it and the Mako
bool SpotBesideMako(APawn* pawn, APawn* host, FVector& spot) {
    EngineBridge& eb = EngineBridge::Get();
    APawn* veh = eb.IsA(host, "BioVehicleBase") ? host : nullptr;
    if (!veh)   // its driver, still at the Mako's middle; one who stands outside has the ordinary spots
        for (APawn* p : eb.CollectPawns())
            if (eb.IsA(p, "BioVehicleBase") && (eb.Location(host) - eb.Location(p)).Size() <= 200.0f) { veh = p; break; }
    if (!veh) return false;
    const FVector vp = eb.Location(veh);
    UObject* pc = eb.PC();
    if (!pc) return false;
    const double yaw = eb.Rotation(veh).Yaw * (3.14159265358979 / 32768.0);
    static const float kWide[][2] = { { 0, 500 }, { 0, -500 }, { 600, 0 }, { 450, 450 }, { 450, -450 }, { -450, 450 }, { -450, -450 }, { -650, 0 } };
    for (const auto& k : kWide) {
        const FVector c(vp.X - static_cast<float>(std::cos(yaw) * k[0] - std::sin(yaw) * k[1]),
                        vp.Y - static_cast<float>(std::sin(yaw) * k[0] + std::cos(yaw) * k[1]), vp.Z);
        FVector floor;
        if (!FloorUnder(c, floor) || std::fabs(floor.Z - vp.Z) > 350.0f) continue;
        Parms::ActorTrace t{};
        t.TraceStart = { c.X, c.Y, floor.Z + 100.0f };
        t.TraceEnd = { vp.X, vp.Y, vp.Z };
        t.bTraceActors = 1;
        if (!eb.Call(pc, "Trace", "Actor", &t)) continue;
        UObject* hit = static_cast<UObject*>(t.ReturnValue);
        if (hit && hit != veh && hit != host && hit != pawn) continue;
        spot = c;
        return true;
    }
    FLog("no spot clear of the host's Mako; beside its middle, as before");
    return false;
}

// Our pawn on the floor beside the host's Shepard (as mirrored here), its world collision and physics back. True = placed.
bool PlaceBesideHost(APawn* pawn, const char* why) {
    EngineBridge& eb = EngineBridge::Get();
    APawn* host = PortSquad::Get().LocalShepard();
    if (!pawn || !host || host == pawn) { FLog(std::string("can't place our pawn (") + why + "): no host's Shepard here"); return false; }
    const FVector hp = eb.Location(host);
    // v0.21.128 (me1-qa 001788: our pawn was put at (-150, -120, 0): the host's copy stood at the origin, parked for a scene)
    if (ParkedAt(hp)) { FLog(std::string("can't place our pawn (") + why + "): the host's Shepard here stands at the origin (parked)"); return false; }
    const double yaw = eb.Rotation(host).Yaw * (3.14159265358979 / 32768.0);
    // v0.20.136 (ME1 QA 001267: Wrex was put inside the Mako the host had just left): spots around the host's Shepard (behind
    // left first, as before), each needing a clear line from the host with actors on, so a vehicle beside the host is skipped
    static const float kSpots[][2] = { { 150, 120 }, { 150, -120 }, { 250, 0 }, { -150, 120 }, { -150, -120 }, { 0, 220 }, { 0, -220 } };
    FVector spot = hp;
    bool clear = false;
    UObject* pc = eb.PC();
    const bool byMako = SpotBesideMako(pawn, host, spot);   // v0.21.361
    if (byMako) clear = true;
    else for (const auto& k : kSpots) {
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
// v0.21.247 (me1-qa 003082, M246-1 on .246: the way back ran 11 ms after the game's Kismet exit, the host's last Mako state still
// under 1.5 s old): the way back needs a Mako state from the host newer than the switch by 1 s (the host sends one a second while
// it drives), so a state from before the exit never counts. The driver is remembered too: the game's exit clears Vehicle.Driver,
// so a later exit of ours finds no driver ("has no driver to walk").
double s_switchMs = 0;
APawn* s_lastDriver = nullptr;
APawn* s_lastDriverVeh = nullptr;
bool HostMakoSinceSwitch() {
    const double since = MakoGunnerLE1::MsSinceHostInMako();
    return since < 1500.0 && EngineBridge::NowMs() - since > s_switchMs + 1000.0;
}
APawn* OwnShepardLE1(APawn* pawn) {
    EngineBridge& eb = EngineBridge::Get();
    if (pawn && pawn == s_switchDriver && NetManager::Get().IsClient() && HostMakoSinceSwitch()) {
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
    if (!d && pawn == s_lastDriverVeh && s_lastDriver && eb.IsLiveObject(s_lastDriver) && !eb.IsPendingKill(s_lastDriver) && s_switchEpoch == eb.WorldEpoch()) {
        d = s_lastDriver;   // v0.21.247: the one the game's exit took us to earlier
        FLog("our copy of the host's Mako " + eb.NameWithNumber(pawn) + " names no driver (the game's exit cleared it): its last one, " + eb.NameWithNumber(d) + ", walks");
    }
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
    s_switchMs = EngineBridge::NowMs(); s_lastDriver = d; s_lastDriverVeh = pawn;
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
    // v0.21.287 (people session 19 Dec, #3: Hannah's first Ashley claim right after the PRO10_07 rescue took BioPawn_16 in physics 0
    // with no base in BIOA_PRO10_07_DSG, loaded but not shown here; she couldn't move for 16 s, while the second claim, with that level
    // shown and her AI walked out, moved): a pawn whose own level isn't shown here is frozen in it, so it goes beside the host's
    // Shepard first
    {
        const std::string path = eb.FullPath(pawn, 12);
        const size_t dot = path.find('.');
        const std::string pkg = dot == std::string::npos ? path : path.substr(0, dot);
        if (eb.StreamingLevelState(pkg) == 1) {
            FLog("our " + eb.NameWithNumber(pawn) + " stands in " + pkg + ", loaded but not shown here (its level frozen): put beside the host's Shepard");
            if (PlaceBesideHost(pawn, "its level isn't shown here")) return;
        }
    }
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
std::vector<APawn*> s_notRider;   // v0.21.283: logged once each
// v0.21.203 (E2424-1, me1-qa 002424: the host got out and back in; Tali, whom UnloadOthers had shown, went back inside, but Wrex, whom this
// client plays, stayed outside): our Mako is a mirror, so the game's SquadEnter never runs here. When the host's section starts, every
// squad copy still visible goes into our Mako once, ours too (PortSquad hands it back in the same tick), as ClientFootBackIn does after
// L; not one whose player is on foot. Waits (10 s at most) until our Shepard is the Mako and our squadmate is handed back.
uint8_t s_sectionWas = 0;
double s_boardUntilMs = 0;
// v0.21.283 (me1-qa 003434, 003381, 003385: at Virmire's camp UnloadOthers showed the camp's own Tali, Garrus and Wrex, JUG20_08_DSG
// BioPawn_5/_6/_13, which the host's game keeps hidden there, 'hidden host=1 client=0' to the end): only squad copies are unloaded,
// i.e. those SquadIntoMako put inside in this world, those still in our squad, and those standing on a vehicle
std::vector<APawn*> s_rode;
uint64_t s_rodeEpoch = 0;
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
        if (s_rodeEpoch != eb.WorldEpoch()) { s_rodeEpoch = eb.WorldEpoch(); s_rode.clear(); }
        if (std::find(s_rode.begin(), s_rode.end(), p) == s_rode.end()) s_rode.push_back(p);
        Log("FallGuardLE1: the host got in the Mako: " + eb.NameWithNumber(p) + " (" + eb.FNameToString(eb.TagOf(p)) + ") goes inside here too" + (in ? "" : " (SetHidden FAILED)"));
    }
}
}
static void UnloadOthers(double now) {
    EngineBridge& eb = EngineBridge::Get();
    if (!NetManager::Get().IsClient() || !eb.InMission()) return;
    const double since = MakoGunnerLE1::MsSinceHostInMako();
    if (s_unloadEpoch != eb.WorldEpoch()) { s_unloadEpoch = eb.WorldEpoch(); s_unloadLogs = 0; s_sectionWas = 0; s_boardUntilMs = 0; s_notRider.clear(); }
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
        // v0.21.238 (me1-qa 002842, Antibaar: Liara's puppet was already walking (physics 1) but still hidden, so she was skipped and
        // stayed unseen 17.9 s until a stream trigger's touch): hidden near the host in this window is enough; walking or not
        if (!hidden) continue;
        const bool wasWalking = phys != 0 && (col & kCollideWorld);
        if ((eb.Location(p) - hostAt).Size() > 3000.0f) continue;
        AActor* base = Field<AActor*>(p, Actor_Base);
        const bool rode = s_rodeEpoch == eb.WorldEpoch() && std::find(s_rode.begin(), s_rode.end(), p) != s_rode.end();
        if (!rode && !PortGame::IsPartyPawn(p) && !(base && eb.IsLiveObject(base) && eb.IsA(base, "BioVehicleBase"))) {   // v0.21.283
            if (s_unloadLogs < 12 && std::find(s_notRider.begin(), s_notRider.end(), p) == s_notRider.end()) {
                ++s_unloadLogs;
                s_notRider.push_back(p);
                Log("FallGuardLE1: " + eb.NameWithNumber(p) + " (" + eb.FNameToString(eb.TagOf(p)) + ") is hidden near the host's Shepard but "
                    "never rode in our Mako and isn't in our squad: left as the level has it");
            }
            continue;
        }
        if (base) { Parms::SetBase sb{}; eb.Call(p, "SetBase", "Actor", &sb); }
        Field<uint32_t>(p, Actor_CollideFlags) |= kCollideWorld;
        Parms::SetHidden h{ 0 };
        eb.Call(p, "SetHidden", "Actor", &h);
        if (phys == 0) { Parms::SetPhysics ph{ Physics_Walking, {} }; eb.Call(p, "SetPhysics", "Actor", &ph); }
        const bool shown = !(Field<uint32_t>(p, Actor_HiddenFlags) & Actor_bHidden);
        Parms::SetCollision sc{ 1, 1, 0 };
        eb.Call(p, "SetCollision", "Actor", &sc);   // v0.21.203: SquadIntoMako turned it off
        if (s_unloadLogs < 12) {
            ++s_unloadLogs;
            Log("FallGuardLE1: the host's " + eb.NameWithNumber(p) + " (" + eb.FNameToString(eb.TagOf(p)) + ") still had the Mako's state here " +
                std::to_string(static_cast<int>(since)) + " ms after the host left it: " + (shown ? "shown" : "SetHidden FAILED") +
                (wasWalking ? " (it was walking already, only hidden)" : ", world collision and walking physics back") + (base ? ", off its base" : ""));
        }
    }
}

// v0.21.245 (the 15 Dec people session, ME1 note 5, "co-op player stuck in the Mako"; Alex 19:09:21): after the host's AutoSave reload
// the host's squad was Shepard only, so neither client held a squadmate when the host got out of the Mako. Our PlayerController still
// drove our copy of the host's Mako (we had watched the host's drive from it), the game's exit key stays held back in that copy
// (MakoGunnerLE1, v0.21.127) and the on-foot key needs a claim: nothing got the player out. Now, while we play no squadmate, our pawn
// is our copy of the host's Mako, and the host has been out of it for 3 s (no special section, no Mako state), our PC takes that
// copy's driver, our Shepard (OwnShepardLE1 brings it out walking and remembers it, so the G3 way back above puts it in again when
// the host drives on), placed on the floor beside the Mako. 3 tries per world.
static double s_outSinceMs = 0;
static uint64_t s_outEpoch = 0;
static int s_outTries = 0;
// v0.21.246 (me1-qa 003075, M245-1 on .245: a map whose Kismet has a VehicleHandler, BioSeqEvt_VehicleExit, replayed on clients):
// there the game's own exit moved our PC from our copy of the host's Mako to its driver (our Shepard, which then mirrors the host's while
// we watch), with no line of ours, so the G3 way back never knew the switch: at the host's next drive we stayed on foot, the camera
// under the Mako. A switch the game makes is now remembered as ours is (s_switchVeh/s_switchDriver), and the view goes to that Shepard.
static APawn* s_rideVeh = nullptr;
static uint64_t s_rideEpoch = 0;
// v0.21.251 (me1-qa 003098, M250-1: after the game's Kismet exit our Shepard copy stood at our Mako copy's seat spot, 60 units over it,
// and the Explore camera looked up at the Mako's underside): an occupant out of our copy of the host's Mako is freed the way
// OwnShepardLE1 does it (no base, no hard attach, world collision, shown, actors collide without blocking) and put on the floor
// beside the Mako; both exits use it. 2 s later one line says where it and the view are (the position check QA asked for).
static APawn* s_checkPawn = nullptr;
static APawn* s_checkVeh = nullptr;
static double s_checkAtMs = 0;
// v0.21.253 (me1-qa 003106: with the links cut, our Mako copy (ctrl None) still stood on our Shepard copy 2 and 6 s after the exit,
// on the host's Shepard position, while the host's own Mako stayed where it was left): our Mako copy is held where the exit found it
// until the host drives again or the world changes; a move off that spot is put back, and the first lines say what it was based on.
static APawn* s_holdVeh = nullptr;
static FVector s_holdPos;
static uint32_t s_holdEpoch = 0;
static int s_holdLogs = 0;
static bool AttachedTo(AActor* owner, AActor* a) {
    const TArrayRaw& arr = Field<TArrayRaw>(owner, Actor_Attached);
    if (!arr.Data || arr.Count <= 0 || arr.Count > 256) return false;
    for (int i = 0; i < arr.Count; ++i) if (static_cast<AActor**>(arr.Data)[i] == a) return true;
    return false;
}
// v0.21.255 (me1-qa 003115: right after a join, before the host's first Mako state, the hold took our Mako copy though the host
// drove): the host drives while his special mode is the Mako and a Mako state came in the last 1.5 s, or none has come yet
// v0.21.256 (me1-qa 003118: 4 s after a host's Mako teleport, mid-drive, the Mako states paused 1.5 s and the hold took our Mako
// copy with the host still in it; every real exit logged special mode 0): the host's special mode alone decides
static bool HostDrivesMako() { return PortSquad::Get().HostSpecialMode() == 1; }
static void HoldMako(APawn* v) {
    EngineBridge& eb = EngineBridge::Get();
    s_holdVeh = v; s_holdPos = eb.Location(v); s_holdEpoch = eb.WorldEpoch(); s_holdLogs = 0;
}
static void HoldMakoTick() {
    if (!s_holdVeh) return;
    EngineBridge& eb = EngineBridge::Get();
    APawn* v = s_holdVeh;
    if (s_holdEpoch != eb.WorldEpoch() || !eb.IsLiveObject(v) || eb.IsPendingKill(v) || !NetManager::Get().IsClient() ||
        PortSquad::Get().PossessedPawn() || HostDrivesMako()) { s_holdVeh = nullptr; return; }
    const FVector at = eb.Location(v);
    if ((at - s_holdPos).Size() < 50.0f) return;
    AActor* base = Field<AActor*>(v, Actor_Base);
    APawn* me = eb.PlayerPawn();
    if (s_holdLogs < 5 && ++s_holdLogs)
        FLog("our copy of the host's Mako (" + eb.NameWithNumber(v) + ") moved " + std::to_string(static_cast<int>((at - s_holdPos).Size())) +
             " units off where the exit left it" + Fmt(" (to %.0f, %.0f, %.0f)", at.X, at.Y, at.Z) + ": base " +
             (base && eb.IsLiveObject(base) ? eb.NameWithNumber(base) : std::string("none")) + ", physics " + std::to_string(Field<uint8_t>(v, Actor_Physics)) +
             ", hard attach " + ((Field<uint32_t>(v, Actor_CollideFlags) & 0x00000200u) ? "on" : "off") +
             ", in our pawn's Attached " + (me && AttachedTo(me, v) ? "yes" : "no") + ", our pawn in its Attached " + (me && AttachedTo(v, me) ? "yes" : "no") +
             ", controller " + (Field<UObject*>(v, Pawn_Controller) ? eb.NameWithNumber(Field<UObject*>(v, Pawn_Controller)) : std::string("none")) + ": put back");
    if (base) { Parms::SetBase sb{}; eb.Call(v, "SetBase", "Actor", &sb); }
    Field<uint32_t>(v, Actor_CollideFlags) &= ~0x00000200u;
    Parms::SetLocation loc{ { s_holdPos.X, s_holdPos.Y, s_holdPos.Z }, 0 };
    eb.Call(v, "SetLocation", "Actor", &loc);
    Field<FVector>(v, Actor_Velocity) = FVector(0, 0, 0);
}
// after our PC is on our Shepard: the Mako copy names no controller, as the host's parked Mako
static void CutMakoController(APawn* v) {
    EngineBridge& eb = EngineBridge::Get();
    UObject* pc = eb.PC();
    if (!v || !pc || !eb.IsLiveObject(v) || eb.PlayerPawn() == v || Field<UObject*>(v, Pawn_Controller) != pc) return;
    Field<UObject*>(v, Pawn_Controller) = nullptr;
    FLog(eb.NameWithNumber(v) + " (our copy of the host's Mako) names no controller now (it named our PC)");
}
static std::string FreeBesideMako(APawn* d, APawn* v) {
    EngineBridge& eb = EngineBridge::Get();
    // v0.21.252 (me1-qa 003103/003104: 2 s after the placement our Shepard copy and our Mako copy stood on one spot again; at Therum
    // the Mako copy, still naming our PC, followed our Shepard onto the host's Shepard position, the camera inside its hull; on UNC52
    // our Shepard went back onto the Mako): the engine's links between them are cut, as on the host's own Mako after its exit
    // (ctrl None): our Shepard's DrivenVehicle, the Mako's Driver, and the Mako's Controller when it is our PC.
    if (s_holdVeh != v) HoldMako(v);   // v0.21.253: where the exit found it (v0.21.254: or where the host left it, if held already)
    std::string cut;
    if (Field<AActor*>(v, Actor_Base) == d) { Parms::SetBase sb{}; eb.Call(v, "SetBase", "Actor", &sb); cut += " Mako.Base"; }
    if (Field<APawn*>(d, Pawn_DrivenVehicle) == v) { Field<APawn*>(d, Pawn_DrivenVehicle) = nullptr; cut += " DrivenVehicle"; }
    if (Field<APawn*>(v, Vehicle_Driver) == d) { Field<APawn*>(v, Vehicle_Driver) = nullptr; cut += " Driver"; }
    if (!cut.empty()) FLog("links cut between " + eb.NameWithNumber(d) + " and " + eb.NameWithNumber(v) + ":" + cut);
    { Parms::SetBase sb{}; eb.Call(d, "SetBase", "Actor", &sb); }
    Field<uint32_t>(d, Actor_CollideFlags) &= ~0x00000200u;   // bHardAttach (SDK LE1 Engine_classes.h AActor 0x0274 [0x00000200])
    Field<uint32_t>(d, Actor_CollideFlags) |= kCollideWorld;
    if (Field<uint32_t>(d, Actor_HiddenFlags) & Actor_bHidden) { Parms::SetHidden h{ 0 }; eb.Call(d, "SetHidden", "Actor", &h); }
    // the driver sits in the Mako: on the floor beside it, the first spot with a clear line from the Mako (it and its driver aside)
    const FVector vp = eb.Location(v);
    const double yaw = eb.Rotation(v).Yaw * (3.14159265358979 / 32768.0);
    static const float kSpots[][2] = { { 0, 420 }, { 0, -420 }, { -520, 0 }, { 520, 0 }, { -420, 420 }, { -420, -420 } };
    UObject* pc = eb.PC();
    FVector spot = vp;
    bool clear = false;
    for (const auto& k : kSpots) {
        const FVector c(vp.X + static_cast<float>(std::cos(yaw) * k[0] - std::sin(yaw) * k[1]),
                        vp.Y + static_cast<float>(std::sin(yaw) * k[0] + std::cos(yaw) * k[1]), vp.Z);
        Parms::ActorTrace t{};
        t.TraceStart = { vp.X, vp.Y, vp.Z + 60.0f };
        t.TraceEnd = { c.X, c.Y, c.Z + 60.0f };
        t.bTraceActors = 1;
        UObject* hit = nullptr;
        if (pc && eb.Call(pc, "Trace", "Actor", &t)) hit = static_cast<UObject*>(t.ReturnValue);
        if (hit && hit != v && hit != d) continue;
        spot = c;
        clear = true;
        break;
    }
    FVector floor;
    const bool haveFloor = FloorUnder(spot, floor);
    if (haveFloor) spot.Z = floor.Z + 100.0f;
    Parms::SetLocation loc{ { spot.X, spot.Y, spot.Z }, 0 };
    if (clear && haveFloor) eb.Call(d, "SetLocation", "Actor", &loc);
    Parms::SetCollision col{ 1, 0, 0 };   // actors collide (hits land), no blocking: the G3 way back puts it into the Mako as it is
    eb.Call(d, "SetCollision", "Actor", &col);
    Field<FVector>(d, Actor_Velocity) = FVector(0, 0, 0);
    Parms::SetPhysics ph{ Physics_Falling, {} };
    eb.Call(d, "SetPhysics", "Actor", &ph);
    return clear && haveFloor ? Fmt(", at (%.0f, %.0f, %.0f)", spot.X, spot.Y, spot.Z) + (loc.ReturnValue ? "" : " (SetLocation refused)")
                              : std::string(clear ? ", no floor beside the Mako: left where it was" : ", no clear spot beside the Mako: left where it was");
}
static void PlaceCheck(double now) {
    if (!s_checkPawn || now < s_checkAtMs) return;
    EngineBridge& eb = EngineBridge::Get();
    APawn* d = s_checkPawn; APawn* v = s_checkVeh;
    s_checkPawn = nullptr;
    if (!eb.IsLiveObject(d)) return;
    const FVector dp = eb.Location(d);
    const FVector vp = v && eb.IsLiveObject(v) ? eb.Location(v) : dp;
    AActor* base = Field<AActor*>(d, Actor_Base);
    AActor* view = eb.GetViewTarget();
    FLog(eb.NameWithNumber(d) + " 2 s after the exit: at" + Fmt(" (%.0f, %.0f, %.0f)", dp.X, dp.Y, dp.Z) + ", " +
         std::to_string(static_cast<int>((dp - vp).Size())) + " units from our Mako copy, base " + (base && eb.IsLiveObject(base) ? eb.NameWithNumber(base) : std::string("none")) +
         ", physics " + std::to_string(Field<uint8_t>(d, Actor_Physics)) + ", hard attach " + ((Field<uint32_t>(d, Actor_CollideFlags) & 0x00000200u) ? "on" : "off") +
         ", our PC's pawn " + (eb.PlayerPawn() == d ? "it" : eb.PlayerPawn() ? eb.NameWithNumber(eb.PlayerPawn()) : std::string("none")) +
         ", view " + (view ? eb.NameWithNumber(view) : std::string("none")) + ", game mode " + std::to_string(eb.CurrentGameMode()));
}

static void NoteGameExit() {
    EngineBridge& eb = EngineBridge::Get();
    APawn* p = eb.PlayerPawn();
    if (!NetManager::Get().IsClient() || PortSquad::Get().PossessedPawn() || !p || !eb.IsLiveObject(p)) { s_rideVeh = nullptr; return; }
    if (eb.IsA(p, "BioVehicleBase")) {
        s_rideVeh = PortGame::IsOwnVehicle(p) ? nullptr : p;
        s_rideEpoch = eb.WorldEpoch();
        return;
    }
    APawn* v = s_rideVeh;
    s_rideVeh = nullptr;
    if (!v || s_rideEpoch != eb.WorldEpoch() || p == s_switchDriver || !eb.IsA(p, "BioPawn") || !eb.IsLiveObject(v) || eb.IsPendingKill(v)) return;
    s_switchVeh = v; s_switchDriver = p; s_switchEpoch = eb.WorldEpoch();
    s_switchMs = EngineBridge::NowMs(); s_lastDriver = p; s_lastDriverVeh = v;
    const std::string at = FreeBesideMako(p, v);
    CutMakoController(v);
    s_checkPawn = p; s_checkVeh = v; s_checkAtMs = EngineBridge::NowMs() + 2000.0;
    AActor* view = eb.GetViewTarget();
    if (view != p) eb.SetViewTarget(p);
    FLog("the game took our PC out of our copy of the host's Mako (" + eb.NameWithNumber(v) + ") to " + eb.NameWithNumber(p) +
         " (its Kismet exit): kept for the way back, freed from the seat" + at + (view != p ? ", the view moved to it (was " + (view ? eb.NameWithNumber(view) : std::string("none")) + ")" : std::string()));
}

static void TakeOutOfHostMako(APawn* v, double now, const std::string& why);
static void OutOfHostMako(double now) {
    EngineBridge& eb = EngineBridge::Get();
    NoteGameExit();
    APawn* v = eb.PlayerPawn();
    const bool stuck = NetManager::Get().IsClient() && !PortSquad::Get().PossessedPawn() && v && eb.IsLiveObject(v) && !eb.IsPendingKill(v) &&
                       eb.IsA(v, "BioVehicleBase") && !PortGame::IsOwnVehicle(v) && PortSquad::Get().HostSpecialMode() == 0 &&
                       MakoGunnerLE1::MsSinceHostInMako() > 1500.0 && eb.WorldSettled() && !PortGame::IsCinematicMode(eb.CurrentGameMode());
    if (MakoGunnerLE1::MsSinceHostInMako() < 1500.0) s_outTries = 0;   // v0.21.247: 3 tries per exit of the host, not per world
    if (!stuck) { s_outSinceMs = 0; return; }
    if (s_outEpoch != eb.WorldEpoch()) { s_outEpoch = eb.WorldEpoch(); s_outTries = 0; }
    if (s_outSinceMs <= 0) { s_outSinceMs = now; return; }
    if (now - s_outSinceMs < 3000.0 || s_outTries >= 3) return;
    s_outSinceMs = now;
    TakeOutOfHostMako(v, now, "");
}
static void TakeOutOfHostMako(APawn* v, double now, const std::string& why) {
    EngineBridge& eb = EngineBridge::Get();
    ++s_outTries;
    APawn* d = OwnShepardLE1(v);
    if (!d || d == v) { FLog("the host left the Mako and we play no squadmate, but our copy of it (" + eb.NameWithNumber(v) + ") has no driver to walk: we stay in it"); return; }
    const std::string at = FreeBesideMako(d, v);
    const bool ok = eb.PossessWithPlayerController(d);
    if (ok) CutMakoController(v);
    if (ok) eb.SetViewTarget(d);
    FLog("the host left the Mako and we play no squadmate: our PC takes our Shepard " + eb.NameWithNumber(d) + " out of our copy of it (" +
         eb.NameWithNumber(v) + "): " + (ok ? "OK" : "Possess FAILED") + at +
         " (try " + std::to_string(s_outTries) + ")" + why);
    if (ok) { PortGame::ShowNotice("ON FOOT", "The host got out of the Mako. You are on foot.", 5000.0); s_checkPawn = d; s_checkVeh = v; s_checkAtMs = now + 2000.0; }
}
int OutOfHostMakoForTalk() {
    EngineBridge& eb = EngineBridge::Get();
    APawn* v = eb.PlayerPawn();
    if (!NetManager::Get().IsClient() || PortSquad::Get().PossessedPawn() || !v || !eb.IsLiveObject(v) || eb.IsPendingKill(v) || !eb.IsA(v, "BioVehicleBase") ||
        PortGame::IsOwnVehicle(v) || PortSquad::Get().HostSpecialMode() != 0) return 0;
    if (MakoGunnerLE1::MsSinceHostInMako() < 1500.0 || !eb.WorldSettled()) return 1;
    if (s_outEpoch != eb.WorldEpoch()) { s_outEpoch = eb.WorldEpoch(); s_outTries = 0; }
    if (s_outTries >= 3) return 0;
    TakeOutOfHostMako(v, EngineBridge::NowMs(), ", before the host's talk starts here");
    s_outSinceMs = 0;
    return eb.PlayerPawn() == v ? 1 : 0;
}

// v0.21.254 (me1-qa 003110: the hold of .253 noted a spot the Mako copy had already been dragged to): between the host's exit and
// ours (the 3 s wait of OutOfHostMako, or until the host's Kismet exit is replayed here) our PC's pawn is still our copy of the
// host's Mako, and PortSquad's mirror put the host's Shepard samples on it: those are the host walking once he is out. While the
// host is out of the Mako (his special mode 0, or no Mako state for 1.5 s) they are not put on our Mako copy; it stays where he left it.
// v0.21.358 (E4125-1, me1-qa 004125/004130; the pawn dumps of 004120 and 004123 too): this ended when we took our squadmate, but our
// Shepard was still the Mako copy for ~0.2 s more (PortGame::OwnShepard names its driver on a later tick). In that gap one sample put
// the Mako on the host's Shepard, ~500 units off its place on the host, and it stayed there: so it holds while we play a squadmate too.
bool HoldsHostSamples(const APawn* p) {
    EngineBridge& eb = EngineBridge::Get();
    APawn* v = const_cast<APawn*>(p);
    if (!v || !NetManager::Get().IsClient() || !eb.IsA(v, "BioVehicleBase") || PortGame::IsOwnVehicle(v)) return false;
    static APawn* s_noted = nullptr;
    static uint32_t s_notedEpoch = 0;
    if (HostDrivesMako()) { s_noted = nullptr; return false; }
    if (PortSquad::Get().PossessedPawn()) return true;   // v0.21.358 (HoldMakoTick is for a client with no squadmate, as before)
    if (s_noted != v || s_notedEpoch != eb.WorldEpoch() || !s_holdVeh) {
        if (!s_holdVeh) HoldMako(v);   // the spot the host left it at, before anything else moves it
        if (s_noted != v || s_notedEpoch != eb.WorldEpoch()) {
            s_noted = v; s_notedEpoch = eb.WorldEpoch();
            const FVector at = eb.Location(v);
            FLog("the host is out of the Mako: our copy of it (" + eb.NameWithNumber(v) + Fmt(", at %.0f, %.0f, %.0f", at.X, at.Y, at.Z) +
                 ") no longer takes the host's Shepard samples (special mode " + std::to_string(PortSquad::Get().HostSpecialMode()) + ")");
        }
    }
    return true;
}

// v0.21.259 (me1-qa 003139: no damage path at all in a 25 s trace; SpawnGameOverGUI is EndGame's 3 s timer, m_fGameOverPauseTime 3,
// so EndGame ran when the pulse would land; .251 undid it only 3 s later, the GUI mode and the game-over music in between; the skip
// line's "hp -1" is GetHealth with no BioEpicPawnBehavior, a vehicle's, never a death): EndGame is caught the tick it sets
// bTriggeredGameOver on a client. The line names who the game holds dead (every squad member's and our pawn's behavior m_bIsDead,
// the Mako's driver), then the flag is cleared, the GUI mode taken off and the SpawnGameOverGUI timer cleared. A Mako copy the
// game marked dead (BioVehicleBehaviorBase.ReactToDeath: m_bIsDead, powertrain and functions off, then OnPlayerSquadDeath with a
// driver inside) is set alive again. The host decides the game over (.251's skip stays as a backstop).
static bool BehaviorDead(AActor* a) {
    EngineBridge& eb = EngineBridge::Get();
    UObject* beh = a ? Field<UObject*>(a, Actor_BioComponent) : nullptr;
    return beh && eb.IsLiveObject(beh) && eb.IsA(beh, "BioActorBehavior") && (Field<uint32_t>(beh, ActorBehavior_DeadFlags) & ActorBehavior_bIsDead);
}
static void ClientEndGameTick() {
    EngineBridge& eb = EngineBridge::Get();
    if (!NetManager::Get().IsClient()) return;
    UObject* wi = eb.WorldInfo();
    if (!wi || !eb.IsA(wi, "BioWorldInfo") || !(Field<uint32_t>(wi, BioWorldInfo_FlagsC88) & BioWorldInfo_bTriggeredGameOver)) return;
    std::string who;
    for (APawn* m : PortGame::SquadMembers())
        who += (who.empty() ? "" : ", ") + eb.NameWithNumber(m) + (BehaviorDead(m) ? " DEAD" : "");
    APawn* me = eb.PlayerPawn();
    std::string mine = me ? eb.NameWithNumber(me) + (BehaviorDead(me) ? " DEAD" : "") : std::string("none");
    std::string fix;
    if (me && eb.IsA(me, "BioVehicleBase")) {
        APawn* d = Field<APawn*>(me, Vehicle_Driver);
        mine += ", driver " + (d && eb.IsLiveObject(d) ? eb.NameWithNumber(d) + (BehaviorDead(d) ? " DEAD" : "") : std::string("none"));
        UObject* beh = Field<UObject*>(me, Actor_BioComponent);
        if (!PortGame::IsOwnVehicle(me) && BehaviorDead(me) && beh && eb.IsA(beh, "BioVehicleBehaviorBase")) {
            Field<uint32_t>(beh, ActorBehavior_DeadFlags) &= ~ActorBehavior_bIsDead;
            Parms::BoolParm on{ 1 };
            const bool p1 = eb.Call(beh, "SetPowertrainState", "BioVehicleBehaviorBase", &on);
            Parms::BoolParm on2{ 1 };
            const bool p2 = eb.Call(beh, "SetVehicleFunctionState", "BioVehicleBehaviorBase", &on2);
            fix += std::string("; our copy of the host's vehicle set alive again (powertrain ") + (p1 ? "on" : "FAILED") + ", functions " + (p2 ? "on" : "FAILED") + ")";
        }
    }
    // v0.21.392 (E2066-1): our copy of the host's Shepard, driven while our squadmate is lent, died as Saren's scene ended, stayed dead, and his talk was over
    // 10.7 s later. The host's Shepard lives, so ours does; health and place say something about what killed it
    if (me && !eb.IsA(me, "BioVehicleBase") && eb.IsA(me, "SFXPawn_Player") && BehaviorDead(me)) {
        const FVector at = eb.Location(me);
        const FVector v = Field<FVector>(me, Actor_Velocity);
        char line[200];
        snprintf(line, sizeof line, "; it died at (%.0f, %.0f, %.0f), health %.1f, velocity (%.0f, %.0f, %.0f), physics %u", at.X, at.Y, at.Z, eb.GetHealth(me), v.X, v.Y, v.Z,
                 static_cast<unsigned>(Field<uint8_t>(me, Actor_Physics)));
        fix += line;
        if (PortRevive::Get().HostDownSeen()) fix += "; left as it is: the host's Shepard is down";
        else {
            Parms::Resurrect rr{ 1.0f, 1, 0 };
            const bool called = eb.Call(me, "Resurrect", "BioPawn", &rr);
            if (!BehaviorDead(me)) {   // v0.21.393 (RUNT2 000097: alive but not to be seen): what OutsideWorldBounds and FellOutOfWorld set
                Field<float>(me, Actor_LifeSpan) = 0.0f;
                if (Field<uint32_t>(me, Actor_HiddenFlags) & Actor_bHidden) {
                    Parms::SetHidden h{ 0 };
                    eb.Call(me, "SetHidden", "Actor", &h);
                    fix += "; shown again";
                }
            }
            fix += std::string("; set alive again, the host's lives (Resurrect ") + (!called ? "NOT called" : rr.ReturnValue ? "took" : "refused") + ", now " +
                   (BehaviorDead(me) ? "still dead" : "alive") + ", health " + std::to_string(static_cast<int>(eb.GetHealth(me))) + ")";
        }
    }
    Field<uint32_t>(wi, BioWorldInfo_FlagsC88) &= ~BioWorldInfo_bTriggeredGameOver;
    const int modeBefore = eb.CurrentGameMode();
    UObject* pc = eb.PC();
    UObject* mgr = (pc && eb.IsA(pc, "BioPlayerController")) ? Field<UObject*>(pc, BioPC_GameModeManager) : nullptr;
    if (modeBefore == 7 && mgr && eb.IsLiveObject(mgr)) { Parms::EnableMode m{}; m.Mode = 7; eb.Call(mgr, "DisableMode", "SFXGameModeManager", &m); }
    UObject* game = Field<UObject*>(wi, WorldInfo_Game);
    bool cleared = false;
    static Sdk::FNameRaw s_timer{};
    static bool s_haveTimer = false;
    if (!s_haveTimer) s_haveTimer = eb.FindName("SpawnGameOverGUI", s_timer);
    if (game && s_haveTimer && eb.IsLiveObject(game)) { Parms::ClearTimer ct{ s_timer, nullptr }; cleared = eb.Call(game, "ClearTimer", "Actor", &ct); }
    static int s_logs = 0;
    if (s_logs < 20 && ++s_logs)
        FLog("our game started its game over (EndGame, bTriggeredGameOver): undone at once on a client, the host decides it; squad [" + who +
             "], our pawn " + mine + ", game mode " + std::to_string(modeBefore) + " -> " + std::to_string(eb.CurrentGameMode()) +
             ", failure screen timer " + (cleared ? "cleared" : "NOT cleared") + fix);
}

// v0.21.285 (me1-qa 003468, also 003437: the host got into the Mako mid-map (the Ilos landing); our PC stayed on our copy of the
// host's Shepard, on foot, so the seat key had no Mako ('our pawn no vehicle'), and SquadIntoMako, which needs our Shepard to be the
// Mako, left our Ashley shown while the host's rode hidden): a load into a Mako map has our PC in our copy of the Mako already. Now,
// when the host's Mako section has run 1 s with fresh Mako states and we play no squadmate and aren't on foot by choice, our PC takes
// the wheeled vehicle nearest our Shepard copy (which mirrors the host's Mako, so it stands at it) and that copy rides inside it, as
// the G3 way back above does; it is remembered as the vehicle's last driver, so the exit (OutOfHostMako) walks it out again.
static uint64_t s_intoEpoch = 0;
static int s_intoTries = 0;
static double s_intoSectionMs = 0;
static double s_intoFirstMs = 0;
static bool s_intoWaited = false;
static APawn* s_intoMako = nullptr;   // the Mako near us as the host got in (a wait can outlast the host's start)
static void ClientIntoHostMako(double now) {
    EngineBridge& eb = EngineBridge::Get();
    NetManager& net = NetManager::Get();
    PortSquad& squad = PortSquad::Get();
    if (s_intoEpoch != eb.WorldEpoch()) { s_intoEpoch = eb.WorldEpoch(); s_intoTries = 0; s_intoSectionMs = 0; s_intoFirstMs = 0; }
    const bool section = net.IsClient() && eb.InMission() && squad.HostSpecialMode() == 1 && MakoGunnerLE1::MsSinceHostInMako() < 1500.0;
    if (!section) {
        s_intoSectionMs = 0;
        if (squad.HostSpecialMode() != 1) s_intoFirstMs = 0;   // a short gap in the host's reports doesn't start the wait's limit again
        return;
    }
    auto nearMako = [&](APawn* from, float& best) {
        APawn* v = nullptr;
        for (APawn* p : eb.CollectPawns()) {
            if (!p || !eb.IsLiveObject(p) || eb.IsPendingKill(p) || !eb.IsA(p, "BioVehicleWheeled")) continue;
            const float d = (eb.Location(p) - eb.Location(from)).Size();
            if (d < best) { best = d; v = p; }
        }
        return v;
    };
    if (s_intoSectionMs <= 0) s_intoSectionMs = now;
    if (s_intoFirstMs <= 0) { s_intoFirstMs = now; s_intoWaited = false; s_intoMako = nullptr; }
    // E4102-1 (004102: a black screen after the X57 landing): our landing scene ends 1.1-1.3 s after the host's and puts the player in the
    // Mako itself (EnterVehicle); with our PC inside already its chain stopped before 'black off'. The 1 s counts from our own scene's end.
    // v0.21.355 (E4110-1, Ilos: a background matinee with a director track played on in normal play, and the wait kept the client out of the
    // Mako): only a scene our game shows as one counts (the Cinematic or Movie mode; X57's landing holds it to its end), 8 s at most.
    std::string scene;
    if (now - s_intoFirstMs < 8000.0 && PortGame::IsCinematicMode(eb.CurrentGameMode()) && PortScenes::Get().OurCinematicPlaying(&scene)) {
        if (!s_intoWaited) {
            float d = 2000.0f;
            APawn* from = eb.PlayerPawn();
            s_intoMako = from && eb.IsLiveObject(from) ? nearMako(from, d) : nullptr;
            FLog("the host got into the Mako while our own " + scene + " still plays (game mode " + std::to_string(eb.CurrentGameMode()) +
                 "): our PC waits for its end; " + (s_intoMako ? eb.NameWithNumber(s_intoMako) + " " + std::to_string(static_cast<int>(d)) + " units away" : std::string("no Mako near")));
        }
        s_intoSectionMs = now;
        s_intoWaited = true;
    } else if (s_intoWaited) {
        s_intoWaited = false;
        const bool over = now - s_intoFirstMs >= 8000.0;
        if (!over) s_intoMako = nullptr;
        FLog("our own scene " + std::string(over ? "still plays, no longer waited for, " : "ended ") + std::to_string(static_cast<int>(now - s_intoFirstMs)) +
             " ms after the host got into the Mako; our pawn now: " + (eb.PlayerPawn() ? eb.NameWithNumber(eb.PlayerPawn()) : std::string("none")));
    }
    if (now - s_intoSectionMs < 1000.0 || s_intoTries >= 3 || squad.PossessedPawn() || PortGame::OnFootInSpecial(net.MySlot())) return;
    APawn* me = eb.PlayerPawn();
    if (!me || !eb.IsLiveObject(me) || eb.IsPendingKill(me) || eb.IsA(me, "BioVehicleBase") || !eb.IsA(me, "BioPawn")) return;
    if (me == s_switchDriver) return;   // the G3 way back below takes its own Mako again
    float best = 2000.0f;
    APawn* v = nearMako(me, best);
    if (!v && s_intoMako && eb.IsLiveObject(s_intoMako) && !eb.IsPendingKill(s_intoMako) && eb.IsA(s_intoMako, "BioVehicleWheeled")) {
        v = s_intoMako;
        best = (eb.Location(v) - eb.Location(me)).Size();
    }
    if (!v) {
        if (s_intoTries == 0) { s_intoTries = 3; FLog("the host drives the Mako, but no wheeled vehicle stands within 2000 units of our Shepard copy: it stays our pawn"); }
        return;
    }
    ++s_intoTries;
    const bool ok = eb.PossessWithPlayerController(v);
    std::string fix;
    if (ok) {
        if (UObject* pc = eb.PC(); pc && Field<UObject*>(me, Pawn_Controller) == pc) { Field<UObject*>(me, Pawn_Controller) = nullptr; fix += ", its Controller cleared"; }
        Parms::SetPhysics ph{ 0, {} };
        eb.Call(me, "SetPhysics", "Actor", &ph);
        Field<uint32_t>(me, Actor_CollideFlags) &= ~kCollideWorld;
        const FVector vp = eb.Location(v);
        Parms::SetLocation sl{ { vp.X, vp.Y, vp.Z }, 0 };
        eb.Call(me, "SetLocation", "Actor", &sl);
        Parms::SetBase sb{};
        sb.NewBase = v;
        eb.Call(me, "SetBase", "Actor", &sb);
        Parms::SetHidden h{ 1 };
        eb.Call(me, "SetHidden", "Actor", &h);
        s_lastDriver = me;
        s_lastDriverVeh = v;
        s_switchEpoch = eb.WorldEpoch();
        s_intoTries = 3;
    }
    FLog("the host got into the Mako mid-map: our PC takes our copy of it, " + eb.NameWithNumber(v) + " (" + std::to_string(static_cast<int>(best)) +
         " units from our Shepard copy " + eb.NameWithNumber(me) + "): " + (ok ? "OK; our Shepard copy rides inside it" + fix : std::string("Possess FAILED")));
}

namespace {
// v0.21.287 (ME1 people session 19 Dec, #1: the Normandy -> Eden Prime drop is Pro10LandingDialogs in BIOA_NOR10_11_DS1, a Kismet
// SeqAct_Teleport of the local player plus BioSeqAct_SetStreamingState state_dropOff after the host's cargo-bay talk 916; that talk
// doesn't play on clients, so neither ran there and both clients stayed on the Normandy, 113065 units from the host's Shepard, until
// one loaded the host's save by hand). Client: when the host's Shepard jumps 20000+ units within one world during or just after a
// host scene, and our pawn stood within 5000 units of him before the jump, our pawn (and our hub body) go beside him once his
// scene has been over for 2 s. The new spot's levels stream in by our pawn's own trigger touches; until a floor is under it, it is
// held in place (no physics) for up to 15 s.
uint64_t s_catchEpoch = 0;
FVector s_catchHostLast;
double s_catchHostMs = 0, s_catchJumpMs = 0, s_catchQuietMs = 0, s_catchSceneMs = 0, s_catchHoldMs = 0;
float s_catchNearBefore = 1e9f;
int s_catchTries = 0;
APawn* s_catchHold = nullptr;

void ClientCatchUpToHost(double now) {
    EngineBridge& eb = EngineBridge::Get();
    NetManager& net = NetManager::Get();
    if (!net.IsClient() || !net.IsHandshaken() || !eb.WorldSettled()) return;
    if (eb.WorldEpoch() != s_catchEpoch) {
        s_catchEpoch = eb.WorldEpoch();
        s_catchHostMs = s_catchJumpMs = s_catchQuietMs = s_catchSceneMs = s_catchHoldMs = 0;
        s_catchNearBefore = 1e9f;
        s_catchTries = 0;
        s_catchHold = nullptr;
    }
    // a pawn put where no floor has streamed in yet: held until one is under it
    if (s_catchHold) {
        APawn* p = s_catchHold;
        FVector floor;
        const bool live = eb.IsLiveObject(p) && !eb.IsPendingKill(p);
        const bool haveFloor = live && FloorUnder(eb.Location(p), floor);
        if (!live || haveFloor || now - s_catchHoldMs > 15000.0) {
            s_catchHold = nullptr;
            if (live) {
                Field<FVector>(p, Actor_Velocity) = FVector(0, 0, 0);
                Parms::SetPhysics ph{ Physics_Falling, {} };
                eb.Call(p, "SetPhysics", "Actor", &ph);
                FLog(std::string("catch-up: ") + eb.NameWithNumber(p) + (haveFloor ? " has a floor under it now: falling again (" : " still has no floor after 15 s: falling anyway (") +
                     std::to_string(static_cast<int>((now - s_catchHoldMs) / 1000.0)) + " s held)");
            }
        }
    }
    APawn* host = PortSquad::Get().LocalShepard();
    APawn* me = eb.PlayerPawn();
    if (!host || !me) return;
    const FVector hp = eb.Location(host);
    // v0.21.380: parked for a scene, or ours to play while our squadmate is lent: where he was before the scene is kept while it runs, and
    // compared once he is back (until v0.21.378 our copy overshot the parking place, and that was taken for the jump)
    if (host == me || ParkedAt(hp)) {
        if (PortSquad::Get().HostInCinematic()) {
            s_catchSceneMs = now;
            if (s_catchHostMs > 0) s_catchHostMs = now;
        }
        return;
    }
    const bool scene = PortSquad::Get().HostInCinematic();
    if (scene) s_catchSceneMs = now;
    const float dMe = (eb.Location(me) - hp).Size();
    if (s_catchHostMs > 0 && now - s_catchHostMs < 3000.0) {
        const float jump = (hp - s_catchHostLast).Size();
        if (jump > 20000.0f && (scene || now - s_catchSceneMs < 3000.0) && s_catchNearBefore < 5000.0f) {
            s_catchJumpMs = now;
            s_catchQuietMs = 0;
            FLog("catch-up: the host's Shepard jumped " + std::to_string(static_cast<int>(jump)) + " units in this world during the host's scene; " +
                 "our " + eb.NameWithNumber(me) + " stood " + std::to_string(static_cast<int>(s_catchNearBefore)) + " units from him before: it follows once the scene is over");
        }
    }
    s_catchHostLast = hp;
    s_catchHostMs = now;
    s_catchNearBefore = dMe;
    if (s_catchJumpMs == 0) return;
    if (now - s_catchJumpMs > 90000.0) { FLog("catch-up: given up 90 s after the host's jump (our pawn still " + std::to_string(static_cast<int>(dMe)) + " units away)"); s_catchJumpMs = 0; return; }
    if (dMe < 10000.0f) { FLog("catch-up: our " + eb.NameWithNumber(me) + " is " + std::to_string(static_cast<int>(dMe)) + " units from the host's Shepard: nothing to move"); s_catchJumpMs = 0; return; }
    const int mode = eb.CurrentGameMode();
    if (scene || PortGame::IsCinematicMode(mode) || PortGame::IsConversationMode(mode) || eb.IsA(me, "BioVehicleBase")) { s_catchQuietMs = 0; return; }
    if (s_catchQuietMs == 0) s_catchQuietMs = now;
    if (now - s_catchQuietMs < 2000.0 || s_catchTries >= 2) return;
    ++s_catchTries;
    const double yaw = eb.Rotation(host).Yaw * (3.14159265358979 / 32768.0);
    auto put = [&](APawn* p, float back, float side) {
        const FVector c(hp.X - static_cast<float>(std::cos(yaw) * back - std::sin(yaw) * side),
                        hp.Y - static_cast<float>(std::sin(yaw) * back + std::cos(yaw) * side), hp.Z + 20.0f);
        Parms::SetBase b{};
        eb.Call(p, "SetBase", "Actor", &b);
        Parms::SetLocation loc{ { c.X, c.Y, c.Z }, 0 };
        eb.Call(p, "SetLocation", "Actor", &loc);
        Field<FVector>(p, Actor_Velocity) = FVector(0, 0, 0);
        FVector floor;
        const bool haveFloor = FloorUnder(c, floor);
        Parms::SetPhysics ph{ haveFloor ? Physics_Falling : Physics_None, {} };
        eb.Call(p, "SetPhysics", "Actor", &ph);
        if (!haveFloor && p == me) { s_catchHold = p; s_catchHoldMs = now; }
        return std::string(eb.NameWithNumber(p)) + Fmt(" at (%.0f, %.0f, %.0f)", c.X, c.Y, c.Z) + (loc.ReturnValue ? "" : " (SetLocation refused)") +
               (haveFloor ? "" : " (no floor loaded there yet: held still)");
    };
    std::string what = put(me, 150.0f, 120.0f);
    APawn* body = PortSquad::Get().HubBody();
    if (body && body != me && eb.IsLiveObject(body) && !eb.IsPendingKill(body)) what += "; our body " + put(body, 150.0f, -120.0f);
    FLog("catch-up: the host's scene moved the squad " + std::to_string(static_cast<int>(dMe)) + " units away and our game didn't follow: our " + what +
         " (try " + std::to_string(s_catchTries) + ")");
    s_catchQuietMs = now;   // a second try only if this one didn't take, 2 s on
}

} // namespace

void Tick() {
    EngineBridge& eb = EngineBridge::Get();
    const double now = EngineBridge::NowMs();
    ClientEndGameTick();   // v0.21.259
    ClientIntoHostMako(now);   // v0.21.285
    ClientCatchUpToHost(now);   // v0.21.287
    // v0.21.33 (G3): we play no squadmate and our PC holds the Mako's driver we switched to, while the host drives again: our PC takes
    // our copy of the Mako back
    if (s_switchDriver && NetManager::Get().IsClient() && !PortSquad::Get().PossessedPawn() && eb.PlayerPawn() == s_switchDriver &&
        HostMakoSinceSwitch()) {
        APawn* d = s_switchDriver;
        APawn* v = OwnShepardLE1(d);
        if (v && v != d) {
            const bool ok = eb.PossessWithPlayerController(v);
            // v0.21.255 (me1-qa 003114: after the way back our hidden Shepard copy still named our PC and rode 500 units off the Mako copy,
            // based on it where our walk-out had left it; ME1's Possess never clears the old pawn's Controller, ARCHITECTURE 5z85): it is
            // put on the Mako copy's spot (as the host's Shepard, ctrl None, at its Mako) and its Controller cleared
            std::string fix;
            if (ok && eb.IsLiveObject(d)) {
                if (UObject* pc = eb.PC(); pc && Field<UObject*>(d, Pawn_Controller) == pc) { Field<UObject*>(d, Pawn_Controller) = nullptr; fix += ", its Controller cleared"; }
                const FVector vp = eb.Location(v);
                if ((eb.Location(d) - vp).Size() > 50.0f) {
                    Parms::SetBase nb{}; eb.Call(d, "SetBase", "Actor", &nb);
                    Parms::SetLocation sl{ { vp.X, vp.Y, vp.Z }, 0 };
                    eb.Call(d, "SetLocation", "Actor", &sl);
                    Parms::SetBase sb{}; sb.NewBase = v; eb.Call(d, "SetBase", "Actor", &sb);
                    fix += sl.ReturnValue ? ", put inside it" : ", put inside it (SetLocation refused)";
                }
            }
            FLog("our PC takes our copy of the host's Mako back (" + eb.NameWithNumber(v) + "): " + (ok ? "OK" : "Possess FAILED") +
                 (fix.empty() ? std::string() : "; our Shepard " + eb.NameWithNumber(d) + fix));
        }
    }
    OutOfHostMako(now);   // v0.21.245 (15 Dec note 5)
    PlaceCheck(now);      // v0.21.251
    HoldMakoTick();       // v0.21.253
    // v0.21.250 (me1-qa 003088/003095/003096): after the host's exit a client with no claim stood on foot, but its game mode stayed
    // Vehicle (mode 1, camera SFXCameraMode_Vehicle: the view on or under the Mako, the keys the vehicle's); with a claim the game mode
    // went to Default. Our pawn not a vehicle and the mode Vehicle for 1.5 s: the game's own SFXGameModeManager.DisableMode(Vehicle)
    // (SFXGame.txt #22259; as OrphanConversationModeTick), 5 times per world at most.
    {
        static double s_vehModeSinceMs = 0;
        static uint64_t s_vehModeEpoch = 0;
        static int s_vehModeFixes = 0;
        if (s_vehModeEpoch != eb.WorldEpoch()) { s_vehModeEpoch = eb.WorldEpoch(); s_vehModeFixes = 0; }
        APawn* p = eb.PlayerPawn();
        constexpr int kModeVehicle = 1;   // PortGameLE1 ModeName: 0 Default, 1 Vehicle
        const bool orphan = NetManager::Get().IsClient() && p && eb.IsLiveObject(p) && !eb.IsA(p, "BioVehicleBase") && eb.CurrentGameMode() == kModeVehicle;
        if (!orphan) s_vehModeSinceMs = 0;
        else if (s_vehModeSinceMs == 0) s_vehModeSinceMs = now;
        else if (now - s_vehModeSinceMs >= 1500.0 && s_vehModeFixes < 5) {
            s_vehModeSinceMs = 0;
            ++s_vehModeFixes;
            UObject* pc = eb.PC();
            UObject* mgr = (pc && eb.IsA(pc, "BioPlayerController")) ? Field<UObject*>(pc, BioPC_GameModeManager) : nullptr;
            Parms::EnableMode m{};   // DisableMode's parms: Mode 0x0, the optional ModeSpecifier 0x4
            m.Mode = static_cast<uint8_t>(kModeVehicle);
            const bool ok = mgr && eb.IsLiveObject(mgr) && eb.Call(mgr, "DisableMode", "SFXGameModeManager", &m);
            FLog("our pawn " + eb.NameWithNumber(p) + " is on foot but the game mode is still Vehicle (1.5 s): " +
                 (ok ? "DisableMode(Vehicle) called, game mode now " + std::to_string(eb.CurrentGameMode()) : std::string("DisableMode NOT called (no game mode manager)")));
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
    // v0.21.381 (G13): the host's lift has let its squad out, we got in with him and are on another floor (standing in a stopped car, not falling)
    static double s_liftApartMs = 0;
    const double out = PortScenes::Get().LiftOutMs();
    if (out > 0 && now - out > 60000.0) PortScenes::Get().LiftDone();
    else if (out > 0 && host && host != me && !ParkedAt(eb.Location(host)) && now - out > 4000.0) {
        const float dz = eb.Location(host).Z - at.Z;
        if (std::fabs(dz) < 1500.0f) s_liftApartMs = 0;
        else if (s_liftApartMs <= 0) s_liftApartMs = now;
        else if (now - s_liftApartMs >= kLostForMs) {
            s_liftApartMs = 0;
            PortScenes::Get().LiftDone();
            FLog(eb.NameWithNumber(me) + Fmt(" was left behind by the host's lift (z %.0f, host z %.0f)", at.Z, eb.Location(host).Z, 0.0));
            if (PlaceBesideHost(me, "left behind by the host's lift")) { s_lostSinceMs = 0; s_cooldownUntilMs = now + 5000.0; return; }
        }
    } else s_liftApartMs = 0;
    const float killZ = wi ? Field<float>(wi, ZoneInfo_KillZ) : -1e30f;
    const bool belowKillZ = at.Z < killZ;
    // v0.21.44 (ME1 QA 001516: on foot by choice, sliding down a slope below the host's Mako, pulled back 3 times): not while we are on
    // foot during the host's drive (the host is the Mako, wherever it goes); the level's KillZ still counts
    // v0.21.381 (G13, the user's session of 27 Dec: left 3500 units below after a lift ride; noticed three times, never moved, as one tick of not
    // falling began the 3 s anew): once the fall was seen, it counts until we are no longer that far below
    const bool farBelow = host && host != me && !PortGame::OnFootInSpecial(NetManager::Get().MySlot()) && !ParkedAt(eb.Location(host)) &&
                          (Field<uint8_t>(me, Actor_Physics) == Physics_Falling || s_lostSinceMs > 0) && eb.Location(host).Z - at.Z > kFarBelowHost;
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
