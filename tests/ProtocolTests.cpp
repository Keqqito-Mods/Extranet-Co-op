// Native (non-game) tests for the v0.4.0 protocol, validation rules and network transport.
// Builds on Windows (MinGW) or Linux; see scripts/build_tests.ps1 / build_tests.sh.
//
// Covers:
//   * Packet layout sizes (wire compatibility between builds)
//   * Save-name sanitizer (path traversal, device names, extensions)
//   * Packet rules: direction, size, pre-handshake gating, variable-length counts
//   * Interpolation buffer ordering and blending
//   * Live ENet loopback: host + 2 clients, fixed slots, gating, kick, slot reuse
//   * Injection builders (v0.6.0 single-PC harness): every built packet passes PacketRules

#include <algorithm>
#include <cassert>
#include <chrono>
#include <cmath>
#include <cstddef>
#include <cstdio>
#include <cstring>
#include <string>
#include <mutex>
#include <thread>
#include <vector>

#include "../src/Network/NetTransport.hpp"
#include "../src/Network/PacketInject.hpp"
#include "../src/Network/PacketRules.hpp"
#include "../src/Game/Common/Interpolation.hpp"
#include "../src/Util/InstallInfo.hpp"
#include "../src/Util/ZipWriter.hpp"
#include "../src/Util/KeyNames.hpp"
#include "../src/Util/Validation.hpp"
#include "../src/Util/VoteTally.hpp"

using namespace ME3Coop;

static int g_failures = 0;
#define CHECK(cond) do { if (!(cond)) { std::printf("  FAIL %s:%d  %s\n", __FILE__, __LINE__, #cond); ++g_failures; } } while (0)

static void TestPacketLayout() {
    std::printf("[layout]\n");
    CHECK(sizeof(PacketType) == 1);
    CHECK(kHandshakeRequestV1Size == 1 + 4 + 16 + 32 + 8);
    CHECK(offsetof(HandshakeRequestPacket, dlcCount) == kHandshakeRequestV1Size);   // 411 only appends
    CHECK(sizeof(DlcEntryWire) == 44);
    CHECK(kHandshakeRequestV2Size == kHandshakeRequestV1Size + 2 + kMaxDlcEntries * 44);
    CHECK(offsetof(HandshakeRequestPacket, gameId) == kHandshakeRequestV2Size);    // 429 only appends
    CHECK(sizeof(HandshakeRequestPacket) == kHandshakeRequestV2Size + 1);
    CHECK(HandshakeRequestPacket{}.gameId == GameInfo::kGameId);
    CHECK(sizeof(PawnTransformPacket) == 1 + 1 + 4 + 4 + 12 + 12 + 12 + 8 + 2);
    CHECK(sizeof(EnemySnapshotEntry) == 4 + 12 + 12 + 4 + 16 + 1);
    CHECK(sizeof(DoorStateEntry) == 5);
    CHECK(sizeof(SubLevelEntry) == 50);
    CHECK(sizeof(DamageReportPacket) == 1 + 1 + 4 + 4 + 4 + 1);
    CHECK(sizeof(HostSaveChangedPacket) == 1 + 1 + 64 + 64 + 4 + 4 + 4);
    std::printf("  PawnTransform=%zu Enemy=%zu Dialogue=%zu bytes\n",
                sizeof(PawnTransformPacket), sizeof(EnemySnapshotEntry), sizeof(DialogueStatePacket));
}

static void TestSanitizer() {
    std::printf("[sanitizer]\n");
    CHECK(IsSafeSaveFileName("Save_0012.pcsav"));
    CHECK(IsSafeSaveFileName("ChapterSave.pcsav"));
    CHECK(IsSafeSaveFileName("QuickSave.PCSAV"));
    CHECK(!IsSafeSaveFileName("..\\..\\evil.pcsav"));
    CHECK(!IsSafeSaveFileName("../evil.pcsav"));
    CHECK(!IsSafeSaveFileName("C:evil.pcsav"));
    CHECK(!IsSafeSaveFileName("evil.dll"));
    CHECK(!IsSafeSaveFileName("evil.pcsav.dll"));
    CHECK(!IsSafeSaveFileName(".pcsav"));
    CHECK(!IsSafeSaveFileName("CON.pcsav"));
    CHECK(IsSafePathComponent("John_23_Infiltrator_210125_2f93b3c"));
    CHECK(!IsSafePathComponent(".."));
    CHECK(!IsSafePathComponent("a/b"));
    CHECK(!IsSafePathComponent("a\\b"));
    CHECK(!IsSafePathComponent(std::string(80, 'a')));
    char field[8];
    memset(field, 'X', sizeof(field));                 // unterminated field from the wire
    CHECK(SafeString(field).size() == 8);
    const uint8_t abc[] = { 'a', 'b', 'c' };
    CHECK(Crc32(abc, 3) == 0x352441C2u);
    CHECK(HashSessionPassword("") == 0);
    CHECK(HashSessionPassword("x") != HashSessionPassword("y"));
}

static void TestRules() {
    std::printf("[rules]\n");
    HandshakeRequestPacket hs{};
    auto* hsb = reinterpret_cast<const uint8_t*>(&hs);
    CHECK(CheckPacket(hsb, sizeof(hs), /*fromHost=*/false, /*auth=*/false) == PacketVerdict::Accept);
    CHECK(CheckPacket(hsb, sizeof(hs), /*fromHost=*/true, false) == PacketVerdict::WrongDirection);
    CHECK(CheckPacket(hsb, sizeof(hs) - 2, false, false) == PacketVerdict::BadSize);   // (sizeof - 1 is the 411-428 form)

    // A client must never be able to push a save file to the host.
    std::vector<uint8_t> save(sizeof(SaveStateHeaderPacket) + 16, 0);
    auto* sh = reinterpret_cast<SaveStateHeaderPacket*>(save.data());
    *sh = SaveStateHeaderPacket{};
    sh->totalSizeBytes = 16;
    CHECK(CheckPacket(save.data(), save.size(), /*fromHost=*/false, true) == PacketVerdict::WrongDirection);
    CHECK(CheckPacket(save.data(), save.size(), /*fromHost=*/true, true) == PacketVerdict::Accept);
    sh->totalSizeBytes = 17;                                // declared size disagrees with length
    CHECK(CheckPacket(save.data(), save.size(), true, true) == PacketVerdict::BadSize);
    sh->totalSizeBytes = 16;
    CHECK(CheckPacket(save.data(), save.size(), true, /*auth=*/false) == PacketVerdict::NotAuthenticated);

    // Save announcements: host -> client only, exact size, after the handshake.
    HostSaveChangedPacket sc{};
    auto* scb = reinterpret_cast<const uint8_t*>(&sc);
    CHECK(CheckPacket(scb, sizeof(sc), /*fromHost=*/true, true) == PacketVerdict::Accept);
    CHECK(CheckPacket(scb, sizeof(sc), /*fromHost=*/false, true) == PacketVerdict::WrongDirection);
    CHECK(CheckPacket(scb, sizeof(sc), true, /*auth=*/false) == PacketVerdict::NotAuthenticated);
    CHECK(CheckPacket(scb, sizeof(sc) - 1, true, true) == PacketVerdict::BadSize);

    SelectSquadmateRequestPacket sel{};
    CHECK(CheckPacket(reinterpret_cast<uint8_t*>(&sel), sizeof(sel), false, false) == PacketVerdict::NotAuthenticated);
    CHECK(CheckPacket(reinterpret_cast<uint8_t*>(&sel), sizeof(sel), false, true) == PacketVerdict::Accept);

    // Clients cannot send world/authority packets.
    LevelTransitionPacket lt{};
    CHECK(CheckPacket(reinterpret_cast<uint8_t*>(&lt), sizeof(lt), false, true) == PacketVerdict::WrongDirection);
    std::vector<uint8_t> enemies(sizeof(EnemySnapshotHeader) + 2 * sizeof(EnemySnapshotEntry), 0);
    auto* eh = reinterpret_cast<EnemySnapshotHeader*>(enemies.data());
    *eh = EnemySnapshotHeader{};
    eh->count = 2;
    CHECK(CheckPacket(enemies.data(), enemies.size(), false, true) == PacketVerdict::WrongDirection);
    CHECK(CheckPacket(enemies.data(), enemies.size(), true, true) == PacketVerdict::Accept);
    eh->count = 3;
    CHECK(CheckPacket(enemies.data(), enemies.size(), true, true) == PacketVerdict::BadSize);

    // Protocol 402: a full BioP_Nor streaming list (127 levels) fits; count must match the size.
    std::vector<uint8_t> levels(sizeof(SubLevelStreamingHeader) + 127 * sizeof(SubLevelEntry), 0);
    auto* lh = reinterpret_cast<SubLevelStreamingHeader*>(levels.data());
    *lh = SubLevelStreamingHeader{};
    lh->count = 127;
    CHECK(CheckPacket(levels.data(), levels.size(), true, true) == PacketVerdict::Accept);
    CHECK(CheckPacket(levels.data(), levels.size(), false, true) == PacketVerdict::WrongDirection);
    lh->count = 126;
    CHECK(CheckPacket(levels.data(), levels.size(), true, true) == PacketVerdict::BadSize);
    std::vector<uint8_t> maxLevels(sizeof(SubLevelStreamingHeader) + kMaxSubLevels * sizeof(SubLevelEntry), 0);
    auto* mh = reinterpret_cast<SubLevelStreamingHeader*>(maxLevels.data());
    *mh = SubLevelStreamingHeader{};
    mh->count = static_cast<uint8_t>(kMaxSubLevels);
    CHECK(CheckPacket(maxLevels.data(), maxLevels.size(), true, true) == PacketVerdict::Accept);
#if ME_GAME == 3
    CHECK(ME3LE_COOP_PROTOCOL_VERSION == 471);   // v0.21.274: EnemyFlags::Hostile. 470: v0.21.234: an attached event copy names its enemy; KismetOpKind::EnemyLoop. 469: v0.21.233: ShotFiredPacket names its target. 468: v0.21.228: KismetOpKind::SceneAge. 467: v0.21.225: a late cutscene start's position. 466: v0.21.203: IntroReady progress 4. 462: v0.21.158: CutsceneStateSync kCinematicHostNoSceneCam. (461 = v0.21.82: HostMissionFailed (0x6D) from the ME3 host. (460 = v0.21.23: StateDigest (0x6C). (459 = v0.21.19: CutsceneStateSync kCinematicHostHideHelmet. (458 = Helm and GalaxyState from clients (the shared helm). (457 = v0.18.115: GalaxyStatePacket.active kGalaxy* (456 = v0.18.94: OpNetDigest (455 = v0.18.92/93: KismetOpResult (454 = v0.18.90/91: FractureHit.flags kFractureHitPlaceable (453 = v0.18.76-89: OutfitResult kMenuResultShown (452 = v0.18.74/75: KismetUseRequest kUseFlagDamage (451 = v0.18.73: FractureHit from clients too (450 = v0.18.70-72: 16 dialogue replies, 16-bit vote mask (449 = v0.18.68/69: BodyAnim (448 = v0.18.34-67: WorldStreamStates (447 = v0.18.27-33: EnemyInfoFlags::Pet; 446 = v0.18.24-26: MovementFlags::Traversing; 445 = v0.18.22/23: KismetOpBind.flags; 444 = v0.18.21, v0.18.20, v0.18.19: unchanged; v0.18.18: kCinematicHostBlackScreen (443 = v0.18.17: HostMenuWhere::CantSaveHere)
#elif ME_GAME == 1
    CHECK(ME3LE_COOP_PROTOCOL_VERSION == 529);   // ME1 v0.21.419: PlayerVitalsEntry.downed 2. (528 = C2: ShotFiredPacket names its target. (527 = ME1 v0.21.347: EnemyFlags::Hostile. (526 = ME1 v0.21.330: EnemyFlags::Min1Health. (525 = ME1 v0.21.321: GrenadeOp::Arm. (524 = ME1 v0.21.319: Grenade (0x6F). (523 = ME1 v0.21.307: ShepardLook kShepLookCrew. (522 = ME1 v0.21.294: KismetOpBind reserved[0] = the squadmate id. (521 = ME1 v0.21.290: KismetOpSeek (0x6E). (520 = ME1 v0.21.282: SquadRosterResponse.inMission bit 0x2 (the host's squad is Shepard alone). (518/519 are ME2's. (517 = ME1 v0.21.147: StateDigest (0x6C) in the ports. (516 = ME1 v0.21.144: EnemyCastFx (G3). (515 = ME1 v0.21.143: GalaxyNotice (H3). (514 = ME1 v0.21.41: MakoGunnerOp OnFoot/Board (G6). (513 = ME1 v0.21.39: the host's points-only SquadRankResult. (512 = ME1 v0.21.38: HubUseResult OpenShop (the asker's shop). (511 = ME1 v0.21.3: ShepardLook (the host's Shepard's armour and helmet). (510 = ME1 v0.21.2: MakoGunnerOp::Shot (the host's Mako shots for its gunner). (509 = ME1 v0.20.141: movementFlags bits 10-13 = the sender's cover action (the copies' cover pose). (508 = Helm and GalaxyState from clients (the shared helm). (507 = ME1 v0.20.116: GalaxyStatePacket.active kGalaxy* states and names (506 = ME1 v0.20.113 (D2): MakoGunner; 505 = the ports' line below))))
#else
    CHECK(ME3LE_COOP_PROTOCOL_VERSION == 523);   // ME2 v0.21.335: MeleeAction used by ME2. (522 = C2: ShotFiredPacket names its target. (521 = ME2 v0.21.248: EnemyFlags::PlotProtected. (520 = ME2 v0.21.247: EnemyFlags::Hostile. (519 = ME2 v0.21.101: HostMissionFailed (0x6D). (518 = ME2 v0.21.74: MovementFlags::HostVehicle. (517 = ME1 v0.21.147's StateDigest in the ports (shared wire). (516 = ME1 v0.21.144's EnemyCastFx. (515 = ME1 v0.21.143's GalaxyNotice. (514 = ME2 v0.21.15: SquadRankResult ok 2 = the host's unspent points only. (513 = ME2 v0.19.182: ShotFiredPacket.shots bit 7 kShotOwnVehicle. (512 = ME2 v0.19.180: OwnVehicleState. (511 = ME2 v0.19.177: MovementFlags::OwnVehicle. (510 = ME2 v0.19.176: GalaxyActionOp ProbeHit / Deplete. (509 = ME2 v0.19.175: movementFlags bits 10-13 = the sender's cover action. (508 = ME2 v0.19.152: Helm and GalaxyState from clients (the shared helm). (507 = ME2 v0.19.147: GalaxyStatePacket.active kGalaxy* states and names (506 is ME1's; 505 = ME2 v0.19.121 (census C): KismetOpResult in the ports (504 = ME2 v0.19.119 (census #4): OpNetDigest in the ports (503 = ME2 v0.19.118 (census N1): WorldStreamStates in the ports (502 = ME1 v0.20.56 / ME2 v0.19.81: 16 dialogue replies, 16-bit vote mask (501 = v0.19.10: CompanionWeapon also host -> clients (500 = v0.19.0: the ME1/ME2 version line))
    CHECK((MovementFlags::CoverActionMask & 0x03FF) == 0 && (MovementFlags::CoverActionMask >> MovementFlags::CoverActionShift) == 0xF && (MovementFlags::OwnVehicle & (MovementFlags::CoverActionMask | 0x03FF)) == 0);
    CHECK((MovementFlags::HostVehicle & (MovementFlags::OwnVehicle | MovementFlags::CoverActionMask | 0x03FF)) == 0 && MovementFlags::HostVehicle != 0);   // 518
#endif

    // Protocol 403: Kismet events only come from the host; weapons only from clients.
    KismetEventPacket ke{};
    auto* keb = reinterpret_cast<const uint8_t*>(&ke);
    CHECK(sizeof(KismetEventPacket) == 1 + 1 + 4 + 4 + 4 + 2 * kMaxKismetPath);
    CHECK(CheckPacket(keb, sizeof(ke), /*fromHost=*/true, true) == PacketVerdict::Accept);
    CHECK(CheckPacket(keb, sizeof(ke), /*fromHost=*/false, true) == PacketVerdict::WrongDirection);
    CHECK(CheckPacket(keb, sizeof(ke), true, /*auth=*/false) == PacketVerdict::NotAuthenticated);
    CHECK(CheckPacket(keb, sizeof(ke) - 1, true, true) == PacketVerdict::BadSize);
    CompanionWeaponPacket cw{};
    auto* cwb = reinterpret_cast<const uint8_t*>(&cw);
    CHECK(sizeof(CompanionWeaponPacket) == 1 + 1 + 64);
    CHECK(CheckPacket(cwb, sizeof(cw), /*fromHost=*/false, true) == PacketVerdict::Accept);
    // ME3 protocol 438, ME1/ME2 protocol 501 (v0.19.10): the host sends its Shepard's weapon and relays the players'
    CHECK(CheckPacket(cwb, sizeof(cw), /*fromHost=*/true, true) == PacketVerdict::Accept);

    // Protocol 408: revive requests only come from clients.
    ReviveRequestPacket rr{};
    auto* rrb = reinterpret_cast<const uint8_t*>(&rr);
    CHECK(sizeof(ReviveRequestPacket) == 4);
    CHECK(CheckPacket(rrb, sizeof(rr), /*fromHost=*/false, true) == PacketVerdict::Accept);
    CHECK(CheckPacket(rrb, sizeof(rr), /*fromHost=*/true, true) == PacketVerdict::WrongDirection);

    // Protocol 407: use requests only come from clients.
    KismetUseRequestPacket ku{};
    auto* kub = reinterpret_cast<const uint8_t*>(&ku);
    CHECK(sizeof(KismetUseRequestPacket) == sizeof(KismetEventPacket));
    CHECK(CheckPacket(kub, sizeof(ku), /*fromHost=*/false, true) == PacketVerdict::Accept);
    CHECK(CheckPacket(kub, sizeof(ku), /*fromHost=*/true, true) == PacketVerdict::WrongDirection);
    CHECK(offsetof(KismetUseRequestPacket, flags) == 1);   // protocol 430: the old reserved byte

    // Protocol 430: fracture hits come from the host; ME3 protocol 451 (v0.18.73): from clients too (their own shots).
    FractureHitPacket fh{};
    auto* fhb = reinterpret_cast<const uint8_t*>(&fh);
    CHECK(sizeof(FractureHitPacket) == 4 + 4 + 24 + kMaxKismetPath);
    CHECK(offsetof(FractureHitPacket, flags) == 1);   // ME3 454: the spare byte that carries kFractureHitPlaceable
    CHECK(CheckPacket(fhb, sizeof(fh), /*fromHost=*/true, true) == PacketVerdict::Accept);
#if ME_GAME == 3
    CHECK(CheckPacket(fhb, sizeof(fh), /*fromHost=*/false, true) == PacketVerdict::Accept);
#else
    CHECK(CheckPacket(fhb, sizeof(fh), /*fromHost=*/false, true) == PacketVerdict::WrongDirection);
#endif

    // Protocol 430: enemy fire only comes from the host.
    EnemyFirePacket ef{};
    auto* efb = reinterpret_cast<const uint8_t*>(&ef);
    CHECK(sizeof(EnemyFireEntry) == 20);
    CHECK(sizeof(EnemyFirePacket) == 4 + kMaxEnemyFire * sizeof(EnemyFireEntry));
    CHECK(CheckPacket(efb, sizeof(ef), /*fromHost=*/true, true) == PacketVerdict::Accept);
    CHECK(CheckPacket(efb, sizeof(ef), /*fromHost=*/false, true) == PacketVerdict::WrongDirection);

    // Protocol 430: op starts only come from the host, fixed size.
    KismetOpStartPacket os{};
    auto* osb = reinterpret_cast<const uint8_t*>(&os);
    CHECK(sizeof(KismetOpStartPacket) == 1 + 1 + 2 + 4 + 4 + kMaxKismetPath);
    CHECK(CheckPacket(osb, sizeof(os), /*fromHost=*/true, true) == PacketVerdict::Accept);
    CHECK(CheckPacket(osb, sizeof(os), /*fromHost=*/false, true) == PacketVerdict::WrongDirection);
    CHECK(CheckPacket(osb, sizeof(os) - 1, /*fromHost=*/true, true) != PacketVerdict::Accept);
    CHECK(os.inputIndex == kOpInputUnknown);

    // Protocol 431: matinee group bindings only come from the host, fixed size.
    KismetOpBindPacket ob{};
    auto* obb = reinterpret_cast<const uint8_t*>(&ob);
    CHECK(sizeof(KismetOpBindPacket) == 4 + 4 + 12 + kMaxOpGroupName + kMaxOpActorClass + kMaxKismetPath);
    CHECK(offsetof(KismetOpBindPacket, flags) == 1);   // protocol 445 (S6): kOpBindHostShown
    CHECK(offsetof(KismetOpBindPacket, reserved) == 2);   // ME1 protocol 522: reserved[0] = the squadmate id
    CHECK(CheckPacket(obb, sizeof(ob), /*fromHost=*/true, true) == PacketVerdict::Accept);
    CHECK(CheckPacket(obb, sizeof(ob), /*fromHost=*/false, true) == PacketVerdict::WrongDirection);
    CHECK(CheckPacket(obb, sizeof(ob) + 1, /*fromHost=*/true, true) != PacketVerdict::Accept);

    // Protocol 433 (v0.18.2, P6): hub use answers and hub scenes only come from the host, fixed size.
    HubUseResultPacket hu{};
    auto* hub = reinterpret_cast<const uint8_t*>(&hu);
    CHECK(sizeof(HubUseResultPacket) == 4 + 4 + kMaxHubUseWhat);
    CHECK(CheckPacket(hub, sizeof(hu), /*fromHost=*/true, true) == PacketVerdict::Accept);
    CHECK(CheckPacket(hub, sizeof(hu), /*fromHost=*/false, true) == PacketVerdict::WrongDirection);
    CHECK(CheckPacket(hub, sizeof(hu), /*fromHost=*/true, false) != PacketVerdict::Accept);   // needs the handshake
    HubScenePacket hsc{};
    auto* hscb = reinterpret_cast<const uint8_t*>(&hsc);
    CHECK(sizeof(HubScenePacket) == 4 + kMaxHubSpeaker);
    CHECK(CheckPacket(hscb, sizeof(hsc), /*fromHost=*/true, true) == PacketVerdict::Accept);
    CHECK(CheckPacket(hscb, sizeof(hsc), /*fromHost=*/false, true) == PacketVerdict::WrongDirection);
    CHECK(CheckPacket(hscb, sizeof(hsc) - 1, /*fromHost=*/true, true) != PacketVerdict::Accept);
    CHECK((kUseFlagHub & (kUseFlagPress | kUseFlagAward)) == 0);
    CHECK((kUseFlagDamage & (kUseFlagPress | kUseFlagAward | kUseFlagHub)) == 0);   // ME3 452 (v0.18.74): a client's TakeDamage event
    IntroStatePacket isp{};
    CHECK(isp.appearance[0] == kNoAppearance && isp.appearance[1] == kNoAppearance);
    CHECK(sizeof(IntroStatePacket) == 2 + 64 + 64 + 64 + 8);

    // Protocol 404: conversation choices only come from the host.
    DialogueChoicePacket dc{};
    auto* dcb = reinterpret_cast<const uint8_t*>(&dc);
    CHECK(sizeof(DialogueChoicePacket) == 1 + 1 + 2 + 4 + 4 + 4);
    CHECK(CheckPacket(dcb, sizeof(dc), /*fromHost=*/true, true) == PacketVerdict::Accept);
    CHECK(CheckPacket(dcb, sizeof(dc), /*fromHost=*/false, true) == PacketVerdict::WrongDirection);
    CHECK(CheckPacket(dcb, sizeof(dc) + 1, true, true) == PacketVerdict::BadSize);

    uint8_t junk[4] = { 0xEE, 1, 2, 3 };
    CHECK(CheckPacket(junk, 4, true, true) == PacketVerdict::UnknownType);
}

