#pragma once
// Who may send what. Enforced in NetTransport (network thread) before a packet is
// queued for game code, so handlers never see a packet from the wrong direction,
// of the wrong size, or from a peer that has not completed the handshake.

#include <cstddef>
#include <cstdint>
#include "PacketDefs.hpp"
#include "Util/Validation.hpp"

namespace ME3Coop {

enum PacketOrigin : uint8_t {
    FromClient = 1 << 0,   // client -> host
    FromHost   = 1 << 1,   // host -> client
};

struct PacketRule {
    uint8_t origins = 0;          // bitmask of PacketOrigin
    size_t minSize = 0;
    size_t maxSize = 0;
    bool preHandshake = false;    // may arrive before the handshake completes
};

inline PacketRule GetPacketRule(PacketType t) {
    switch (t) {
        case PacketType::Ping:
        case PacketType::Pong:
            return { FromClient | FromHost, sizeof(PingPacket), sizeof(PingPacket), true };
        case PacketType::HandshakeRequest:
            return { FromClient, kHandshakeRequestV1Size, sizeof(HandshakeRequestPacket), true };   // 411/429: old sizes still answered
        case PacketType::HandshakeResponse:
            return { FromHost, sizeof(HandshakeResponsePacket), sizeof(HandshakeResponsePacket), true };
        case PacketType::SquadRosterQuery:
            return { FromClient, sizeof(SquadRosterQueryPacket), sizeof(SquadRosterQueryPacket), false };
        case PacketType::SquadRosterResponse:
            return { FromHost, sizeof(SquadRosterResponsePacket), sizeof(SquadRosterResponsePacket), false };
        case PacketType::SelectSquadmateRequest:
            return { FromClient, sizeof(SelectSquadmateRequestPacket), sizeof(SelectSquadmateRequestPacket), false };
        case PacketType::SelectSquadmateResponse:
            return { FromHost, sizeof(SelectSquadmateResponsePacket), sizeof(SelectSquadmateResponsePacket), false };
        case PacketType::SaveStateRequest:
            return { FromClient, sizeof(SaveStateRequestPacket), sizeof(SaveStateRequestPacket), false };
        case PacketType::SaveStateResponse:
            return { FromHost, sizeof(SaveStateHeaderPacket) + 1, sizeof(SaveStateHeaderPacket) + kMaxSaveFileBytes, false };
        case PacketType::HostSaveChanged:
            return { FromHost, sizeof(HostSaveChangedPacket), sizeof(HostSaveChangedPacket), false };
        case PacketType::PawnTransformSync:
            return { FromClient | FromHost, sizeof(PawnTransformPacket), sizeof(PawnTransformPacket), false };
        case PacketType::PlayerVitalsSync:
            return { FromHost, sizeof(PlayerVitalsPacket), sizeof(PlayerVitalsPacket), false };
        case PacketType::WeaponFireState:
            return { FromClient | FromHost, sizeof(WeaponFireStatePacket), sizeof(WeaponFireStatePacket), false };
        case PacketType::ShotFired:
            return { FromClient | FromHost, sizeof(ShotFiredPacket), sizeof(ShotFiredPacket), false };
        case PacketType::PowerCastRequest:
            return { FromClient, sizeof(PowerCastRequestPacket), sizeof(PowerCastRequestPacket), false };
        case PacketType::DamageReport:
            return { FromClient, sizeof(DamageReportPacket), sizeof(DamageReportPacket), false };
        case PacketType::PowerListSync:
            return { FromHost, sizeof(PowerListPacket), sizeof(PowerListPacket), false };
        case PacketType::PowerCastResult:
            return { FromHost, sizeof(PowerCastResultPacket), sizeof(PowerCastResultPacket), false };
        case PacketType::LogRequest:
            return { FromClient, sizeof(LogRequestPacket), sizeof(LogRequestPacket), false };
        case PacketType::LogResponse:
            return { FromHost, sizeof(LogResponseHeader), sizeof(LogResponseHeader) + kMaxLogBytes, false };
        case PacketType::ChatMessage:
            return { FromClient | FromHost, sizeof(ChatMessagePacket), sizeof(ChatMessagePacket), false };
        case PacketType::PingMarker:
            return { FromClient | FromHost, sizeof(PingMarkerPacket), sizeof(PingMarkerPacket), false };
        case PacketType::EnemySnapshotSync:
            return { FromHost, sizeof(EnemySnapshotHeader),
                     sizeof(EnemySnapshotHeader) + kMaxEnemiesPerPacket * sizeof(EnemySnapshotEntry), false };
        case PacketType::DialogueStateSync:
            return { FromHost, sizeof(DialogueStatePacket), sizeof(DialogueStatePacket), false };
        case PacketType::CutsceneStateSync:
            return { FromHost, sizeof(CutsceneStateSyncPacket), sizeof(CutsceneStateSyncPacket), false };
        case PacketType::LevelStreamRequest:
            return { FromHost, sizeof(LevelTransitionPacket), sizeof(LevelTransitionPacket), false };
        case PacketType::SubLevelStreamingSync:
            return { FromHost, sizeof(SubLevelStreamingHeader),
                     sizeof(SubLevelStreamingHeader) + kMaxSubLevels * sizeof(SubLevelEntry), false };
        case PacketType::KismetEventFired:
            return { FromHost, sizeof(KismetEventPacket), sizeof(KismetEventPacket), false };
        case PacketType::FractureHit:           // protocol 430
#if ME_GAME == 3
            // ME3 protocol 451 (v0.18.73, QA review O3): a client's own shot breaks glass on the host too
            return { FromClient | FromHost, sizeof(FractureHitPacket), sizeof(FractureHitPacket), false };
#else
            return { FromHost, sizeof(FractureHitPacket), sizeof(FractureHitPacket), false };
#endif
        case PacketType::EnemyFire:             // protocol 430
            return { FromHost, sizeof(EnemyFirePacket), sizeof(EnemyFirePacket), false };
        case PacketType::KismetOpStart:         // protocol 430
            return { FromHost, sizeof(KismetOpStartPacket), sizeof(KismetOpStartPacket), false };
        case PacketType::KismetOpBind:          // protocol 431
            return { FromHost, sizeof(KismetOpBindPacket), sizeof(KismetOpBindPacket), false };
        case PacketType::HubUseResult:          // protocol 433
            return { FromHost, sizeof(HubUseResultPacket), sizeof(HubUseResultPacket), false };
        case PacketType::HubScene:              // protocol 433
            return { FromHost, sizeof(HubScenePacket), sizeof(HubScenePacket), false };
        case PacketType::ReviveRequest:
            return { FromClient, sizeof(ReviveRequestPacket), sizeof(ReviveRequestPacket), false };
        case PacketType::ConnectionStats:
            return { FromHost, sizeof(ConnectionStatsPacket), sizeof(ConnectionStatsPacket), false };
        case PacketType::SquadRankRequest:      // protocol 422
            return { FromClient, sizeof(SquadRankRequestPacket), sizeof(SquadRankRequestPacket), false };
        case PacketType::SquadRankResult:
            return { FromHost, sizeof(SquadRankResultPacket), sizeof(SquadRankResultPacket), false };
        case PacketType::StoryBorrow:           // protocol 426
            return { FromHost, sizeof(StoryBorrowPacket), sizeof(StoryBorrowPacket), false };
        case PacketType::StoryTakeBack:         // protocol 428
            return { FromClient, sizeof(StoryTakeBackPacket), sizeof(StoryTakeBackPacket), false };
        case PacketType::EnemyInfoRequest:      // protocol 428
            return { FromClient, sizeof(EnemyInfoRequestPacket), sizeof(EnemyInfoRequestPacket), false };
        case PacketType::EnemyInfo:
            return { FromHost, sizeof(EnemyInfoPacket), sizeof(EnemyInfoPacket), false };
        case PacketType::IntroState:            // protocol 427
            return { FromHost, sizeof(IntroStatePacket), sizeof(IntroStatePacket), false };
        case PacketType::IntroReady:
            return { FromClient, sizeof(IntroReadyPacket), sizeof(IntroReadyPacket), false };
        case PacketType::PurchaseRequest:       // protocol 427
            return { FromClient, sizeof(PurchaseRequestPacket), sizeof(PurchaseRequestPacket), false };
        case PacketType::PurchaseResult:
            return { FromHost, sizeof(PurchaseResultPacket), sizeof(PurchaseResultPacket), false };
        case PacketType::LoadoutRequest:        // protocol 426
            return { FromClient, sizeof(LoadoutRequestPacket), sizeof(LoadoutRequestPacket), false };
        case PacketType::LoadoutState:
            return { FromHost, sizeof(LoadoutStatePacket), sizeof(LoadoutStatePacket), false };
        case PacketType::SquadUpgradeRequest:   // protocol 420
            return { FromClient, sizeof(SquadUpgradeRequestPacket), sizeof(SquadUpgradeRequestPacket), false };
        case PacketType::SquadUpgradeResult:
            return { FromHost, sizeof(SquadUpgradeResultPacket), sizeof(SquadUpgradeResultPacket), false };
        case PacketType::ExtraEnemy:        // protocol 420
            return { FromHost, sizeof(ExtraEnemyPacket), sizeof(ExtraEnemyPacket), false };
        case PacketType::MeleeAction:       // protocol 420
            return { FromClient, sizeof(MeleeActionPacket), sizeof(MeleeActionPacket), false };
        case PacketType::SyncGrab:
            return { FromHost, sizeof(SyncGrabPacket), sizeof(SyncGrabPacket), false };
        case PacketType::PowerComboFx:      // protocol 420
            return { FromHost, sizeof(PowerComboFxPacket), sizeof(PowerComboFxPacket), false };
        case PacketType::PowerCastFx:       // protocol 434
            return { FromHost, sizeof(PowerCastFxPacket), sizeof(PowerCastFxPacket), false };
        case PacketType::EnemyReaction:     // protocol 437
            return { FromHost, sizeof(EnemyReactionPacket), sizeof(EnemyReactionPacket), false };
        case PacketType::WeaponModRequest:  // protocol 436
            return { FromClient, sizeof(WeaponModRequestPacket), sizeof(WeaponModRequestPacket), false };
        case PacketType::WeaponModResult:
            return { FromHost, sizeof(WeaponModResultPacket), sizeof(WeaponModResultPacket), false };
        case PacketType::OutfitRequest:
            return { FromClient, sizeof(OutfitRequestPacket), sizeof(OutfitRequestPacket), false };
        case PacketType::OutfitResult:
            return { FromHost, sizeof(OutfitResultPacket), sizeof(OutfitResultPacket), false };
        case PacketType::DialogueVote:      // protocol 422
            return { FromClient, sizeof(DialogueVotePacket), sizeof(DialogueVotePacket), false };
        case PacketType::PlotDelta:         // protocol 421
            return { FromHost, sizeof(PlotDeltaPacket), sizeof(PlotDeltaPacket), false };
        case PacketType::PlotBoolWords:
            return { FromHost, sizeof(PlotBoolWordsPacket), sizeof(PlotBoolWordsPacket), false };
        case PacketType::PlotResyncRequest:
            return { FromClient, sizeof(PlotResyncRequestPacket), sizeof(PlotResyncRequestPacket), false };
        case PacketType::GalaxyState:       // protocol 420; ME3 458 / ME1+ME2 508: a client pilot's own map too (the helm)
            return { FromClient | FromHost, sizeof(GalaxyStatePacket), sizeof(GalaxyStatePacket), false };
        case PacketType::PickupRequest:     // protocol 420
            return { FromClient, sizeof(PickupRequestPacket), sizeof(PickupRequestPacket), false };
        case PacketType::PickupTaken:
            return { FromHost, sizeof(PickupTakenPacket), sizeof(PickupTakenPacket), false };
        case PacketType::PickupStore:       // protocol 435
            return { FromHost, sizeof(PickupStorePacket), sizeof(PickupStorePacket), false };
        case PacketType::HostMenuState:     // protocol 437
            return { FromHost, sizeof(HostMenuStatePacket), sizeof(HostMenuStatePacket), false };
        case PacketType::SquadRegenRules:   // protocol 437
            return { FromHost, sizeof(SquadRegenRulesPacket), sizeof(SquadRegenRulesPacket), false };
        case PacketType::HitFlash:          // protocol 439
            return { FromHost, sizeof(HitFlashPacket), sizeof(HitFlashPacket), false };
        case PacketType::LearnPowerRequest: // protocol 439
            return { FromClient, sizeof(LearnPowerRequestPacket), sizeof(LearnPowerRequestPacket), false };
        case PacketType::LearnPowerResult:  // protocol 439
            return { FromHost, sizeof(LearnPowerResultPacket), sizeof(LearnPowerResultPacket), false };
        case PacketType::WorldStreamStates: // ME3 protocol 448
            return { FromHost, sizeof(WorldStreamStatesPacket), sizeof(WorldStreamStatesPacket), false };
        case PacketType::BodyAnim:          // ME3 protocol 449
            return { FromClient | FromHost, sizeof(BodyAnimPacket), sizeof(BodyAnimPacket), false };
        case PacketType::KismetOpResult:    // ME3 protocol 455
            return { FromHost, sizeof(KismetOpResultPacket), sizeof(KismetOpResultPacket), false };
        case PacketType::OpNetDigest:       // ME3 protocol 456 (the ports when they send it)
            return { FromClient | FromHost, sizeof(OpNetDigestHeader), sizeof(OpNetDigestHeader) + kOpNetMaxEntries * sizeof(OpNetEntry), false };
        case PacketType::StateDigest:       // ME3 protocol 460 (the ports when they send it)
            return { FromClient | FromHost, sizeof(StateNetDigestHeader), sizeof(StateNetDigestHeader) + kStateNetMaxEntries * sizeof(StateNetEntry), false };
        case PacketType::MakoGunner:        // ME1 protocol 506 (v0.20.113, D2): seat wish, aim, fire (C -> H); the seat state (H -> C)
            return { FromClient | FromHost, sizeof(MakoGunnerPacket), sizeof(MakoGunnerPacket), false };
        case PacketType::Helm:              // ME3 458, ME1/ME2 508: the galaxy map's helm (Request/Release C -> H, State H -> C)
            return { FromClient | FromHost, sizeof(HelmPacket), sizeof(HelmPacket), false };
        case PacketType::GalaxyAction:      // ME3 458, ME1/ME2 508: a client pilot's travel, survey, landing, resource or purchase
            return { FromClient, sizeof(GalaxyActionPacket), sizeof(GalaxyActionPacket), false };
        case PacketType::GalaxyActionResult:
            return { FromHost, sizeof(GalaxyActionResultPacket), sizeof(GalaxyActionResultPacket), false };
        case PacketType::OwnVehicleState:   // ME2 512: the host's copy of a client's own vehicle
            return { FromHost, sizeof(OwnVehicleStatePacket), sizeof(OwnVehicleStatePacket), false };
        case PacketType::HostMissionFailed: // ME2 519: the host's mission-failed screen, on or left
            return { FromHost, sizeof(HostMissionFailedPacket), sizeof(HostMissionFailedPacket), false };
        case PacketType::KismetOpSeek:      // ME1 521: a host matinee's position for a late copy
            return { FromHost, sizeof(KismetOpSeekPacket), sizeof(KismetOpSeekPacket), false };
        case PacketType::ShepardLook:       // ME1 511: the host's Shepard's armour and helmet
            return { FromHost, sizeof(ShepardLookPacket), sizeof(ShepardLookPacket), false };
        case PacketType::GalaxyNotice:      // ME1/ME2 515: a galaxy-map message the host's game showed
            return { FromHost, sizeof(GalaxyNoticePacket), sizeof(GalaxyNoticePacket), false };
        case PacketType::Grenade:           // ME1 524: the host's grenades (H -> C), a client's throw (C -> H)
            return { FromClient | FromHost, sizeof(GrenadePacket), sizeof(GrenadePacket), false };
        case PacketType::EnemyCastFx:       // ME1/ME2 516: a host enemy's power on the clients' copies
            return { FromHost, sizeof(EnemyCastFxPacket), sizeof(EnemyCastFxPacket), false };
        case PacketType::KismetUseRequest:
            return { FromClient, sizeof(KismetUseRequestPacket), sizeof(KismetUseRequestPacket), false };
        case PacketType::DialogueChoice:
            return { FromHost, sizeof(DialogueChoicePacket), sizeof(DialogueChoicePacket), false };
        case PacketType::CompanionWeapon:
            // protocol 438 (ME3 v0.18.9, WORKLIST_2026-10-22c N2; ME1/ME2 protocol 501, v0.19.10): the host also sends its
            // Shepard's weapon and relays each player's (playerIndex = whose), so every screen shows everyone's switches
            return { FromClient | FromHost, sizeof(CompanionWeaponPacket), sizeof(CompanionWeaponPacket), false };
        case PacketType::DoorStateSync:
            return { FromHost, sizeof(DoorStateHeader),
                     sizeof(DoorStateHeader) + kMaxDoorsPerPacket * sizeof(DoorStateEntry), false };
    }
    return {};   // unknown type: origins == 0 -> rejected
}

enum class PacketVerdict : uint8_t {
    Accept,
    UnknownType,
    WrongDirection,
    BadSize,
    NotAuthenticated,
};

// `fromHost` = the packet was sent by the host (i.e. we are a client receiving it).
inline PacketVerdict CheckPacket(const uint8_t* data, size_t size, bool fromHost, bool senderAuthenticated) {
    if (!data || size < 1) return PacketVerdict::BadSize;
    PacketRule r = GetPacketRule(static_cast<PacketType>(data[0]));
    if (r.origins == 0) return PacketVerdict::UnknownType;
    if (!(r.origins & (fromHost ? FromHost : FromClient))) return PacketVerdict::WrongDirection;
    if (size < r.minSize || size > r.maxSize) return PacketVerdict::BadSize;
    if (!r.preHandshake && !senderAuthenticated) return PacketVerdict::NotAuthenticated;

    // Variable-length packets: the declared count must match the byte length exactly.
    const auto type = static_cast<PacketType>(data[0]);
    if (type == PacketType::HandshakeRequest) {
        // Exactly the pre-411 or 411-428 form (answered with a version mismatch) or the current one.
        if (size != kHandshakeRequestV1Size && size != kHandshakeRequestV2Size && size != sizeof(HandshakeRequestPacket))
            return PacketVerdict::BadSize;
    } else if (type == PacketType::LogResponse) {
        auto* h = reinterpret_cast<const LogResponseHeader*>(data);
        if (h->totalSizeBytes > kMaxLogBytes || size != sizeof(LogResponseHeader) + h->totalSizeBytes) return PacketVerdict::BadSize;
    } else if (type == PacketType::SaveStateResponse) {
        auto* h = reinterpret_cast<const SaveStateHeaderPacket*>(data);
        if (h->totalSizeBytes == 0 || h->totalSizeBytes > kMaxSaveFileBytes ||
            size != sizeof(SaveStateHeaderPacket) + h->totalSizeBytes) return PacketVerdict::BadSize;
    } else if (type == PacketType::EnemySnapshotSync) {
        auto* h = reinterpret_cast<const EnemySnapshotHeader*>(data);
        if (h->count > kMaxEnemiesPerPacket ||
            size != sizeof(EnemySnapshotHeader) + h->count * sizeof(EnemySnapshotEntry)) return PacketVerdict::BadSize;
    } else if (type == PacketType::SubLevelStreamingSync) {
        auto* h = reinterpret_cast<const SubLevelStreamingHeader*>(data);
        if (h->count > kMaxSubLevels ||
            size != sizeof(SubLevelStreamingHeader) + h->count * sizeof(SubLevelEntry)) return PacketVerdict::BadSize;
    } else if (type == PacketType::DoorStateSync) {
        auto* h = reinterpret_cast<const DoorStateHeader*>(data);
        if (h->count > kMaxDoorsPerPacket ||
            size != sizeof(DoorStateHeader) + h->count * sizeof(DoorStateEntry)) return PacketVerdict::BadSize;
    } else if (type == PacketType::WorldStreamStates) {
        if (reinterpret_cast<const WorldStreamStatesPacket*>(data)->count > kMaxWorldStreamStates) return PacketVerdict::BadSize;
    }
    return PacketVerdict::Accept;
}

inline const char* VerdictName(PacketVerdict v) {
    switch (v) {
        case PacketVerdict::Accept: return "accept";
        case PacketVerdict::UnknownType: return "unknown type";
        case PacketVerdict::WrongDirection: return "wrong direction";
        case PacketVerdict::BadSize: return "bad size";
        case PacketVerdict::NotAuthenticated: return "not authenticated";
    }
    return "?";
}

// v0.16.0 (protocol 429): is a handshake (of the current size) from the same game as this build? The three games
// share protocol numbers, so the host checks this right after the protocol version.
inline bool HandshakeGameMatches(const HandshakeRequestPacket& r) { return r.gameId == GameInfo::kGameId; }

// v0.17.0 (user request 2026-10-18; the Mars-to-Citadel session ran host v0.16.0 with client v0.16.8 on one protocol):
// every player needs exactly this build's version, not only the same protocol number.
template <size_t N>
inline bool VersionMatches(const char (&theirs)[N]) { return SafeString(theirs) == ME3LE_COOP_VERSION_STRING; }

} // namespace ME3Coop
