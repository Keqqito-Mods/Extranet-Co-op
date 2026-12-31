#pragma once
// v0.19.0 PortSquad (ME1/ME2): player slots, squadmate claims, possession, player transforms and vitals. The ME3
// SquadManager's core, on the PortGame interface.
//
// Slots: 0 = host (Shepard, never possessed), 1-2 = clients.
// Host:   owns the claim table. A claimed squadmate present in this world is a puppet of its player: AI off
//         (ME2 EnableAI(false, 64), ME1 BioAI_Inactive), moved by that client's transforms. Its health stays the
//         host's: the host sends every player's vitals.
// Client: possesses its claimed squadmate once it is in this world and in the host's (PlayerController.Possess; ME2
//         switches the AI off first). Our own Shepard then mirrors the host's Shepard (no collision: it touches no
//         triggers). Another client's squadmate is a puppet. Without a claim in a mission we watch the host (input
//         locked, our Shepard mirrors the host's); where no squad follows (the Normandy) everyone walks their own Shepard.

#include <cstdint>
#include <string>
#include <unordered_map>
#include <set>
#include <unordered_set>
#include <vector>

#include "Network/PacketDefs.hpp"
#include "EngineBridge.hpp"
#include "Interpolation.hpp"

namespace ME3Coop {

struct GameSnapshot;

class PortSquad {
public:
    static PortSquad& Get();
    void Initialize();
    void OnSessionStarted();
    void OnSessionEnded();
    void OnPlayerJoined(uint8_t slot);
    void OnPlayerLeft(uint8_t slot);
    void RefreshPawnCache();          // game thread, before the network dispatch
    void Tick();

    void RequestClaim(uint8_t id);    // client (game thread); 0 = release
    // v0.21.6 (ME2 B1: every crash at +0xbe3e7a came with a played squadmate at the helm): a client at the galaxy map plays its
    // Shepard; the squadmate is handed back here (its spot kept) and taken again after the helm is ours no more
    void HandBackForHelm();
    uint8_t ClaimOf(uint8_t slot) const { return slot < kMaxPlayers ? m_claims[slot] : 0; }
    bool IsClaimed(uint8_t id) const;
    const std::vector<uint8_t>& Available() const { return m_available; }
    bool HostInMission() const { return m_hostInMission; }

    APawn* FindCompanion(uint8_t id);       // the squadmate's pawn in this world (nullptr if none)
    APawn* PawnForSlot(uint8_t slot);       // what represents that player here
    APawn* LocalShepard();                  // Shepard in this world (the host's, mirrored on clients)
    const PlayerVitalsEntry* HostVitals() const { return m_haveVitals[0] ? &m_vitals[0] : nullptr; }   // the host's last numbers
    // ME2 v0.21.0: that player's interpolated transform now (false = none); read-only (ME2's HammerLE2 holds our copy of the host's
    // Hammerhead at the host's samples while we're on foot)
    bool RemoteSample(uint8_t slot, double nowMs, TransformSample& out) const { return slot < kMaxPlayers && m_remote[slot].Sample(nowMs, out); }
    bool IsPossessing() const { return m_possessed != nullptr; }
    APawn* PossessedPawn() const { return m_possessed; }
#if ME_GAME == 1
    // v0.21.397 (client): where our squadmate stood as the running lend began in a mission; false when none runs
    bool StoodBeforeLend(FVector& at) const {
        if (!m_stoodPawn || m_possessed || m_stoodEpoch != EngineBridge::Get().WorldEpoch()) return false;
        at = m_stoodPos;
        return true;
    }
#endif
    APawn* HubBody() const { return m_body; }   // ME1 v0.21.265: client, ME1 hubs: the squadmate that follows our hidden Shepard (else nullptr)
    AController* CompanionAI() const;   // ME1 v0.21.6: client: the AI our possessed squadmate had
    bool MyDownSeen() const { return m_downLocked; }   // ME1 v0.21.334 (DownPoseLE1): client: the host has our squadmate down
    APawn* ShepardMirror() const { return m_mirror; }   // ME1 v0.21.3: client: our Shepard while it mirrors the host's (else nullptr)
    bool IsLivePawn(const APawn* p) const;
    bool IsPuppet(APawn* p) const { return m_puppets.count(p) != 0; }
    const std::unordered_set<APawn*>& Puppets() const { return m_puppets; }   // v0.19.80 (ME2): PortScenes' loop hold
    // v0.19.95 (ME2 host, hubs): where a squadmate stood when a player first took it in this world (its own station)
    bool HomeSpot(APawn* p, FVector& at, int32_t& yaw) const {
        auto it = m_homeSpots.find(p);
        if (it == m_homeSpots.end()) return false;
        at = it->second.first; yaw = it->second.second;
        return true;
    }
    bool IsPlayerPawn(APawn* p);            // Shepard or a claimed squadmate (not host-authoritative actors)
    uint8_t Identify(APawn* p);             // cached PortGame::Identify
    std::string PlayerName(uint8_t slot) const;
    const std::string& PossessionStatus() const { return m_status; }
    const PlayerVitalsEntry& MyVitals() const { return m_myVitals; }
    bool HostInCinematic() const { return m_hostCinematic; }
    void SetHostCinematic(bool on) { m_hostCinematic = on; }
    void FillSnapshot(GameSnapshot& s);
    void ProbeStatus();
    // PortBorrow: a slot's transforms change sender (its player <-> the host's story); client: our squadmate is ours again
    void SeekHomeRoom(uint8_t slot);   // v0.21.425 (ME1), host: the level hid that player's squadmate: show its own room instead
    void ResetRemote(uint8_t slot);
    double LastRemoteMs(uint8_t slot) const { return slot < kMaxPlayers ? m_remoteRecvMs[slot] : 0.0; }   // v0.21.272: when that slot's last position came; 0 = none since ResetRemote
    void EndLentPuppet(const char* why);
    // v0.20.5 (ME1 WORKLIST_2026-10-29 item 1): host: where that player's latest transform (its body's Shepard in ME1's
    // hubs, its squadmate elsewhere) puts it, if one came within `maxAgeMs`
    bool RecentPosition(uint8_t slot, FVector& out, double maxAgeMs) const;
    bool RecentRotation(uint8_t slot, FRotator& out, double maxAgeMs) const;   // v0.21.374: the same sample's direction

