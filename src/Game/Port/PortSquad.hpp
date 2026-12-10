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
    // ME2 v0.21.0: that player's interpolated transform now (false = none); read-only (ME2's HammerLE2 holds our copy of the host's
    // Hammerhead at the host's samples while we're on foot)
    bool RemoteSample(uint8_t slot, double nowMs, TransformSample& out) const { return slot < kMaxPlayers && m_remote[slot].Sample(nowMs, out); }
    bool IsPossessing() const { return m_possessed != nullptr; }
    APawn* PossessedPawn() const { return m_possessed; }
    AController* CompanionAI() const { return m_companionAI; }   // ME1 v0.21.6: client: the AI our possessed squadmate had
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
    void ResetRemote(uint8_t slot);
    void EndLentPuppet(const char* why);
    // v0.20.5 (ME1 WORKLIST_2026-10-29 item 1): host: where that player's latest transform (its body's Shepard in ME1's
    // hubs, its squadmate elsewhere) puts it, if one came within `maxAgeMs`
    bool RecentPosition(uint8_t slot, FVector& out, double maxAgeMs) const;

    // Asks a streaming level loaded and shown (gives up on one our game hides again 6 times in 30 s); v0.20.9: public for PortCensus
    bool ShowLevel(const std::string& pkg, const std::string& why, double now);
private:
    PortSquad() = default;
    void HostTick(double now);
    void ClientTick(double now);
    void UpdatePossession(double now);
    void Release(const char* why);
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
    void HoldHostCopy();                        // v0.21.65 (ME2): client tick
    void ReleaseHoldRegen(bool live);           // v0.21.66 (ME2): the held copy's regen back (live) or forgotten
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
    bool m_hostCinematic = false;
    bool m_lentSceneLogged = false;   // v0.21.57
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
    // v0.21.65 (ME2, me2-qa 002185): client: our copy of the host's Shepard while the host is down or dead, held at the host's
    // numbers every tick (its own regen climbed ~25 health between the 250 ms vitals)
    APawn* m_hostCopyHold = nullptr;
    float m_holdHealth = 1.0f, m_holdShields = 0.0f;
    bool m_holdLogged = false;
    int m_holdTicks = 0;
    double m_holdLastMs = 0;                    // v0.21.66
    UObject* m_holdRegenModule = nullptr;       // v0.21.66: the regen we switched off on the held copy
    float m_holdRegenRate = 0;
    bool m_holdEffectHeld = false;
    // R2: client, ME1 hubs: our squadmate's pawn as our body (AI off, no collision); our Shepard hidden outside scenes
    APawn* m_body = nullptr;
    APawn* m_bodyShepard = nullptr;
    bool m_bodyHadCollide = true, m_bodyHadBlock = true, m_bodyShowsShepard = false;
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
    FVector m_bodyHomePos; FRotator m_bodyHomeRot; bool m_bodyHasHome = false;   // v0.21.27: where our body stood when we took it   // v0.21.21: when our body left our pawn list (its room hidden), for the grace below
    std::unordered_map<std::string, BodyLevelShows> m_bodyLevelShows;   // level -> our shows of it in this world
    double m_lastBodyLevelMs = 0;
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
    double m_preLendCheckMs = 0;          // v0.19.97: a check 2 s after the restore
    APawn* m_preLendCheckPawn = nullptr;
    // v0.19.0: the host's special section (Hammerhead, Mako): its EGameModes number, 0 = none.
    uint8_t m_hostSpecialMode = 0;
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
};

} // namespace ME3Coop
