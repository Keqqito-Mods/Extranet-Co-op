#pragma once
// CombatSync: the host-authoritative combat model (roadmap items 1 and 2).
//
// Host
//   * Every 100 ms, snapshots every non-party pawn in the mission (enemies and NPCs):
//     NetID (hash of its full object path), transform, health, shields, dead flag.
//   * Applies DamageReports from clients to its own copies (so kills, XP, Kismet
//     death events and squad reactions all happen in the one authoritative world).
//   * Executes PowerCastRequests by ordering the requesting player's companion to use the
//     power through the game's own squad-order system (BioPlayerController.SquadOrderUsePower)
//     - real time, no power wheel, no time dilation.
//
// Client
//   * Matches host NetIDs to its local pawns. Matched pawns become puppets: AI disabled,
//     interpolated transform, health/shields forced to the host's values, and a 1-HP floor so
//     they can only die when the host says so. Local pawns the host doesn't have are hidden.
//   * Detects damage its own weapons/powers dealt (local health drop since the last host
//     value it applied) and reports it to the host. This needs no weapon hooks, so it works
//     for any gun or power.
//   * Requests powers (overlay buttons / Alt+1..Alt+4) aimed at the enemy under the crosshair.

#include <cstdint>
#include <string>
#include <unordered_map>
#include <unordered_set>
#include <vector>

#include "Network/PacketDefs.hpp"
#include "EngineBridge.hpp"
#include "Interpolation.hpp"

namespace ME3Coop {

class CombatSync {
    friend class HotbarSync;   // v0.17.0: UsablePowersOf
    friend class BodyProbe;    // v0.18.111: face nearest (BuildLocalIndex)
    friend class StateReport;  // v0.21.23: the state net's enemies (BuildLocalIndex)
    friend class RecipeSteps;  // v0.21.24: `goto/shoot nearest` (BuildLocalIndex)
public:
    static CombatSync& Get();
    void Initialize();

    void Tick();                                     // game thread
    void OnPlayerJoined(uint8_t slot);               // host
    void OnLocalFireInput(bool started, uint8_t fireMode);   // game thread, from the PE hook

    // Client: request power `index` from the host's list (queued from the overlay/hotkeys).
    void RequestPower(int index);
    bool CastOwnPower(const Sdk::FNameRaw& power, const std::string& label, const char* why);   // v0.7.1: wheel-equivalent cast

    bool IsLocalFiring() const { return m_localFiring; }

