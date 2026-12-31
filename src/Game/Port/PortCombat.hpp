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
#if ME_GAME == 1
    void RequestMelee();   // the melee trial (E312-1): client: our squadmate strikes; the host's game does it on its copy
#endif
    uint32_t NetIdOf(APawn* pawn);
    const std::vector<std::string>& MyPowers() const { return m_myPowers; }
    const std::string& LastPowerResult() const { return m_lastPowerResult; }
    struct Stats { int tracked = 0, unmatched = 0, orphaned = 0; uint32_t reportsSent = 0, reportsApplied = 0; };
    Stats GetStats() const { return m_stats; }
    void ProbeList();                          // "enemies": what the host sends / what we matched
    std::string NetHealthLine(APawn* pawn);    // ME1 v0.21.192: the pawn's id, the host's last health/shields for it, what we applied
    std::vector<APawn*> LivingHostiles();      // client: our shown copies of the host's living enemies (PortRejoin)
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
#if ME_GAME == 2
    void OnLevelOp(UObject* op, bool after);   // v0.21.241 (F4062-1): client: a level's op that sets an enemy's shields or health is no hit of ours
#endif
    bool HostHas(uint32_t id, bool* dead) const;
    // v0.20.103 (8 Nov session problem 9): host: a client's game has our pawn `id` in play, but our streaming took its room out
    // of the snapshot (loaded, not shown here). Keeps that room shown, as a fight room, while the player is near it. Returns
    // false when we have no live pawn with that id in a loaded room (`what` says why), true with `what` naming it.
    bool KeepRoomOfClientEnemy(uint8_t slot, uint32_t id, double now, std::string& what);
    // v0.20.103: client: the ids of the pawns we hid because the host has no such pawn
    std::vector<uint32_t> HiddenOrphanIds() const;
    void AdoptNetId(APawn* pawn, uint32_t id) { m_idCache[pawn] = id; }
#if ME_GAME == 2
    // v0.21.269 (F4308-1): a joiner numbers a spawner's pawns from 0 whatever the host's spawner made before. A living pawn of ours from the
    // same spawner, unknown to the host for 2 s, takes the host's key (and so its id). Returns its name, "" when there is none
    std::string TakeHostKey(const std::string& hostKey, uint32_t id);
    // v0.21.269 (F4314-1): has the host a living pawn of this spawner that is missing here? 1 yes, 0 no, -1 not known (it made nothing here yet)
    int HostMissesFrom(UObject* factory) const;
#endif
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
    InterpMeter m_meterFight, m_meterRest;   // C1: client: hostile copies, the others; a line a minute
    double m_meterSinceMs = 0;
    void MeterTick(double now, int matched);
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
    struct RemoteEnemy;
#if ME_GAME == 2
    struct OpBefore { uint32_t id; APawn* pawn; float health, shields; };
    std::vector<OpBefore> m_opBefore;   // v0.21.241 (OnLevelOp): the copies' numbers before a level's op that sets them
