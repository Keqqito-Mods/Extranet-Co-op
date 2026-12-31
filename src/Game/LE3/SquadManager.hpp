#pragma once
// SquadManager: player slots, squadmate claims, companion possession and player transforms.
//
// Slots: 0 = host (Commander Shepard, never possessed by the mod), 1 = Player 2, 2 = Player 3.
//
// Host:   owns the claim table. A claimed companion's AI is disabled through the game's own
//         EnableAI requester mechanism and the pawn is driven from that client's transforms.
// Client: possesses its claimed companion locally once it exists in a combat mission;
//         everyone else (host's Shepard, other players' companions) is an interpolated puppet.
//         Outside missions, or before claiming, the client spectates the host's Shepard.

#include <algorithm>
#include <cstdint>
#include <string>
#include <unordered_map>
#include <unordered_set>
#include <array>
#include <vector>

#include "Network/PacketDefs.hpp"
#include "EngineBridge.hpp"
#include "Interpolation.hpp"

namespace ME3Coop {

struct GameSnapshot;

struct SquadmateInfo {
    SquadmateID id;
    const char* name;
    const char* role;
    const char* tags[3];        // Actor.Tag values (exact, case-insensitive)
    const char* package;        // archetype package prefix, e.g. "bioh_garrus"
    bool temporary = false;     // v0.10.3: only for part of the story (Anderson): offered only while its pawn is here
};

const SquadmateInfo* GetSquadmateInfo(SquadmateID id);
SquadmateID SquadmateFromActorTag(const std::string& tag);   // v0.18.2: "hench_garrus" -> Garrus (None if not a squadmate tag)

class SquadManager {
public:
    static SquadManager& Get();
    void Initialize();               // registers packet handlers

    // Session events (game thread).
    void OnSessionStarted();
    void OnSessionEnded();
    void OnPlayerJoined(uint8_t slot);   // host
    void OnPlayerLeft(uint8_t slot);     // host

    void Tick();                     // game thread, every frame
    void RefreshPawnCache();         // game thread, start of every frame

    // Requests from the overlay (queued onto the game thread by the caller).
    void RequestClaim(SquadmateID id);   // client: ask host; host: not allowed (slot 0 is Shepard)

