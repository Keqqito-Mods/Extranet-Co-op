#pragma once
// PuppetFx: other players' combat visuals on puppets (v0.7.0, roadmap stage 2 item 16).
//
// Firing (first step): each game watches the pawn its player controls (host: Shepard; client: the
// possessed squadmate) for Pawn.ShotCount increments and sends ShotFired {shots, last hit location
// (Pawn.FlashLocation)} at most every 50 ms. Receivers replay each shot on their puppet of that player
// with BioPawn.FlashLocationUpdated(weapon, hit, bViaReplication = true), the path UE3 uses for a
// remote shooter: SFXWeapon.WeaponFired -> PlayFireEffects (muzzle flash, sound, tracer) and
// CalcRemoteImpactEffects (impact). Pawn.FlashLocation / FlashCount are set first so the anim tree's
// BioAnimNodeBlendByFireSequence plays the recoil. No projectile, no damage: damage stays with the
// host (DamageReport). Game thread only.

#include <cstdint>
#include <string>
#include <unordered_map>
#include <vector>

#include "Network/PacketDefs.hpp"
#include "EngineBridge.hpp"

namespace ME3Coop {

class PuppetFx {
public:
    static PuppetFx& Get();
    void Initialize();
    void Tick();
    void OnSessionEnded();

    // Probe (single player or session): log our own pawn's shots; replay shots on a tagged pawn.
    void ToggleShotWatch();
    void ProbeFire(const std::string& args);           // "<tag> [shots]"
    void ProbeAimPose(const std::string& args);        // "<tag> <0|1>": SFXWeapon.SetZoomed on its weapon
    void ProbeAimOffset(const std::string& args);      // "<tag> <x> <y>": hold BioPawn.UpdateAimOffset for 5 s
    void ProbeAimScale(const std::string& args);       // "<degrees>": the angle that maps to aim offset 1.0
    void ProbeReload(const std::string& args);         // "<tag>": BioPawn.ReloadWeapon on it
    void ProbeLookAt(const std::string& args);         // "<tag> [still|restore]": log (or change) its head look-at module (v0.10.0)
    void ProbeCover(const std::string& args);          // "<tag> <type 0-2|off> [action] [seconds 5]": hold a cover pose, then restore (v0.10.1)
    void ProbeCoverInfo(const std::string& args);      // "<tag> [seconds 10]": log its cover state and cover anim nodes when they change (v0.10.2)
    double LastOwnShotMs() const { return m_lastSendMs; }   // v0.21.275 (D34)

private:
    PuppetFx() = default;
    void HandleShot(uint8_t fromSlot, const ShotFiredPacket& p);
    // v0.21.233 (C2): the enemy one of our shots landed at (within 100 units) and where on it; a received shot on our own copy of its target
    APawn* ShotTarget(const APawn* shooter, const FVector& hit);
    FVector ShownHit(const ShotFiredPacket& p);
    uint32_t m_ownTargetId = 0;
    FVector m_ownRel;
    int m_shotsMoved = 0, m_shotsNoTarget = 0, m_shotsTooFar = 0;
    bool PlayShot(APawn* pawn, const FVector& hit, const char* why);
    void BeamTo(APawn* pawn, UObject* weapon, const FVector& hit);   // v0.21.11 (A3): a replayed flamethrower/beam reaches the hit
    int m_beamLogs = 0;
    APawn* LocalShooter() const;
    APawn* FindTagged(const std::string& tag);
    bool SetZoomedOn(APawn* pawn, bool zoomed);
    bool AimOffsetOn(APawn* pawn, float x, float y, float dt);
    bool ReloadOn(APawn* pawn, const char* why);
    void QuietWeapon(APawn* pawn);   // v0.21.214 (E4416-1): a copy's own weapon: no trigger held, magazine never empty
    int m_quietLogs = 0;
    // v0.21.215: the copies' guns whose bWeaponCanBeReloaded is off; back on 0.5 s after the last QuietWeapon, or at once when we drive the pawn
    struct QuietGun { APawn* pawn = nullptr; double lastMs = 0; };
    std::unordered_map<UObject*, QuietGun> m_quietGuns;
    void QuietGunsTick(double now);
    void HiddenGunFxTick(double now);        // v0.21.230 (E4506-1)
    double m_gunFxNextMs = 0;
    UObject* m_gunFxEnded = nullptr;
    int m_gunFxLogs = 0;
    int m_reloadLogs = 0;
    bool m_guardOff = false;           // probe copyguard off: no QuietWeapon at all
    APawn* m_jamPawn = nullptr;        // probe copyjam
    bool m_jamRaw = false;
    double m_jamUntilMs = 0;
    int m_jamTicks = 0;
    void JamTick(double now);
public:
    void ProbeCopyJam(const std::string& args);
    void ProbeCopyGuard(const std::string& args);   // v0.21.217: "on|off", for this run of the game
private:
    void EndReloadSoon(APawn* pawn, double inMs);   // v0.7.1: BioPawn.EndCustomAction if still reloading then
    void ReloadEndTick();
    struct ReloadEnd { APawn* pawn; double atMs; uint64_t epoch; };
    std::vector<ReloadEnd> m_reloadEnds;
    // v0.18.45 (000563): weapons whose damage we suppress while they replay shots; the hit is processed later (the game's
    // SFXPreAsyncWorkTicker, shotgun pellets by timer), so the flag stays on until 1.5 s after the last replayed shot
    struct Suppressed { APawn* pawn = nullptr; double lastMs = 0; uint32_t wasBits = 0; };   // v0.18.48: which of the two flags were already set
    std::unordered_map<UObject*, Suppressed> m_suppressed;
    int m_suppressLogs = 0;
    // v0.18.46 (000571: the shotgun shake of the client's Shepard copy at the start of each of its own bursts): Shepard's
    // shots here that we didn't replay
    std::unordered_map<APawn*, double> m_replayMs;              // our last replayed shot on each pawn
    APawn* m_shepWatch = nullptr;
    int32_t m_shepCount = 0;
    bool m_shepHave = false;
    int m_shepLogs = 0;
    void ShepardShotTick(double now);
    void SuppressTick(double now, bool newWorld);
    void AimTick(APawn* me);
    // v0.18.4 (WORKLIST_2026-10-20d S8, X11 "screen shake is back"): client: a new shake on our camera is logged with
    // what we replayed just before it (other players' shots, host enemies' shots), to find the source in a session.
    void ShakeWatchTick(double now);
    double m_lastPlayerReplayMs = 0, m_lastEnemyReplayMs = 0, m_nextShakeMs = 0;
    std::string m_lastPlayerReplay, m_lastEnemyReplay;
    std::string ShakeSources(const TArray<UObject*>& mods);   // v0.18.6 (T7.6)
    APawn* m_lastEnemyShooter = nullptr;                       // v0.18.6 (T7.4)
public:
    // v0.18.6 (T7.4): the host enemy whose shot we replayed last, if within `withinMs` (the hit feedback's attacker)
    APawn* RecentEnemyShooter(double withinMs) const {
        return m_lastEnemyShooter && EngineBridge::NowMs() - m_lastEnemyReplayMs < withinMs ? m_lastEnemyShooter : nullptr;
    }
private:
    int m_shakeCount = 0, m_shakeLogs = 0;

