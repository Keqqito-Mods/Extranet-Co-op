#pragma once
// v0.19.0 PortCombat (ME1/ME2): the host-authoritative combat model of ME3's CombatSync, on the port interface.
//
// Host:   every 100 ms in a mission, a snapshot of every host-authoritative pawn (enemies, NPCs and squadmates nobody
//         controls): id (hash of the object path), transform, health, shields, dead/ragdoll flags. Applies clients'
//         damage reports to its own copies (lethal ones through TakeDamage, so XP and Kismet death events run) and
//         casts a client's Alt+1..4 power from its copy of that client's squadmate (PortGame::OrderPower).
// Client: matches the host's ids to its pawns (by path, then by position for leftovers). Matched pawns are puppets:
//         AI off, 1-HP floor, the host's transform and health. Pawns the host doesn't have are hidden after a grace
//         period. Damage our weapons and wheel powers deal shows as a health drop since the last host value: that goes
//         to the host as a report.

#include <cstdint>
#include <string>
#include <unordered_map>
#include <unordered_set>
#include <vector>

#include "Network/PacketDefs.hpp"
#include "EngineBridge.hpp"
#include "Interpolation.hpp"

namespace ME3Coop {

class PortCombat {
public:
    static PortCombat& Get();
    void Initialize();
    void Tick();
    void OnSessionEnded();
    void RequestPower(int index, APawn* target = nullptr);   // client: Alt+1..4 (game thread); target: the game's own pick (ME2 wheel)
    // v0.21.15 (ME1 D4): host: the game's cast event named `pawn` casting `power` (PortCastFx's detour), for the start check
    void NoteCastStarted(APawn* pawn, const std::string& power);
    uint32_t NetIdOf(APawn* pawn);
    const std::vector<std::string>& MyPowers() const { return m_myPowers; }
    const std::string& LastPowerResult() const { return m_lastPowerResult; }
    struct Stats { int tracked = 0, unmatched = 0, orphaned = 0; uint32_t reportsSent = 0, reportsApplied = 0; };
    Stats GetStats() const { return m_stats; }
    void ProbeList();                          // "enemies": what the host sends / what we matched
    std::string NetHealthLine(APawn* pawn);    // ME1 v0.21.192: the pawn's id, the host's last health/shields for it, what we applied
    bool IsAuthorityPawn(APawn* pawn);         // a host-authoritative pawn (enemies, NPCs, unclaimed squadmates)
    APawn* PawnByNetId(uint32_t id) const;     // our pawn with that id (as last indexed), nullptr if none
    // ME1 v0.21.147 (automation item 1, PortStateNet): our pawns and their ids as last indexed (a client's matched copies carry the host's)
    const std::unordered_map<APawn*, uint32_t>& IdCache() const { return m_idCache; }
    // ME1 v0.21.181 (me1-qa 002198, PortStateNet): client: the host's maximum health of the host pawn our `pawn` copies, -1 if unknown
    float HostMaxHealth(APawn* pawn) const;
    // v0.21.130 (ME1 D2, the 25 Nov session's krogan desync): client: the host answered that it has no live enemy `id` (dead or gone;
    // v0.21.132: whether or not it was ever matched here); our hidden copy is shown again and killed here. True = killed.
    bool KillOrphan(uint32_t id);
    // v0.19.1 (WORKLIST_2026-10-20 R1.4) for PortCensus: host enemies with no pawn here for `minMs`, whether the host
    // still has one (and if it is dead), a stand-in taking a host id, and the spawner key of a pawn ("" = placed).
    struct Unmatched { uint32_t id; FVector pos; int32_t yaw; };
    std::vector<Unmatched> UnmatchedHostEnemies(double minMs) const;
    bool HostHas(uint32_t id, bool* dead) const;
    // v0.20.103 (8 Nov session problem 9): host: a client's game has our pawn `id` in play, but our streaming took its room out
    // of the snapshot (loaded, not shown here). Keeps that room shown, as a fight room, while the player is near it. Returns
    // false when we have no live pawn with that id in a loaded room (`what` says why), true with `what` naming it.
    bool KeepRoomOfClientEnemy(uint8_t slot, uint32_t id, double now, std::string& what);
    // v0.20.103: client: the ids of the pawns we hid because the host has no such pawn
    std::vector<uint32_t> HiddenOrphanIds() const;
    void AdoptNetId(APawn* pawn, uint32_t id) { m_idCache[pawn] = id; }
    // ME1 v0.21.2 (DECISIONS 2683d765 item 2): client: no damage reports until then (the host's Mako shots played on our copy for the
    // gunner; their damage is the host's). ME2 never calls it.
    void HoldReportsUntil(double ms) { if (ms > m_holdReportsUntilMs) m_holdReportsUntilMs = ms; }
    bool ReportsHeld() const { return EngineBridge::NowMs() < m_holdReportsUntilMs; }
    std::string FactoryKeyOf(APawn* pawn) const { auto it = m_factoryKey.find(pawn); return it == m_factoryKey.end() ? std::string() : it->second; }
    bool ClientActive() const { return m_clientActive; }
    // v0.19.22 (docs/LE2/WORKLIST_2026-10-31 items 1, 4): is a pawn hostile to the players? 1 yes, 0 no, -1 unknown. A game
    // that can tell registers it at start-up (ME2: BioPawn.IsHostile); with none, every pawn counts as hostile (as before).
    using HostileTest = int (*)(APawn* pawn);
    static void RegisterHostileTest(HostileTest test);

private:
    PortCombat() = default;
    std::unordered_map<uint32_t, APawn*> BuildLocalIndex();
    void HostTick(double now);
    void SendSnapshot(double now);
    void HandleDamageReport(uint8_t slot, const DamageReportPacket& p);
    void HandlePowerRequest(uint8_t slot, const PowerCastRequestPacket& p);
    void HandleSnapshot(const uint8_t* data, size_t size);
    void ClientTick(double now);
    void Unpuppet(const std::unordered_map<uint32_t, APawn*>& local);
    void RebindOrphans(std::unordered_map<uint32_t, APawn*>& local, double now);
    uint32_t TargetUnderCrosshair(FVector& at);
    void Hide(APawn* pawn, bool hide);
    bool Kill(APawn* victim, APawn* instigator, float amount);