    // Queries (game thread).
    SquadmateID ClaimOf(uint8_t slot) const { return slot < kMaxPlayers ? m_claims[slot] : SquadmateID::None; }
    bool IsClaimed(SquadmateID id) const;      // any player controls this squadmate
    const std::vector<SquadmateID>& Available() const { return m_available; }
    bool IsPossessing() const { return m_possessed != nullptr; }
    APawn* PossessedPawn() const { return m_possessed; }
    static bool PutBeside(APawn* pawn, const FVector& host, int32_t hostYaw, std::string& how, bool floorOnly = false);   // v0.21.230 (E4507-1)
    APawn* HostShepardPuppet() const { return m_hostShepardPuppet; }   // v0.21.70 (WorldSync's streaming keep): client only
    APawn* OriginalShepard() const { return m_originalShepard; }   // client: our own Shepard while possessing
    bool IsLivePawn(const APawn* p) const { return p && std::find(m_pawns.begin(), m_pawns.end(), p) != m_pawns.end(); }
    APawn* FindCompanion(SquadmateID id);          // live pawn in the current world, or nullptr
    // v0.18.110 (user decision D1, 10 Nov: "Give it to the picker"): heavy weapons on the squadmates players play. ME3's
    // squadmate archetypes carry the heavy weapons' anim sets (BioH_Garrus_00 WeaponAnimSpecs up to [7] ParticleBeam,
    // MY_DYN_HMM_WG_PlasmaBeam). The weapon is created in the pawn's inventory and equipped; a pawn no player plays any more
    // loses it again (SFXInventoryManager.RemoveHeavyWeapons), so its AI never fires it.
    static bool IsHeavyWeaponClass(UClass* cls);
    bool GiveHeavyWeapon(APawn* pawn, UClass* cls, const std::string& why, bool track = true);
    // v0.18.15 (WORKLIST_2026-10-25 L6.4, user decision 25 Oct 01:57): squadmates are pawns here, so co-op players control
    // them: a combat mission, or a non-combat section (Sur'Kesh's shuttle and walk); not the walk-body hubs. Cached 0.5 s.
    bool PawnSection();
    void ReleaseIfLevelLeaves();                   // v0.21.180 (E4117-4): client, at the end of every tick
    void OnPawnSwap(const std::string& op);         // v0.18.15 (L6.4): client: ToggleCombatPawn runs; hand back, retake in 6 s
    APawn* PawnForSlot(uint8_t slot);              // the pawn representing a slot on this machine
    // v0.7.0: the latest interpolated transform of another player (flags, aim), false if none.
    bool RemoteSample(uint8_t slot, TransformSample& out) const;
    // v0.7.0: ms since the last transform from a slot (1e9 if none yet).
    double RemoteAgeMs(uint8_t slot) const { return slot < kMaxPlayers && m_remoteRecvMs[slot] > 0 ? EngineBridge::NowMs() - m_remoteRecvMs[slot] : 1e9; }
    // v0.7.0 probe (bodyfeed): push a sample for a slot as if it had arrived from the network.
    void InjectRemoteSample(uint8_t slot, const TransformSample& s) {
        if (slot < kMaxPlayers && m_remote[slot].Push(s, EngineBridge::NowMs())) m_remoteRecvMs[slot] = EngineBridge::NowMs();
    }
    // v0.21.89: host: Shepard's own body, the gun's Driver while the host mans a mounted gun (null if neither is a BioPawn)
    APawn* HostShepardBody();
    void NoteShepardCopyFell();                // v0.21.246 (E4574-1): client: our copy of the host's Shepard is below the world
    APawn* LocalShepard() { return PawnForSlot(0); }   // Shepard in this world (the host's, mirrored on clients)
    SquadmateID IdentifySquadmate(APawn* pawn);
    bool IsPartyPawn(APawn* pawn);                 // Shepard or any henchman
    bool HostInMission() const { return m_hostInMission; }
    // v0.21.177 (E4099-1): client: the host is in a fight on the map we are on (for at least minMs), or left one there less than withinMs ago
    bool HostFightsHere(double minMs = 0.0) const;
    bool HostFightEndedHere(double withinMs) const;
    // v0.21.178 (E4117-1): client: when the host's fight on this hub's own map (the arena) began, 0 when there is none
    double HubFightSinceMs() const;
    bool SkipOwnGun(UObject* controller, UObject* op);   // v0.21.256: client: its Shepard isn't put on London's gun
    bool GunIsHostsOnly() const;   // v0.21.265 (E643-1): client: the mounted gun of this map is the host's
    bool HostFootGun() const { return m_footGun; }   // v0.21.254: host: on a mounted gun beside which the players fight on
    std::string HostSpecialSection() const;      // v0.7.0 item 21: "Atlas mech" etc. while the host is in one, else ""
    std::string PossessionStatus() const { return m_possessionStatus; }
    const PlayerVitalsEntry& MyVitals() const { return m_myVitals; }
    bool DownHere() const;                         // v0.21.165 (E3955-1): client: the squadmate we play is down (the host says so)
    bool IsPuppet(APawn* p) const { return m_puppetsWithAIDisabled.count(p) != 0; }
    // Host (game thread): true if this order targets a squadmate a connected player claimed (v0.6.0).
    bool BlockHostOrder(APawn* ordered, const char* orderEvent);
    void FillHud(GameSnapshot& s);              // v0.6.0: names, vitals, head positions (game thread)
    std::string PlayerName(uint8_t slot) const;  // v0.6.0: host: connection names; client: roster names
    bool ShouldLockInput() const { return m_spectating || m_myVitals.downed || m_grabbed; }
    void SetGrabbed(bool on) { m_grabbed = on; }   // v0.8.0 item 27: an enemy holds our squadmate (SyncActions)
    // v0.4.9: host downed / client revive.
    bool HostDowned() const { return m_hostDowned || (m_hostVitals.downed && !HostShepardDead()); }
    // v0.21.61 (me3-qa 002401): client: the host's Shepard died for good (its mission failure screen). While he is down and can
    // be revived the host holds him at 1 HP (min-1), so 0 health means dead.
    bool HostShepardDead() const { return m_hostVitals.downed && m_hostVitals.health <= 0.01f; }
    // v0.21.60: client: the host's Shepard's vitals as the player list shows them (null before the first packet)
    const PlayerVitalsEntry* HostShepardVitals() const { return m_haveVitals[0] ? &m_allVitals[0] : nullptr; }
    bool MedigelReady() const { return m_unityPower != nullptr && m_unityOldCastMs <= 0; }   // client: Unity is on our pawn's wheel
    float ReviverDistance() const { return m_reviverDistance; }      // host: nearest co-op player up, units (-1 none)
    // v0.6.0: seconds left before a downed host dies (-1 = no timer); the squad's medi-gel (-1 unknown).
    float BleedOutSeconds() const;
    int SquadMedigel() const { return m_hostMedigel; }
    // Probe (single player): medi-gel/ragdoll experiments, see BodyProbe.
    std::string ProbeUnity(APawn* target, int op);
    void ProbeUnityWatch(APawn* target);
    void ProbeDownHost();                      // v0.7.1 (Cowork): put the host down on one PC (sim host + mission)
    void ProbeCastUnity();                     // v0.7.1 (Cowork): cast the Unity on our wheel without the wheel
    void ProbeApplyWatch();                    // v0.8.1: applywatch (why remote transforms move or skip a pawn)
    void ProbeTraversal(const std::string& args);   // v0.18.0 (X18): list mantle/climb nodes; "goto" puts our pawn before the nearest; "try"
    void ProbeSquadWatch(const std::string& args);   // v0.10.3 (D2): "[seconds|off]" log henchman changes (prologue Anderson swaps)
    void WatchSkip(uint8_t slot, const std::string& what, double now);
    // v0.13.0 (stage 9 §1, SquadStoryBorrow.cpp): the host's story borrows a squadmate a player controls.
    bool LentToStory(uint8_t slot) const { return slot < kMaxPlayers && m_lend[slot].active; }   // host
    std::string StoryBorrowBanner() const;          // client: "Your squadmate is needed by the story. ...", else ""
    // v0.18.15 (WORKLIST_2026-10-25, the user: clients watch in the decontamination room): host: an op of a watched section ran;
    // every claimed squadmate stays lent until the section has been quiet for kWatchSectionQuietMs
    void NoteWatchedSection(const char* what, UObject* op);
    bool ClientLent() const { return m_clientLent; }
    void ProbeLend(const std::string& args);        // host probe: "<slot> [seconds] [reason]" | "off"
    void ProbeStoryWatch(const std::string& args);  // "[seconds|off]": log what Kismet does with each henchman
    // v0.18.6 (WORKLIST_2026-10-21 T3, squadmates T-posing after scenes): a pawn's animation state (anim tree, anim sets,
    // a matinee's anim control) a moment after a give-back, possession or guard stop, and the matinee's control ended when
    // no matinee plays on it any more. Probe `animstate <tag|mine>`.
    void ScheduleAnimCheck(APawn* pawn, const std::string& why);
    std::string AnimState(APawn* pawn, bool* inMatinee = nullptr);
    void ProbeAnimState(const std::string& args);

private:
    SquadManager() = default;