    // v0.10.0 item 6.6: other players' characters stop turning their head toward our camera. Their
    // SFXModule_LookAt loses bEnableLookAtTargeting/bAutoLookAtPlayer and its target; the body still
    // follows the sender's aim through AimTick. Restored when the setting goes off or the session ends.
    void HeadTick();
    void RestoreHeads();
    UObject* LookAtModule(APawn* pawn);
    bool StillHead(APawn* pawn, uint32_t* oldFlags, const char* why);
    struct StillHeadState { APawn* pawn = nullptr; UObject* module = nullptr; uint32_t oldFlags = 0; uint64_t epoch = 0; };
    StillHeadState m_heads[kMaxPlayers];
    double m_nextHeadMs = 0;
    int m_headLogs = 0;

    // v0.10.1 (Cowork fixes 2 and 7): coverfx holds the pose for N seconds (AimTick leaves that pawn
    // alone, and the pose is re-applied if the AI or the puppet's flags undo it), then restores it.
    struct CoverHold { APawn* pawn = nullptr; uint8_t type = 0, action = 0, oldType = 0, oldAction = 0; double untilMs = 0; uint64_t epoch = 0; int reapplied = 0; };
    CoverHold m_coverHold;
    void CoverHoldTick();
    void EndCoverHold(const char* why);
    void SetCover(APawn* pawn, uint8_t type, uint8_t action);
    // v0.10.3 (Cowork G2a/G2b): a copy only takes the cover pose with a CoverLink slot (IsInCover() follows
    // the link). EnterCoverAt finds the nearest slot (cached per world from WorldInfo.CoverList) and runs the
    // game's own SetCoverInfoFromLocation + SetCoverAction + Claim; without a slot nearby it falls back to
    // the bare CoverType. LeaveCoverOn calls BioPawn.LeaveCover (unclaims) and clears the bytes.
    struct CoverSlotRef { UObject* link = nullptr; int slot = -1; FVector at; uint8_t type = 0; };   // v0.21.208: type = the slot's own ECoverType
    const CoverSlotRef* NearestCoverSlot(APawn* pawn, uint8_t type, float& dist);   // type 0 = any
    int m_coverActionLogs = 0;                                // v0.21.210
    uint8_t CoverTypeAt(size_t i, const FVector& at) const;   // v0.21.210: the ECoverType a pawn standing at `at` gets from m_coverSlots[i]
    double m_coverOffMs[kMaxPlayers] = {};   // v0.21.208: the copy's cover type differs from its player's since (0 = no)
    int m_coverTypeLogs = 0;
    std::vector<CoverSlotRef> m_coverSlots;
    uint64_t m_coverSlotsEpoch = ~0ull;
    double m_coverSlotsBuiltMs = 0;
    double m_coverRetryMs[kMaxPlayers] = {};
    int m_coverLogs = 0, m_coverSpanLogs = 0;    // v0.21.233: between two slots
    int m_unarmedCoverLogs = 0;                  // v0.18.0
    void BuildCoverSlots();
    bool EnterCoverAt(APawn* pawn, uint8_t type, uint8_t action, const char* why);
    void LeaveCoverOn(APawn* pawn);
    // v0.10.2: coverinfo (Cowork F7: which state besides CoverType puts a pawn in the cover pose).
    APawn* m_coverInfoPawn = nullptr;
    double m_coverInfoUntilMs = 0, m_coverInfoNextMs = 0;
    uint64_t m_coverInfoEpoch = 0;
    std::string m_coverInfoLast;
    std::string CoverState(APawn* pawn);
    void CoverInfoTick();

