#pragma once
// ExtraEnemies: more enemies for more players (v0.8.0, roadmap stage 3 item 30). Off by default.
//
// Host: when a Kismet spawner (SFXSeqAct_AIFactory2) brings in an enemy and enough players are in,
// roll the setting's chance and add one more of the same archetype next to it: Actor.Spawn(class,
// template = the enemy's archetype), Pawn.SpawnDefaultController (its AI), BioBaseSquad.AddMember into
// the original's squad (so it fights alongside it). Extras don't belong to the spawner, so they never
// hold up its "all dead" output. Clients get ExtraEnemy (archetype path, position, the host's id) and
// spawn a stand-in that CombatSync then drives from the host's snapshots like any other enemy.
// Game thread only.

#include <string>
#include <vector>

#include "Network/PacketDefs.hpp"
#include "EngineBridge.hpp"

namespace ME3Coop {

class ExtraEnemies {
public:
    static ExtraEnemies& Get();
    void Initialize();
    void Tick();
    void OnFactoryPawn(APawn* pawn);               // CombatSync: a new spawner enemy was seen (host)
    void ProbeStandInSquad(const std::string& args);   // v0.21.275 (E659-1): client: standinsquad off|on
    void ProbeSpawn(const std::string& args);      // extraenemy [netid]: copy that enemy (or the nearest) now
    // v0.15.0 (EnemyCensus): a stand-in from an archetype path, no squad (its AI is switched off once matched).
    APawn* SpawnStandIn(const std::string& archetypePath, const FVector& at, int32_t yaw, std::string* how, UObject* squad = nullptr);

private:
    ExtraEnemies() = default;
    APawn* SpawnCopy(UObject* archetype, UClass* cls, const FVector& origin, int32_t yaw, UObject* squad, std::string* how);
    UObject* FindArchetype(const std::string& path);
    void HandleExtra(const ExtraEnemyPacket& p);
    int PlayersIn() const;

    std::vector<APawn*> m_queue;                   // host: spawner enemies to roll for (next tick)
    std::vector<ExtraEnemyPacket> m_pending;       // client: stand-ins waiting for our world to settle
    bool m_noSquad = false;                        // v0.21.275, probe
    uint64_t m_epoch = 0;
    int m_spawnedThisWorld = 0;
    uint32_t m_rng = 0x9E3779B9u;
};

} // namespace ME3Coop