    struct Stats {
        int tracked = 0, unmatched = 0, orphaned = 0;
        int liveEnemies = 0, squadmates = 0;   // v0.21.82: of tracked (client), live non-squad pawns and host-run squadmates
        uint32_t reportsSent = 0, reportsApplied = 0;
    };
    Stats GetStats() const { return m_stats; }
    const std::vector<std::string>& MyPowers() const { return m_myPowers; }
    static bool IsFriendly(APawn* pawn);       // a squadmate (SFXPawn_Henchman)
    bool IsOnlyOurs(APawn* pawn) const { return m_hidden.count(pawn) != 0; }   // v0.21.179: client: hidden, the host has no such enemy
    const std::string& LastPowerResult() const { return m_lastPowerResult; }

public:
    uint32_t NetIdOf(APawn* pawn);               // also used by CoopHud pings (v0.6.0)
    void ProbeCopyWatch(const std::string& args);   // v0.21.275 (F2-14): client: "[seconds 30]"
    void ToggleIdLog();                          // v0.7.0 probe (enemyids): log each new enemy's id key
    // v0.8.0 item 24 (client): damage our copies take near this spot for `ms` is the host's (a replayed
    // combo): drop those reports. PawnByNetId: our copy of a host enemy (nullptr if none).
    void DropReportsNear(uint32_t targetId, const FVector& at, double ms);
    APawn* PawnByNetId(uint32_t id);
    // v0.17.0 (P3.3): host enemies' ShotCount since the last snapshot (EnemyFire); a client's copy (or stand-in) by id.
    APawn* CopyOrStandIn(uint32_t id, const std::unordered_map<uint32_t, APawn*>& index);
    void AdoptNetId(APawn* pawn, uint32_t id) { m_idCache[pawn] = id; }   // v0.8.0 item 30: a stand-in takes the host's id
    // v0.18.43 (WORKLIST_2026-10-31 H10): our own live pawn of class `cls` from `spawner` whose id the host doesn't have (for
    // 1 s at least), nearest `closeTo`; and our pawn taking a host enemy's id (it shows again at the next reconcile)
    APawn* OwnOrphanFrom(UObject* spawner, const std::string& cls, const FVector& closeTo, float* dist, uint32_t* ownId);
    void AdoptOrphan(APawn* pawn, uint32_t hostId);
    void RestoreDamageScale();                   // v0.6.0: session end, the game's own AI damage multiplier back
    // v0.15.0 (EnemyCensus, client): host enemies with no local pawn for at least minMs, and the host's view of one id.
    struct UnmatchedHostEnemy { uint32_t id = 0; FVector pos; int32_t yaw = 0; double sinceMs = 0; };
    std::vector<UnmatchedHostEnemy> UnmatchedHostEnemies(double minMs) const;
    std::vector<FVector> LivingHostiles();                   // v0.21.275 (D34): client: where our copies of the host's living enemies are
    bool ClientActive() const { return m_clientActive; }     // enemies are mirrored right now (same map, settled)
    bool HostHas(uint32_t id, bool* dead = nullptr) const;   // the host reported it in the last 1.5 s
    // v0.18.4 (WORKLIST_2026-10-20d S8, X14): the host's last health / max health for an enemy id (false: none yet).
    bool HostVitals(uint32_t id, float& health, float& healthMax) const;
    // v0.18.6 (WORKLIST_2026-10-21 T7.5, d14): client, game thread (ProcessEvent hook, before the HUD event runs): the target
    // bar of a host enemy shows the host's health and shields, not our copy's (which our own shots move first).
    bool OnHudTarget(void* parms);               // false: swallow the native's call (v0.18.10 B2: we show our own target)
    void OnHudResistances(UObject* hud, void* parms);   // v0.18.11 (F4): the native's own bar update gets the host's numbers

private:
    CombatSync() = default;

    // Shared
    bool IsAuthorityPawn(APawn* pawn);       // non-party BioPawn
    std::unordered_map<uint32_t, APawn*> BuildLocalIndex();
    bool FactoryKey(APawn* pawn, std::string& key);   // v0.7.0: spawner-based identity (item 19)
    void RebindOrphans(std::unordered_map<uint32_t, APawn*>& local, double now);   // client fallback
    std::unordered_set<uint32_t> m_rebindClassLogged;   // v0.21.143: pairs refused for their class, logged once
    int m_rebindClassLogs = 0;

    // Host
    void HostTick(double now);
    void SendSnapshot(double now);
    void SendMoves(double now);                              // v0.21.198 (C1)
    void SendEntries(const std::vector<EnemySnapshotEntry>& entries, double now);
    std::unordered_map<uint32_t, EnemySnapshotEntry> m_sentEntries;   // the last snapshot's, by id
    double m_lastMovesMs = 0;
    // v0.6.0 enemy scaling (host): each hostile enemy's max health once; the AI damage multiplier.
    void ScaleEnemyHealth(APawn* pawn);
    void ApplyDamageScale();
    std::unordered_set<APawn*> m_scaledEnemies;           // cleared per world
    uint64_t m_scaleEpoch = 0;
    float m_aiScaleBase = 0.0f, m_aiScaleWritten = 0.0f;   // OutAIDamageScale (a bonus, may be negative)
    bool m_aiHaveBase = false, m_aiHaveWritten = false;
    int m_scaleLogs = 0;
    void SendPowerLists(bool force);
    std::vector<std::string> PowersOf(APawn* pawn, std::vector<Sdk::FNameRaw>* names = nullptr);
    std::vector<std::string> UsablePowersOf(APawn* pawn, std::vector<Sdk::FNameRaw>* names = nullptr);   // without passives
    void HandleDamageReport(uint8_t slot, const DamageReportPacket& p);
    void HandlePowerRequest(uint8_t slot, const PowerCastRequestPacket& p);
    void HandleFireState(uint8_t slot, const WeaponFireStatePacket& p);

    // Client
    void ClientTick(double now);
    void HandleSnapshot(const uint8_t* data, size_t size);
    uint32_t PickTargetUnderCrosshair(FVector& outLoc);