    uint64_t m_epoch = 0;
    std::unordered_map<APawn*, uint32_t> m_idCache;
    // R1.4: spawner ids (ME3 item 19): a pawn an actor factory spawned is "factory path|class#n" on every machine
    void FactoryTick();
    std::unordered_map<APawn*, std::string> m_factoryKey;
    std::unordered_set<APawn*> m_rebindKeyLogged;   // v0.21.157 (ME2): factory-keyed pawns not matched by position (logged once)
    std::unordered_map<std::string, int> m_factoryOrdinal;         // "factory|class" -> pawns keyed so far
    std::unordered_map<UObject*, int32_t> m_factoryCount;          // factory -> SpawnedCount last looked at
    std::unordered_map<UObject*, int32_t> m_factoryActivations;    // v0.21.151: factory -> ActivateCount last looked at
    std::unordered_map<APawn*, double> m_firstSeenMs;              // a path id is cached once the pawn is 1 s old
    std::unordered_map<APawn*, FVector> m_firstSeenAt;             // v0.21.159: where it was then (a factory's pawn runs off its spawn point)
    std::unordered_map<APawn*, uint64_t> m_pawnName;               // v0.21.160: its object name when first seen (a new pawn at a freed address)
    void ForgetIfReused(APawn* pawn);
    std::unordered_map<UObject*, std::string> m_factoryLastBase;   // v0.21.159: a factory's last key base (its pawn class), for a missed search
    bool m_clientActive = false;
    double m_lastSnapshotMs = 0, m_lastReconcileMs = 0, m_firstSnapshotMs = 0;
    double m_holdReportsUntilMs = 0;   // ME1 v0.21.2: HoldReportsUntil
    uint32_t m_snapshotSeq = 0;
    Stats m_stats;
    struct PendingAIRestore { APawn* pawn; double atMs; uint64_t epoch; };
    std::vector<PendingAIRestore> m_aiRestores;   // host: puppets whose AI we woke for a power order
    // v0.21.15 (ME1 D4): host: a client's ordered power waits for the game's cast event; none in time: one retry with the AI on,
    // then the player is told it didn't start
    struct PendingCast { APawn* comp; uint8_t slot; Sdk::FNameRaw name; std::string label; APawn* target; double dueMs; bool retried; uint64_t epoch; };
    std::vector<PendingCast> m_pendingCasts;
    // v0.21.20 (001426: Damping started 2.3 s after the player was told it didn't): told-failed casts kept 10 s; a late start
    // sends the player a correction
    struct ToldFailed { APawn* comp; uint8_t slot; std::string label; double untilMs; };
    std::vector<ToldFailed> m_toldFailed;
    void PendingCastTick(double now);
#if ME_GAME == 1
    void WakeCopy(APawn* pawn);                   // v0.21.7 (D10): client: a copy the host shows active, woken here
    std::unordered_map<APawn*, int> m_wakeTries;
    int m_wakeLogs = 0;
    // v0.21.169 (me1-qa 002115): client: an asked power's own look waits for the host's yes (a refusal plays nothing)
    struct OwnCastWait { std::string power; APawn* lookAt; uint64_t epoch; double untilMs; };
    std::vector<OwnCastWait> m_ownWaits;
    std::unordered_map<std::string, double> m_lastOrderMs;   // v0.21.172: host: "<slot>|<power>" -> when its last order was accepted
    void PlayOwnOnYes(const std::string& power, bool success);
#endif