#endif
#if ME_GAME == 1
    void WakeCopy(APawn* pawn);                   // v0.21.7 (D10): client: a copy the host shows active, woken here
    std::unordered_map<APawn*, int> m_wakeTries;
    std::unordered_map<APawn*, double> m_activeHereMs;   // v0.21.360: when a copy was last seen active here
    std::unordered_set<APawn*> m_leftShown;   // v0.21.360 (KeepHidden): logged once
    void KeepAIOff(APawn* pawn, double now);      // v0.21.345 (E4018-1): client: a copy the game gave its own AI back
    struct AIBack { double sinceMs = 0, nextMs = 0; int times = 0; };
    std::unordered_map<APawn*, AIBack> m_aiBack;
    int m_aiBackLogs = 0;
    void BringMeshBack(APawn* pawn, double now);  // v0.21.339 (E3963-1): client: a copy whose mesh lies far from it
    struct MeshBack { double farSinceMs = 0, startMs = 0, nearSinceMs = 0; int tries = 0; std::vector<std::pair<void*, bool>> flags; };
    std::unordered_map<APawn*, MeshBack> m_meshBack;
    void OutOfStasis(APawn* pawn, double now);    // v0.21.339 (E3963-1): client: a copy the game put to sleep here, moved or with its mesh far off
    struct StasisSeen { double sinceMs = 0; float at[3] = { 0, 0, 0 }; int tries = 0; };
    std::unordered_map<APawn*, StasisSeen> m_stasis;
    int m_wakeLogs = 0;
    // v0.21.169 (me1-qa 002115): client: an asked power's own look waits for the host's yes (a refusal plays nothing)
    struct OwnCastWait { std::string power; APawn* lookAt; uint64_t epoch; double untilMs; };
    std::vector<OwnCastWait> m_ownWaits;
    std::unordered_map<std::string, double> m_lastOrderMs;   // v0.21.172: host: "<slot>|<power>" -> when its last order was accepted
    void PlayOwnOnYes(const std::string& power, bool success);
#endif

    void KeepSide(APawn* pawn, RemoteEnemy& r, double now);   // v0.21.347 (E4025-1): client: hostile on the host, not here; ME2 v0.21.247
    int m_sideLogs = 0;
#if ME_GAME == 2
    void DropProtection(APawn* pawn, RemoteEnemy& r, double now);   // v0.21.248 (F4127-1): client: plot protected here, not on the host
#endif
    void KeepFloor(APawn* pawn);   // v0.21.348 (E4031-1), ME2 v0.21.239: client: the 1-health floor of a copy the host has alive
    void KeepHidden(APawn* pawn, RemoteEnemy& r, double now);   // v0.21.350 (E4054-1): client: an enemy asleep and hidden on the host, shown here; ME2 v0.21.240
    struct RemoteEnemy {
        InterpolationBuffer interp;
        float health = -1, healthMax = -1, shields = -1, shieldsMax = -1;
        bool min1 = false;                                    // ME1 v0.21.330: EnemyFlags::Min1Health
        bool hostile = false;                                 // ME1 v0.21.347: EnemyFlags::Hostile
        bool plotProtected = false;                           // ME2 v0.21.248: EnemyFlags::PlotProtected
        double guardCheckMs = 0, guardedMs = 0; int guardTries = 0;   // ME2 v0.21.248 (DropProtection)
        double sideCheckMs = 0, sideOffMs = 0; int sideTries = 0;   // ME1 v0.21.347 (KeepSide)
        double shownHereMs = 0; int hideTries = 0;   // ME1 v0.21.350 (KeepHidden); ME2 v0.21.240
        const void* foughtPawn = nullptr; bool fought = false; double foughtAskMs = 0;   // ME2 v0.21.240 (KeepHidden): our copy was an enemy while shown
        bool dead = false, ragdoll = false, hidden = false;   // hidden: v0.21.7 (the host's bHidden)
        double lastSeenMs = 0, unmatchedSince = 0;
        bool haveApplied = false, killedLocally = false;
        bool deathPowerTried = false;   // v0.21.237 (ME2): our copy was sent into its death power once
        bool shownAlive = false;        // v0.21.238 (ME2): shown on the host when it last said it alive
        double downHereMs = 0; int downTries = 0;   // ME2 v0.21.210: when we laid this squadmate's copy down (DownSquadCopy)
        double sleepSinceMs = 0, sleptDeadMs = 0; int wakeTries = 0; FVector sleepAt{}; const void* sleepPawn = nullptr;   // ME2 v0.21.228 (WakeSleeper)
        float appliedHealth = 0, appliedShields = 0;
#if ME_GAME == 2
        float rawHealth = -1, rawShields = -1;   // v0.21.282: RawVitals right after the last write
        float rawLow = -1, rawLast = -1, healPerMs = 0; double rawMs = 0;   // v0.21.283 (F74-1): since then the lowest and the newest; what it heals here
#endif
#if ME_GAME == 1
        float hitLow = -1;   // v0.21.388 (F74-1): the lowest health a hit of ours left the copy with since the last write
#endif
        // ME1 v0.21.383 (G6), ME2 v0.21.282: damage we reported that the host's numbers don't show yet; each part ends when they fall by it, or after 700 ms
        struct Owed { double ms; float health, shields; float all = 0; };   // all: health + shields as reported (ME2, for the log)
        std::vector<Owed> owed;
        const void* appliedPawn = nullptr;   // v0.20.71 (ME1 QA's 000892): the pawn the applied values were set on
    };
    std::unordered_map<uint32_t, RemoteEnemy> m_remote;
    std::unordered_map<uint32_t, bool> m_lastWordAlive;   // v0.21.284: client: the host's last snapshot entry per id, alive (this world)
    std::unordered_set<uint32_t> m_aliveOrphanLogged;     // v0.21.284: logged once each
    std::unordered_set<APawn*> m_puppets;
    // ME1 v0.21.341 (E3994-1): client: the host's pawns kept still here from our load until the mirror takes them; those whose floor was off
    std::unordered_set<APawn*> m_early, m_earlyFloor;
    void HoldEarly(const std::unordered_map<uint32_t, APawn*>& local, double now);
    void EndEarlyHold(const std::unordered_map<uint32_t, APawn*>& local, const char* why);