    uint64_t m_epoch = 0;
    std::unordered_map<APawn*, uint32_t> m_idCache;       // pointer -> NetID, cleared per world
    std::unordered_map<std::string, int> m_factorySeen;   // v0.7.0: factory|class|point -> pawns seen, per world
    bool m_idLog = false;
    int m_rebinds = 0;
    int m_ragdollLogs = 0;                                 // v0.7.0 item 20
    double m_lastSnapshotMs = 0, m_lastPowerListMs = 0, m_lastReconcileMs = 0;
    uint32_t m_snapshotSeq = 0;
    Stats m_stats;

    // Host
    std::vector<std::string> m_sentPowerLists[kMaxPlayers];
    struct PendingAIRestore { APawn* pawn; double atMs; uint64_t epoch; };
    std::vector<PendingAIRestore> m_aiRestores;
    // v0.18.6 (WORKLIST_2026-10-21 T7.1): a client's cast must start custom action 132 on our copy within 1 s
    struct CastCheck { APawn* pawn; int32_t trigger; double atMs; std::string what; uint64_t epoch; };
    std::vector<CastCheck> m_castChecks;
    // v0.18.84 (6 Nov session, problem 4: of three Singularities a co-op player cast at 21:23, the host showed only the first;
    // all three started custom action 132, only the first lifted anyone): the field of a co-op cast is watched on the host
    // through the power's m_fSingularityTimer (counts up while the field lives, reset when one spawns). The game turns a
    // henchman's field off as soon as any SFXPawn_Player is inside it (TickCustomAction), so its end logs how far the host's
    // Shepard was.
    struct FieldWatch { APawn* caster; UObject* power; float t0; float last; double lastChangeMs; double untilMs; bool started; std::string what; uint64_t epoch; };
    std::vector<FieldWatch> m_fieldWatches;
    void FieldWatchTick(double now);
    // v0.18.6 (T7.5): host: each enemy's custom action trigger (its damage reactions go to the clients); client: the HUD
    // target's net id (looked up when the target changes)
    std::unordered_map<uint32_t, int32_t> m_reactTrigger;
    std::unordered_map<uint32_t, double> m_reactSentMs;
    std::unordered_map<APawn*, double> m_reactRequestMs;   // host: RequestReaction for a client's hit
    UObject* m_hudPawn = nullptr;
    uint32_t m_hudId = 0;
    int m_hudLogs = 0, m_reactLogs = 0, m_resistLogs = 0;
    int m_resistQuiet = 0;                       // v0.18.17 (M9.3): bar corrections not logged since the last summary
    double m_resistSumMs = 0;
    void HandleEnemyReaction(const EnemyReactionPacket& p);
    // v0.18.10 (WORKLIST_2026-10-23 B2): client: the enemy the squadmate we play aims at, shown in the HUD's target bar with
    // the host's numbers (the native target comes from the player selection, empty for a possessed squadmate)
    void HudTargetTick(double now, const std::unordered_map<uint32_t, APawn*>& local);
public:
    void ProbeHudTarget(const std::string& arg);   // hudtarget [nearest|off]: show the nearest host enemy's bar for 10 s
    // v0.18.12 (WORKLIST_2026-10-23c G2): hudtrace [seconds]: every native UpdateTargetStatusDisplay / UpdateResistanceDisplay
    // call with its values and the HUD's m_pCurrentTarget, and each change of that target, host or client (plus a functrace
    // of the HUD handler's other events), to compare the host's own bar with the client's
    void ProbeHudTrace(const std::string& arg);
    // v0.21.67 (V2165-1, me3-qa 002538: the host's 'Webbing / Armor' bar, full, stayed up after the client burnt the web): if
    // our HUD's target or the player selection's target is this actor (a placeable destroyed on another player's word), both
    // are cleared and the bar hidden. Logs what it found under `why`. Returns whether either held it.
    bool DropHudTargetOf(UObject* actor, const char* why);
private:
    double m_hudTraceUntilMs = 0;
    int m_hudTraceLines = 0, m_hudTraceOurs = 0;
    UObject* m_hudTraceTarget = nullptr;
    int m_hudKeptLogs = 0;                                 // v0.18.12 (G2): "the native cleared the HUD's target" lines
    uint32_t m_hudReplaced = 0;                            // v0.18.13 (J4): the game's empty bar updates we answered with ours
    bool m_hudReplacedLogged = false;
    double m_hudReplacedMs = 0.0;                          // v0.18.14 (K3.2): the time those answers took
    void HudTraceCall(const char* fn, const uint8_t* resist, const uint8_t* info);
    void HudTraceTick(double now);
    double m_aimForcedUntilMs = 0;
    void ShowHudTarget(APawn* pawn, uint32_t id);
    void ClearHudTarget(const char* why);
    UObject* HudHandler();
    APawn* m_aimPawn = nullptr;
    uint32_t m_aimId = 0;
    double m_aimSeenMs = 0, m_aimTickMs = 0, m_hudScanMs = 0;
    UObject* m_hudHandler = nullptr;
    bool m_hudOurs = false, m_hudSelfCall = false;
    std::unordered_map<UObject*, std::string> m_hudNames;   // GetActorGameName per pawn (cleared per world)
    std::unordered_map<uint32_t, double> m_hitMs;           // when we last reported damage on an enemy (the bar lingers)
    int m_aimLogs = 0;