    // Asks a streaming level loaded and shown (gives up on one our game hides again 6 times in 30 s); v0.20.9: public for PortCensus
    bool ShowLevel(const std::string& pkg, const std::string& why, double now);
    // v0.21.244 (ME1, 15 Dec people session note 1: loading screens every few seconds with Wrex claimed away from the cargo hold):
    // a body's room the game has just asked away while it is still in memory is asked back at once (each tick, and right after
    // a streaming trigger's touch), so the engine never unloads it and KeepBodyLevelsShown never has to load it from disk again
    void KeepBodyLevelsNow(const char* why);
    // v0.21.296 (ME1, me1-qa 003594: a client's late copy of the host's Chakwas talk 891 was interrupted 108 ms after it started, its
    // Shepard 1408 units away in another room; a streaming trigger's touch right after each such start (003571, 003588, 003594) asks
    // for the rooms of Shepard's own spot, and two natives of the talk's op (exe +0xc8bcf0, +0xc8d770) interrupt the talk it started,
    // most likely as its level goes away): the room of the host's talk we start here is kept like a body's
    // room (asked back at once while still loaded) from the start and as long as a non-ambient talk runs here, at least until untilMs
    void KeepTalkLevel(const std::string& pkg, double untilMs);
    static std::vector<std::string> TalkRoomLevels(const std::string& pkg);   // E330-1 (ME1): the walls, lights, props and sounds of a talk's room on the Normandy
private:
    PortSquad() = default;
    void HostTick(double now);
    void ClientTick(double now);
    void UpdatePossession(double now);
    void Release(const char* why);
#if ME_GAME == 1
    bool LevelLeaves(APawn* pawn) const;   // v0.21.360: its streaming level is to be unloaded or hidden
public:
    void ReleaseForSquadSwap();    // v0.21.381
    void ReleaseIfLevelLeaves();   // v0.21.360: client, after everything that streams levels
private:
#endif
    void BodyTick();                  // R2 (ME1 hubs): our squadmate as a body following our hidden Shepard
    void HostBodyTick(double now);    // v0.20.45 (ME1 F3): the host's Shepard as a body on a client's screen in ME1's hubs
    void EndBody(const char* why, bool keepUnselectable = false);
    void RestoreLentSelectable();
    void KeepBodyLevelsShown(double now);   // v0.20.5 (item 2): ME1 hubs: a player's squadmate's room stays shown
    void LogBodyMissing(uint8_t id);        // v0.20.5 (item 2): why our body isn't here (once per reason)
    void SendLocalTransform(double now);
    void ApplyRemoteTransforms(double now);
    void SetPuppet(APawn* pawn, bool puppet);
    void SetShepardMirror(APawn* pawn);
    void RefreshAvailable();
    void BroadcastRoster();
    void BroadcastVitals();
    void ApplyVitals(const PlayerVitalsPacket& p);
    void HandleTransform(uint8_t fromSlot, const PawnTransformPacket& p);
    void HandleClaimRequest(uint8_t fromSlot, const SelectSquadmateRequestPacket& p);
    void HandleClaimResponse(const SelectSquadmateResponsePacket& p);
    void HandleRoster(const SquadRosterResponsePacket& p);
    void ResetWorld();
    void AutoClaim(double now);
    void WeaponTick(double now);
    void ApplyRemoteWeapon(uint8_t slot, APawn* pawn, double now);   // v0.19.10 (item 9)
    // v0.20.28 (ME1 QA's 000630: "Tali'Zorah nar Rayya / Talk" over Player 2's Tali on the host in Port Hanshan): in a mission,
    // other players' claimed squadmates are unselectable here (ME1's use/select flag, not its combat-targetable one)
    void OthersSelectTick();
    std::unordered_set<APawn*> m_othersUnselectable;