    void HostTick(double now);
    void ClientTick(double now);
    void UpdatePossession(double now);
    void HostSpecialTick();                  // v0.7.0 item 21
    void LondonGunTick(double now);          // v0.21.256: host: the players' squadmates come to London's gun
    bool ClaimedSquadHere();                 // host: a ready player's claimed squadmate is a pawn here and stays
    void FootGunDownTick(double now);        // v0.21.254: a player down while the host can't leave the gun; v0.21.275: can't help at all
    std::string HostCantHelp();              // v0.21.275 (D35), both sides: why the host can't get a downed player up, empty = it can
    bool SomebodyUpBefore(double deadlineMs) const;   // host: a downed player gets up by itself before then (0 = no limit)
public:
    float SelfUpSeconds() const;             // client: until we get up by ourselves, -1 none
private:
    double m_mySelfUpMs = 0;                 // client: that wait began
    bool FreeFromPoint(uint8_t slot, APawn* p, double now);   // v0.21.254 (SquadStoryBorrow.cpp)
    void HostClaimWatch(double now);         // v0.9.0 (5.2): story removed a claimed squadmate
    uint64_t m_claimWatchEpoch = 0;
    double m_claimWatchStartMs = 0;
    double m_claimMissingSince[kMaxPlayers] = {};
    double m_claimSquadlessMs[kMaxPlayers] = {};   // v0.21.243 (E4565-1): last tick of a section without squadmates
    bool m_squadlessTold = false;                  // client: said so once per section
public:
    static bool SquadlessSection();                // London's forward base: the game sends the whole squad away there
private:
    bool m_claimSeenThisWorld[kMaxPlayers] = {};
    std::string m_squadLostNotice;           // client: why our claim was released (banner until a new claim)
    void ReleasePossession(const char* why);
    static bool LevelLeaves(APawn* pawn);           // v0.21.180: its streaming level is to be unloaded or hidden
    void ApplyRemoteTransforms(double now);
    bool m_otherMapLogged = false;   // v0.21.273 (F2-10)
    void SendLocalTransform(double now);
    void BroadcastRoster();
    void BroadcastVitals();
    void ApplyVitals(const PlayerVitalsPacket& p);
    void HostDownedTick(double now);
    void EndHostDowned(const std::string& why, bool standUp = true);   // v0.8.1: standUp=false after a kill
    void HandleReviveRequest(uint8_t slot, const ReviveRequestPacket& p);
    std::vector<APawn*> DownedSquadmates();      // v0.9.0 (5.1): host: squadmates waiting for Unity
    bool OtherPlayerDown() const;                // v0.9.0 (5.1): client: another player's squadmate is down
    void UpdateDownedCopies();
    std::vector<APawn*> m_hurtCopies;            // client: our copies of downed players held at 1 HP
    // v0.5.0 (SquadRevive.cpp)
    void ClientReviveTick(double now);
    void SendReviveRequest(uint8_t method, const char* why);
    void KillDownedShepard(APawn* shep, const char* why);   // host: min-1 off + lethal TakeDamage
    void UpdateMedigel(double now);
    void DropMedigel(const char* why, bool letCastEnd = false);
    void ResetReviveWorldPointers();
    void EndReviveSession();
    void SetRagdoll(APawn*& slot, APawn* pawn, bool on, const char* who);
    UClass* FindUnityClass();
    void RefreshAvailable();
    void SetPuppetAI(APawn* pawn, bool puppet);
    void SetHostShepardPuppet(APawn* pawn);        // client: no actor collision -> no local trigger touches
    void ResetWorldPointers();
    SquadmateID IdentifyUncached(APawn* pawn);

    void HandleTransform(uint8_t fromSlot, const PawnTransformPacket& p);
    void HandleClaimRequest(uint8_t fromSlot, const SelectSquadmateRequestPacket& p);
    void HandleClaimResponse(const SelectSquadmateResponsePacket& p);
    void HandleRoster(const SquadRosterResponsePacket& p);

    SquadmateID m_claims[kMaxPlayers] = {};
    std::vector<SquadmateID> m_available;
    bool m_hostInMission = false;       // v0.18.15: the host is in a pawn section (PawnSection), combat or not
    double m_hostFightSinceMs = 0;      // v0.21.177 (E4099-1): client: when the host's roster first said so, and when it stopped
    double m_hostFightEndMs = 0;
    uint64_t m_hostFightEpoch = 0;      // our world when it stopped
    std::string m_hostFightMap;
    double m_fightReturnTryMs = 0;      // FollowHostOutOfFight
    int m_fightReturnTries = 0;
    bool m_fightDroneChecked = false;   // v0.21.178
    void SwapArenaShepard(double now);  // v0.21.238 (E4539-1)
    double m_arenaSwapTryMs = 0;
    int m_arenaSwapTries = 0;
    bool m_arenaSwapCombat = false;     // what the tries were for
    void ArmArenaSquad(double now);     // v0.21.238
    double m_arenaArmMs = 0;
    int m_arenaArmTries = 0;
    void DropLeftSceneWeapon(APawn* pawn, bool scene, double now);   // v0.21.238 (E4538-1)
    double m_noSceneSinceMs = 0;
    double m_leftWeaponMs = 0;
    void FollowHostOutOfFight(double now);
    void RemoveScoreDrone();
    std::string m_claimWaitWhy;         // v0.18.28 (A3): why our claimed squadmate isn't ours yet (logged on change)
    int m_claimWaitLogs = 0;
    bool m_pawnSection = false;
    double m_pawnSectionMs = 0;
    uint64_t m_pawnSectionEpoch = 0;