static void TestInject() {
    std::printf("[inject]\n");
    InjectSpec s;
    std::string err;
    // Host -> client packets pass the rules as host traffic, client -> host ones as client traffic.
    CHECK(BuildInjectPacket("vitals slot=1 downed=1", s, err));
    CHECK(CheckPacket(s.bytes.data(), s.bytes.size(), /*fromHost=*/true, true) == PacketVerdict::Accept);
    CHECK(s.bytes.size() == sizeof(PlayerVitalsPacket));
    CHECK(BuildInjectPacket("vitals slot=0 downed=1 medigel=3 bleed=42.5", s, err));
    CHECK(reinterpret_cast<const PlayerVitalsPacket*>(s.bytes.data())->hostMedigel == 3);
    CHECK(reinterpret_cast<const PlayerVitalsPacket*>(s.bytes.data())->bleedOutTenths == 425);
    CHECK(BuildInjectPacket("revive from=2 method=1", s, err));
    CHECK(s.fromSlot == 2);
    CHECK(CheckPacket(s.bytes.data(), s.bytes.size(), /*fromHost=*/false, true) == PacketVerdict::Accept);
    CHECK(BuildInjectPacket("claim squad=Garrus", s, err));
    CHECK(s.bytes.size() == sizeof(SelectSquadmateRequestPacket) && s.bytes[1] == static_cast<uint8_t>(SquadmateID::Garrus));
    // v0.10.3 (protocol 423): Anderson, the prologue's temporary squadmate, is id 9.
    CHECK(BuildInjectPacket("claim squad=anderson", s, err));
    CHECK(s.bytes[1] == static_cast<uint8_t>(SquadmateID::Anderson) && static_cast<int>(SquadmateID::Anderson) == kSquadmateCount);
    // v0.21.29 (me2-qa 001925): a game's own squad names through the resolver (the ports' PortGame::IdFromName)
    SetSquadNameResolver([](const std::string& nm, uint8_t& id) { if (nm == "tali") { id = 11; return true; } return false; });
    CHECK(BuildInjectPacket("claim squad=tali", s, err) && s.bytes[1] == 11);
    CHECK(BuildInjectPacket("claim squad=14", s, err) && s.bytes[1] == 14);
    CHECK(BuildInjectPacket("claim squad=none", s, err) && s.bytes[1] == static_cast<uint8_t>(SquadmateID::None));
    CHECK(!BuildInjectPacket("claim squad=nobody", s, err));
    SetSquadNameResolver(nullptr);
    CHECK(BuildInjectPacket("claim squad=tali", s, err) && s.bytes[1] == static_cast<uint8_t>(SquadmateID::Tali));
    CHECK(BuildInjectPacket("handshake name=Test protocol=1", s, err));
    CHECK(s.fromSlot == 2);
    CHECK(CheckPacket(s.bytes.data(), s.bytes.size(), false, /*auth=*/false) == PacketVerdict::Accept);
    CHECK(BuildInjectPacket("roster difficulty=3", s, err));
    CHECK(CheckPacket(s.bytes.data(), s.bytes.size(), /*fromHost=*/true, true) == PacketVerdict::Accept);
    CHECK(CheckPacket(s.bytes.data(), s.bytes.size(), /*fromHost=*/false, true) == PacketVerdict::WrongDirection);
    CHECK(reinterpret_cast<const SquadRosterResponsePacket*>(s.bytes.data())->hostDifficulty == 3);
    CHECK(BuildInjectPacket("roster special=2", s, err));   // protocol 419: host in an Atlas section
    CHECK(reinterpret_cast<const SquadRosterResponsePacket*>(s.bytes.data())->hostSpecialMode == 2);
    CHECK(s.bytes.size() == sizeof(SquadRosterResponsePacket));
    CHECK(BuildInjectPacket("roster name0=Alice name1=Bob claim1=garrus", s, err));
    {
        const auto* r = reinterpret_cast<const SquadRosterResponsePacket*>(s.bytes.data());
        CHECK(std::string(r->playerNames[0]) == "Alice" && std::string(r->playerNames[1]) == "Bob");
        CHECK(r->claimedByPlayer[1] == SquadmateID::Garrus && r->slotConnected[1] == 1 && r->slotConnected[2] == 0);
    }
    CHECK(!BuildInjectPacket("roster claim1=shepard", s, err));
    // Protocol 414: chat text keeps its spaces; both chat and ping go either way.
    CHECK(BuildInjectPacket("chat from=2 text=hello there, Shepard", s, err));
    CHECK(s.fromSlot == 2 && std::string(reinterpret_cast<const ChatMessagePacket*>(s.bytes.data())->text) == "hello there, Shepard");
    CHECK(CheckPacket(s.bytes.data(), s.bytes.size(), false, true) == PacketVerdict::Accept);
    CHECK(CheckPacket(s.bytes.data(), s.bytes.size(), true, true) == PacketVerdict::Accept);
    CHECK(CheckPacket(s.bytes.data(), s.bytes.size(), false, false) == PacketVerdict::NotAuthenticated);
    CHECK(!BuildInjectPacket("chat from=1", s, err));
    // Transform: defaults to the caller's own position; sequence rises with every build.
    {
        InjectSpec t;
        CHECK(!BuildInjectPacket("transform", t, err));                // no position known, none given
        t.haveSelfPos = true; t.selfPos[0] = 10; t.selfPos[1] = 20; t.selfPos[2] = 30; t.selfYaw = 4096;
        CHECK(BuildInjectPacket("transform", t, err));
        const auto first = *reinterpret_cast<const PawnTransformPacket*>(t.bytes.data());
        CHECK(first.playerIndex == 0 && first.posX == 10 && first.posZ == 30 && first.yaw == 4096);
        CHECK(BuildInjectPacket("transform x=1 y=2 z=3", t, err));
        const auto second = *reinterpret_cast<const PawnTransformPacket*>(t.bytes.data());
        CHECK(second.posX == 1 && second.sequence == first.sequence + 1 && second.senderTimeMs > first.senderTimeMs);
        CHECK(CheckPacket(t.bytes.data(), t.bytes.size(), true, true) == PacketVerdict::Accept);
    }
    // Protocol 417: shots go either way; 1..32 per packet.
    CHECK(sizeof(ShotFiredPacket) == (ME_COOP_SHOT_TARGET ? 1 + 1 + 1 + 12 + 4 + 6 : 1 + 1 + 1 + 12));   // C2: target and place on it (ME1 528, ME2 522)
    CHECK((kShotOwnVehicle & kShotCountMask) == 0 && ((32 | kShotOwnVehicle) & kShotCountMask) == 32);   // ME2 513: the vehicle bit on top of a full count
    CHECK(BuildInjectPacket("shot from=2 shots=5 x=1 y=2 z=3", s, err));
    CHECK(reinterpret_cast<const ShotFiredPacket*>(s.bytes.data())->shots == 5);
#if ME_COOP_SHOT_TARGET
    CHECK(reinterpret_cast<const ShotFiredPacket*>(s.bytes.data())->targetNetID == 0);
    {
        InjectSpec st;
        CHECK(BuildInjectPacket("shot from=2 shots=5 x=1 y=2 z=3 target=77 rx=-40 ry=5 rz=60", st, err));
        const auto& t = *reinterpret_cast<const ShotFiredPacket*>(st.bytes.data());
        CHECK(t.targetNetID == 77 && t.relX == -40 && t.relY == 5 && t.relZ == 60 && t.hitZ == 3);
        CHECK(CheckPacket(st.bytes.data(), st.bytes.size(), false, true) == PacketVerdict::Accept);
        CHECK(CheckPacket(st.bytes.data(), 15, false, true) == PacketVerdict::BadSize);   // the old packet
    }
#endif
    CHECK(CheckPacket(s.bytes.data(), s.bytes.size(), false, true) == PacketVerdict::Accept);
    CHECK(CheckPacket(s.bytes.data(), s.bytes.size(), true, true) == PacketVerdict::Accept);
    CHECK(!BuildInjectPacket("shot shots=40", s, err));
    // v0.7.0 item 20: a client's cast for the host to repeat, and the host's answer.
    CHECK(BuildInjectPacket("power power=SFXPower_Overload target=77 x=1 y=2 z=3", s, err));
    CHECK(s.bytes.size() == sizeof(PowerCastRequestPacket));
    CHECK(SafeString(reinterpret_cast<const PowerCastRequestPacket*>(s.bytes.data())->powerName) == "SFXPower_Overload");
    CHECK(reinterpret_cast<const PowerCastRequestPacket*>(s.bytes.data())->targetNetID == 77);
    CHECK(CheckPacket(s.bytes.data(), s.bytes.size(), /*fromHost=*/false, true) == PacketVerdict::Accept);
    CHECK(CheckPacket(s.bytes.data(), s.bytes.size(), /*fromHost=*/true, true) == PacketVerdict::WrongDirection);
    CHECK(!BuildInjectPacket("power target=1", s, err));
    CHECK(BuildInjectPacket("powerresult power=SFXPower_Overload ok=0", s, err));
    CHECK(reinterpret_cast<const PowerCastResultPacket*>(s.bytes.data())->success == 0);
    CHECK(CheckPacket(s.bytes.data(), s.bytes.size(), /*fromHost=*/true, true) == PacketVerdict::Accept);
    CHECK(CheckPacket(s.bytes.data(), s.bytes.size(), /*fromHost=*/false, true) == PacketVerdict::WrongDirection);
    // v0.10.0 (protocol 422): a dialogue vote client -> host.
    CHECK(BuildInjectPacket("vote reply=2 conv=55 entry=7", s, err));
    CHECK(s.bytes.size() == sizeof(DialogueVotePacket));
    CHECK(reinterpret_cast<const DialogueVotePacket*>(s.bytes.data())->reply == 1);
    CHECK(CheckPacket(s.bytes.data(), s.bytes.size(), /*fromHost=*/false, true) == PacketVerdict::Accept);
    CHECK(CheckPacket(s.bytes.data(), s.bytes.size(), /*fromHost=*/true, true) == PacketVerdict::WrongDirection);
    CHECK(!BuildInjectPacket("vote reply=17", s, err));   // 16 replies since protocol 450/502
    // v0.10.0 (protocol 422): buying a rank, client -> host, and the answer.
    CHECK(BuildInjectPacket("squadrank power=SFXPower_Overload evo=2", s, err));
    CHECK(s.bytes.size() == sizeof(SquadRankRequestPacket));
    CHECK(reinterpret_cast<const SquadRankRequestPacket*>(s.bytes.data())->evo == 2);
    CHECK(CheckPacket(s.bytes.data(), s.bytes.size(), /*fromHost=*/false, true) == PacketVerdict::Accept);
    CHECK(CheckPacket(s.bytes.data(), s.bytes.size(), /*fromHost=*/true, true) == PacketVerdict::WrongDirection);
    CHECK(!BuildInjectPacket("squadrank evo=1", s, err));
    CHECK(BuildInjectPacket("squadrankresult power=SFXPower_Overload ok=0", s, err));
    CHECK(CheckPacket(s.bytes.data(), s.bytes.size(), /*fromHost=*/true, true) == PacketVerdict::Accept);
    // v0.13.0 (protocol 426): the host lends a player's squadmate to the story, host -> client only.
    CHECK(BuildInjectPacket("storyborrow slot=1 squad=kaidan reason=Kismet:_SeqAct_AIMoveToActor", s, err));
    CHECK(s.bytes.size() == sizeof(StoryBorrowPacket));
    CHECK(reinterpret_cast<const StoryBorrowPacket*>(s.bytes.data())->squadmate == SquadmateID::Kaidan);
    CHECK(reinterpret_cast<const StoryBorrowPacket*>(s.bytes.data())->active == 1);
    CHECK(SafeString(reinterpret_cast<const StoryBorrowPacket*>(s.bytes.data())->reason) == "Kismet: SeqAct AIMoveToActor");
    CHECK(CheckPacket(s.bytes.data(), s.bytes.size(), /*fromHost=*/true, true) == PacketVerdict::Accept);
    CHECK(CheckPacket(s.bytes.data(), s.bytes.size(), /*fromHost=*/false, true) == PacketVerdict::WrongDirection);
    CHECK(CheckPacket(s.bytes.data(), s.bytes.size(), /*fromHost=*/true, false) == PacketVerdict::NotAuthenticated);
    CHECK(CheckPacket(s.bytes.data(), s.bytes.size() - 1, /*fromHost=*/true, true) == PacketVerdict::BadSize);
    CHECK(BuildInjectPacket("storyborrow slot=1 active=0", s, err));
    CHECK(reinterpret_cast<const StoryBorrowPacket*>(s.bytes.data())->active == 0);
    CHECK(!BuildInjectPacket("storyborrow slot=0", s, err));
    // v0.17.0 (protocol 430): the host started a matinee/conversation op.
    CHECK(BuildInjectPacket("opstart path=BioD_X.TheWorld.PersistentLevel.Main_Sequence.SeqAct_Interp_2 kind=2 count=3", s, err));
    CHECK(CheckPacket(s.bytes.data(), s.bytes.size(), /*fromHost=*/true, true) == PacketVerdict::Accept);
    CHECK(reinterpret_cast<const KismetOpStartPacket*>(s.bytes.data())->kind == KismetOpKind::Conversation);
    CHECK(reinterpret_cast<const KismetOpStartPacket*>(s.bytes.data())->hostActivateCount == 3);
    CHECK(reinterpret_cast<const KismetOpStartPacket*>(s.bytes.data())->pathHash == Fnv1a32("BioD_X.TheWorld.PersistentLevel.Main_Sequence.SeqAct_Interp_2"));
    CHECK(BuildInjectPacket("opstart kind=3 input=1 path=BioD_X.TheWorld.PersistentLevel.Main_Sequence.SeqAct_Toggle_4", s, err));
    CHECK(reinterpret_cast<const KismetOpStartPacket*>(s.bytes.data())->kind == KismetOpKind::Op);
    {
        InjectSpec sl;                        // ME3 470: a loop that runs on a host enemy
        CHECK(BuildInjectPacket("opstart kind=5 input=0 path=BioD_X.TheWorld.PersistentLevel.Main_Sequence.SeqAct_Interp_4", sl, err));
        CHECK(reinterpret_cast<const KismetOpStartPacket*>(sl.bytes.data())->kind == KismetOpKind::EnemyLoop);
        CHECK(CheckPacket(sl.bytes.data(), sl.bytes.size(), true, true) == PacketVerdict::Accept);
        CHECK(CheckPacket(sl.bytes.data(), sl.bytes.size(), false, true) != PacketVerdict::Accept);   // host only
    }
    CHECK(reinterpret_cast<const KismetOpStartPacket*>(s.bytes.data())->inputIndex == 1);
    CHECK(BuildInjectPacket("opbind op=BioD_X.TheWorld.PersistentLevel.Main_Sequence.SeqAct_Interp_2 group=Liara actor=BioH_Liara.TheWorld.PersistentLevel.SFXPawn_Liara_0 class=SFXPawn_Liara x=10", s, err));
    CHECK(s.bytes.size() == sizeof(KismetOpBindPacket));
    CHECK(reinterpret_cast<const KismetOpBindPacket*>(s.bytes.data())->opPathHash == Fnv1a32("BioD_X.TheWorld.PersistentLevel.Main_Sequence.SeqAct_Interp_2"));
    CHECK(std::string(reinterpret_cast<const KismetOpBindPacket*>(s.bytes.data())->groupName) == "Liara");
    CHECK(!BuildInjectPacket("opbind op=X group=Liara", s, err));
    CHECK(BuildInjectPacket("opbind op=X group=G actor=Y shown=1", s, err));   // v0.18.22 (S6)
    CHECK((reinterpret_cast<const KismetOpBindPacket*>(s.bytes.data())->flags & kOpBindHostShown) != 0);
    // v0.18.24 (overnight O2): one streaming entry for a sim client, accepted by the rules
    CHECK(BuildInjectPacket("stream map=BioP_ProMar level=BioD_ProMar_240ExteriorWalk state=unload", s, err));
    CHECK(s.bytes.size() == sizeof(SubLevelStreamingHeader) + sizeof(SubLevelEntry));
    CHECK(reinterpret_cast<const SubLevelStreamingHeader*>(s.bytes.data())->count == 1);
    CHECK(CheckPacket(s.bytes.data(), s.bytes.size(), true, true) == PacketVerdict::Accept);
    CHECK(!BuildInjectPacket("stream level=X state=unload", s, err));
    // v0.18.0 (protocol 431): a use request may ask only for the awards of a personal screen.
    CHECK(kUseFlagAward != kUseFlagPress);
    CHECK(BuildInjectPacket("kismetuse path=BioD_X.TheWorld.PersistentLevel.Main_Sequence.SeqEvent_Used_0 award=1 count=2", s, err));
    CHECK(s.bytes.size() == sizeof(KismetUseRequestPacket));
    CHECK(reinterpret_cast<const KismetUseRequestPacket*>(s.bytes.data())->flags == kUseFlagAward);
    CHECK(reinterpret_cast<const KismetUseRequestPacket*>(s.bytes.data())->triggerCount == 2);
    CHECK(CheckPacket(s.bytes.data(), s.bytes.size(), /*fromHost=*/false, true) == PacketVerdict::Accept);
    CHECK(BuildInjectPacket("kismetuse path=X press=1 award=1", s, err));
    CHECK(reinterpret_cast<const KismetUseRequestPacket*>(s.bytes.data())->flags == (kUseFlagPress | kUseFlagAward));
    CHECK(!BuildInjectPacket("opstart kind=1", s, err));
    CHECK(BuildInjectPacket("enemyfire id=12345 shots=2 x=1 y=2 z=3", s, err));
    CHECK(CheckPacket(s.bytes.data(), s.bytes.size(), /*fromHost=*/true, true) == PacketVerdict::Accept);
    CHECK(reinterpret_cast<const EnemyFirePacket*>(s.bytes.data())->entries[0].netID == 12345u);
    CHECK(!BuildInjectPacket("enemyfire shots=2", s, err));
    CHECK(BuildInjectPacket("fracture path=BioD_X.TheWorld.PersistentLevel.FracturedStaticMeshActor_3 x=1 y=2 z=3", s, err));
    CHECK(CheckPacket(s.bytes.data(), s.bytes.size(), /*fromHost=*/true, true) == PacketVerdict::Accept);
    CHECK(!BuildInjectPacket("fracture x=1", s, err));
    // v0.13.0 (protocol 426): squadmate loadouts, client -> host request, host -> client state.
    CHECK(BuildInjectPacket("loadout", s, err));
    CHECK(s.bytes.size() == sizeof(LoadoutRequestPacket));
    CHECK(reinterpret_cast<const LoadoutRequestPacket*>(s.bytes.data())->group == kLoadoutJustState);
    CHECK(CheckPacket(s.bytes.data(), s.bytes.size(), /*fromHost=*/false, true) == PacketVerdict::Accept);
    CHECK(CheckPacket(s.bytes.data(), s.bytes.size(), /*fromHost=*/true, true) == PacketVerdict::WrongDirection);
    CHECK(BuildInjectPacket("loadout group=2 weapon=SFXGameContent.SFXWeapon_SniperRifle_Mantis", s, err));
    CHECK(reinterpret_cast<const LoadoutRequestPacket*>(s.bytes.data())->group == 2);
    CHECK(SafeString(reinterpret_cast<const LoadoutRequestPacket*>(s.bytes.data())->weapon) == "SFXGameContent.SFXWeapon_SniperRifle_Mantis");
    CHECK(!BuildInjectPacket("loadout group=6 weapon=x", s, err));
    CHECK(!BuildInjectPacket("loadout group=1", s, err));
    CHECK(BuildInjectPacket("loadoutstate squad=garrus mask=5 result=1 cur0=SFXGameContent.SFXWeapon_AssaultRifle_Avenger "
                            "opt=0:SFXGameContent.SFXWeapon_AssaultRifle_Avenger,2:SFXGameContent.SFXWeapon_SniperRifle_Mantis", s, err));
    CHECK(s.bytes.size() == sizeof(LoadoutStatePacket));
    {
        const auto* ls = reinterpret_cast<const LoadoutStatePacket*>(s.bytes.data());
        CHECK(ls->squadmate == SquadmateID::Garrus && ls->allowedMask == 5 && ls->result == LoadoutResult::Changed);
        CHECK(ls->optionCount == 2 && ls->options[1].group == 2);
        CHECK(SafeString(ls->options[1].weapon) == "SFXGameContent.SFXWeapon_SniperRifle_Mantis");
        CHECK(SafeString(ls->current[0]) == "SFXGameContent.SFXWeapon_AssaultRifle_Avenger");
    }
    CHECK(CheckPacket(s.bytes.data(), s.bytes.size(), /*fromHost=*/true, true) == PacketVerdict::Accept);
    CHECK(CheckPacket(s.bytes.data(), s.bytes.size(), /*fromHost=*/false, true) == PacketVerdict::WrongDirection);
    CHECK(!BuildInjectPacket("loadoutstate opt=nocolon", s, err));
    // v0.14.0 (protocol 427): the mission intro (soft hold), host -> client state, client -> host progress.
    CHECK(BuildInjectPacket("intro phase=2 party=hench_garrus,hench_liara", s, err));
    CHECK(s.bytes.size() == sizeof(IntroStatePacket));
    CHECK(reinterpret_cast<const IntroStatePacket*>(s.bytes.data())->phase == IntroPhase::Launch);
    CHECK(SafeString(reinterpret_cast<const IntroStatePacket*>(s.bytes.data())->party[1]) == "hench_liara");
    CHECK(CheckPacket(s.bytes.data(), s.bytes.size(), /*fromHost=*/true, true) == PacketVerdict::Accept);
    CHECK(CheckPacket(s.bytes.data(), s.bytes.size(), /*fromHost=*/false, true) == PacketVerdict::WrongDirection);
    CHECK(BuildInjectPacket("intro phase=1 career=John_11 file=ChapterSave.pcsav", s, err));
    CHECK(SafeString(reinterpret_cast<const IntroStatePacket*>(s.bytes.data())->saveFileName) == "ChapterSave.pcsav");
    CHECK(SafeString(reinterpret_cast<const IntroStatePacket*>(s.bytes.data())->party[0]).empty());
    CHECK(!BuildInjectPacket("intro phase=3", s, err));
    // v0.18.2 (protocol 433, P8): the host's outfits travel with the launch.
    CHECK(BuildInjectPacket("intro phase=2 party=hench_garrus,hench_edi app=1,0", s, err));
    CHECK(reinterpret_cast<const IntroStatePacket*>(s.bytes.data())->appearance[0] == 1);
    CHECK(reinterpret_cast<const IntroStatePacket*>(s.bytes.data())->appearance[1] == 0);
    CHECK(BuildInjectPacket("intro phase=2 party=hench_garrus", s, err));
    CHECK(reinterpret_cast<const IntroStatePacket*>(s.bytes.data())->appearance[0] == kNoAppearance);
    // v0.18.2 (protocol 433, P6): hub uses, the host's answer, the host's hub scene.
    CHECK(BuildInjectPacket("kismetuse path=BioD_Nor.TheWorld.PersistentLevel.Main_Sequence.SeqEvent_Used_3 press=1 hub=1", s, err));
    CHECK(reinterpret_cast<const KismetUseRequestPacket*>(s.bytes.data())->flags == (kUseFlagPress | kUseFlagHub));
    CHECK(CheckPacket(s.bytes.data(), s.bytes.size(), /*fromHost=*/false, true) == PacketVerdict::Accept);
    CHECK(BuildInjectPacket("hubuse result=3 group=3 hash=77 what=start_the_mission", s, err));
    CHECK(s.bytes.size() == sizeof(HubUseResultPacket));
    CHECK(reinterpret_cast<const HubUseResultPacket*>(s.bytes.data())->result == HubUseResultCode::TooFar);
    CHECK(reinterpret_cast<const HubUseResultPacket*>(s.bytes.data())->group == HubUseGroup::Mission);
    CHECK(reinterpret_cast<const HubUseResultPacket*>(s.bytes.data())->pathHash == 77u);
    CHECK(SafeString(reinterpret_cast<const HubUseResultPacket*>(s.bytes.data())->what) == "start the mission");
    CHECK(CheckPacket(s.bytes.data(), s.bytes.size(), /*fromHost=*/true, true) == PacketVerdict::Accept);
    CHECK(!BuildInjectPacket("hubuse result=9", s, err));
    CHECK(!BuildInjectPacket("hubuse group=0", s, err));
    CHECK(BuildInjectPacket("hubscene active=1 watching=0 mask=3 speaker=Traynor", s, err));
    CHECK(s.bytes.size() == sizeof(HubScenePacket));
    CHECK(reinterpret_cast<const HubScenePacket*>(s.bytes.data())->watching == 0);
    CHECK(reinterpret_cast<const HubScenePacket*>(s.bytes.data())->watcherMask == 3);
    CHECK(SafeString(reinterpret_cast<const HubScenePacket*>(s.bytes.data())->speaker) == "Traynor");
    CHECK(CheckPacket(s.bytes.data(), s.bytes.size(), /*fromHost=*/false, true) == PacketVerdict::WrongDirection);
    CHECK(!BuildInjectPacket("hubscene mask=300", s, err));
    CHECK(BuildInjectPacket("introready progress=4", s, err));
    CHECK(reinterpret_cast<const IntroReadyPacket*>(s.bytes.data())->progress == IntroProgress::InMission);
    CHECK(BuildInjectPacket("introready progress=2", s, err));
    CHECK(s.bytes.size() == sizeof(IntroReadyPacket));
    CHECK(reinterpret_cast<const IntroReadyPacket*>(s.bytes.data())->progress == IntroProgress::AtSquadScreen);
    CHECK(CheckPacket(s.bytes.data(), s.bytes.size(), /*fromHost=*/false, true) == PacketVerdict::Accept);
    CHECK(CheckPacket(s.bytes.data(), s.bytes.size(), /*fromHost=*/true, true) == PacketVerdict::WrongDirection);
    CHECK(!BuildInjectPacket("introready progress=5", s, err));
    // v0.15.0 (protocol 428): the host's dialogue state says whether its vote is open and which replies its wheel has.
    CHECK(BuildInjectPacket("dialogue replies=We're_just_learning_this_now?|Finally_some_good_news.|Go_on mask=5 left=7", s, err));
    CHECK(s.bytes.size() == sizeof(DialogueStatePacket));
    {
        const auto* dp = reinterpret_cast<const DialogueStatePacket*>(s.bytes.data());
        CHECK(dp->numReplies == 3 && dp->voteOpen == 1 && dp->voteMask == 5 && dp->voteSecondsLeft == 7);
        CHECK(SafeString(dp->replies[1]) == "Finally some good news.");
    }
    CHECK(CheckPacket(s.bytes.data(), s.bytes.size(), /*fromHost=*/true, true) == PacketVerdict::Accept);
    CHECK(CheckPacket(s.bytes.data(), s.bytes.size(), /*fromHost=*/false, true) == PacketVerdict::WrongDirection);
    CHECK(!BuildInjectPacket("dialogue mask=70000", s, err));
    // Protocol 450 / 502 (ME3 v0.18.70, ME1 v0.20.56, ME2 v0.19.81): 16 replies and a 16-bit vote mask (Aria's wheel had
    // replies at list positions 6-8, which the old 6-reply packet dropped).
    CHECK(kMaxDialogueReplies == 16 && kMaxVoteKeys == 9 && sizeof(DialogueStatePacket{}.voteMask) == 2);
    CHECK(BuildInjectPacket("dialogue replies=a|b|c|d|e|f|g|h|i|j|k|l|m|n|o|p|q mask=33024", s, err));
    CHECK(s.bytes.size() == sizeof(DialogueStatePacket));
    {
        const auto* dp = reinterpret_cast<const DialogueStatePacket*>(s.bytes.data());
        CHECK(dp->numReplies == 16 && dp->voteMask == 0x8100);
        CHECK(SafeString(dp->replies[8]) == "i" && SafeString(dp->replies[15]) == "p");
    }
    CHECK(CheckPacket(s.bytes.data(), s.bytes.size(), /*fromHost=*/true, true) == PacketVerdict::Accept);
    CHECK(BuildInjectPacket("vote reply=16 conv=1 entry=2", s, err));
    CHECK(reinterpret_cast<const DialogueVotePacket*>(s.bytes.data())->reply == 15);
    CHECK(!BuildInjectPacket("vote reply=17", s, err));
    // v0.15.0 (protocol 428): take a lent squadmate back, client -> host only.
    CHECK(BuildInjectPacket("takeback", s, err));
    CHECK(s.bytes.size() == sizeof(StoryTakeBackPacket));
    CHECK(CheckPacket(s.bytes.data(), s.bytes.size(), /*fromHost=*/false, true) == PacketVerdict::Accept);
    CHECK(CheckPacket(s.bytes.data(), s.bytes.size(), /*fromHost=*/true, true) == PacketVerdict::WrongDirection);
    CHECK(CheckPacket(s.bytes.data(), s.bytes.size(), /*fromHost=*/false, false) == PacketVerdict::NotAuthenticated);
    // v0.15.0 (protocol 428): missing enemies, client -> host question, host -> client answer.
    CHECK(BuildInjectPacket("enemyinfoq ids=11,22,33", s, err));
    CHECK(s.bytes.size() == sizeof(EnemyInfoRequestPacket));
    CHECK(reinterpret_cast<const EnemyInfoRequestPacket*>(s.bytes.data())->count == 3);
    CHECK(reinterpret_cast<const EnemyInfoRequestPacket*>(s.bytes.data())->ids[2] == 33);
    CHECK(CheckPacket(s.bytes.data(), s.bytes.size(), /*fromHost=*/false, true) == PacketVerdict::Accept);
    CHECK(CheckPacket(s.bytes.data(), s.bytes.size(), /*fromHost=*/true, true) == PacketVerdict::WrongDirection);
    CHECK(!BuildInjectPacket("enemyinfoq", s, err));
    CHECK(BuildInjectPacket("enemyinfo id=77 cls=SFXPawn_Cerberus_Trooper archetype=BioP_ProMar.Trooper source=BioD_ProMar_400Labs.Main_Sequence.SFXSeqAct_AIFactory2_3", s, err));
    CHECK(s.bytes.size() == sizeof(EnemyInfoPacket));
    {
        const auto* ei = reinterpret_cast<const EnemyInfoPacket*>(s.bytes.data());
        CHECK(ei->netID == 77 && (ei->flags & EnemyInfoFlags::FromSpawner) && (ei->flags & EnemyInfoFlags::Combat));
        CHECK(SafeString(ei->source) == "BioD_ProMar_400Labs.Main_Sequence.SFXSeqAct_AIFactory2_3");
        CHECK(SafeString(ei->cls) == "SFXPawn_Cerberus_Trooper");
        // v0.18.27 (ME3 protocol 447): a player's drone/turret/decoy; its own bit
        CHECK((EnemyInfoFlags::Pet & (EnemyInfoFlags::FromSpawner | EnemyInfoFlags::Combat | EnemyInfoFlags::Unknown)) == 0);
        CHECK(!(ei->flags & EnemyInfoFlags::Pet));
    }
    CHECK(CheckPacket(s.bytes.data(), s.bytes.size(), /*fromHost=*/true, true) == PacketVerdict::Accept);
    CHECK(CheckPacket(s.bytes.data(), s.bytes.size(), /*fromHost=*/false, true) == PacketVerdict::WrongDirection);
    CHECK(CheckPacket(s.bytes.data(), s.bytes.size() + 1, /*fromHost=*/true, true) == PacketVerdict::BadSize);
    CHECK(!BuildInjectPacket("enemyinfo cls=x", s, err));
    // v0.14.0 (protocol 427): store purchases, client -> host request, host -> client result.
    CHECK(BuildInjectPacket("purchase store=BioD_CitHub_Shops.SFXGUIData_Store_0 item=SFXGameContent.SFXWeapon_Shotgun_Raider type=3", s, err));
    CHECK(s.bytes.size() == sizeof(PurchaseRequestPacket));
    CHECK(reinterpret_cast<const PurchaseRequestPacket*>(s.bytes.data())->itemType == 3);
    CHECK(SafeString(reinterpret_cast<const PurchaseRequestPacket*>(s.bytes.data())->item) == "SFXGameContent.SFXWeapon_Shotgun_Raider");
    CHECK(SafeString(reinterpret_cast<const PurchaseRequestPacket*>(s.bytes.data())->nestedStore).empty());
    CHECK(CheckPacket(s.bytes.data(), s.bytes.size(), /*fromHost=*/false, true) == PacketVerdict::Accept);
    CHECK(CheckPacket(s.bytes.data(), s.bytes.size(), /*fromHost=*/true, true) == PacketVerdict::WrongDirection);
    CHECK(CheckPacket(s.bytes.data(), s.bytes.size(), /*fromHost=*/false, false) == PacketVerdict::NotAuthenticated);
    CHECK(!BuildInjectPacket("purchase item=x", s, err));
    CHECK(!BuildInjectPacket("purchase store=a item=b type=19", s, err));
    CHECK(BuildInjectPacket("purchaseresult ok=0 price=1500 credits=900 reason=not_enough_credits", s, err));
    CHECK(s.bytes.size() == sizeof(PurchaseResultPacket));
    CHECK(reinterpret_cast<const PurchaseResultPacket*>(s.bytes.data())->creditsAfter == 900);
    CHECK(SafeString(reinterpret_cast<const PurchaseResultPacket*>(s.bytes.data())->reason) == "not enough credits");
    CHECK(CheckPacket(s.bytes.data(), s.bytes.size(), /*fromHost=*/true, true) == PacketVerdict::Accept);
    CHECK(CheckPacket(s.bytes.data(), s.bytes.size(), /*fromHost=*/false, true) == PacketVerdict::WrongDirection);
    // v0.9.0 (5.3, protocol 421): plot deltas host -> client, resync client -> host.
    CHECK(BuildInjectPacket("plot kind=int index=10500 value=3", s, err));
    CHECK(s.bytes.size() == sizeof(PlotDeltaPacket));
    CHECK(reinterpret_cast<const PlotDeltaPacket*>(s.bytes.data())->kind == PlotKind::Int);
    CHECK(reinterpret_cast<const PlotDeltaPacket*>(s.bytes.data())->entries[0].value == 3);
    CHECK(CheckPacket(s.bytes.data(), s.bytes.size(), /*fromHost=*/true, true) == PacketVerdict::Accept);
    CHECK(CheckPacket(s.bytes.data(), s.bytes.size(), /*fromHost=*/false, true) == PacketVerdict::WrongDirection);
    CHECK(!BuildInjectPacket("plot kind=bool", s, err));
    CHECK(BuildInjectPacket("plotresync", s, err));
    CHECK(CheckPacket(s.bytes.data(), s.bytes.size(), /*fromHost=*/false, true) == PacketVerdict::Accept);
    {   PlotBoolWordsPacket w{};
        CHECK(CheckPacket(reinterpret_cast<const uint8_t*>(&w), sizeof(w), /*fromHost=*/true, true) == PacketVerdict::Accept);
        CHECK(CheckPacket(reinterpret_cast<const uint8_t*>(&w), sizeof(w) - 1, /*fromHost=*/true, true) != PacketVerdict::Accept); }
    // v0.9.0 (5.2): the host releases a claim with a reason (underscores become spaces).
    CHECK(BuildInjectPacket("claimresult squad=none reason=Kaidan_left_the_squad", s, err));
    CHECK(s.bytes.size() == sizeof(SelectSquadmateResponsePacket));
    CHECK(SafeString(reinterpret_cast<const SelectSquadmateResponsePacket*>(s.bytes.data())->reason) == "Kaidan left the squad");
    CHECK(CheckPacket(s.bytes.data(), s.bytes.size(), /*fromHost=*/true, true) == PacketVerdict::Accept);
    // v0.9.0 (5.1): a medi-gel revive aimed at everyone who is down.
    CHECK(BuildInjectPacket("revive method=1 target=255", s, err));
    CHECK(reinterpret_cast<const ReviveRequestPacket*>(s.bytes.data())->targetSlot == kReviveEveryone);
    // v0.8.0 item 29 (protocol 420): galaxy map state host -> client.
    CHECK(BuildInjectPacket("galaxy cluster=Exodus system=Utopia", s, err));
    CHECK(s.bytes.size() == sizeof(GalaxyStatePacket));
    CHECK(SafeString(reinterpret_cast<const GalaxyStatePacket*>(s.bytes.data())->system) == "Utopia");
    CHECK(CheckPacket(s.bytes.data(), s.bytes.size(), /*fromHost=*/true, true) == PacketVerdict::Accept);
    CHECK(CheckPacket(s.bytes.data(), s.bytes.size(), /*fromHost=*/false, true) == PacketVerdict::Accept);   // ME3 458 / ports 508: a client pilot's map
    // ME3 458 / ME1+ME2 508: the galaxy map's helm, both directions, one fixed size
    CHECK(BuildInjectPacket("helm op=request", s, err));
    CHECK(s.bytes.size() == sizeof(HelmPacket));
    CHECK(reinterpret_cast<const HelmPacket*>(s.bytes.data())->op == HelmOp::Request);
    CHECK(CheckPacket(s.bytes.data(), s.bytes.size(), /*fromHost=*/false, true) == PacketVerdict::Accept);
    CHECK(CheckPacket(s.bytes.data(), s.bytes.size(), /*fromHost=*/true, true) == PacketVerdict::Accept);
    CHECK(CheckPacket(s.bytes.data(), s.bytes.size() - 1, /*fromHost=*/false, true) == PacketVerdict::BadSize);
    CHECK(CheckPacket(s.bytes.data(), s.bytes.size(), /*fromHost=*/false, false) != PacketVerdict::Accept);   // before the handshake
    CHECK(BuildInjectPacket("helm op=state slot=2 refused=1", s, err));
    CHECK(reinterpret_cast<const HelmPacket*>(s.bytes.data())->op == HelmOp::State);
    CHECK(reinterpret_cast<const HelmPacket*>(s.bytes.data())->pilotSlot == 2);
    CHECK(reinterpret_cast<const HelmPacket*>(s.bytes.data())->flags == kHelmRefused);
    CHECK(BuildInjectPacket("helm op=release", s, err));
    CHECK(reinterpret_cast<const HelmPacket*>(s.bytes.data())->op == HelmOp::Release);
    CHECK(BuildInjectPacket("helm op=state slot=255", s, err));
    CHECK(reinterpret_cast<const HelmPacket*>(s.bytes.data())->pilotSlot == kHelmNobody);
    CHECK(!BuildInjectPacket("helm", s, err));
    CHECK(!BuildInjectPacket("helm op=state slot=7", s, err));
    CHECK(!BuildInjectPacket("helm op=state refused=2", s, err));
    // the same protocols: a client pilot's galaxy-map action (C -> H) and the host's answer (H -> C)
    CHECK(BuildInjectPacket("galaxyaction op=resource a=5 b=1200 c=356663 id=7", s, err));
    CHECK(s.bytes.size() == sizeof(GalaxyActionPacket));
    {
        const auto* ga = reinterpret_cast<const GalaxyActionPacket*>(s.bytes.data());
        CHECK(ga->op == GalaxyActionOp::Resource && ga->a == 5 && ga->b == 1200 && ga->c == 356663 && ga->requestId == 7 && ga->pathHash == 0);
    }
    CHECK(CheckPacket(s.bytes.data(), s.bytes.size(), /*fromHost=*/false, true) == PacketVerdict::Accept);
    CHECK(CheckPacket(s.bytes.data(), s.bytes.size(), /*fromHost=*/true, true) == PacketVerdict::WrongDirection);
    CHECK(CheckPacket(s.bytes.data(), s.bytes.size() - 1, /*fromHost=*/false, true) == PacketVerdict::BadSize);
    CHECK(BuildInjectPacket("galaxyaction op=survey path=TheWorld.PersistentLevel.Main_Sequence.BioSeqEvt_GalaxyMap_3", s, err));
    {
        const auto* ga = reinterpret_cast<const GalaxyActionPacket*>(s.bytes.data());
        CHECK(ga->op == GalaxyActionOp::Survey && ga->pathHash != 0);
        CHECK(SafeString(ga->path) == "TheWorld.PersistentLevel.Main_Sequence.BioSeqEvt_GalaxyMap_3");
    }
    CHECK(!BuildInjectPacket("galaxyaction", s, err));
    CHECK(!BuildInjectPacket("galaxyaction op=land id=300", s, err));
    CHECK(BuildInjectPacket("galaxyresult op=buy result=declined a=12 id=7", s, err));
    CHECK(s.bytes.size() == sizeof(GalaxyActionResultPacket));
    {
        const auto* gr = reinterpret_cast<const GalaxyActionResultPacket*>(s.bytes.data());
        CHECK(gr->op == GalaxyActionOp::Buy && gr->result == GalaxyActionCode::Declined && gr->a == 12 && gr->requestId == 7);
    }
    CHECK(CheckPacket(s.bytes.data(), s.bytes.size(), /*fromHost=*/true, true) == PacketVerdict::Accept);
    CHECK(CheckPacket(s.bytes.data(), s.bytes.size(), /*fromHost=*/false, true) == PacketVerdict::WrongDirection);
    CHECK(!BuildInjectPacket("galaxyresult result=maybe", s, err));
    // ME2 512: the host's copy of a client's own vehicle (H -> C)
    CHECK(BuildInjectPacket("ownvehicle health=60 max=100 destroyed=1 serial=3", s, err));
    CHECK(s.bytes.size() == sizeof(OwnVehicleStatePacket));
    {
        const auto* ov = reinterpret_cast<const OwnVehicleStatePacket*>(s.bytes.data());
        CHECK(ov->type == PacketType::OwnVehicleState && ov->health == 60 && ov->healthMax == 100 && ov->serial == 3 && (ov->flags & kOwnVehicleDestroyed));
    }
    CHECK(CheckPacket(s.bytes.data(), s.bytes.size(), /*fromHost=*/true, true) == PacketVerdict::Accept);
    CHECK(CheckPacket(s.bytes.data(), s.bytes.size(), /*fromHost=*/false, true) == PacketVerdict::WrongDirection);
    CHECK(CheckPacket(s.bytes.data(), s.bytes.size() - 1, /*fromHost=*/true, true) == PacketVerdict::BadSize);
    // ME2 519: the host's mission-failed screen (H -> C)
    CHECK(BuildInjectPacket("missionfailed failed=1 serial=2", s, err));
    CHECK(s.bytes.size() == sizeof(HostMissionFailedPacket));
    {
        const auto* mf = reinterpret_cast<const HostMissionFailedPacket*>(s.bytes.data());
        CHECK(mf->type == PacketType::HostMissionFailed && mf->failed == 1 && mf->serial == 2);
    }
    CHECK(CheckPacket(s.bytes.data(), s.bytes.size(), /*fromHost=*/true, true) == PacketVerdict::Accept);
    CHECK(CheckPacket(s.bytes.data(), s.bytes.size(), /*fromHost=*/false, true) == PacketVerdict::WrongDirection);
    CHECK(CheckPacket(s.bytes.data(), s.bytes.size() - 1, /*fromHost=*/true, true) == PacketVerdict::BadSize);
    CHECK(!BuildInjectPacket("missionfailed serial=70000", s, err));
    // ME1 521: a host matinee's position for a late copy (H -> C)
    CHECK(sizeof(KismetOpSeekPacket) == 16 && offsetof(KismetOpSeekPacket, opPathHash) == 4 && offsetof(KismetOpSeekPacket, position) == 8);
    CHECK(BuildInjectPacket("opseek path=BIOA_PRO10_02_DSG.TheWorld.PersistentLevel.Main_Sequence.SeqAct_Interp_1 pos=12 rate=1", s, err));
    CHECK(s.bytes.size() == sizeof(KismetOpSeekPacket));
    {
        const auto* sk = reinterpret_cast<const KismetOpSeekPacket*>(s.bytes.data());
        CHECK(sk->type == PacketType::KismetOpSeek && sk->position == 12.0f && sk->playRate == 1.0f &&
              sk->opPathHash == Fnv1a32("BIOA_PRO10_02_DSG.TheWorld.PersistentLevel.Main_Sequence.SeqAct_Interp_1"));
    }
    CHECK(CheckPacket(s.bytes.data(), s.bytes.size(), /*fromHost=*/true, true) == PacketVerdict::Accept);
    CHECK(CheckPacket(s.bytes.data(), s.bytes.size(), /*fromHost=*/false, true) == PacketVerdict::WrongDirection);
    CHECK(CheckPacket(s.bytes.data(), s.bytes.size() - 1, /*fromHost=*/true, true) == PacketVerdict::BadSize);
    CHECK(!BuildInjectPacket("opseek pos=3", s, err));
    // ME1 511: the host's Shepard's look (H -> C)
    CHECK(BuildInjectPacket("shepardlook armor=i12.m3.l5 helmet=1 crew=1", s, err));
    CHECK(s.bytes.size() == sizeof(ShepardLookPacket));
    {
        const auto* sl = reinterpret_cast<const ShepardLookPacket*>(s.bytes.data());
        CHECK(sl->type == PacketType::ShepardLook && sl->flags == (kShepLookHelmet | kShepLookCrew) && std::string(sl->armor) == "i12.m3.l5");
    }
    // ME1/ME2 516: a host enemy's power on the clients' copies (H -> C)
    {
        InjectSpec e;
        CHECK(BuildInjectPacket("enemycast caster=77 target=5 power=TURRET_AntiTank_LR x=1 y=2 z=3", e, err));
        CHECK(e.bytes.size() == sizeof(EnemyCastFxPacket));
        const auto* ec = reinterpret_cast<const EnemyCastFxPacket*>(e.bytes.data());
        CHECK(ec->type == PacketType::EnemyCastFx && ec->casterNetID == 77 && ec->targetNetID == 5 && ec->aimZ == 3.0f &&
              std::string(ec->powerName) == "TURRET_AntiTank_LR");
        CHECK(CheckPacket(e.bytes.data(), e.bytes.size(), /*fromHost=*/true, true) == PacketVerdict::Accept);
        CHECK(CheckPacket(e.bytes.data(), e.bytes.size(), /*fromHost=*/false, true) == PacketVerdict::WrongDirection);
        CHECK(CheckPacket(e.bytes.data(), e.bytes.size() + 1, /*fromHost=*/true, true) == PacketVerdict::BadSize);
    }
    // ME1/ME2 515: a galaxy-map message the host's game showed (H -> C)
    {
        InjectSpec g;
        CHECK(BuildInjectPacket("galaxynotice strref=174200 slot=2 text=Mineral_deposit", g, err));
        CHECK(g.bytes.size() == sizeof(GalaxyNoticePacket));
        const auto* gn = reinterpret_cast<const GalaxyNoticePacket*>(g.bytes.data());
        CHECK(gn->type == PacketType::GalaxyNotice && gn->strRef == 174200 && gn->slot == 2 && std::string(gn->text) == "Mineral_deposit");
        CHECK(CheckPacket(g.bytes.data(), g.bytes.size(), /*fromHost=*/true, true) == PacketVerdict::Accept);
        CHECK(CheckPacket(g.bytes.data(), g.bytes.size(), /*fromHost=*/false, true) == PacketVerdict::WrongDirection);
        CHECK(CheckPacket(g.bytes.data(), g.bytes.size() - 1, /*fromHost=*/true, true) == PacketVerdict::BadSize);
    }
    CHECK(CheckPacket(s.bytes.data(), s.bytes.size(), /*fromHost=*/true, true) == PacketVerdict::Accept);
    CHECK(CheckPacket(s.bytes.data(), s.bytes.size(), /*fromHost=*/false, true) == PacketVerdict::WrongDirection);
    CHECK(CheckPacket(s.bytes.data(), s.bytes.size() + 1, /*fromHost=*/true, true) == PacketVerdict::BadSize);
    CHECK(!BuildInjectPacket("ownvehicle serial=300", s, err));
    // v0.8.0 item 25 (protocol 420): squad upgrade request client -> host, result host -> client.
    CHECK(BuildInjectPacket("squadup", s, err));
    CHECK(s.bytes.size() == sizeof(SquadUpgradeRequestPacket));
    CHECK(CheckPacket(s.bytes.data(), s.bytes.size(), /*fromHost=*/false, true) == PacketVerdict::Accept);
    CHECK(CheckPacket(s.bytes.data(), s.bytes.size(), /*fromHost=*/true, true) == PacketVerdict::WrongDirection);
    CHECK(BuildInjectPacket("squadresult ok=0 reason=no", s, err));
    CHECK(reinterpret_cast<const SquadUpgradeResultPacket*>(s.bytes.data())->ok == 0);
    CHECK(CheckPacket(s.bytes.data(), s.bytes.size(), /*fromHost=*/true, true) == PacketVerdict::Accept);
    // v0.8.0 item 30 (protocol 420): extra enemy host -> client.
    CHECK(BuildInjectPacket("extra archetype=BioP_Cat001.Enemy.Trooper id=77", s, err));
    CHECK(s.bytes.size() == sizeof(ExtraEnemyPacket));
    CHECK(reinterpret_cast<const ExtraEnemyPacket*>(s.bytes.data())->netID == 77);
    CHECK(SafeString(reinterpret_cast<const ExtraEnemyPacket*>(s.bytes.data())->archetype) == "BioP_Cat001.Enemy.Trooper");
    CHECK(CheckPacket(s.bytes.data(), s.bytes.size(), /*fromHost=*/true, true) == PacketVerdict::Accept);
    CHECK(CheckPacket(s.bytes.data(), s.bytes.size(), /*fromHost=*/false, true) == PacketVerdict::WrongDirection);
    CHECK(!BuildInjectPacket("extra id=1", s, err));
    // v0.8.0 item 27 (protocol 420): melee client -> host, grab host -> client.
    CHECK(BuildInjectPacket("melee action=69 victim=12", s, err));
    CHECK(s.bytes.size() == sizeof(MeleeActionPacket));
    CHECK(reinterpret_cast<const MeleeActionPacket*>(s.bytes.data())->action == 69);
    CHECK(CheckPacket(s.bytes.data(), s.bytes.size(), /*fromHost=*/false, true) == PacketVerdict::Accept);
    CHECK(CheckPacket(s.bytes.data(), s.bytes.size(), /*fromHost=*/true, true) == PacketVerdict::WrongDirection);
    CHECK(BuildInjectPacket("grab slot=2 active=0", s, err));
    CHECK(s.bytes.size() == sizeof(SyncGrabPacket));
    CHECK(reinterpret_cast<const SyncGrabPacket*>(s.bytes.data())->slot == 2 && reinterpret_cast<const SyncGrabPacket*>(s.bytes.data())->active == 0);
    CHECK(CheckPacket(s.bytes.data(), s.bytes.size(), /*fromHost=*/true, true) == PacketVerdict::Accept);
    CHECK(!BuildInjectPacket("melee action=300", s, err));
    // v0.8.0 item 24 (protocol 420): combo replay host -> client.
    CHECK(BuildInjectPacket("combo det=1 src=0 target=99 effect=SFXGameEffect_PowerCombo_Cryo", s, err));
    CHECK(s.bytes.size() == sizeof(PowerComboFxPacket));
    CHECK(reinterpret_cast<const PowerComboFxPacket*>(s.bytes.data())->detonator == 1);
    CHECK(reinterpret_cast<const PowerComboFxPacket*>(s.bytes.data())->targetNetID == 99);
    CHECK(SafeString(reinterpret_cast<const PowerComboFxPacket*>(s.bytes.data())->effectClass) == "SFXGameEffect_PowerCombo_Cryo");
    CHECK(CheckPacket(s.bytes.data(), s.bytes.size(), /*fromHost=*/true, true) == PacketVerdict::Accept);
    CHECK(CheckPacket(s.bytes.data(), s.bytes.size(), /*fromHost=*/false, true) == PacketVerdict::WrongDirection);
    // v0.18.5 (protocol 436): squad menu mods and outfits, requests client -> host, answers host -> client, handshake first.
    CHECK(BuildInjectPacket("modrequest group=0 weapon=SFXWeapon_AssaultRifle_Avenger mod1=SFXGameContent.SFXWeaponMod_AssaultRifleDamage", s, err));
    CHECK(s.bytes.size() == sizeof(WeaponModRequestPacket));
    CHECK(SafeString(reinterpret_cast<const WeaponModRequestPacket*>(s.bytes.data())->mod[0]) == "SFXGameContent.SFXWeaponMod_AssaultRifleDamage");
    CHECK(CheckPacket(s.bytes.data(), s.bytes.size(), /*fromHost=*/false, true) == PacketVerdict::Accept);
    CHECK(CheckPacket(s.bytes.data(), s.bytes.size(), /*fromHost=*/true, true) == PacketVerdict::WrongDirection);
    CHECK(CheckPacket(s.bytes.data(), s.bytes.size(), /*fromHost=*/false, false) != PacketVerdict::Accept);
    CHECK(BuildInjectPacket("modresult ok=0 squad=liara group=3 weapon=SFXWeapon_SMG_Shuriken reason=locked", s, err));
    CHECK(s.bytes.size() == sizeof(WeaponModResultPacket));
    CHECK(reinterpret_cast<const WeaponModResultPacket*>(s.bytes.data())->result == kMenuResultRefused);
    CHECK(reinterpret_cast<const WeaponModResultPacket*>(s.bytes.data())->squadmate == SquadmateID::Liara);
    CHECK(CheckPacket(s.bytes.data(), s.bytes.size(), /*fromHost=*/true, true) == PacketVerdict::Accept);
    CHECK(!BuildInjectPacket("modrequest group=7 weapon=x", s, err));
    CHECK(BuildInjectPacket("outfitrequest id=9", s, err));
    CHECK(s.bytes.size() == sizeof(OutfitRequestPacket) && reinterpret_cast<const OutfitRequestPacket*>(s.bytes.data())->appearanceId == 9);
    CHECK(CheckPacket(s.bytes.data(), s.bytes.size(), /*fromHost=*/false, true) == PacketVerdict::Accept);
    CHECK(BuildInjectPacket("outfitresult squad=kaidan id=3", s, err));
    CHECK(s.bytes.size() == sizeof(OutfitResultPacket));
    CHECK(CheckPacket(s.bytes.data(), s.bytes.size(), /*fromHost=*/true, true) == PacketVerdict::Accept);
    CHECK(CheckPacket(s.bytes.data(), s.bytes.size(), /*fromHost=*/false, true) == PacketVerdict::WrongDirection);
    // v0.18.4 D1 (protocol 434): a host cast to play on the copy, host -> client only, fixed size.
    CHECK(BuildInjectPacket("powercastfx caster=2 power=Singularity id=4 proj=1 target=77 x=1 y=2 z=3", s, err));
    CHECK(s.bytes.size() == sizeof(PowerCastFxPacket));
    CHECK(reinterpret_cast<const PowerCastFxPacket*>(s.bytes.data())->caster == 2);
    CHECK(reinterpret_cast<const PowerCastFxPacket*>(s.bytes.data())->powerID == 4);
    CHECK(reinterpret_cast<const PowerCastFxPacket*>(s.bytes.data())->flags == kCastFxProjectile);
    CHECK(reinterpret_cast<const PowerCastFxPacket*>(s.bytes.data())->targetNetID == 77);
    CHECK(SafeString(reinterpret_cast<const PowerCastFxPacket*>(s.bytes.data())->powerName) == "Singularity");
    CHECK(CheckPacket(s.bytes.data(), s.bytes.size(), /*fromHost=*/true, true) == PacketVerdict::Accept);
    CHECK(CheckPacket(s.bytes.data(), s.bytes.size(), /*fromHost=*/false, true) == PacketVerdict::WrongDirection);
    CHECK(CheckPacket(s.bytes.data(), s.bytes.size() - 1, /*fromHost=*/true, true) != PacketVerdict::Accept);
    CHECK(!BuildInjectPacket("powercastfx caster=0", s, err));
    // v0.18.6 T7.2 (protocol 437): a buff power's armour on / off rides the same packet.
    CHECK(BuildInjectPacket("powercastfx caster=1 power=TechArmor cmd=2", s, err));
    CHECK(reinterpret_cast<const PowerCastFxPacket*>(s.bytes.data())->cmd == kCastFxBuffOn);
    CHECK(BuildInjectPacket("powercastfx caster=1 power=TechArmor cmd=3", s, err));
    CHECK(reinterpret_cast<const PowerCastFxPacket*>(s.bytes.data())->cmd == kCastFxBuffOff);
    CHECK(!BuildInjectPacket("powercastfx caster=1 power=TechArmor cmd=4", s, err));
    // v0.8.0 item 26 (protocol 420): pickups. Request client -> host, taken host -> client.
    // v0.18.1 (protocol 432): armor nodes are kind 4.
    CHECK(BuildInjectPacket("pickup kind=4 hash=5", s, err));
    CHECK(reinterpret_cast<const PickupRequestPacket*>(s.bytes.data())->kind == PickupKind::Armor);
    CHECK(BuildInjectPacket("pickup kind=5 hash=5", s, err));    // v0.18.4 (protocol 435): weapon / mod nodes
    CHECK(reinterpret_cast<const PickupRequestPacket*>(s.bytes.data())->kind == PickupKind::Node);
    CHECK(!BuildInjectPacket("pickup kind=6 hash=5", s, err));
    CHECK(BuildInjectPacket("pickup kind=1 hash=4000000000 x=1 y=2 z=3", s, err));
    CHECK(s.bytes.size() == sizeof(PickupRequestPacket));
    CHECK(reinterpret_cast<const PickupRequestPacket*>(s.bytes.data())->pathHash == 4000000000u);
    CHECK(CheckPacket(s.bytes.data(), s.bytes.size(), /*fromHost=*/false, true) == PacketVerdict::Accept);
    CHECK(CheckPacket(s.bytes.data(), s.bytes.size(), /*fromHost=*/true, true) == PacketVerdict::WrongDirection);
    CHECK(CheckPacket(s.bytes.data(), s.bytes.size(), /*fromHost=*/false, /*auth=*/false) != PacketVerdict::Accept);
    CHECK(BuildInjectPacket("pickuptaken kind=2 hash=7 by=1", s, err));
    CHECK(s.bytes.size() == sizeof(PickupTakenPacket));
    CHECK(reinterpret_cast<const PickupTakenPacket*>(s.bytes.data())->byPlayer == 1);
    CHECK(CheckPacket(s.bytes.data(), s.bytes.size(), /*fromHost=*/true, true) == PacketVerdict::Accept);
    CHECK(!BuildInjectPacket("pickup kind=9", s, err));
    // v0.18.4 S5 (protocol 435): pickup stores host -> client.
    CHECK(BuildInjectPacket("pickupstore guid=1,-2,3,4 by=2", s, err));
    CHECK(s.bytes.size() == sizeof(PickupStorePacket));
    CHECK(reinterpret_cast<const PickupStorePacket*>(s.bytes.data())->kind == PickupStoreKind::UsedGuid);
    CHECK(reinterpret_cast<const PickupStorePacket*>(s.bytes.data())->guid[1] == -2);
    CHECK(reinterpret_cast<const PickupStorePacket*>(s.bytes.data())->byPlayer == 2);
    CHECK(CheckPacket(s.bytes.data(), s.bytes.size(), /*fromHost=*/true, true) == PacketVerdict::Accept);
    CHECK(CheckPacket(s.bytes.data(), s.bytes.size(), /*fromHost=*/false, true) == PacketVerdict::WrongDirection);
    CHECK(BuildInjectPacket("pickupstore var=SFXGameContent.SFXWeapon_Shotgun_Raider value=2", s, err));
    CHECK(reinterpret_cast<const PickupStorePacket*>(s.bytes.data())->kind == PickupStoreKind::PlayerVariable);
    CHECK(reinterpret_cast<const PickupStorePacket*>(s.bytes.data())->value == 2);
    CHECK(SafeString(reinterpret_cast<const PickupStorePacket*>(s.bytes.data())->name) == "SFXGameContent.SFXWeapon_Shotgun_Raider");
    CHECK(!BuildInjectPacket("pickupstore guid=1,2", s, err));
    // v0.18.6 T2 (protocol 437): where the host is, host -> client, handshake first.
    CHECK(BuildInjectPacket("hostmenu where=1", s, err));
    CHECK(s.bytes.size() == sizeof(HostMenuStatePacket));
    CHECK(reinterpret_cast<const HostMenuStatePacket*>(s.bytes.data())->where == HostMenuWhere::MainMenu);
    CHECK(CheckPacket(s.bytes.data(), s.bytes.size(), /*fromHost=*/true, true) == PacketVerdict::Accept);
    CHECK(CheckPacket(s.bytes.data(), s.bytes.size(), /*fromHost=*/false, true) == PacketVerdict::WrongDirection);
    CHECK(CheckPacket(s.bytes.data(), s.bytes.size(), /*fromHost=*/true, /*auth=*/false) != PacketVerdict::Accept);
    CHECK(!BuildInjectPacket("hostmenu where=7", s, err));
    // v0.18.17 (protocol 443, WORKLIST_2026-10-25b M5.1): in a game, can't save here yet; a joiner waits
    CHECK(BuildInjectPacket("hostmenu where=3", s, err));
    CHECK(reinterpret_cast<const HostMenuStatePacket*>(s.bytes.data())->where == HostMenuWhere::CantSaveHere);
    CHECK(CheckPacket(s.bytes.data(), s.bytes.size(), /*fromHost=*/true, true) == PacketVerdict::Accept);
    CHECK(!BuildInjectPacket("hostmenu where=4", s, err));
    // v0.18.18 (protocol 444, WORKLIST_2026-10-25c N3): the host's black screen rides in CutsceneStateSync.inCinematic
    {
        CutsceneStateSyncPacket cp{};
        cp.inCinematic = 1 | kCinematicHostBlackScreen;
        CHECK(sizeof(CutsceneStateSyncPacket) == 1 + 1 + 3 * 4 + 3 * 4 + 4);
        CHECK((cp.inCinematic & kCinematicHostBlackScreen) != 0 && (cp.inCinematic & 1) != 0);
        // ME3 protocol 459 (v0.21.19): the host's cinematic helmet option, a bit of its own
        CHECK((kCinematicHostHideHelmet & (1 | kCinematicHostBlackScreen)) == 0);
        CHECK((kCinematicHostNoSceneCam & (1 | kCinematicHostBlackScreen | kCinematicHostHideHelmet)) == 0);   // v0.21.158 (protocol 462)
        CHECK(CheckPacket(reinterpret_cast<const uint8_t*>(&cp), sizeof(cp), /*fromHost=*/true, true) == PacketVerdict::Accept);
    }
    CHECK(BuildInjectPacket("hostsaved kind=1 career=John_11 file=Save_0004.pcsav", s, err));
    CHECK(s.bytes.size() == sizeof(HostSaveChangedPacket));
    CHECK(reinterpret_cast<const HostSaveChangedPacket*>(s.bytes.data())->kind == SaveChangeKind::Loaded);
    CHECK(SafeString(reinterpret_cast<const HostSaveChangedPacket*>(s.bytes.data())->saveFileName) == "Save_0004.pcsav");
    CHECK(CheckPacket(s.bytes.data(), s.bytes.size(), /*fromHost=*/true, true) == PacketVerdict::Accept);
    CHECK(!BuildInjectPacket("hostsaved kind=3 career=a file=b", s, err));
    // v0.18.6 D-b (protocol 437): the regen rules. Host -> client, handshake first. v0.18.15 (protocol 441): StoryBorrowTime
    // (0x5B) is gone; the type is unknown now, so a packet of it is refused.
    CHECK(!BuildInjectPacket("lendtime slot=1 secs=12.5", s, err));
    {
        const uint8_t old[4] = { 0x5B, 1, 0x7D, 0 };
        CHECK(CheckPacket(old, sizeof(old), /*fromHost=*/true, true) != PacketVerdict::Accept);
    }
    CHECK(BuildInjectPacket("regenrules delay=12 refill=10", s, err));
    CHECK(s.bytes.size() == sizeof(SquadRegenRulesPacket));
    CHECK(reinterpret_cast<const SquadRegenRulesPacket*>(s.bytes.data())->delaySec == 12);
    CHECK(reinterpret_cast<const SquadRegenRulesPacket*>(s.bytes.data())->refillSec == 10);
    CHECK(CheckPacket(s.bytes.data(), s.bytes.size(), /*fromHost=*/true, true) == PacketVerdict::Accept);
    CHECK(CheckPacket(s.bytes.data(), s.bytes.size(), /*fromHost=*/true, /*auth=*/false) != PacketVerdict::Accept);
    CHECK(!BuildInjectPacket("regenrules delay=99", s, err));
#if ME_GAME == 3
    // v0.18.10 B6/B4 (protocol 439): the hit flash and the extra-power request / result.
    CHECK(BuildInjectPacket("hitflash squad=liara type=SFXDamageType_Explosion", s, err));
    CHECK(s.bytes.size() == sizeof(HitFlashPacket));
    CHECK(reinterpret_cast<const HitFlashPacket*>(s.bytes.data())->squadmate == SquadmateID::Liara);
    CHECK(SafeString(reinterpret_cast<const HitFlashPacket*>(s.bytes.data())->damageType) == "SFXDamageType_Explosion");
    CHECK(CheckPacket(s.bytes.data(), s.bytes.size(), /*fromHost=*/true, true) == PacketVerdict::Accept);
    CHECK(CheckPacket(s.bytes.data(), s.bytes.size(), /*fromHost=*/false, true) == PacketVerdict::WrongDirection);
    CHECK(!BuildInjectPacket("hitflash", s, err));
    CHECK(BuildInjectPacket("learnpower power=SFXGameContent.SFXPowerCustomAction_Warp", s, err));
    CHECK(s.bytes.size() == sizeof(LearnPowerRequestPacket));
    CHECK(reinterpret_cast<const LearnPowerRequestPacket*>(s.bytes.data())->action == kLearnPower);
    CHECK(CheckPacket(s.bytes.data(), s.bytes.size(), /*fromHost=*/false, true) == PacketVerdict::Accept);
    CHECK(CheckPacket(s.bytes.data(), s.bytes.size(), /*fromHost=*/true, true) == PacketVerdict::WrongDirection);
    CHECK(BuildInjectPacket("learnpower action=2", s, err));
    CHECK(!BuildInjectPacket("learnpower action=0", s, err));
    CHECK(!BuildInjectPacket("learnpower action=7 power=x", s, err));
    CHECK(BuildInjectPacket("learnresult squad=kaidan action=3 allowed=1 max=2 points=4", s, err));
    CHECK(s.bytes.size() == sizeof(LearnPowerResultPacket));
    CHECK(reinterpret_cast<const LearnPowerResultPacket*>(s.bytes.data())->action == kLearnRules);
    CHECK(reinterpret_cast<const LearnPowerResultPacket*>(s.bytes.data())->points == 4);
    CHECK(CheckPacket(s.bytes.data(), s.bytes.size(), /*fromHost=*/true, true) == PacketVerdict::Accept);
    CHECK(!BuildInjectPacket("learnresult squad=kaidan max=9", s, err));
    // v0.18.13 J5 (protocol 440): the host's extra powers for late joiners
    CHECK(BuildInjectPacket("learnresult squad=kaidan action=4 power=SFXGameContent.SFXPowerCustomAction_Warp points=2", s, err));
    CHECK(reinterpret_cast<const LearnPowerResultPacket*>(s.bytes.data())->action == kLearnSync);
    CHECK(CheckPacket(s.bytes.data(), s.bytes.size(), /*fromHost=*/true, true) == PacketVerdict::Accept);
    // v0.18.16 (protocol 442): the end of a squadmate's list (max = how many were listed); a client removes the rest
    CHECK(BuildInjectPacket("learnresult squad=kaidan action=5 max=1 points=3", s, err));
    CHECK(reinterpret_cast<const LearnPowerResultPacket*>(s.bytes.data())->action == kLearnSyncEnd);
    CHECK(reinterpret_cast<const LearnPowerResultPacket*>(s.bytes.data())->maxExtra == 1);
    CHECK(CheckPacket(s.bytes.data(), s.bytes.size(), /*fromHost=*/true, true) == PacketVerdict::Accept);
    CHECK(!BuildInjectPacket("learnresult squad=kaidan action=6", s, err));
    // v0.18.34 H1 (protocol 448): the host's world streaming state names
    CHECK(BuildInjectPacket("streamstates names=ChaseStarted,SS_PREPARE_CHASE on=ChaseStarted map=BioP_ProMar", s, err));
    CHECK(s.bytes.size() == sizeof(WorldStreamStatesPacket));
    CHECK(reinterpret_cast<const WorldStreamStatesPacket*>(s.bytes.data())->count == 2);
    CHECK(reinterpret_cast<const WorldStreamStatesPacket*>(s.bytes.data())->enabledBits == 1u);
    CHECK(SafeString(reinterpret_cast<const WorldStreamStatesPacket*>(s.bytes.data())->names[1]) == "SS_PREPARE_CHASE");
    CHECK(CheckPacket(s.bytes.data(), s.bytes.size(), /*fromHost=*/true, true) == PacketVerdict::Accept);
    CHECK(CheckPacket(s.bytes.data(), s.bytes.size(), /*fromHost=*/false, true) == PacketVerdict::WrongDirection);
    CHECK(CheckPacket(s.bytes.data(), s.bytes.size() - 1, /*fromHost=*/true, true) == PacketVerdict::BadSize);
    {
        std::vector<uint8_t> bad = s.bytes;
        bad[1] = kMaxWorldStreamStates + 1;
        CHECK(CheckPacket(bad.data(), bad.size(), /*fromHost=*/true, true) == PacketVerdict::BadSize);
    }
    CHECK(!BuildInjectPacket("streamstates", s, err));
    // v0.18.68 X2 (protocol 449): a co-op player's walk body animation, both directions
    CHECK(BuildInjectPacket("bodyanim seq=DP_LeanBar_Drink set=G_DYN_HMM_DP_BarActions time=1.5 rate=0.8", s, err));
    CHECK(s.bytes.size() == sizeof(BodyAnimPacket));
    CHECK(reinterpret_cast<const BodyAnimPacket*>(s.bytes.data())->playing == 1);
    CHECK(SafeString(reinterpret_cast<const BodyAnimPacket*>(s.bytes.data())->seqName) == "DP_LeanBar_Drink");
    CHECK(SafeString(reinterpret_cast<const BodyAnimPacket*>(s.bytes.data())->setName) == "G_DYN_HMM_DP_BarActions");
    CHECK(CheckPacket(s.bytes.data(), s.bytes.size(), /*fromHost=*/false, true) == PacketVerdict::Accept);
    CHECK(CheckPacket(s.bytes.data(), s.bytes.size(), /*fromHost=*/true, true) == PacketVerdict::Accept);
    CHECK(CheckPacket(s.bytes.data(), s.bytes.size() - 1, /*fromHost=*/false, true) == PacketVerdict::BadSize);
    CHECK(BuildInjectPacket("bodyanim playing=0", s, err));
    CHECK(reinterpret_cast<const BodyAnimPacket*>(s.bytes.data())->playing == 0);
    CHECK(!BuildInjectPacket("bodyanim", s, err));
    CHECK(!BuildInjectPacket("bodyanim seq=x playing=2", s, err));
    // ME1 v0.21.319 (protocol 524): grenades, both directions, one fixed size
    CHECK(BuildInjectPacket("grenade op=state id=7 slot=2 stuck=1 left=4 x=100 y=-200.5 z=30 vx=1300", s, err));
    CHECK(s.bytes.size() == sizeof(GrenadePacket));
    {
        const auto* gr = reinterpret_cast<const GrenadePacket*>(s.bytes.data());
        CHECK(gr->op == GrenadeOp::State && gr->id == 7 && gr->slot == 2 && gr->stuck == 1 && gr->left == 4);
        CHECK(gr->pos[0] == 100.0f && gr->pos[1] == -200.5f && gr->pos[2] == 30.0f && gr->vel[0] == 1300.0f);
    }
    CHECK(CheckPacket(s.bytes.data(), s.bytes.size(), true, true) == PacketVerdict::Accept);
    CHECK(CheckPacket(s.bytes.data(), s.bytes.size() - 1, true, true) == PacketVerdict::BadSize);
    CHECK(BuildInjectPacket("grenade op=throw x=1 y=2 z=3", s, err));
    CHECK(CheckPacket(s.bytes.data(), s.bytes.size(), false, true) == PacketVerdict::Accept);
    CHECK(CheckPacket(s.bytes.data(), s.bytes.size(), false, false) != PacketVerdict::Accept);
    CHECK(BuildInjectPacket("grenade op=arm slot=2", s, err));   // 525
    CHECK(reinterpret_cast<const GrenadePacket*>(s.bytes.data())->op == GrenadeOp::Arm && reinterpret_cast<const GrenadePacket*>(s.bytes.data())->slot == 2);
    CHECK(CheckPacket(s.bytes.data(), s.bytes.size(), true, true) == PacketVerdict::Accept);
    CHECK(!BuildInjectPacket("grenade", s, err));
    CHECK(!BuildInjectPacket("grenade op=state left=200", s, err));
    // v0.20.113 (ME1 D2, protocol 506): the Mako gunner seat, both directions, one fixed size
    CHECK(BuildInjectPacket("makogunner op=aim x=100 y=-200.5 z=30 fire=3 target=77 seq=9", s, err));
    CHECK(s.bytes.size() == sizeof(MakoGunnerPacket));
    {
        const auto* mg = reinterpret_cast<const MakoGunnerPacket*>(s.bytes.data());
        CHECK(mg->op == MakoGunnerOp::Aim && mg->fire == (kMakoFireGun | kMakoFireCannon) && mg->targetNetId == 77 && mg->sequence == 9);
        CHECK(mg->aim[0] == 100.0f && mg->aim[1] == -200.5f && mg->aim[2] == 30.0f);
    }
    CHECK(CheckPacket(s.bytes.data(), s.bytes.size(), /*fromHost=*/false, true) == PacketVerdict::Accept);
    CHECK(CheckPacket(s.bytes.data(), s.bytes.size(), /*fromHost=*/true, true) == PacketVerdict::Accept);
    CHECK(CheckPacket(s.bytes.data(), s.bytes.size() - 1, /*fromHost=*/false, true) == PacketVerdict::BadSize);
    CHECK(CheckPacket(s.bytes.data(), s.bytes.size(), /*fromHost=*/false, false) != PacketVerdict::Accept);   // before the handshake
    CHECK(BuildInjectPacket("makogunner op=state slot=1 paused=1", s, err));
    CHECK(reinterpret_cast<const MakoGunnerPacket*>(s.bytes.data())->op == MakoGunnerOp::State);
    CHECK(reinterpret_cast<const MakoGunnerPacket*>(s.bytes.data())->gunnerSlot == 1);
    CHECK(reinterpret_cast<const MakoGunnerPacket*>(s.bytes.data())->fire == kMakoSeatPaused);
    CHECK(BuildInjectPacket("makogunner op=take", s, err));
    CHECK(reinterpret_cast<const MakoGunnerPacket*>(s.bytes.data())->op == MakoGunnerOp::Take);
    CHECK(!BuildInjectPacket("makogunner", s, err));
    CHECK(!BuildInjectPacket("makogunner op=aim fire=4", s, err));
    CHECK(!BuildInjectPacket("makogunner op=state slot=7", s, err));
    // v0.18.92 (census worklist C2, protocol 455): the outputs a host check / random pick fired
    CHECK(BuildInjectPacket("opresult path=BioD_ProMar_120Gatehouse.TheWorld.PersistentLevel.Main_Sequence.BioSeqAct_CheckIfInVolume_3 mask=2", s, err));
    CHECK(s.bytes.size() == sizeof(KismetOpResultPacket));
    CHECK(reinterpret_cast<const KismetOpResultPacket*>(s.bytes.data())->outputMask == 2u);
    CHECK(reinterpret_cast<const KismetOpResultPacket*>(s.bytes.data())->pathHash ==
          Fnv1a32("BioD_ProMar_120Gatehouse.TheWorld.PersistentLevel.Main_Sequence.BioSeqAct_CheckIfInVolume_3"));
    CHECK(CheckPacket(s.bytes.data(), s.bytes.size(), /*fromHost=*/true, true) == PacketVerdict::Accept);
    CHECK(CheckPacket(s.bytes.data(), s.bytes.size(), /*fromHost=*/false, true) == PacketVerdict::WrongDirection);
    CHECK(CheckPacket(s.bytes.data(), s.bytes.size() - 1, /*fromHost=*/true, true) == PacketVerdict::BadSize);
    CHECK(!BuildInjectPacket("opresult mask=1", s, err));
    CHECK(!BuildInjectPacket("opresult path=x mask=0", s, err));
#endif
    // v0.18.94 (census #4, ME3 protocol 456; the packet and its rule are shared): the op-net digest, both directions, variable size
    CHECK(BuildInjectPacket("opnet map=BioP_ProMar seq=3 start=1 ops=1a2b3c4d:2,deadbeef:5:5", s, err));
    CHECK(s.bytes.size() == sizeof(OpNetDigestHeader) + 2 * sizeof(OpNetEntry));
    CHECK(reinterpret_cast<const OpNetDigestHeader*>(s.bytes.data())->count == 2);
    CHECK(reinterpret_cast<const OpNetDigestHeader*>(s.bytes.data())->flags == kOpNetWorldStart);
    CHECK(reinterpret_cast<const OpNetDigestHeader*>(s.bytes.data())->mapHash == Fnv1a32("biop_promar"));
    CHECK(reinterpret_cast<const OpNetEntry*>(s.bytes.data() + sizeof(OpNetDigestHeader))[1].pathHash == 0xdeadbeefu);
    CHECK(reinterpret_cast<const OpNetEntry*>(s.bytes.data() + sizeof(OpNetDigestHeader))[1].skipped == 5);
    CHECK(CheckPacket(s.bytes.data(), s.bytes.size(), /*fromHost=*/true, true) == PacketVerdict::Accept);
    CHECK(CheckPacket(s.bytes.data(), s.bytes.size(), /*fromHost=*/false, true) == PacketVerdict::Accept);
    CHECK(BuildInjectPacket("opnet map=BioP_ProMar start=1", s, err));
    CHECK(s.bytes.size() == sizeof(OpNetDigestHeader));
    CHECK(CheckPacket(s.bytes.data(), s.bytes.size(), /*fromHost=*/true, true) == PacketVerdict::Accept);
    {
        std::vector<uint8_t> big(sizeof(OpNetDigestHeader) + (kOpNetMaxEntries + 1) * sizeof(OpNetEntry), 0);
        big[0] = static_cast<uint8_t>(PacketType::OpNetDigest);
        CHECK(CheckPacket(big.data(), big.size(), /*fromHost=*/true, true) == PacketVerdict::BadSize);
    }
    CHECK(!BuildInjectPacket("opnet map=x", s, err));
    CHECK(!BuildInjectPacket("opnet map=x ops=12:3:4", s, err));
    // v0.21.23 (automation item 1, ME3 protocol 460; the packet and its rule are shared): the state-net digest, both directions
    CHECK(BuildInjectPacket("statenet map=BioP_ProMar seq=2 start=1 vals=hench_garrus/3/100/-200/30,Barrel_1/1/1", s, err));
    CHECK(s.bytes.size() == sizeof(StateNetDigestHeader) + 2 * sizeof(StateNetEntry));
    CHECK(reinterpret_cast<const StateNetDigestHeader*>(s.bytes.data())->count == 2);
    CHECK(reinterpret_cast<const StateNetDigestHeader*>(s.bytes.data())->flags == kStateNetWorldStart);
    CHECK(reinterpret_cast<const StateNetDigestHeader*>(s.bytes.data())->mapHash == Fnv1a32("biop_promar"));
    CHECK(reinterpret_cast<const StateNetEntry*>(s.bytes.data() + sizeof(StateNetDigestHeader))[0].key == Fnv1a32("hench_garrus"));
    CHECK(reinterpret_cast<const StateNetEntry*>(s.bytes.data() + sizeof(StateNetDigestHeader))[0].v[1] == -200);
    CHECK(reinterpret_cast<const StateNetEntry*>(s.bytes.data() + sizeof(StateNetDigestHeader))[1].key == Fnv1a32("barrel_1"));
    CHECK(reinterpret_cast<const StateNetEntry*>(s.bytes.data() + sizeof(StateNetDigestHeader))[1].field == 1);
    CHECK(CheckPacket(s.bytes.data(), s.bytes.size(), /*fromHost=*/true, true) == PacketVerdict::Accept);
    CHECK(CheckPacket(s.bytes.data(), s.bytes.size(), /*fromHost=*/false, true) == PacketVerdict::Accept);
    CHECK(BuildInjectPacket("statenet map=BioP_ProMar start=1", s, err));
    CHECK(s.bytes.size() == sizeof(StateNetDigestHeader));
    {
        std::vector<uint8_t> big(sizeof(StateNetDigestHeader) + (kStateNetMaxEntries + 1) * sizeof(StateNetEntry), 0);
        big[0] = static_cast<uint8_t>(PacketType::StateDigest);
        CHECK(CheckPacket(big.data(), big.size(), /*fromHost=*/true, true) == PacketVerdict::BadSize);
    }
    CHECK(!BuildInjectPacket("statenet map=x", s, err));
    CHECK(!BuildInjectPacket("statenet map=x vals=/3/1", s, err));
    CHECK(!BuildInjectPacket("statenet map=x vals=a/0/1", s, err));
#if ME_GAME == 3
#endif
#if ME_GAME != 3
    {   // ME2 v0.19.118 (protocol 503, census N1): the ports take the host's streaming state names too
        WorldStreamStatesPacket w{};
        w.count = 1; w.enabledBits = 1u;
        CopyToField(w.names[0], "ChaseStarted");
        const uint8_t* wb = reinterpret_cast<const uint8_t*>(&w);
        CHECK(CheckPacket(wb, sizeof(w), /*fromHost=*/true, true) == PacketVerdict::Accept);
        CHECK(CheckPacket(wb, sizeof(w), /*fromHost=*/false, true) == PacketVerdict::WrongDirection);
        CHECK(CheckPacket(wb, sizeof(w) - 1, /*fromHost=*/true, true) == PacketVerdict::BadSize);
        w.count = kMaxWorldStreamStates + 1;
        CHECK(CheckPacket(wb, sizeof(w), /*fromHost=*/true, true) == PacketVerdict::BadSize);
    }
#endif
    // v0.18.6 T7.5 (protocol 437): a host enemy's damage reaction, host -> client.
    CHECK(BuildInjectPacket("enemyreact id=4000000000 action=44", s, err));
    CHECK(s.bytes.size() == sizeof(EnemyReactionPacket));
    CHECK(reinterpret_cast<const EnemyReactionPacket*>(s.bytes.data())->netID == 4000000000u);
    CHECK(reinterpret_cast<const EnemyReactionPacket*>(s.bytes.data())->action == 44);
    CHECK(CheckPacket(s.bytes.data(), s.bytes.size(), /*fromHost=*/true, true) == PacketVerdict::Accept);
    CHECK(CheckPacket(s.bytes.data(), s.bytes.size(), /*fromHost=*/false, true) == PacketVerdict::WrongDirection);
    CHECK(!BuildInjectPacket("enemyreact id=0 action=3", s, err));
    // v0.8.0 item 23: interrupt choices host -> client.
    CHECK(BuildInjectPacket("choice conv=1234 paragon=0", s, err));
    CHECK(s.bytes.size() == sizeof(DialogueChoicePacket));
    CHECK(reinterpret_cast<const DialogueChoicePacket*>(s.bytes.data())->kind == 1);
    CHECK(reinterpret_cast<const DialogueChoicePacket*>(s.bytes.data())->reply == 0);
    CHECK(reinterpret_cast<const DialogueChoicePacket*>(s.bytes.data())->conversationResRef == 1234);
    CHECK(CheckPacket(s.bytes.data(), s.bytes.size(), /*fromHost=*/true, true) == PacketVerdict::Accept);
    CHECK(CheckPacket(s.bytes.data(), s.bytes.size(), /*fromHost=*/false, true) == PacketVerdict::WrongDirection);
    CHECK(!BuildInjectPacket("choice kind=5", s, err));
    {   // protocol 419: the ragdoll flag sits next to Dead/Hidden
        EnemySnapshotEntry e{};
        e.flags = EnemyFlags::Dead | EnemyFlags::Ragdoll;
        CHECK((e.flags & EnemyFlags::Hidden) == 0 && (e.flags & EnemyFlags::Ragdoll) != 0);
        // ME1 527: every flag its own bit
        CHECK((EnemyFlags::Dead ^ EnemyFlags::Hidden ^ EnemyFlags::Ragdoll ^ EnemyFlags::Min1Health ^ EnemyFlags::Hostile ^ EnemyFlags::PlotProtected) == 0x3F);
    }
    // Protocol 416: log request client -> host; the response is header + exactly totalSizeBytes.
    CHECK(BuildInjectPacket("logreq", s, err));
    CHECK(CheckPacket(s.bytes.data(), s.bytes.size(), false, true) == PacketVerdict::Accept);
    CHECK(CheckPacket(s.bytes.data(), s.bytes.size(), true, true) == PacketVerdict::WrongDirection);
    {
        std::vector<uint8_t> resp(sizeof(LogResponseHeader) + 10, 'L');
        LogResponseHeader lh{};
        lh.totalSizeBytes = 10;
        memcpy(resp.data(), &lh, sizeof(lh));
        CHECK(CheckPacket(resp.data(), resp.size(), true, true) == PacketVerdict::Accept);
        CHECK(CheckPacket(resp.data(), resp.size(), false, true) == PacketVerdict::WrongDirection);
        CHECK(CheckPacket(resp.data(), resp.size() - 1, true, true) == PacketVerdict::BadSize);
        lh.totalSizeBytes = 0; lh.refused = 1;
        memcpy(resp.data(), &lh, sizeof(lh));
        CHECK(CheckPacket(resp.data(), sizeof(LogResponseHeader), true, true) == PacketVerdict::Accept);
    }
    // Protocol 415: stats only come from the host.
    CHECK(BuildInjectPacket("stats rtt=120 loss=2.5", s, err));
    CHECK(reinterpret_cast<const ConnectionStatsPacket*>(s.bytes.data())->entries[1].lossPermille == 25);
    CHECK(CheckPacket(s.bytes.data(), s.bytes.size(), true, true) == PacketVerdict::Accept);
    CHECK(CheckPacket(s.bytes.data(), s.bytes.size(), false, true) == PacketVerdict::WrongDirection);
    CHECK(BuildInjectPacket("ping kind=1 x=100 y=-50 z=20", s, err));
    CHECK(reinterpret_cast<const PingMarkerPacket*>(s.bytes.data())->kind == PingKind::Enemy);
    CHECK(CheckPacket(s.bytes.data(), s.bytes.size(), true, true) == PacketVerdict::Accept);
    CHECK(BuildInjectPacket("savereq", s, err));
    CHECK(BuildInjectPacket("hex data=0011223344", s, err) && s.bytes.size() == 5);
    // Bad input is refused with a reason.
    CHECK(!BuildInjectPacket("claim squad=shepard", s, err) && !err.empty());
    CHECK(!BuildInjectPacket("hex data=abc", s, err));
    CHECK(!BuildInjectPacket("nosuchpacket", s, err));
    CHECK(!BuildInjectPacket("vitals slot=9", s, err));
    CHECK(!BuildInjectPacket("revive from 2", s, err));

    // Protocol 411 handshake: dlc=self expands the caller's list; -/+ edit it.
    s.selfDlc = { { "DLC_EXP_Pack001", 0 }, { "DLC_HEN_PR", 0 } };
    CHECK(BuildInjectPacket("handshake dlc=self,-DLC_HEN_PR,+DLC_MOD_Test:abcd", s, err));
    const auto* hs = reinterpret_cast<const HandshakeRequestPacket*>(s.bytes.data());
    CHECK(hs->dlcCount == 2);
    CHECK(std::string(hs->dlc[0].name) == "DLC_EXP_Pack001");
    CHECK(std::string(hs->dlc[1].name) == "DLC_MOD_Test" && hs->dlc[1].tocCrc == 0xABCD);
    CHECK(BuildInjectPacket("handshake dlc=none", s, err));
    CHECK(reinterpret_cast<const HandshakeRequestPacket*>(s.bytes.data())->dlcCount == 0);
    // v0.16.0 (protocol 429): the game id defaults to this build's; game=N fakes another game.
    CHECK(reinterpret_cast<const HandshakeRequestPacket*>(s.bytes.data())->gameId == GameInfo::kGameId);
    CHECK(BuildInjectPacket("handshake game=2 dlc=none", s, err));
    CHECK(reinterpret_cast<const HandshakeRequestPacket*>(s.bytes.data())->gameId == 2);
    CHECK(HandshakeGameMatches(HandshakeRequestPacket{}));
    HandshakeRequestPacket other{};
    other.gameId = GameInfo::kGameId == 2 ? 3 : 2;
    CHECK(!HandshakeGameMatches(other));
    // v0.17.0: the exact version string must match too.
    CHECK(VersionMatches(HandshakeRequestPacket{}.versionString));
    CHECK(BuildInjectPacket("handshake version=0.16.8 dlc=none", s, err));
    CHECK(!VersionMatches(reinterpret_cast<const HandshakeRequestPacket*>(s.bytes.data())->versionString));
    char shorter[16] = "0.17";
    CHECK(!VersionMatches(shorter));
    // 0.21.0 (13 Nov 2026): the shared version line
    CHECK(CoopVersionOnLine("0.21.4", "0.21"));
    CHECK(CoopVersionOnLine("0.21.0", "0.21"));
    CHECK(!CoopVersionOnLine("0.210.1", "0.21"));
    CHECK(!CoopVersionOnLine("0.21", "0.21"));
    CHECK(!CoopVersionOnLine("0.21.", "0.21"));
    CHECK(!CoopVersionOnLine("0.21.x", "0.21"));
    CHECK(!CoopVersionOnLine("0.21.4a", "0.21"));
    CHECK(!CoopVersionOnLine("0.2.1", "0.21"));
    s.selfDlc.clear();
}