    // Client
    struct RemoteEnemy {
        InterpolationBuffer interp;
        float health = -1, healthMax = -1, shields = -1, shieldsMax = -1;
        bool dead = false;
        uint32_t lastSnapshotSeq = 0;
        double lastSeenMs = 0;
        // reconciliation
        bool haveApplied = false;
        float appliedHealth = 0, appliedShields = 0;
        struct Owed { double ms; float health, shields; };
        std::vector<Owed> owed;                          // v0.21.273 (F2-14): what we reported and the host's numbers don't show yet
        bool killedLocally = false;
        double unmatchedSince = 0;                       // v0.7.0: no local pawn with this id
        bool ragdoll = false;                            // v0.7.0 item 20: host enemy is in PHYS_RigidBody
        bool hidden = false;                             // v0.21.139: hidden on the host (EnemyFlags::Hidden)
        bool crouched = false;                           // v0.21.212: crouched on the host (kEnemyCrouched)
        bool hostile = false;                            // v0.21.274: hostile to the host's Shepard (EnemyFlags::Hostile)
        double teamNextMs = 0;                           // v0.21.274: when our copy's team is looked at again
        double crouchOffMs = 0, crouchTryMs = 0;         // since when our copy's crouch differs; the next try
        double hiddenHereMs = 0;                         // v0.21.139: since when ours is hidden while the host's is shown
        bool ragdolledByUs = false;                      // we called InitRagdoll on our copy to match
        double refusedSinceMs = 0;                       // v0.21.204: since when our copy is refused the host's spot
        float fxHealth = -1, fxShields = -1;             // v0.18.8b (22c C1): the host's numbers when we last played a hit
        double hitFxMs = 0;
    };
    void PlayHostHit(APawn* pawn, RemoteEnemy& r, double now);   // v0.18.8b (22c C1)
    int m_hitFxLogs = 0;
    // v0.21.212 (protocol 466): EnemySnapshotEntry.flags bit 6, which only ME3 sends
    static constexpr uint8_t kEnemyCrouched = 1 << 6;
    static_assert((kEnemyCrouched & (EnemyFlags::Dead | EnemyFlags::Hidden | EnemyFlags::Ragdoll | EnemyFlags::Min1Health | EnemyFlags::Hostile |
                                     EnemyFlags::PlotProtected)) == 0, "a bit of its own");
    void CopyCrouch(uint32_t id, APawn* pawn, RemoteEnemy& r, double now);
    void CopyTeam(uint32_t id, APawn* pawn, RemoteEnemy& r, double now);   // v0.21.274 (E659-1)
    int m_copyCrouchLogs = 0;
    double m_copyWatchUntilMs = 0;                   // v0.21.275
    int m_copyWatchLines = 0;
    std::unordered_map<uint32_t, std::pair<float, float>> m_copyWatch;   // last logged health, shields by id
    // v0.21.204: a copy refused the host's spot for 1 s, more than 100 units off, is put there
    void CopyMoveRefused(uint32_t id, APawn* pawn, RemoteEnemy& r, const FVector& want, bool moved, double now);
    int m_refusedLogs = 0;
    std::unordered_map<uint32_t, RemoteEnemy> m_remote;
    std::unordered_map<uint32_t, int32_t> m_enemyShotCount;   // v0.17.0 (P3.3, host): last ShotCount per enemy id
    uint32_t m_latestSnapshotSeq = 0;
    double m_firstSnapshotMs = 0;
    InterpMeter m_c1;                                     // v0.21.197 (C1, measuring only)
    std::unordered_set<uint32_t> m_c1Ids;
    double m_c1SinceMs = 0;
    std::unordered_set<APawn*> m_puppets;                 // AI disabled + Min1Health
    std::unordered_set<APawn*> m_hidden;                  // orphans
    std::unordered_map<APawn*, uint32_t> m_targetSave;    // v0.18.0 (P3.2): hidden orphans' selection flags, restored when shown
    void SetTargetableHere(APawn* pawn, bool on);
    int m_hiddenCollideLogs = 0;   // v0.18.22 (S12.3)
    int m_shownLogs = 0;           // v0.21.139 (003650)
    // v0.21.152 (me3-qa 003815, log only): host: an enemy of ours hidden for 5 s and more, and when it shows after all
    struct HiddenHere { double sinceMs = 0; bool logged = false; };
    std::unordered_map<uint32_t, HiddenHere> m_hostHidden;
    uint64_t m_hostHiddenEpoch = 0;
    int m_hostHiddenLogs = 0;
    void WatchHostHidden(uint32_t id, APawn* pawn, bool hidden);
    int m_goneKillLogs = 0;        // v0.18.53 (D5)
    std::unordered_map<uint32_t, double> m_dmgLogMs;      // v0.18.0 (P3.3): one damage line per enemy per 5 s
    bool DamageLogDue(uint32_t id);
    std::unordered_map<uint32_t, double> m_orphanSince;
    std::vector<std::string> m_myPowers;
    std::string m_lastPowerResult;
    bool m_localFiring = false;
    bool m_clientActive = false;                          // v0.15.0
    bool m_remoteFiring[kMaxPlayers] = {};