    // Aiming (v0.7.0): the puppet's tight-aim pose and upper-body aim follow the sender's transform.
    APawn* m_zoomPawn[kMaxPlayers] = {};
    bool m_zoomState[kMaxPlayers] = {};
    bool m_reloadState[kMaxPlayers] = {};
    float m_aimScaleDeg = 90.0f;                       // aim offset 1.0 = this many degrees (probe: aimscale)
    int m_aimLogs = 0;
    APawn* m_probeAimPawn = nullptr;
    float m_probeAimX = 0, m_probeAimY = 0;
    double m_probeAimUntilMs = 0;

    uint64_t m_epoch = 0;
    APawn* m_watchPawn = nullptr;
    int32_t m_lastShotCount = 0;
    bool m_haveCount = false;
    int m_pendingShots = 0;
    FVector m_lastHit;
    double m_lastSendMs = 0;
    bool m_shotWatch = false;
    int m_playLogs = 0;
    double m_lastBurstMs = 0;                          // v0.7.1: per-burst log cap
    void ShotEndTick(double now);
    double m_lastRemoteShotMs[kMaxPlayers] = {};   // v0.11.0: per player, for cover pop-up while firing
    struct Queue { int shots = 0; FVector hit; double nextMs = 0; APawn* firing = nullptr; double lastShotMs = 0; };   // v0.18.0: firing = whom we started
    void StopShots(APawn* pawn);           // v0.18.0 (P3.5): FlashLocationUpdated with a zero location ends the muzzle flash
    int m_dropShotLogs = 0;
    Queue m_queue[kMaxPlayers];
    std::unordered_map<APawn*, Queue> m_enemyQueue;   // v0.17.0 (P3.3): host enemies' shots on our copies
    int m_enemyShotLogs = 0;
public:
    // v0.21.206 (C2, ME1's measure of v0.21.374): where shots end against the pawns on this screen. Log only.
    enum ShotEnd { EnemySent = 0, EnemyShown, PlayerSent, PlayerShown, ShotEndKinds };
    void NoteShotEnd(ShotEnd kind, const APawn* shooter, const FVector& hit);
    struct EndCounts { int at = 0, beside = 0, elsewhere = 0; double firstMs = 0, lastMs = 0; };
    EndCounts m_shotEnds[ShotEndKinds];
    void QueueEnemyShots(APawn* pawn, int shots, const FVector& hit, bool squadmate = false);   // v0.17.0 (client, EnemyFire); v0.18.17: squadmate for the log
private:
    // ProbeFire: replay n shots on a tagged pawn, one per 80 ms.
    APawn* m_probePawn = nullptr;
    int m_probeShots = 0;
    double m_probeNextMs = 0;
};

} // namespace ME3Coop