static uint32_t Rd32(const std::vector<uint8_t>& v, size_t at) {
    return v[at] | (v[at + 1] << 8) | (v[at + 2] << 16) | (static_cast<uint32_t>(v[at + 3]) << 24);
}

static void TestZip() {
    std::printf("[zip]\n");
    std::vector<ZipEntry> files = { { "a.txt", { 'h', 'i' } }, { "dir/b.log", std::vector<uint8_t>(1000, 'x') }, { "empty.txt", {} } };
    const std::vector<uint8_t> z = BuildStoredZip(files);
    CHECK(Rd32(z, 0) == 0x04034b50);                               // first local header
    const size_t eocd = z.size() - 22;
    CHECK(Rd32(z, eocd) == 0x06054b50);                            // end of central directory
    CHECK((z[eocd + 10] | (z[eocd + 11] << 8)) == 3);              // entries
    const uint32_t cdOffset = Rd32(z, eocd + 16);
    CHECK(Rd32(z, cdOffset) == 0x02014b50);
    CHECK(Rd32(z, 14) == Crc32(files[0].data.data(), 2));          // CRC of a.txt in its local header
    CHECK(Rd32(z, 18) == 2 && Rd32(z, 22) == 2);                   // stored: sizes equal
    CHECK(std::memcmp(z.data() + 30, "a.txt", 5) == 0 && z[35] == 'h');
    // total = 3 local headers (30 + name + data) + 3 central (46 + name) + 22
    const size_t expect = (30 + 5 + 2) + (30 + 9 + 1000) + (30 + 9) + (46 + 5) + (46 + 9) + (46 + 9) + 22;
    CHECK(z.size() == expect);
}