    InterpolationBuffer m_remote[kMaxPlayers];
    double m_remoteRecvMs[kMaxPlayers] = {};                   // v0.7.0: NowMs of the last accepted transform
    uint8_t m_hostSpecialMode = 0;                             // v0.7.0 item 21: EGameModes of a special section, 0 none
    int m_lastHostMode = -1;
    bool m_footGun = false;                                    // v0.21.254: host
    uint64_t m_lgEpoch = 0;                                    // v0.21.256: host, London's gun: the world the next ones are about
    int m_lgPhase = 0;                                         // 0 before, 1 squadmates called, 2 the ending scene began, 3 over
    bool m_lgOnGun = false;
    double m_lgSinceMs = 0, m_lgNextMs = 0;
    std::vector<std::string> m_lgStates;                       // the streaming states we turned on
    void LondonGunKeep(double now);                            // v0.21.259 (E591-1): every screen
    uint64_t m_lgKeepEpoch = 0;
    double m_lgKeepMs = 0;
    int m_lgAgain = 0;                                         // v0.21.260: host: shown again after the game took them away
    double m_lgGoneMs = 0;
    std::vector<std::string> m_lgKept;                         // the claimed squadmates' levels already seen to
    double m_footGunWaitMs = 0;                                // host: turret mode on such a map, the gun not our pawn yet
    double m_footDownMs[kMaxPlayers] = {};                     // host: down since, while on the gun (0 = not)
    double m_footUpTryMs[kMaxPlayers] = {};
    bool m_footDownSolo[kMaxPlayers] = {};                     // v0.21.267: that down counts because of the solo test mode
    int m_footFreeTries[kMaxPlayers] = {};
    double m_footFreeMs[kMaxPlayers] = {};
    bool m_forceDown = false;                                  // v0.7.1 downhost probe
    bool m_grabbed = false;                                    // v0.8.0 item 27
    bool m_traversePuppet[kMaxPlayers] = {};        // v0.18.24 (S11.1): its player climbs; our copy floats with world collision off
    int m_traverseLogs = 0;
    bool m_warnedFar[kMaxPlayers] = {};             // host: ignoring a client's far-off companion position
    // v0.4.4 weapon sync. Host: what each client's companion holds. Client: what we last sent.
    std::string m_remoteWeapon[kMaxPlayers];
    SquadmateID m_remoteWeaponFor[kMaxPlayers] = {};   // v0.18.53: host: the claim a client's weapon was sent for
    double m_weaponAppliedMs[kMaxPlayers] = {};
    bool m_warnedWeapon[kMaxPlayers] = {};
    std::string m_sentWeapon;
    APawn* m_sentWeaponPawn = nullptr;
    double m_lastWeaponCheckMs = 0;
    double m_unarmedSinceMs = 0;        // v0.21.235 (U28-1): host: Shepard's hands are empty since
    bool m_hostUnarmed = false;         // v0.21.235: client: the host's Shepard holds nothing
    double m_weaponDiffersMs = 0;       // v0.21.235: client: our copy of Shepard holds something else than the host's since
    int m_unarmedLogs = 0;
    double m_weaponResendMs = 0;        // v0.18.9 (22c N2): host: Shepard's weapon resent every 5 s
    // Stage 3 run 1: squadmates are parked ~2.6 km off the map until the mission script places them.
    static constexpr float kMaxCompanionStartDistance = 3000.0f;   // client: farther -> move next to Shepard first
    static constexpr float kMaxRemoteCompanionDistance = 25000.0f; // host: farther -> ignore the transform
    static constexpr float kStorySnapUnits = 150.0f;                // v0.13.0: client back from the story: move its copy if farther
    uint32_t m_sendSequence = 0;
    double m_lastSendMs = 0, m_lastRosterMs = 0, m_lastVitalsMs = 0, m_lastAvailMs = 0;
    int32_t m_lastSentYaw = 0;          // v0.18.9 (22c N1): a fast turn sends sooner
    bool m_rosterDirty = false;

    // Pointers below are only valid within one world epoch.
    uint64_t m_epoch = 0;
    APawn* m_possessed = nullptr;
    bool m_loggedDowned[kMaxPlayers] = {};     // host: last logged down state per slot
    APawn* m_min1Pawn = nullptr;               // host: our Shepard while it can't die (v0.4.9)
    APawn* m_killedPawn = nullptr;             // host: everyone went down, this Shepard died for real
    double m_killCheckAtMs = 0;                // v0.8.1: log whether the kill took
    double m_applyWatchUntilMs = 0;            // v0.8.1 applywatch probe
    double m_squadWatchUntilMs = 0, m_squadWatchNextMs = 0;   // v0.10.3 squadwatch
    std::unordered_map<APawn*, std::string> m_squadWatchLast;
    APawn* m_squadWatchPick = nullptr;
    void SquadWatchTick(double now);
    std::string m_applyWatchLast[kMaxPlayers];
    double m_applyWatchLastMs[kMaxPlayers] = {};
    bool m_hostDowned = false;                 // host
    double m_allDownSinceMs = 0, m_lastHealthCheckMs = 0;
    double m_joinWaitLoggedMs = 0;   // v0.21.145: the down (its start time) whose wait for a loading player was logged
    PlayerVitalsEntry m_hostVitals{};          // client: slot 0
    PlayerVitalsEntry m_allVitals[kMaxPlayers] = {};   // v0.6.0: every slot (host: what it sends; client: received)
    bool m_haveVitals[kMaxPlayers] = {};
    double m_vitalsMs[kMaxPlayers] = {};               // v0.21.183: the slot's last entry (host: made; client: received)
    static constexpr double kDownGoneMs = 1500.0;
    bool DropGoneDown(uint8_t slot, double now);       // true: a player "down" whose squadmate the host has no pawn for any more
    std::string m_playerNames[kMaxPlayers];      // v0.6.0: client, from the roster
    bool m_slotOnline[kMaxPlayers] = {};         // client, from the roster
    double m_downedSinceMs = 0;                // host: when Shepard went down (bleed-out timer)
    int m_hostMedigel = -1;                    // host: own count each vitals tick; client: from the host
    uint16_t m_bleedOutTenths = 0;             // client: from the host (0 = no timer)
    void MirrorMedigel();                      // client: copy the host's medi-gel into our pawns
    bool m_reviveSentThisDown = false;         // client (v0.8.1): one medi-gel request per down episode
    double m_reviveRetryAtMs = 0;
    double m_lastReviveSentMs = 0;             // client
    // v0.5.0 downed pose and medi-gel revive (pointers valid within one world)
    APawn* m_ragdollShepard = nullptr;         // host: our Shepard, ragdolled while down
    APawn* m_ragdollPuppet = nullptr;          // client: the host's Shepard puppet, ragdolled while down
    double m_puppetFellMs = -1.0e9;            // client (v0.21.246): last time it was below the world
    bool m_puppetNoRagdoll = false;            // client: it fell out of the world in this down; no ragdoll until the host is up
    double m_reRagdollAtMs = 0;                 // v0.11.0: re-ragdoll a copy that got up while still down (v0.21.60: the host too)
    void KeepRagdollDown(APawn* shep, const char* who, double now);
    bool m_stayDownChecked = false;             // host: V2160-1 checked for this down
    int m_reRagdollLogs = 0;
    // v0.6.0: Unity's ShouldUsePower refuses while the whole squad is at full health, and our copy of
    // the downed host is still full here: hold that copy at 1 HP (min-1 floor) while he is down.
    APawn* m_hurtShepardCopy = nullptr;
    void UpdateShepardCopyHealth(APawn* shep, bool hostDown);
    APawn* m_unityPawn = nullptr;              // client: pawn we gave Unity to (or that already had it)
    UObject* m_unityPower = nullptr;           // client: that pawn's Unity power object
    bool m_unityAddedByUs = false;
    float m_unityLastCooldown = 0, m_unityLastFinished = 0;
    int m_unityLastAction = 0;
    double m_unityOldCastMs = 0;               // client (v0.21.248, E173-1): a cast already answered (or of an earlier down) runs since then, 0 none
    bool UnityOldCastRuns(APawn* pawn, UObject* power, double now);
    double m_unityRetryMs = 0;
    float m_reviverDistance = -1.0f;           // host
    APawn* m_originalShepard = nullptr;
    AController* m_companionAI = nullptr;
    int32_t m_companionAISlot = -1;     // v0.21.236: its GObjects slot, class and name: another object can sit at its address later
    UObject* m_companionAIClass = nullptr;
    Sdk::FNameRaw m_companionAIName{};
    bool m_compHadPickup = false;                // v0.13.0: bCanPickupInventory before we set it on our squadmate
    uint32_t m_compFlags574 = 0, m_compFlags578 = 0;   // v0.18.6 (T6/T7.7): its traversal flags before we turned Shepard's on
    double m_nextPossessAttemptMs = 0;
    double m_parkedSinceMs = 0, m_nextParkedTryMs = 0;   // v0.21.142: the squadmate we play is at the parking spot
    int m_parkedLogs = 0;
    std::string m_possessionStatus;
    std::unordered_set<APawn*> m_puppetsWithAIDisabled;
    std::vector<APawn*> m_pawns;                               // PawnList, refreshed every frame
    std::unordered_map<APawn*, SquadmateID> m_identCache;      // pruned to m_pawns every frame
    bool m_spectating = false;
    APawn* m_hostShepardPuppet = nullptr;                      // client pawn mirroring the host's Shepard
    bool m_puppetHadCollide = true, m_puppetHadBlock = true;   // its collision before we turned it off
    PlayerVitalsEntry m_myVitals{};
    APawn* m_downFireBlocked = nullptr;            // v0.21.165: our downed squadmate, whose fire input is off