    // v0.7.0 item 20 (client): our own power casts are re-cast by the host from its copy of our
    // squadmate. Until the host answers, our damage reports near the target are held: dropped if the
    // host cast it (its own cast does the damage), sent if it refused.
    struct PendingCast {
        std::string power;
        uint32_t targetId = 0;
        FVector at;
        double untilMs = 0;
        int result = -1;                                  // -1 waiting, 0 refused, 1 cast by the host
        std::unordered_map<uint32_t, DamageReportPacket> held;
    };
    std::vector<PendingCast> m_casts;
    APawn* m_castWatchPawn = nullptr;
    int m_lastCustomAction = 0;
    // v0.18.12 (G3): did a cast through CastOwnPower start custom action 132 with its power? (logged within 1.5 s)
    std::string m_castCheckLabel;
    int32_t m_castCheckId = 0;
    double m_castCheckUntilMs = 0;
    // v0.18.13 (WORKLIST_2026-10-24 J3: the first co-op Barrier after a claim "NOT started", the next one started): a cast is
    // also the pawn's ReplicatedCustomActionInfo.TriggerCounter moving with custom action 132 (a cast that starts and ends
    // between two ticks: Barrier's first half has no cast animation), and a refused one is tried once more
    int32_t m_lastCastTrigger = 0;
    Sdk::FNameRaw m_castCheckPower{};
    std::string m_castCheckWhy;
    bool m_castCheckRetried = false;
    int32_t m_castCheckState = 0;                         // the power's saved state before the cast (buffs: 1 = armour on)
    void CastStartCheck(double now, int currentPower);
public:
    // v0.18.103 (6 Nov session report problem 10): what each power of the squadmate we play says at a press with the power
    // wheel open (enabled, player ordered, cooldown, CanUsePower on the target) and the power manager's shared/forced cooldown
    void LogWheelPress(APawn* me, UObject* target, const char* what);
private:
    int m_wheelPressLogs = 0;
    void FlagPlayerOrdered(APawn* me);
    void PowerCastWatch(double now);
    bool HoldReport(uint32_t id, APawn* pawn, const DamageReportPacket& rep, double now);
    void FlushCast(PendingCast& c, const char* why);
    void OnPowerResult(const PowerCastResultPacket& p);
};

} // namespace ME3Coop