static void TestKeyNames() {
    std::printf("[keys]\n");
    uint32_t k = 0;
    CHECK(ParseKey("F11", k) && k == 0x7A && KeyName(k) == "F11");
    CHECK(ParseKey("alt+1", k) && k == ('1' | kKeyAlt) && KeyName(k) == "Alt+1");
    CHECK(ParseKey("Ctrl + Shift + g", k) && k == ('G' | kKeyCtrl | kKeyShift) && KeyName(k) == "Ctrl+Shift+G");
    CHECK(ParseKey("Enter", k) && k == 0x0D);
    CHECK(ParseKey("MouseMiddle", k) && k == 0x04);
    CHECK(ParseKey("None", k) && k == 0);
    CHECK(!ParseKey("Hyper+1", k));
    CHECK(!ParseKey("NotAKey", k));
    CHECK(!ParseKey("", k));
    CHECK(KeyName(0x5B) == "VK5B");                                  // unnamed key round-trips as hex
    // v0.11.1: "Game" = follow the game's action binding; Unreal key names from the game's bindings.
    CHECK(ParseKey("game", k) && k == kKeyFollowGame && KeyName(k) == "Game" && KeyVk(k) == 0);
    CHECK(!ParseKey("Alt+Game", k));
    CHECK(ParseKey("LeftShift", k) && k == 0xA0 && KeyName(k) == "LeftShift");
    uint8_t vk = 0;
    CHECK(Ue3KeyToVk("SpaceBar", vk) && vk == 0x20);
    CHECK(Ue3KeyToVk("LeftShift", vk) && vk == 0xA0);
    CHECK(Ue3KeyToVk("e", vk) && vk == 'E');
    CHECK(Ue3KeyToVk("Five", vk) && vk == '5');
    CHECK(Ue3KeyToVk("NumPadOne", vk) && vk == 0x61);
    CHECK(Ue3KeyToVk("F11", vk) && vk == 0x7A);
    CHECK(Ue3KeyToVk("ThumbMouseButton", vk) && vk == 0x05);
    CHECK(!Ue3KeyToVk("XboxTypeS_A", vk));
    CHECK(!Ue3KeyToVk("F13", vk));
    uint16_t pad = 0;
    CHECK(ParsePadButton("dpadup", pad) && pad == 0x0001 && PadButtonName(pad) == "DPadUp");
    CHECK(ParsePadButton("A", pad) && pad == 0x1000);
    CHECK(!ParsePadButton("Z", pad));
}