public:
#if ME_GAME == 1
    void HoldRoom(const std::string& pkg, const std::string& why, double now);   // v0.21.383: host: this level stays shown while this is called, and 20 s after
#endif
#if ME_GAME == 1
    void NoteHitLow(APawn* pawn, uint32_t id, float health);   // v0.21.388 (F74-1): client: our hit just left this copy with this health
#endif
    void ReconcileSoon() { m_reconcileSoon = true; }   // ME1 v0.21.383: client: a hit landed on a copy here: measured and reported within 30 ms
private:
    bool m_reconcileSoon = false;
    double m_lastRebindMs = 0;
public:
    bool ReviveIfDeadOnlyHere(APawn* pawn, const char* when, bool instant);   // ME1 v0.21.341: client: true if it was dead here only and is up again
private:
    std::unordered_map<const void*, bool> m_hostMin1;   // ME1 v0.21.330: client: our copies' behaviors, and the host's IsMin1Health for each
public:
    bool HostSaysDead(APawn* pawn);   // ME1 v0.21.331: client: the host's last snapshot has this pawn dead or down
    std::string CopyState(APawn* pawn);   // ME1 v0.21.337 (probe pawnstate): whether we hid this pawn, and what the host last said of it
    // ME1 v0.21.330: client: the host's IsMin1Health for this behavior; false when it is none of our copies'
    bool HostMin1Health(const void* behavior, bool& value) const {
        auto it = m_hostMin1.find(behavior);
        if (it == m_hostMin1.end()) return false;
        value = it->second;
        return true;
    }
private:
    std::unordered_set<APawn*> m_hidden;
    std::unordered_set<APawn*> m_preHidden;                        // v0.21.156: of m_hidden, the ones already hidden by the game then
    std::unordered_map<uint32_t, double> m_orphanSince;
    // v0.19.22 (docs/LE2/WORKLIST_2026-10-31 items 1-4)
    std::unordered_set<uint32_t> m_everMatched;                    // client: ids the host has sent for a pawn of ours
    std::unordered_map<APawn*, double> m_hiddenHereMs;            // ME2 v0.21.126: client: a matched copy hidden here, shown on the host, since
    std::unordered_set<uint32_t> m_hostShown;                      // ME2 v0.21.225: client: ids the host has sent shown in this world
    std::unordered_map<APawn*, double> m_shownHereMs;             // ME2 v0.21.225: client: a copy shown here, never shown on the host, since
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
                       bool overrode = false, wantLoad = true, wantShow = true;
                       bool held = false; };   // v0.21.384 (ME1): HoldRoom's: left shown at the release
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