    uint8_t m_claims[kMaxPlayers] = {};
    std::vector<uint8_t> m_available;
    bool m_hostInMission = false;
    double m_rosterRecvMs = 0;   // v0.21.123 (ME2 host body): when the host's last roster came (clients)
    uint64_t m_rosterSquadEpoch = ~0ull;   // v0.21.125 (ME2 host body): the world in which the host's roster last listed a squad
    bool m_hostCinematic = false;
    bool m_lentSceneLogged = false;   // v0.21.57
    bool m_otherMapLogged = false;   // v0.21.163: the host's transforms held while it is on another map
    InterpolationBuffer m_remote[kMaxPlayers];
    bool HostPlayerLive(uint8_t slot, double now, APawn* pawn);   // v0.20.83
    std::set<uint8_t> m_waitLogged;   // v0.20.82: host: slots whose claimed squadmate keeps its AI until they are in our world (logged once)
    double m_remoteRecvMs[kMaxPlayers] = {};
    std::string m_names[kMaxPlayers];
    bool m_online[kMaxPlayers] = {};
    PlayerVitalsEntry m_vitals[kMaxPlayers] = {};
    bool m_haveVitals[kMaxPlayers] = {};
    bool m_loggedDown[kMaxPlayers] = {};
    PlayerVitalsEntry m_myVitals{};
    void HoldShieldLead(double now);                    // v0.21.273 (F4377-1)
    double m_myVitalsMs = 0, m_hostShieldRiseMs = 0;    // when the host's last numbers for us came, and when its shields last rose
    int m_shieldLeadLogs = 0;
    uint32_t m_seq = 0;
    double m_lastSendMs = 0, m_lastRosterMs = 0, m_lastVitalsMs = 0, m_lastAvailMs = 0;
    bool m_rosterDirty = false;
    std::string m_status;