// v0.16.0: official folder names of the game this test is built for (ME_GAME; InstallInfo.hpp). LE1 has none.
#if ME_GAME == 3
static const char* const kOffA = "DLC_EXP_Pack001";
static const char* const kOffB = "DLC_HEN_PR";
static const char* const kOffC = "DLC_UPD_Patch02";
static const char* const kOffLong = "DLC_EXP_Pack003_Base";
#elif ME_GAME == 2
static const char* const kOffA = "DLC_EXP_Part01";
static const char* const kOffB = "DLC_HEN_VT";
static const char* const kOffC = "DLC_UPD_Patch03";
static const char* const kOffLong = "DLC_UNC_Moment01";
#endif

[[maybe_unused]] static std::string LowerCopy(std::string t) { for (char& c : t) c = static_cast<char>(std::tolower(static_cast<unsigned char>(c))); return t; }

static void TestDlc() {
    std::printf("[dlc]\n");
    CHECK(!IsOfficialDlc("DLC_MOD_EGM"));
#if ME_GAME == 1
    // LE1: no official DLC folders (both DLCs are in the base game): every folder is a mod.
    CHECK(!IsOfficialDlc("DLC_UNC") && !IsOfficialDlc("DLC_Vegas") && !IsOfficialDlc(""));
    DlcDiff d = CompareDlc({ { "DLC_MOD_A", 1 } }, { { "DLC_MOD_A", 2 } });
    CHECK(!d.OfficialMismatch() && d.ModMismatch());
#else
    CHECK(IsOfficialDlc(kOffLong));
    CHECK(IsOfficialDlc(LowerCopy(kOffB)));
    CHECK(!IsOfficialDlc(std::string(kOffLong).substr(0, std::strlen(kOffLong) - 1)));
    const std::vector<DlcInfo> host = { { kOffA, 0 }, { kOffB, 0 }, { "DLC_MOD_A", 1 }, { "DLC_MOD_B", 2 } };
    // Identical lists (case-insensitive) match.
    std::vector<DlcInfo> same = { { LowerCopy(kOffA), 0 }, { kOffB, 0 }, { "DLC_MOD_A", 1 }, { "DLC_MOD_B", 2 } };
    DlcDiff d = CompareDlc(host, same);
    CHECK(!d.OfficialMismatch() && !d.ModMismatch());
    // A missing official folder is an install mismatch, named in the description.
    d = CompareDlc(host, { { kOffA, 0 }, { "DLC_MOD_A", 1 }, { "DLC_MOD_B", 2 } });
    CHECK(d.OfficialMismatch() && d.officialMissing.size() == 1 && d.Describe().find(kOffB) != std::string::npos);
    // Mods: missing, extra and a different version are mod mismatches only.
    d = CompareDlc(host, { { kOffA, 0 }, { kOffB, 0 }, { "DLC_MOD_A", 9 }, { "DLC_MOD_C", 3 } });
    CHECK(!d.OfficialMismatch() && d.ModMismatch());
    CHECK(d.modsDifferent.size() == 1 && d.modsMissing.size() == 1 && d.modsExtra.size() == 1);
    // An extra official folder on the client is an install mismatch too.
    std::vector<DlcInfo> extra = same;
    extra.push_back({ kOffC, 0 });
    CHECK(CompareDlc(host, extra).OfficialMismatch());
#endif
    // Descriptions are cut to fit the 160-byte wire field.
    DlcDiff big;
    for (int i = 0; i < 40; ++i) big.modsExtra.push_back("DLC_MOD_SomeLongModName" + std::to_string(i));
    CHECK(big.Describe().size() <= 159);
    // Both handshake sizes pass the rules (an old client gets a version-mismatch reply).
    HandshakeRequestPacket hr{};
    CHECK(CheckPacket(reinterpret_cast<uint8_t*>(&hr), kHandshakeRequestV1Size, false, false) == PacketVerdict::Accept);
    CHECK(CheckPacket(reinterpret_cast<uint8_t*>(&hr), sizeof(hr), false, false) == PacketVerdict::Accept);
    CHECK(CheckPacket(reinterpret_cast<uint8_t*>(&hr), kHandshakeRequestV2Size, false, false) == PacketVerdict::Accept);   // 411-428
    CHECK(CheckPacket(reinterpret_cast<uint8_t*>(&hr), kHandshakeRequestV2Size - 1, false, false) == PacketVerdict::BadSize);
    CHECK(CheckPacket(reinterpret_cast<uint8_t*>(&hr), kHandshakeRequestV1Size - 1, false, false) == PacketVerdict::BadSize);
}