    // v0.13.0 (stage 9 §1): story borrows a squadmate (SquadStoryBorrow.cpp).
    struct Lend {
        bool active = false;
        std::string reason;
        double sinceMs = 0;
        double clearSinceMs = 0;        // host: nothing needs the squadmate since (0 = still needed)
        std::string candidate;          // host: a use seen but not yet long enough to lend
        double candidateSinceMs = 0;
        double forcedUntilMs = 0;       // probe `lend`: hold until then
        double quietUntilMs = 0;        // v0.15.0: after the 60 s cap or a take-back, no new lend before (but cutscenes)
        double returnAfterMs = 2000.0;  // v0.18.4 (S2.5): quiet time before it goes back (longer for Kismet actions, flapping)
        std::string lastUse;            // v0.18.0 (P2.6): the story use seen last, and when a different one was first seen
        double freshUseMs = 0;
        // v0.18.6 (WORKLIST_2026-10-21 D-a): the host's prediction of the give-back, and the safety net
        double predEndMs = 0;           // when the matinees using it end, plus the quiet time before it goes back (0 = unknown)
        double predMadeMs = 0;          // when the first prediction was made (for the accuracy log)
        double predLogMs = 0;           // v0.18.24: when a moved prediction was last logged
        double predFirstEndMs = 0;
        std::string predWhich;
        bool timeKnownSent = false;     // the clients were told a time (not "unknown")
        double capAtMs = 0;             // "lent too long": 60 s from the lend, or 60 s after the predicted end
        double lastRem = -1.0, lastRemMs = 0;   // v0.18.8b (22c S2): the matinee time left last seen, and since when
        bool stalled = false;           // its position stopped moving: no numbers sent until it moves again
        // v0.18.15 (WORKLIST_2026-10-25 L3: every lend of the session ended by the 60 s cap, minutes after the story was done):
        // a matinee "moving it" counts only while the pawn moves; an interaction point held 20 s is completed by the host
        FVector stillAt;                // where the pawn was when it last moved more than kStillUnits
        double stillSinceMs = 0;
        double pointSinceMs = 0;        // the same interaction point holds it since
        bool pointForced = false;
        // v0.18.18 (WORKLIST_2026-10-25c N2): the host conversation the lend runs in (0 = none); when it ends the lend is
        // decided again. stallWhich: the matinee the stall check is about (a new one starts the check over)
        double convEndedMs = 0;         // v0.21.185: its conversation ended with nothing after it yet, since
        int32_t convResRef = 0;
        std::string stallWhich;
        double goneSinceMs = 0;         // v0.21.184: lent, and no such pawn here where squadmates aren't pawns, since
    };
    bool m_returnPending = false;       // client: given back, control not back yet ("yours again" only then)
    bool m_givenBackReleased = false;   // client: our copy of the scene has let go of the squadmate
    Lend m_lend[kMaxPlayers];           // host
    // v0.21.207 (the user, 27 Dec): host: a lent squadmate takes no damage until its player has control again (its first own transform)
    struct LentGuard { APawn* pawn = nullptr; bool wasOn = false; uint64_t epoch = 0; double sinceMs = 0; };
    LentGuard m_lentGuard[kMaxPlayers];
    double m_ctrlWaitMs[kMaxPlayers] = {};          // given back, its player's control not seen yet, since (0 = no)
    SquadmateID m_ctrlWaitFor[kMaxPlayers] = {};    // the squadmate it was
    int m_lentGuardLogs = 0, m_lendResumeLogs = 0;
    int m_coverCrouchLogs = 0;                      // v0.21.209 (PuppetCrouch)
    // v0.21.209 (protocol 464, E4380-1): a client's own scene still moves its squadmate while the host's has let go of it.
    // PawnTransformPacket.movementFlags bit 14 (ME2's OwnVehicle, which ME3 never sends; 13 in v0.21.209: v0.21.210 has the cover action there)
    static constexpr uint16_t kHeldByOwnScene = 1 << 14;
    static_assert((kHeldByOwnScene & MovementFlags::CoverActionMask) == 0, "the cover action keeps bits 10-13");
    double m_heldSinceMs[kMaxPlayers] = {}, m_heldLastMs[kMaxPlayers] = {};   // host: the client says so, since / last
    double m_hostSceneMs[kMaxPlayers] = {}, m_hostSceneCheckMs = 0;            // host: a matinee of ours had it, last
    double m_ownSceneCheckMs = 0; bool m_ownSceneHolds = false; int m_ownSceneLogs = 0;   // client
    bool ClientSceneHolds(uint8_t slot, double now) const;
    void LentGuardTick(double now);
    void EndLentGuard(uint8_t slot, const char* why);
    uint64_t m_lendEpoch = 0;
    double m_lendNextCheckMs = 0, m_lendSendMs = 0;
    std::unordered_set<std::string> m_storyClassesLogged;   // host: class names seen once per world (grows the list)
    std::string StoryUseOf(APawn* pawn, bool withCinematic, bool* cinematicOnly, bool detailed = false, std::string* ignored = nullptr);
    void HandleTakeBack(uint8_t slot);  // v0.15.0 (host)
    void LendIfInUse(uint8_t slot);     // v0.15.0 (host): a fresh claim of a squadmate in a scene
    double m_watchSectionUntilMs = 0;   // v0.18.15: host: a watched section (the decontamination room) holds the squad until then
    std::string m_watchSection;
    bool m_watchSectionStarted = false; // its squad was brought in (the section's first tick)
    uint64_t m_watchSectionDoneEpoch = 0;   // v0.18.89: the world whose watched section is over (it doesn't start again there)
    bool m_watchSectionSkipLogged = false;
    void HostStoryBorrowTick(double now);
    void SetLend(uint8_t slot, bool on, const std::string& reason);
    static bool LendIsKismetAction(const std::string& reason);   // v0.18.4 (S2.5)
    void PutOnSolidGround(APawn* pawn);                           // v0.18.8b (22c S3): out of geometry after a no-collision lend
    static std::string WhyActionRefused(APawn* me, int ca);       // v0.18.8b (22c M1)
    bool FinishAmbientPoint(APawn* pawn, std::string& what);   // v0.21.83: an interaction point nothing waits on, finished with no lend
    bool CompleteBringHere(APawn* pawn, std::string& what, bool anyPoint = false);   // v0.18.8 (R3): a "bring the squad here" interaction point; v0.18.15 (L3): any point
    void SendLentTransforms(double now);
    void HandleStoryBorrow(const StoryBorrowPacket& p);
    void ClientLendTick(double now);
    void ResetLends(bool tellClients);
    bool m_clientLent = false;          // client: the host's story has our squadmate
    double m_givenBackMs = 0;           // v0.18.4 (S1.1): when it was given back (possession waits for our scene)
    double m_clientLentSinceMs = 0;     // v0.18.6 (T4.2): when the lend began (logs)
    void HitFeedback(bool shieldHit);   // v0.18.6 (T7.4)
    double m_hitFxMs = 0;
    int m_hitFxLogs = 0;
    void BleedFxTick(double now);       // v0.18.8 (R1): Shepard's low-health red edges for the squadmate we play
    void HandleHitFlash(const HitFlashPacket& p);   // v0.18.10 (B6): client
    double m_hitFlashMs = 0, m_hitFlashSentMs[kMaxPlayers] = {};
    int m_hitFlashLogs = 0;
    void BleedFxStop(const char* why);
    bool m_bleedOn = false;
    uint32_t m_bleedGuid[4] = {};
    float m_bleedParam = 0.0f;
    double m_bleedTickMs = 0;
    void ReticleTick(double now);       // v0.18.9 (22c C1): the HUD reticle's hit marker follows our squadmate's weapon
    double m_reticleMs = 0, m_reticleScanMs = 0;
    std::vector<UObject*> m_reticles;
    int m_reticleLogs = 0;
    double m_bleedAboveSinceMs = 0;     // 22c C3: back above the threshold since
    int m_bleedLogs = 0;
    struct AnimCheck { APawn* pawn = nullptr; double atMs = 0; std::string why; bool last = false; };
    std::vector<AnimCheck> m_animChecks;   // v0.18.6 (T3)
    void ClaimAnimWatch();                 // v0.18.8b (22c M2): every PC checks its copy when another player's claim changes
    SquadmateID m_animClaimSeen[kMaxPlayers] = {};
    uint64_t m_animClaimEpoch = 0;
    void AnimCheckTick(double now);
    void MatineeLeftoverTick(double now);           // v0.18.15 (L4.1)
    // v0.18.34 (WORKLIST_2026-10-31 H3): a squadmate's own combat anim sets, kept while it is a normal combat body, and put
    // back (with a weapon drawn) when a scene leaves it with fewer
    struct AnimSnapshot { std::vector<UObject*> sets; uint64_t epoch = 0; };
    std::unordered_map<APawn*, AnimSnapshot> m_animSnapshots;
    double m_animSnapNextMs = 0;
    int m_animRepairLogs = 0;
    void AnimSnapshotTick(double now);
    void HenchCooldownTick(double now);          // v0.18.53 (D6)
    double m_henchCooldownNextMs = 0;
    int m_henchCooldownLogs = 0;
    bool RepairCombatBody(APawn* pawn, bool drawWeapon, std::string& how);
    std::unordered_map<APawn*, double> m_leftoverSince;
    double m_leftoverNextMs = 0;
    int m_leftoverLogs = 0;
    void LoopHoldTick(double now);                  // v0.18.28 (A2): route loops let go of player-controlled squadmates
    double m_loopNextMs = 0;
    int m_loopLogs = 0;
    bool ResetMatineeAnims(APawn* pawn, std::string& how);
    // v0.18.21 (WORKLIST_2026-10-27 S1): the squadmate we play left in PHYS_Interpolating/None by a scene with no matinee
    // on it: control came back with aim and fire but no walking until the next cutscene
    void PhysicsWatch(double now);
    bool FixLeftoverPhysics(APawn* pawn, const std::string& when);
    std::string InputLocks();
    double m_physCheckMs = 0, m_physBadSinceMs = 0;
    std::vector<APawn*> m_heavyGiven;                 // v0.18.110 (D1): squadmates we gave a heavy weapon
    std::vector<std::pair<APawn*, std::string>> m_heavyPrev;   // v0.18.116: the weapon each held before it (drawn again after)
    double m_heavyCheckMs = 0;
    void HeavyCleanupTick(double now);
    // v0.21.4 (people session 13 Nov A2: Player 3 couldn't put the flamethrower down, and it stuck firing): SFXHeavyWeapon.PutDownWeapon
    // acts only for an SFXPawn_Player owner (SFXGame.txt #35649), so a switch away from it, or its empty-ammo drop, did nothing on a
    // played squadmate or any copy of one. Done here as the game does it for Shepard (the weapon goes, the asked one is drawn).
    void HeavyPutDownTick(double now);
    double m_heavyPutDownMs = 0;
    // v0.21.71 (me3-qa 002685: Liara T-posed with the Firestorm; after her pistol's holster her mesh held 4 sets and no CB_Draw /
    // CB_Idle, Garrus's held the rifle sets (MY_DYN_HMM_CB_Rifle*, CB_RifleDraw) and played it): a squadmate holding a heavy weapon
    // with no CB_Draw or CB_Idle gets the rifle sets of another squadmate or of Shepard (BioPawn.AddAnimSet, the game's own call)
    void HeavyAnimTick(double now);
    bool GravityFix(double now);              // v0.21.72: m_fGravityScaling 0 left by ResetToIdle on the pawn we play
    int m_gravityFixLogs = 0;
    double m_heavyAnimNextMs = 0;
    std::vector<std::pair<APawn*, UObject*>> m_heavyAnimDone;   // (pawn, weapon) already given sets or found without a donor
    // v0.18.106 (WORKLIST_2026-11-10 S2): PHYS_Falling with no movement (Garrus in KroGru, 21:35-21:36 on 9 Nov)
    double m_fallStuckSinceMs = 0, m_fallFixMs = 0;
    FVector m_fallLoc{};
    int m_fallLogs = 0;
    void FallStuckWatch(APawn* me, double now);
    // v0.21.8 (people session 13 Nov "the long falling animation after landing"; me3-qa's PowerCastFx lead: other players' copies at
    // physics 2 while standing, Garrus in 10 of 11 casts, the host's Shepard in cover): a puppet's physics was never set, so a copy
    // that fell once stayed in PHYS_Falling under SetLocation. A copy falling while its player isn't (|vz| < 60) for 0.5 s walks again
    void PuppetFallWatch(uint8_t slot, APawn* pawn, float senderVz, double now);
    // v0.21.83 (15 Dec people session, report ME3 #3: co-op players floated 4-5 ft on the host's screen until a cutscene; no log
    // line said so): the host logs when a player's copy's mesh offset or collision height leaves what it was in normal play, and
    // when a climb ends (diagnostic)
    struct ShapeWatch { APawn* pawn = nullptr; uint64_t epoch = 0; float meshZ = 0, cylH = 0; bool haveBase = false, off = false; double nextMs = 0;
                        int offChecks = 0, fixes = 0; };   // v0.21.85: standing checks in a row drawn off; height fixes in this world
    ShapeWatch m_shape[kMaxPlayers];
    int m_shapeLogs = 0, m_climbEndLogs = 0;
    void PuppetShapeWatch(uint8_t slot, APawn* pawn, bool traversing, double now);
    double m_puppetFallSinceMs[kMaxPlayers] = {};
    // v0.21.92 (me3-qa 003178): since when this slot's copy has been refused its player's position (0 = moved)
    double m_moveRefusedSinceMs[kMaxPlayers] = {};
    // v0.21.144 (003750/003764): a player's squadmate we push against stops blocking us until we are apart
    struct PuppetYield { APawn* pawn = nullptr; double sinceMs = 0, pushSinceMs = 0; FVector pushFrom; };
    PuppetYield m_yield[kMaxPlayers];
    int m_yieldLogs = 0;
    void YieldTick(double now);
    // v0.21.149 (003804): the host is in an Atlas its game spawned; our game still has to spawn its own at the same spot
    double m_atlasWaitSinceMs = 0;
    uint64_t m_atlasWaitEpoch = 0;
    bool m_atlasWaiting = false;
    bool WaitForOurAtlas(APawn* shepard, const FVector& hostPos, double now);
    // v0.21.149 (003793): since when the host's number and our own health haven't moved
    float m_hpLocalLast = -1;
    double m_hpHostSinceMs = 0, m_hpLocalSinceMs = 0;
    void SetPuppetBlocks(APawn* pawn, bool blocks);
    int m_moveRefusedLogs = 0;
    // v0.21.206 (004359): the copy we made crouch for this slot's player, since when its player crouches outside cover
    APawn* m_crouchedCopy[kMaxPlayers] = {};
    double m_strayCrouchMs[kMaxPlayers] = {};   // v0.21.211: since when a copy crouches that we didn't crouch, while its player stands
    int m_strayCrouchLogs = 0;
    std::unordered_map<APawn*, double> m_lineOfFireMs;   // v0.21.211: a copy's next look at the henchman AI's line-of-fire timers
    std::unordered_set<APawn*> m_lineOfFireOff;          // the copies we stopped them on
    int m_lineOfFireLogs = 0;
    void StopLineOfFireCrouch(APawn* pawn);
    void ResumeLineOfFireCrouch(APawn* pawn);
    double m_crouchWantMs[kMaxPlayers] = {}, m_crouchTryMs[kMaxPlayers] = {};
    int m_crouchLogs = 0;
    void PuppetCrouch(uint8_t slot, APawn* pawn, uint16_t flags, double now);
    void PuppetMoveRefused(uint8_t slot, APawn* pawn, const FVector& want, bool moved, double now);
    int m_puppetFallLogs = 0;
    int m_physLogs = 0;
    // v0.18.22 (WORKLIST_2026-10-27 S12.1: co-op players saw no level-up notice): host: Shepard's CharacterLevel, and a chat
    // line to everyone when it rises
    void LevelUpWatch(double now);
    int m_seenLevel = -1;
    uint64_t m_levelEpoch = 0;
    double m_levelCheckMs = 0;
    double m_lendReturnedMs[kMaxPlayers] = {};   // v0.18.4 (S2.5): host: when each player's lend last ended "the scene is over"
    // v0.18.4 (S2.6): host: a player who dropped keeps its squadmate for a minute; the same name rejoining gets it back
    struct Reservation { std::string name; SquadmateID squad = SquadmateID::None; double untilMs = 0; };
    std::vector<Reservation> m_reserved;
    bool m_givenBackLogged = false;
    double m_givenBackAtMs = 0;         // v0.18.6 (D-a): when the give-back arrived (the "control back after" log)
    std::string m_clientLentReason;
    bool m_haveLentPos = false, m_snapOnReturn = false;
    FVector m_lentPos;                  // client: where the host's copy of our squadmate is
    int32_t m_lentYaw = 0;
    double m_lentFixMs = 0;
    double m_lentPoseNextMs = 0;        // v0.18.17 (M5.2): the next pose check of our lent copy
    int m_lentPoseLogs = 0;
    void LentPoseCheck(APawn* comp);
    // v0.17.0 (P2.6, two-PC 21:56: our copy of Kaidan stayed where we left it during the host's interaction-point scene):
    // while lent, our copy is a puppet of the host's (AI off, the host's position, yaw and velocity every tick).
    FVector m_lentVel;
    APawn* m_lentPuppet = nullptr;
    bool m_lentNoCollision = false;
    bool m_lentSceneLogged = false;   // v0.21.34: "a scene here drives our copy" once a lend
    APawn* m_vitalsAppliedFor = nullptr;
    bool TryTraversal(APawn* me);           // v0.18.0 (P4.3): mantle/climb from a nearby SFXNav_Large* node, as the Atlas mode does   // v0.18.0 (P3.4): the possessed pawn the last vitals were for (only compared)     // v0.18.0 (P2.5): the lent copy moves without collision (its spot was refused)
    // v0.17.0 (P2.7, two-PC 22:40: the client fired Shepard's gun during the host's conversation): while lent, our own
    // Shepard can't fire (Pawn.bNoWeaponFiring); restored when the squadmate comes back.
    APawn* m_noFirePawn = nullptr;
    bool m_noFireWasSet = false;
    void EndLendPuppet(const char* why);
    // v0.17.0 (client crash dumps 22:09 and 22:26, 2026-10-17: ApplyVitals -> GetShields(m_possessed) -> Call -> Name read a
    // freed pawn): the pawn we control (or another we cache) can leave the world without a new world starting (its level
    // streamed out, it was destroyed). Every frame, before packets are handled, cached pawns that left PawnList are
    // forgotten without being touched; if it was the one we control, control goes back to our own Shepard.
    void ForgetVanishedPawns();
    // v0.17.0 (P4.4, two-PC 22:32: no flashlight for the client): Kismet gives "(player)" the weapon lights, which can
    // land on our hidden Shepard; they move to the squadmate we control (and back when we hand it back).
    bool MoveWeaponLights(APawn* from, APawn* to, const char* why);
public:
    // v0.18.10 (WORKLIST_2026-10-23 B3): the level's flashlight op ran here (host and clients); other players' bodies get
    // copies of its light while it is on
    void OnLevelFlashlight(UObject* op, bool on);
    // v0.18.10 (B6): host: a pawn took a hit of this damage type class (TakeDamage through ProcessEvent, or a DoT tick)
    void OnHostPawnHit(UObject* pawn, UObject* damageType, const char* how);
private:
    void WeaponLightsTick(double now);
    void DropBodyLight(APawn* pawn, const char* why);
    std::unordered_map<APawn*, UObject*> m_bodyLights;   // body -> our spawned copy of the level's light
    UObject* m_levelLight = nullptr;
    UObject* m_levelLightVfx = nullptr;
    bool m_levelLightOn = false;
    uint64_t m_lightEpoch = 0;
    double m_lightTickMs = 0;
    int m_lightLogs = 0;
    // v0.17.0 (P5.5, two-PC 22:09 climb before a crash, 22:14 failed gap jump; no log line for either): custom actions
    // (climbs, vaults, mantles, rolls...) of the squadmate we control and every action-key press, with the pawn's
    // state, and a line when a press started nothing within a second.
    void TraversalWatch(double now);
    int32_t m_lastAction = -1;
    bool m_actionKeyWasDown = false;
    double m_pressAtMs = 0;
    int m_traversalLogs = 0;
    double m_traversalAtMs = 0;             // v0.18.4 (X3): our traversal runs this long after the press, if the game did nothing
    // v0.18.6 (WORKLIST_2026-10-21 T6, d11 16:59:19: the game's own cover climb (custom action 33) ran 3 s on our squadmate
    // without moving it): where a cover mantle / climb started, and the nav point it should end at
    FVector m_climbFrom;
    double m_climbSinceMs = 0;
    bool m_climbRescued = false;
    UObject* FindTraversalEnd(APawn* me, float range, std::string* what);
    // v0.18.49 (the 2 Nov session's climbs): the path and end of the traversal we started, so the PC's CurrentPath is
    // cleared once it is over (a stale one sent the game's own cover climb elsewhere) and a climb that ends short is finished
    UObject* m_ourClimbSpec = nullptr;
    UObject* m_ourClimbEnd = nullptr;
    double m_ourClimbAtMs = 0;
    int m_ourClimbAction = 0;
    bool m_alignKicked = false;                  // v0.18.53 (A2): the 150 ms align step ran for this climb
    bool m_alignCalled = false;          // v0.18.55: the 450 ms ReachedPrecisePosition step ran for this climb
    int m_alignLogs = 0;
    int m_gameClimbLogs = 0;
    // v0.18.114 (WORKLIST_2026-11-10 S6, P3's gap jumps in 210Parking logged no position): where each custom action started
    // (for the finish line's distance and height change), and where a fall of our squadmate started (a drop of more than
    // 150 units is logged when it lands)
    FVector m_actionFrom;
    double m_actionAtMs = 0;
    double m_drawEndedFor = 0;                  // v0.21.69: the draw (custom action 12) ended by hand, by its start time
    double m_drawStartLogFor = 0;               // v0.21.70: the draw whose anim sets were logged at its start
    int m_drawEndLogs = 0;
    void EndStuckDraw(APawn* me, double now);   // v0.21.69
    bool m_wasFalling = false;
    FVector m_fallFrom;
    double m_fallAtMs = 0;
    int m_fallAction = 0;
    int m_dropLogs = 0;
    void ClearOurClimb(APawn* me);
    bool m_traversalWasInCover = false;
    double m_lightCheckMs = 0;
    int m_unarmedCoverLogs = 0;                  // v0.18.15 (L1)
    double m_storyWatchUntilMs = 0, m_storyWatchNextMs = 0;
    std::unordered_map<APawn*, std::string> m_storyWatchLast;
    void StoryWatchTick(double now);
    // v0.18.47 (000578, W46-1): while we play our squadmate, the host's Shepard copy (still naming our PC as its Controller)
    // doesn't fire on our fire input
    void FireBlockTick();
    APawn* m_noFireShepard = nullptr;
    bool m_noDamageWasOn = false;   // v0.18.89: its bCanBeDamaged before we turned it off
    int m_noFireLogs = 0;
};

} // namespace ME3Coop
