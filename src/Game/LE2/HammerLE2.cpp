#include "HammerLE2.hpp"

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

bool LiveVehicle(UObject* o) {
    EngineBridge& eb = EngineBridge::Get();
    // v0.19.181 (QA 001297: a destroyed copy still read as live until its samples stopped): bDeleteMe too
    return o && eb.IsLiveObject(o) && !eb.IsPendingKill(o) && eb.IsA(o, "SFXVehicleHover") && !(Field<uint32_t>(o, Actor_Flags278) & Actor_bDeleteMe);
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
void HostTick(double now) {
    EngineBridge& eb = EngineBridge::Get();
    APawn* src = nullptr;
    for (APawn* v : eb.CollectPawns())
        if (eb.IsA(v, "SFXVehicleHover") && !IsPuppetVehicle(v) && !OwnVehicle(v)) { src = v; break; }
    for (uint8_t slot = 1; slot < kMaxPlayers; ++slot) {
        HostPuppet& h = s_puppets[slot];
        const bool fresh = h.have && now - h.lastMs < 3000.0;
        if (!src || !eb.InMission() || !fresh) {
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
            ++h.serial;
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
            Log("HammerLE2: Player " + std::to_string(slot + 1) + "'s Hammerhead here: " + Nm(v) + " (health " + std::to_string(Field<int32_t>(v, Pawn_Health)) +
                ", can be damaged " + ((Field<uint32_t>(v, Actor_Flags27C) & Actor_bCanBeDamaged) ? "yes" : "no") + ", weapon " + Nm(Field<UObject*>(v, Pawn_Weapon)) + ")");
        }
        APawn* pv = static_cast<APawn*>(h.v);
        if (eb.PlayerPawn() == pv) {   // the host got in: not theirs
            Leave(pv);
            Log("HammerLE2: the host got into Player " + std::to_string(slot + 1) + "'s Hammerhead " + Nm(pv) + ": left");
        }
        eb.ApplyPuppetTransform(pv, h.pos, h.rot, h.vel);
        const int32_t hp = Field<int32_t>(pv, Pawn_Health);
        if (h.lastHealth != INT32_MIN && hp != h.lastHealth)
            Log("HammerLE2: Player " + std::to_string(slot + 1) + "'s Hammerhead here " + Nm(pv) + " health " + std::to_string(h.lastHealth) + " -> " + std::to_string(hp));
        h.lastHealth = hp;
        const int32_t hmax = Field<int32_t>(pv, Pawn_HealthMax);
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
                Log("HammerLE2: Player " + std::to_string(slot + 1) + "'s wrecked Hammerhead here removed; a new one in 5 s");
                h.v = nullptr;
                h.lastHealth = INT32_MIN;
                h.sentHealth = INT32_MIN;
                h.blockUntilMs = now + kRespawnMs;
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
    const int32_t mx = s.healthMax > 0 ? s.healthMax : Field<int32_t>(s_own, Pawn_HealthMax);
    const int32_t hp = s.health < 1 ? 1 : (mx > 0 && s.health > mx ? mx : s.health);
    int32_t& ours = Field<int32_t>(s_own, Pawn_Health);
    if (ours != hp && s_stateLogs++ < 40) Log("HammerLE2: our Hammerhead " + Nm(s_own) + " health " + std::to_string(ours) + " -> " + std::to_string(hp) + " (the host's copy)");
    ours = hp;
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
              ", P.Health " + std::to_string(Field<int32_t>(ours, Pawn_Health)) + ", vehicle Health " + std::to_string(Field<int32_t>(s_own, Pawn_Health)) + ")";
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
    if (v == "kill") { Log("HammerLE2: probe kill: " + Nm(h.v) + " health " + std::to_string(Field<int32_t>(h.v, Pawn_Health)) + " -> 0"); Field<int32_t>(h.v, Pawn_Health) = 0; return; }
    int32_t& hp = Field<int32_t>(h.v, Pawn_Health);
    const int32_t before = hp;
    hp = hp - n < 1 ? 1 : hp - n;
    Log("HammerLE2: probe hurt: " + Nm(h.v) + " health " + std::to_string(before) + " -> " + std::to_string(hp));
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
        const int32_t hp = Field<int32_t>(v, Pawn_Health), mx = Field<int32_t>(v, Pawn_HealthMax);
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
    if (eb.MapName() != s_map) { s_hostCopy = nullptr; for (HostPuppet& h : s_puppets) h = HostPuppet{}; s_map = eb.MapName(); s_own = nullptr; s_retire = nullptr; s_respawnAtMs = 0; s_painSinceMs = 0; s_painVolume = nullptr; s_driver = nullptr; s_probe.clear(); s_active = false; s_deadSinceMs = 0; s_spawnTries = 0; s_count = 0; s_gaveUp = false; }
    if (net.IsActive()) HostTick(EngineBridge::NowMs());   // v0.19.177 (host), v0.19.181 (clients): copies of other players' own Hammerheads
    MineTick(EngineBridge::NowMs());   // v0.21.3
    GotoCheckTick(EngineBridge::NowMs());   // v0.21.6
    const bool want = net.IsClient() && net.IsHandshaken() && eb.InMission() && PortSquad::Get().HostSpecialMode() != 0 &&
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
    Step(EngineBridge::NowMs());
}

} // namespace HammerLE2
} // namespace ME3Coop