static void TestInterpolation() {
    std::printf("[interpolation]\n");
    InterpolationBuffer buf;
    TransformSample a{}; a.sequence = 1; a.senderTimeMs = 1000; a.pos[0] = 0;
    TransformSample b{}; b.sequence = 2; b.senderTimeMs = 1100; b.pos[0] = 100; b.yaw = 16384;
    TransformSample old{}; old.sequence = 1; old.senderTimeMs = 900; old.pos[0] = -999;
    CHECK(buf.Push(a, 5000.0));
    CHECK(buf.Push(b, 5100.0));
    CHECK(!buf.Push(old, 5150.0));                 // stale sequence rejected
    TransformSample out{};
    {   // ME1 v0.21.353: a teleport isn't blended when asked, a normal step still is
        InterpolationBuffer j;
        TransformSample p, q, r;
        p.sequence = 1; p.senderTimeMs = 0;
        q.sequence = 2; q.senderTimeMs = 100; q.pos[0] = 94000.0f;
        CHECK(j.Push(p, 0.0)); CHECK(j.Push(q, 100.0));
        CHECK(j.Sample(50.0 + kInterpDelayMs, r, 3000.0f) && r.pos[0] == 0.0f);
        CHECK(j.Sample(100.0 + kInterpDelayMs, r, 3000.0f) && r.pos[0] == 94000.0f);
        CHECK(j.Sample(50.0 + kInterpDelayMs, r) && r.pos[0] > 46000.0f && r.pos[0] < 48000.0f);
        CHECK(j.Sample(50.0 + kInterpDelayMs, r, 100000.0f) && r.pos[0] > 46000.0f && r.pos[0] < 48000.0f);
    }
    CHECK(buf.Sample(5100.0 + kInterpDelayMs - 50.0, out));   // halfway between a and b
    CHECK(out.pos[0] > 40.0f && out.pos[0] < 60.0f);
    CHECK(out.yaw > 7000 && out.yaw < 9500);
    // Yaw wrap-around takes the short path (65000 -> 500 passes through 0, not 32768).
    InterpolationBuffer w;
    TransformSample y1{}; y1.sequence = 1; y1.senderTimeMs = 0; y1.yaw = 65000;
    TransformSample y2{}; y2.sequence = 2; y2.senderTimeMs = 100; y2.yaw = 65536 + 500;
    w.Push(y1, 0.0); w.Push(y2, 100.0);
    w.Sample(50.0 + kInterpDelayMs, out);
    int32_t yawNorm = out.yaw & 0xFFFF;
    CHECK(yawNorm > 64000 || yawNorm < 1000);
}

