#include "HammerLE2.hpp"
#include "ChaseLE2.hpp"

#include <algorithm>
#include <climits>
#include <cstdlib>
#include <cmath>
#include <cstdio>
#include <cstring>
#include <string>
#include <vector>

#include "Core/Log.hpp"
#include "EngineBridge.hpp"
#include "GameState.hpp"
#include "Network/NetManager.hpp"
#include "PortGame.hpp"
#include "PortSquad.hpp"
#include "PortStateNet.hpp"
#include "StateNet.hpp"
#include "SdkLayout.hpp"

namespace ME3Coop {
namespace HammerLE2 {

using namespace Sdk;

namespace {
constexpr double kRespawnMs = 5000.0;     // the user: "a new one after a few seconds"
constexpr double kSplitGraceMs = 5000.0;  // v0.21.110 (the user 13 Dec ~10:50, DECISIONS f2717dde): no enemy turned onto a new co-op Hammerhead for ~5 s
constexpr double kRetryMs = 3000.0;       // a step that didn't take (spawn, drive) is tried again
constexpr int kMaxSpawnTries = 5;         // in a row without a vehicle: stop for this section (logged)
constexpr float kSide = 700.0f;           // ours starts this far to the right of the host's copy (the probe's default)
// v0.19.162 (QA 001223: ours drove into the lava, and the client's game showed CRITICAL MISSION FAILURE: our pawn's death runs
// BioPlayerSquad.Died -> SFXGame.OnPlayerSquadDeath -> SignalEndGame, script to script, so the client's game-over skip never saw it).
// Our own world never damages ours (bCanBeDamaged off; the host decides its destruction, stage 2), and a fall toward the world's
// KillZ (which kills without damage) counts as destroyed: ours is left and replaced.
// v0.21.2 (people session 13 Nov, A1/A2, me2-qa): "far below the host's copy" (2500 units) is gone: the section's hills are
// thousands of units high, so every client whose host drove uphill "fell" (16 and 10 times; the host's copies churned 27 times
// with the 5 s gaps). A5: lava (a pain-causing PhysicsVolume, which can't hurt ours) now counts as a fall too.
constexpr float kFallMargin = 600.0f;     // this far above KillZ
constexpr double kPainMs = 1500.0;        // in a pain-causing volume this long (lava: 150 a second) = lost
constexpr float kInstantPain = 10000.0f;  // a pit's volume (10000000 a second, DmgType_Fell): lost at once

bool s_registered = false;
bool s_active = false;
UObject* s_own = nullptr;                 // our own Hammerhead (spawned here)
std::vector<UObject*> s_probe;            // Stage1Probe's `hammer spawn` vehicles
double s_nextStepMs = 0;
double s_deadSinceMs = 0;
int s_spawnTries = 0;
int s_count = 0;                          // ours this section (the first, then respawns)
bool s_gaveUp = false;
std::string s_map;
// v0.19.163 (QA 001224: `hammer killown` left and destroyed ours in one tick; the driver, the host's Shepard copy, died with it and
// the client's game went to its death view, mode 7; and the destroyed actor still read as live, so the next step drove into it).
// A replacement now: leave ours, destroy it once our pawn is out (kRetireMs at the earliest), and spawn the next one on our own
// timer. The driver can't be damaged by our world during the section (bCanBeDamaged off, put back at the end).
constexpr double kRetireMs = 1000.0;
UObject* s_retire = nullptr;              // ours being replaced: destroyed once we're out of it
double s_retireAtMs = 0;
double s_respawnAtMs = 0;                 // 0 = none due
double s_painSinceMs = 0;                 // v0.21.2: ours entered a pain-causing volume (0 = not in one)
UObject* s_painVolume = nullptr;
APawn* s_driver = nullptr;                // the pawn we drive with (protected while the section runs)
bool s_driverHadDamage = false;

// v0.21.136 (me2-qa 003223, Overlord BioP_Unc1Base2: the section 'ended' 0.7 s after it began and our copy of the host's Hammerhead
// stayed behind, 'DIVERGE hammer1' for 13 min): EngineBridge::InMission asks for a squadmate in our squad, and this map's Kismet
// takes the client's out for the drive. The host's word that it is in a mission counts too.
// v0.21.138 (me2-qa 003232: the host never made its copy of the client's own Hammerhead, 'DIVERGE tag2' for the whole drive): the
// host's squad empties too ('BioP_Unc1Base2 counts as a hub now' as the drive starts), so HostTick skipped it. The section itself
// (the host's special mode, ours on the host, the roster's on a client) counts as well.
bool InSectionWorld() {
    PortSquad& sq = PortSquad::Get();
    return EngineBridge::Get().InMission() || sq.HostSpecialMode() != 0 || (NetManager::Get().IsClient() && sq.HostInMission());
}
bool LiveVehicle(UObject* o) {
    EngineBridge& eb = EngineBridge::Get();
    // v0.19.181 (QA 001297: a destroyed copy still read as live until its samples stopped): bDeleteMe too
    return o && eb.IsLiveObject(o) && !eb.IsPendingKill(o) && eb.IsA(o, "SFXVehicleHover") && !(Field<uint32_t>(o, Actor_Flags278) & Actor_bDeleteMe);
}
// v0.21.100 (me2-qa 002704: the host's Hammerhead burnt and was destroyed while 'hammer1 health' read 1000/1000 throughout): a
// Hammerhead's health is its SFXModule_Damage's CurrentHealth (SFXVehicleHover.TakeDamage, ME2 dump SFXGame.txt #32039, passes
// DmgModule.CurrentHealth to its audio; SFXModule_Damage.ApplyDamageToHealth lowers it). Pawn.Health, which every line here read
// until now, never moves. Without a damage module: Pawn.Health as before (logged once).
std::string Nm(UObject* o);
UObject* DamageModuleOf(UObject* v) {
    EngineBridge& eb = EngineBridge::Get();
    auto& modules = Field<TArray<UObject*>>(v, Actor_Modules);
    for (int i = 0; modules.Data && i < modules.Count && i < 32; ++i)
        if (modules.Data[i] && eb.IsLiveObject(modules.Data[i]) && eb.IsA(modules.Data[i], "SFXModule_Damage")) return modules.Data[i];
    return nullptr;
}
int32_t VehicleHealth(UObject* v, int32_t* maxOut = nullptr) {
    if (UObject* dm = v ? DamageModuleOf(v) : nullptr) {
        if (maxOut) *maxOut = static_cast<int32_t>(Field<float>(dm, ModuleDamage_MaxHealthValue) + 0.5f);
        return static_cast<int32_t>(std::ceil(Field<float>(dm, ModuleDamage_CurrentHealth)));
    }
    static bool s_logged = false;
    if (v && !s_logged) { s_logged = true; Log("HammerLE2: " + Nm(v) + " has no SFXModule_Damage: its health is read from Pawn.Health"); }
    if (maxOut) *maxOut = v ? Field<int32_t>(v, Pawn_HealthMax) : 0;
    return v ? Field<int32_t>(v, Pawn_Health) : 0;
}
void SetVehicleHealth(UObject* v, int32_t hp) {
    if (UObject* dm = DamageModuleOf(v)) Field<float>(dm, ModuleDamage_CurrentHealth) = static_cast<float>(std::max(0, hp));
    else Field<int32_t>(v, Pawn_Health) = hp;
}
bool OwnVehicle(APawn* pawn) {
    UObject* o = pawn;
    if (!o) return false;
    if (o == s_own || o == s_retire) return true;   // v0.19.163: the one being replaced too
    return std::find(s_probe.begin(), s_probe.end(), o) != s_probe.end();
}
// the level's own Hammerhead here: our copy of the host's (the first vehicle that isn't ours)
bool IsPuppetVehicle(UObject* o);   // v0.19.181: the copies of other players' own Hammerheads aren't the level's
APawn* LevelVehicle() {
    EngineBridge& eb = EngineBridge::Get();
    for (APawn* v : eb.CollectPawns())
        if (eb.IsA(v, "SFXVehicleHover") && !OwnVehicle(v) && !IsPuppetVehicle(v)) return v;
    return nullptr;
}
APawn* MirrorCopy() {   // PortSquad's mirror of the host's Shepard moves this while we drive ours
    return s_active && LiveVehicle(s_own) ? LevelVehicle() : nullptr;
}
void Register() {
    if (s_registered) return;
    s_registered = true;
    PortGame::RegisterOwnVehicle(&OwnVehicle);
    PortGame::RegisterHostVehicleCopy(&MirrorCopy);
}
std::string Nm(UObject* o) {
    EngineBridge& eb = EngineBridge::Get();
    return o && eb.IsLiveObject(o) ? eb.NameWithNumber(o) : std::string("none");
}

bool Leave(APawn* vehicle) {
    Parms::DriverLeave p{};
    p.bForceLeave = 1;
    const bool called = EngineBridge::Get().Call(vehicle, "DriverLeave", "Vehicle", &p);
    return called && p.ReturnValue;
}

bool FollowsHost(UObject* v);   // v0.21.76: our copy of the host's Hammerhead, moved by its samples
UObject* Spawn(APawn* src, APawn* nearPawn = nullptr) {
    EngineBridge& eb = EngineBridge::Get();
    UObject* arch = Field<UObject*>(src, Object_ObjectArchetype);
    UObject* outer = Field<UObject*>(src, Object_Outer);
    if (!arch || !eb.IsLiveObject(arch) || eb.FullPath(arch, 12).find("TheWorld") != std::string::npos) {
        Log("HammerLE2: " + Nm(src) + "'s archetype " + Nm(arch) + " is no archetype; no Hammerhead of ours");
        return nullptr;
    }
    if (!outer || !eb.IsLiveObject(outer) || !eb.IsA(outer, "Level")) {   // the native spawn puts it in the owner's level (QA 001211)
        Log("HammerLE2: " + Nm(src) + "'s outer is no Level; no Hammerhead of ours");
        return nullptr;
    }
    // v0.19.184 (QA 001307/001310: replacements came at (16300 -1147 13) and (6556 2882 1338), ~12,000 units from where every watch
    // put our copy of the host's Hammerhead; the first one, at the section's start, was right): a replacement spawns beside our own
    // pawn (the driver, placed beside the host's copy when ours was lost), not beside a copy nothing mirrors meanwhile
    // v0.21.76 (me2-qa 002340: with our Shepard 450 units to one side of the host's, kSide from it was 187 units from the host's
    // vehicle, and on the host our new one knocked it into the lava): from the host's copy itself while it follows the host (v0.21.0)
    const FVector l = (nearPawn && EngineBridge::Get().IsLiveObject(nearPawn) && !FollowsHost(src)) ? eb.Location(nearPawn) : eb.Location(src);
    if (nearPawn) {
        const FVector s = eb.Location(src);
        char buf[160];
        std::snprintf(buf, sizeof buf, " (our pawn at (%.0f %.0f %.0f), the host's copy at (%.0f %.0f %.0f))", l.X, l.Y, l.Z, s.X, s.Y, s.Z);
        Log("HammerLE2: a new Hammerhead beside " + Nm(nearPawn) + buf);
    }
    const FRotator r = Field<FRotator>(src, Actor_Rotation);
    const double yaw = (r.Yaw & 0xFFFF) * (6.283185307179586 / 65536.0);
    Parms::ActorSpawn sp{};
    sp.SpawnClass = eb.ClassOf(src);
    sp.SpawnOwner = src;
    sp.SpawnLocation = { l.X - static_cast<float>(std::sin(yaw) * kSide), l.Y + static_cast<float>(std::cos(yaw) * kSide), l.Z + 120.0f };
    sp.SpawnRotation = { 0, r.Yaw, 0 };
    sp.ActorTemplate = arch;
    sp.bNoCollisionFail = 1;
    if (!eb.Call(src, "Spawn", "Actor", &sp)) return nullptr;
    UObject* v = static_cast<UObject*>(sp.ReturnValue);
    // v0.19.183 (QA 001307: a replacement appeared at (6556 2882 1338) "beside" ours at (4047 -1519 356)): where it was asked for
    if (v && eb.IsLiveObject(v)) {
        const FVector want(sp.SpawnLocation.X, sp.SpawnLocation.Y, sp.SpawnLocation.Z);
        const FVector got = eb.Location(static_cast<APawn*>(v));
        if ((got - want).Size() > 300.0f) {
            Parms::SetLocation loc{ { want.X, want.Y, want.Z }, 0 };
            const bool ok = eb.Call(v, "SetLocation", "Actor", &loc);
            char buf[200];
            std::snprintf(buf, sizeof buf, " came at (%.0f %.0f %.0f), asked (%.0f %.0f %.0f): SetLocation %s", got.X, got.Y, got.Z, want.X, want.Y, want.Z, ok ? "ok" : "refused");
            Log("HammerLE2: " + Nm(v) + buf);
        }
    }
    return v;
}

void Destroy(UObject* v) {
    if (!LiveVehicle(v)) return;
    Parms::BoolReturn d{};
    EngineBridge::Get().Call(v, "Destroy", "Actor", &d);
}

void ProtectDriver(APawn* p) {
    EngineBridge& eb = EngineBridge::Get();
    if (p == s_driver || !p || !eb.IsLiveObject(p)) return;
    uint32_t& f = Field<uint32_t>(p, Actor_Flags27C);
    s_driver = p;
    s_driverHadDamage = (f & Actor_bCanBeDamaged) != 0;
    f &= ~Actor_bCanBeDamaged;
    Log("HammerLE2: our driver " + Nm(p) + " can't be damaged by our world while the section runs");
}
void ReleaseDriver() {
    EngineBridge& eb = EngineBridge::Get();
    if (s_driver && eb.IsLiveObject(s_driver) && !eb.IsPendingKill(s_driver) && s_driverHadDamage) {
        Field<uint32_t>(s_driver, Actor_Flags27C) |= Actor_bCanBeDamaged;
        Log("HammerLE2: our driver " + Nm(s_driver) + " can be damaged again");
    }
    s_driver = nullptr;
}
// leave ours and have it destroyed once we're out; the next one comes after kRespawnMs
void Replace(const std::string& why, double now) {
    EngineBridge& eb = EngineBridge::Get();
    if (!LiveVehicle(s_own)) return;
    APawn* own = static_cast<APawn*>(s_own);
    if (eb.PlayerPawn() == own) {
        Leave(own);
        // v0.19.165 (QA 001230/001233: on foot where ours was, in the lava, the driver died ~1 s later whatever bCanBeDamaged said)
        if (APawn* src = LevelVehicle()) if (eb.PlayerPawn() && eb.PlayerPawn() != own) PlaceBeside(eb.PlayerPawn(), src, 450.0f);
    }
    s_retire = s_own;
    s_retireAtMs = now + kRetireMs;
    s_own = nullptr;
    s_respawnAtMs = now + kRespawnMs;
    Log("HammerLE2: our Hammerhead " + Nm(s_retire) + " " + why + "; left, removed in a moment, a new one in " + std::to_string(static_cast<int>(kRespawnMs / 1000)) + " s");
    GameState::Get().SetStatus("Your Hammerhead was lost. A new one comes in a few seconds.");
}
void RetireTick(double now) {
    if (!s_retire) return;
    EngineBridge& eb = EngineBridge::Get();
    if (!LiveVehicle(s_retire)) { s_retire = nullptr; return; }
    if (now < s_retireAtMs) return;
    APawn* v = static_cast<APawn*>(s_retire);
    if (eb.PlayerPawn() == v || Field<UObject*>(v, Vehicle_Driver)) {   // still in it: leave again and wait
        Leave(v);
        s_retireAtMs = now + kRetireMs;
        return;
    }
    Destroy(s_retire);
    Log("HammerLE2: " + Nm(s_retire) + " removed");
    s_retire = nullptr;
}

// ---- v0.19.177 (the user 36ee848c, stage 2, step 1): the host's copy of each client's own Hammerhead -------------------------
// A client driving its own sends that vehicle's transform flagged MovementFlags::OwnVehicle (PortSquad, RemoteVehicleSupport). The
// host spawns a puppet for that player beside its own (the same Spawn as the client's, owner = the level's Hammerhead: P158-1 passed
// on the host), moves it to each sample, and removes it 3 s after the samples stop or when the host's section ends. This step logs
// whether the host's enemies fight it (its Health), and what the host's world does to it; the client isn't told yet.
struct HostPuppet {
    UObject* v = nullptr;
    bool have = false;
    FVector pos, vel;
    FRotator rot;
    double lastMs = 0;
    double blockUntilMs = 0;               // after a puppet's destruction: no new one before this
    int32_t lastHealth = INT32_MIN;
    int spawnFails = 0;
    int32_t sentHealth = INT32_MIN;        // v0.19.180: what its player was last told
    double sentMs = 0;
    uint8_t serial = 0;
    double deadSinceMs = 0;                // health <= 0 here since
    double graceUntilMs = 0;               // v0.21.110 (the user, DECISIONS f2717dde): split fire leaves a new one alone until then
};
HostPuppet s_puppets[kMaxPlayers];

bool IsPuppetVehicle(UObject* o) {
    if (!o) return false;
    for (const HostPuppet& h : s_puppets) if (h.v == o) return true;
    return false;
}
// v0.19.180 (stage 2, step 2: the host decides): its player is told our copy's health (on a change, at most 4 a second) and its
// destruction (OwnVehicleState, ME2 protocol 512); the client replaces its own on a destruction
void SendState(uint8_t slot, HostPuppet& h, int32_t health, int32_t healthMax, bool destroyed) {
    OwnVehicleStatePacket s{};
    s.flags = destroyed ? kOwnVehicleDestroyed : 0;
    s.serial = h.serial;
    s.health = health;
    s.healthMax = healthMax;
    NetManager::Get().SendToSlot(slot, CH_WORLD, s, true);
    h.sentHealth = health;
    h.sentMs = EngineBridge::NowMs();
    if (destroyed) Log("HammerLE2: told Player " + std::to_string(slot + 1) + " its Hammerhead was destroyed here");
}
void HostSample(uint8_t slot, const PawnTransformPacket& p) {
    // v0.19.181 (stage 2: the other clients see it too): on a client, another client's (the host relays the samples); never ours
    NetManager& net = NetManager::Get();
    if (slot == 0 || slot >= kMaxPlayers || (!net.IsHost() && slot == net.MySlot())) return;
    HostPuppet& h = s_puppets[slot];
    h.pos = FVector(p.posX, p.posY, p.posZ);
    h.vel = FVector(p.velX, p.velY, p.velZ);
    h.rot = FRotator(p.pitch, p.yaw, p.roll);
    h.lastMs = EngineBridge::NowMs();
    h.have = true;
}
void RemovePuppet(uint8_t slot, const char* why) {
    HostPuppet& h = s_puppets[slot];
    if (LiveVehicle(h.v)) {
        Destroy(h.v);
        Log("HammerLE2: Player " + std::to_string(slot + 1) + "'s Hammerhead here " + Nm(h.v) + " removed (" + why + ")");
    }
    h.v = nullptr;
    h.lastHealth = INT32_MIN;
}
// v0.21.206 (me2-qa 003829): Lair of the Shadow Broker's car chase. The level's volumes took the host's copy of a client's car for the
// player's: the fail volumes restarted the host's chase (5 of 5), and the end volume would end it. There a copy touches nothing.
bool ChaseMap() {
    std::string m = EngineBridge::Get().MapName();
    for (char& c : m) c = static_cast<char>(tolower(static_cast<unsigned char>(c)));
    return m == "biop_exp1lvl2";
}
void NoTouch(UObject* v, bool log) {
    Parms::SetCollision sc{ 0u, 0u, 0u };
    const bool ok = EngineBridge::Get().Call(v, "SetCollision", "Actor", &sc);
    if (log) Log("HammerLE2: " + Nm(v) + " touches nothing here (the car chase): SetCollision " + (ok ? "ok" : "refused") + ", actors " +
                 ((Field<uint32_t>(v, Actor_CollideFlags) & Actor_bCollideActors) ? "ON" : "off"));
}
void HostTick(double now) {
    EngineBridge& eb = EngineBridge::Get();
    APawn* src = nullptr;
    for (APawn* v : eb.CollectPawns())
        if (eb.IsA(v, "SFXVehicleHover") && !IsPuppetVehicle(v) && !OwnVehicle(v)) { src = v; break; }
    for (uint8_t slot = 1; slot < kMaxPlayers; ++slot) {
        HostPuppet& h = s_puppets[slot];
        const bool fresh = h.have && now - h.lastMs < 3000.0;
        if (!src || !InSectionWorld() || !fresh) {
            if (h.v) RemovePuppet(slot, !src ? "no Hammerhead section here" : "its player's samples stopped");
            if (!fresh) h.have = false;
            continue;
        }
        if (h.v && !LiveVehicle(h.v)) {   // the host's world destroyed it
            Log("HammerLE2: Player " + std::to_string(slot + 1) + "'s Hammerhead here was destroyed by the host's world (last health " +
                std::to_string(h.lastHealth) + "); a new one in 5 s");
            if (NetManager::Get().IsHost() && h.sentHealth != 0) SendState(slot, h, 0, h.lastHealth > 0 ? h.lastHealth : 0, true);   // v0.19.180 (once per copy)
            h.v = nullptr;
            h.lastHealth = INT32_MIN;
            h.sentHealth = INT32_MIN;
            h.blockUntilMs = now + kRespawnMs;
            continue;
        }
        if (!h.v) {
            if (now < h.blockUntilMs || h.spawnFails >= kMaxSpawnTries) continue;
            UObject* v = Spawn(src);
            if (!LiveVehicle(v)) {
                if (++h.spawnFails >= kMaxSpawnTries) Log("HammerLE2: no Hammerhead for Player " + std::to_string(slot + 1) + " here after " + std::to_string(h.spawnFails) + " tries");
                h.blockUntilMs = now + kRetryMs;
                continue;
            }
            h.spawnFails = 0;
            h.v = v;
            if (ChaseMap()) NoTouch(v, true);   // before its first move
            ++h.serial;
            if (NetManager::Get().IsHost()) {   // v0.21.110: the respawn grace (every new copy, the first one too)
                h.graceUntilMs = now + kSplitGraceMs;
                Log("HammerLE2: split fire: Player " + std::to_string(slot + 1) + "'s new Hammerhead " + Nm(v) + ": grace for 5 s (no enemy turned onto it)");
            }
            if (!NetManager::Get().IsHost()) Field<uint32_t>(v, Actor_Flags27C) &= ~Actor_bCanBeDamaged;   // v0.19.181: the host's copy decides
            // v0.19.182 (QA 001304: the copy spawned but never followed its samples): a driverless rigid-body vehicle snaps back to its
            // physics body after each SetLocation; a copy needs no physics of its own, it follows its player's samples
            {
                const uint8_t ph = Field<uint8_t>(v, Actor_Physics);
                Parms::SetPhysics none{ Physics_None, {} };
                EngineBridge::Get().Call(v, "SetPhysics", "Actor", &none);
                Log("HammerLE2: " + Nm(v) + " physics " + std::to_string(ph) + " -> " + std::to_string(Field<uint8_t>(v, Actor_Physics)) + " (it follows its player)");
            }
            h.sentHealth = INT32_MIN;
            Log("HammerLE2: Player " + std::to_string(slot + 1) + "'s Hammerhead here: " + Nm(v) + " (health " + std::to_string(VehicleHealth(v)) +
                ", can be damaged " + ((Field<uint32_t>(v, Actor_Flags27C) & Actor_bCanBeDamaged) ? "yes" : "no") + ", weapon " + Nm(Field<UObject*>(v, Pawn_Weapon)) + ")");
        }
        APawn* pv = static_cast<APawn*>(h.v);
        if (eb.PlayerPawn() == pv) {   // the host got in: not theirs
            Leave(pv);
            Log("HammerLE2: the host got into Player " + std::to_string(slot + 1) + "'s Hammerhead " + Nm(pv) + ": left");
        }
        if ((Field<uint32_t>(pv, Actor_CollideFlags) & Actor_bCollideActors) && ChaseMap()) NoTouch(pv, true);   // the game put it back on
        eb.ApplyPuppetTransform(pv, h.pos, h.rot, h.vel);
        int32_t hmax = 0;
        const int32_t hp = VehicleHealth(pv, &hmax);   // v0.21.100: the damage module's (Pawn.Health never moved)
        if (h.lastHealth != INT32_MIN && hp != h.lastHealth)
            Log("HammerLE2: Player " + std::to_string(slot + 1) + "'s Hammerhead here " + Nm(pv) + " health " + std::to_string(h.lastHealth) + " -> " + std::to_string(hp));
        h.lastHealth = hp;
        if (!NetManager::Get().IsHost()) continue;   // v0.19.181: a client's copy only follows
        // v0.21.24 (the 26 Nov ME2 people session, A5: "on the host's screen they turn invisible and stay invisible"): N7 Shipwreck's
        // lava is a Kismet kill volume (BioD_N7Shipwreck Main_Sequence.SequenceReference_9.Sequence_336: SeqEvent_Touch ->
        // BioSeqAct_DoActionInVolume (BioPawn) -> BioSeqAct_KillPawn), and KillPawn.Activated calls Pawn.Died with Health untouched
        // (SFXGame #16347). The host's copy died there with health 100, so the health test below never saw it; dead counts as 0.
        const bool killed = hp > 0 && eb.IsDownOrDead(pv);
        if (killed && h.sentHealth != 0)
            Log("HammerLE2: Player " + std::to_string(slot + 1) + "'s Hammerhead here " + Nm(pv) + " was killed by the host's world (health " +
                std::to_string(hp) + "): destroyed for its player too");
        if (hp <= 0 || killed) {   // v0.19.180: dying here: the player's is destroyed now; our wreck goes 3 s later
            if (h.sentHealth != 0) { SendState(slot, h, 0, hmax, true); h.sentHealth = 0; h.deadSinceMs = now; }
            else if (now - h.deadSinceMs > 3000.0) {
                Destroy(h.v);
                // v0.21.111 (me2-qa 002778: the client had its new one 5 s after the destroy, our copy came 3.6 s later): the 5 s count
                // from the destroy (its player's count starts at our word), not from the wreck's removal 3 s on
                h.blockUntilMs = h.deadSinceMs + kRespawnMs;
                char left[32];
                std::snprintf(left, sizeof left, "%.1f", std::max(0.0, h.blockUntilMs - now) / 1000.0);
                Log("HammerLE2: Player " + std::to_string(slot + 1) + "'s wrecked Hammerhead here removed; a new one in " + left + " s (5 s from the destroy)");
                h.v = nullptr;
                h.lastHealth = INT32_MIN;
                h.sentHealth = INT32_MIN;
            }
        } else if (hp != h.sentHealth && now - h.sentMs >= 250.0) {
            SendState(slot, h, hp, hmax, false);
        }
    }
}
// v0.19.182: our copy of that player's own Hammerhead, for its shots (PortFx replays them on it: the launcher's fire effects are
// SFXWeapon.PlayFireEffects, the muzzle flash; no projectile, no damage)
APawn* VehicleFor(uint8_t slot) {
    if (slot >= kMaxPlayers) return nullptr;
    // v0.21.2 (people session A3): on a client, the host's (slot 0) is the level's own Hammerhead, which the host drives
    if (slot == 0) return NetManager::Get().IsClient() ? LevelVehicle() : nullptr;
    UObject* v = s_puppets[slot].v;
    return LiveVehicle(v) ? static_cast<APawn*>(v) : nullptr;
}
const PortGame::RemoteVehicleSupport kRemoteVehicle{ &HostSample, &VehicleFor };

// v0.19.180, client: the host's word on our own Hammerhead. Health as the host's copy has it (at least 1 here: our world never
// kills it); destroyed: replaced as after a fall
int s_stateLogs = 0;
UObject* s_destroyedWordObj = nullptr;   // v0.21.45: our Hammerhead the host said was destroyed, and when
double s_destroyedWordMs = 0;
int s_destroyedWordCount = 0;              // v0.21.59: s_count at that word (a later one at the same address is its replacement)
int s_lastDestroyedSerial = -1;          // the host's copy we were last told was destroyed (a repeat isn't our next one)
// v0.21.107 (me2-qa 002770: every client line read '700 -> x', and StateNet 'DIVERGE hammer2 health host=714 client=464'): ours
// is never hit here, so SFXVehicleHover.Tick's self-repair (SFXGame.txt ~line 213457: after SelfRepairDelay from LastHitTime, up
// to MaxHealth) filled it back to 700 between the host's words. The host's copy repairs too and says so; ours holds the host's value.
UObject* s_heldObj = nullptr;              // the vehicle s_heldHp was set on (cleared at each new one of ours, End and a map change)
int32_t s_heldHp = INT32_MIN;
void HoldHealthTick() {
    if (!s_heldObj || s_heldObj != s_own || s_heldHp == INT32_MIN || !LiveVehicle(s_own)) return;
    SetVehicleHealth(s_own, s_heldHp);   // a plain field write; the float may sit a fraction above the held value
}
void ClientState(const OwnVehicleStatePacket& s) {
    EngineBridge& eb = EngineBridge::Get();
    if (!LiveVehicle(s_own)) { if (s_stateLogs++ < 10) Log("HammerLE2: the host's word on our Hammerhead (health " + std::to_string(s.health) + (s.flags & kOwnVehicleDestroyed ? ", destroyed" : "") + "): we have none now"); return; }
    if (s.flags & kOwnVehicleDestroyed) {
        if (s.serial == s_lastDestroyedSerial) return;
        s_lastDestroyedSerial = s.serial;
        s_destroyedWordObj = s_own;                      // v0.21.45 (automation item 5, A5): checked 10 s on
        s_destroyedWordMs = EngineBridge::NowMs();
        s_destroyedWordCount = s_count;
        Replace("was destroyed on the host (copy " + std::to_string(s.serial) + ")", EngineBridge::NowMs());
        return;
    }
    int32_t ownMax = 0;
    const int32_t ours = VehicleHealth(s_own, &ownMax);   // v0.21.100: the damage module's (what the HUD's bar shows)
    // v0.21.105: if the host's copy and ours ever have different maxima, the host's health is applied as a share of its max.
    // v0.21.106 (me2-qa 002767): a Hammerhead starts ABOVE its max: Default__SFXVehicleHover_Content.DmgMod0 has MaxHealth 700 and
    // CurrentHealth 1200 (ME2 dump BioP_N7HamTut #323), on both screens; self-repair only fills up to 700 (SFXVehicleHover.Tick,
    // SFXGame.txt ~#213457). So the maxima were equal, and the cap at our max (700) hid every hit from 1200 down to 700: blast
    // damage (002740), `hammer hurt` (002767). No cap at the max now, only a sanity bound for a bad packet.
    int32_t hp = s.health;
    if (s.healthMax > 0 && ownMax > 0 && s.healthMax != ownMax)
        hp = static_cast<int32_t>((static_cast<int64_t>(s.health) * ownMax + s.healthMax / 2) / s.healthMax);
    const int32_t bound = 4 * std::max(ownMax, s.healthMax);
    if (bound > 0 && hp > bound) hp = bound;
    if (hp < 1) hp = 1;
    if (ours != hp && s_stateLogs++ < 40) Log("HammerLE2: our Hammerhead " + Nm(s_own) + " health " + std::to_string(ours) + " -> " + std::to_string(hp) + " (the host's copy)");
    SetVehicleHealth(s_own, hp);
    s_heldObj = s_own;   // v0.21.107: held there every tick (HoldHealthTick)
    s_heldHp = hp;
    (void)eb;
}
bool s_stateRegistered = false;
void RegisterState() {
    if (s_stateRegistered) return;
    s_stateRegistered = true;
    NetManager::Get().RegisterHandler(PacketType::OwnVehicleState, [](uint8_t, const uint8_t* d, size_t) {
        if (!NetManager::Get().IsClient()) return;
        OwnVehicleStatePacket s; memcpy(&s, d, sizeof(s));
        ClientState(s);
    });
}

// v0.19.179 (QA 001283/001287: 48 ms after "left and removed (the host's section ended)" the client's driver died on its own
// screen, mode 7, and got up 4 s later): End left ours and destroyed it in the same tick, as v0.19.163 had fixed for Replace
// (QA 001224) but not here. Now as Replace: leave, the driver beside the host's Hammerhead, ours removed once we're out
// (RetireTick, kRetireMs at the earliest); the driver stays protected until then.
// v0.21.0 (QA 001314: between two of ours, our copy of the host's Hammerhead read ~12,000 units off: PortSquad mirrors it only while
// we drive our own, and a driverless rigid body drifts off by its own physics, as the copies did before v0.19.182): for the whole
// section it has no physics of its own and holds the host's latest sample (the host sends its vehicle's transform as its own)
UObject* s_hostCopy = nullptr;
uint8_t s_hostCopyPhys = 0;
// v0.21.74 (protocol 518; me2-qa 002116, 002125, 002323: 'DIVERGE hammer1 location' 275-384 apart after the host's hammer leave): the
// host sends its PlayerController's pawn, so once out of its Hammerhead sample 0 is its Shepard beside it. v0.21.49/53 guessed that from
// a jump between samples, but RemoteSample interpolates: the jump came as a slide of small steps and our copy followed it. Now the host
// says which samples are its vehicle (MovementFlags::HostVehicle), and only those move our copy.
double s_hostCopyOffMs = 0;   // since when the copy stands away from where it was put
int s_hostCopyOffLogs = 0;
bool s_hostCopyWaits = false;
// me2-qa 002125: the copy followed the host's every small move 280 units to its side. Probably (not proven): an actor that
// overlaps the world where it is put is moved by the engine to a free spot close by; the host's own vehicle does stand there.
// Once the copy lands off its spot it is put there with its world collision off for that call only (the log says whether it helped).
bool s_hostCopyFree = false;
bool PutHostCopy(APawn* hc, const FVector& at, const TransformSample& s) {
    uint32_t& flags = Field<uint32_t>(hc, Actor_Flags27C);
    constexpr uint32_t kWorld = Actor_bCollideWorld | Actor_bCollideWhenPlacing;
    const uint32_t world = flags & kWorld;
    if (s_hostCopyFree) flags &= ~kWorld;
    EngineBridge::Get().ApplyPuppetTransform(hc, at, FRotator(s.pitch, s.yaw, s.roll), FVector(s.vel[0], s.vel[1], s.vel[2]));
    flags |= world;
    return (EngineBridge::Get().Location(hc) - at).Size() < 100.0f;
}
void HoldHostCopy() {
    EngineBridge& eb = EngineBridge::Get();
    APawn* hc = LevelVehicle();
    if (!hc || hc == eb.PlayerPawn() || !LiveVehicle(hc)) return;
    if (hc != s_hostCopy) {
        s_hostCopy = hc;
        s_hostCopyPhys = Field<uint8_t>(hc, Actor_Physics);
        Log("HammerLE2: our copy of the host's Hammerhead " + Nm(hc) + " follows the host's samples (physics " + std::to_string(s_hostCopyPhys) + " -> 0)");
        s_hostCopyOffMs = 0;
        s_hostCopyWaits = false;
        s_hostCopyFree = false;
    }
    if (Field<uint8_t>(hc, Actor_Physics) != Physics_None) { Parms::SetPhysics none{ Physics_None, {} }; eb.Call(hc, "SetPhysics", "Actor", &none); }
    TransformSample s;
    const double now = EngineBridge::NowMs();
    if (!PortSquad::Get().RemoteSample(0, now, s)) return;
    if (!(s.flags & MovementFlags::HostVehicle)) {
        if (!s_hostCopyWaits) { s_hostCopyWaits = true; Log("HammerLE2: the host is out of its Hammerhead: our copy of it stays where it is"); }
        return;
    }
    s_hostCopyWaits = false;
    const FVector at(s.pos[0], s.pos[1], s.pos[2]);
    if (!PutHostCopy(hc, at, s) && !s_hostCopyFree) {
        const float was = (eb.Location(hc) - at).Size();
        s_hostCopyFree = true;
        const bool there = PutHostCopy(hc, at, s);
        Log("HammerLE2: our copy of the host's Hammerhead landed " + std::to_string(static_cast<int>(was)) + " units from its spot; put again without its world collision: " +
            (there ? std::string("there now") : "still " + std::to_string(static_cast<int>((eb.Location(hc) - at).Size())) + " units off"));
    }
    // 002125: the copy stood 280 units off for 205 s of the drive with nothing in the log to say why
    const FVector is = eb.Location(hc);
    const float off = (is - at).Size();
    if (off < 100.0f) { s_hostCopyOffMs = 0; return; }
    if (s_hostCopyOffMs <= 0) { s_hostCopyOffMs = now; return; }
    if (now - s_hostCopyOffMs < 2000.0 || s_hostCopyOffLogs >= 8) return;
    ++s_hostCopyOffLogs;
    s_hostCopyOffMs = now + 8000.0;   // again 10 s later at the earliest
    std::string close;
    int n = 0;
    for (APawn* q : eb.CollectPawns()) {
        if (q == hc || n >= 5) continue;
        const float d = (eb.Location(q) - at).Size();
        if (d < 500.0f) { ++n; close += (close.empty() ? "" : ", ") + Nm(q) + " " + std::to_string(static_cast<int>(d)); }
    }
    char line[320];
    std::snprintf(line, sizeof line, "HammerLE2: our copy of the host's Hammerhead stands %.0f units from where it is put for 2 s: at (%.0f %.0f %.0f), put at (%.0f %.0f %.0f); within 500 of that spot: ",
                  off, is.X, is.Y, is.Z, at.X, at.Y, at.Z);
    Log(line + (close.empty() ? std::string("no pawn") : close));
}
bool FollowsHost(UObject* v) { return v && v == s_hostCopy && !s_hostCopyWaits; }
void ReleaseHostCopy() {
    // v0.21.207 (me2-qa 003835): in the car chase the copy flew on by itself when the host failed near the edge of the world, and past the
    // engine's limit (262144) Pawn.OutsideWorldBounds destroys a car nobody drives. Our game never makes another: our own fail is off
    // (ChaseLE2), so the client stood on foot to the end. There it stays put until the host drives again.
    if (s_hostCopy && ChaseMap() && NetManager::Get().IsClient() && LiveVehicle(s_hostCopy) && EngineBridge::Get().PlayerPawn() != s_hostCopy) {
        Log("HammerLE2: our copy of the host's car " + Nm(s_hostCopy) + " stays where it is (the car chase)");
        s_hostCopy = nullptr;
        return;
    }
    if (s_hostCopy && LiveVehicle(s_hostCopy) && EngineBridge::Get().PlayerPawn() != s_hostCopy) {
        Parms::SetPhysics back{ s_hostCopyPhys, {} };
        EngineBridge::Get().Call(s_hostCopy, "SetPhysics", "Actor", &back);
        Log("HammerLE2: our copy of the host's Hammerhead " + Nm(s_hostCopy) + " has its own physics again (" + std::to_string(s_hostCopyPhys) + ")");
    }
    s_hostCopy = nullptr;
}

void End(const char* why) {
    ReleaseHostCopy();   // v0.21.0
    EngineBridge& eb = EngineBridge::Get();
    const double now = EngineBridge::NowMs();
    s_respawnAtMs = 0;
    if (LiveVehicle(s_own)) {
        APawn* own = static_cast<APawn*>(s_own);
        if (eb.PlayerPawn() == own) {
            Leave(own);
            if (APawn* src = LevelVehicle()) if (eb.PlayerPawn() && eb.PlayerPawn() != own) PlaceBeside(eb.PlayerPawn(), src, 450.0f);
        }
        if (s_retire && LiveVehicle(s_retire) && eb.PlayerPawn() != s_retire) Destroy(s_retire);   // an older one we're not in
        s_retire = s_own;
        s_retireAtMs = now + kRetireMs;
        Log(std::string("HammerLE2: our Hammerhead ") + Nm(s_own) + " left; removed in a moment (" + why + ")");
    } else if (s_active) {
        Log(std::string("HammerLE2: the host's Hammerhead section is over for us (") + why + ")");
    }
    s_own = nullptr;
    s_active = false;
    s_deadSinceMs = 0;
    s_spawnTries = 0;
    s_count = 0;
    s_heldObj = nullptr;   // v0.21.107
    s_gaveUp = false;
    if (!s_retire) ReleaseDriver();
}

void Step(double now) {
    EngineBridge& eb = EngineBridge::Get();
    APawn* src = LevelVehicle();
    APawn* ours = eb.PlayerPawn();
    RetireTick(now);
    if (!src) return;   // the level hasn't made the host's copy here yet (its factory runs from the host's start)
    // ours destroyed by the game (or gone): replaced
    if (s_own && !LiveVehicle(s_own)) {
        Log("HammerLE2: our Hammerhead " + Nm(s_own) + " is gone; a new one in " + std::to_string(static_cast<int>(kRespawnMs / 1000)) + " s");
        GameState::Get().SetStatus("Your Hammerhead was destroyed. A new one comes in a few seconds.");
        s_own = nullptr;
        s_respawnAtMs = now + kRespawnMs;
    } else if (s_own && eb.IsDownOrDead(static_cast<APawn*>(s_own))) {
        Replace("is destroyed", now);
    }
    if (s_respawnAtMs) {
        if (now < s_respawnAtMs) return;
        s_respawnAtMs = 0;
        s_nextStepMs = 0;
    }
    if (LiveVehicle(s_own) && ours == s_own) {   // ours is driving: only the fall guard
        const FVector l = eb.Location(static_cast<APawn*>(s_own));
        UObject* wi = eb.WorldInfo();
        const float killZ = wi && eb.IsLiveObject(wi) ? Field<float>(wi, ZoneInfo_KillZ) : -1e9f;
        const bool nearKillZ = killZ > -1e8f && l.Z < killZ + kFallMargin;
        if (nearKillZ) {
            char buf[160];
            std::snprintf(buf, sizeof(buf), " fell (z %.0f, KillZ %.0f, the host's copy at z %.0f)", l.Z, killZ, eb.Location(src).Z);
            s_painSinceMs = 0; s_painVolume = nullptr;
            Replace(std::string(buf + 1), now);
            return;
        }
        // v0.21.2 (A5): the volume ours is in (the engine's MoveActor keeps a moving actor's PhysicsVolume; the hidden driver's
        // stays where it got in, so it isn't read)
        UObject* vol = Field<UObject*>(s_own, Actor_PhysicsVolume);
        float dps = 0;
        if (vol && eb.IsLiveObject(vol) && eb.IsA(vol, "PhysicsVolume") && (Field<uint32_t>(vol, PhysicsVolume_Flags318) & PhysicsVolume_bPainCausing))
            dps = Field<float>(vol, PhysicsVolume_DamagePerSec);
        if (!vol || dps <= 0) {
            if (s_painSinceMs) Log("HammerLE2: our Hammerhead " + Nm(s_own) + " is out of " + Nm(s_painVolume) + " again");
            s_painSinceMs = 0; s_painVolume = nullptr;
            return;
        }
        if (vol != s_painVolume) {
            s_painVolume = vol;
            s_painSinceMs = now;
            char d[48];
            std::snprintf(d, sizeof(d), "%.0f", dps);
            Log("HammerLE2: our Hammerhead " + Nm(s_own) + " is in " + Nm(vol) + " (it hurts " + d + " a second; ours can't be hurt here)");
        }
        if (dps >= kInstantPain || now - s_painSinceMs >= kPainMs) {
            char buf[160];
            std::snprintf(buf, sizeof(buf), "is in lava or a pit (%s, %.0f a second, for %.1f s)", Nm(vol).c_str(), dps, (now - s_painSinceMs) / 1000.0);
            s_painSinceMs = 0; s_painVolume = nullptr;
            Replace(buf, now);
        }
        return;
    }
    if (now < s_nextStepMs || s_gaveUp) return;
    if (ours && ours != src && !LiveVehicle(s_own) && !ChaseLE2::TaxiMayStart(src, now)) return;   // v0.21.203
    s_nextStepMs = now + kRetryMs;
    // the level's Kismet put our PC in the host's copy (QA 001211): leave it first; our pawn is then the host's Shepard copy
    if (ours == src) {
        const bool left = Leave(src);
        Log("HammerLE2: leaving our copy of the host's Hammerhead " + Nm(src) + ": " + (left ? "done" : "refused") + "; our pawn now " + Nm(eb.PlayerPawn()));
        s_nextStepMs = now + 500.0;
        return;
    }
    if (!ours || eb.IsA(ours, "Vehicle")) return;   // in some other vehicle, or no pawn: wait
    if (!LiveVehicle(s_own)) {
        UObject* v = Spawn(src, s_count > 0 ? ours : nullptr);   // v0.19.184: a replacement beside our pawn
        if (!LiveVehicle(v)) {
            if (++s_spawnTries >= kMaxSpawnTries) {
                s_gaveUp = true;
                Log("HammerLE2: no Hammerhead of ours after " + std::to_string(s_spawnTries) + " tries; watching the host for this section");
                GameState::Get().SetStatus("The host drives the Hammerhead; yours couldn't be made. Watching the host.");
            }
            return;
        }
        s_spawnTries = 0;
        s_own = v;
        ++s_count;
        s_heldObj = nullptr;   // v0.21.107: a new one of ours keeps its own health until the host's word
        Field<uint32_t>(v, Actor_Flags27C) &= ~Actor_bCanBeDamaged;   // v0.19.162: our world doesn't destroy it
        const FVector nl = eb.Location(static_cast<APawn*>(v));
        char buf[96];
        std::snprintf(buf, sizeof(buf), " at (%.0f %.0f %.0f)", nl.X, nl.Y, nl.Z);
        Log("HammerLE2: our Hammerhead " + Nm(v) + buf + " beside " + Nm(src) + (s_count > 1 ? " (a new one)" : ""));
    }
    // v0.19.173 (QA 001259: after an on-foot death and get-up the driver never got in: Vehicle.CanEnterVehicle, Engine.txt #26129, needs
    // P.DrivenVehicle == None, and it still named the Hammerhead it left before dying): a DrivenVehicle we aren't in is cleared
    if (UObject* dv = Field<UObject*>(ours, Pawn_DrivenVehicle); dv && eb.PlayerPawn() != dv) {
        Field<UObject*>(ours, Pawn_DrivenVehicle) = nullptr;
        Log("HammerLE2: " + Nm(ours) + " still named " + Nm(dv) + " as its vehicle: cleared");
    }
    // v0.19.174 (001264: still refused): Engine's Pawn.Health of a pawn ME2 counts alive. Pawn.StartDriving / Vehicle.DriverEnter
    // (Engine.txt #18125, #26138) refuse Health <= 0, which Pawn.Died leaves and BioPawn.Resurrect doesn't restore
    if (Field<int32_t>(ours, Pawn_Health) <= 0 && !eb.IsDownOrDead(ours)) {
        const int32_t old = Field<int32_t>(ours, Pawn_Health), hm = Field<int32_t>(ours, Pawn_HealthMax);
        Field<int32_t>(ours, Pawn_Health) = hm > 0 ? hm : 1;
        Log("HammerLE2: " + Nm(ours) + " is alive but its Pawn.Health was " + std::to_string(old) + ": now " + std::to_string(Field<int32_t>(ours, Pawn_Health)));
    }
    // Vehicle.CanEnterVehicle's inputs (Engine.txt #26129), read before the try (DriverEnter changes them)
    std::string why;
    {
        UObject* drv = Field<UObject*>(s_own, Vehicle_Driver);
        UObject* dv = Field<UObject*>(ours, Pawn_DrivenVehicle);
        AController* c = eb.ControllerOf(ours);
        const bool isPlayer = c && eb.IsLiveObject(c) && (Field<uint32_t>(c, Controller_Flags2B0) & Controller_bIsPlayer);
        why = " (Driver " + (drv ? Nm(drv) : std::string("none")) + ", P.DrivenVehicle " + (dv ? Nm(dv) : std::string("none")) +
              ", P.Controller " + (c ? Nm(c) : std::string("none")) + (c == eb.PC() ? " = our PC" : "") + ", bIsPlayer " + (isPlayer ? "1" : "0") +
              ", P.Health " + std::to_string(Field<int32_t>(ours, Pawn_Health)) + ", vehicle health " + std::to_string(VehicleHealth(s_own)) + ")";
    }
    Parms::TryToDrive p{};
    p.P = ours;
    const bool called = eb.Call(static_cast<APawn*>(s_own), "TryToDrive", "Vehicle", &p);
    const bool in = called && p.ReturnValue && eb.PlayerPawn() == s_own;
    Log("HammerLE2: " + Nm(ours) + " into our Hammerhead " + Nm(s_own) + ": " + (in ? "driving" : "not yet") + ", mode " + std::to_string(eb.CurrentGameMode()) +
        (in ? "" : std::string(called ? (p.ReturnValue ? ", TryToDrive true" : ", TryToDrive false") : ", TryToDrive not called") + why));
    if (in) {
        ProtectDriver(ours);
        GameState::Get().SetStatus("You drive your own Hammerhead (the host drives theirs). If yours is destroyed, you get a new one.");
    }
}
} // namespace

// v0.19.180: probe `hammer hurt <player> <n>` / `hammer kill <player>` (host): our copy of that player's Hammerhead loses n health
// (the health is sent) / is destroyed (the destruction is sent); player = 2 or 3
void HostProbe(const std::string& args) {
    char verb[16] = {0};
    int player = 0, n = 0;
    std::sscanf(args.c_str(), "%15s %d %d", verb, &player, &n);
    const std::string v = verb;
    if (!NetManager::Get().IsHost() || player < 2 || player > kMaxPlayers) { Log("HammerLE2: probe: hammer hurt <player 2-3> <n> | kill <player> (host)"); return; }
    HostPuppet& h = s_puppets[player - 1];
    if (!LiveVehicle(h.v)) { Log("HammerLE2: probe " + v + ": no copy of Player " + std::to_string(player) + "'s Hammerhead here"); return; }
    // v0.19.181 (QA 001297: Destroy on the copy told no one): a kill is health 0, as the host's world would leave it: its player is
    // told at once and the wreck goes 3 s later
    if (v == "kill") { Log("HammerLE2: probe kill: " + Nm(h.v) + " health " + std::to_string(VehicleHealth(h.v)) + " -> 0"); SetVehicleHealth(h.v, 0); return; }
    const int32_t before = VehicleHealth(h.v);
    const int32_t hp = before - n < 1 ? 1 : before - n;
    SetVehicleHealth(h.v, hp);
    Log("HammerLE2: probe hurt: " + Nm(h.v) + " health " + std::to_string(before) + " -> " + std::to_string(hp));
}

// v0.21.102 (me2-qa 002722: a geth drone 600 units in front of Player 2's Hammerhead kept shooting the host's, 4400 away; the
// coordinator: a probe first, no gameplay change): SFXAI_Core.SelectTarget (ME2 dump SFXGame.txt #12222) picks only from the AI's
// EnemyList, which BioAiController.AddEnemy (#1278) fills, and both refuse a pawn whose native Pawn.IsValidTargetFor(Controller)
// (Engine.txt #17631) is false. `hammer target <player>` (host) asks IsValidTargetFor of that player's Hammerhead copy for every AI
// controller that has the host's Shepard as a valid target (the hostile ones), next to the host's own Hammerhead and Shepard as
// the controls; `... add` also calls AddEnemy(copy, None, bForceNotice, bSkipBroadcast) on each of them and logs what it returns.
struct AimHold { AController* c; APawn* p; UObject* oldPreferred; UObject* oldForced; };
std::vector<AimHold> s_aim;
int s_aimPlayer = 0;
bool s_aimForce = false;
double s_aimUntilMs = 0, s_aimNextLogMs = 0;
// The 'prefer'/'force' hold: set again every tick (the game may clear them), each AI's target logged every 2 s, put back at the end
void AimTick(double now) {
    if (s_aim.empty()) return;
    EngineBridge& eb = EngineBridge::Get();
    UObject* copy = (s_aimPlayer >= 2 && s_aimPlayer <= kMaxPlayers) ? s_puppets[s_aimPlayer - 1].v : nullptr;
    const bool end = now >= s_aimUntilMs || !LiveVehicle(copy);
    const bool logNow = end || now >= s_aimNextLogMs;
    if (logNow) s_aimNextLogMs = now + 2000.0;
    int onCopy = 0, alive = 0;
    for (AimHold& h : s_aim) {
        if (!h.c || !eb.IsLiveObject(h.c) || !h.p || !eb.IsLiveObject(h.p) || eb.IsDead(h.p)) continue;
        ++alive;
        if (end) {
            Field<UObject*>(h.c, BioAi_ForcedTarget) = h.oldForced;
            Parms::SetPreferredTarget s{ h.oldPreferred };
            if (!eb.Call(h.c, "SetPreferredTarget", "BioAiController", &s)) Field<UObject*>(h.c, BioAi_PreferredTarget) = h.oldPreferred;
            continue;
        }
        if (s_aimForce) Field<UObject*>(h.c, BioAi_ForcedTarget) = copy;
        else if (Field<UObject*>(h.c, BioAi_PreferredTarget) != copy) {
            Parms::SetPreferredTarget s{ copy };
            if (!eb.Call(h.c, "SetPreferredTarget", "BioAiController", &s)) Field<UObject*>(h.c, BioAi_PreferredTarget) = copy;
        }
        UObject* fire = Field<UObject*>(h.c, BioAi_FireTarget);
        UObject* enemy = Field<UObject*>(h.c, Controller_Enemy);
        if (fire == copy) ++onCopy;
        if (logNow) Log("HammerLE2: target " + std::string(s_aimForce ? "force" : "prefer") + ": " + Nm(h.p) + " fire target " + (fire ? Nm(fire) : std::string("None")) +
                        ", enemy " + (enemy ? Nm(enemy) : std::string("None")) + (fire == copy ? " (the copy)" : ""));
    }
    if (logNow) Log("HammerLE2: target " + std::string(s_aimForce ? "force" : "prefer") + ": " + std::to_string(onCopy) + " of " + std::to_string(alive) +
                    " AI(s) firing at Player " + std::to_string(s_aimPlayer) + "'s copy (health " + (LiveVehicle(copy) ? std::to_string(VehicleHealth(copy)) : std::string("gone")) + ")" +
                    (end ? "; the hold ends, their targets put back" : ""));
    if (end) s_aim.clear();
}

// v0.21.108 (A4, the user 13 Dec ~09:15, DECISIONS 9b3c048b; docs/LE2/PROPOSAL_A4_hammerhead_targeting_2026-12-13.md): split fire.
// On the host, enemies take turns at the players' own Hammerheads (the host's copies of them): PreferredTarget did nothing in 30 s
// (002770), ForcedTarget turned the drone at once (SFXAI_Core.SelectTarget, ME2 dump SFXGame.txt #12222, takes a valid ForcedTarget
// outright). With n co-op Hammerheads here, about n/(n+1) of the hostile AIs are on one at a time (2 players: half). A turn lasts
// 8-10 s; then the AI picks as the game does for as long again before its next turn. A turn starts and lasts only while the copy is a
// valid target for that AI, in its line of sight (Controller.LineOfSightTo) and within kSplitRange; the AI's old ForcedTarget
// is put back at every release. Each turn and release is logged with its reason. `hammer split on|off|show` (host) for tests.
constexpr float kSplitRange = 4500.0f;     // the drone shot the host's Hammerhead 4400 away (002722)
constexpr double kSplitScanMs = 1000.0;
constexpr double kSplitRestMs = 9000.0;
struct SplitTurn { AController* c; APawn* p; uint8_t slot; UObject* copy; UObject* oldForced; double untilMs; };
struct SplitRest { AController* c; double untilMs; };
std::vector<SplitTurn> s_turns;
std::vector<SplitRest> s_rests;
bool s_splitOn = true;
double s_splitScanAtMs = 0;
unsigned s_splitSerial = 0;
int s_splitLogs = 0, s_splitTurnsMap = 0, s_splitReleasesMap = 0;
void SplitLog(const std::string& s) { if (s_splitLogs++ < 600) Log(s); }
int ValidFor(UObject* target, AController* c) {
    EngineBridge& eb = EngineBridge::Get();
    if (!target || !eb.IsLiveObject(target)) return -1;
    Parms::IsValidTargetFor v{ c, 0, 0 };
    return eb.Call(target, "IsValidTargetFor", "Pawn", &v) ? (v.ReturnValue ? 1 : 0) : -2;
}
bool InSight(AController* c, UObject* target) {
    Parms::LineOfSightTo l{};
    l.Other = target;
    return EngineBridge::Get().Call(c, "LineOfSightTo", "Controller", &l) && l.ReturnValue;
}
float Dist(EngineBridge& eb, UObject* a, UObject* b) {
    const FVector x = eb.Location(static_cast<AActor*>(a)), y = eb.Location(static_cast<AActor*>(b));
    return std::sqrt((x.X - y.X) * (x.X - y.X) + (x.Y - y.Y) * (x.Y - y.Y) + (x.Z - y.Z) * (x.Z - y.Z));
}
// The hostile AIs here: a BioAiController with the host's Shepard or the host's Hammerhead as a valid target (as `hammer target`)
std::vector<std::pair<APawn*, AController*>> HostileAIs() {
    EngineBridge& eb = EngineBridge::Get();
    std::vector<std::pair<APawn*, AController*>> out;
    APawn* hostVehicle = LevelVehicle();
    APawn* shep = nullptr;
    for (APawn* p : PortGame::SquadMembers()) if (eb.IsA(p, "SFXPawn_Player")) { shep = p; break; }
    for (APawn* p : eb.CollectPawns()) {
        AController* c = eb.ControllerOf(p);
        if (!c || !eb.IsLiveObject(c) || !eb.IsA(c, "BioAiController") || eb.IsDead(p) || p == hostVehicle) continue;
        // v0.21.139 (me2-qa 003242: 'split fire: SFXPawn_Miranda_0 turns to Player 2's Hammerhead'): in Overlord's drive the squad is
        // empty, so the squad check skipped no one and our parked henchmen counted as hostile. A henchman is never one.
        bool skip = eb.IsA(p, "SFXPawn_Henchman");
        for (APawn* m : PortGame::SquadMembers()) skip = skip || m == p;
        for (const HostPuppet& h : s_puppets) skip = skip || h.v == p;
        if (skip) continue;
        if (ValidFor(shep, c) == 1 || ValidFor(hostVehicle, c) == 1) out.emplace_back(p, c);
        if (out.size() >= 24) break;
    }
    return out;
}
bool Wrecked(UObject* v) { return VehicleHealth(v) <= 0 || EngineBridge::Get().IsDownOrDead(static_cast<APawn*>(v)); }   // v0.21.109
void SplitRelease(SplitTurn& t, const char* why) {
    EngineBridge& eb = EngineBridge::Get();
    if (t.c && eb.IsLiveObject(t.c)) {
        UObject* back = t.oldForced && eb.IsLiveObject(t.oldForced) ? t.oldForced : nullptr;
        Field<UObject*>(t.c, BioAi_ForcedTarget) = back;
        s_rests.push_back({ t.c, EngineBridge::NowMs() + kSplitRestMs });
    }
    ++s_splitReleasesMap;
    SplitLog("HammerLE2: split fire: " + Nm(t.p) + " released from Player " + std::to_string(t.slot + 1) + "'s Hammerhead " + Nm(t.copy) + " (" + why +
             "); its ForcedTarget back to " + (t.oldForced && eb.IsLiveObject(t.oldForced) ? Nm(t.oldForced) : std::string("None")));
}
void SplitReleaseAll(const char* why) {
    for (SplitTurn& t : s_turns) SplitRelease(t, why);
    s_turns.clear();
}
void SplitFireTick(double now) {
    EngineBridge& eb = EngineBridge::Get();
    NetManager& net = NetManager::Get();
    const bool host = net.IsActive() && net.IsHost();
    int copies = 0;
    for (const HostPuppet& h : s_puppets) if (LiveVehicle(h.v)) ++copies;
    if (!host || !s_splitOn || copies == 0 || !s_aim.empty()) {   // the probe's hold has the AIs to itself
        if (!s_turns.empty()) SplitReleaseAll(!s_splitOn ? "split fire off" : !s_aim.empty() ? "the target probe holds them" : "no co-op Hammerhead here");
        s_rests.clear();
        return;
    }
    // every tick: the held ones keep their ForcedTarget (the game may clear it)
    for (size_t i = 0; i < s_turns.size();) {
        SplitTurn& t = s_turns[i];
        const char* why = nullptr;
        if (!t.c || !eb.IsLiveObject(t.c) || !t.p || !eb.IsLiveObject(t.p) || eb.IsDead(t.p)) why = "the AI died";
        // v0.21.109 (me2-qa 002775: a wreck stays live 3 s before it is removed, and stayed forced, taking a hit at -25): health <= 0
        // or dead counts as destroyed
        else if (!LiveVehicle(t.copy) || s_puppets[t.slot].v != t.copy || Wrecked(t.copy)) why = "the Hammerhead was destroyed";
        else if (now >= t.untilMs) why = "the turn's time is up";
        if (why) { SplitRelease(t, why); s_turns.erase(s_turns.begin() + i); continue; }
        Field<UObject*>(t.c, BioAi_ForcedTarget) = t.copy;
        ++i;
    }
    // v0.21.110: the end of each respawn grace, logged once
    for (int s = 1; s < kMaxPlayers; ++s) {
        HostPuppet& h = s_puppets[s];
        if (h.graceUntilMs <= 0 || now < h.graceUntilMs) continue;
        h.graceUntilMs = 0;
        if (LiveVehicle(h.v)) SplitLog("HammerLE2: split fire: Player " + std::to_string(s + 1) + "'s Hammerhead " + Nm(h.v) + ": grace over");
    }
    if (now < s_splitScanAtMs) return;
    s_splitScanAtMs = now + kSplitScanMs;
    s_rests.erase(std::remove_if(s_rests.begin(), s_rests.end(), [&](const SplitRest& r) { return now >= r.untilMs || !eb.IsLiveObject(r.c); }), s_rests.end());
    // once a second: sight and range for the held ones
    for (size_t i = 0; i < s_turns.size();) {
        SplitTurn& t = s_turns[i];
        const char* why = nullptr;
        if (Dist(eb, t.p, t.copy) > kSplitRange) why = "out of range";
        else if (!InSight(t.c, t.copy)) why = "out of sight";
        else if (ValidFor(t.copy, t.c) != 1) why = "no longer a valid target";
        if (why) { SplitRelease(t, why); s_turns.erase(s_turns.begin() + i); continue; }
        ++i;
    }
    const auto ais = HostileAIs();
    const int want = static_cast<int>((static_cast<int>(ais.size()) * copies * 2 + (copies + 1)) / (2 * (copies + 1)));   // rounded
    for (const auto& [p, c] : ais) {
        if (static_cast<int>(s_turns.size()) >= want) break;
        bool busy = false;
        for (const SplitTurn& t : s_turns) busy = busy || t.c == c;
        for (const SplitRest& r : s_rests) busy = busy || r.c == c;
        if (busy) continue;
        // the copy in range and sight with the fewest AIs on it, then the nearest
        int best = -1, bestOn = INT_MAX;
        float bestD = 0;
        for (int s = 1; s < kMaxPlayers; ++s) {
            UObject* v = s_puppets[s].v;
            if (!LiveVehicle(v)) continue;
            const float d = Dist(eb, p, v);
            if (now < s_puppets[s].graceUntilMs || Wrecked(v) || d > kSplitRange || ValidFor(v, c) != 1 || !InSight(c, v)) continue;
            int on = 0;
            for (const SplitTurn& t : s_turns) on += t.copy == v;
            if (on < bestOn || (on == bestOn && d < bestD)) { best = s; bestOn = on; bestD = d; }
        }
        if (best < 0) continue;
        UObject* v = s_puppets[best].v;
        const double len = 8000.0 + static_cast<double>((s_splitSerial++ * 617u) % 2001u);
        SplitTurn t{ c, p, static_cast<uint8_t>(best), v, Field<UObject*>(c, BioAi_ForcedTarget), now + len };
        Parms::AddEnemy a{};
        a.NewEnemy = v;
        a.bForceNotice = 1;
        a.bSkipBroadcast = 1;
        eb.Call(c, "AddEnemy", "BioAiController", &a);
        Field<UObject*>(c, BioAi_ForcedTarget) = v;
        s_turns.push_back(t);
        ++s_splitTurnsMap;
        char buf[64];
        std::snprintf(buf, sizeof buf, "%.0f", bestD);
        SplitLog("HammerLE2: split fire: " + Nm(p) + " turns to Player " + std::to_string(best + 1) + "'s Hammerhead " + Nm(v) + " for " +
                 std::to_string(static_cast<int>(len / 1000.0 + 0.5)) + " s (" + buf + " away, in sight; " + std::to_string(s_turns.size()) + " of " +
                 std::to_string(ais.size()) + " hostile AI(s) on co-op Hammerheads, " + std::to_string(want) + " wanted)");
    }
}
void SplitProbe(const std::string& args) {
    EngineBridge& eb = EngineBridge::Get();
    char verb[16] = {0}, mode[16] = {0};
    std::sscanf(args.c_str(), "%15s %15s", verb, mode);
    const std::string m = mode;
    if (m == "on" || m == "off") { s_splitOn = m == "on"; Log(std::string("HammerLE2: split fire ") + (s_splitOn ? "on" : "off")); return; }
    if (!NetManager::Get().IsHost()) { Log("HammerLE2: split: hammer split on|off|show (host)"); return; }
    const auto ais = HostileAIs();
    Log("HammerLE2: split fire " + std::string(s_splitOn ? "on" : "off") + ": " + std::to_string(ais.size()) + " hostile AI(s), " + std::to_string(s_turns.size()) +
        " on co-op Hammerheads now; this map " + std::to_string(s_splitTurnsMap) + " turn(s), " + std::to_string(s_splitReleasesMap) + " release(s)");
    for (const auto& [p, c] : ais) {
        std::string line = "HammerLE2: split: " + Nm(p) + ":";
        for (int s = 1; s < kMaxPlayers; ++s) {
            UObject* v = s_puppets[s].v;
            if (!LiveVehicle(v)) continue;
            char buf[64];
            std::snprintf(buf, sizeof buf, "%.0f", Dist(eb, p, v));
            line += " Player " + std::to_string(s + 1) + "'s " + Nm(v) + " " + buf + " away (range " + (Dist(eb, p, v) <= kSplitRange ? "yes" : "no") +
                    "), sight " + (InSight(c, v) ? "yes" : "no") + ", valid " + (ValidFor(v, c) == 1 ? "yes" : "no") + ";";
        }
        bool on = false;
        for (const SplitTurn& t : s_turns) on = on || t.c == c;
        UObject* fire = Field<UObject*>(c, BioAi_FireTarget);
        Log(line + " fire target " + (fire ? Nm(fire) : std::string("None")) + (on ? " (on its turn)" : ""));
    }
}

void TargetProbe(const std::string& args) {
    EngineBridge& eb = EngineBridge::Get();
    char verb[16] = {0}, mode[16] = {0};
    int player = 0;
    std::sscanf(args.c_str(), "%15s %d %15s", verb, &player, mode);
    const bool add = std::string(mode) == "add";
    // v0.21.105 (A4, me2-qa 002747: the copy is valid and AddEnemy takes it, but SelectTarget never picks it): 'prefer' / 'force'
    // give each hostile AI the copy as PreferredTarget (rated x1.9) or ForcedTarget (taken outright) for 30 s, put back after
    const bool prefer = std::string(mode) == "prefer", force = std::string(mode) == "force";
    if (prefer || force) { s_aim.clear(); s_aimPlayer = player; s_aimForce = force; s_aimUntilMs = EngineBridge::NowMs() + 30000.0; s_aimNextLogMs = 0; }
    if (!NetManager::Get().IsHost() || player < 2 || player > kMaxPlayers) { Log("HammerLE2: target: hammer target <player 2-3> [add|prefer|force] (host)"); return; }
    UObject* copy = s_puppets[player - 1].v;
    if (!LiveVehicle(copy)) { Log("HammerLE2: target: no copy of Player " + std::to_string(player) + "'s Hammerhead here"); return; }
    APawn* hostVehicle = LevelVehicle();
    APawn* shep = nullptr;
    for (APawn* p : PortGame::SquadMembers()) if (eb.IsA(p, "SFXPawn_Player")) { shep = p; break; }
    auto valid = [&](UObject* target, AController* c) -> int {
        if (!target || !eb.IsLiveObject(target)) return -1;
        Parms::IsValidTargetFor v{ c, 0, 0 };
        return eb.Call(target, "IsValidTargetFor", "Pawn", &v) ? (v.ReturnValue ? 1 : 0) : -2;
    };
    auto word = [](int r) { return r == 1 ? std::string("yes") : r == 0 ? std::string("no") : r == -1 ? std::string("none") : std::string("call failed"); };
    const UObject* driver = Field<UObject*>(copy, Vehicle_Driver);
    Log("HammerLE2: target: Player " + std::to_string(player) + "'s copy " + Nm(copy) + " (driver " + (driver ? Nm(const_cast<UObject*>(driver)) : std::string("none")) +
        ", controller " + (eb.ControllerOf(static_cast<APawn*>(copy)) ? Nm(eb.ControllerOf(static_cast<APawn*>(copy))) : std::string("none")) +
        ", can be damaged " + ((Field<uint32_t>(copy, Actor_Flags27C) & Actor_bCanBeDamaged) ? "yes" : "no") + ", health " + std::to_string(VehicleHealth(copy)) +
        "); the host's Hammerhead " + (hostVehicle ? Nm(hostVehicle) : std::string("none")) + ", Shepard " + (shep ? Nm(shep) : std::string("none")) + (add ? "; adding it" : ""));
    int n = 0, hostile = 0, copyValid = 0, added = 0;
    for (APawn* p : eb.CollectPawns()) {
        AController* c = eb.ControllerOf(p);
        if (!c || !eb.IsLiveObject(c) || !eb.IsA(c, "BioAiController") || eb.IsDead(p)) continue;
        bool squad = false;
        for (APawn* m : PortGame::SquadMembers()) squad = squad || m == p;
        if (squad || p == copy || p == hostVehicle) continue;
        ++n;
        const int vs = valid(shep, c), vh = valid(hostVehicle, c), vc = valid(copy, c);
        // v0.21.103 (me2-qa 002740: the drone didn't count): a driving Shepard isn't a valid target, the host's Hammerhead is
        const bool enemy = vs == 1 || vh == 1;
        std::string line = "HammerLE2: target: " + Nm(p) + " (" + Nm(c) + "): Shepard valid " + word(vs) + ", the host's Hammerhead " + word(vh) + ", the copy " + word(vc);
        if (!enemy) { if (n <= 16) Log(line + "; not an enemy of the host's (skipped)"); continue; }
        ++hostile;
        if (vc == 1) ++copyValid;
        if ((prefer || force) && s_aim.size() < 16) {
            AimHold h{ c, p, Field<UObject*>(c, BioAi_PreferredTarget), Field<UObject*>(c, BioAi_ForcedTarget) };
            s_aim.push_back(h);
            line += force ? "; ForcedTarget set to the copy for 30 s" : "; PreferredTarget set to the copy for 30 s";
        }
        if (add || prefer || force) {
            Parms::AddEnemy a{};
            a.NewEnemy = copy;
            a.bForceNotice = 1;
            a.bSkipBroadcast = 1;
            const bool called = eb.Call(c, "AddEnemy", "BioAiController", &a);
            line += std::string("; AddEnemy ") + (called ? (a.ReturnValue ? "true" : "false") : "call failed");
            if (called && a.ReturnValue) ++added;
        }
        if (hostile <= 16) Log(line);
    }
    Log("HammerLE2: target: " + std::to_string(n) + " AI pawn(s), " + std::to_string(hostile) + " hostile to the host's Shepard or Hammerhead, " + std::to_string(copyValid) +
        " of them see the copy as a valid target" + (add ? ", AddEnemy true for " + std::to_string(added) : std::string()));
}

// v0.21.100 (me2-qa 002704: 'invulnerable on' held only the on-foot pawns, and a geth drone destroyed the host's Hammerhead, a mission
// failure, in the middle of A4): on the host, the level's Hammerhead (the host's own) back to full; the players' own Hammerheads (the
// host's copies of them) are left alone, so A4 still sees their damage. Logged at most every 2 s.
bool RefillHostVehicle(double now) {
    NetManager& net = NetManager::Get();
    if (net.IsActive() && !net.IsHost()) return false;
    APawn* v = LevelVehicle();
    if (!LiveVehicle(v)) return false;
    int32_t mx = 0;
    const int32_t hp = VehicleHealth(v, &mx);
    if (mx <= 0 || hp >= mx) return false;
    SetVehicleHealth(v, mx);
    static double s_logMs = -1e9;
    if (now - s_logMs >= 2000.0) {
        s_logMs = now;
        Log("Probe: invulnerable: the host's Hammerhead " + Nm(v) + " refilled from " + std::to_string(hp) + "/" + std::to_string(mx));
    }
    return true;
}

APawn* OwnDriven() {
    APawn* p = EngineBridge::Get().PlayerPawn();
    return p && p == s_own && LiveVehicle(s_own) ? p : nullptr;
}
bool MoveBeside(APawn* v, APawn* other, float side) {   // as GotoForTest (v0.21.6): the actor, then its rigid body
    EngineBridge& eb = EngineBridge::Get();
    if (!LiveVehicle(v) || !other || !eb.IsLiveObject(other)) return false;
    const FVector l = eb.Location(other);
    const FRotator r = eb.Rotation(other);
    const double yaw = (r.Yaw & 0xFFFF) * (6.283185307179586 / 65536.0);
    const FVector to(l.X + static_cast<float>(std::sin(yaw) * side), l.Y - static_cast<float>(std::cos(yaw) * side), l.Z + 60.0f);
    const uint8_t ph = Field<uint8_t>(v, Actor_Physics);
    Parms::SetPhysics none{ Physics_None, {} };
    eb.Call(v, "SetPhysics", "Actor", &none);
    Parms::SetLocation loc{ { to.X, to.Y, to.Z }, 0 };
    eb.Call(v, "SetLocation", "Actor", &loc);
    Parms::SetPhysics back{ ph, {} };
    eb.Call(v, "SetPhysics", "Actor", &back);
    if (UObject* mesh = Field<UObject*>(v, Pawn_Mesh); mesh && eb.IsLiveObject(mesh)) {
        Parms::SetRBPosition rp{ { to.X, to.Y, to.Z }, {} };
        eb.Call(mesh, "SetRBPosition", "PrimitiveComponent", &rp);
        Parms::SetRBLinearVelocity z{ { 0, 0, 0 }, 0 };
        eb.Call(mesh, "SetRBLinearVelocity", "PrimitiveComponent", &z);
    }
    return (eb.Location(v) - to).Size() < 500.0f;
}
APawn* HostCopy() { return s_active ? LevelVehicle() : nullptr; }

// v0.21.32 (automation item 1, DECISIONS 054549c3; the 26 Nov session's A5: the client kept its Hammerhead while the host's copy was
// gone): each player's Hammerhead as this screen has it, for StateNet (PortStateNet::RegisterExtra): "hammer<n>" (n = slot + 1):
// the host's is the level's own on every screen (Present too); a client's own is s_own on its screen and a puppet elsewhere. Only
// Present for hammer1: other players' copies come and go with their samples, and a missing value isn't compared.
void ReportStateNet() {
    EngineBridge& eb = EngineBridge::Get();
    NetManager& net = NetManager::Get();
    static double s_nextMs = 0;
    const double now = EngineBridge::NowMs();
    if (now < s_nextMs || !net.IsActive()) return;
    s_nextMs = now + 1000.0;
    const uint8_t me = net.IsClient() ? net.MySlot() : 0;
    for (uint8_t slot = 0; slot < kMaxPlayers; ++slot) {
        UObject* v = slot == 0 ? static_cast<UObject*>(LevelVehicle()) : (net.IsClient() && slot == me) ? s_own : s_puppets[slot].v;
        if (!LiveVehicle(v)) continue;
        const std::string name = "hammer" + std::to_string(slot + 1);
        if (slot == 0) StateNet::Report(name, StateNet::Field::Present, 1);
        const FVector l = eb.Location(static_cast<APawn*>(v));
        StateNet::ReportLocation(name, l.X, l.Y, l.Z);
        int32_t mx = 0;
        const int32_t hp = VehicleHealth(v, &mx);   // v0.21.100 (002704): the damage module's
        if (mx > 0) StateNet::Report(name, StateNet::Field::Health, std::max(0, std::min(1000, static_cast<int32_t>(1000LL * hp / mx))), -1);
        StateNet::Report(name, StateNet::Field::Hidden, (Field<uint32_t>(v, Actor_HiddenFlags) & Actor_bHidden) ? 1 : 0);
    }
}

void PlaceBeside(APawn* pawn, APawn* vehicle, float side) {
    EngineBridge& eb = EngineBridge::Get();
    if (!pawn || !vehicle || !eb.IsLiveObject(pawn) || !eb.IsLiveObject(vehicle)) return;
    const FVector l = eb.Location(vehicle);
    const FRotator r = eb.Rotation(vehicle);
    const double yaw = (r.Yaw & 0xFFFF) * (6.283185307179586 / 65536.0);
    Parms::SetLocation loc{ { l.X + static_cast<float>(std::sin(yaw) * side), l.Y - static_cast<float>(std::cos(yaw) * side), l.Z + 60.0f }, 0 };
    const bool ok = eb.Call(pawn, "SetLocation", "Actor", &loc);
    Log("HammerLE2: " + Nm(pawn) + (ok ? " placed beside " : " could NOT be placed beside ") + Nm(vehicle));
}

void KillOwnForTest() {
    if (!LiveVehicle(s_own)) { Log("HammerLE2: hammer killown: no Hammerhead of ours"); return; }
    Log("HammerLE2: hammer killown: replacing " + Nm(s_own) + " (the respawn test)");
    Replace("is lost (hammer killown)", EngineBridge::NowMs());
}

// v0.21.3 (me2-qa, H212-4: ME2 binds PC_VehicleMine to the right mouse button, which the relay can't press): our PlayerController's
// bMine is set every tick for the given time, as a held button (SFXVehicleHover's tick mines while it is set; the game clears it
// after a node's success or failure, which we then log).
double s_mineUntilMs = 0;
void MineForTest(double seconds) {
    s_mineUntilMs = seconds > 0 ? EngineBridge::NowMs() + seconds * 1000.0 : 0;
    char b[96];
    std::snprintf(b, sizeof(b), "HammerLE2: hammer mine: the mine button held for %.1f s", seconds);
    Log(std::string(b) + (LiveVehicle(s_own) && EngineBridge::Get().PlayerPawn() == s_own ? " (we drive " + Nm(s_own) + ")" : " (we drive no Hammerhead of ours)"));
}
// v0.21.4 (me2-qa 001369): after a failure the game ignores a held button (bMiningFailed) until it is released, so the probe lets
// go for 500 ms and presses again; each clear logs why (on the ground, the nearest node, the mining state)
std::string MineState() {
    EngineBridge& eb = EngineBridge::Get();
    APawn* v = eb.PlayerPawn();
    if (!v || !eb.IsA(v, "SFXVehicleHover")) return "we drive no Hammerhead";
    const FVector at = eb.Location(v);
    UObject* best = nullptr;
    float bestD = 1e30f;
    UClass* cls = eb.FindClass("SFXMiningNode");
    TArray<UObject*>* objs = eb.GObjects();
    for (int i = 0; cls && objs && objs->Data && i < objs->Count; ++i) {
        UObject* o = objs->Data[i];
        if (!o || !eb.IsA(o, cls) || std::strncmp(eb.Name(o), "Default__", 9) == 0) continue;
        const float d = (eb.Location(static_cast<AActor*>(o)) - at).Size();
        if (d < bestD) { bestD = d; best = o; }
    }
    char b[320];
    std::snprintf(b, sizeof(b), "on the ground %d, mining failed %d, mined %.1f s, current node %s; nearest %s %.0f units (radius %.0f, %.0f s%s)",
                  (Field<uint32_t>(v, SVehicle_Flags7AC) & SVehicle_bVehicleOnGround) ? 1 : 0,
                  (Field<uint32_t>(v, Hover_Flags93C) & Hover_bMiningFailed) ? 1 : 0, Field<float>(v, Hover_TotalMiningTime),
                  Nm(Field<UObject*>(v, Hover_CurrentMiningNode)).c_str(), best ? Nm(best).c_str() : "none", best ? bestD : 0.0f,
                  best ? Field<float>(best, MiningNode_Radius) : 0.0f, best ? Field<float>(best, MiningNode_Duration) : 0.0f,
                  best && (Field<uint32_t>(best, MiningNode_Flags2AC) & MiningNode_bAlreadyMined) ? ", already mined" : "");
    return b;
}
// v0.21.5 (me2-qa 001378: the goto moved our hidden Shepard, not our Hammerhead): probe `hammer nodes`, every research node with its
// distance from the pawn we drive, hidden and mined
void ListNodes() {
    EngineBridge& eb = EngineBridge::Get();
    APawn* v = eb.PlayerPawn();
    const FVector at = v ? eb.Location(v) : FVector();
    UClass* cls = eb.FindClass("SFXMiningNode");
    TArray<UObject*>* objs = eb.GObjects();
    int n = 0;
    for (int i = 0; cls && objs && objs->Data && i < objs->Count; ++i) {
        UObject* o = objs->Data[i];
        if (!o || !eb.IsA(o, cls) || std::strncmp(eb.Name(o), "Default__", 9) == 0) continue;
        const FVector l = eb.Location(static_cast<AActor*>(o));
        char b[300];
        std::snprintf(b, sizeof(b), "HammerLE2: hammer nodes: %s at (%.0f %.0f %.0f), %.0f units from our %s; hidden %d, mined %d, radius %.0f, %.0f s",
                      eb.FullPath(o, 6).c_str(), l.X, l.Y, l.Z, (l - at).Size(), v ? Nm(v).c_str() : "no pawn",
                      (Field<uint32_t>(o, Actor_HiddenFlags) & Actor_bHidden) ? 1 : 0, (Field<uint32_t>(o, MiningNode_Flags2AC) & MiningNode_bAlreadyMined) ? 1 : 0,
                      Field<float>(o, MiningNode_Radius), Field<float>(o, MiningNode_Duration));
        Log(b);
        ++n;
    }
    Log("HammerLE2: hammer nodes: " + std::to_string(n) + " node(s); we drive " + (v ? Nm(v) : std::string("nothing")) +
        (v ? " at (" + std::to_string(static_cast<int>(at.X)) + " " + std::to_string(static_cast<int>(at.Y)) + " " + std::to_string(static_cast<int>(at.Z)) + ")" : ""));
}

// v0.21.5 (me2-qa: Stage1Probe's goto moves another pawn on a client that drives): probe `hammer goto <actor name|x y z> [height]`
// moves the Hammerhead we drive there, `height` (default 200) above it. A rigid body ignores SetLocation, so its physics is off
// for the move and back on after (as the copies' PHYS_None).
UObject* s_gotoCheck = nullptr;
FVector s_gotoTo;
double s_gotoCheckAtMs = 0;
void GotoForTest(const std::string& args) {
    EngineBridge& eb = EngineBridge::Get();
    APawn* v = eb.PlayerPawn();
    if (!v || !eb.IsA(v, "SFXVehicleHover")) { Log("HammerLE2: hammer goto: we drive no Hammerhead"); return; }
    std::vector<std::string> w;
    { std::string cur; for (char c : args) { if (c == ' ') { if (!cur.empty()) w.push_back(cur); cur.clear(); } else cur += c; } if (!cur.empty()) w.push_back(cur); }
    FVector to;
    float height = 200.0f;
    std::string what;
    auto num = [](const std::string& s, float& out) { char* e = nullptr; out = std::strtof(s.c_str(), &e); return e && *e == 0 && !s.empty(); };
    float x, y, z;
    if (w.size() >= 3 && num(w[0], x) && num(w[1], y) && num(w[2], z)) {
        to = FVector(x, y, z);
        if (w.size() >= 4) num(w[3], height);
        what = "(" + w[0] + " " + w[1] + " " + w[2] + ")";
    } else if (!w.empty()) {
        if (w.size() >= 2) num(w[1], height);
        TArray<UObject*>* objs = eb.GObjects();
        UClass* actorCls = eb.FindClass("Actor");
        AActor* found = nullptr;
        for (int i = 0; actorCls && objs && objs->Data && i < objs->Count && !found; ++i) {
            UObject* o = objs->Data[i];
            if (!o || !eb.IsA(o, actorCls) || eb.IsPendingKill(o)) continue;
            const std::string full = eb.FullPath(o, 8);
            if (eb.NameWithNumber(o) == w[0] || full == w[0] || (full.size() > w[0].size() && full.compare(full.size() - w[0].size(), w[0].size(), w[0]) == 0 && full[full.size() - w[0].size() - 1] == '.'))
                found = static_cast<AActor*>(o);
        }
        if (!found) { Log("HammerLE2: hammer goto: no actor named " + w[0]); return; }
        to = eb.Location(found);
        what = eb.FullPath(found, 8);
    } else { Log("HammerLE2: hammer goto <actor name|x y z> [height]"); return; }
    const FVector from = eb.Location(v);
    const uint8_t ph = Field<uint8_t>(v, Actor_Physics);
    Parms::SetPhysics none{ Physics_None, {} };
    eb.Call(v, "SetPhysics", "Actor", &none);
    Parms::SetLocation loc{ { to.X, to.Y, to.Z + height }, 0 };
    eb.Call(v, "SetLocation", "Actor", &loc);
    Parms::SetPhysics back{ ph, {} };
    eb.Call(v, "SetPhysics", "Actor", &back);
    // v0.21.6 (me2-qa 001391: back at the start 7 s later): the rigid body keeps its own pose and pulls the actor back, so the body is
    // moved too (PrimitiveComponent.SetRBPosition on the mesh) and its velocity zeroed
    bool rb = false;
    if (UObject* mesh = Field<UObject*>(v, Pawn_Mesh); mesh && eb.IsLiveObject(mesh)) {
        Parms::SetRBPosition rp{ { to.X, to.Y, to.Z + height }, {} };
        rb = eb.Call(mesh, "SetRBPosition", "PrimitiveComponent", &rp);
        Parms::SetRBLinearVelocity z{ { 0, 0, 0 }, 0 };
        eb.Call(mesh, "SetRBLinearVelocity", "PrimitiveComponent", &z);
    }
    const FVector now = eb.Location(v);
    char b[300];
    std::snprintf(b, sizeof(b), "HammerLE2: hammer goto %s: %s moved %.0f units, now %.0f from it (%.0f above), physics %d -> 0 -> %d: %s; rigid body %s",
                  what.c_str(), Nm(v).c_str(), (now - from).Size(), (now - to).Size(), now.Z - to.Z, ph, Field<uint8_t>(v, Actor_Physics),
                  loc.ReturnValue ? "OK" : "REFUSED", rb ? "moved" : "NOT moved");
    Log(b);
    s_gotoCheck = v;
    s_gotoTo = to;
    s_gotoCheckAtMs = EngineBridge::NowMs() + 1500.0;
}
void GotoCheckTick(double now) {   // v0.21.6: where it is 1.5 s after the goto (did the body keep it there?)
    if (!s_gotoCheck || now < s_gotoCheckAtMs) return;
    EngineBridge& eb = EngineBridge::Get();
    UObject* v = s_gotoCheck;
    s_gotoCheck = nullptr;
    if (!LiveVehicle(v)) return;
    const FVector l = eb.Location(static_cast<APawn*>(v));
    char b[200];
    std::snprintf(b, sizeof(b), "HammerLE2: hammer goto: 1.5 s later %s is %.0f from the target (at %.0f %.0f %.0f)", Nm(v).c_str(), (l - s_gotoTo).Size(), l.X, l.Y, l.Z);
    Log(b);
}

// v0.21.202 (me2-qa, BioP_Exp1Lvl2's car chase): probe `hammer chase [s]`, read only. Each copy runs the chase itself (ME2 dump
// BioD_Exp1Lvl2_100Carchase): Spectre_Car.SeqAct_Interp_1 (#20817) moves the target, InterpActor_48 (tag Interp_SpectreCar), and
// SequenceReference_2.Sequence_1232 sets its speed (Spectre_Car.SeqVar_Float_13) by the distance to this copy's player (SeqVar_Float_2).
double s_chaseUntilMs = 0, s_chaseNextMs = 0;
void ChaseTick(double now) {
    if (s_chaseUntilMs <= 0 || now < s_chaseNextMs) return;
    s_chaseNextMs = now + 1000.0;
    if (now + 1000.0 > s_chaseUntilMs) s_chaseUntilMs = 0;   // the last line
    EngineBridge& eb = EngineBridge::Get();
    UObject *move = nullptr, *car = nullptr, *rate = nullptr, *dist = nullptr;
    UClass* interp = eb.FindClass("SeqAct_Interp");
    UClass* actor = eb.FindClass("InterpActor");
    UClass* number = eb.FindClass("SeqVar_Float");
    TArray<UObject*>* objs = eb.GObjects();
    auto is = [&](UObject* o, const char* end) {
        const std::string p = eb.FullPath(o, 10);
        const size_t n = std::strlen(end);
        return p.find("100Carchase") != std::string::npos && p.size() > n && p.compare(p.size() - n, n, end) == 0;
    };
    for (int i = 0; objs && objs->Data && i < objs->Count; ++i) {
        UObject* o = objs->Data[i];
        if (!o) continue;
        if (!move && interp && eb.IsA(o, interp)) { if (!eb.IsPendingKill(o) && is(o, ".Spectre_Car.SeqAct_Interp_1")) move = o; }
        else if (!car && actor && eb.IsA(o, actor)) { if (!eb.IsPendingKill(o) && is(o, ".PersistentLevel.InterpActor_48")) car = o; }
        else if ((!rate || !dist) && number && eb.IsA(o, number) && !eb.IsPendingKill(o)) {
            if (!rate && is(o, ".Spectre_Car.SeqVar_Float_13")) rate = o;
            else if (!dist && is(o, ".Sequence_1232.SeqVar_Float_2")) dist = o;
        }
    }
    if (!move && !car) { Log("HammerLE2: hammer chase: no car chase here (its level isn't loaded)"); return; }
    std::string line = "HammerLE2: hammer chase: ";
    char b[200];
    if (move) {
        const uint32_t f = Field<uint32_t>(move, Interp_Flags170);
        std::snprintf(b, sizeof(b), "along %.2f, %s%s, play rate %.2f", Field<float>(move, Interp_Position), (f & 1u) ? "playing" : "not playing",
                      (f & 2u) ? " (paused)" : "", Field<float>(move, Interp_PlayRate));
        line += b;
    } else line += "its matinee not found";
    if (rate) { std::snprintf(b, sizeof(b), ", speed variable %.2f", Field<float>(rate, SeqVarFloat_FloatValue)); line += b; }
    if (dist) { std::snprintf(b, sizeof(b), ", the level's distance %.0f", Field<float>(dist, SeqVarFloat_FloatValue)); line += b; }
    if (car) {
        const FVector c = eb.Location(static_cast<AActor*>(car));
        std::snprintf(b, sizeof(b), "; target at (%.0f %.0f %.0f)", c.X, c.Y, c.Z);
        line += b;
        auto from = [&](APawn* p, const char* who) {
            if (!p || !eb.IsLiveObject(p)) return;
            const FVector l = eb.Location(p);
            std::snprintf(b, sizeof(b), ", %.0f from %s %s (%.0f %.0f %.0f)", (l - c).Size(), who, Nm(p).c_str(), l.X, l.Y, l.Z);
            line += b;
        };
        from(eb.PlayerPawn(), "our");
        if (NetManager::Get().IsClient()) from(HostCopy(), "the host's copy");
    } else line += "; target not found";
    Log(line);
}
void ChaseForTest(double seconds) {
    s_chaseNextMs = 0;
    s_chaseUntilMs = EngineBridge::NowMs() + std::max(1.0, std::min(seconds, 600.0)) * 1000.0;
}
void MineTick(double now) {
    if (s_mineUntilMs <= 0) return;
    EngineBridge& eb = EngineBridge::Get();
    UObject* pc = eb.PC();
    if (!pc || !eb.IsLiveObject(pc) || !eb.IsA(pc, "BioPlayerController")) return;
    uint8_t& mine = Field<uint8_t>(pc, BioPC_bMine);
    static double lastSet = 0, pauseUntil = 0;
    static int clears = 0;
    if (now >= s_mineUntilMs) { s_mineUntilMs = 0; mine = 0; pauseUntil = 0; Log("HammerLE2: hammer mine: released (" + MineState() + ")"); return; }
    if (now < pauseUntil) { mine = 0; return; }
    if (mine == 0 && lastSet > 0 && now - lastSet < 200.0) {
        if (clears++ < 20) Log("HammerLE2: hammer mine: the game cleared the mine button (a node mined or failed): " + MineState() + "; pressed again in 0.5 s");
        pauseUntil = now + 500.0;
        lastSet = 0;
        return;
    }
    if (mine == 0) Log("HammerLE2: hammer mine: pressed (" + MineState() + ")");
    mine = 1;
    lastSet = now;
}

void NoteProbeVehicle(UObject* v) {
    Register();
    s_probe.erase(std::remove_if(s_probe.begin(), s_probe.end(), [](UObject* o) { return !LiveVehicle(o); }), s_probe.end());
    if (v) s_probe.push_back(v);
}

void Tick() {
    Register();
    EngineBridge& eb = EngineBridge::Get();
    NetManager& net = NetManager::Get();
    static const bool s_rvRegistered = (PortGame::RegisterRemoteVehicleSupport(&kRemoteVehicle), true);   // v0.19.177
    (void)s_rvRegistered;
    RegisterState();   // v0.19.180
    // v0.21.45 (automation item 5, the 26 Nov session's A5: the client kept its Hammerhead after the host's copy died in the lava): 10 s after
    // the host's word that ours was destroyed, that vehicle is gone here (left and destroyed by Replace / RetireTick)
    if (s_destroyedWordObj && EngineBridge::NowMs() - s_destroyedWordMs > 10000.0) {
        // v0.21.59 (me2-qa 002113: a false FAIL: ours was removed at 18:03:45 and its replacement, spawned 5 s later, took the same
        // address and the same name): a vehicle of ours made after the word is the replacement, not the destroyed one
        const bool replaced = s_destroyedWordObj == s_own && s_count > s_destroyedWordCount;
        COOP_EXPECT_MSG(replaced || !LiveVehicle(s_destroyedWordObj), "A5.hammer", "our Hammerhead " + Nm(s_destroyedWordObj) + " still here 10 s after the host said it was destroyed");
        s_destroyedWordObj = nullptr;
    }
    static const bool s_snRegistered = (PortStateNet::RegisterExtra(&ReportStateNet), true);   // v0.21.32 (automation item 1)
    (void)s_snRegistered;
    if (eb.MapName() != s_map) { s_hostCopy = nullptr; for (HostPuppet& h : s_puppets) h = HostPuppet{}; s_map = eb.MapName(); s_own = nullptr; s_retire = nullptr; s_respawnAtMs = 0; s_painSinceMs = 0; s_painVolume = nullptr; s_driver = nullptr; s_probe.clear(); s_active = false; s_deadSinceMs = 0; s_spawnTries = 0; s_count = 0; s_gaveUp = false; s_heldObj = nullptr; s_turns.clear(); s_rests.clear(); s_splitLogs = 0; s_splitTurnsMap = 0; s_splitReleasesMap = 0; }
    if (net.IsActive()) HostTick(EngineBridge::NowMs());   // v0.19.177 (host), v0.19.181 (clients): copies of other players' own Hammerheads
    AimTick(EngineBridge::NowMs());   // v0.21.105: the 'hammer target <player> prefer|force' probe's hold
    SplitFireTick(EngineBridge::NowMs());   // v0.21.108: A4 split fire (host)
    MineTick(EngineBridge::NowMs());   // v0.21.3
    ChaseTick(EngineBridge::NowMs());  // v0.21.202
    ChaseLE2::Tick(EngineBridge::NowMs());   // v0.21.203
    GotoCheckTick(EngineBridge::NowMs());   // v0.21.6
    const bool want = net.IsClient() && net.IsHandshaken() && InSectionWorld() && PortSquad::Get().HostSpecialMode() != 0 &&
                      PortGame::SpecialSectionName(PortSquad::Get().HostSpecialMode()) != nullptr;
    if (!want) {
        if (s_active || s_own) End(net.IsClient() ? "the host's section ended" : "no session");
        if (s_retire) {   // v0.19.179: ours removed after the end too, then the driver can be damaged again
            RetireTick(EngineBridge::NowMs());
            if (!s_retire) ReleaseDriver();
        }
        return;
    }
    if (!s_active) {
        s_active = true;
        s_nextStepMs = 0;
        Log("HammerLE2: the host drives its Hammerhead; we take our own");
    }
    HoldHostCopy();   // v0.21.0
    HoldHealthTick();   // v0.21.107
    Step(EngineBridge::NowMs());
}

} // namespace HammerLE2
} // namespace ME3Coop
