#pragma once
// PowerPets (v0.18.27, backlog "other players' drones, turrets, decoys and mines aren't shown"): the drones, turrets and
// decoys a player's character casts, on every screen.
//
// Every one of them is an SFXPawn with bIsPet whose Instigator is the caster (SFXPowerCustomAction_CombatDroneBase.SpawnDrone,
// _ProtectorDroneBase, _SentryTurret.SpawnTurret, _Decoy.SpawnDecoy). The game spawns them only for an authority caster, so
// only the host's game has the real ones (its own casts and its re-casts of the clients' powers). They were already in the
// host's enemy snapshots like any non-party pawn; a client had no pawn for them, and with stand-ins on it made an enemy
// stand-in (enemy squad, AI) for a "squad pet". Now:
//
// Host: a squad pet (bIsPet, Instigator = Shepard or a squadmate) is no enemy: no census, no health scaling, no hit
//   reactions. When the host first sees one it sends EnemyInfo with EnemyInfoFlags::Pet unasked (and again when a client
//   asks): the class, its caster (0 = Shepard, else SquadmateID), the power and a decoy's duration.
// Client: the pet of the squadmate we play is our own game's (our real cast spawned it): its AI is switched off at once
//   and it takes the host pet's id. Any other gets a copy: the class spawned with no controller at the host's spot, no
//   collision, PHYS_None, Instigator = our copy of the caster, then the class's own effect start
//   (SetupCasterAndReplication, StartVFX / StartDecoyVFX). CombatSync then moves it with the host's snapshots and kills it
//   when the host's dies; it never sends a damage report for a pet. A copy whose host pet is gone 2 s is destroyed.
// Mines are projectiles: PowerCastFx's projectile replay already covers them (not part of this module).
//
// Probes: `pets` lists every pet here; `petcopy <castertag> <class>` spawns a copy beside a pawn for 20 s (one PC).
// Game thread only.

#include <cstdint>
#include <string>
#include <unordered_map>
#include <unordered_set>

#include "Network/PacketDefs.hpp"
#include "EngineBridge.hpp"

namespace ME3Coop {

class PowerPets {
public:
    static PowerPets& Get();
    void Tick();                                // game thread
    void OnSessionEnded();                      // our copies destroyed

    static bool IsPet(APawn* pawn);
    static void StopTurretEffects(APawn* pawn);  // v0.18.42 (L2d): a turret's PlayDying before we remove it             // an SFXPawn with bIsPet
    static bool IsSquadPet(APawn* pawn);        // a pet whose Instigator is Shepard or a squadmate (any copy of one)
    // Host: the EnemyInfo for a squad pet (false while its caster isn't known yet).
    static bool FillInfo(APawn* pet, EnemyInfoPacket& out);
    // Client: EnemyCensus has (or got) the host's info on a pet with no pawn here: adopt ours or spawn a copy.
    void ClientEnsure(const EnemyInfoPacket& info);
    // v0.18.34 (WORKLIST_2026-10-31 H8): client: our own pet waits (shown) for the host's to take its id; CombatSync's orphan
    // hiding leaves it alone
    bool IsOwnWaiting(APawn* pawn) const { return m_frozen.count(pawn) != 0; }
    // v0.18.34 (H8): host: a co-op player's cast of a pet power, checked for a pet 3 s later
    void NoteHostCast(APawn* caster, const std::string& power, const FVector* aim = nullptr);
    // v0.18.38 (WORKLIST_2026-11-01 L2, 000522: the host's turret for a co-op cast spawned and died in its first tick through
    // FellOutOfWorld): host, around SFXPowerCustomAction_SentryTurret.DelayedSpawn (a timer, so ProcessEvent): the spot the
    // game is about to spawn at is logged against KillZ and the player's aim point, and a spot below KillZ or far from the
    // aim point is moved to the aim point; after the call, where the turret stands
    // v0.18.39 (L2b): the floor under the spot is checked with the power's own trace and a spot with none is walked toward
    // the caster; the client logs the same for its own cast (NoteOwnCast from CombatSync::RequestPower)
    void OnTurretDelayedSpawn(UObject* power);
    void NoteOwnCast(const std::string& power);
    void AfterTurretDelayedSpawn(UObject* power);

    void ProbeList();
    void ProbeCopy(APawn* caster, const std::string& cls);

private:
    PowerPets() = default;
    void HostTick(double now);
    void ClientTick(double now);
    APawn* SpawnCopy(APawn* caster, const std::string& cls, const FVector& at, int32_t yaw, float duration, std::string* how);
    void DestroyCopy(APawn* pawn, const char* why);

    uint64_t m_epoch = 0;
    double m_nextScanMs = 0;
    // Host
    std::unordered_set<uint32_t> m_announced;                 // pet ids already sent on this map
    // Client
    std::unordered_map<uint32_t, APawn*> m_copies;            // host id -> our copy
    std::unordered_map<uint32_t, double> m_goneSinceMs;       // host id -> when the host stopped having it
    std::unordered_set<APawn*> m_frozen;                      // our own pets with their AI off
    std::unordered_set<uint32_t> m_failed;                    // no copy for these on this map
    // v0.18.29 (WORKLIST_2026-10-27b B1, 000417: the host's info for our own cast came 246 ms before our own decoy existed and
    // was lost): a host pet of our own cast with no pet of ours to take its id waits here (kOwnPetWaitMs) for ours to appear
    struct PendingOwn { EnemyInfoPacket info; double sinceMs = 0; };
    std::unordered_map<uint32_t, PendingOwn> m_pendingOwn;    // host id -> its info, held
    std::unordered_map<APawn*, double> m_frozenAtMs;          // our own pet -> when we stopped it (for the order line)
    std::unordered_set<uint32_t> m_ownMatched;                // host ids our own pets have (logged once)
    APawn* m_probeCopy = nullptr;
    double m_probeUntilMs = 0;
    int m_logs = 0;
    // v0.18.34 (H8)
    struct HostCast { APawn* caster = nullptr; std::string power; double atMs = 0; size_t announcedBefore = 0; bool hasAim = false; FVector aim; };
    std::vector<HostCast> m_hostCasts;
    bool TurretSpawnWatched(UObject* power, bool* hostCast, const HostCast** cast);   // v0.18.39 (L2b)
    bool m_turretRetrying = false;                             // v0.18.42 (L2d): our own DelayedSpawn retry is running
    FVector m_turretSpot, m_turretFrom;                        // v0.18.42 (L2d): the spot DelayedSpawn was given, the caster's
    double m_ownTurretUntilMs = 0;                             // v0.18.39 (L2b): client: our own turret cast's DelayedSpawn is logged
    std::unordered_map<APawn*, uint32_t> m_announcedBy;       // host: how many pets each caster made on this map
    std::unordered_set<APawn*> m_ownGaveUp;                    // client: our own pets removed with no host pet
};

namespace EngineHook {
// v0.18.38 (L2): the UFunction the detour hands to PowerPets::OnTurretDelayedSpawn / AfterTurretDelayedSpawn (EngineBridgeGame.cpp)
void WatchTurretSpawn(UFunction* fn);
// v0.18.47 (W46-1): BioPawn.Tick of this pawn is dropped (nullptr: none); SquadManager::FireBlockTick sets it every tick
void BlockFireInput(UObject* pawn);
void BlockFireInputDown(UObject* pawn);   // v0.21.165 (E3955-1): the same for our own squadmate while down (nullptr = nobody)
}

} // namespace ME3Coop