static void TestInterpMeter() {
    std::printf("[interpolation meter]\n");
    // A pawn runs in a circle; messages every `gapMs`, each up to `jitterMs` late (never out of order); shown at 60 fps.
    const auto run = [](double gapMs, double jitterMs, InterpMeter& m, bool follow = false) {
        InterpolationBuffer b;
        b.FollowConnection(follow);
        uint32_t seed = 12345, seq = 0;
        double nextSend = 0, lastArrive = 0;
        std::vector<std::pair<double, TransformSample>> wire;
        for (double t = 0; t < 20000.0; t += 1000.0 / 60.0) {
            while (nextSend <= t) {
                TransformSample s{};
                const double a = nextSend / 1000.0 * 2.0;   // 300 units round, 600 units a second
                s.sequence = ++seq; s.senderTimeMs = static_cast<uint32_t>(nextSend);
                s.pos[0] = static_cast<float>(300.0 * std::cos(a)); s.pos[1] = static_cast<float>(300.0 * std::sin(a));
                s.vel[0] = static_cast<float>(-600.0 * std::sin(a)); s.vel[1] = static_cast<float>(600.0 * std::cos(a));
                seed = seed * 1103515245u + 12345u;
                lastArrive = std::max(lastArrive, nextSend + 30.0 + jitterMs * ((seed >> 16) & 0x7FFF) / 32767.0);
                wire.push_back({ lastArrive, s });
                nextSend += gapMs;
            }
            while (!wire.empty() && wire.front().first <= t) { b.PushMeasured(wire.front().second, t, m); wire.erase(wire.begin()); }
            b.NoteShown(t, m);
        }
        return b.DelayMs(20000.0);
    };
    InterpMeter good, longGap, jitter;
    run(50.0, 0.0, good); run(117.0, 0.0, longGap); run(100.0, 80.0, jitter);
    std::printf("  50 ms apart: %s\n  117 ms apart: %s\n  100 ms apart, up to 80 late: %s\n", good.Line().c_str(), longGap.Line().c_str(), jitter.Line().c_str());
    CHECK(good.shown > 1000 && good.past == 0 && good.fixes == 0);
    CHECK(longGap.past > 0 && longGap.held == 0);
    CHECK(jitter.past > longGap.past && jitter.fixMax > longGap.fixMax && jitter.late > 0);
    CHECK(jitter.Fix95() > 1.0 && jitter.Fix95() <= jitter.fixMax && jitter.teleports == 0);
    // C1 step 2: a buffer that follows the connection waits longer on an uneven one, and stays at 100 ms on a good one
    InterpMeter good2, jitter2;
    const double d1 = run(50.0, 0.0, good2, true), d2 = run(100.0, 80.0, jitter2, true);
    std::printf("  following: 50 ms apart, delay %.0f: %s\n  100 ms apart, up to 80 late, delay %.0f: %s\n", d1, good2.Line().c_str(), d2, jitter2.Line().c_str());
    CHECK(std::fabs(d1 - kInterpDelayMs) < 10.0 && good2.past == 0 && good2.fixes == 0);
    CHECK(d2 > 120.0 && d2 <= kMaxFollowDelayMs && jitter2.past * 4 < jitter.past && jitter2.fixes < jitter.fixes);
    {   // the shown time never runs backwards or jumps while the delay changes, and a hold-up doesn't stretch it
        InterpolationBuffer f; f.FollowConnection(true);
        TransformSample p{}, o; double at = 0, last = -1, lastT = 0; uint32_t q = 0;
        for (double t = 0; t < 30000.0; t += 10.0) {
            if (t >= at) { p.sequence = ++q; p.senderTimeMs = static_cast<uint32_t>(at); f.Push(p, t); at += 100.0; }
            const double shown = t - f.DelayMs(t);
            if (last >= 0) CHECK(shown > lastT && shown - lastT < 10.0 * 1.06);
            last = 0; lastT = shown;
        }
        CHECK(f.Sample(30000.0, o));
        p.sequence = ++q; p.senderTimeMs = 30000; f.Push(p, 31200.0);   // 1.2 s late
        CHECK(f.DelayMs(40000.0) < 120.0);
        f.Reset(); CHECK(f.DelayMs(0.0) == kInterpDelayMs);
    }
    {   // C1 step 3: a message earlier than all before moves the clock by the slew, not in one step
        InterpolationBuffer f, plain; f.FollowConnection(true);
        TransformSample p{}, a, b; p.vel[0] = 1000.0f; uint32_t q = 0; double worst = 0, worstPlain = 0;
        for (int i = 0; i < 60; ++i) {
            const double sent = i * 50.0, at = sent + (i == 40 ? 10.0 : 60.0);   // the 41st is 50 ms early
            p.sequence = ++q; p.senderTimeMs = static_cast<uint32_t>(sent); p.pos[0] = static_cast<float>(sent);   // 1 unit a millisecond
            const bool had = f.Sample(at, a) && plain.Sample(at, b);
            const float wasF = a.pos[0], wasP = b.pos[0];
            f.Push(p, at); plain.Push(p, at);
            if (!had || !f.Sample(at, a) || !plain.Sample(at, b)) continue;
            if (i > 5) { worst = std::max(worst, std::fabs(static_cast<double>(a.pos[0]) - wasF)); worstPlain = std::max(worstPlain, std::fabs(static_cast<double>(b.pos[0]) - wasP)); }
        }
        std::printf("  a message 50 ms early: the shown place jumps %.1f units, without following %.1f\n", worst, worstPlain);
        CHECK(worst < 1.0 && worstPlain > 40.0);
    }
    {   // a pawn whose messages stopped is counted apart
        InterpolationBuffer f; InterpMeter q2; TransformSample p{}; p.sequence = 1; p.vel[0] = 300.0f; f.Push(p, 0.0);
        for (double t = 0; t < 2000.0; t += 10.0) f.NoteShown(t, q2);
        CHECK(q2.silent > 130 && q2.shown > 50 && q2.shown + q2.silent == 200 && q2.pastMaxMs <= InterpMeter::kSilentMs);
    }
    // Measuring changes nothing that is shown
    InterpolationBuffer x, y; InterpMeter m; TransformSample s{}, a, b;
    for (uint32_t i = 1; i <= 40; ++i) {
        s.sequence = i; s.senderTimeMs = i * 100; s.pos[0] = static_cast<float>(i * i); s.vel[0] = 50.0f;
        const double at = i * 100.0 + (i % 3) * 25.0;
        CHECK(x.Push(s, at) == y.PushMeasured(s, at, m));
        CHECK(x.Sample(at + 40.0, a) && y.Sample(at + 40.0, b) && a.pos[0] == b.pos[0]);
    }
}

static void Pump(std::vector<NetTransport*> ts, std::vector<std::vector<NetEvent>>& sinks, int ms) {
    auto end = std::chrono::steady_clock::now() + std::chrono::milliseconds(ms);
    while (std::chrono::steady_clock::now() < end) {
        for (size_t i = 0; i < ts.size(); ++i) {
            auto evs = ts[i]->PollEvents();
            for (auto& e : evs) sinks[i].push_back(std::move(e));
        }
        std::this_thread::sleep_for(std::chrono::milliseconds(5));
    }
}

static int CountPackets(const std::vector<NetEvent>& evs, PacketType t) {
    int n = 0;
    for (auto& e : evs) if (e.kind == NetEvent::Kind::Packet && !e.data.empty() && e.data[0] == (uint8_t)t) ++n;
    return n;
}