    // World pointers (valid within one world epoch)
    uint64_t m_epoch = 0;
    std::vector<APawn*> m_pawns;
    std::unordered_map<APawn*, uint8_t> m_ident;
    APawn* m_possessed = nullptr;
    APawn* m_originalShepard = nullptr;
    AController* m_companionAI = nullptr;
    int32_t m_companionAISlot = -1;             // ME1 .399: its GObjects slot, class and name: another object can sit at its address later
    UClass* m_companionAIClass = nullptr;
    Sdk::FNameRaw m_companionAIName{};
    bool m_compHadPickup = false;               // bCanPickupInventory on our squadmate before we set it
    // v0.19.21 (docs/LE2/WORKLIST_2026-10-29b): was our squadmate in the squad before our Possess? ME2's
    // BioPlayerController.Possess adds the pawn to the squad (SFXGame.txt), so a hub squadmate is "in the squad" at the
    // hand-back only because we possessed it; re-adding it then made our Normandy a mission.
    bool m_compWasInSquad = false;
    int m_lastInMission = -1;                   // the world's InMission() last tick (-1 new world), logged when it flips
    double m_nextPossessMs = 0;
    std::unordered_set<APawn*> m_puppets;
    std::unordered_map<APawn*, std::pair<FVector, int32_t>> m_homeSpots;   // v0.19.95
    APawn* m_mirror = nullptr;                  // client: our Shepard, mirroring the host's
    bool m_mirrorHadCollide = true, m_mirrorHadBlock = true;
    bool m_watching = false;                    // client: no claim in a mission: input locked, camera on the mirror
    bool m_warnedFar[kMaxPlayers] = {};
    double m_autoClaimMs = 0;
    uint64_t m_autoClaimEpoch = 0;
    double m_claimMissingSinceMs = 0;           // client: our claim isn't in the host's squad here since
    bool m_downLocked = false;
    APawn* m_flooredCopy = nullptr;             // client: our copy of the host's Shepard, kept at 1 health or more (compared first)
    // R2: client, ME1 hubs: our squadmate's pawn as our body (AI off, no collision); our Shepard hidden outside scenes
    APawn* m_body = nullptr;
    APawn* m_bodyShepard = nullptr;
    bool m_bodyHadCollide = true, m_bodyHadBlock = true, m_bodyShowsShepard = false;
public:
    static bool OnTalkStage(APawn* pawn);   // ME1 (v0.21.412; public since .413): the running talk has this pawn on its stage
private:
    bool m_bodyStaged = false;   // ME1 v0.21.412 (E249-1): the running talk has our body on its stage: it stays shown there
    APawn* m_lentUnselectable = nullptr;        // v0.19.8 (E3.2): our body, lent: it stays unselectable until it comes back
    // v0.20.5 (item 2): the streaming level each player's squadmate stood in (client: ours only), kept shown in ME1's hubs
    std::string m_bodyLevel[kMaxPlayers];
    uint8_t m_bodyLevelId[kMaxPlayers] = {};   // v0.21.26: the squadmate m_bodyLevel was found for
    // v0.21.21 (ME1, the user's second fix queue item 2: on the Normandy only squadmates whose room our game showed could be
    // claimed): every squadmate body (a hench_* BioPawn with a controller the deck doesn't hide) seen in a loaded room of this
    // world, by id, with its room; kept for the world, so one whose room is unloaded again stays claimable and its room is known
    std::unordered_map<uint8_t, std::string> m_hubSeen;
    uint64_t m_hubSeenEpoch = 0;
    double m_hubSeenMs = 0;
    void ScanHubSquad(double now);
    double m_hubRoomsAskedMs = 0;   // v0.21.23: when they were asked (a report 10 s on)
    bool m_hubRoomsAsked = false;   // v0.21.22 (ME1): the Normandy's squadmate rooms asked loaded (not shown) in this world
    struct BodyLevelShows { int total = 0, inWindow = 0; double windowMs = 0; bool gaveUp = false; double pauseUntilMs = 0; };
    double m_bodyGoneMs = 0;
#if ME_GAME == 1
    void StepAsideFromHost(APawn* shepard, double now);   // v0.21.303
    bool m_bodySceneSeen = false;                         // v0.21.305: a scene showed our Shepard while we have this body
    bool m_stepAfterScene = false;                        // v0.21.305: armed again by a scene's end
    double m_bodyTakenMs = 0;                             // when we took our body, until the check is done
#endif
    FVector m_bodyHomePos; FRotator m_bodyHomeRot; bool m_bodyHasHome = false;   // v0.21.27: where our body stood when we took it   // v0.21.21: when our body left our pawn list (its room hidden), for the grace below
    std::unordered_map<std::string, BodyLevelShows> m_bodyLevelShows;   // level -> our shows of it in this world
    double m_lastBodyLevelMs = 0;
    // v0.21.244: KeepBodyLevelsNow's streaming-level objects (per slot, for m_bodyLevel's package, in one world) and its count
    UObject* m_bodyLevelLs[kMaxPlayers] = {};
    std::string m_bodyLevelLsPkg[kMaxPlayers];
    uint64_t m_bodyLevelLsEpoch = 0;
    int m_keptNow = 0, m_keptInWindow = 0;
    double m_keptWindowMs = 0, m_keptPauseUntilMs = 0;
    std::string m_talkLevelPkg;   // v0.21.296: KeepTalkLevel's room, its streaming-level object, world and end
    UObject* m_talkLevelLs = nullptr;
    uint64_t m_talkLevelEpoch = 0;
    double m_talkLevelUntilMs = 0;
    int m_talkKept = 0;
    std::vector<UObject*> m_talkMates;   // E330-1: the streaming levels of TalkRoomLevels, kept shown with it
    double m_hostBodyWantMs = 0;   // v0.20.47: since when the host body has been wanted (shown after 1 s)
    std::string m_bodyMissingWhy;
    // v0.20.35 (F2): a hub body standing in an action station is asked to leave it (exit, then combat exit after 3 s)
    struct StationLeave { double sinceMs = 0; int step = 0; uint64_t epoch = 0; };
    std::unordered_map<APawn*, StationLeave> m_stationLeave;
    int m_stationLogs = 0;
    void StationTick(APawn* body, double now);
    // v0.19.23 (docs/LE2/WORKLIST_2026-10-31 item 8: "no squadmates available on the Normandy"): ME2 hubs list only the
    // squadmates whose room our game shows; these are the ones standing in loaded rooms it hides (GObjects, every 5 s)
    std::vector<APawn*> m_hiddenSquad;
    double m_hiddenSquadMs = 0, m_lastClaimLevelMs = 0;
    void RefreshHiddenSquad(double now);
    APawn* HiddenSquadmate(uint8_t id);
    void KeepClaimLevelsShown(double now);   // ME2 hubs: a claimed squadmate's room stays shown (host: every player's; client: ours)
    // R3: a hub lend took our squadmate from here; control comes back here
    bool m_preLendValid = false;
    FVector m_preLendPos;
    int32_t m_preLendYaw = 0;
    bool m_preLendHostValid = false;      // ME2 v0.21.187: where the host's Shepard stood when we kept the spot
    FVector m_preLendHostPos;
#if ME_GAME == 1   // v0.21.382: where our squadmate and the host's Shepard stood as a lend began in a mission
    APawn* m_stoodPawn = nullptr;
    uint64_t m_stoodEpoch = 0;
    FVector m_stoodPos{}, m_stoodHostPos{};
#endif
    bool m_lendGiveBack = false;          // ME2 v0.21.188: a hub lend/watch took our squadmate; the next possession is its give-back
    uint64_t m_lendGiveBackEpoch = 0;     // ... in this world only
    double m_giveBackWaitMs = 0.0;        // ME2 v0.21.189: since when a give-back waits for a floor beside the host (0 = not waiting)
    int ShowHostArtLevels(double now);    // v0.21.189: the art levels (bioa_) the host shows and we don't, shown here; returns how many asked
    double m_preLendCheckMs = 0;          // v0.19.97: a check 2 s after the restore
    APawn* m_preLendCheckPawn = nullptr;
    // v0.19.0: the host's special section (Hammerhead, Mako): its EGameModes number, 0 = none.
    uint8_t m_hostSpecialMode = 0;
    bool m_ownJoker = false;     // v0.21.281 (ME2), client: our own game is in the attack (PortSave::JokerTick)
    bool m_hostJoker = false;    // v0.21.280 (ME2): the host plays the Collectors' attack on the Normandy (Joker); the roster's hostSpecialMode 200
    double m_specialEndMs = 0;   // v0.21.278 (ME1, me1-qa 003369): when the host's special section ended here (client)
    // v0.21.282 (ME1, me1-qa 003419 vs 003390): the host's own squad is Shepard alone here (a hub zone; its squadmates stand as
    // hub bodies). Host: computed with the roster; client: from the roster's inMission bit 0x2, and since when.
    bool m_hostSoloSquad = false;
    double m_hostSoloSinceMs = 0;
    int m_soloMirrorLogs = 0;
    double m_ourSquadSinceMs = 0;        // ME1 v0.21.301: since when our own squad here has held squadmates (0: it has none)
    uint64_t m_ourSquadEpoch = 0;
    double m_soloAheadLoggedMs = 0;
    void EndWatchInHub(double now);         // v0.21.315 (ME1 client): a mission's watch ends when its map becomes a hub
    void MirrorHostSoloSquad(double now);   // ME1 client: our squad's leftovers go as the host's did
    // Weapons: host: what each client's squadmate holds there; client (v0.19.10): what the host's Shepard (slot 0) and the
    // other players' squadmates hold; m_sentWeapon: what we sent last.
    std::string m_remoteWeapon[kMaxPlayers];
    uint8_t m_remoteWeaponFor[kMaxPlayers] = {};   // v0.19.22: the claim a weapon was reported for
    double m_weaponAppliedMs[kMaxPlayers] = {};
    bool m_warnedWeapon[kMaxPlayers] = {};
    uint8_t m_weaponMisses[kMaxPlayers] = {};      // v0.19.24: tries in a row that found no such weapon
    std::string m_sentWeapon;
    APawn* m_sentWeaponPawn = nullptr;
    double m_lastWeaponCheckMs = 0;
    double m_weaponResendMs = 0;              // host: everyone's weapons again every 5 s (v0.19.10)
    int m_weaponLogs = 0;
public:
    uint8_t HostSpecialMode() const { return m_hostSpecialMode; }
    void SetOwnJoker(bool on) { m_ownJoker = on; }
    bool HostPlaysJoker() const { return m_hostJoker; }   // v0.21.281 (ME2)
#if ME_GAME == 2
    static bool JokerLevelShown();                        // our own game shows the attack on the Normandy
#endif
};

} // namespace ME3Coop
