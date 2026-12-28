#pragma once
// v0.19.1 PortCensus (ME1/ME2; WORKLIST_2026-10-20 R1.4): ME3's EnemyCensus (v0.15.0) on the port interface.
//   Host:   every 5 s in a session, "host has N live enemies (class xN, ...)" when it changes; answers a client's
//           EnemyInfoRequest with each enemy's class, archetype, position and source (spawner key or placed path).
//   Client: every 5 s, "host enemies matched here N, missing here M (classes), only ours (hidden) K, stand-ins S" when it
//           changes; a host enemy missing here for 3 s is asked about once; with the setting enemyStandIns (on, as in
//           ME3) a stand-in would be spawned from the host's archetype (Actor.Spawn with the archetype as the template):
//           OFF in ME1/ME2 since v0.19.1 testing, a copy of an ME2 mech crashed the engine (RUNT 000108/000109). The code
//           is kept for when a safe spawn is found.
// Game thread only.

#include <cstdint>
#include <map>
#include <set>
#include <string>
#include <unordered_map>

#include "Network/PacketDefs.hpp"
#include "EngineBridge.hpp"

namespace ME3Coop {

class PortCensus {
public:
    static PortCensus& Get();
    void Initialize();
    void Tick();
    void OnSessionEnded();
    void ProbeCensus();
    // v0.20.70 (ME1 QA after 000884: the census showed the room within 1 s, so no stand-in lasted to be shot): a test hold, the
    // missing enemies' rooms aren't shown while it is on
    void SetHoldRooms(bool on) { m_holdRooms = on; m_holdLogged = false; }
    bool HoldRooms() const { return m_holdRooms; }
    // v0.20.70: the probes' target `standin` (nullptr: none); v0.20.71: `standin:<class part>`, and plain `standin` skips turrets
    APawn* NearestStandIn(const FVector& from, const std::string& classPart = std::string()) const;
    // ME1 v0.21.2 (DECISIONS 2683d765 item 1): is `pawn` one of our stand-ins (PortCombat's follow trace)
    bool IsStandIn(const APawn* pawn) const { for (const auto& kv : m_standIns) if (kv.second == pawn) return true; return false; }
    // A pawn from `archetype` (Actor.Spawn with it as the template and `actorType` as pActorType: ME1/ME2 need it).
    APawn* SpawnCopy(UObject* archetype, UObject* actorType, const FVector& at, int32_t yaw, std::string* how);
    // v0.20.65 (ME1 QA's 000859): what EnemyInfo.archetype carries for a pawn. ME1's placed pawns all have the archetype
    // SFXGame.Default__BioPawn, so there it is "type:<the pawn's BioActorType path>" (its look, AI and faction).
    static std::string InfoArchetype(APawn* pawn);

private:
    PortCensus() = default;
    bool IsCombatPawn(APawn* p) const;
    void HostTick(double now);
    void ClientTick(double now);
    void HandleRequest(uint8_t slot, const EnemyInfoRequestPacket& p);
    void HandleInfo(const EnemyInfoPacket& p);
    void TryStandIn(uint32_t id);
    void StandInUpkeep();
    // v0.20.9: show the streaming level a missing host enemy comes from (our game streams by our own pawns)
    void ShowSourceLevel(uint32_t id, double now);

    uint64_t m_epoch = 0;
    double m_nextCensusMs = 0, m_nextAskMs = 0;
    std::string m_lastCensus;
    std::set<uint32_t> m_asked;
    std::unordered_map<uint32_t, EnemyInfoPacket> m_info;
    std::unordered_map<uint32_t, APawn*> m_standIns;
    std::set<uint32_t> m_standInFailed;
    std::set<std::string> m_spawnersStarted;   // v0.20.75 (census E): host spawners we started here (once per map)
    void StartGatedSpawner(const EnemyInfoPacket& p);
#if ME_GAME == 2
    std::map<std::string, int> m_catchUps;       // v0.21.269 (F4308-1): spawners started here for the host's living enemies, how often
    std::set<uint32_t> m_catchUpLogged;
    void CatchUp(const EnemyInfoPacket& p);
#endif
    static bool PlotBoolHere(uint32_t idx, int& bit);   // v0.20.79
    int m_standInsThisMap = 0, m_logs = 0;
    double m_nextStandInMs = 0;   // v0.21.366
    std::set<std::string> m_sourceLevelsLogged;
    // v0.21.179 (me2-qa 003450, PtyMtL: the car ride's level, shown here for the host's enemies, stayed after the host unloaded it):
    // the levels we showed for host enemies (package -> how many checks in a row the host had it out)
    std::map<std::string, int> m_censusShown;
    void ReleaseShownLevels();
    bool m_holdRooms = false, m_holdLogged = false;   // v0.20.70
    struct OrphanAsk { int count = 0; double lastMs = 0; };
    std::unordered_map<uint32_t, OrphanAsk> m_orphanAsks;   // v0.20.103 (client): our hidden pawns named to the host
    std::set<uint32_t> m_storedSquadLogged;                 // v0.21.148 (client): squadmate ids whose level stays closed, logged once
    std::set<uint32_t> m_roomAskLogged;                     // v0.20.103 (host): ids a client asked about, logged once
};

} // namespace ME3Coop