static void TestLoopback() {
    std::printf("[loopback]\n");
    const uint16_t port = 47777;
    NetTransport host, c1, c2, c3;
    auto logger = [](const std::string& s) { std::printf("    %s\n", s.c_str()); };
    host.SetLogger(logger);
    CHECK(host.StartHost(port, nullptr, true, "127.0.0.1"));   // loopback only: no Windows Firewall prompt (user, 1 Nov)
    CHECK(c1.Connect("127.0.0.1", port));
    CHECK(c2.Connect("127.0.0.1", port));
    std::vector<std::vector<NetEvent>> ev(4);
    Pump({ &host, &c1, &c2 }, ev, 600);
    CHECK(c1.IsConnectedToHost());
    CHECK(c2.IsConnectedToHost());
    CHECK(host.ConnectedClientCount() == 2);

    // Before the handshake, the host must drop gameplay packets from clients.
    SelectSquadmateRequestPacket sel{};
    sel.requestedSquadmate = SquadmateID::Garrus;
    c1.SendTo(0, CH_LOBBY, sel, true);
    Pump({ &host, &c1, &c2 }, ev, 200);
    CHECK(CountPackets(ev[0], PacketType::SelectSquadmateRequest) == 0);
    CHECK(host.RejectedPackets() >= 1);

    // Handshake is allowed pre-auth; after the host authenticates the slot, gameplay flows.
    HandshakeRequestPacket hs{};
    c1.SendTo(0, CH_LOBBY, hs, true);
    Pump({ &host, &c1, &c2 }, ev, 200);
    CHECK(CountPackets(ev[0], PacketType::HandshakeRequest) == 1);
    uint8_t c1Slot = kSlotNone;
    for (auto& e : ev[0]) if (e.kind == NetEvent::Kind::Packet && e.data[0] == (uint8_t)PacketType::HandshakeRequest) c1Slot = e.slot;
    CHECK(c1Slot == 1 || c1Slot == 2);
    const uint8_t c2Slot = c1Slot == 1 ? 2 : 1;
    host.SetAuthenticated(c1Slot, true);

    // Clients don't deliver host-only packets until an accepting HandshakeResponse arrives; v0.18.8 (H2.2: ENet
    // channels aren't ordered against each other, so a host broadcast could beat the response) they hold them...
    LevelTransitionPacket lt{};
    host.SendTo(c1Slot, CH_WORLD, lt, true);
    Pump({ &host, &c1, &c2 }, ev, 150);
    CHECK(CountPackets(ev[1], PacketType::LevelStreamRequest) == 0);
    CHECK(!c1.IsAuthenticated(kSlotHost));
    // (c2 gets one too, held until its refusal below drops it)
    host.SendTo(c2Slot, CH_WORLD, lt, true);
    Pump({ &host, &c1, &c2 }, ev, 150);
    CHECK(CountPackets(ev[2], PacketType::LevelStreamRequest) == 0);

    // ...the response authenticates the host on the network thread, so packets sent right behind it (same batch)
    // are not lost, and the held one is replayed after it: two LevelTransitions.
    HandshakeResponsePacket resp{};
    resp.accepted = 1;
    resp.assignedPlayerIndex = c1Slot;
    host.SendTo(c1Slot, CH_LOBBY, resp, true);
    host.SendTo(c1Slot, CH_WORLD, lt, true);
    c1.SendTo(0, CH_LOBBY, sel, true);
    Pump({ &host, &c1, &c2 }, ev, 200);
    CHECK(c1.IsAuthenticated(kSlotHost));
    CHECK(CountPackets(ev[1], PacketType::HandshakeResponse) == 1);
    CHECK(CountPackets(ev[1], PacketType::LevelStreamRequest) == 2);
    CHECK(CountPackets(ev[0], PacketType::SelectSquadmateRequest) == 1);

    // A rejecting response must not authenticate anything.
    HandshakeResponsePacket no{};
    no.accepted = 0;
    host.SendTo(c2Slot, CH_LOBBY, no, true);
    Pump({ &host, &c1, &c2 }, ev, 150);
    CHECK(!c2.IsAuthenticated(kSlotHost));
    CHECK(CountPackets(ev[2], PacketType::LevelStreamRequest) == 0);   // the held packet went with the refusal

    // ...and broadcasts never reach unauthenticated peers.
    PingPacket ping{};
    host.Broadcast(CH_LOBBY, ping, true);
    Pump({ &host, &c1, &c2 }, ev, 150);
    CHECK(CountPackets(ev[1], PacketType::Ping) == 1);
    CHECK(CountPackets(ev[2], PacketType::Ping) == 0);

    // A client cannot push a save file to the host even after authenticating.
    std::vector<uint8_t> save(sizeof(SaveStateHeaderPacket) + 8, 0);
    auto* sh = reinterpret_cast<SaveStateHeaderPacket*>(save.data());
    *sh = SaveStateHeaderPacket{};
    sh->totalSizeBytes = 8;
    c1.SendTo(0, CH_LOBBY, save.data(), save.size(), true);
    Pump({ &host, &c1, &c2 }, ev, 150);
    CHECK(CountPackets(ev[0], PacketType::SaveStateResponse) == 0);

    // Session full: a third client is refused.
    CHECK(c3.Connect("127.0.0.1", port));
    std::vector<std::vector<NetEvent>> ev3(1);
    Pump({ &c3 }, ev3, 800);
    CHECK(!c3.IsConnectedToHost() || host.ConnectedClientCount() == 2);
    c3.Stop();

    // Fixed slots: kicking slot 1 leaves the other player's slot unchanged, and a
    // reconnecting client takes the freed slot.
    host.Kick(c1Slot);
    Pump({ &host, &c1, &c2 }, ev, 500);
    CHECK(!host.IsSlotConnected(c1Slot));
    CHECK(host.IsSlotConnected(c2Slot));
    NetTransport c4;
    CHECK(c4.Connect("127.0.0.1", port));
    std::vector<std::vector<NetEvent>> ev4(2);
    Pump({ &host, &c4 }, ev4, 600);
    CHECK(host.IsSlotConnected(c1Slot));
    CHECK(host.IsSlotConnected(c2Slot));
    CHECK(!host.IsAuthenticated(c1Slot));     // a new peer in an old slot starts unauthenticated

    // v0.11.0: a hard kick (a crashed client rejoining) frees the slot at once, reports it as a
    // disconnect, and the slot's IP is known for the same-player check.
    CHECK(host.SlotIp(c1Slot) == "127.0.0.1");
    host.HardKick(c1Slot);
    std::vector<std::vector<NetEvent>> ev5(2);
    Pump({ &host, &c4 }, ev5, 200);
    CHECK(!host.IsSlotConnected(c1Slot));
    bool sawDrop = false;
    for (auto& e : ev5[0]) if (e.kind == NetEvent::Kind::Disconnected && e.slot == c1Slot) sawDrop = true;
    CHECK(sawDrop);
    CHECK(host.IsSlotConnected(c2Slot));

    c4.Stop(); c2.Stop(); c1.Stop(); host.Stop();
    CHECK(host.GetRole() == NetRole::None);
}


// ME1 v0.20.56 (the 5 Nov ME1 session): a crashed player's rejoin first meets its own old slot, which the host drops
// while turning the new connection away; the connection it turned away leaves later. The next try from that address
// must get the player's old slot, not the turned-away one's.
static uint8_t HandshakeSlot(NetTransport& host, NetTransport& c, std::vector<std::vector<NetEvent>>& ev) {
    HandshakeRequestPacket hs{};
    c.SendTo(0, CH_LOBBY, hs, true);
    Pump({ &host, &c }, ev, 200);
    uint8_t slot = kSlotNone;
    for (auto& e : ev[0]) if (e.kind == NetEvent::Kind::Packet && e.data[0] == (uint8_t)PacketType::HandshakeRequest) slot = e.slot;
    ev[0].clear();
    return slot;
}

static void TestRejoinSlot() {
    std::printf("[rejoin slot]\n");
    const uint16_t port = 47779;
    NetTransport host, a, b, c;
    CHECK(host.StartHost(port, nullptr, true, "127.0.0.1"));
    std::vector<std::vector<NetEvent>> ev(3);
    CHECK(a.Connect("127.0.0.1", port));
    Pump({ &host, &a }, ev, 400);
    const uint8_t sa = HandshakeSlot(host, a, ev);
    CHECK(sa == 1 || sa == 2 || sa == 3);
    host.SetAuthenticated(sa, true);            // the player
    CHECK(b.Connect("127.0.0.1", port));
    Pump({ &host, &a, &b }, ev, 400);
    const uint8_t sb = HandshakeSlot(host, b, ev);
    CHECK(sb != kSlotNone && sb != sa);         // its rejoin, never authenticated
    host.HardKick(sa);
    host.Kick(sb);
    Pump({ &host, &a, &b }, ev, 600);
    CHECK(!host.IsSlotConnected(sa));
    CHECK(!host.IsSlotConnected(sb));
    CHECK(c.Connect("127.0.0.1", port));
    Pump({ &host, &c }, ev, 400);
    CHECK(HandshakeSlot(host, c, ev) == sa);    // the player's own slot again
    c.Stop(); b.Stop(); a.Stop(); host.Stop();
}

// ---------------------------------------------------------------------------
// v0.12.0 (stage 8, row S4): an in-memory P2P backend, so the shared ENet + P2P slot table in
// NetTransport is tested without Steam. FakeWire links endpoints by ID; each endpoint has its own
// event queue. Handles are per endpoint, like Steam's.
// ---------------------------------------------------------------------------
class FakeP2P;
struct FakeWire {
    std::mutex mu;
    uint32_t next = 1;
    struct End { FakeP2P* ep; uint32_t handle; };
    std::vector<std::pair<End, End>> links;      // (initiator, listener)
    std::vector<FakeP2P*> endpoints;
};

class FakeP2P : public IP2PBackend {
public:
    FakeP2P(FakeWire& w, uint64_t id) : m_wire(w), m_id(id) { std::lock_guard<std::mutex> lk(w.mu); w.endpoints.push_back(this); }
    const char* Name() const override { return "Fake"; }
    bool Listen() override { m_listening = true; return true; }
    uint32_t Connect(uint64_t peer) override {
        std::lock_guard<std::mutex> lk(m_wire.mu);
        FakeP2P* host = nullptr;
        for (FakeP2P* e : m_wire.endpoints) if (e->m_id == peer && e->m_listening) host = e;
        if (!host) return 0;
        const uint32_t mine = m_wire.next++, theirs = m_wire.next++;
        m_wire.links.push_back({ { this, mine }, { host, theirs } });
        P2PEvent in; in.kind = P2PEvent::Kind::Incoming; in.conn = theirs; in.peer = m_id;
        host->Push(std::move(in));
        return mine;
    }
    void Accept(uint32_t conn) override {
        std::lock_guard<std::mutex> lk(m_wire.mu);
        for (auto& l : m_wire.links) {
            if (l.second.ep != this || l.second.handle != conn) continue;
            P2PEvent a; a.kind = P2PEvent::Kind::Connected; a.conn = l.first.handle; a.peer = m_id; l.first.ep->Push(std::move(a));
            P2PEvent b; b.kind = P2PEvent::Kind::Connected; b.conn = conn; b.peer = l.first.ep->m_id; Push(std::move(b));
        }
    }
    void Close(uint32_t conn, bool, const char* why) override {
        std::lock_guard<std::mutex> lk(m_wire.mu);
        for (size_t i = 0; i < m_wire.links.size(); ++i) {
            auto& l = m_wire.links[i];
            FakeWire::End* other = (l.first.ep == this && l.first.handle == conn) ? &l.second
                                 : (l.second.ep == this && l.second.handle == conn) ? &l.first : nullptr;
            if (!other) continue;
            P2PEvent c; c.kind = P2PEvent::Kind::Closed; c.conn = other->handle; c.peer = m_id; c.why = why ? why : "";
            other->ep->Push(std::move(c));
            m_wire.links.erase(m_wire.links.begin() + static_cast<long>(i));
            return;
        }
    }
    bool Send(uint32_t conn, uint8_t channel, const uint8_t* data, size_t size, bool) override {
        std::lock_guard<std::mutex> lk(m_wire.mu);
        for (auto& l : m_wire.links) {
            FakeWire::End* other = (l.first.ep == this && l.first.handle == conn) ? &l.second
                                 : (l.second.ep == this && l.second.handle == conn) ? &l.first : nullptr;
            if (!other) continue;
            P2PEvent m; m.kind = P2PEvent::Kind::Message; m.conn = other->handle; m.peer = m_id; m.channel = channel;
            m.data.assign(data, data + size);
            other->ep->Push(std::move(m));
            return true;
        }
        return false;
    }
    void Poll(std::vector<P2PEvent>& out) override {
        std::lock_guard<std::mutex> lk(m_qmu);
        for (auto& e : m_queue) out.push_back(std::move(e));
        m_queue.clear();
    }
    bool Stats(uint32_t, uint32_t& rtt, float& loss) override { rtt = 7; loss = 0; return true; }
    std::string Describe(uint32_t) override { return "direct"; }
    void Shutdown() override { m_listening = false; }
    void Push(P2PEvent&& e) { std::lock_guard<std::mutex> lk(m_qmu); m_queue.push_back(std::move(e)); }
private:
    FakeWire& m_wire;
    uint64_t m_id;
    bool m_listening = false;
    std::mutex m_qmu;
    std::vector<P2PEvent> m_queue;
};

static void TestCompositeP2P() {
    std::printf("[p2p]\n");
    const uint16_t port = 47778;
    FakeWire wire;
    FakeP2P hostP2P(wire, 1000), cP2P(wire, 2000), dP2P(wire, 3000);
    NetTransport host, enetC, p2pC, p2pD;
    auto logger = [](const std::string& s) { std::printf("    %s\n", s.c_str()); };
    host.SetLogger(logger);
    CHECK(host.StartHost(port, &hostP2P, true, "127.0.0.1"));   // loopback only: no Windows Firewall prompt (user, 1 Nov)
    CHECK(host.ListeningEnet() && host.ListeningP2P());
    CHECK(enetC.Connect("127.0.0.1", port));
    CHECK(p2pC.ConnectP2P(&cP2P, 1000));
    std::vector<std::vector<NetEvent>> ev(4);
    Pump({ &host, &enetC, &p2pC, &p2pD }, ev, 600);
    CHECK(enetC.IsConnectedToHost());
    CHECK(p2pC.IsConnectedToHost());
    CHECK(host.ConnectedClientCount() == 2);       // one slot table for both
    uint8_t pSlot = kSlotNone;
    for (uint8_t s = 1; s < kMaxPlayers; ++s) if (host.SlotIp(s) == "steam:2000") pSlot = s;
    CHECK(pSlot == 1 || pSlot == 2);
    CHECK(host.SlotTransport(pSlot).rfind("Fake", 0) == 0);
    CHECK(p2pC.SlotTransport(kSlotHost).rfind("Fake", 0) == 0);

    // The same PacketRules gate: gameplay before the handshake is dropped, the handshake passes.
    SelectSquadmateRequestPacket sel{};
    sel.requestedSquadmate = SquadmateID::Garrus;
    const uint64_t rejectedBefore = host.RejectedPackets();
    p2pC.SendTo(0, CH_LOBBY, sel, true);
    HandshakeRequestPacket hs{};
    p2pC.SendTo(0, CH_LOBBY, hs, true);
    Pump({ &host, &enetC, &p2pC, &p2pD }, ev, 200);
    CHECK(host.RejectedPackets() > rejectedBefore);
    CHECK(CountPackets(ev[0], PacketType::HandshakeRequest) == 1);

    // Accepting response over P2P authenticates the host on the client's network thread; broadcasts reach it.
    host.SetAuthenticated(pSlot, true);
    HandshakeResponsePacket resp{};
    resp.accepted = 1;
    resp.assignedPlayerIndex = pSlot;
    host.SendTo(pSlot, CH_LOBBY, resp, true);
    LevelTransitionPacket lt{};
    host.Broadcast(CH_WORLD, lt, true);
    Pump({ &host, &enetC, &p2pC, &p2pD }, ev, 200);
    CHECK(p2pC.IsAuthenticated(kSlotHost));
    CHECK(CountPackets(ev[2], PacketType::LevelStreamRequest) == 1);
    CHECK(CountPackets(ev[1], PacketType::LevelStreamRequest) == 0);   // the ENet client isn't authenticated

    // Session full: a third player over P2P is refused and its transport reports the failure.
    CHECK(p2pD.ConnectP2P(&dP2P, 1000));
    Pump({ &host, &enetC, &p2pC, &p2pD }, ev, 300);
    CHECK(!p2pD.IsConnectedToHost());
    bool failed = false;
    for (auto& e : ev[3]) if (e.kind == NetEvent::Kind::ConnectFailed) failed = true;
    CHECK(failed);
    CHECK(host.ConnectedClientCount() == 2);

    // A hard kick (rejoin) frees the P2P slot at once and the client hears about it.
    host.HardKick(pSlot);
    Pump({ &host, &enetC, &p2pC, &p2pD }, ev, 200);
    CHECK(!host.IsSlotConnected(pSlot));
    bool dropped = false;
    for (auto& e : ev[2]) if (e.kind == NetEvent::Kind::Disconnected) dropped = true;
    CHECK(dropped);

    p2pD.Stop(); p2pC.Stop(); enetC.Stop(); host.Stop();
    CHECK(host.GetRole() == NetRole::None);
}
// The dialogue vote's rule once its time is up (user decision 27 Dec 2026)
static void TestVoteTally() {
    using N = VoteTally::Next;
    const Voter X = Voter::None, A = Voter::Away, H = Voter::Here;
    struct Case { const char* what; int votes[4]; Voter who[4]; bool graceOver; N next; int best, voters, missing; };
    const Case cases[] = {
        { "one player, no answer yet",            { -1, -1, -1, -1 }, { X, H, X, X }, false, N::StayOpen,    -1, 0, 1 },
        { "one player answers",                   { -1,  2, -1, -1 }, { X, H, X, X }, false, N::Pick,         2, 1, 0 },
        { "two in the scene, one answered",       { -1,  0, -1, -1 }, { X, H, H, X }, false, N::StayOpen,     0, 1, 1 },
        { "the other one is loading",             { -1,  0, -1, -1 }, { X, H, A, X }, false, N::Pick,         0, 1, 1 },
        { "no votes, the only player is loading", { -1, -1, -1, -1 }, { X, A, X, X }, false, N::StayOpen,    -1, 0, 1 },
        { "a tie, all votes in",                  { -1,  0,  1, -1 }, { X, H, H, X }, false, N::HostDecides, -1, 2, 0 },
        { "a tie a loading player can break",     { -1,  0,  1, -1 }, { X, H, H, A }, false, N::StayOpen,    -1, 2, 1 },
        { "three votes, two alike",               { -1,  0,  1,  1 }, { X, H, H, H }, false, N::Pick,         1, 3, 0 },
        { "the voter left",                       { -1,  1, -1, -1 }, { X, X, X, X }, false, N::HostDecides, -1, 0, 0 },
        { "a vote not on this wheel",             { -1,  7, -1, -1 }, { X, H, X, X }, false, N::StayOpen,    -1, 0, 1 },
        { "the host's slot never votes",          {  2, -1, -1, -1 }, { H, H, X, X }, false, N::StayOpen,    -1, 0, 1 },
        { "two in the scene, one answered, 10 s on", { -1,  0, -1, -1 }, { X, H, H, X }, true, N::Pick,         0, 1, 1 },
        { "a tie, the third silent, 10 s on",     { -1,  0,  1, -1 }, { X, H, H, H }, true, N::HostDecides, -1, 2, 1 },
        { "a tie, the third loading, 10 s on",    { -1,  0,  1, -1 }, { X, H, H, A }, true, N::HostDecides, -1, 2, 1 },
        { "no votes never run out",               { -1, -1, -1, -1 }, { X, H, H, X }, true, N::StayOpen,    -1, 0, 2 },
    };
    for (const Case& c : cases) {
        const VoteTally t = TallyVotes(c.votes, c.who, 4, 3, c.graceOver);
        const bool ok = t.next == c.next && t.best == c.best && t.voters == c.voters && t.missing == c.missing;
        if (!ok) std::printf("  vote tally: %s: next %d best %d voters %d missing %d\n", c.what, static_cast<int>(t.next), t.best, t.voters, t.missing);
        CHECK(ok);
    }
    CHECK(VoteWaitingLine({}).empty());
    CHECK(VoteWaitingLine({ "A" }) == "Waiting for A to vote (you can pick any time)");
    CHECK(VoteWaitingLine({ "A", "B" }) == "Waiting for A and B to vote (you can pick any time)");
    CHECK(VoteWaitingLine({ "A", "B", "C" }) == "Waiting for A, B and C to vote (you can pick any time)");
}

int main() {
    TestPacketLayout();
    TestSanitizer();
    TestRules();
    TestInject();
    TestDlc();
    TestZip();
    TestKeyNames();
    TestInterpolation();
    TestInterpMeter();
    TestVoteTally();
    TestLoopback();
    TestRejoinSlot();
    TestCompositeP2P();   // v0.12.0
    std::printf(g_failures ? "\n%d FAILURE(S)\n" : "\nALL TESTS PASSED\n", g_failures);
    return g_failures ? 1 : 0;
}
