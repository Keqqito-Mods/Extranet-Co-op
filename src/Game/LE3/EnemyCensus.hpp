#pragma once
// EnemyCensus (v0.15.0, first 3-player session fix 2: "enemies missing for clients" in both missions).
//
// The clients' logs showed no refused or dropped host spawn event, yet host enemies had no copy on the clients:
// their own spawns didn't happen (likely a spawner reached only through Shepard-only triggers or local state the
// client never got). Nothing counted host vs local enemies, so the gap wasn't visible. This module:
//
// Census (logging): the host logs its live enemies, and each client its matched/missing ones, every 5 s when the
//   numbers change.
// Diagnosis: a client asks the host about each enemy it has had no match for 3 s (EnemyInfoRequest). The host
//   answers with the class, archetype and where it came from (its SFXSeqAct_AIFactory2 spawner, or the placed
//   pawn's own path) and logs its own copy of that spawner's trace. The client logs the same trace on its copy:
//   whether the spawner is loaded, how often it ran here vs on the host, its state (active, all spawned, aborted)
//   and the ops that feed it (up to three steps back) with their activation counts; for a placed pawn, whether the
//   pawn exists here and why it doesn't count (dead, hidden, gone). Comparing the two logs shows where the chain
//   stopped on the client.
// Stand-ins (client setting "Stand-ins for missing enemies", on): a fighting host enemy with no copy here gets one
//   from the host's archetype at the host's position, under the host's id, so CombatSync drives it like any other
//   (AI off, transforms, health, death). A real local copy appearing under the same id replaces it; a stand-in
//   whose host enemy is gone is destroyed. At most 30 per map.
//
// Game thread only.

#include <cstdint>
#include <string>
#include <unordered_map>
#include <unordered_set>
#include <vector>

#include "Network/PacketDefs.hpp"
#include "EngineBridge.hpp"

namespace ME3Coop {

class EnemyCensus {
public:
    static EnemyCensus& Get();
    void Initialize();                         // packet handlers
    void Tick();                               // game thread
    void OnSessionEnded();
    std::string HostClassOf(uint32_t id) const;   // v0.21.143: the class the host answered for this id ("" = no answer yet)
    int StandInCount() const { return static_cast<int>(m_standIns.size()); }
    APawn* StandInFor(uint32_t id) const { auto it = m_standIns.find(id); return it == m_standIns.end() ? nullptr : it->second; }   // v0.17.0
    std::unordered_map<std::string, double> m_spawnerStartedMs;   // v0.18.15 (L5): host spawners we started here
    void MatchMaxHealth(uint32_t id, APawn* standIn, bool setHealth);   // v0.18.4 (WORKLIST_2026-10-20d S8, X14); v0.18.15: health at spawn only
    // Probe `enemycensus [now]`: log the census lines now (both roles); `enemytrace <spawner path>`: log a trace.
    void ProbeCensus();
    void ProbeTrace(const std::string& path);

    // Shared: one line on a spawner's state and what feeds it (also used by the probe).
    static std::string SpawnerTrace(UObject* factory);
    static UObject* SpawnerOf(APawn* pawn);    // the pawn's SFXSeqAct_AIFactory2, or nullptr

    // v0.21.76: public for BodyProbe's "hostiles" test keep: a non-party BioPawn run by SFXAI_Core (no squad pet)
    static bool IsCombatPawn(APawn* pawn);

private:
    EnemyCensus() = default;

    void HostTick(double now);
    void ClientTick(double now);
    void HandleRequest(uint8_t slot, const EnemyInfoRequestPacket& p);
    void HandleInfo(const EnemyInfoPacket& p);
    void Diagnose(const EnemyInfoPacket& p);
    void TrySpawnStandIn(uint32_t id, double now);
    // v0.18.43 (H10): our own unmatched pawn from the host enemy's spawner takes its id (true: done)
    bool AdoptOwnSpawn(uint32_t id, const FVector& at, APawn* standIn);
    void StandInUpkeep(double now);

    uint64_t m_epoch = 0;
    double m_nextCensusMs = 0;
    std::string m_lastCensus;
    // Host
    std::unordered_set<std::string> m_hostTraced;          // spawner paths traced on this map
    // Client
    double m_nextAskMs = 0;
    std::unordered_set<uint32_t> m_asked;                   // ids asked about on this map
    std::unordered_map<uint32_t, EnemyInfoPacket> m_info;   // the host's answers
    std::unordered_set<uint32_t> m_diagnosed;               // v0.21.143: ids Diagnose has run for on this map
    std::unordered_set<std::string> m_clientTraced;         // spawner paths diagnosed on this map
    std::unordered_map<uint32_t, APawn*> m_standIns;        // host id -> our stand-in
    std::unordered_set<uint32_t> m_standInFailed;           // don't retry these on this map
    int m_standInsThisMap = 0;
    int m_standInMaxLogs = 0;                       // v0.18.4 (X14)
    int m_logs = 0;
};

} // namespace ME3Coop