    struct RemoteEnemy {
        InterpolationBuffer interp;
        float health = -1, healthMax = -1, shields = -1, shieldsMax = -1;
        bool dead = false, ragdoll = false, hidden = false;   // hidden: v0.21.7 (the host's bHidden)
        double lastSeenMs = 0, unmatchedSince = 0;
        bool haveApplied = false, killedLocally = false;
        float appliedHealth = 0, appliedShields = 0;
        const void* appliedPawn = nullptr;   // v0.20.71 (ME1 QA's 000892): the pawn the applied values were set on
    };
    std::unordered_map<uint32_t, RemoteEnemy> m_remote;
    std::unordered_map<uint32_t, bool> m_lastWordAlive;   // v0.21.284: client: the host's last snapshot entry per id, alive (this world)
    std::unordered_set<uint32_t> m_aliveOrphanLogged;     // v0.21.284: logged once each
    std::unordered_set<APawn*> m_puppets;
    std::unordered_set<APawn*> m_hidden;
    std::unordered_set<APawn*> m_preHidden;                        // v0.21.156: of m_hidden, the ones already hidden by the game then
    std::unordered_map<uint32_t, double> m_orphanSince;
    // v0.19.22 (docs/LE2/WORKLIST_2026-10-31 items 1-4)
    std::unordered_set<uint32_t> m_everMatched;                    // client: ids the host has sent for a pawn of ours
    std::unordered_map<APawn*, double> m_hiddenHereMs;            // ME2 v0.21.126: client: a matched copy hidden here, shown on the host, since
    std::unordered_set<APawn*> m_keptLogged;                       // client: "not hidden: ..." logged once per pawn
    std::unordered_map<APawn*, std::pair<double, std::string>> m_keepCache;   // client: a keep verdict, rechecked after 2 s
    bool KeepVisible(APawn* pawn, uint32_t id, double missingMs, std::string& why);
    void KeepFightLevelsShown(double now);                         // host: rooms the players' squadmates fight in
    void LogLeftSnapshot(const std::unordered_map<uint32_t, APawn*>& index);
    void FillEntry(uint32_t id, APawn* pawn, EnemySnapshotEntry& e) const;
    void NoteDeaths(const std::unordered_map<uint32_t, APawn*>& index, double now);   // v0.21.198
    std::vector<UObject*> m_allPawns;                              // host: every BioPawn object of this world (GObjects)
    double m_allPawnsMs = 0, m_lastFightLevelMs = 0;
    struct LevelShows { int total = 0, inWindow = 0; double windowMs = 0; bool gaveUp = false; };
    std::unordered_map<std::string, LevelShows> m_fightLevelShows;
    // v0.19.24 (me2-qa's 000475: the host's streaming unloads the rooms at once): rooms the players fight in, kept every tick
    // v0.21.59: overrode/wantLoad/wantShow: the game's own wish the first time we kept the room against it, put back at the release
    struct FightRoom { UObject* level = nullptr; double neededMs = 0; std::string why; bool floor = false, goneLogged = false;
                       bool overrode = false, wantLoad = true, wantShow = true; };
    std::unordered_map<std::string, FightRoom> m_fightRooms;
    std::unordered_map<std::string, double> m_clientRooms;          // v0.20.103: rooms a client's game has our enemies in play in
    std::unordered_map<UObject*, uint32_t> m_allPawnIds;            // v0.20.103: m_allPawns' ids (rebuilt with the scan)
    void ScanAllPawns(double now);
    void KeepFightRooms(double now);
    std::unordered_map<APawn*, uint32_t> m_lastSent;                 // host: the pawns of the last snapshot
    std::unordered_set<APawn*> m_leftLogged;
    struct RecentDeath { EnemySnapshotEntry entry{}; double untilMs = 0; };
    std::unordered_map<uint32_t, RecentDeath> m_recentDeaths;        // host, v0.21.198: dead pawns that left the pawn list
    std::unordered_map<std::string, int> m_factoryByPoint;         // "factory|class" keyed by spawn point (first 3 logged)
    // maxAgeMs, notBeforeMs: v0.21.152 (a restart: 1 s, and first seen no earlier than the look before the activation was noticed)
    struct FactoryPending { int n = 0; double untilMs = 0; double maxAgeMs = 3000.0; double notBeforeMs = 0; };
    double m_factoryLookMs = 0;                                    // v0.21.152: the last FactoryTick's time
    std::unordered_map<UObject*, FactoryPending> m_factoryPending; // factory -> spawns not keyed yet (by spawn point)
    std::unordered_map<uint32_t, double> m_logMs;
    // v0.19.142 (ME2 QA 001047/001052 summed the logged reports only): every report sent (client) or applied (host) per enemy since
    // that enemy's last report line, which DueLog keeps to one per 5 s; a lethal report is always logged
    struct ReportSum { float health = 0, shields = 0; int count = 0; };
    std::unordered_map<uint32_t, ReportSum> m_reportSums;
    std::string TakeReportSum(uint32_t id, float dh, float ds);
    bool DueLog(uint32_t id);
    int m_rebinds = 0;
    int m_reuseLogs = 0;                                           // v0.21.160
    std::vector<std::string> m_myPowers;
    std::string m_lastPowerResult;
    double m_lastPowerListMs = 0;
};

} // namespace ME3Coop
