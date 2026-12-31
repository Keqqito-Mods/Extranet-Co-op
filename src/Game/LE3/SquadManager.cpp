#include "ClassScan.hpp"
#include "SquadManager.hpp"
#include "ShieldLayers.hpp"
#include "LootSync.hpp"
#include "Gamepad.hpp"
#include "PadCombos.hpp"

#include <cmath>
#include <cstdlib>
#include <cstdio>

#include <algorithm>
#include <cstring>
#include <sstream>

#include "Core/Log.hpp"
#include "Network/NetManager.hpp"
#include "Util/Validation.hpp"
#include "CombatSync.hpp"
#include "GameState.hpp"
#include "SyncActions.hpp"
#include "SquadUpgrade.hpp"
#include "SquadLoadout.hpp"
#include "StoreSync.hpp"
#include "MissionIntro.hpp"
#include "KismetSync.hpp"
#include "CutsceneWatch.hpp"
#include "CoopHud.hpp"
#include "GalaxyView.hpp"
#include "WalkBodies.hpp"
#include "WorldSync.hpp"
#include "SoloMode.hpp"
#include "PuppetFx.hpp"
#include "PowerCastFx.hpp"
#include "PowerPets.hpp"

namespace ME3Coop {

using namespace Sdk;

// Actor tags for ME3 henchmen as stored in SFXSaveGame.HenchmanRecords and on the pawns.
// Alternates are accepted defensively; use "Dump pawns to log" in the overlay to confirm
// on a real mission and trim this table.
static const SquadmateInfo kSquad[] = {
    { SquadmateID::Garrus, "Garrus Vakarian", "Turian sniper / tech",   { "hench_garrus", nullptr, nullptr },          "bioh_garrus" },
    { SquadmateID::Liara,  "Liara T'Soni",    "Asari adept",            { "hench_liara", nullptr, nullptr },           "bioh_liara" },
    { SquadmateID::James,  "James Vega",      "Human soldier",          { "hench_marine", "hench_vega", "hench_james" }, "bioh_marine" },
    { SquadmateID::EDI,    "EDI",             "AI infiltrator",         { "hench_edi", nullptr, nullptr },             "bioh_edi" },
    { SquadmateID::Javik,  "Javik",           "Prothean vanguard",      { "hench_prothean", "hench_javik", nullptr },  "bioh_prothean" },
    { SquadmateID::Ashley, "Ashley Williams", "Human soldier",          { "hench_ashley", nullptr, nullptr },          "bioh_ashley" },
    { SquadmateID::Kaidan, "Kaidan Alenko",   "Human sentinel",         { "hench_kaidan", nullptr, nullptr },          "bioh_kaidan" },
    { SquadmateID::Tali,   "Tali'Zorah",      "Quarian engineer",       { "hench_tali", nullptr, nullptr },            "bioh_tali" },
    // v0.10.3 (user decision 2026-10-15, option 2): Anderson in the Earth prologue (Cowork: tag global_anderson,
    // SFXPawn_Anderson : SFXPawn_Henchman; a second one tagged npc_anderson takes over in the 400 section).
    // v0.13.0 (stage 9 §2, D2 data run): only global_anderson (the combat Anderson, ~3 min in the Cannibal fight)
    // is a player body. npc_anderson (cutscenes) and proear_anderson (intro walk) are the story's: while they
    // play, global_anderson is hidden, and a hidden claim is lent to the story (SquadStoryBorrow.cpp).
    { SquadmateID::Anderson, "David Anderson", "Temporary squadmate (prologue)", { "global_anderson", "hench_anderson", nullptr }, "bioh_anderson", true },
};

const SquadmateInfo* GetSquadmateInfo(SquadmateID id) {
    for (const auto& s : kSquad) if (s.id == id) return &s;
    return nullptr;
}

static bool EqualsNoCase(const std::string& a, const char* b) {
    if (!b) return false;
    size_t n = strlen(b);
    if (a.size() != n) return false;
    for (size_t i = 0; i < n; ++i) if (tolower(static_cast<unsigned char>(a[i])) != tolower(static_cast<unsigned char>(b[i]))) return false;
    return true;
}

static std::string Lower(std::string s) {
    for (auto& c : s) c = static_cast<char>(tolower(static_cast<unsigned char>(c)));
    return s;
}

static SquadmateID SquadmateFromTag(const std::string& tag) {
    for (const auto& s : kSquad)
        for (const char* t : s.tags) if (EqualsNoCase(tag, t)) return s.id;
    return SquadmateID::None;
}

SquadmateID SquadmateFromActorTag(const std::string& tag) { return SquadmateFromTag(tag); }

SquadManager& SquadManager::Get() {
    static SquadManager instance;
    return instance;
}

void SquadManager::Initialize() {
    auto& net = NetManager::Get();
    net.RegisterHandler(PacketType::PawnTransformSync, [this](uint8_t slot, const uint8_t* d, size_t) {
        PawnTransformPacket p; memcpy(&p, d, sizeof(p)); HandleTransform(slot, p);
    });
    net.RegisterHandler(PacketType::StoryTakeBack, [this](uint8_t slot, const uint8_t*, size_t) { HandleTakeBack(slot); });   // v0.15.0
    net.RegisterHandler(PacketType::HitFlash, [this](uint8_t, const uint8_t* d, size_t) {   // v0.18.10 (B6)
        HitFlashPacket p; memcpy(&p, d, sizeof(p));
        if (NetManager::Get().IsClient()) HandleHitFlash(p);
    });
    net.RegisterHandler(PacketType::SelectSquadmateRequest, [this](uint8_t slot, const uint8_t* d, size_t) {
        SelectSquadmateRequestPacket p; memcpy(&p, d, sizeof(p)); HandleClaimRequest(slot, p);
    });
    net.RegisterHandler(PacketType::SelectSquadmateResponse, [this](uint8_t, const uint8_t* d, size_t) {
        SelectSquadmateResponsePacket p; memcpy(&p, d, sizeof(p)); HandleClaimResponse(p);
    });
    net.RegisterHandler(PacketType::SquadRosterResponse, [this](uint8_t, const uint8_t* d, size_t) {
        SquadRosterResponsePacket p; memcpy(&p, d, sizeof(p)); HandleRoster(p);
    });
    net.RegisterHandler(PacketType::SquadRosterQuery, [this](uint8_t, const uint8_t*, size_t) {
        if (NetManager::Get().IsHost()) m_rosterDirty = true;
    });
    net.RegisterHandler(PacketType::PlayerVitalsSync, [this](uint8_t, const uint8_t* d, size_t) {
        PlayerVitalsPacket p; memcpy(&p, d, sizeof(p)); ApplyVitals(p);
    });
    net.RegisterHandler(PacketType::ReviveRequest, [this](uint8_t slot, const uint8_t* d, size_t) {
        ReviveRequestPacket p; memcpy(&p, d, sizeof(p)); HandleReviveRequest(slot, p);
    });
    // v0.4.4: the weapon a client's companion holds (stage 3 run 2: wrong weapon on the host).
    net.RegisterHandler(PacketType::CompanionWeapon, [this](uint8_t slot, const uint8_t* d, size_t) {
        CompanionWeaponPacket p; memcpy(&p, d, sizeof(p));
        NetManager& n = NetManager::Get();
        if (n.IsClient()) {   // v0.18.9 (WORKLIST_2026-10-22c N2): the host's Shepard's weapon, or another player's
            const uint8_t whose = p.playerIndex;
            if (whose >= kMaxPlayers || whose == n.MySlot()) return;
            const std::string w = SafeString(p.weaponClass);
            if (whose == 0) m_hostUnarmed = w.empty();   // v0.21.235 (U28-1)
            if (w == m_remoteWeapon[whose]) return;
            m_remoteWeapon[whose] = w;
            m_weaponAppliedMs[whose] = 0;
            m_warnedWeapon[whose] = false;
            Log("SquadManager: " + std::string(whose == 0 ? "the host's Shepard" : "Player " + std::to_string(whose + 1) + "'s squadmate") + " holds " + (w.empty() ? std::string("nothing") : w));
            return;
        }
        if (!n.IsHost() || slot == 0 || slot >= kMaxPlayers) return;
        m_remoteWeapon[slot] = SafeString(p.weaponClass);
        m_remoteWeaponFor[slot] = m_claims[slot];
        m_weaponAppliedMs[slot] = 0;
        m_warnedWeapon[slot] = false;
        Log("SquadManager: Player " + std::to_string(slot + 1) + "'s companion holds " + m_remoteWeapon[slot]);
        p.playerIndex = slot;                        // relayed to the other players
        n.Broadcast(CH_COMBAT, p, true, slot);
    });
    // v0.13.0 (stage 9 §1): the host's story borrows / gives back a player's squadmate.
    net.RegisterHandler(PacketType::StoryBorrow, [this](uint8_t, const uint8_t* d, size_t) {
        StoryBorrowPacket p; memcpy(&p, d, sizeof(p)); HandleStoryBorrow(p);
    });
}

// ---------------------------------------------------------------------------
// Session lifecycle
// ---------------------------------------------------------------------------
void SquadManager::OnSessionStarted() {
    for (auto& b : m_remote) b.Reset();
    for (double& t : m_remoteRecvMs) t = 0;
    m_rosterDirty = true;
}

void SquadManager::OnSessionEnded() {
    for (PuppetYield& y : m_yield) {   // v0.21.144: a copy that let us pass blocks again
        EngineBridge& eb = EngineBridge::Get();
        if (y.pawn && eb.IsLiveObject(y.pawn) && !eb.IsPendingKill(y.pawn) && !eb.IsDownOrDead(y.pawn)) SetPuppetBlocks(y.pawn, true);
        y = PuppetYield{};
    }
    BleedFxStop("session ended");                // v0.18.8 (R1)
    EndReviveSession();                          // SquadRevive.cpp: stand Shepard up, drop medi-gel
    if (m_possessed) ReleasePossession("session ended");
    for (APawn* p : std::vector<APawn*>(m_puppetsWithAIDisabled.begin(), m_puppetsWithAIDisabled.end())) SetPuppetAI(p, false);
    m_puppetsWithAIDisabled.clear();
    for (auto& w : m_remoteWeapon) w.clear();
    m_sentWeapon.clear();
    m_hostUnarmed = false;
    m_unarmedSinceMs = m_weaponDiffersMs = 0;
    for (auto& c : m_claims) c = SquadmateID::None;
    for (auto& b : m_remote) b.Reset();
    for (double& t : m_remoteRecvMs) t = 0;
    m_available.clear();
    if (m_spectating) { EngineBridge::Get().SetInputLocked(false); m_spectating = false; }
    SetHostShepardPuppet(nullptr);
    m_hostInMission = false;
    m_hostFightSinceMs = m_hostFightEndMs = 0;   // v0.21.177
    m_hostFightMap.clear();
    m_hostSpecialMode = 0;
    m_footGun = false;                           // v0.21.254
    m_lgEpoch = 0; m_lgPhase = 0; m_lgOnGun = false; m_lgStates.clear();   // v0.21.256
    m_footGunWaitMs = 0;
    for (double& d : m_footDownMs) d = 0;
    m_squadLostNotice.clear();                   // v0.9.0
    ResetLends(false);                           // v0.13.0
    for (uint8_t s = 1; s < kMaxPlayers; ++s) { m_ctrlWaitMs[s] = 0; EndLentGuard(s, "the session ended"); }   // v0.21.207
    EndLendPuppet("session ended");             // v0.17.0
    m_clientLent = false;
    m_reserved.clear();                          // v0.18.4 (S2.6)
    m_haveLentPos = m_snapOnReturn = false;
    m_lastHostMode = -1;
    m_possessionStatus.clear();
    for (uint8_t s = 0; s < kMaxPlayers; ++s) {
        m_haveVitals[s] = false;
        m_slotOnline[s] = false;
        m_playerNames[s].clear();
    }
    m_hostMedigel = -1;
    m_bleedOutTenths = 0;
    m_myVitals = PlayerVitalsEntry{};            // v0.21.183: down as the session ended
}

void SquadManager::OnPlayerJoined(uint8_t slot) {
    if (slot < kMaxPlayers) { m_remote[slot].Reset(); m_remoteRecvMs[slot] = 0; m_haveVitals[slot] = false; }
    m_rosterDirty = true;
    // v0.18.4 (WORKLIST_2026-10-20d S2.6, Atlas dropped at 20:43:16 with Liara, another player claimed her 2 s later, and
    // after the rejoin the overlay offered nothing sensible): the squadmate it had comes back with the same player.
    NetManager& net = NetManager::Get();
    if (!net.IsHost() || slot == 0 || slot >= kMaxPlayers) return;
    const std::string name = net.SlotName(slot);
    const double now = EngineBridge::NowMs();
    for (size_t i = 0; i < m_reserved.size(); ++i) {
        Reservation r = m_reserved[i];
        if (r.name != name) continue;
        m_reserved.erase(m_reserved.begin() + static_cast<long>(i));
        bool taken = false;
        for (uint8_t s = 1; s < kMaxPlayers; ++s) if (s != slot && m_claims[s] == r.squad) taken = true;
        if (now > r.untilMs || taken || m_claims[slot] != SquadmateID::None) break;
        m_claims[slot] = r.squad;
        SelectSquadmateResponsePacket resp{};
        resp.playerIndex = slot;
        resp.assignedSquadmate = r.squad;
        resp.success = 1;
        net.SendToSlot(slot, CH_LOBBY, resp, true);
        LendIfInUse(slot);
        const SquadmateInfo* info = GetSquadmateInfo(r.squad);
        Log("SquadManager: Player " + std::to_string(slot + 1) + " (" + name + ") rejoined: its " + (info ? info->name : "squadmate") + " is its again");
        break;
    }
}

void SquadManager::OnPlayerLeft(uint8_t slot) {
    if (slot == 0 || slot >= kMaxPlayers) return;
    if (NetManager::Get().IsHost() && m_claims[slot] != SquadmateID::None) {   // v0.18.4 (S2.6): kept a minute for a rejoin
        Reservation r;
        r.name = NetManager::Get().SlotName(slot);
        r.squad = m_claims[slot];
        r.untilMs = EngineBridge::NowMs() + 60000.0;
        m_reserved.erase(std::remove_if(m_reserved.begin(), m_reserved.end(), [&](const Reservation& x) { return x.name == r.name; }), m_reserved.end());
        m_reserved.push_back(r);
        Log("SquadManager: keeping " + std::string(GetSquadmateInfo(r.squad) ? GetSquadmateInfo(r.squad)->name : "its squadmate") + " for " + r.name +
            " for a minute (in case it rejoins)");
    }
    if (APawn* p = FindCompanion(m_claims[slot])) SetPuppetAI(p, false);   // hand the companion back to its AI
    m_claims[slot] = SquadmateID::None;
    m_lend[slot] = Lend{};                       // v0.13.0
    m_ctrlWaitMs[slot] = 0;                      // v0.21.207
    EndLentGuard(slot, "its player left");
    m_remote[slot].Reset();
    m_remoteRecvMs[slot] = 0;
    m_haveVitals[slot] = false;
    m_rosterDirty = true;
}

// v0.6.0 (roadmap stage 1 item 8). Game thread: everything the render thread needs for the name tags
// and health rows. Head = pawn location (capsule centre) + kHeadOffset.
bool SquadManager::RemoteSample(uint8_t slot, TransformSample& out) const {
    if (slot >= kMaxPlayers || m_remote[slot].Empty()) return false;
    return m_remote[slot].Sample(EngineBridge::NowMs(), out);
}

std::string SquadManager::PlayerName(uint8_t slot) const {
    NetManager& net = NetManager::Get();
    if (slot >= kMaxPlayers) return {};
    std::string n = net.IsHost() ? net.SlotName(slot) : (slot == net.MySlot() ? net.LocalName() : m_playerNames[slot]);
    return n.empty() ? "Player " + std::to_string(slot + 1) : n;
}

void SquadManager::FillHud(GameSnapshot& s) {
    static constexpr float kHeadOffset = 95.0f;
    NetManager& net = NetManager::Get();
    EngineBridge& eb = EngineBridge::Get();
    s.hudPlayers.clear();
    s.hostSpecialSection = net.IsClient() ? HostSpecialSection() : std::string();
    s.grabbedBy = net.IsClient() ? SyncActions::Get().LocalGrabBanner() : std::string();
    // v0.18.126 (galaxy design step 2): the host shows a client pilot's line too; the title names the pilot
    s.hostGalaxy = GalaxyView::Get().ClientLine();
    s.galaxyTitle = GalaxyView::Get().Title();
    s.squadLost = net.IsClient() && m_claims[net.MySlot()] == SquadmateID::None ? m_squadLostNotice : std::string();
    s.storyBorrow = StoryBorrowBanner();         // v0.13.0 (stage 9 §1)
    s.storyHostInScene = net.IsClient() && (WorldSync::Get().HostInCinematic() || WorldSync::Get().RemoteDialogue().active);   // v0.15.0
    s.storePurchase = net.IsClient() ? StoreSync::Get().Banner() : std::string();   // v0.14.0
    s.introLine = MissionIntro::Get().IntroLine();   // v0.14.0 (F3)
    s.introCover = MissionIntro::Get().CoverScreen();             // v0.18.2 (P8)
    s.introStartWithout = MissionIntro::Get().CanStartWithout();
    s.hubPrompt = KismetSync::Get().HostPromptLine();             // v0.18.2 (P6)
    s.hubWaitLine = KismetSync::Get().ClientRequestLine();        // v0.18.15 (the user, 25 Oct)
    s.hubWaiting = KismetSync::Get().ClientRequestOpen();         // v0.18.16
    s.hubPromptWhat = KismetSync::Get().HostPromptWhat(s.hubPromptFrac, s.hubPromptAccept, s.hubPromptDecline);
    s.sceneLoadLine = CutsceneWatch::Get().SceneLoadLine();       // v0.18.15 (L6.2)
    s.hubSceneLine = CutsceneWatch::Get().HubSceneBanner();
    WorldSync::Get().FillVote(s);                // v0.10.0
    s.downedPlayers.clear();                     // v0.9.0 (5.1)
    for (uint8_t d = 1; d < kMaxPlayers; ++d)
        if (d != net.MySlot() && m_haveVitals[d] && m_allVitals[d].downed) s.downedPlayers += (s.downedPlayers.empty() ? "" : ", ") + PlayerName(d);
    if (net.IsClient()) SquadUpgrade::Get().Fill(s.mySquadPowers, s.myTalentPoints, s.squadUpgradeStatus);
    else { s.mySquadPowers.clear(); s.myTalentPoints = -1; }
    if (net.IsClient()) SquadLoadout::Get().Fill(s.loadoutGroups, s.loadoutSquad, s.loadoutStatus);   // v0.13.0
    else { s.loadoutGroups.clear(); s.loadoutSquad.clear(); s.loadoutStatus.clear(); }
    // v0.18.17 (WORKLIST_2026-10-25b M6): a client knows the other players from the host's roster, not from its connections
    if (net.IsClient())
        for (uint8_t slot = 0; slot < kMaxPlayers; ++slot) s.slotConnected[slot] = slot == 0 || slot == net.MySlot() || m_slotOnline[slot];
    s.camValid = false;
    if (!net.IsActive() || !eb.InGame()) return;
    const uint8_t me = net.MySlot();
    for (uint8_t slot = 0; slot < kMaxPlayers; ++slot) {
        const bool present = net.IsHost() ? net.IsSlotReady(slot) : (slot == me || m_slotOnline[slot]);
        if (!present) continue;
        HudPlayer h;
        h.slot = slot;
        h.me = slot == me;
        h.name = PlayerName(slot);
        const SquadmateInfo* info = slot == 0 ? nullptr : GetSquadmateInfo(m_claims[slot]);
        h.squad = slot == 0 ? "Shepard" : (info ? info->name : "no squadmate");
        // v0.7.1 (Cowork): on the Normandy everyone walks their own Shepard; others look like their body.
        if (WalkBodies::Get().Active()) {
            // v0.18.1 (P5.3): a client walking as its squadmate is that squadmate in its own list too
            const bool selfAsSquad = h.me && NetManager::Get().IsClient() && GameState::Get().Settings().walkAsSquadmate.load();
            h.squad = (slot == 0 || (h.me && !selfAsSquad) || !info) ? "Shepard" : info->name;
        }
        if (m_haveVitals[slot]) {
            const PlayerVitalsEntry& v = m_allVitals[slot];
            h.hasVitals = true;
            h.health = v.health; h.healthMax = v.healthMax;
            h.shields = v.shields; h.shieldsMax = v.shieldsMax;
            h.downed = v.downed != 0;
        }
        if (!h.me) {
            AActor* pawn = nullptr;
            if (WalkBodies::Get().Active()) pawn = WalkBodies::Get().VisibleBodyFor(slot);   // v0.7.0 Normandy bodies
            else if (slot == 0 || m_claims[slot] != SquadmateID::None) pawn = PawnForSlot(slot);
            if (pawn && !eb.IsPendingKill(pawn)) {
                const FVector l = eb.Location(pawn);
                h.hasHead = true;
                h.headX = l.X; h.headY = l.Y; h.headZ = l.Z + kHeadOffset;
            }
        }
        s.hudPlayers.push_back(h);
    }
    FVector loc; FRotator rot; float fov = 70.0f;
    if (eb.GetCameraPOV(loc, rot, fov)) {
        s.camValid = true;
        s.camX = loc.X; s.camY = loc.Y; s.camZ = loc.Z;
        s.camPitch = rot.Pitch; s.camYaw = rot.Yaw; s.camRoll = rot.Roll;
        s.camFov = (fov > 10.0f && fov < 170.0f) ? fov : 70.0f;
    }
}

void SquadManager::ResetWorldPointers() {
    for (PuppetYield& y : m_yield) y = PuppetYield{};   // v0.21.144
    m_lentPuppet = nullptr;                      // v0.17.0: the old world's pawns are gone
    m_noFirePawn = nullptr;
    m_traversalLogs = 0;                         // v0.17.0
    m_lastAction = -1;
    m_wasFalling = false;                        // v0.18.114 (S6)
    m_dropLogs = 0;
    m_heavyGiven.clear();                        // v0.18.116: the old world's pawns (a new one could sit at the same address)
    m_heavyPrev.clear();
    // A new world: every pawn pointer from the old one is garbage. Nothing to restore.
    m_possessed = nullptr;
    m_originalShepard = nullptr;
    m_companionAI = nullptr;
    m_puppetsWithAIDisabled.clear();
    m_lineOfFireMs.clear();                      // v0.21.211
    m_lineOfFireOff.clear();
    m_identCache.clear();
    m_pawns.clear();
    m_spectating = false;
    m_hostShepardPuppet = nullptr;
    m_nextPossessAttemptMs = 0;
    for (auto& b : m_remote) b.Reset();
    for (double& t : m_remoteRecvMs) t = 0;
    for (bool& w : m_warnedFar) w = false;
    for (bool& w : m_warnedWeapon) w = false;
    for (double& t : m_weaponAppliedMs) t = 0;
    m_sentWeaponPawn = nullptr;                  // resend our weapon in the new world
    ResetReviveWorldPointers();                  // SquadRevive.cpp
}

// ---------------------------------------------------------------------------
// Identification
// ---------------------------------------------------------------------------
void SquadManager::RefreshPawnCache() {
    EngineBridge& eb = EngineBridge::Get();
    if (eb.WorldEpoch() != m_epoch) {
        m_epoch = eb.WorldEpoch();
        ResetWorldPointers();
    }
    m_pawns = eb.CollectPawns();
    std::unordered_map<APawn*, SquadmateID> kept;
    for (APawn* p : m_pawns) {
        auto it = m_identCache.find(p);
        if (it != m_identCache.end()) kept.emplace(p, it->second);
    }
    m_identCache.swap(kept);   // a pawn that left PawnList can never be confused with a new one at its address
    ForgetVanishedPawns();     // v0.17.0: before Pump() hands packets to handlers that use these pointers
}

void SquadManager::ForgetVanishedPawns() {
    EngineBridge& eb = EngineBridge::Get();
    if (m_possessed && !IsLivePawn(m_possessed)) {
        Log("SquadManager: the squadmate we controlled left the world (its level unloaded or it was destroyed); "
            "control goes back to our Shepard until it is here again");
        m_possessed = nullptr;
        m_companionAI = nullptr;                 // went with it, or belongs to it
        if (m_originalShepard && IsLivePawn(m_originalShepard) && !eb.IsPendingKill(m_originalShepard)) {
            eb.PossessWithPlayerController(m_originalShepard);
            eb.SetViewTarget(m_originalShepard);
        }
        m_originalShepard = nullptr;
        m_possessionStatus = "Your squadmate left the area here; you get it back when it is here again.";
        GameState::Get().SetStatus(m_possessionStatus);
        m_nextPossessAttemptMs = EngineBridge::NowMs() + 2000.0;
    }
    // Pointers that are only remembered (restored later): drop them if their pawn is gone.
    for (APawn** pp : { &m_originalShepard, &m_lentPuppet, &m_noFirePawn, &m_hostShepardPuppet, &m_ragdollPuppet, &m_hurtShepardCopy,
                        &m_sentWeaponPawn, &m_min1Pawn, &m_killedPawn, &m_ragdollShepard, &m_squadWatchPick }) {
        if (*pp && !IsLivePawn(*pp)) *pp = nullptr;
    }
    if (m_unityPawn && !IsLivePawn(m_unityPawn)) { m_unityPawn = nullptr; m_unityPower = nullptr; }
}

SquadmateID SquadManager::IdentifySquadmate(APawn* pawn) {
    EngineBridge& eb = EngineBridge::Get();
    if (!pawn) return SquadmateID::None;
    auto cached = m_identCache.find(pawn);
    if (cached != m_identCache.end()) return cached->second;
    SquadmateID id = IdentifyUncached(pawn);
    if (pawn != eb.PlayerPawn()) m_identCache.emplace(pawn, id);   // the player's pawn changes role on possession
    return id;
}

SquadmateID SquadManager::IdentifyUncached(APawn* pawn) {
    EngineBridge& eb = EngineBridge::Get();
    if (pawn == eb.PlayerPawn() && !m_possessed) return SquadmateID::None;   // that's Shepard
    UClass* hench = eb.FindClass("SFXPawn_Henchman");
    if (hench ? !eb.IsA(pawn, hench) : !eb.IsA(pawn, "SFXPawn_PlayerParty")) return SquadmateID::None;

    SquadmateID byTag = SquadmateFromTag(eb.FNameToString(eb.TagOf(pawn)));
    if (byTag != SquadmateID::None) return byTag;

    // Fallback: the archetype's outermost package, e.g. "BioH_Garrus_00.hench_garrus".
    UObject* arch = Field<UObject*>(pawn, Object_ObjectArchetype);
    if (arch) {
        std::string path = Lower(eb.FullPath(arch, 6));
        for (const auto& s : kSquad)
            if (path.rfind(s.package, 0) == 0) return s.id;
    }
    return SquadmateID::None;
}

bool SquadManager::IsPartyPawn(APawn* pawn) {
    EngineBridge& eb = EngineBridge::Get();
    UClass* party = eb.FindClass("SFXPawn_PlayerParty");
    return party ? eb.IsA(pawn, party) : (pawn == eb.PlayerPawn() || IdentifySquadmate(pawn) != SquadmateID::None);
}

bool SquadManager::IsClaimed(SquadmateID id) const {
    if (id == SquadmateID::None) return false;
    for (uint8_t s = 1; s < kMaxPlayers; ++s) if (m_claims[s] == id) return true;
    return false;
}

APawn* SquadManager::FindCompanion(SquadmateID id) {
    if (id == SquadmateID::None) return nullptr;
    // v0.10.3: more than one pawn can match (the prologue has global_anderson and a parked npc_anderson
    // that takes over later): take the one nearest the local player's pawn, so a parked copy isn't used.
    EngineBridge& eb = EngineBridge::Get();
    APawn* me = m_originalShepard ? m_originalShepard : eb.PlayerPawn();
    const FVector at = me ? eb.Location(me) : FVector();
    APawn* best = nullptr;
    float bestD = 0;
    for (APawn* p : m_pawns) {
        if (p == m_originalShepard) continue;
        if (IdentifySquadmate(p) != id) continue;
        if (p == m_possessed) return p;                  // never switch away from the pawn we control
        const float d = me ? (eb.Location(p) - at).Size() : 0.0f;
        if (!best || d < bestD) { best = p; bestD = d; }
    }
    return best;
}

// v0.21.180 (E4117-4, the full dump of 004174): a squadmate that is part of a streaming level (the arena's BioH_Liara_CitSim) goes with
// it, and the game destroys the controller on it as well. On a client that is our PlayerController: LocalPlayer.Actor was null and
// SFXGUI_Markers read through it (exe+0xBC5CD9). Until now only the host's roster (every 2 s) took us off in time: 5 of 7 unloads.
// Called after every module's tick, when WorldSync has put back the levels the host still has.
bool SquadManager::LevelLeaves(APawn* pawn) {
    EngineBridge& eb = EngineBridge::Get();
    if (!pawn || !eb.WorldInfo() || !eb.IsLiveObject(pawn)) return false;
    UObject* level = Field<UObject*>(pawn, Object_Outer);
    if (!level) return false;
    const auto& levels = Field<TArray<UObject*>>(eb.WorldInfo(), WorldInfo_StreamingLevels);
    if (!levels.Data || levels.Count <= 0) return false;
    for (int i = 0; i < std::min(levels.Count, 512); ++i) {
        UObject* s = levels.Data[i];
        if (!s || Field<UObject*>(s, LevelStreaming_LoadedLevel) != level) continue;
        const uint32_t both = LevelStreaming_bShouldBeLoaded | LevelStreaming_bShouldBeVisible;
        return (Field<uint32_t>(s, LevelStreaming_Flags) & both) != both;
    }
    return false;                                     // the persistent level's own pawn
}

void SquadManager::ReleaseIfLevelLeaves() {
    if (!m_possessed || !LevelLeaves(m_possessed)) return;
    Log("SquadManager: the level of " + EngineBridge::Get().NameWithNumber(m_possessed) + " is being unloaded; handing it back first");
    ReleasePossession("its level is being unloaded");
    m_nextPossessAttemptMs = EngineBridge::NowMs() + 2000.0;
}

void SquadManager::OnPawnSwap(const std::string& op) {
    m_nextPossessAttemptMs = EngineBridge::NowMs() + 6000.0;
    m_pawnSectionMs = 0;                              // asked again after the swap
    if (!m_possessed) { Log("SquadManager: " + op + " swaps the squad's pawns"); return; }
    Log("SquadManager: " + op + " swaps the squad's pawns; handing our squadmate back first (taken again in 6 s)");
    ReleasePossession("the game swaps the squad's pawns");
}

// v0.21.177 (E4099-1, me3-qa 004099/004101/004103): the Citadel DLC's arena is a level of the hub's own map. The host's Shepard becomes a
// combat pawn there; ours stays the hub's until we have our squadmate, so "in mission" is no here while the host fights.
bool SquadManager::HostFightsHere(double minMs) const {
    return NetManager::Get().IsClient() && m_hostInMission && m_hostFightSinceMs > 0 && !m_hostFightMap.empty() &&
           EngineBridge::NowMs() - m_hostFightSinceMs >= minMs && Lower(EngineBridge::Get().MapName()) == Lower(m_hostFightMap);
}

double SquadManager::HubFightSinceMs() const {
    return HostFightsHere() && WalkBodies::IsBodyMap(EngineBridge::Get().MapName()) ? m_hostFightSinceMs : 0.0;
}

bool SquadManager::HostFightEndedHere(double withinMs) const {
    return NetManager::Get().IsClient() && !m_hostInMission && m_hostFightEndMs > 0 && EngineBridge::NowMs() - m_hostFightEndMs < withinMs &&
           m_hostFightEpoch == EngineBridge::Get().WorldEpoch() && Lower(EngineBridge::Get().MapName()) == Lower(m_hostFightMap);
}

// v0.21.178 (004113: the arena's floating score display stayed on the client's screen in the lobby): the level removes it at the match's
// end under a bool only its own chain sets; ours was made by the host's replayed op. Once, 3 s after the host's fight ended.
void SquadManager::RemoveScoreDrone() {
    EngineBridge& eb = EngineBridge::Get();
    UClass* cls = eb.FindClass("SFXEmitter_DroneScoreboard");
    TArray<UObject*>* objs = eb.GObjects();
    if (!cls || !objs || !objs->Data) return;
    std::vector<UObject*> found;
    for (int32_t i = 0; i < objs->Count; ++i) {
        UObject* o = objs->Data[i];
        if (o && eb.IsA(o, cls) && !eb.IsPendingKill(o) && strncmp(eb.Name(o), "Default__", 9) != 0) found.push_back(o);
    }
    for (UObject* o : found) {
        const std::string name = eb.NameWithNumber(o);
        Parms::BoolReturn r{};
        const bool ok = eb.Call(o, "Destroy", "Actor", &r);
        Log("SquadManager: the fight is over; removed our score display " + name + (ok && r.ReturnValue ? "" : " (Destroy refused)"));
    }
    // v0.21.277 (E343-1; BioD_CitSim_Layout001.txt #3528-#3532): its digits (d1-d4) and the kill streak beside the skull (dm) are shared materials that
    // keep their last value, and the next match's reset is among the host events we drop: 0 for the next display
    FNameRaw value{};
    UClass* mic = eb.FindClass("MaterialInstanceConstant");
    int zeroed = 0;
    for (int32_t i = 0; mic && eb.FindName("Value", value) && i < objs->Count; ++i) {
        UObject* o = objs->Data[i];
        if (!o || strncmp(eb.Name(o), "Score_Drone_MAT_d", 17) != 0 || !eb.IsA(o, mic) || eb.IsPendingKill(o)) continue;
        Parms::SetScalarParameterValue p{ value, 0.0f };
        if (eb.Call(o, "SetScalarParameterValue", "MaterialInstance", &p)) ++zeroed;
    }
    Log("SquadManager: the fight is over; " + std::to_string(zeroed) + " number(s) of the score display back to 0 (5 expected)");
}

// v0.21.238 (E4538-1, me3-qa 004542, 004543): a rifle the clone talk's prop track spawned into Shepard's hand stayed there on a client for the
// rest of the mission. No scene for 1.5 s: a weapon in the hand that is neither the pawn's own nor in its inventory is taken off.
void SquadManager::DropLeftSceneWeapon(APawn* pawn, bool scene, double now) {
    EngineBridge& eb = EngineBridge::Get();
    if (scene) { m_noSceneSinceMs = 0; return; }
    if (m_noSceneSinceMs <= 0) m_noSceneSinceMs = now;
    if (now - m_noSceneSinceMs < 1500.0 || now - m_leftWeaponMs < 500.0) return;
    m_leftWeaponMs = now;
    UObject* mesh = Field<UObject*>(pawn, Pawn_Mesh);
    UObject* inv = Field<UObject*>(pawn, Pawn_InvManager);
    if (!mesh || !eb.IsLiveObject(mesh) || !inv || !eb.IsLiveObject(inv) || eb.IsPendingKill(inv)) return;
    std::vector<UObject*> own;
    for (UObject* it = Field<UObject*>(inv, InvManager_InventoryChain); it && own.size() < 64; it = Field<UObject*>(it, Inventory_Next)) {
        if (!eb.IsLiveObject(it)) return;                 // not readable now
        own.push_back(it);
    }
    if (own.empty()) return;                             // its own weapons aren't here yet: nothing to compare with
    if (UObject* held = Field<UObject*>(pawn, Pawn_Weapon)) own.push_back(held);
    auto& at = Field<TArray<uint8_t>>(mesh, SkelComp_Attachments);
    for (int i = 0; at.Data && i < std::min(at.Count, 64); ++i) {
        const uint8_t* a = at.Data + static_cast<size_t>(i) * Attachment_Stride;
        UObject* c = *reinterpret_cast<UObject* const*>(a);
        if (!c || !eb.IsLiveObject(c) || !eb.IsA(c, "SkeletalMeshComponent")) continue;
        UObject* w = Field<UObject*>(c, Object_Outer);
        if (!w || !eb.IsLiveObject(w) || !eb.IsA(w, "SFXWeapon") || std::find(own.begin(), own.end(), w) != own.end()) continue;
        const std::string bone = eb.FNameToString(*reinterpret_cast<const FNameRaw*>(a + Attachment_BoneName));
        if (bone != "Prop01") continue;                  // the right hand
        const std::string name = eb.NameWithNumber(w);
        UObject* by = Field<UObject*>(w, Actor_Instigator);
        const std::string whose = !by ? "nobody" : eb.IsLiveObject(by) ? eb.NameWithNumber(by) : "a dead object";
        const bool dying = eb.IsPendingKill(w);
        Parms::SkelDetachComponent d{ c };
        const bool ok = eb.Call(mesh, "DetachComponent", "SkeletalMeshComponent", &d);
        static int s_logs = 0;
        if (s_logs++ < 40)
            Log("SquadManager: a scene left " + name + " in " + eb.NameWithNumber(pawn) + "'s hand (its Instigator: " + whose + (dying ? ", destroyed" : ", alive") + "); " +
                (ok ? "taken off" : "taking it off FAILED"));
        return;                                          // the list changed: the next one in 0.5 s
    }
}

// v0.21.238 (E4539-1): our Shepard is a combat pawn while the host fights in the arena, and the hub's again after it.
void SquadManager::SwapArenaShepard(double now) {
    EngineBridge& eb = EngineBridge::Get();
    if (!NetManager::Get().IsClient() || m_possessed || now < m_arenaSwapTryMs || Lower(eb.MapName()) != "biop_cithot" || !eb.WorldSettled()) return;
    const bool combat = HostFightsHere(1000.0);
    if (!combat && (m_hostInMission || m_hostFightEndMs <= 0 || m_hostFightEpoch != eb.WorldEpoch())) return;
    APawn* old = eb.PlayerPawn();
    if (!old || !eb.IsLiveObject(old) || eb.IsPendingKill(old) || !eb.IsA(old, "SFXPawn_Player")) return;
    const bool isCombat = strstr(eb.Name(eb.ClassOf(old)), "NonCombat") == nullptr;
    if (isCombat == combat) { m_arenaSwapTries = 0; return; }
    if (combat != m_arenaSwapCombat) { m_arenaSwapCombat = combat; m_arenaSwapTries = 0; }
    if (m_arenaSwapTries >= 5) return;
    ++m_arenaSwapTries;
    m_arenaSwapTryMs = now + 1000.0;
    UObject* pc = Field<UObject*>(old, Pawn_Controller);
    UObject* wi = eb.WorldInfo();
    UObject* game = wi ? Field<UObject*>(wi, WorldInfo_Game) : nullptr;
    if (!pc || !eb.IsLiveObject(pc) || !eb.IsA(pc, "BioPlayerController") || !game || !eb.IsLiveObject(game) || !eb.CurrentSaveGame()) {
        Log("SquadManager: the arena: our Shepard can't be swapped now (no controller, game or save)");
        return;
    }
    const std::string was = eb.NameWithNumber(old);
    SetHostShepardPuppet(nullptr);                    // the new pawn becomes the host's copy on the next tick
    UObject* squad = Field<UObject*>(old, BioPawn_Squad);
    if (squad && eb.IsLiveObject(squad) && eb.IsA(squad, "BioPlayerSquad")) {
        Parms::ObjectParm none{ nullptr };
        eb.Call(squad, "SetPlayerPawn", "BioPlayerSquad", &none);
    }
    Parms::SpawnNewPlayerPawn sp{};
    sp.bCombatPawn = combat ? 1u : 0u;
    sp.bUseCasualAppearance = combat ? 0u : 1u;       // as the level's own two steps (BioD_CitSim_Loader.txt #18060, #18061)
    sp.ForcedCasualID = -1;
    sp.PC = pc;
    const FVector at = eb.Location(old);
    const FRotator rot = eb.Rotation(old);
    sp.SpawnLocation = { at.X, at.Y, at.Z };
    sp.SpawnRotation = { rot.Pitch, rot.Yaw, rot.Roll };
    const bool called = eb.Call(game, "SpawnNewPlayerPawn", "SFXGame", &sp);
    APawn* now_p = eb.PlayerPawn();
    const bool ok = called && sp.ReturnValue && now_p && now_p != old && now_p == static_cast<APawn*>(sp.ReturnValue);
    if (ok) {
        Parms::BoolReturn r{};
        eb.Call(old, "Destroy", "Actor", &r);
    } else if (squad && eb.IsLiveObject(squad) && eb.IsA(squad, "BioPlayerSquad") && now_p == old) {
        Parms::ObjectParm back{ old };                // nothing came: the squad keeps the old one
        eb.Call(squad, "SetPlayerPawn", "BioPlayerSquad", &back);
    }
    Log("SquadManager: the arena: the host's fight here " + std::string(combat ? "is on" : "is over") + ", our Shepard " + was + " -> " +
        (ok ? eb.NameWithNumber(now_p) + ", holds '" + eb.WeaponClassName(now_p) + "'" : std::string("not swapped (try ") + std::to_string(m_arenaSwapTries) + ")"));
}

// v0.21.238 (E4539-1): the arena's squadmates come without weapons on a client; the one nobody plays gets its default ones too.
void SquadManager::ArmArenaSquad(double now) {
    EngineBridge& eb = EngineBridge::Get();
    if (now < m_arenaArmMs || !HostFightsHere(6000.0) || Lower(eb.MapName()) != "biop_cithot" || !eb.WorldSettled()) {
        if (!HostFightsHere()) m_arenaArmTries = 0;
        return;
    }
    m_arenaArmMs = now + 3000.0;
    if (m_arenaArmTries >= 6) return;
    for (int i = 1; i <= kSquadmateCount; ++i) {
        APawn* p = FindCompanion(static_cast<SquadmateID>(i));
        if (!p || p == m_possessed || !eb.IsLiveObject(p) || eb.IsPendingKill(p) || !eb.IsA(p, "SFXPawn_Henchman") || eb.IsDownOrDead(p)) continue;
        if (Field<UObject*>(p, Pawn_Weapon)) continue;
        UObject* inv = Field<UObject*>(p, Pawn_InvManager);
        if (!inv || !eb.IsLiveObject(inv) || !eb.IsA(inv, "SFXInventoryManager")) continue;
        ++m_arenaArmTries;
        UClass* weaponBase = eb.FindClass("Weapon");
        if (!weaponBase) return;
        // v0.21.239 (004545, Garrus): the chain can hold items that are no weapons, so the weapons are counted
        std::string held;                                 // what the chain holds, for the log
        const auto count = [&](UObject*& firstWeapon) {
            int n = 0, items = 0;
            firstWeapon = nullptr;
            held.clear();
            for (UObject* it = Field<UObject*>(inv, InvManager_InventoryChain); it && eb.IsLiveObject(it) && items < 32; it = Field<UObject*>(it, Inventory_Next)) {
                ++items;
                held += (held.empty() ? "" : ", ") + eb.NameWithNumber(it);
                if (eb.IsPendingKill(it) || !eb.IsA(it, weaponBase)) continue;
                if (!firstWeapon) firstWeapon = it;
                ++n;
            }
            return n;
        };
        UObject* first = nullptr;
        const int had = count(first);
        const std::string before = held;
        int have = had;
        if (had == 0) {
            eb.Call(p, "SpawnDefaultWeapons", "SFXPawn_Henchman", nullptr);
            have = count(first);
        }
        Parms::BoolParm b{ 0u };
        eb.Call(inv, "SwitchToBestWeapon", "SFXInventoryManager", &b);
        bool direct = false;
        if (!Field<UObject*>(p, Pawn_Weapon) && first && eb.IsLiveObject(first) && !eb.IsPendingKill(first)) {
            Parms::SetCurrentWeapon c{ first };
            direct = eb.Call(inv, "SetCurrentWeapon", "InventoryManager", &c);
        }
        Log("SquadManager: the arena: " + eb.NameWithNumber(p) + " had no weapon in hand, " + std::to_string(had) + " carried (" + (before.empty() ? "nothing" : before) + ")" +
            (had == 0 ? "; its default ones made, " + std::to_string(have) + " now" : "") + (direct ? "; the first one made current" : "") + "; now '" + eb.WeaponClassName(p) + "'");
    }
}

// The host is back in the hub part of the map (004101: our Shepard stayed in the arena, 8050 units below): ours goes to it once.
void SquadManager::FollowHostOutOfFight(double now) {
    if (!m_fightDroneChecked && HostFightEndedHere(20000.0) && now - m_hostFightEndMs > 3000.0 && EngineBridge::Get().WorldSettled()) {
        m_fightDroneChecked = true;
        RemoveScoreDrone();
    }
    if (!HostFightEndedHere(20000.0) || m_fightReturnTries >= 5 || now < m_fightReturnTryMs) return;
    EngineBridge& eb = EngineBridge::Get();
    const TransformSample* s = m_remote[0].Newest();
    APawn* me = eb.PlayerPawn();
    if (!s || RemoteAgeMs(0) > 500.0 || !me || !eb.IsLiveObject(me) || !eb.WorldSettled()) return;
    const FVector want(s->pos[0], s->pos[1], s->pos[2] + 10.0f);
    const float off = (want - eb.Location(me)).Size();
    if (off < 3000.0f) return;                        // not done yet: the host may still be in the arena, as we are
    m_fightReturnTryMs = now + 500.0;
    ++m_fightReturnTries;
    uint32_t& flags = Field<uint32_t>(me, Actor_Flags260);
    const uint32_t both = Actor_bCollideWorld | Actor_bCollideActors, keep = flags & both;
    flags &= ~Actor_bCollideWorld;
    Parms::SetLocation loc{ { want.X, want.Y, want.Z }, 0, 0 };
    eb.Call(me, "SetLocation", "Actor", &loc);
    if (!loc.ReturnValue) {                           // the host's body stands there
        flags &= ~both;
        eb.Call(me, "SetLocation", "Actor", &loc);
    }
    flags = (flags & ~both) | keep;
    char line[200];
    snprintf(line, sizeof(line), "SquadManager: the host left the fight on this map; our %s was %.0f units away, moved to the host at (%.0f, %.0f, %.0f): %s",
             eb.NameWithNumber(me).c_str(), off, want.X, want.Y, want.Z, loc.ReturnValue ? "OK" : "SetLocation refused");
    Log(line);
}

bool SquadManager::PawnSection() {
    EngineBridge& eb = EngineBridge::Get();
    const double now = EngineBridge::NowMs();
    if (m_pawnSectionEpoch == eb.WorldEpoch() && now - m_pawnSectionMs < 500.0) return m_pawnSection;
    m_pawnSectionEpoch = eb.WorldEpoch();
    m_pawnSectionMs = now;
    bool on = eb.InMission();
    // v0.21.177 (E4099-1): in a hub too while the host fights there (4 s: the host's pawn swap is over)
    if (!on && eb.InGame() && eb.WorldSettled() && (!WalkBodies::IsBodyMap(eb.MapName()) || HostFightsHere(4000.0)) && Lower(eb.MapName()) != "entrymenu")
        for (int i = 1; i <= kSquadmateCount && !on; ++i) on = FindCompanion(static_cast<SquadmateID>(i)) != nullptr;
    if (on != m_pawnSection && !eb.InMission())
        Log(std::string("SquadManager: ") + (on ? "squadmates are pawns on " + eb.MapName() + " (a non-combat section): co-op players control theirs here"
                                                : "no squadmate pawns here now"));
    m_pawnSection = on;
    return on;
}

APawn* SquadManager::PawnForSlot(uint8_t slot) {
    EngineBridge& eb = EngineBridge::Get();
    if (slot == 0) {
        if (NetManager::Get().IsHost() || !NetManager::Get().IsActive()) return eb.PlayerPawn();
        if (WalkBodies::Get().MissionWalk()) return nullptr;          // v0.21.251: our Shepard is us; the host's is a walk body
        return m_possessed ? m_originalShepard : eb.PlayerPawn();   // client: puppet of the host's Shepard
    }
    if (slot == NetManager::Get().MySlot() && NetManager::Get().IsClient()) return m_possessed;
    return FindCompanion(m_claims[slot]);
}

// v0.21.89 (me3-qa 003132/003134): while the host mans Menae's bridge gun its PlayerPawn is the SFXVehicle_MountedGun, whose
// health reads are refused (-1) and whose BioPawn flags aren't there, so the vitals said "down, 0 health" and every client
// showed "Shepard has died" for the whole gun section. Vitals and the down check use the gun's Driver (Shepard) instead.
APawn* SquadManager::HostShepardBody() {
    EngineBridge& eb = EngineBridge::Get();
    APawn* p = eb.PlayerPawn();
    if (!p || eb.IsA(p, "BioPawn")) return p;
    if (!eb.IsA(p, "Vehicle")) return nullptr;
    APawn* d = Field<APawn*>(p, Vehicle_Driver);
    return d && eb.IsLiveObject(d) && eb.IsA(d, "BioPawn") ? d : nullptr;
}

void SquadManager::RefreshAvailable() {
    EngineBridge& eb = EngineBridge::Get();
    std::vector<SquadmateID> out;
    const bool pawns = PawnSection();             // v0.18.15 (L6.4): a non-combat section's squadmate pawns too
    if (pawns) {
        for (APawn* p : m_pawns) {
            SquadmateID id = IdentifySquadmate(p);
            // v0.13.0 (stage 9 §2): a temporary squadmate (Anderson) is offered only while it is visible.
            const SquadmateInfo* info = GetSquadmateInfo(id);
            // v0.21.173: photo mode (14) can hide the squad; that isn't the story taking Anderson away
            if (info && info->temporary && (Field<uint32_t>(p, Actor_Flags25C) & Actor_bHidden) && eb.CurrentGameMode() != 14) continue;
            if (id != SquadmateID::None && std::find(out.begin(), out.end(), id) == out.end()) out.push_back(id);
        }
    } else if (UObject* save = eb.CurrentSaveGame()) {
        auto& recs = Field<TArray<uint8_t>>(save, SaveGame_HenchmanRecords);
        if (recs.Data && recs.Count > 0 && recs.Count <= 16) {
            for (int i = 0; i < recs.Count; ++i) {
                FNameRaw tag = Field<FNameRaw>(recs.Data + i * HenchmanRecord_Stride, HenchmanRecord_Tag);
                SquadmateID id = SquadmateFromTag(eb.FNameToString(tag));
                const SquadmateInfo* info = GetSquadmateInfo(id);
                if (info && info->temporary) continue;   // v0.10.3: Anderson's record outlives the prologue
                if (id != SquadmateID::None && std::find(out.begin(), out.end(), id) == out.end()) out.push_back(id);
            }
        }
    }
    std::sort(out.begin(), out.end());
    if (out != m_available) { m_available = out; m_rosterDirty = true; }
    if (pawns != m_hostInMission) { m_hostInMission = pawns; m_rosterDirty = true; }
}

// ---------------------------------------------------------------------------
// AI control for puppets
// ---------------------------------------------------------------------------
bool SquadManager::BlockHostOrder(APawn* ordered, const char* orderEvent) {
    if (!ordered || !NetManager::Get().IsHost()) return false;
    for (uint8_t s = 1; s < kMaxPlayers; ++s) {
        if (m_claims[s] == SquadmateID::None || !NetManager::Get().IsSlotReady(s)) continue;
        if (FindCompanion(m_claims[s]) != ordered) continue;
        const SquadmateInfo* info = GetSquadmateInfo(m_claims[s]);
        Log("SquadManager: blocked a host order for Player " + std::to_string(s + 1) + "'s " +
            (info ? info->name : "squadmate") + " (" + (orderEvent ? orderEvent : "?") + ")");
        return true;
    }
    return false;
}

// v0.21.211 (me3-qa 004397, 004402: the host's copy of a player's squadmate crouched for 6 to 72 s beside its standing player):
// SFXAI_Henchman's Idle state checks every 0.5 s whether the henchman stands in the player's line of fire and then crouches it
// (CheckPlayerLineOfFire, SFXGame.txt 97517; CheckLineOfFireClear stands it up). Timers run on with the AI off. A player's copy crouches when
// its player does, so both are stopped on it; Idle.BeginState (97892) sets the first again, hence a look every second.
void SquadManager::StopLineOfFireCrouch(APawn* pawn) {
    const double now = EngineBridge::NowMs();
    double& next = m_lineOfFireMs[pawn];
    if (now < next) return;
    next = now + 1000.0;
    EngineBridge& eb = EngineBridge::Get();
    AController* ctrl = eb.ControllerOf(pawn);
    if (!ctrl || !eb.IsA(ctrl, "SFXAI_Henchman")) return;
    static FNameRaw s_check{}, s_clear{};
    static bool s_have = false;
    if (!s_have) s_have = eb.FindName("CheckPlayerLineOfFire", s_check) && eb.FindName("CheckLineOfFireClear", s_clear);
    if (!s_have) return;
    for (const FNameRaw& n : { s_check, s_clear }) {
        Parms::IsTimerActive on{};
        on.inTimerFunc = n;
        if (!eb.Call(ctrl, "IsTimerActive", "Actor", &on) || !on.ReturnValue) continue;
        Parms::ClearTimer ct{ n, nullptr };
        const bool ok = eb.Call(ctrl, "ClearTimer", "Actor", &ct);
        m_lineOfFireOff.insert(pawn);
        if (m_lineOfFireLogs++ < 20) Log("SquadManager: " + eb.NameWithNumber(pawn) + " is a player's: its AI's " + (n.Index == s_check.Index ? "CheckPlayerLineOfFire" : "CheckLineOfFireClear") + " timer stopped: " + (ok ? "OK" : "FAILED"));
    }
}

void SquadManager::ResumeLineOfFireCrouch(APawn* pawn) {   // back to its AI
    m_lineOfFireMs.erase(pawn);
    if (!m_lineOfFireOff.erase(pawn)) return;
    EngineBridge& eb = EngineBridge::Get();
    AController* ctrl = eb.ControllerOf(pawn);
    if (!ctrl || !eb.IsA(ctrl, "SFXAI_Henchman")) return;
    FNameRaw idle{}, n{};
    if (!eb.FindName("Idle", idle) || !eb.FindName("CheckPlayerLineOfFire", n)) return;
    Parms::IsInState st{ idle, 1u, 0u };
    if (!eb.Call(ctrl, "IsInState", "Object", &st) || !st.ReturnValue) return;   // else Idle's own BeginState sets it
    Parms::SetTimer t{ 0.5f, 1u, n, nullptr };
    const bool ok = eb.Call(ctrl, "SetTimer", "Actor", &t);
    if (m_lineOfFireLogs++ < 20) Log("SquadManager: " + eb.NameWithNumber(pawn) + " is its AI's again: its CheckPlayerLineOfFire timer runs again: " + (ok ? "OK" : "FAILED"));
}

void SquadManager::SetPuppetAI(APawn* pawn, bool puppet) {
    if (!pawn) return;
    EngineBridge& eb = EngineBridge::Get();
    if (puppet) {
        if (m_puppetsWithAIDisabled.insert(pawn).second) {
            bool ok = eb.SetAIEnabled(pawn, false);
            LogDebug("SquadManager: AI " + std::string(ok ? "disabled" : "not disableable") + " on " + eb.NameWithNumber(pawn));
        }
        StopLineOfFireCrouch(pawn);
    } else if (m_puppetsWithAIDisabled.erase(pawn)) {
        eb.SetAIEnabled(pawn, true);
        ResumeLineOfFireCrouch(pawn);
    }
}

// The client's own Shepard mirrors the host's Shepard by teleporting along the host's path.
// With actor collision on, every teleport touches the client's trigger volumes and runs Kismet
// the host never ran (stage 2: the client got the squad-selection/mission-launch flow on the
// Normandy). The host owns triggers, streaming and doors, so the puppet must not touch any.
void SquadManager::SetHostShepardPuppet(APawn* pawn) {
    if (pawn == m_hostShepardPuppet) return;
    EngineBridge& eb = EngineBridge::Get();
    APawn* old = m_hostShepardPuppet;
    m_hostShepardPuppet = nullptr;
    if (old && std::find(m_pawns.begin(), m_pawns.end(), old) != m_pawns.end() && !eb.IsPendingKill(old)) {
        Parms::SetCollision sc{ m_puppetHadCollide ? 1u : 0u, m_puppetHadBlock ? 1u : 0u, 0u };
        eb.Call(old, "SetCollision", "Actor", &sc);
        Log("SquadManager: restored collision on " + eb.NameWithNumber(old));
    }
    if (!pawn) return;
    m_puppetHadCollide = (Field<uint32_t>(pawn, Actor_Flags260) & Actor_bCollideActors) != 0;
    m_puppetHadBlock = (Field<uint32_t>(pawn, Actor_Flags264) & Actor_bBlockActors) != 0;
    Parms::SetCollision sc{ 0u, 0u, 0u };
    const bool ok = eb.Call(pawn, "SetCollision", "Actor", &sc);
    m_hostShepardPuppet = pawn;
    Log("SquadManager: " + eb.NameWithNumber(pawn) + " mirrors the host's Shepard; actor collision " +
        (ok ? "off (no local trigger touches)" : "could NOT be turned off"));
}

// ---------------------------------------------------------------------------
// Tick
// ---------------------------------------------------------------------------
// ---------------------------------------------------------------------------
// v0.18.6 (WORKLIST_2026-10-21 T3): animation state after scenes
// ---------------------------------------------------------------------------
static UObject* GesturesModuleOf(EngineBridge& eb, APawn* pawn) {
    auto& mods = Field<TArray<UObject*>>(pawn, Actor_Modules);
    for (int i = 0; mods.Data && i < std::min(mods.Count, 32); ++i)
        if (mods.Data[i] && eb.IsLiveObject(mods.Data[i]) && eb.IsA(mods.Data[i], "SFXModule_Gestures")) return mods.Data[i];
    return nullptr;
}

std::string SquadManager::AnimState(APawn* pawn, bool* inMatinee) {
    EngineBridge& eb = EngineBridge::Get();
    if (inMatinee) *inMatinee = false;
    if (!pawn || !eb.IsLiveObject(pawn) || eb.IsPendingKill(pawn)) return "gone";
    std::string out;
    UObject* mesh = Field<UObject*>(pawn, Pawn_Mesh);
    if (mesh && eb.IsLiveObject(mesh)) {
        UObject* tree = Field<UObject*>(mesh, SkelComp_AnimTreeTemplate);
        auto& sets = Field<TArray<UObject*>>(mesh, SkelComp_AnimSets);
        std::string names;
        for (int i = 0; sets.Data && i < std::min(sets.Count, 4); ++i) names += (names.empty() ? "" : ", ") + (sets.Data[i] ? eb.NameWithNumber(sets.Data[i]) : std::string("None"));
        out = "tree " + (tree ? eb.NameWithNumber(tree) : std::string("None")) + ", " + std::to_string(sets.Data ? sets.Count : 0) + " anim sets" +
              (names.empty() ? "" : " (" + names + (sets.Count > 4 ? ", ..." : "") + ")");
    } else {
        out = "no mesh";
    }
    if (UObject* g = GesturesModuleOf(eb, pawn)) {
        const bool m = (Field<uint32_t>(g, GesturesModule_Flags174) & GesturesModule_bInMatinee) != 0;
        if (inMatinee) *inMatinee = m;
        out += std::string(", matinee anim control ") + (m ? "ON" : "off") + " (" + std::to_string(Field<TArray<UObject*>>(g, GesturesModule_BackupAnimSets).Count) + " sets kept)";
    } else {
        out += ", no gestures module";
    }
    UObject* holder = CutsceneWatch::Get().PlayingHolding(pawn);
    char tail[96];
    snprintf(tail, sizeof(tail), ", custom action %d, physics %u", eb.IsA(pawn, "BioPawn") ? Field<int32_t>(pawn, BioPawn_CurrentCustomAction) : -1,
             static_cast<unsigned>(Field<uint8_t>(pawn, Actor_Physics)));
    // v0.18.28 (A2): a loop says so (it is never a lend; it lets go of a player's squadmate)
    const bool loops = holder && (Field<uint32_t>(holder, Interp_Flags) & Interp_bLooping) != 0;
    out += tail + std::string(", ") + (holder ? "played by " + eb.FullPath(holder, 6) + (loops ? " (looping)" : "") : std::string("no matinee plays on it"));
    return out;
}

bool SquadManager::ResetMatineeAnims(APawn* pawn, std::string& how) {
    EngineBridge& eb = EngineBridge::Get();
    Parms::FinishAnimControl f{ nullptr };
    const bool called = eb.IsA(pawn, "BioPawn") && eb.Call(pawn, "FinishAnimControl", "BioPawn", &f);
    bool still = false;
    AnimState(pawn, &still);
    how = !called ? "FinishAnimControl not called" : still ? "FinishAnimControl called, control still ON" : "FinishAnimControl: its own anim sets are back";
    return called && !still;
}

// v0.18.15 (WORKLIST_2026-10-25 L4.1, T-poses on other screens: the other player's Liara kept "matinee anim control ON (2 sets
// kept)" through four release/claim rounds, James "... no matinee plays on it"): every 0.5 s, any squadmate or Shepard pawn
// under a matinee's anim control with no matinee playing on it for 1.5 s gets its own anim sets back (FinishAnimControl),
// on every screen and whoever drives it. AnimCheckTick only looked at fixed moments after a claim or a scene.
void SquadManager::MatineeLeftoverTick(double now) {
    if (now < m_leftoverNextMs) return;
    m_leftoverNextMs = now + 500.0;
    EngineBridge& eb = EngineBridge::Get();
    std::unordered_map<APawn*, double> keep;
    for (APawn* p : m_pawns) {
        if (!p || eb.IsPendingKill(p) || !(eb.IsA(p, "SFXPawn_Henchman") || eb.IsA(p, "SFXPawn_Player"))) continue;
        UObject* g = GesturesModuleOf(eb, p);
        if (!g || !(Field<uint32_t>(g, GesturesModule_Flags174) & GesturesModule_bInMatinee)) continue;
        if (CutsceneWatch::Get().PlayingHolding(p)) continue;
        auto it = m_leftoverSince.find(p);
        const double since = it != m_leftoverSince.end() ? it->second : now;
        if (now - since < 1500.0) { keep.emplace(p, since); continue; }
        std::string how;
        ResetMatineeAnims(p, how);
        if (m_leftoverLogs++ < 40)
            Log("SquadManager: " + eb.NameWithNumber(p) + " was under a matinee's anim control with no matinee playing on it for 1.5 s: " + how);
        keep.emplace(p, now + 3500.0);   // not again for 5 s if the reset didn't take
    }
    m_leftoverSince.swap(keep);
}

// v0.18.28 (WORKLIST_2026-10-27 A2, 000394: Liara claimed in the cover tutorial stayed on the tutorial's Liara_Right_Route loop:
// "Controlling Liara T'Soni." but speed 0 after a 25 s walk, while the lend check skipped the loop as "not playing this pawn"):
// a looping matinee with no cinematic camera is never a lend, so on every screen it lets go of a squadmate its player
// controls (ours on a client, the host's puppets of its players); its anim control ends and the player walks it.
void SquadManager::LoopHoldTick(double now) {
    if (now < m_loopNextMs) return;
    m_loopNextMs = now + 500.0;
    EngineBridge& eb = EngineBridge::Get();
    NetManager& net = NetManager::Get();
    std::vector<std::pair<APawn*, uint8_t>> played;
    if (net.IsClient()) {
        if (m_possessed) played.emplace_back(m_possessed, net.MySlot());
    } else {
        for (uint8_t s = 1; s < kMaxPlayers; ++s) {
            if (m_claims[s] == SquadmateID::None || !net.IsSlotReady(s) || m_lend[s].active) continue;
            APawn* p = FindCompanion(m_claims[s]);
            if (p && m_puppetsWithAIDisabled.count(p)) played.emplace_back(p, s);
        }
    }
    for (const auto& pp : played) {
        if (!eb.IsLiveObject(pp.first) || eb.IsPendingKill(pp.first)) continue;
        std::string names;
        const int n = CutsceneWatch::Get().ReleaseFromLoops(pp.first, &names);
        if (n && m_loopLogs++ < 30)
            Log("SquadManager: " + eb.NameWithNumber(pp.first) + " (Player " + std::to_string(pp.second + 1) + "'s) was on " +
                std::to_string(n) + " looping matinee(s) (" + names + "); they let go of it (not a lend: a loop never is), its player walks it");
    }
}

// v0.18.34 (WORKLIST_2026-10-31 H3, 30 Oct: Player 2's Liara T-posed with no weapon after the Liara intro and after the
// turret room, "matinee anim control off" with 5 and 2 anim sets, 12 after a reload). BioPawn.BeginAnimControl copies the
// mesh's AnimSets into SFXModule_Gestures.m_aBackupAnimSets and FinishAnimControl copies them back (SFXGame.txt #11497 and
// FinishAnimControl); a second BeginAnimControl before the first scene ends backs up the scene's sets, so the end of the
// scene leaves only those. The weapon's own sets come from SFXPawn_PlayerParty.SetupWeaponAnimations when a weapon is drawn.
// Every second each squadmate that is a normal combat body (a weapon in hand, no matinee control, no matinee playing on
// it) has its sets kept; a squadmate missing at least half of them (3 or more) out of any scene gets them back by
// BioPawn.AddAnimSet, and after a scene a squadmate with no weapon draws its best one (SFXInventoryManager.SwitchToBestWeapon).
void SquadManager::AnimSnapshotTick(double now) {
    if (now < m_animSnapNextMs) return;
    m_animSnapNextMs = now + 1000.0;
    EngineBridge& eb = EngineBridge::Get();
    const uint64_t epoch = eb.WorldEpoch();
    for (auto it = m_animSnapshots.begin(); it != m_animSnapshots.end();)
        it = (it->second.epoch != epoch || !IsLivePawn(it->first)) ? m_animSnapshots.erase(it) : std::next(it);
    for (APawn* p : m_pawns) {
        if (!p || eb.IsPendingKill(p) || !eb.IsA(p, "SFXPawn_Henchman") || eb.IsDownOrDead(p)) continue;
        bool inMatinee = false;
        AnimState(p, &inMatinee);
        if (inMatinee || CutsceneWatch::Get().PlayingHolding(p)) continue;
        UObject* mesh = Field<UObject*>(p, Pawn_Mesh);
        if (!mesh || !eb.IsLiveObject(mesh)) continue;
        auto& sets = Field<TArray<UObject*>>(mesh, SkelComp_AnimSets);
        if (!sets.Data || sets.Count <= 0) continue;
        if (Field<UObject*>(p, Pawn_Weapon)) {                         // a normal combat body: keep its sets
            AnimSnapshot& s = m_animSnapshots[p];
            s.epoch = epoch;
            s.sets.assign(sets.Data, sets.Data + std::min(sets.Count, 48));
            continue;
        }
        if (eb.CurrentGameMode() > 0 || m_hostSpecialMode != 0) continue;   // a screen, a turret...: not now
        std::string how;
        // v0.21.2 (WORKLIST_2026-11-10 S8, 9 Nov 20:48 "Liara missing animations for just a few seconds after activating lift": P2's
        // Liara got her 4 base sets back at 20:46:57 out of the lift scene, but her weapon, and with it the weapon's anim sets, only at
        // the 1 s check after control came back, ~6 s later): the squadmate we play or that is lent to us draws its weapon in the same
        // step, in a mission
        const bool ours = p == m_possessed || p == m_lentPuppet;
        if (RepairCombatBody(p, ours && eb.InMission(), how) && m_animRepairLogs++ < 40)
            Log("SquadManager: " + eb.NameWithNumber(p) + " had lost its combat anim sets out of any scene: " + how);
    }
}

// v0.18.53 (3 Nov session D6: a co-op player's Kaidan cast Sentry Turret 7 times in 39 s, each new turret replacing the last
// on the host): a power made for Shepard (Sentry Turret, an extra power here) has a CooldownTime but no HenchmanCooldownTime
// (SFXPower_SentryTurret's defaults: CooldownTime base 5, nothing for henchmen), and SFXPowerCustomAction.GetPowerCooldown
// (SFXGame.txt 323697) returns HenchmanCooldownTime for an SFXPawn_Henchman, so our squadmate's cast had no cooldown. Once a
// second the squadmate we play gets Shepard's cooldown data for each power whose henchman cooldown is empty.
void SquadManager::HenchCooldownTick(double now) {
    if (now < m_henchCooldownNextMs) return;
    m_henchCooldownNextMs = now + 1000.0;
    EngineBridge& eb = EngineBridge::Get();
    APawn* pawn = m_possessed;
    if (!pawn || !eb.IsLiveObject(pawn) || eb.IsPendingKill(pawn) || !eb.IsA(pawn, "SFXPawn_Henchman")) return;
    UObject* pm = Field<UObject*>(pawn, BioPawn_PowerManager);
    if (!pm || !eb.IsLiveObject(pm)) return;
    auto& powers = Field<TArray<UObject*>>(pm, PowerManager_Powers);
    for (int i = 0; powers.Data && i < powers.Count && i < 64; ++i) {
        UObject* pw = powers.Data[i];
        if (!pw || !eb.IsLiveObject(pw) || !eb.IsA(pw, "SFXPowerCustomActionBase")) continue;
        uint8_t* own = reinterpret_cast<uint8_t*>(pw) + PowerAction_CooldownTime;
        uint8_t* hen = reinterpret_cast<uint8_t*>(pw) + PowerAction_HenchmanCooldownTime;
        const float ownCur = *reinterpret_cast<float*>(own + PowerData_CurrentValue);
        const float ownBase = *reinterpret_cast<float*>(own + PowerData_BaseValue);
        float& henCur = *reinterpret_cast<float*>(hen + PowerData_CurrentValue);
        float& henBase = *reinterpret_cast<float*>(hen + PowerData_BaseValue);
        if (henBase > 0.1f || henCur > 0.1f || (ownCur <= 0.1f && ownBase <= 0.1f)) continue;
        memcpy(hen + PowerData_RankBonuses, own + PowerData_RankBonuses, 6 * sizeof(float));
        henBase = ownBase;
        henCur = ownCur > 0.1f ? ownCur : ownBase;
        *(hen + PowerData_Formula) = *(own + PowerData_Formula);
        if (m_henchCooldownLogs++ < 20) {
            char line[200];
            snprintf(line, sizeof(line), "%s's %s had no henchman cooldown (Shepard's power); it now cools down %.1f s (Shepard's: base %.1f)",
                     eb.NameWithNumber(pawn).c_str(), eb.FNameToString(Field<FNameRaw>(pw, PowerAction_PowerName)).c_str(), henCur, ownBase);
            Log(std::string("SquadManager: ") + line);
        }
    }
}

bool SquadManager::RepairCombatBody(APawn* pawn, bool drawWeapon, std::string& how) {
    EngineBridge& eb = EngineBridge::Get();
    how.clear();
    if (!pawn || !eb.IsLiveObject(pawn) || eb.IsPendingKill(pawn) || !eb.IsA(pawn, "SFXPawn_Henchman") || eb.IsDownOrDead(pawn)) return false;
    UObject* mesh = Field<UObject*>(pawn, Pawn_Mesh);
    if (!mesh || !eb.IsLiveObject(mesh)) return false;
    bool did = false;
    auto snap = m_animSnapshots.find(pawn);
    std::vector<UObject*> kept;
    const char* source = "it had kept";
    if (snap != m_animSnapshots.end() && snap->second.epoch == eb.WorldEpoch()) {
        kept = snap->second.sets;
    } else {                                                           // never seen as a combat body here: its archetype's sets
        UObject* arch = Field<UObject*>(pawn, Object_ObjectArchetype);
        UObject* archMesh = arch && eb.IsLiveObject(arch) && eb.IsA(arch, "Pawn") ? Field<UObject*>(arch, Pawn_Mesh) : nullptr;
        if (archMesh && eb.IsLiveObject(archMesh) && eb.IsA(archMesh, "SkeletalMeshComponent")) {
            auto& as = Field<TArray<UObject*>>(archMesh, SkelComp_AnimSets);
            if (as.Data && as.Count > 0) kept.assign(as.Data, as.Data + std::min(as.Count, 48));
        }
        source = "its archetype has";
    }
    if (!kept.empty()) {
        std::vector<UObject*> missing;
        for (UObject* set : kept) {
            if (!set || !eb.IsLiveObject(set) || !eb.IsA(set, "AnimSet")) continue;
            auto& sets = Field<TArray<UObject*>>(mesh, SkelComp_AnimSets);
            bool found = false;
            for (int i = 0; sets.Data && i < sets.Count && !found; ++i) found = sets.Data[i] == set;
            if (!found) missing.push_back(set);
        }
        const size_t need = std::max<size_t>(3, kept.size() / 2);
        if (missing.size() >= need) {
            int added = 0;
            for (UObject* set : missing) {
                Parms::ObjectParm a{ set };
                if (eb.Call(pawn, "AddAnimSet", "BioPawn", &a)) ++added;
            }
            how = std::to_string(added) + " of its " + std::to_string(missing.size()) + " missing anim sets back (" + source + " " +
                  std::to_string(kept.size()) + ")";
            did = added > 0;
        }
    }
    if (drawWeapon && !Field<UObject*>(pawn, Pawn_Weapon)) {
        UObject* inv = Field<UObject*>(pawn, Pawn_InvManager);
        const bool invOk = inv && eb.IsLiveObject(inv) && eb.IsA(inv, "SFXInventoryManager");
        // v0.18.53 (3 Nov session D2: Liara claimed right after the Liara intro had no weapon at all, "SwitchToBestWeapon called,
        // none yet", and T-posed): the intro's Liara carries none on a client. SFXPawn_Henchman.SpawnDefaultWeapons (SFXGame.txt
        // 278965) makes the henchman record's loadout weapons when the inventory holds no SFXWeapon, as the game's own squad does.
        int weapons = 0;
        UClass* weaponBase = eb.FindClass("Weapon");
        for (UObject* item = invOk ? Field<UObject*>(inv, InvManager_InventoryChain) : nullptr; item && weapons < 32;
             item = Field<UObject*>(item, Inventory_Next))
            if (!eb.IsPendingKill(item) && eb.IsA(item, weaponBase)) ++weapons;
        std::string spawned;
        if (invOk && weapons == 0) {
            const bool sp = eb.Call(pawn, "SpawnDefaultWeapons", "SFXPawn_Henchman", nullptr);
            int now = 0;
            for (UObject* item = Field<UObject*>(inv, InvManager_InventoryChain); item && now < 32; item = Field<UObject*>(item, Inventory_Next))
                if (!eb.IsPendingKill(item) && eb.IsA(item, weaponBase)) ++now;
            spawned = std::string("; it carried no weapon: SpawnDefaultWeapons ") + (sp ? "called" : "FAILED") + ", " + std::to_string(now) + " now";
        }
        Parms::BoolParm b{ 0u };
        const bool ok = invOk && eb.Call(inv, "SwitchToBestWeapon", "SFXInventoryManager", &b);
        UObject* w = Field<UObject*>(pawn, Pawn_Weapon);
        // v0.18.84 (6 Nov session, problem 7: after her 62 s story lend at 21:40 Liara had weapons but none in hand, and the 4 s
        // check's SwitchToBestWeapon left her with "none yet"): with no weapon in hand after it, the inventory's first weapon is
        // made current the inventory's own way (InventoryManager.SetCurrentWeapon), and the inventory is named in the line
        std::string carried, direct;
        if (invOk && !w) {
            UObject* first = nullptr;
            int n = 0;
            for (UObject* item = Field<UObject*>(inv, InvManager_InventoryChain); item && n < 32; item = Field<UObject*>(item, Inventory_Next), ++n) {
                if (eb.IsPendingKill(item) || !eb.IsA(item, weaponBase)) continue;
                carried += (carried.empty() ? "" : ", ") + eb.NameWithNumber(item);
                if (!first) first = item;
            }
            if (first) {
                Parms::ObjectParm sw{ first };
                const bool set = eb.Call(inv, "SetCurrentWeapon", "InventoryManager", &sw);
                w = Field<UObject*>(pawn, Pawn_Weapon);
                direct = std::string("; SetCurrentWeapon(") + eb.NameWithNumber(first) + ") " + (set ? "called" : "FAILED");
            }
        }
        how += std::string(how.empty() ? "" : "; ") + "no weapon in hand" + spawned + ": SwitchToBestWeapon " + (ok ? "called" : "FAILED") + direct +
               (w ? ", now " + eb.NameWithNumber(w) : std::string(", none yet (the draw may take a moment)")) +
               (invOk && !carried.empty() ? " [carries " + carried + "]" : std::string());
        did = did || ok;
    }
    return did;
}

void SquadManager::ScheduleAnimCheck(APawn* pawn, const std::string& why) {
    if (!pawn || m_animChecks.size() >= 15) return;
    const double now = EngineBridge::NowMs();
    m_animChecks.push_back(AnimCheck{ pawn, now + 300.0, why, false });      // v0.21.2 (S8): the weapon drawn sooner
    m_animChecks.push_back(AnimCheck{ pawn, now + 1000.0, why, false });
    m_animChecks.push_back(AnimCheck{ pawn, now + 4000.0, why, true });     // our copy of the scene may end later
}

void SquadManager::AnimCheckTick(double now) {
    if (m_animChecks.empty()) return;
    EngineBridge& eb = EngineBridge::Get();
    std::vector<AnimCheck> keep;
    for (const AnimCheck& c : m_animChecks) {
        if (now < c.atMs) { keep.push_back(c); continue; }
        if (!c.pawn || !eb.IsLiveObject(c.pawn) || eb.IsPendingKill(c.pawn)) continue;
        bool inMatinee = false;
        const std::string state = AnimState(c.pawn, &inMatinee);
        const bool held = CutsceneWatch::Get().PlayingHolding(c.pawn) != nullptr;
        std::string fix;
        if (inMatinee && !held && c.last) {
            ResetMatineeAnims(c.pawn, fix);
            fix = "; no matinee plays on it: " + fix;
        } else if (inMatinee && !held) {
            fix = "; still under a matinee's anim control (checked again in 3 s)";
        }
        // v0.18.34 (H3): out of the scene's control but with the scene's few anim sets, or no weapon in hand
        if (!held) {
            AnimState(c.pawn, &inMatinee);
            std::string how;
            if (!inMatinee && RepairCombatBody(c.pawn, true, how)) fix += "; " + how;
        }
        // v0.18.8b (22c M2): who drives this copy
        const char* drive = c.pawn == m_possessed ? "we control it" : m_puppetsWithAIDisabled.count(c.pawn) ? "a puppet of its player (AI off)"
                          : c.pawn == m_lentPuppet ? "follows the host's copy (lent)" : "its own AI";
        // v0.18.21 (S1): the squadmate we play left interpolating by a scene: walking again at the 1 s check
        if (c.pawn == m_possessed && !held && !c.last) FixLeftoverPhysics(c.pawn, c.why);
        if (c.pawn == m_possessed) fix += "; our input: " + InputLocks();
        if (c.last || inMatinee) Log("SquadManager: animations of " + eb.NameWithNumber(c.pawn) + " " + c.why + ": " + state + "; " + drive + fix);
    }
    m_animChecks.swap(keep);
}

void SquadManager::LevelUpWatch(double now) {
    if (now - m_levelCheckMs < 1000.0) return;
    m_levelCheckMs = now;
    EngineBridge& eb = EngineBridge::Get();
    APawn* me = eb.PlayerPawn();
    if (!me || !eb.IsLiveObject(me) || !eb.IsA(me, "SFXPawn_PlayerParty") || !eb.WorldSettled()) return;
    const int level = Field<int32_t>(me, PlayerParty_CharacterLevel);
    if (level <= 0 || level > 100) return;
    if (m_levelEpoch != eb.WorldEpoch()) { m_levelEpoch = eb.WorldEpoch(); m_seenLevel = level; return; }   // a load sets it, no level up
    if (level > m_seenLevel && m_seenLevel > 0 && NetManager::Get().ConnectedClientCount() > 0) {
        Log("SquadManager: the squad reached level " + std::to_string(level) + " (was " + std::to_string(m_seenLevel) + "); told the co-op players");
        CoopHud::Get().SendChat("[co-op] Level up! The squad is level " + std::to_string(level) + ". Your squadmate's new points are in the squad menu (K).");
    }
    m_seenLevel = level;
}

// v0.18.21 (WORKLIST_2026-10-27 S1, 26 Oct session: after the turret room, the tram and the talk before the Eva chase the
// clients could aim and shoot but not walk; every such hand-back's 4 s line said "physics 7" (PHYS_Interpolating) with no
// matinee playing on the pawn). Our copy of a scene's matinee let go of the pawn without putting its physics back, so the
// engine moved it only along a matinee track that no longer runs. Releasing and re-claiming kept the physics.
std::string SquadManager::InputLocks() {
    EngineBridge& eb = EngineBridge::Get();
    UObject* pc = eb.PC();
    if (!pc || !eb.IsLiveObject(pc)) return "no player controller";
    const uint32_t f = Field<uint32_t>(pc, PC_Flags77C);
    char b[128];
    snprintf(b, sizeof(b), "move ignored %u, look ignored %u, cinematic mode %s%s%s", Field<uint8_t>(pc, PC_bIgnoreMoveInput),
             Field<uint8_t>(pc, PC_bIgnoreLookInput), (f & PC_bCinematicMode) ? "ON" : "off",
             (f & PC_bCinemaDisableInputMove) ? " (no move)" : "", (f & PC_bCinemaDisableInputLook) ? " (no look)" : "");
    return b;
}

bool SquadManager::FixLeftoverPhysics(APawn* pawn, const std::string& when) {
    EngineBridge& eb = EngineBridge::Get();
    if (!pawn || !eb.IsLiveObject(pawn) || eb.IsPendingKill(pawn) || eb.IsDownOrDead(pawn)) return false;
    const uint8_t phys = Field<uint8_t>(pawn, Actor_Physics);
    if (phys != PHYS_Interpolating && phys != PHYS_None) return false;
    if (eb.CurrentGameMode() > 0 || m_hostSpecialMode != 0) return false;                // a screen, a turret, a vehicle...
    if (CutsceneWatch::Get().PlayingHolding(pawn)) return false;                         // a matinee here still moves it
    if (eb.IsA(pawn, "BioPawn") && Field<int32_t>(pawn, BioPawn_CurrentCustomAction) != 0) return false;   // a climb, a mantle...
    bool inMatinee = false;
    AnimState(pawn, &inMatinee);
    std::string how;
    if (inMatinee) ResetMatineeAnims(pawn, how);
    const uint32_t flags = Field<uint32_t>(pawn, Actor_Flags260);
    const bool world = (flags & Actor_bCollideWorld) != 0;
    if (!world) Field<uint32_t>(pawn, Actor_Flags260) = flags | Actor_bCollideWorld;   // a matinee move turns it off
    Parms::SetPhysics ph{ PHYS_Walking, {} };                                          // physWalking falls by itself with no floor
    eb.Call(pawn, "SetPhysics", "Actor", &ph);
    const uint8_t after = Field<uint8_t>(pawn, Actor_Physics);
    if (m_physLogs++ < 60)
        Log("SquadManager: physics of our " + eb.NameWithNumber(pawn) + " was " + std::to_string(phys) + " " + when +
            " with no matinee playing on it; set walking (now " + std::to_string(after) + ")" + (world ? "" : ", world collision back on") +
            (how.empty() ? "" : "; " + how) + "; actor collision " + ((flags & Actor_bCollideActors) ? "on" : "OFF") + "; our input: " + InputLocks());
    return after != phys;
}

// v0.18.106 (WORKLIST_2026-11-10 S2: on 9 Nov from 21:35:21 Player 2's Garrus stayed in PHYS_Falling at speed 0-9 for over a
// minute, "never touches ground and cannot perform any action"; the release and re-claim at 21:36:25-27, a fresh Possess, made
// it walk at once, so a floor was there and only the physics state was stuck): a squadmate we play that has been falling for
// 2 s without moving (speed under 25, under 10 units moved, no custom action, no screen, no matinee on it) is set walking;
// physWalking falls again by itself where there is no floor. At most once every 5 s.
void SquadManager::FallStuckWatch(APawn* me, double now) {
    EngineBridge& eb = EngineBridge::Get();
    if (!me || !eb.IsLiveObject(me) || eb.IsDownOrDead(me) || eb.CurrentGameMode() > 0 || m_hostSpecialMode != 0 ||
        CutsceneWatch::Get().PlayingHolding(me) || (eb.IsA(me, "BioPawn") && Field<int32_t>(me, BioPawn_CurrentCustomAction) != 0)) {
        m_fallStuckSinceMs = 0;
        return;
    }
    const FVector v = eb.Velocity(me), l = eb.Location(me);
    const float speed = std::sqrt(v.X * v.X + v.Y * v.Y + v.Z * v.Z);
    const float dx = l.X - m_fallLoc.X, dy = l.Y - m_fallLoc.Y, dz = l.Z - m_fallLoc.Z;
    const bool still = speed < 25.0f && std::sqrt(dx * dx + dy * dy + dz * dz) < 10.0f;
    m_fallLoc = l;
    if (!still) { m_fallStuckSinceMs = 0; return; }
    if (m_fallStuckSinceMs == 0) { m_fallStuckSinceMs = now; return; }
    if (now - m_fallStuckSinceMs < 2000.0 || now - m_fallFixMs < 5000.0) return;
    m_fallFixMs = now;
    UObject* base = Field<UObject*>(me, Actor_Base);
    Parms::SetPhysics ph{ PHYS_Walking, {} };
    eb.Call(me, "SetPhysics", "Actor", &ph);
    const uint8_t after = Field<uint8_t>(me, Actor_Physics);
    if (m_fallLogs++ < 20) {
        char buf[96];
        snprintf(buf, sizeof(buf), " at (%.0f, %.0f, %.0f), speed %.1f", l.X, l.Y, l.Z, speed);
        Log("SquadManager: our " + eb.NameWithNumber(me) + " was falling without moving for " +
            std::to_string(static_cast<int>((now - m_fallStuckSinceMs) / 1000.0)) + " s" + buf + ", base " +
            (base ? eb.NameWithNumber(base) : std::string("none")) + "; set walking (now " + std::to_string(after) + ")");
    }
}

// v0.21.92 (me3-qa 003178, Tuchanka's city on v0.21.90): after its player fell into a lower street and teleported 2900 units
// (tpnear), the host's copy of the client's Garrus stopped at one spot on the way (-29729,-277) for the rest of the run and
// sank 10 units every 0.5 s while PuppetFallWatch set it walking; DIVERGE 2885 apart, never converged. Its X/Y never moved, so
// SetLocation (FarMoveActor, which fits the cylinder at the new spot with world collision) was refused every frame, and nothing
// looked at the result. A copy refused for 1 s while more than 100 units off is moved there once with world collision off for
// the move (its player stands there on its own screen); world collision is back right after, then it walks or falls from there.
void SquadManager::PuppetMoveRefused(uint8_t slot, APawn* pawn, const FVector& want, bool moved, double now) {
    if (slot >= kMaxPlayers) return;
    EngineBridge& eb = EngineBridge::Get();
    double& since = m_moveRefusedSinceMs[slot];
    const FVector at = eb.Location(pawn);
    const float off = (want - at).Size();
    if (moved || off < 100.0f) { since = 0; return; }
    if (since == 0) { since = now; return; }
    if (now - since < 1000.0) return;
    const double held = now - since;
    since = 0;
    uint32_t& flags = Field<uint32_t>(pawn, Actor_Flags260);
    const uint32_t before = flags;
    flags &= ~Actor_bCollideWorld;
    Parms::SetLocation loc{ { want.X, want.Y, want.Z }, 0, 0 };
    eb.Call(pawn, "SetLocation", "Actor", &loc);
    // v0.21.94 (me3-qa 003185: the client tpnear'd to the PathNode the host's own Shepard stood on, and the copy stopped on the floor
    // 3030 units short for 2.5 min): the spot can be taken by another pawn; actor collision off for a second try
    bool actorsOff = false;
    if (!loc.ReturnValue && (before & Actor_bCollideActors)) {
        actorsOff = true;
        flags &= ~Actor_bCollideActors;
        loc.ReturnValue = 0;
        eb.Call(pawn, "SetLocation", "Actor", &loc);
    }
    flags = (flags & ~(Actor_bCollideWorld | Actor_bCollideActors)) | (before & (Actor_bCollideWorld | Actor_bCollideActors));
    if (loc.ReturnValue) {
        Parms::SetPhysics ph{ PHYS_Falling, {} };
        eb.Call(pawn, "SetPhysics", "Actor", &ph);
    }
    if (m_moveRefusedLogs++ < 30) {
        char buf[300];
        snprintf(buf, sizeof(buf), " was refused its player's position for %.1f s at (%.0f, %.0f, %.0f), %.0f units from (%.0f, %.0f, %.0f) "
                 "(actor collision %s); moved there with world%s collision off for the move: %s", held / 1000.0, at.X, at.Y, at.Z, off,
                 want.X, want.Y, want.Z, (before & Actor_bCollideActors) ? "on" : "off", actorsOff ? " and then actor" : "",
                 loc.ReturnValue ? "OK, falling from there" : "still REFUSED");
        Log("SquadManager: Player " + std::to_string(slot + 1) + "'s " + eb.NameWithNumber(pawn) + buf);
    }
}

// v0.21.206 (me3-qa 004359, the crawl tunnel under the Normandy's CIC, BioD_Cit004_220CIC): SFXSeqAct_ToggleCrouch crouches Shepard on
// both screens, but once the client took its Liara back its copy of Shepard stood up again (StateNet: crouch host 1, client 0, for 42 s).
// The pose stayed low (the op's own anim node), the collision didn't: 33 units higher than the host's, its spots in the tunnel were refused
// and the copy hung 159 and 169 units behind. Crouched without InCover now means "crouches outside cover"; the copy is made to crouch the
// game's way (BioPawn.SetCrouchStateInstantly, native 0xA93980: only if bCanCrouch; it stands up only where there is room, and the walking
// physics tries again while bWantsToCrouch is off).
// v0.21.209 (me3-qa 004379: in low cover the player's crouch is 1, its copy's 0 with its centre 33 to 34 units higher, also on the host, whose
// enemies shoot at that body): EnterCoverAt sets the cover, not the crouch. The game's rule (SFXGame.txt 149600, 149618): crouched in low
// cover unless the cover action is PopUp. The copy's own cover decides, so its body matches the pose it shows.
void SquadManager::PuppetCrouch(uint8_t slot, APawn* pawn, uint16_t flags, double now) {
    if (slot >= kMaxPlayers) return;
    EngineBridge& eb = EngineBridge::Get();
    const bool free = !(flags & (MovementFlags::Traversing | MovementFlags::Downed | MovementFlags::Dead));
    const bool inCover = (flags & MovementFlags::InCover) != 0;
    const bool lowCover = free && inCover && (flags & MovementFlags::Crouched) && eb.IsA(pawn, "BioPawn") && Field<UObject*>(pawn, BioPawn_CurrentLink) &&
                          Field<uint8_t>(pawn, BioPawn_CoverType) == CoverType_MidLevel;
    const bool wants = (free && !inCover && (flags & MovementFlags::Crouched)) || (lowCover && Field<uint8_t>(pawn, BioPawn_CoverAction) != CoverAction_PopUp);
    const bool crouched = (Field<uint32_t>(pawn, Pawn_Flags574) & Pawn_bIsCrouched) != 0;
    if (!wants) {
        m_crouchWantMs[slot] = 0;
        // v0.21.211 (me3-qa 004397): the host's copy crouched for 72 s beside its standing player, by something other than us (no line of
        // ours). Its player stands outside cover for 1 s: it stands up too, tried once a second. Not in a power, custom action or matinee.
        const bool stray = crouched && free && !inCover && m_crouchedCopy[slot] != pawn && eb.IsA(pawn, "BioPawn") && !eb.IsDownOrDead(pawn) &&
                           Field<int32_t>(pawn, BioPawn_CurrentCustomAction) == 0 && !PowerCastFx::Get().CastingOn(pawn) && !CutsceneWatch::Get().PlayingHolding(pawn);
        if (!stray) m_strayCrouchMs[slot] = 0;
        else if (m_strayCrouchMs[slot] <= 0) m_strayCrouchMs[slot] = now;
        else if (now - m_strayCrouchMs[slot] >= 1000.0) {
            m_strayCrouchMs[slot] = now;
            const uint32_t before = Field<uint32_t>(pawn, Pawn_Flags574);
            Parms::BoolParm stand{ 0u };
            eb.Call(pawn, "ShouldCrouch", "Pawn", &stand);
            eb.Call(pawn, "SetCrouchStateInstantly", "BioPawn", &stand);
            if (m_strayCrouchLogs++ < 30) {
                const FVector at = eb.Location(pawn);
                char line[260];
                snprintf(line, sizeof(line), "SquadManager: Player %d's %s crouched and its player stands (not crouched by us; pawn flags 0x%X, cover type %d, physics %d); stood up: %s, at (%.0f, %.0f, %.0f)",
                         slot + 1, eb.NameWithNumber(pawn).c_str(), before, Field<uint8_t>(pawn, BioPawn_CoverType), Field<uint8_t>(pawn, Actor_Physics),
                         (Field<uint32_t>(pawn, Pawn_Flags574) & Pawn_bIsCrouched) ? "no room yet" : "OK", at.X, at.Y, at.Z);
                Log(line);
            }
        }
        if (!m_crouchedCopy[slot]) return;
        const bool ours = m_crouchedCopy[slot] == pawn;
        m_crouchedCopy[slot] = nullptr;
        if (!ours || !crouched || !eb.IsA(pawn, "BioPawn")) return;
        Parms::BoolParm up{ 0u };
        eb.Call(pawn, "ShouldCrouch", "Pawn", &up);
        eb.Call(pawn, "SetCrouchStateInstantly", "BioPawn", &up);
        if ((inCover ? m_coverCrouchLogs : m_crouchLogs)++ < 30) Log("SquadManager: Player " + std::to_string(slot + 1) + "'s " + eb.NameWithNumber(pawn) +
                                     (lowCover ? " stands up to shoot from low cover" : " stands up with its player") +
                                     ((Field<uint32_t>(pawn, Pawn_Flags574) & Pawn_bIsCrouched) ? " (no room yet, the game tries again)" : ""));
        return;
    }
    m_strayCrouchMs[slot] = 0;
    if (m_crouchWantMs[slot] <= 0) m_crouchWantMs[slot] = now;
    // 300 ms: a player who leaves cover or ends a roll is still crouched for a moment
    if (crouched || now - m_crouchWantMs[slot] < 300.0 || now - m_crouchTryMs[slot] < 250.0) return;
    if (!eb.IsA(pawn, "BioPawn") || eb.IsDownOrDead(pawn) || PowerCastFx::Get().CastingOn(pawn)) return;
    m_crouchTryMs[slot] = now;
    Parms::BoolParm down{ 1u };
    eb.Call(pawn, "ShouldCrouch", "Pawn", &down);
    eb.Call(pawn, "SetCrouchStateInstantly", "BioPawn", &down);
    m_crouchedCopy[slot] = pawn;
    if (lowCover) {
        if (m_coverCrouchLogs++ < 30) Log("SquadManager: Player " + std::to_string(slot + 1) + "'s " + eb.NameWithNumber(pawn) + " crouches in low cover: " +
                                          ((Field<uint32_t>(pawn, Pawn_Flags574) & Pawn_bIsCrouched) ? "OK" : "REFUSED"));
    } else if (m_crouchLogs++ < 30) {
        const FVector at = eb.Location(pawn);
        char line[200];
        snprintf(line, sizeof(line), "SquadManager: Player %d's %s stood while its player crouches outside cover; crouched too: %s, at (%.0f, %.0f, %.0f)", slot + 1,
                 eb.NameWithNumber(pawn).c_str(), (Field<uint32_t>(pawn, Pawn_Flags574) & Pawn_bIsCrouched) ? "OK" : "REFUSED", at.X, at.Y, at.Z);
        Log(line);
    }
}

void SquadManager::PuppetFallWatch(uint8_t slot, APawn* pawn, float senderVz, double now) {
    EngineBridge& eb = EngineBridge::Get();
    if (slot >= kMaxPlayers) return;
    double& since = m_puppetFallSinceMs[slot];
    const bool stuck = Field<uint8_t>(pawn, Actor_Physics) == PHYS_Falling && std::fabs(senderVz) < 60.0f && !eb.IsDownOrDead(pawn) &&
                       !CutsceneWatch::Get().PlayingHolding(pawn) && !(eb.IsA(pawn, "BioPawn") && Field<int32_t>(pawn, BioPawn_CurrentCustomAction) != 0);
    if (!stuck) { since = 0; return; }
    if (since == 0) { since = now; return; }
    if (now - since < 500.0) return;
    const double held = now - since;
    since = 0;
    Parms::SetPhysics ph{ PHYS_Walking, {} };                                          // physWalking falls by itself with no floor
    eb.Call(pawn, "SetPhysics", "Actor", &ph);
    if (m_puppetFallLogs++ < 30) {
        const FVector l = eb.Location(pawn);
        char buf[160];
        snprintf(buf, sizeof(buf), " was falling for %.1f s while its player wasn't (vz %.0f) at (%.0f, %.0f, %.0f); set walking (now %d)",
                 held / 1000.0, senderVz, l.X, l.Y, l.Z, static_cast<int>(Field<uint8_t>(pawn, Actor_Physics)));
        Log("SquadManager: Player " + std::to_string(slot + 1) + "'s " + eb.NameWithNumber(pawn) + buf);
    }
}

bool SquadManager::IsHeavyWeaponClass(UClass* cls) {
    EngineBridge& eb = EngineBridge::Get();
    UClass* heavy = eb.FindClass("SFXHeavyWeapon");
    for (int guard = 0; heavy && eb.IsLiveClass(cls) && guard < 64; ++guard, cls = Field<UClass*>(cls, Field_SuperField))
        if (cls == heavy) return true;
    return false;
}

bool SquadManager::GiveHeavyWeapon(APawn* pawn, UClass* cls, const std::string& why, bool track) {
    EngineBridge& eb = EngineBridge::Get();
    UObject* inv = pawn && eb.IsLiveObject(pawn) ? Field<UObject*>(pawn, Pawn_InvManager) : nullptr;
    if (!inv || eb.IsPendingKill(inv) || !cls) {
        Log("SquadManager: can't give " + std::string(cls ? eb.Name(cls) : "?") + " to " + (pawn ? eb.NameWithNumber(pawn) : std::string("no pawn")) + ": no inventory");
        return false;
    }
    {   // v0.18.116 (QA 001106/001109: after the release the client's Garrus held nothing): the weapon it held before, drawn
        // again when the heavy weapon is taken back
        const std::string held = eb.WeaponClassName(pawn);
        UClass* heldCls = held.empty() ? nullptr : eb.FindClass(held.c_str());
        auto it = std::find_if(m_heavyPrev.begin(), m_heavyPrev.end(), [&](const auto& e) { return e.first == pawn; });
        if (!held.empty() && !IsHeavyWeaponClass(heldCls)) {
            if (it != m_heavyPrev.end()) it->second = held;
            else m_heavyPrev.emplace_back(pawn, held);
        }
    }
    if (!eb.EquipWeaponByClass(pawn, eb.Name(cls))) {
        Parms::CreateInventory c{ cls, 0u, {}, {} };
        const bool called = eb.Call(inv, "CreateInventory", "InventoryManager", &c);
        UObject* item = nullptr;
        std::memcpy(&item, c.ReturnValue, sizeof(item));
        if (!called || !item || !eb.IsLiveObject(item)) {
            Log("SquadManager: CreateInventory(" + std::string(eb.Name(cls)) + ") on " + eb.NameWithNumber(pawn) + " made nothing");
            return false;
        }
        Parms::SetCurrentWeapon s{ item };
        eb.Call(inv, "SetCurrentWeapon", "InventoryManager", &s);
    }
    if (track && std::find(m_heavyGiven.begin(), m_heavyGiven.end(), pawn) == m_heavyGiven.end()) m_heavyGiven.push_back(pawn);
    Log("SquadManager: " + eb.NameWithNumber(pawn) + " carries " + eb.Name(cls) + " (" + why + "); now holds " + eb.WeaponClassName(pawn));
    return true;
}

// v0.21.71: see the header. Every 250 ms; once per (pawn, weapon).
// v0.21.73: by FName (FindName once per call site's name), no string per sequence: it runs every 250 ms while a heavy weapon is held
static bool MeshHasSequence(EngineBridge& eb, UObject* mesh, const char* name) {
    Sdk::FNameRaw want{};
    if (!eb.FindName(name, want)) return false;
    auto& sets = Field<TArray<UObject*>>(mesh, SkelComp_AnimSets);
    for (int i = 0; sets.Data && i < sets.Count && i < 64; ++i) {
        UObject* s = sets.Data[i];
        if (!s || !eb.IsLiveObject(s)) continue;
        auto& seqs = Field<TArray<UObject*>>(s, AnimSet_Sequences);
        for (int j = 0; seqs.Data && j < seqs.Count && j < 1024; ++j) {
            UObject* q = seqs.Data[j];
            if (!q || !eb.IsLiveObject(q)) continue;
            const FNameRaw n = Field<FNameRaw>(q, AnimSequence_SequenceName);
            if (n.Index == want.Index && n.Number == want.Number) return true;
        }
    }
    return false;
}

void SquadManager::HeavyAnimTick(double now) {
    if (now < m_heavyAnimNextMs) return;
    m_heavyAnimNextMs = now + 250.0;
    EngineBridge& eb = EngineBridge::Get();
    m_heavyAnimDone.erase(std::remove_if(m_heavyAnimDone.begin(), m_heavyAnimDone.end(), [&](const auto& e) {
        return !IsLivePawn(e.first) || !eb.IsLiveObject(e.second) || Field<UObject*>(e.first, Pawn_Weapon) != e.second; }), m_heavyAnimDone.end());
    std::vector<APawn*> cands(m_heavyGiven.begin(), m_heavyGiven.end());
    if (m_possessed && std::find(cands.begin(), cands.end(), m_possessed) == cands.end()) cands.push_back(m_possessed);
    for (APawn* p : cands) {
        if (!IsLivePawn(p) || !eb.IsLiveObject(p) || eb.IsPendingKill(p)) continue;
        UObject* w = Field<UObject*>(p, Pawn_Weapon);
        if (!w || !eb.IsLiveObject(w) || !IsHeavyWeaponClass(eb.ClassOf(w))) continue;
        if (std::find(m_heavyAnimDone.begin(), m_heavyAnimDone.end(), std::make_pair(p, w)) != m_heavyAnimDone.end()) continue;
        UObject* mesh = Field<UObject*>(p, Pawn_Mesh);
        if (!mesh || !eb.IsLiveObject(mesh)) continue;
        // v0.21.73 (me3-qa 002693: no line at all on .71; right after the switch her mesh still held the pistol's sets, so the one
        // look found CB_Draw/CB_Idle and marked the weapon done; the sets went with the pistol a moment later): looked at again
        // every 250 ms while the heavy weapon is held; done only once sets were given or no donor was found
        if (MeshHasSequence(eb, mesh, "CB_Draw") && MeshHasSequence(eb, mesh, "CB_Idle")) continue;   // as Garrus: nothing to do
        m_heavyAnimDone.emplace_back(p, w);
        // donors: the other squadmates first (henchman sets), then the host's Shepard (our copy of it on a client, the real one on the host)
        std::vector<APawn*> donors;
        for (APawn* o : m_pawns) if (o && o != p && IsLivePawn(o) && eb.IsA(o, "SFXPawn_Henchman")) donors.push_back(o);
        if (m_hostShepardPuppet && m_hostShepardPuppet != p) donors.push_back(m_hostShepardPuppet);
        if (APawn* pp = eb.PlayerPawn(); pp && pp != p && !NetManager::Get().IsClient()) donors.push_back(pp);
        std::string added, from;
        for (APawn* d : donors) {
            UObject* dm = Field<UObject*>(d, Pawn_Mesh);
            if (!dm || !eb.IsLiveObject(dm)) continue;
            auto& ds = Field<TArray<UObject*>>(dm, SkelComp_AnimSets);
            std::vector<UObject*> pick;
            for (int i = 0; ds.Data && i < ds.Count && i < 64; ++i) {
                UObject* s = ds.Data[i];
                if (!s || !eb.IsLiveObject(s)) continue;
                const std::string n = eb.Name(s);
                if (n.find("_CB_Rifle") != std::string::npos || n.find("_DG_Rifle") != std::string::npos) pick.push_back(s);
            }
            if (pick.empty()) continue;
            auto& mine = Field<TArray<UObject*>>(mesh, SkelComp_AnimSets);
            for (UObject* s : pick) {
                bool have = false;
                for (int i = 0; mine.Data && i < mine.Count && !have; ++i) have = mine.Data[i] == s;
                if (have) continue;
                Parms::AddAnimSet a{ s };
                if (eb.Call(p, "AddAnimSet", "BioPawn", &a)) added += (added.empty() ? "" : ", ") + eb.NameWithNumber(s);
            }
            from = eb.NameWithNumber(d);
            break;
        }
        if (!added.empty()) eb.Call(mesh, "UpdateAnimations", "SkeletalMeshComponent", nullptr);
        Log("SquadManager: " + eb.NameWithNumber(p) + (p == m_possessed ? " (ours)" : "") + " holds " + eb.Name(eb.ClassOf(w)) +
            " with no CB_Draw/CB_Idle in its anim sets: " +
            (from.empty() ? std::string("no squadmate or Shepard here has rifle sets to give it") :
             added.empty() ? "it already has " + from + "'s rifle sets" : "gave it " + from + "'s rifle sets (" + added + ")") +
            "; now CB_Draw " + (MeshHasSequence(eb, mesh, "CB_Draw") ? "yes" : "no") + ", CB_Idle " + (MeshHasSequence(eb, mesh, "CB_Idle") ? "yes" : "no"));
    }
}

void SquadManager::HeavyPutDownTick(double now) {
    if (m_heavyGiven.empty() || now - m_heavyPutDownMs < 250.0) return;
    m_heavyPutDownMs = now;
    EngineBridge& eb = EngineBridge::Get();
    for (auto it = m_heavyGiven.begin(); it != m_heavyGiven.end();) {
        APawn* p = *it;
        if (!IsLivePawn(p) || !eb.IsLiveObject(p)) { ++it; continue; }   // HeavyCleanupTick drops it
        UObject* w = Field<UObject*>(p, Pawn_Weapon);
        UObject* inv = Field<UObject*>(p, Pawn_InvManager);
        if (!w || !inv || !eb.IsLiveObject(w) || eb.IsPendingKill(w) || eb.IsPendingKill(inv) || !eb.IsA(inv, "SFXInventoryManager") ||
            !IsHeavyWeaponClass(eb.ClassOf(w))) { ++it; continue; }
        UObject* pending = Field<UObject*>(inv, InvManager_PendingWeapon);
        const bool switchAsked = pending && pending != w && eb.IsLiveObject(pending) && !eb.IsPendingKill(pending) && !IsHeavyWeaponClass(eb.ClassOf(pending));
        bool empty = false;
        if (p == m_possessed) {                  // only the player's own weapon runs out (the copies replay its shots as effects)
            Parms::BoolReturn r{ 1u };
            if (eb.Call(w, "HasAnyAmmo", "Weapon", &r)) empty = r.ReturnValue == 0;
        }
        if (!switchAsked && !empty) { ++it; continue; }
        const std::string heavy = eb.Name(eb.ClassOf(w));
        Parms::BoolReturn sf{ 0u };
        eb.Call(p, "StopFiring", "Pawn", &sf);
        Parms::NoParms np{};
        const bool removed = eb.Call(inv, "RemoveHeavyWeapons", "SFXInventoryManager", &np);
        std::string drawn;
        auto prev = std::find_if(m_heavyPrev.begin(), m_heavyPrev.end(), [&](const auto& e) { return e.first == p; });
        if (switchAsked) {
            Parms::SetCurrentWeapon s{ pending };
            if (eb.Call(inv, "SetCurrentWeapon", "InventoryManager", &s)) drawn = std::string(eb.Name(eb.ClassOf(pending))) + " (the one asked for)";
        }
        if (drawn.empty() && prev != m_heavyPrev.end() && eb.EquipWeaponByClass(p, prev->second)) drawn = prev->second + " again";
        if (drawn.empty()) {
            Parms::BoolParm b{ 0u };
            drawn = eb.Call(inv, "SwitchToBestWeapon", "SFXInventoryManager", &b) ? std::string("its best weapon (SwitchToBestWeapon)") : std::string("nothing");
        }
        if (prev != m_heavyPrev.end()) m_heavyPrev.erase(prev);
        Log("SquadManager: " + eb.NameWithNumber(p) + (p == m_possessed ? " (ours)" : "") + " put down " + heavy + " (" +
            (empty ? "out of ammo" : "a switch to another weapon") + "): " + (removed ? "removed" : "NOT removed") + ", drew " + drawn);
        it = m_heavyGiven.erase(it);
    }
}

void SquadManager::HeavyCleanupTick(double now) {
    if (m_heavyGiven.empty() || now - m_heavyCheckMs < 1000.0) return;
    m_heavyCheckMs = now;
    EngineBridge& eb = EngineBridge::Get();
    for (auto it = m_heavyGiven.begin(); it != m_heavyGiven.end();) {
        APawn* p = *it;
        if (!IsLivePawn(p) || !eb.IsLiveObject(p)) { it = m_heavyGiven.erase(it); continue; }
        bool played = p == m_possessed;
        for (uint8_t s = 1; s < kMaxPlayers && !played; ++s)
            if (ClaimOf(s) != SquadmateID::None && FindCompanion(ClaimOf(s)) == p) played = true;
        if (played) { ++it; continue; }
        UObject* inv = Field<UObject*>(p, Pawn_InvManager);
        Parms::NoParms np{};
        const bool ok = inv && !eb.IsPendingKill(inv) && eb.IsA(inv, "SFXInventoryManager") &&
                        eb.Call(inv, "RemoveHeavyWeapons", "SFXInventoryManager", &np);
        // v0.18.116: RemoveHeavyWeapons destroys the weapon in hand and draws nothing (SFXGame.txt
        // SFXInventoryManager.RemoveHeavyWeapons: RemoveFromInventory + Destroy), so the weapon it held before is drawn again,
        // or the inventory's best one (SFXInventoryManager.SwitchToBestWeapon)
        std::string drawn;
        auto prev = std::find_if(m_heavyPrev.begin(), m_heavyPrev.end(), [&](const auto& e) { return e.first == p; });
        if (ok) {
            if (prev != m_heavyPrev.end() && eb.EquipWeaponByClass(p, prev->second)) drawn = prev->second + " again";
            else {
                Parms::BoolParm b{ 0u };
                const bool sw = eb.Call(inv, "SwitchToBestWeapon", "SFXInventoryManager", &b);
                drawn = sw ? std::string("its best weapon (SwitchToBestWeapon)") : std::string("nothing (SwitchToBestWeapon failed)");
            }
        }
        if (prev != m_heavyPrev.end()) m_heavyPrev.erase(prev);
        Log("SquadManager: " + eb.NameWithNumber(p) + " is no player's squadmate now: its heavy weapon " + (ok ? "removed" : "NOT removed") +
            (drawn.empty() ? std::string() : ", drew " + drawn) + " (holds " + eb.WeaponClassName(p) + ")");
        it = m_heavyGiven.erase(it);
    }
}

bool SquadManager::GravityFix(double now) {
    EngineBridge& eb = EngineBridge::Get();
    APawn* me = m_possessed;
    if (!me || !eb.IsLiveObject(me) || eb.IsPendingKill(me)) return false;
    float& g = Field<float>(me, Actor_GravityScaling);
    if (g > 0.01f) return false;
    bool inMatinee = false;
    AnimState(me, &inMatinee);
    if (inMatinee || CutsceneWatch::Get().PlayingHolding(me)) return false;
    const float was = g;
    g = 1.0f;
    if (m_gravityFixLogs++ < 30) {
        const FVector l = eb.Location(me), v = eb.Velocity(me);
        char b[200];
        snprintf(b, sizeof(b), " had gravity scaling %.2f (physics %u at %.0f %.0f %.0f, vel z %.0f); set to 1",
                 was, static_cast<unsigned>(Field<uint8_t>(me, Actor_Physics)), l.X, l.Y, l.Z, v.Z);
        Log("SquadManager: our " + eb.NameWithNumber(me) + b + " (SFXAI_Henchman.ResetToIdle leaves 0 for an AI command that does not run on a pawn we play)");
    }
    (void)now;
    return true;
}

// every second while we play a squadmate: the same, for physics left by a scene after the claim's own checks
void SquadManager::PhysicsWatch(double now) {
    // v0.21.72 (me3-qa 002689, the user's cave flight on 12 Dec: after a release and re-claim, or the host's give-back, our Liara
    // went on "falling" at vz 0 along Z 14095 across a ledge, through the cave and off the map; SFXAI_Henchman.ResetToIdle had
    // set m_fGravityScaling to 0 and its AI command, which puts 1 back, never runs on a pawn we possess): every tick, a
    // squadmate we play with no gravity gets it back, outside scenes
    if (m_possessed) GravityFix(now);
    if (now - m_physCheckMs < 1000.0) return;
    m_physCheckMs = now;
    EngineBridge& eb = EngineBridge::Get();
    APawn* me = m_possessed;
    const uint8_t phys = me && eb.IsLiveObject(me) ? Field<uint8_t>(me, Actor_Physics) : PHYS_Walking;
    FallStuckWatch(phys == PHYS_Falling ? me : nullptr, now);
    if ((phys != PHYS_Interpolating && phys != PHYS_None) || eb.CurrentGameMode() > 0 || CutsceneWatch::Get().PlayingHolding(me)) {
        m_physBadSinceMs = 0;
        return;
    }
    if (m_physBadSinceMs == 0) { m_physBadSinceMs = now; return; }   // two checks in a row (a scene's last frame passes)
    m_physBadSinceMs = 0;
    FixLeftoverPhysics(me, "while we play it");
}

void SquadManager::ProbeAnimState(const std::string& args) {
    EngineBridge& eb = EngineBridge::Get();
    std::istringstream in(args);
    std::string tag, act;
    in >> tag >> act;
    APawn* pawn = nullptr;
    if (tag.empty() || tag == "mine") pawn = m_possessed ? m_possessed : eb.PlayerPawn();
    else for (APawn* p : eb.CollectPawns()) if (eb.FNameToString(eb.TagOf(p)) == tag || eb.NameWithNumber(p) == tag) { pawn = p; break; }
    if (!pawn) { Log("SquadManager: animstate: no pawn '" + tag + "' (a tag like hench_kaidan, a pawn name, or mine)"); return; }
    // v0.18.21 (overnight Track 4.4): the player controller's input locks and the game mode too
    Log("SquadManager: animstate " + eb.NameWithNumber(pawn) + ": " + AnimState(pawn) + "; collision world " +
        ((Field<uint32_t>(pawn, Actor_Flags260) & Actor_bCollideWorld) ? "on" : "OFF") + ", actors " +
        ((Field<uint32_t>(pawn, Actor_Flags260) & Actor_bCollideActors) ? "on" : "OFF") + ", blocks " +
        ((Field<uint32_t>(pawn, Actor_Flags264) & Actor_bBlockActors) ? "on" : "OFF") + ", radius " +
        (Field<UObject*>(pawn, Pawn_CylinderComponent) ? std::to_string(Field<float>(Field<UObject*>(pawn, Pawn_CylinderComponent), Cylinder_CollisionRadius))
                                                       : std::string("?")) + "; " +
        (pawn == m_possessed ? "we control it" : "not ours") + "; our input: " + InputLocks() + "; game mode " + std::to_string(eb.CurrentGameMode()));
    {   // v0.18.25 (S12.2 data, sliding copies on Sur'Kesh): what a copy's walk blend reads
        const FVector v = eb.Velocity(pawn), acc = Field<FVector>(pawn, Actor_Acceleration);
        char b[200];
        snprintf(b, sizeof(b), "speed %.0f, acceleration %.0f, fMoveMag %.2f, anim speed %.0f, walking flag %d, class %s",
                 v.Size2D(), acc.Size2D(), eb.IsA(pawn, "BioPawn") ? Field<float>(pawn, BioPawn_fMoveMag) : -1.0f,
                 eb.IsA(pawn, "BioPawn") ? Field<float>(pawn, BioPawn_AnimMoveSpeedSnapshot) : -1.0f,
                 eb.IsA(pawn, "BioPawn") ? ((Field<uint32_t>(pawn, Pawn_Flags574) & Pawn_bIsWalking) ? 1 : 0) : -1, eb.Name(eb.ClassOf(pawn)));
        Log(std::string("SquadManager: animstate ") + eb.NameWithNumber(pawn) + " moves: " + b);
    }
    if (act == "interp") {                     // one-PC test of S1: leave the pawn as the scenes did; PhysicsWatch fixes it in ~2 s
        Parms::SetPhysics ph{ PHYS_Interpolating, {} };
        eb.Call(pawn, "SetPhysics", "Actor", &ph);
        Log("SquadManager: animstate interp: physics of " + eb.NameWithNumber(pawn) + " is now " + std::to_string(Field<uint8_t>(pawn, Actor_Physics)));
        return;
    }
    if (act == "walk") {
        const bool did = FixLeftoverPhysics(pawn, "(probe)");
        Log(std::string("SquadManager: animstate walk: ") + (did ? "set walking" : "nothing to do (not interpolating/none, a matinee plays on it, or a custom action)"));
        return;
    }
    if (act == "reset") {
        std::string how;
        ResetMatineeAnims(pawn, how);
        Log("SquadManager: animstate reset " + eb.NameWithNumber(pawn) + ": " + how + "; now " + AnimState(pawn));
    }
}

// v0.18.6 (T7.4): what SFXPawn_Player.PlayHit gives Shepard's player, for the squadmate we play: the direction indicator
// toward the attacker (BioPlayerController.QueueDamageIndicator) and Shepard's shield or flesh impact sound. Twice a
// second at most.
void SquadManager::HitFeedback(bool shieldHit) {
    EngineBridge& eb = EngineBridge::Get();
    const double now = EngineBridge::NowMs();
    if (now - m_hitFxMs < 500.0 || !m_possessed) return;
    m_hitFxMs = now;
    UObject* pc = eb.PC();
    if (!pc || !eb.IsA(pc, "BioPlayerController")) return;
    APawn* attacker = PuppetFx::Get().RecentEnemyShooter(1500.0);
    // v0.21.129 (me3-qa 003524: "indicator toward SFXPawn_EDI_1"): the host's squadmates' replayed shots go through the same
    // queue; a friend is never the attacker
    if (attacker && IsPartyPawn(attacker)) attacker = nullptr;
    if (!attacker) {                                     // else the nearest host enemy within 40 m
        float best = 4000.0f;
        for (APawn* p : eb.CollectPawns()) {
            if (p == m_possessed || IsPartyPawn(p) || eb.IsDead(p) || !CombatSync::Get().NetIdOf(p)) continue;
            const float d = (eb.Location(p) - eb.Location(m_possessed)).Size();
            if (d < best) { best = d; attacker = p; }
        }
    }
    bool indicator = false, sound = false;
    if (attacker && eb.IsLiveObject(attacker)) {
        Parms::QueueDamageIndicator q{ attacker };
        indicator = eb.Call(pc, "QueueDamageIndicator", "BioPlayerController", &q);
    }
    if (APawn* shep = m_originalShepard && eb.IsLiveObject(m_originalShepard) ? m_originalShepard : nullptr) {
        const int32_t off = eb.PropertyOffset(eb.ClassOf(shep), shieldHit ? "ShieldImpactSound" : "ImpactSound");
        UObject* cue = off > 0 ? Field<UObject*>(shep, static_cast<size_t>(off)) : nullptr;
        if (cue && eb.IsLiveObject(cue)) {
            Parms::PlaySound s{ cue, 1u, 0u, 0u, { 0, 0, 0 }, 0u };
            sound = eb.Call(pc, "PlaySound", "Actor", &s);
        }
    }
    if (m_hitFxLogs++ < 10)
        Log(std::string("SquadManager: hit feedback for our ") + eb.NameWithNumber(m_possessed) + " (" + (shieldHit ? "shields" : "health") + "): indicator " +
            (attacker ? (indicator ? "toward " : "FAILED toward ") + eb.NameWithNumber(attacker) : std::string("(no attacker known)")) + ", sound " + (sound ? "played" : "none"));
}

// v0.18.8 (WORKLIST_2026-10-22b R1, T7.4 "the redness doesn't appear"): Shepard's SFXModule_DamagePlayer starts CE_BleedOut
// (the red edges) once the shields break and every 0.05 s sets MIC_Bleedout's fb_Damage from GetBleedoutPct (1 - health
// ratio, InitialBleedoutPct while within BleedoutStartThreshold of full) through BleedoutVFXCurve; a squadmate's
// SFXModule_DamageParty has none of it. Both assets are the class default's, so the same runs here from our squadmate's
// numbers. (The per-hit flash is the damage type's CE_PlayerFrameBufferEffect: only explosions and flames have one.)
static UObject* BleedDefaults() {
    EngineBridge& eb = EngineBridge::Get();
    static UObject* s_cdo = nullptr;
    if (!s_cdo || !eb.IsLiveObject(s_cdo)) s_cdo = eb.FindDefaultObject(eb.FindClass("SFXModule_DamagePlayer"));
    return s_cdo;
}

static UObject* ClientEffectManager() {
    EngineBridge& eb = EngineBridge::Get();
    UObject* cdo = eb.FindDefaultObject(eb.FindClass("RvrClientEffectManager"));
    Parms::GetClientEffectManager g{};
    return cdo && eb.Call(cdo, "GetClientEffectManager", "RvrClientEffectManager", &g) ? static_cast<UObject*>(g.ReturnValue) : nullptr;
}

static float CurveAt(const uint8_t* curve, float x) {   // linear between the points (the game's curve is a few points)
    const auto& pts = *reinterpret_cast<const TArrayRaw*>(curve);
    if (!pts.Data || pts.Count <= 0 || pts.Count > 64) return x;
    auto in = [&](int i) { return *reinterpret_cast<const float*>(static_cast<const uint8_t*>(pts.Data) + i * InterpCurvePointFloat_Stride); };
    auto out = [&](int i) { return *reinterpret_cast<const float*>(static_cast<const uint8_t*>(pts.Data) + i * InterpCurvePointFloat_Stride + 4); };
    if (x <= in(0)) return out(0);
    for (int i = 1; i < pts.Count; ++i) {
        if (x > in(i)) continue;
        const float span = in(i) - in(i - 1);
        return span > 1e-6f ? out(i - 1) + (out(i) - out(i - 1)) * (x - in(i - 1)) / span : out(i);
    }
    return out(pts.Count - 1);
}

static void SetBleedParam(UObject* mic, float v) {
    static FNameRaw s_name{};
    static bool s_have = false;
    EngineBridge& eb = EngineBridge::Get();
    if (!s_have) s_have = eb.FindName("fb_Damage", s_name);
    if (!mic || !s_have || !eb.IsLiveObject(mic)) return;
    Parms::SetScalarParameterValue p{ s_name, v };
    eb.Call(mic, "SetScalarParameterValue", "MaterialInstance", &p);
}

void SquadManager::BleedFxStop(const char* why) {
    if (!m_bleedOn) return;
    m_bleedOn = false;
    m_bleedParam = 0.0f;
    UObject* cdo = BleedDefaults();
    if (cdo) SetBleedParam(Field<UObject*>(cdo, DamagePlayer_MIC_Bleedout), 0.0f);
    UObject* mgr = ClientEffectManager();
    if (cdo && mgr) {
        Parms::ClientEffectStop s{};
        s.pEffect = Field<UObject*>(cdo, DamagePlayer_CE_BleedOut);
        memcpy(s.Id, m_bleedGuid, sizeof(s.Id));
        s.bAllowCooldown = 1u;
        EngineBridge::Get().Call(mgr, "Stop", "RvrClientEffectManager", &s);
    }
    if (m_bleedLogs++ < 20) Log(std::string("SquadManager: low-health screen off (") + why + ")");
}


// ---------------------------------------------------------------------------------------------------------------
// v0.18.10 (WORKLIST_2026-10-23 B6, T7.4 part 1): a short red flash per explosion / fire hit on the squadmate we play.
// SFXPawn_Player.PlayHit plays the damage type's CE_PlayerFrameBufferEffect for a locally controlled Shepard; squadmates
// never do. The host sees its copy of a player's squadmate hit (BioPawn.TakeDamage when it reaches ProcessEvent, and every
// SFXGameEffect_DamageOverTime.DoDamage, a timer), and sends the damage type to that player when the type has the effect
// (explosions and fire; weapon hits have none in the game either). The client plays it, at most every 0.35 s.
// ---------------------------------------------------------------------------------------------------------------
static UObject* FrameBufferEffectOf(EngineBridge& eb, UObject* damageType) {
    if (!damageType || !eb.IsLiveObject(damageType) || !eb.IsA(damageType, "Class")) return nullptr;
    UObject* cdo = eb.FindDefaultObject(static_cast<UClass*>(damageType));
    if (!cdo || !eb.IsA(cdo, "SFXDamageType")) return nullptr;
    UObject* fx = Field<UObject*>(cdo, DamageType_CE_PlayerFrameBufferEffect);
    return fx && eb.IsLiveObject(fx) ? fx : nullptr;
}

void SquadManager::OnHostPawnHit(UObject* pawn, UObject* damageType, const char* how) {
    EngineBridge& eb = EngineBridge::Get();
    NetManager& net = NetManager::Get();
    if (!net.IsHost() || net.ConnectedClientCount() == 0 || !pawn || !damageType || !eb.IsOnGameThread()) return;
    if (!eb.IsA(pawn, "SFXPawn_Henchman")) return;
    const SquadmateID id = IdentifySquadmate(static_cast<APawn*>(pawn));
    if (id == SquadmateID::None) return;
    uint8_t slot = kSlotNone;
    for (uint8_t s = 1; s < kMaxPlayers; ++s) if (m_claims[s] == id && net.IsSlotReady(s)) slot = s;
    if (slot == kSlotNone || !FrameBufferEffectOf(eb, damageType)) return;
    const double now = EngineBridge::NowMs();
    if (now - m_hitFlashSentMs[slot] < 350.0) return;
    m_hitFlashSentMs[slot] = now;
    HitFlashPacket p{};
    p.squadmate = id;
    CopyToField(p.damageType, std::string(eb.Name(damageType)));
    net.SendToSlot(slot, CH_COMBAT, p, true);
    if (m_hitFlashLogs++ < 20)
        Log("SquadManager: " + eb.NameWithNumber(pawn) + " (Player " + std::to_string(slot + 1) + "'s) hit by " + eb.Name(damageType) + " (" + how + "): flash sent");
}

void SquadManager::HandleHitFlash(const HitFlashPacket& p) {
    EngineBridge& eb = EngineBridge::Get();
    const std::string type = SafeString(p.damageType);
    APawn* me = m_possessed;
    if (!me || !eb.IsLiveObject(me) || p.squadmate != IdentifySquadmate(me) || eb.IsDownOrDead(me)) return;
    if (CutsceneWatch::LocalSceneRunning()) return;
    const double now = EngineBridge::NowMs();
    if (now - m_hitFlashMs < 350.0) return;
    m_hitFlashMs = now;
    UObject* fx = FrameBufferEffectOf(eb, eb.FindClass(type.c_str()));
    UObject* mgr = ClientEffectManager();
    bool ok = false;
    if (fx && mgr) {
        Parms::ClientEffectPlay pl{ fx, me, { 0.0f, 0.0f, 0.0f } };
        ok = eb.Call(mgr, "Play", "RvrClientEffectManager", &pl);
    }
    if (m_hitFlashLogs++ < 20)
        Log("SquadManager: the host says our " + eb.NameWithNumber(me) + " was hit by " + type + ": " +
            (ok ? "flash played (" + std::string(eb.Name(fx)) + ")" : !fx ? std::string("no such damage type or effect loaded here") : std::string("Play FAILED")));
}

// v0.18.9 (WORKLIST_2026-10-22c C1, "no hit marker on hit"): the HUD's weapon reticle subscribes to the impacts of the
// weapon of the pawn its SetWeapon was given (SFXGUI_WeaponReticleBase.ProcessWeaponImpact -> OnTargetImpact), which on a
// client is its hidden Shepard; it is pointed at the weapon of the squadmate we play whenever that differs.
void SquadManager::ReticleTick(double now) {
    if (now - m_reticleMs < 500.0) return;
    m_reticleMs = now;
    EngineBridge& eb = EngineBridge::Get();
    APawn* me = m_possessed;
    if (!me || !eb.IsLiveObject(me) || !eb.IsA(me, "BioPawn")) return;
    UObject* weapon = Field<UObject*>(me, Pawn_Weapon);
    if (!weapon || !eb.IsLiveObject(weapon)) return;
    if (now - m_reticleScanMs > 5000.0 || m_reticles.empty()) {
        m_reticleScanMs = now;
        m_reticles.clear();
        UClass* cls = eb.FindClass("SFXGUI_WeaponReticleBase");
        TArray<UObject*>* objs = eb.GObjects();
        ClassScan is(cls);   // v0.21.189
        for (int i = 0; cls && objs && objs->Data && i < objs->Count && m_reticles.size() < 8; ++i) {
            UObject* o = objs->Data[i];
            if (o && is.Is(o) && !eb.IsPendingKill(o) && strncmp(eb.Name(o), "Default__", 9) != 0) m_reticles.push_back(o);
        }
    }
    for (UObject* r : m_reticles) {
        if (!eb.IsLiveObject(r) || eb.IsPendingKill(r) || Field<UObject*>(r, WeaponReticle_Weapon) == weapon) continue;
        UObject* had = Field<UObject*>(r, WeaponReticle_Weapon);
        void* parm = me;
        const bool ok = eb.Call(r, "SetWeapon", "SFXGUI_WeaponReticleBase", &parm);
        if (m_reticleLogs++ < 20)
            Log("SquadManager: reticle " + eb.NameWithNumber(r) + " watched " + (had && eb.IsLiveObject(had) ? eb.NameWithNumber(had) : std::string("None")) +
                "; now our " + eb.NameWithNumber(weapon) + "'s hits: " + (ok && Field<UObject*>(r, WeaponReticle_Weapon) == weapon ? "OK" : "FAILED"));
    }
}

void SquadManager::BleedFxTick(double now) {
    if (now - m_bleedTickMs < 50.0) return;
    m_bleedTickMs = now;
    EngineBridge& eb = EngineBridge::Get();
    APawn* me = m_possessed;
    UObject* cdo = BleedDefaults();
    if (!me || !cdo || !eb.IsLiveObject(me) || eb.IsDownOrDead(me) || CutsceneWatch::LocalSceneRunning()) {
        BleedFxStop(!me ? "not controlling a squadmate" : eb.IsLiveObject(me) && eb.IsDownOrDead(me) ? "down" : "a scene");
        return;
    }
    const float h = eb.GetHealth(me), hm = eb.GetMaxHealth(me), sh = eb.GetShields(me);
    if (h < 0 || hm <= 0 || sh < 0) return;
    const float ratio = std::max(0.0f, std::min(1.0f, h / hm));
    // v0.18.8b (WORKLIST_2026-10-22c C3: it came on at 98% health with the shields down and went off 0.24 s later, 10 times
    // in a minute): on below BleedoutStartThreshold of health (25%), off only after a second back above it
    float thr = Field<float>(cdo, DamagePlayer_BleedoutStartThreshold);
    if (!(thr > 0.01f && thr < 1.0f)) thr = 0.25f;
    const bool low = ratio < thr;
    if (low) m_bleedAboveSinceMs = 0;
    else if (m_bleedAboveSinceMs <= 0) m_bleedAboveSinceMs = now;
    const bool broken = low || (m_bleedOn && now - m_bleedAboveSinceMs < 1000.0);
    const float pct = !broken ? 0.0f : std::max(Field<float>(cdo, DamagePlayer_InitialBleedoutPct), 1.0f - ratio);
    const float target = CurveAt(reinterpret_cast<const uint8_t*>(cdo) + DamagePlayer_BleedoutVFXCurve, pct);
    const float speed = Field<float>(cdo, DamagePlayer_BleedoutVFXInterpSpeed);
    m_bleedParam += (target - m_bleedParam) * std::max(0.0f, std::min(1.0f, 0.05f * (speed > 0 ? speed : 5.0f)));
    (void)sh;
    if (!broken && m_bleedParam < 0.01f) { BleedFxStop("health back"); return; }
    if (broken && !m_bleedOn) {
        UObject* mgr = ClientEffectManager();
        UObject* effect = Field<UObject*>(cdo, DamagePlayer_CE_BleedOut);
        Parms::ClientEffectStart s{};
        s.pEffect = effect;
        s.pInstigator = me;
        const bool ok = mgr && effect && eb.Call(mgr, "Start", "RvrClientEffectManager", &s);
        memcpy(m_bleedGuid, s.ReturnValue, sizeof(m_bleedGuid));
        m_bleedOn = true;
        if (m_bleedLogs++ < 20)
            Log("SquadManager: low-health screen on for our " + eb.NameWithNumber(me) + " (health " + std::to_string(static_cast<int>(ratio * 100)) +
                "%, below " + std::to_string(static_cast<int>(thr * 100)) + "%): " + (ok ? "started " + (effect ? eb.Name(effect) : std::string("?")) : std::string(mgr ? "Start failed" : "no client effect manager")));
    }
    if (m_bleedOn) SetBleedParam(Field<UObject*>(cdo, DamagePlayer_MIC_Bleedout), m_bleedParam);
}

// v0.18.8b (WORKLIST_2026-10-22c M2: Players 2 and 3 saw each other's squadmates T-posed after claims changed, and only
// the owner's log had an "animations of" line): on every PC, a claim or release by another player checks our copy of
// that squadmate (and resets a matinee's anim control left on it), as the owner's own check does.
void SquadManager::ClaimAnimWatch() {
    EngineBridge& eb = EngineBridge::Get();
    if (eb.WorldEpoch() != m_animClaimEpoch) {
        m_animClaimEpoch = eb.WorldEpoch();
        for (uint8_t s = 0; s < kMaxPlayers; ++s) m_animClaimSeen[s] = m_claims[s];
        return;
    }
    const uint8_t me = NetManager::Get().MySlot();
    for (uint8_t s = 1; s < kMaxPlayers; ++s) {
        if (m_claims[s] == m_animClaimSeen[s]) continue;
        const SquadmateID was = m_animClaimSeen[s], now = m_claims[s];
        m_animClaimSeen[s] = now;
        if (s == me) continue;                   // ours: UpdatePossession checks it
        const std::string who = "after Player " + std::to_string(s + 1);
        if (was != SquadmateID::None) if (APawn* p = FindCompanion(was)) ScheduleAnimCheck(p, who + " released it");
        if (now != SquadmateID::None) if (APawn* p = FindCompanion(now)) ScheduleAnimCheck(p, who + " claimed it");
    }
}

// v0.18.47 (000578, W46-1: on the client, the host's Shepard copy fired its shotgun for as long as the client held fire on its
// Garrus; ShotCount rose 1..7 in a 2.5 s hold, no replay, its Controller our PC): BioPawn.Tick (SFXGame.txt 79368) runs
// HandleWeaponFiring when the pawn's Controller is a local PC and starts the weapon on Controller.bFire. PlayerController.Possess
// unpossesses only the new pawn's old controller, never the PC's old pawn (Engine.txt), so the copy's field stays our PC (and
// the hand-back relies on that, see the ME1 v0.20.17 note). The field is left alone; the copy's BioPawn.Tick (its only work:
// no SFXGame pawn class overrides it) is dropped in the detour while we play our squadmate.
bool SquadManager::DownHere() const {
    return m_myVitals.downed && m_possessed && NetManager::Get().IsClient() && NetManager::Get().IsHandshaken();
}

// v0.21.214: the mode this pawn's gun fires in (2, full auto, for most); StopFire(0) released nothing (E4416-1's dump: mode 2 still held)
static uint8_t HeldFireMode(APawn* pawn) {
    EngineBridge& eb = EngineBridge::Get();
    UObject* w = Field<UObject*>(pawn, Pawn_Weapon);
    return w && eb.IsLiveObject(w) && !eb.IsPendingKill(w) && eb.IsA(w, "SFXWeapon") ? Field<uint8_t>(w, SFXWeapon_DefaultFireMode) : 0;
}

void SquadManager::FireBlockTick() {
    EngineBridge& eb = EngineBridge::Get();
    // v0.21.165 (E3955-1, me3-qa 003955: a downed client's mouse button fired 36 rounds): the input lock covers moving and looking
    // only. While down our pawn's BioPawn.Tick (it only runs HandleWeaponFiring) is skipped, as for Shepard's copy below; unlike
    // Pawn.bNoWeaponFiring that also covers weapons that charge.
    APawn* down = DownHere() && eb.IsLiveObject(m_possessed) && !eb.IsPendingKill(m_possessed) && eb.IsA(m_possessed, "BioPawn") ? m_possessed : nullptr;
    if (down != m_downFireBlocked) {
        if (down) {
            Parms::PawnStopFire sf{ HeldFireMode(down) };
            eb.Call(down, "StopFire", "Pawn", &sf);                    // a fire held as we went down ends here
        }
        Log(down ? "SquadManager: we are down: " + eb.NameWithNumber(down) + " neither fires nor casts until revived"
                 : std::string("SquadManager: our fire input is back on"));
        m_downFireBlocked = down;
    }
    EngineHook::BlockFireInputDown(down);
    APawn* want = nullptr;
    if (m_possessed && m_originalShepard && m_originalShepard != m_possessed && NetManager::Get().IsClient() &&
        eb.IsLiveObject(m_originalShepard) && !eb.IsPendingKill(m_originalShepard) && eb.IsA(m_originalShepard, "BioPawn"))
        want = m_originalShepard;
    // v0.18.89 (6 Nov session, problem 11: Player 2's screen flashed red while the host was hit): SFXPawn_Player.PlayHit plays
    // the damage type's frame-buffer effect, force feedback and hit sounds for its Controller when IsLocallyControlled(), and our
    // copy of the host's Shepard still names our PC. That copy's health is the host's (field writes), so it takes no damage here
    // while we play our squadmate (Actor.bCanBeDamaged, as the game's own bIgnoreDamage custom actions do); put back after.
    if (want != m_noFireShepard && m_noFireShepard && eb.IsLiveObject(m_noFireShepard) && !eb.IsPendingKill(m_noFireShepard)) {
        if (m_noDamageWasOn) Field<uint32_t>(m_noFireShepard, Actor_Flags260) |= Actor_bCanBeDamaged;
    }
    if (want) {
        uint32_t& f = Field<uint32_t>(want, Actor_Flags260);
        if (want != m_noFireShepard) m_noDamageWasOn = (f & Actor_bCanBeDamaged) != 0;
        f &= ~Actor_bCanBeDamaged;
    }
    if (want != m_noFireShepard) {
        if (want) {
            Parms::PawnStopFire sf{ HeldFireMode(want) };
            eb.Call(want, "StopFire", "Pawn", &sf);                    // a fire held as we took control ends here
            if (m_noFireLogs < 10) { ++m_noFireLogs; Log("SquadManager: " + eb.NameWithNumber(want) + " (still Controller " + eb.NameWithNumber(Field<UObject*>(want, Pawn_Controller)) + ") won't fire on our fire input (and takes no damage here) while we play " + eb.NameWithNumber(m_possessed)); }
        } else if (m_noFireShepard && m_noFireLogs < 10) {
            ++m_noFireLogs;
            Log("SquadManager: Shepard's copy fires on our input again (we play it or nothing)");
        }
        m_noFireShepard = want;
    }
    EngineHook::BlockFireInput(want);
}

void SquadManager::Tick() {
    FireBlockTick();                             // v0.18.47 (W46-1): every tick, also without a session (then none)
    AnimCheckTick(EngineBridge::NowMs());        // v0.18.6 (T3): also without a session
    if (NetManager::Get().IsActive() && EngineBridge::Get().InGame()) ClaimAnimWatch();   // v0.18.8b (22c M2)
    if (NetManager::Get().IsActive() && EngineBridge::Get().InGame() && EngineBridge::Get().WorldSettled()) {
        MatineeLeftoverTick(EngineBridge::NowMs());   // v0.18.15 (L4.1)
        AnimSnapshotTick(EngineBridge::NowMs());      // v0.18.34 (H3)
        HenchCooldownTick(EngineBridge::NowMs());     // v0.18.53 (D6)
        LoopHoldTick(EngineBridge::NowMs());          // v0.18.28 (A2)
    }
    SquadWatchTick(EngineBridge::NowMs());       // v0.10.3: also without a session
    StoryWatchTick(EngineBridge::NowMs());       // v0.13.0 probe, also without a session
    EngineBridge& eb = EngineBridge::Get();
    if (eb.InGame()) WeaponLightsTick(EngineBridge::NowMs());   // v0.18.10 (B3): also drops the copies after a session
    if (!NetManager::Get().IsActive() || !eb.InGame()) return;
    const double now = EngineBridge::NowMs();
    LondonGunKeep(now);                          // v0.21.259
    if (NetManager::Get().IsHost()) HostTick(now); else ClientTick(now);
}

void SquadManager::HostTick(double now) {
    LevelUpWatch(now);                           // v0.18.22 (S12.1)
    if (now - m_lastAvailMs > 1000.0) { m_lastAvailMs = now; RefreshAvailable(); }
    LondonGunTick(now);                          // v0.21.256
    HostSpecialTick();
    FootGunDownTick(now);                        // v0.21.254
    HostClaimWatch(now);                         // v0.9.0 (5.2)
    HostStoryBorrowTick(now);                    // v0.13.0 (stage 9 §1)
    LentGuardTick(now);                          // v0.21.207
    HeavyCleanupTick(now);                       // v0.18.116 (QA 001106/001109: only clients ran it, so the host's Garrus kept the flamethrower)
    HeavyPutDownTick(now);                       // v0.21.4 (A2)
    HeavyAnimTick(now);   // v0.21.71

    // Claimed companions present in this world become puppets of their player (v0.7.0: not during a
    // special section, when clients watch and their squadmates fight under the host's AI; v0.13.0: not
    // while the story borrows them).
    for (uint8_t s = 1; s < kMaxPlayers; ++s) {
        if (m_claims[s] == SquadmateID::None || !NetManager::Get().IsSlotReady(s)) continue;
        if (APawn* p = FindCompanion(m_claims[s])) SetPuppetAI(p, m_hostSpecialMode == 0 && !m_lend[s].active);
    }

    SendLocalTransform(now);
    SendLentTransforms(now);                     // v0.13.0
    ApplyRemoteTransforms(now);
    HostDownedTick(now);
    if (m_rosterDirty || now - m_lastRosterMs > 2000.0) { m_lastRosterMs = now; m_rosterDirty = false; BroadcastRoster(); }
    if (now - m_lastVitalsMs > 250.0) { m_lastVitalsMs = now; BroadcastVitals(); }
}

// v0.7.0 (roadmap item 21): special gameplay sections. The host's game mode says when Shepard drives a
// turret or vehicle, pilots an Atlas, limps through the Priority: Earth ending or faces the Illusive Man.
// Clients can't follow those, so they watch the host and their squadmates fight under the host's AI.
// Every mode change in a mission is logged, which builds the per-mission inventory while playing.
static constexpr double kFootGunUpMs = 15000.0;   // v0.21.254
static const char* SpecialModeName(int mode) {
    switch (mode) {
    case 1: return "vehicle or turret";
    case 2: return "Atlas mech";
    case 6: return "injured Shepard";
    case 19: return "Illusive Man";
    default: return nullptr;
    }
}

std::string SquadManager::HostSpecialSection() const {
    const char* n = SpecialModeName(m_hostSpecialMode);
    return n ? n : "";
}

// v0.21.254 (the user, 29 Dec, DECISIONS 40954dcb1): maps whose mounted gun the host mans alone while the co-op players fight on beside it
static bool LondonMap() { return EngineBridge::Get().MapName() == "Biop_End001"; }   // v0.21.256: the forward base's barricade
static bool FootGunMap() {
    const std::string map = EngineBridge::Get().MapName();
    if (map == "Biop_Cat002" || LondonMap()) return true;                        // Menae, London
    return !_stricmp(map.c_str(), "Biop_KroGar") || !_stricmp(map.c_str(), "Biop_CerJcb");   // v0.21.264 (the user, 30 Dec): Tuchanka, the Cerberus rooftop
}

bool SquadManager::GunIsHostsOnly() const {
    return NetManager::Get().IsClient() && (NetManager::Get().IsHandshaken() || NetManager::Get().IsSimulated()) && EngineBridge::Get().InMission() && FootGunMap();
}

bool SquadManager::ClaimedSquadHere() {
    EngineBridge& eb = EngineBridge::Get();
    for (uint8_t s = 1; s < kMaxPlayers; ++s) {
        if (m_claims[s] == SquadmateID::None || !NetManager::Get().IsSlotReady(s)) continue;
        APawn* p = FindCompanion(m_claims[s]);
        if (p && eb.IsLiveObject(p) && !eb.IsPendingKill(p) && !LevelLeaves(p)) return true;
    }
    return false;
}

// v0.21.256 (DECISIONS 40954dcb1, after Menae passed in RUNT2 000207): the story sends the whole squad away in London's forward base, so nobody
// stood beside the gun. While its opening scene runs (its state "Mounted Gun Combat" comes on 12 s before Shepard has the gun; 000198) the host
// turns on stream_<name>_00 for the players' squadmates, as the game's own SpawnHenchman does. The clients' games follow the states, and each
// client places its parked squadmate beside Shepard when it takes it. 1 s into the scene that ends the gun they go again (the story's
// DespawnHenchmen comes 9 s later and finds them gone).
// v0.21.259 (E591-1): the gun's own state only loads Liara's level, for her scene after it, and hid her when Shepard's gun touched the trigger
void SquadManager::LondonGunKeep(double now) {
    EngineBridge& eb = EngineBridge::Get();
    if (now < m_lgKeepMs) return;
    m_lgKeepMs = now + 100.0;
    if (!eb.InMission() || !eb.WorldSettled() || !LondonMap() || !WorldSync::Get().StreamStateOn("Mounted Gun Combat")) return;
    if (m_lgKeepEpoch != eb.WorldEpoch()) { m_lgKeepEpoch = eb.WorldEpoch(); m_lgKept.clear(); }
    std::vector<std::string> levels;
    for (uint8_t s = 1; s < kMaxPlayers; ++s) {
        const SquadmateInfo* info = m_claims[s] != SquadmateID::None ? GetSquadmateInfo(m_claims[s]) : nullptr;
        if (!info || !info->package) continue;
        const std::string level = std::string(info->package) + "_00";
        if (std::find(m_lgKept.begin(), m_lgKept.end(), level) != m_lgKept.end()) continue;
        levels.push_back(level);
        levels.push_back(info->package);         // v0.21.260: the trigger's list has the name without the outfit's number
    }
    if (levels.empty()) return;
    if (!WorldSync::Get().DropFromLoadOnly("Mounted Gun Combat", levels)) {   // v0.21.260: right for all but Liara
        std::string names;
        for (const std::string& l : levels) names += " " + l;
        Log("SquadManager: London's gun: no trigger here only loads" + names);
    }
    m_lgKept.insert(m_lgKept.end(), levels.begin(), levels.end());
}

void SquadManager::LondonGunTick(double now) {
    EngineBridge& eb = EngineBridge::Get();
    if (!NetManager::Get().IsHost() || !eb.InMission() || !eb.WorldSettled() || !LondonMap()) return;
    if (m_lgEpoch != eb.WorldEpoch()) {
        m_lgEpoch = eb.WorldEpoch();
        m_lgPhase = 0; m_lgOnGun = false; m_lgNextMs = 0;
        m_lgAgain = 0; m_lgGoneMs = 0;
        m_lgStates.clear();
    }
    if (m_lgPhase == 3 || now < m_lgNextMs) return;
    m_lgNextMs = now + 250.0;
    APawn* me = eb.PlayerPawn();
    if (!me) return;
    const bool onGun = eb.IsA(me, "SFXVehicle_MountedGun");
    const bool scene = WorldSync::Get().LocalCinematic();
    if (m_lgPhase == 0) {
        const FVector gun(-4350.0f, -43575.0f, 774.0f);   // BioD_End001_450Barricade SFXVehicle_MountedGun_Content_0
        if (!(scene || onGun) || !WorldSync::Get().StreamStateOn("Mounted Gun Combat") || (eb.Location(me) - gun).Size() > 3000.0f) return;
        m_lgPhase = 1;
        m_lgSinceMs = now;
    }
    if (onGun && !scene) m_lgOnGun = true;
    if (m_lgPhase == 1) {
        std::vector<std::string> names;
        for (uint8_t s = 1; s < kMaxPlayers; ++s) {   // a player who joins or claims late gets theirs too
            const SquadmateInfo* info = m_claims[s] != SquadmateID::None && NetManager::Get().IsSlotReady(s) ? GetSquadmateInfo(m_claims[s]) : nullptr;
            if (!info || !info->package || strncmp(info->package, "bioh_", 5) != 0 || FindCompanion(m_claims[s])) continue;
            const std::string name = std::string("stream_") + (info->package + 5) + "_00";
            if (std::find(m_lgStates.begin(), m_lgStates.end(), name) == m_lgStates.end()) names.push_back(name);
        }
        if (!names.empty()) {
            std::string how;
            WorldSync::Get().HostSetStreamStates(names, true, how);
            m_lgStates.insert(m_lgStates.end(), names.begin(), names.end());
            Log("SquadManager: London's gun: the players' squadmates come to it:" + how);
        }
        // v0.21.260 (E591-1): taken away again while Shepard has the gun: the same states and a new touch of the triggers bring them back
        bool gone = false;
        if (onGun && !m_lgStates.empty() && names.empty())
            for (uint8_t s = 1; s < kMaxPlayers && !gone; ++s) {
                if (m_claims[s] == SquadmateID::None || !NetManager::Get().IsSlotReady(s)) continue;
                APawn* p = FindCompanion(m_claims[s]);
                gone = !p || LevelLeaves(p);
            }
        if (!gone) m_lgGoneMs = 0;
        else if (m_lgGoneMs <= 0) m_lgGoneMs = now;
        else if (now - m_lgGoneMs > 750.0 && m_lgAgain < 3) {
            ++m_lgAgain;
            m_lgGoneMs = 0;
            std::string how;
            WorldSync::Get().HostSetStreamStates(m_lgStates, true, how);
            Log("SquadManager: London's gun: a player's squadmate was taken away; shown again (try " + std::to_string(m_lgAgain) + "):" + how);
        }
        const bool ended = m_lgOnGun && (scene || !onGun);
        const bool never = !m_lgOnGun && now - m_lgSinceMs > 60000.0;
        if (!ended && !never) return;
        m_lgPhase = 2;
        m_lgSinceMs = now;
        Log(std::string("SquadManager: London's gun: ") + (ended ? "its section ends" : "Shepard never got on it") + "; the squadmates leave in 1 s");
        return;
    }
    if (now - m_lgSinceMs < 1000.0) return;           // the clients hand theirs back first
    m_lgPhase = 3;
    if (m_lgStates.empty()) return;
    std::string how;
    WorldSync::Get().HostSetStreamStates(m_lgStates, false, how);
    m_lgStates.clear();
    Log("SquadManager: London's gun: the squadmates leave again:" + how);
}

// v0.21.256: the opening scene's SeqAct_Possess_0 puts every game's own player on the gun. A client that has a squadmate stays Shepard's copy, as on
// Menae; on the gun our controller would drive it (it reads our fire input) while we play the squadmate. The op's outputs still fire.
bool SquadManager::SkipOwnGun(UObject* controller, UObject* op) {
    EngineBridge& eb = EngineBridge::Get();
    if (!NetManager::Get().IsClient() || !(NetManager::Get().IsHandshaken() || NetManager::Get().IsSimulated()) || !eb.InMission() || !LondonMap()) return false;
    if (ClaimOf(NetManager::Get().MySlot()) == SquadmateID::None) return false;
    if (!controller || !op || !eb.IsLiveObject(op) || !eb.IsA(controller, "PlayerController") || !eb.IsA(op, "SeqAct_Possess")) return false;
    UObject* pawn = Field<UObject*>(op, SeqActPossess_PawnToPossess);
    if (!pawn || !eb.IsLiveObject(pawn) || !eb.IsA(pawn, "SFXVehicle_MountedGun")) return false;
    Log("SquadManager: skipped our own " + eb.FullPath(op, 10) + " (the host mans " + eb.NameWithNumber(pawn) + "; we fight beside it)");
    return true;
}

// v0.21.254 (the user: "If they are downed during a fight where the host is blocked from helping - have them get up after 15 seconds"):
// a down that began on foot beside the gun runs to its end also when the host has stepped off meanwhile. Medi-gel still works before.
// v0.21.275 (D35; the user, 30 Dec: in all three games): the same in every fight where the host can't help, as ME1's and ME2's PortSelfUp
std::string SquadManager::HostCantHelp() {
    const bool host = NetManager::Get().IsHost();
    if (host ? m_footGun : FootGunMap() && m_remoteWeapon[0] == "SFXWeapon_Heavy_MountedGun") return "the host is on the gun";
    if (m_hostSpecialMode) return "the host is in a special section";
    if (HostDowned() && !HostShepardDead()) return "the host is down too";
    return {};
}

bool SquadManager::SomebodyUpBefore(double deadlineMs) const {
    for (uint8_t s = 1; s < kMaxPlayers; ++s)
        if (m_footDownMs[s] > 0 && EngineBridge::NowMs() - m_footDownMs[s] < kFootGunUpMs + 6000.0 &&   // refused three times: no help from there
            (deadlineMs <= 0 || m_footDownMs[s] + kFootGunUpMs < deadlineMs)) return true;
    return false;
}

float SquadManager::SelfUpSeconds() const {
    if (m_mySelfUpMs <= 0 || !m_myVitals.downed || !NetManager::Get().IsClient()) return -1.0f;
    return static_cast<float>(std::max(0.0, (m_mySelfUpMs + kFootGunUpMs - EngineBridge::NowMs()) / 1000.0));
}

void SquadManager::FootGunDownTick(double now) {
    EngineBridge& eb = EngineBridge::Get();
    const bool solo = SoloMode::Get().GetsUp();   // v0.21.267
    for (uint8_t s = 1; s < kMaxPlayers; ++s) {
        APawn* p = m_claims[s] != SquadmateID::None && NetManager::Get().IsSlotReady(s) ? FindCompanion(m_claims[s]) : nullptr;
        if (!p || !eb.IsLiveObject(p) || eb.IsPendingKill(p) || !eb.IsDownOrDead(p)) { m_footDownMs[s] = m_footUpTryMs[s] = 0; continue; }
        if (m_footDownMs[s] <= 0) {
            const std::string why = HostCantHelp();   // v0.21.275
            if (why.empty() && !solo) continue;
            m_footDownMs[s] = now;
            m_footDownSolo[s] = why.empty();
            Log("SquadManager: Player " + std::to_string(s + 1) + "'s " + eb.NameWithNumber(p) + " is down" +
                (m_footDownSolo[s] ? " in the solo test mode" : ": " + why) + "; up again in 15 s");
        } else if (m_footDownSolo[s] && !solo) {  // switched off meanwhile: the host has to help after all
            m_footDownMs[s] = m_footUpTryMs[s] = 0;
            Log("SquadManager: Player " + std::to_string(s + 1) + "'s " + eb.NameWithNumber(p) + " stays down (the solo test mode's get-up is off)");
            continue;
        }
        if (now - m_footDownMs[s] < kFootGunUpMs || now < m_footUpTryMs[s]) continue;
        m_footUpTryMs[s] = now + 2000.0;
        Parms::Resurrect rr{ 1.0f, 0, 0 };
        const bool ok = eb.Call(p, "Resurrect", "SFXPawn_Henchman", &rr);
        Log("SquadManager: Player " + std::to_string(s + 1) + "'s " + eb.NameWithNumber(p) + " gets up after " +
            std::to_string(static_cast<int>((now - m_footDownMs[s]) / 1000.0)) + " s (" + (m_footDownSolo[s] ? "solo test mode" : "the host couldn't help") + ")" +
            (!ok ? ": Resurrect FAILED" : rr.ReturnValue ? "" : ": Resurrect refused"));
        if (ok && rr.ReturnValue) BroadcastVitals();
    }
}

void SquadManager::HostSpecialTick() {
    EngineBridge& eb = EngineBridge::Get();
    const int mode = eb.InMission() ? eb.CurrentGameMode() : -1;
    if (mode != m_lastHostMode) {
        if (eb.InMission() && mode >= 0) LogDebug("SquadManager: host game mode " + std::to_string(mode) + " on " + eb.MapName());
        m_lastHostMode = mode;
    }
    uint8_t special = SpecialModeName(mode) ? static_cast<uint8_t>(mode) : 0;
    // v0.21.254: beside this gun the players keep their squadmates, so it is no special section
    const bool footGun = eb.InMission() && FootGunMap() && eb.PlayerPawn() && eb.IsA(eb.PlayerPawn(), "SFXVehicle_MountedGun") &&
                         (!LondonMap() || ClaimedSquadHere());   // v0.21.256: no squadmate came: they watch, as before
    if (footGun != m_footGun) {
        m_footGun = footGun;
        for (uint8_t s = 0; s < kMaxPlayers; ++s) { m_footFreeTries[s] = 0; m_footFreeMs[s] = 0; }
        Log(footGun ? "SquadManager: the host mans the gun on " + eb.MapName() + "; the co-op players fight on as their squadmates"
                    : std::string("SquadManager: the host is off the gun"));
    }
    if (special == 1 && FootGunMap()) {
        const double now = EngineBridge::NowMs();
        if (footGun) { special = 0; m_footGunWaitMs = 0; }
        else {                                   // getting on or off: the mode and the pawn don't change on the same tick
            if (m_footGunWaitMs <= 0) m_footGunWaitMs = now;
            if (now - m_footGunWaitMs < 1000.0) special = m_hostSpecialMode;
        }
    } else m_footGunWaitMs = 0;
    if (special == m_hostSpecialMode) return;
    Log(special ? "SquadManager: host special section: " + std::string(SpecialModeName(special)) + " (game mode " +
                      std::to_string(special) + ") on " + eb.MapName() + "; clients watch, their squadmates use AI"
                : "SquadManager: host special section ended (" + HostSpecialSection() + "); clients take their squadmates back");
    m_hostSpecialMode = special;
    m_rosterDirty = true;
    // Stale client transforms must not freeze the squadmates again (ApplyRemoteTransforms skips them too).
    if (special) for (uint8_t s = 1; s < kMaxPlayers; ++s) { m_remote[s].Reset(); m_remoteRecvMs[s] = 0; }
}

// v0.18.1: the custom action BioPawn.SpecialMoveTo would start for this reach spec, or -1 (not a traversal).
static int TraversalAction(UObject* spec, UObject* start, UObject* end) {
    EngineBridge& eb = EngineBridge::Get();
    const char* cls = eb.Name(eb.ClassOf(spec));
    auto top = [&](UObject* n, size_t off) { return (Field<uint32_t>(n, off) & 1u) != 0; };
    if (!strcmp(cls, "MantleReachSpec")) {
        if (eb.IsA(end, "MantleMarker")) return CustomAction_ClimbFromBottom;
        if (eb.IsA(start, "MantleMarker")) return CustomAction_ClimbFromTop;
        return CustomAction_LargeMantle;
    }
    if (!strcmp(cls, "SFXLargeMantleReachSpec")) return CustomAction_LargeMantle;
    if (!strcmp(cls, "SFXLargeClimbReachSpec"))
        return eb.IsA(start, "SFXNav_LargeClimbNode") && top(start, ClimbNode_Flags) ? CustomAction_ClimbFromTop : CustomAction_ClimbFromBottom;
    if (!strcmp(cls, "SFXJumpDownReachSpec"))
        return eb.IsA(start, "SFXNav_JumpDownNode") && top(start, JumpDownNode_Flags) ? CustomAction_JumpDown : -1;
    if (!strcmp(cls, "SFXLadderReachSpec"))
        return eb.IsA(start, "SFXNav_LadderNode") && top(start, LadderNode_Flags) ? CustomAction_LadderDown : CustomAction_LadderUp;
    if (!strcmp(cls, "SFXClimbWallReachSpec"))
        return eb.Location(static_cast<AActor*>(start)).Z < eb.Location(static_cast<AActor*>(end)).Z ? CustomAction_ClimbWallUp : CustomAction_ClimbWallDown;
    // v0.18.4 (WORKLIST_2026-10-20d S6): gaps, boosts and leaps, as SpecialMoveTo_GapJump / _Boost / _Leap start them
    if (!strcmp(cls, "SFXJumpReachSpec")) return CustomAction_GapJump;
    if (!strcmp(cls, "SFXBoostReachSpec"))
        return eb.IsA(start, "SFXNav_BoostNode") && top(start, BoostNode_Flags) ? CustomAction_BoostDown : CustomAction_BoostUp;
    if (!strcmp(cls, "SFXLargeBoostReachSpec"))
        return eb.Location(static_cast<AActor*>(start)).Z > eb.Location(static_cast<AActor*>(end)).Z ? CustomAction_BoostDown : CustomAction_BoostUp;
    if (!strcmp(cls, "SFXLeapReachSpecHumanoid")) return CustomAction_LeapHumanoid;
    if (!strcmp(cls, "SFXLeapReachSpecLarge")) return CustomAction_LeapLarge;
    return -1;
}

void SquadManager::ProbeTraversal(const std::string& args) {
    EngineBridge& eb = EngineBridge::Get();
    APawn* me = m_possessed ? m_possessed : eb.PlayerPawn();
    TArray<UObject*>* objs = eb.GObjects();
    if (!me || !objs || !objs->Data) { Log("SquadManager: traversal: no pawn"); return; }
    UClass* mantleCls = eb.FindClass("SFXNav_LargeMantleNode");
    UClass* climbCls = eb.FindClass("SFXNav_LargeClimbNode");
    const FVector at = eb.Location(me);
    struct N { UObject* node; UObject* dest; float d; bool mantle; };
    std::vector<N> nodes;
    for (int i = 0; i < objs->Count; ++i) {
        UObject* o = objs->Data[i];
        if (!o || eb.IsPendingKill(o)) continue;
        const bool mantle = mantleCls && eb.IsA(o, mantleCls);
        if (!mantle && !(climbCls && eb.IsA(o, climbCls))) continue;
        if (Field<UObject*>(o, Actor_WorldInfo) != eb.WorldInfo()) continue;
        UObject* dest = Field<UObject*>(o, mantle ? MantleNode_MantleDest : ClimbNode_ClimbDest);
        if (!dest || eb.IsPendingKill(dest)) continue;
        nodes.push_back({ o, dest, (eb.Location(static_cast<AActor*>(o)) - at).Size(), mantle });
    }
    std::sort(nodes.begin(), nodes.end(), [](const N& a, const N& b) { return a.d < b.d; });
    std::string list;
    for (size_t i = 0; i < nodes.size() && i < 5; ++i)
        list += "\n    " + eb.NameWithNumber(nodes[i].node) + " " + std::to_string(static_cast<int>(nodes[i].d)) + " units -> " + eb.NameWithNumber(nodes[i].dest);
    Log("SquadManager: traversal: " + std::to_string(nodes.size()) + " large mantle/climb nodes with a destination; nearest to " + eb.NameWithNumber(me) + ":" + list +
        " (the action key also takes MantleMarker, jump-down, ladder and wall-climb paths; `traversal try` tries it)");
    if (args == "try") { TryTraversal(me); return; }
    // v0.18.52 (000623: W51-2 needs a start at SFXNav_JumpDownNode_8's ledge): "goto <nav point>" puts us at that point's path
    const std::string want = args.rfind("goto ", 0) == 0 ? args.substr(5) : std::string();
    if (args != "goto" && want.empty()) return;
    if (nodes.empty() || !want.empty()) {
        // v0.18.1: no large nodes (Save_0009): the nearest nav point with a climb/mantle/ladder/jump-down spec.
        UClass* navCls = eb.FindClass("NavigationPoint");
        UObject* bestStart = nullptr;
        UObject* bestEnd = nullptr;
        UObject* bestSpec = nullptr;
        float bestD = 6000.0f;
        for (int i = 0; navCls && i < objs->Count; ++i) {
            UObject* o = objs->Data[i];
            if (!o || !eb.IsA(o, navCls) || eb.IsPendingKill(o) || Field<UObject*>(o, Actor_WorldInfo) != eb.WorldInfo()) continue;
            if (!want.empty() && eb.NameWithNumber(o) != want) continue;
            const float d = (eb.Location(static_cast<AActor*>(o)) - at).Size();
            if (want.empty() && d >= bestD) continue;
            auto& specs = Field<TArray<UObject*>>(o, NavPoint_PathList);
            for (int k = 0; specs.Data && k < std::min(specs.Count, 64); ++k) {
                UObject* spec = specs.Data[k];
                if (!spec || eb.IsPendingKill(spec)) continue;
                UObject* end = Field<UObject*>(spec, ReachSpec_EndActor);
                if (!end || eb.IsPendingKill(end) || !eb.IsA(end, "Actor") || TraversalAction(spec, o, end) < 0) continue;
                bestStart = o; bestEnd = end; bestSpec = spec; bestD = d;
                break;
            }
        }
        if (!bestStart) {
            Log(want.empty() ? std::string("SquadManager: traversal goto: no climb/mantle/ladder/jump-down path within 6000 units")
                             : "SquadManager: traversal goto: no nav point " + want + " in this world with a climb/mantle/ladder/jump path");
            return;
        }
        const FVector n = eb.Location(static_cast<AActor*>(bestStart));
        FVector dir = eb.Location(static_cast<AActor*>(bestEnd)) - n;
        dir.Z = 0.0f;
        const float len = std::max(dir.Size2D(), 1.0f);
        const FVector spot(n.X - dir.X / len * 30.0f, n.Y - dir.Y / len * 30.0f, n.Z + 20.0f);
        const int32_t yaw = static_cast<int32_t>(std::atan2(dir.Y, dir.X) * (65536.0 / 6.283185307179586));
        Parms::SetLocation loc{ { spot.X, spot.Y, spot.Z }, 0, 0 };
        eb.Call(me, "SetLocation", "Actor", &loc);
        Parms::SetRotation r{ { 0, yaw, 0 }, 0 };
        eb.Call(me, "SetRotation", "Actor", &r);
        if (UObject* pc = eb.PC()) eb.Call(pc, "SetRotation", "Actor", &r);
        Log("SquadManager: traversal goto: " + eb.NameWithNumber(me) + " put at " + eb.NameWithNumber(bestStart) + " (" + eb.Name(eb.ClassOf(bestSpec)) +
            " to " + eb.NameWithNumber(bestEnd) + ", " + std::to_string(static_cast<int>(bestD)) + " units away): " + (loc.ReturnValue ? "OK" : "SetLocation refused"));
        return;
    }
    const FVector n = eb.Location(static_cast<AActor*>(nodes[0].node));
    FVector dir = eb.Location(static_cast<AActor*>(nodes[0].dest)) - n;
    dir.Z = 0.0f;
    const float len = std::max(dir.Size2D(), 1.0f);
    const FVector spot(n.X - dir.X / len * 60.0f, n.Y - dir.Y / len * 60.0f, n.Z + 20.0f);
    const int32_t yaw = static_cast<int32_t>(std::atan2(dir.Y, dir.X) * (65536.0 / 6.283185307179586));
    Parms::SetLocation loc{ { spot.X, spot.Y, spot.Z }, 0, 0 };
    eb.Call(me, "SetLocation", "Actor", &loc);
    Parms::SetRotation r{ { 0, yaw, 0 }, 0 };
    eb.Call(me, "SetRotation", "Actor", &r);
    if (UObject* pc = eb.PC()) eb.Call(pc, "SetRotation", "Actor", &r);
    Log("SquadManager: traversal goto: " + eb.NameWithNumber(me) + " put 60 units before " + eb.NameWithNumber(nodes[0].node) + " facing " +
        eb.NameWithNumber(nodes[0].dest) + ": " + (loc.ReturnValue ? "OK" : "SetLocation refused"));
}

// v0.18.49 (the 2 Nov session, "back against the wall then releases"): in cover the pawn faces out of the wall, so its yaw
// pointed every search away from the climb; the camera (the PlayerController's rotation) looks where the player means to go.
static FVector ViewFacing(APawn* me) {
    EngineBridge& eb = EngineBridge::Get();
    UObject* pc = eb.PC();
    const FRotator r = pc && eb.IsLiveObject(pc) ? eb.Rotation(static_cast<AActor*>(pc)) : eb.Rotation(me);
    const double yaw = r.Yaw * (6.283185307179586 / 65536.0);
    return FVector(static_cast<float>(std::cos(yaw)), static_cast<float>(std::sin(yaw)), 0.0f);
}

// v0.18.49: whether this pawn has a class for custom action `ca` (a henchman has no ClimbFromTop, 34)
static bool HasCustomAction(APawn* me, int ca) {
    auto& classes = Field<TArray<UObject*>>(me, BioPawn_CustomActionClasses);
    return classes.Data && ca >= 0 && ca < classes.Count && classes.Data[ca];
}

// v0.18.49: our traversal is over (finished, replaced or refused): the PC keeps no stale path. SFXCustomAction_ReachSpecMove.
// InternalCanDoCustomAction (SFXGame.txt 163002) takes Controller.CurrentPath as its MovementPath when it has none, so the
// game's own cover climb on the next press ran our last path (2 Nov 21:49:11: the path back down from MantleMarker_82).
void SquadManager::ClearOurClimb(APawn* me) {
    (void)me;
    if (UObject* pc = EngineBridge::Get().PC()) {
        if (!m_ourClimbSpec || Field<UObject*>(pc, Controller_CurrentPath) == m_ourClimbSpec) {
            Field<UObject*>(pc, Controller_CurrentPath) = nullptr;
            Field<UObject*>(pc, Controller_MoveTarget) = nullptr;
        }
    }
    m_ourClimbSpec = nullptr;
    m_ourClimbEnd = nullptr;
    m_ourClimbAtMs = 0;
    m_ourClimbAction = 0;
}

// v0.18.1 (X18): any traversal the AI would take from here. BioPawn.SpecialMoveTo picks the move from the class of the
// reach spec it is on (Controller.CurrentPath) and starts a custom action; the special-move functions themselves need an
// SFXAI_Core controller, so we do their part for the PlayerController: CurrentPath, MoveTarget, the custom action.
bool SquadManager::TryTraversal(APawn* me) {
    EngineBridge& eb = EngineBridge::Get();
    UObject* pc = eb.PC();
    UClass* navCls = eb.FindClass("NavigationPoint");
    TArray<UObject*>* objs = eb.GObjects();
    if (!pc || !objs || !objs->Data || !navCls) return false;
    // v0.18.4 (S6) started the game's cover mantle / climb (custom action 31 / 33) here with no path; v0.18.49: removed. The
    // henchman's classes for those ids are reach-spec moves (SFXCustomAction_ReachSpecMove), which need the path below.
    ClearOurClimb(me);
    const FVector at = eb.Location(me);
    const FVector facing = ViewFacing(me);     // v0.18.49: the camera's direction (in cover the pawn faces out of the wall)
    struct Cand { UObject* spec; UObject* start; UObject* end; int ca; float d; float len; };
    std::vector<Cand> cands;                    // v0.18.49: every usable path in front, nearest first (a refused one tries the next)
    std::string missing;                        // v0.18.49: paths this pawn has no custom action for (left out)
    std::string passed;                         // v0.18.50: paths whose start is behind us or whose end we're nearer (left out)
    std::string farDrops;                       // v0.18.51: jump-downs whose ledge is over 100 units away (left out)
    const float range = 250.0f;                 // v0.18.4 (S6): was 150 units and 45 degrees
    int starts = 0;
    std::string unused;                         // v0.18.4 (S6): custom paths here we don't take (logged)
    std::string behind;                         // v0.18.6 (T6): usable paths here that don't point where we face
    std::string tooShort;                       // v0.18.22 (S11.2): paths whose ends are under 48 units apart
    UClass* customSpec = eb.FindClass("SFXCustomReachSpec");
    for (int i = 0; i < objs->Count; ++i) {
        UObject* o = objs->Data[i];
        if (!o || !eb.IsA(o, navCls) || eb.IsPendingKill(o)) continue;
        if (Field<UObject*>(o, Actor_WorldInfo) != eb.WorldInfo()) continue;
        const FVector n = eb.Location(static_cast<AActor*>(o));
        const FVector d = n - at;
        if (std::fabs(d.Z) > 150.0f || d.Size2D() >= range) continue;
        ++starts;
        auto& specs = Field<TArray<UObject*>>(o, NavPoint_PathList);
        for (int k = 0; specs.Data && k < std::min(specs.Count, 64); ++k) {
            UObject* spec = specs.Data[k];
            if (!spec || eb.IsPendingKill(spec)) continue;
            UObject* end = Field<UObject*>(spec, ReachSpec_EndActor);
            if (!end || eb.IsPendingKill(end) || !eb.IsA(end, "Actor")) continue;
            const int ca = TraversalAction(spec, o, end);
            if (ca < 0) {
                const std::string c = eb.Name(eb.ClassOf(spec));
                if (customSpec && eb.IsA(spec, customSpec) && unused.find(c) == std::string::npos && unused.size() < 200) unused += (unused.empty() ? "" : ", ") + c;
                continue;
            }
            // v0.18.22 (WORKLIST_2026-10-27 S11.2, 21:18 outside the cafeteria: SFXNav_JumpNode_15 -> _14 started custom
            // action 28 and ended in 1 s with no move): a path whose ends are this close goes nowhere
            const float specLen = (eb.Location(static_cast<AActor*>(end)) - n).Size();
            if (specLen < 48.0f) {
                if (tooShort.size() < 200) tooShort += (tooShort.empty() ? "" : ", ") + eb.NameWithNumber(o) + " -> " + eb.NameWithNumber(end) +
                                                       " (" + std::to_string(static_cast<int>(specLen)) + " units)";
                continue;
            }
            FVector dir = eb.Location(static_cast<AActor*>(end)) - n;
            dir.Z = 0.0f;
            const float len = dir.Size2D();
            if (len > 1.0f && (dir.X * facing.X + dir.Y * facing.Y) / len < 0.5f) {   // within 60 degrees of facing (straight up/down: any)
                // v0.18.6 (T6, the cafeteria wall that jumps one way only): the paths here that point elsewhere are named
                if (behind.size() < 300) {
                    const double deg = std::acos(std::max(-1.0f, std::min(1.0f, (dir.X * facing.X + dir.Y * facing.Y) / len))) * 57.29578;
                    behind += (behind.empty() ? "" : ", ") + std::string(eb.Name(eb.ClassOf(spec))) + " " + eb.NameWithNumber(o) + " -> " +
                              eb.NameWithNumber(end) + " (" + std::to_string(static_cast<int>(deg)) + " deg off)";
                }
                continue;
            }
            // v0.18.49 (2 Nov 21:49:09/:14: MantleMarker_82 -> CoverSlotMarker_365, the way back down, refused twice with "this
            // pawn has no custom action 34" and took the press): a path this pawn can't take is left out
            if (!HasCustomAction(me, ca)) {
                if (missing.size() < 200) missing += (missing.empty() ? "" : ", ") + eb.NameWithNumber(o) + " -> " + eb.NameWithNumber(end) +
                                                     " (custom action " + std::to_string(ca) + ")";
                continue;
            }
            // v0.18.50 (000617 00:32:10: on top, a press re-took CoverSlotMarker_369 -> MantleMarker_84, the wall just climbed,
            // its start 99 units behind her): a path whose start is behind us (past 40 units) or whose end is nearer than its
            // start is one we've already taken
            {
                const float ds = d.Size2D();
                FVector de = eb.Location(static_cast<AActor*>(end)) - at;
                de.Z = 0.0f;
                const bool startBehind = ds > 40.0f && (d.X * facing.X + d.Y * facing.Y) < 0.0f;
                if (startBehind || de.Size2D() < ds) {
                    if (passed.size() < 200) passed += (passed.empty() ? "" : ", ") + eb.NameWithNumber(o) + " -> " + eb.NameWithNumber(end) +
                                                       " (start " + std::to_string(static_cast<int>(ds)) + (startBehind ? " units behind" : " units away") +
                                                       ", end " + std::to_string(static_cast<int>(de.Size2D())) + ")";
                    continue;
                }
            }
            // v0.18.51 (000620: on top, a press took SFXNav_JumpDownNode_8 -> _9 151 units away and put Liara back on the floor):
            // a jump down is taken only at its ledge
            if (ca == CustomAction_JumpDown && d.Size2D() > 100.0f) {
                if (farDrops.size() < 200) farDrops += (farDrops.empty() ? "" : ", ") + eb.NameWithNumber(o) + " -> " + eb.NameWithNumber(end) +
                                                       " (" + std::to_string(static_cast<int>(d.Size2D())) + " units)";
                continue;
            }
            cands.push_back({ spec, o, end, ca, d.Size2D(), specLen });
        }
    }
    if (cands.empty()) {
        Log("SquadManager: no climb, mantle, ladder, jump, boost or leap path within 250 units in front of " + eb.NameWithNumber(me) +
            " (" + std::to_string(starts) + " nav points near" + (unused.empty() ? "" : "; custom paths here we don't take: " + unused) +
            (behind.empty() ? "" : "; paths here that point elsewhere: " + behind) + (tooShort.empty() ? "" : "; paths too short to take: " + tooShort) +
            (missing.empty() ? "" : "; paths this pawn has no move for: " + missing) +
            (passed.empty() ? "" : "; paths already behind us: " + passed) +
            (farDrops.empty() ? "" : "; jump-downs too far from their ledge: " + farDrops) + ")");
        return false;
    }
    if (!passed.empty()) Log("SquadManager: paths left out for " + eb.NameWithNumber(me) + " (already behind us): " + passed);
    if (!farDrops.empty()) Log("SquadManager: jump-downs left out for " + eb.NameWithNumber(me) + " (over 100 units from their ledge): " + farDrops);
    std::sort(cands.begin(), cands.end(), [](const Cand& a, const Cand& b) { return a.d < b.d; });
    for (size_t i = 0; i < cands.size() && i < 3; ++i) {
        const Cand& c = cands[i];
        Field<UObject*>(pc, Controller_CurrentPath) = c.spec;
        Field<UObject*>(pc, Controller_MoveTarget) = c.end;
        Parms::StartCustomAction s{ c.ca, nullptr, 0u, 0, 0u };
        eb.Call(me, "StartCustomAction", "BioPawn", &s);
        Log("SquadManager: " + eb.NameWithNumber(me) + " takes " + eb.Name(eb.ClassOf(c.spec)) + " " + eb.NameWithNumber(c.start) + " -> " +
            eb.NameWithNumber(c.end) + " (" + std::to_string(static_cast<int>(c.d)) + " units from us, " + std::to_string(static_cast<int>(c.len)) +
            " long; custom action " + std::to_string(c.ca) + "): " +
            (s.ReturnValue ? "started" : "refused (" + WhyActionRefused(me, c.ca) + ")"));
        if (s.ReturnValue) {
            m_ourClimbSpec = c.spec;
            m_ourClimbEnd = c.end;
            m_ourClimbAtMs = EngineBridge::NowMs();
            m_ourClimbAction = c.ca;
            return true;
        }
        Field<UObject*>(pc, Controller_CurrentPath) = nullptr;    // v0.18.49: never leave a refused path behind
        Field<UObject*>(pc, Controller_MoveTarget) = nullptr;
    }
    return false;
}

// v0.18.8b (WORKLIST_2026-10-22c M1): why BioPawn.StartCustomAction said no, from what can be read: no class for that
// action on this pawn, busy with another, the cover it needs, its physics.
std::string SquadManager::WhyActionRefused(APawn* me, int ca) {
    EngineBridge& eb = EngineBridge::Get();
    if (!me || !eb.IsLiveObject(me) || !eb.IsA(me, "BioPawn")) return "no pawn";
    auto& classes = Field<TArray<UObject*>>(me, BioPawn_CustomActionClasses);
    if (!classes.Data || ca < 0 || ca >= classes.Count || !classes.Data[ca]) return "this pawn has no custom action " + std::to_string(ca);
    std::string why;
    const int busy = Field<int32_t>(me, BioPawn_CurrentCustomAction);
    if (busy) why = "busy with custom action " + std::to_string(busy);
    const uint8_t cover = Field<uint8_t>(me, BioPawn_CoverType);
    const bool inCover = Field<UObject*>(me, BioPawn_CurrentLink) != nullptr;
    why += std::string(why.empty() ? "" : ", ") + (inCover ? "cover type " + std::to_string(cover) : std::string("not in cover"));
    why += ", physics " + std::to_string(Field<uint8_t>(me, Actor_Physics)) + ", class " + eb.Name(classes.Data[ca]);
    return why;
}

// v0.18.6 (T6): the end of the nearest mantle or climb path in front of the pawn (the reach specs a cover climb uses).
UObject* SquadManager::FindTraversalEnd(APawn* me, float range, std::string* what) {
    EngineBridge& eb = EngineBridge::Get();
    UClass* navCls = eb.FindClass("NavigationPoint");
    TArray<UObject*>* objs = eb.GObjects();
    if (!navCls || !objs || !objs->Data) return nullptr;
    const FVector at = eb.Location(me);
    const FVector facing = ViewFacing(me);     // v0.18.49: in cover the pawn faced out of the wall ("no climb or mantle end near")
    UObject* best = nullptr;
    float bestD = range;
    for (int i = 0; i < objs->Count; ++i) {
        UObject* o = objs->Data[i];
        if (!o || !eb.IsA(o, navCls) || eb.IsPendingKill(o) || Field<UObject*>(o, Actor_WorldInfo) != eb.WorldInfo()) continue;
        const FVector n = eb.Location(static_cast<AActor*>(o));
        if (std::fabs(n.Z - at.Z) > 200.0f || (n - at).Size2D() >= bestD) continue;
        auto& specs = Field<TArray<UObject*>>(o, NavPoint_PathList);
        for (int k = 0; specs.Data && k < std::min(specs.Count, 64); ++k) {
            UObject* spec = specs.Data[k];
            if (!spec || eb.IsPendingKill(spec)) continue;
            const char* cls = eb.Name(eb.ClassOf(spec));
            if (!strstr(cls, "Mantle") && !strstr(cls, "Climb")) continue;
            UObject* end = Field<UObject*>(spec, ReachSpec_EndActor);
            if (!end || eb.IsPendingKill(end) || !eb.IsA(end, "Actor")) continue;
            FVector dir = eb.Location(static_cast<AActor*>(end)) - at;
            // v0.18.8b (WORKLIST_2026-10-22c M1, "the second level climb glitches down to before the first"): a mantle or
            // climb goes up or across, never down; an end below us is the level we climbed from
            if (dir.Z < -40.0f) continue;
            dir.Z = 0.0f;
            const float len = dir.Size2D();
            if (len < 40.0f || (dir.X * facing.X + dir.Y * facing.Y) / len < 0.5f) continue;   // ahead of us, not where we stand
            best = end;
            bestD = (n - at).Size2D();
            if (what) *what = eb.NameWithNumber(end) + " (" + cls + " from " + eb.NameWithNumber(o) + ")";
        }
    }
    return best;
}

// v0.21.69 (the user's two-PC run on v0.21.68, 12 Dec: Liara picked up the M-451 Firestorm, T-posed and couldn't fire it; me3-qa
// 002669 reproduced it, Garrus in 002594 is fine): SFXCustomAction_DrawWeapon (SFXGame.txt #25760) plays BS_Draw (CB_Draw) and ends
// only on that animation's end notification; when PlayBodyStance finds no CB_Draw for the weapon here it returns 0, no notification
// is asked for, and the action never ends: StopCustomAction (which calls the weapon's EquipFinished) never runs, so the weapon can't
// fire, and the stance shows the bind pose. Garrus's draw of the same weapon ends after ~1.1 s, a normal draw after ~0.4 s. A draw
// of the squadmate we control that runs 3 s is ended the game's way (BioPawn.EndCustomAction -> StopCustomAction -> EquipFinished).
// Its anim sets are logged with the ones holding a CB_Draw, beside the host's Shepard copy's, for the T-pose that may stay.
void SquadManager::EndStuckDraw(APawn* me, double now) {
    EngineBridge& eb = EngineBridge::Get();
    // v0.21.70 (me3-qa 002675: the draw ends now and the Firestorm fires, Liara still T-poses; v0.21.69's set line skipped 7 of her
    // 11 slots and named no Shepard copy, PlayerPawn being ours on a client): every slot is logged, at the draw's start and when it
    // is ended, beside the host's Shepard copy and the other squadmates
    auto setsOf = [&](APawn* p) {
        UObject* mesh = p && eb.IsLiveObject(p) ? Field<UObject*>(p, Pawn_Mesh) : nullptr;
        if (!mesh || !eb.IsLiveObject(mesh)) return std::string("no mesh");
        auto& sets = Field<TArray<UObject*>>(mesh, SkelComp_AnimSets);
        std::string all, draw;
        for (int i = 0; sets.Data && i < sets.Count && i < 64; ++i) {
            UObject* s = sets.Data[i];
            std::string e = "[" + std::to_string(i) + "] ";
            if (!s) e += "None";
            else if (!eb.IsLiveObject(s)) { char b[40]; snprintf(b, sizeof(b), "not live %p", static_cast<void*>(s)); e += b; }
            else {
                auto& seqs = Field<TArray<UObject*>>(s, AnimSet_Sequences);
                std::string first;
                for (int j = 0; seqs.Data && j < seqs.Count && j < 1024; ++j) {
                    UObject* q = seqs.Data[j];
                    if (!q || !eb.IsLiveObject(q)) continue;
                    const std::string sn = eb.FNameToString(Field<FNameRaw>(q, AnimSequence_SequenceName));
                    if (first.empty()) first = sn;
                    if (sn.find("Draw") != std::string::npos && draw.size() < 700) draw += (draw.empty() ? "" : ", ") + std::to_string(i) + ":" + sn;
                }
                e += eb.FullPath(s, 2) + " (" + eb.Name(eb.ClassOf(s)) + ", " + std::to_string(seqs.Data ? seqs.Count : 0) + " seqs" +
                     (first.empty() ? "" : ", first " + first) + ")";
            }
            if (all.size() < 1600) all += (all.empty() ? "" : "; ") + e;
        }
        return std::to_string(sets.Data ? sets.Count : 0) + " slots: " + all + " | draw sequences: " + (draw.empty() ? std::string("none") : draw);
    };
    auto report = [&](const char* when) {
        if (m_drawEndLogs++ >= 8) return;
        Log(std::string("SquadManager: anim sets ") + when + ", our " + eb.NameWithNumber(me) + ": " + setsOf(me));
        if (m_hostShepardPuppet && m_hostShepardPuppet != me && eb.IsLiveObject(m_hostShepardPuppet))
            Log(std::string("SquadManager: anim sets ") + when + ", the host's Shepard copy " + eb.NameWithNumber(m_hostShepardPuppet) + ": " + setsOf(m_hostShepardPuppet));
        for (SquadmateID id : { SquadmateID::Garrus, SquadmateID::Liara }) {
            APawn* o = FindCompanion(id);
            if (o && o != me && eb.IsLiveObject(o)) Log(std::string("SquadManager: anim sets ") + when + ", " + eb.NameWithNumber(o) + ": " + setsOf(o));
        }
    };
    UObject* w = Field<UObject*>(me, Pawn_Weapon);
    const bool heavy = w && eb.IsLiveObject(w) && IsHeavyWeaponClass(eb.ClassOf(w));
    if (heavy && m_actionAtMs > 0 && m_drawStartLogFor != m_actionAtMs && now - m_actionAtMs > 300.0) {
        m_drawStartLogFor = m_actionAtMs;
        report("0.3 s into a heavy weapon's draw");
    }
    if (m_actionAtMs <= 0 || now - m_actionAtMs < 3000.0 || m_drawEndedFor == m_actionAtMs) return;
    m_drawEndedFor = m_actionAtMs;
    const std::string weapon = w && eb.IsLiveObject(w) ? eb.Name(eb.ClassOf(w)) : std::string("none");
    Parms::NoParms np{};
    const bool called = eb.Call(me, "EndCustomAction", "BioPawn", &np);
    const int32_t after = Field<int32_t>(me, BioPawn_CurrentCustomAction);
    Log("SquadManager: our " + eb.NameWithNumber(me) + "'s weapon draw (custom action 12) still runs after " +
        std::to_string(static_cast<int>(now - m_actionAtMs)) + " ms with " + weapon + " (the game found no draw animation for it?): ended by hand: " +
        (!called ? "EndCustomAction FAILED" : after == 0 ? "OK" : "custom action now " + std::to_string(after)));
    report("after the draw was ended");
}

void SquadManager::TraversalWatch(double now) {
    EngineBridge& eb = EngineBridge::Get();
    APawn* me = m_possessed;
    if (!me || eb.IsPendingKill(me) || !eb.IsA(me, "BioPawn")) { m_lastAction = -1; m_pressAtMs = 0; m_wasFalling = false; return; }
    const int32_t action = Field<int32_t>(me, BioPawn_CurrentCustomAction);
    auto state = [&]() {
        char b[200];
        const FVector v = eb.Velocity(me);
        const FVector at = eb.Location(me);              // v0.18.114 (S6)
        snprintf(b, sizeof(b), "physics %u, speed %.0f, %s, custom action %d, at %.0f %.0f %.0f", static_cast<unsigned>(Field<uint8_t>(me, Actor_Physics)),
                 v.Size(), Field<UObject*>(me, BioPawn_CurrentLink) ? "in cover" : "not in cover", action, at.X, at.Y, at.Z);
        return std::string(b);
    };
    // v0.18.53 (3 Nov session A2/A3, "crouch, then teleport": 11 of 20 mantles moved 0 units in 1 s and were finished by hand):
    // a climb with bAlignPawnBeforeMove first asks the controller for a precise move to the path's start
    // (SFXCustomAction_ProceduralMoveBase.StartCustomAction -> PreAlignPawnLocation -> SetReachPreciseDestination), and only
    // its ReachedPrecisePosition event plays the start animation (SFXGame.txt 162558). Our PlayerController never makes that
    // AI move, so 150 ms into our own climb, still in its sync stage, the pawn is put on the start and the event is called.
    // v0.18.55 (000652: every kick was left out, "it is a SFXCustomAction_AIMantleUp, no ProceduralMoveBase"): a henchman's
    // mantle is SFXGameContent's SFXCustomAction_SimpleMoveBase (AIMantleUp), which aligns the same way (StartCustomAction ->
    // SetReachPreciseDestination(MovementPath.Start), a 3 s DestTimeout, ReachedPrecisePosition -> PlayStartAnimation). Only
    // starts 0 units off played (366/370/371); 364, 5 units off, stood 1 s. Its start animation sets MovePhysics, so a pawn
    // without it has not started yet.
    // Two steps: at 150 ms the pawn is put on the start and turned toward the end (the game's own precise-move check may then
    // pass, as for the 0-unit starts); at 450 ms, if the start animation still hasn't played, ReachedPrecisePosition is called.
    // v0.18.56 (000659: the 0-unit starts were still at physics 1 at 455 ms, as the action turns the pawn for 0.5 s first
    // (SetFacePreciseRotation(..., 0.5)), and 364's climb, started at 465 ms, was cut by the 1 s hand-finish check 0.55 s later):
    // step 2 runs at 700 ms, and the hand-finish check counts its second from step 2.
    const bool alignStep1 = !m_alignKicked && now - m_ourClimbAtMs > 150.0;
    const bool alignStep2 = m_alignKicked && !m_alignCalled && now - m_ourClimbAtMs > 700.0;
    if (m_ourClimbSpec && action == m_ourClimbAction && action != 0 && (alignStep1 || alignStep2)) {
        if (alignStep1) m_alignKicked = true;
        else m_alignCalled = true;
        auto& acts = Field<TArray<UObject*>>(me, BioPawn_CustomActions);
        UObject* ca = acts.Data && action < acts.Count ? acts.Data[action] : nullptr;
        const bool live = ca && eb.IsLiveObject(ca);
        const bool proc = live && eb.IsA(ca, "SFXCustomAction_ProceduralMoveBase");
        const bool simple = live && !proc && eb.IsA(ca, "SFXCustomAction_SimpleMoveBase");
        const bool align = proc ? (Field<uint32_t>(ca, ProcMove_Flags174) & ProcMove_bAlignPawnBeforeMove) != 0
                         : simple ? (Field<uint32_t>(ca, SimpleMove_Flags144) & SimpleMove_bAlignPawnBeforeMove) != 0 : false;
        const uint8_t movePhys = simple ? Field<uint8_t>(ca, SimpleMove_MovePhysics) : 0;
        auto notStarted = [&]() {
            if (proc) return Field<uint8_t>(ca, ProcMove_MoveStage) == ProcMove_StageSync;
            return Field<uint8_t>(me, Actor_Physics) != movePhys;
        };
        char info[128] = "";
        if (proc) snprintf(info, sizeof(info), " (%s, flags174 0x%08X, stage %u)", eb.Name(eb.ClassOf(ca)), Field<uint32_t>(ca, ProcMove_Flags174),
                           static_cast<unsigned>(Field<uint8_t>(ca, ProcMove_MoveStage)));
        else if (simple) snprintf(info, sizeof(info), " (%s, flags144 0x%08X, move physics %u, physics %u)", eb.Name(eb.ClassOf(ca)),
                                  Field<uint32_t>(ca, SimpleMove_Flags144), static_cast<unsigned>(movePhys), static_cast<unsigned>(Field<uint8_t>(me, Actor_Physics)));
        if ((proc || simple) && align && notStarted() && alignStep1) {
            UObject* path = proc ? (eb.IsA(ca, "SFXCustomAction_ReachSpecMove") ? Field<UObject*>(ca, ReachSpecMove_MovementPath) : nullptr)
                                 : Field<UObject*>(ca, SimpleMove_MovementPath);
            UObject* start = path && eb.IsLiveObject(path) ? Field<UObject*>(path, ReachSpec_Start) : nullptr;
            UObject* end = path && eb.IsLiveObject(path) ? Field<UObject*>(path, ReachSpec_EndActor) : nullptr;
            std::string moved = "no start to stand on";
            if (start && eb.IsLiveObject(start)) {
                const FVector s = eb.Location(static_cast<AActor*>(start));
                const FVector at = eb.Location(me);
                const float d = (s - at).Size2D();
                if (d < 1.0f) moved = "already on its start";
                else if (d <= 120.0f) {
                    Parms::SetLocation loc{ { s.X, s.Y, at.Z }, 0, 0 };
                    eb.Call(me, "SetLocation", "Actor", &loc);
                    moved = "put on its start (" + std::to_string(static_cast<int>(d)) + " units)" + (loc.ReturnValue ? "" : " REFUSED");
                } else moved = "its start is " + std::to_string(static_cast<int>(d)) + " units away (left where it is)";
                // the precise rotation the action asked for (SetFacePreciseRotation toward the path's end)
                if (end && eb.IsLiveObject(end) && eb.IsA(end, "Actor")) {
                    const FVector e = eb.Location(static_cast<AActor*>(end));
                    const float yaw = std::atan2(e.Y - s.Y, e.X - s.X) * 32768.0f / 3.14159265f;
                    FRotator r = eb.Rotation(me);
                    Parms::SetRotation rp{ { r.Pitch, static_cast<int32_t>(yaw), r.Roll }, 0 };
                    eb.Call(me, "SetRotation", "Actor", &rp);
                }
            }
            if (m_alignLogs++ < 40)
                Log("SquadManager: our " + eb.NameWithNumber(me) + "'s custom action " + std::to_string(action) + " waits for the AI's precise move to its start; " +
                    moved + ", facing its end" + info);
        } else if (alignStep2 && (proc || simple) && align) {
            const bool waiting = notStarted();
            if (waiting) eb.Call(ca, "ReachedPrecisePosition", proc ? "SFXCustomAction_ProceduralMoveBase" : "SFXCustomAction_SimpleMoveBase", nullptr);
            if (m_climbSinceMs > 0 && !m_climbRescued) { m_climbSinceMs = now; m_climbFrom = eb.Location(me); }   // v0.18.56
            if (m_alignLogs++ < 40)
                Log("SquadManager: our " + eb.NameWithNumber(me) + "'s custom action " + std::to_string(action) + " at " +
                    std::to_string(static_cast<int>(now - m_ourClimbAtMs)) + " ms: " +
                    (waiting ? std::string("still not started, ReachedPrecisePosition called: ") + (notStarted() ? "it still hasn't started" : "its animation starts")
                             : std::string("its start animation played by itself")) + info);
        } else if (alignStep1 && m_alignLogs++ < 40) {
            // v0.18.54 (000647, W53-4: no kick line in 4 climbs): say which check left the kick out
            std::string why;
            if (!acts.Data) why = "the pawn has no CustomActions array";
            else if (action >= acts.Count) why = "action " + std::to_string(action) + " is past its CustomActions array (" + std::to_string(acts.Count) + ")";
            else if (!ca) why = "its CustomActions[" + std::to_string(action) + "] is empty";
            else if (!live) why = "its CustomActions[" + std::to_string(action) + "] is no live object";
            else if (!proc && !simple) why = "it is a " + std::string(eb.Name(eb.ClassOf(ca))) + ", neither ProceduralMoveBase nor SimpleMoveBase";
            else if (!align) why = "bAlignPawnBeforeMove is off";
            else why = "its start animation already plays";
            Log("SquadManager: our " + eb.NameWithNumber(me) + "'s custom action " + std::to_string(action) + " at " +
                std::to_string(static_cast<int>(now - m_ourClimbAtMs)) + " ms: no precise-move kick: " + why + info);
        }
    }
    if (action == 0) { m_alignKicked = false; m_alignCalled = false; }
    // v0.18.6 (T6): a cover mantle or climb that doesn't move our squadmate within 0.7 s (its body stance didn't play, or
    // its root motion didn't take under a PlayerController) is finished by hand: onto the nav point the climb leads to.
    if ((action == CustomAction_CoverMantle || action == CustomAction_CoverClimb) && action != m_lastAction) {
        m_climbFrom = eb.Location(me);
        m_climbSinceMs = now;
        m_climbRescued = false;
    }
    // v0.18.8b (22c M1): 1 s (was 0.7 s; our input watchdog no longer resets the climb's own move block mid-climb)
    if ((action == CustomAction_CoverMantle || action == CustomAction_CoverClimb) && !m_climbRescued && m_climbSinceMs > 0 && now - m_climbSinceMs > 1000.0) {
        m_climbRescued = true;
        const float moved = (eb.Location(me) - m_climbFrom).Size();
        if (moved < 20.0f) {
            std::string what;
            UObject* end = nullptr;
            if (m_ourClimbEnd && eb.IsLiveObject(m_ourClimbEnd)) {      // v0.18.49: the end of the path we started
                end = m_ourClimbEnd;
                what = eb.NameWithNumber(end) + " (the end of our path)";
            } else {
                end = FindTraversalEnd(me, 300.0f, &what);
            }
            std::string result = "no climb or mantle end near to finish it on";
            std::string stagePart;
            {   // v0.18.54 (000647): the action object's stage when the hand finish comes
                auto& acts = Field<TArray<UObject*>>(me, BioPawn_CustomActions);
                UObject* ca = acts.Data && action < acts.Count ? acts.Data[action] : nullptr;
                if (ca && eb.IsLiveObject(ca) && eb.IsA(ca, "SFXCustomAction_ProceduralMoveBase")) {
                    char b[128];
                    snprintf(b, sizeof(b), "%s stage %u, flags174 0x%08X; ", eb.Name(eb.ClassOf(ca)),
                             static_cast<unsigned>(Field<uint8_t>(ca, ProcMove_MoveStage)), Field<uint32_t>(ca, ProcMove_Flags174));
                    stagePart = b;
                }
                else if (ca && eb.IsLiveObject(ca) && eb.IsA(ca, "SFXCustomAction_SimpleMoveBase")) {
                    char b[128];
                    snprintf(b, sizeof(b), "%s flags144 0x%08X, move physics %u; ", eb.Name(eb.ClassOf(ca)),
                             Field<uint32_t>(ca, SimpleMove_Flags144), static_cast<unsigned>(Field<uint8_t>(ca, SimpleMove_MovePhysics)));
                    stagePart = b;
                }
            }
            if (end) {
                const FVector to = eb.Location(static_cast<AActor*>(end));
                Parms::NoParms np{};
                eb.Call(me, "EndCustomAction", "BioPawn", &np);
                Parms::SetLocation loc{ { to.X, to.Y, to.Z + 10.0f }, 0, 0 };
                eb.Call(me, "SetLocation", "Actor", &loc);
                Parms::SetPhysics ph{ PHYS_Falling, {} };
                eb.Call(me, "SetPhysics", "Actor", &ph);
                result = std::string("finished it by hand onto ") + what + ": " + (loc.ReturnValue ? "OK" : "SetLocation refused");
            }
            Log("SquadManager: our " + eb.NameWithNumber(me) + "'s custom action " + std::to_string(action) + " moved it " +
                std::to_string(static_cast<int>(moved)) + " units in 1 s (" + AnimState(me) + "); " + stagePart + result);
        }
    }
    // v0.18.49 (the 2 Nov session: 15 times the game's own custom action 33 started 9 ms after a press in cover and moved
    // Kaidan 0-1 units): the PC has no path of its own, so that climb ran on whatever path we had left (or none). The game's
    // own climb is replaced by ours, with a path in front of the camera.
    // v0.18.53 (3 Nov session A6, "a running gap jump falls": 18:44:21 and 18:47:52 in 710Chase the game itself started custom
    // action 46 (LadderUp) on our sprinting Kaidan, flew it 3 s and dropped it): ladders and wall climbs are the same
    // SFXCustomAction_ReachSpecMove on the PC's stale path, so they are replaced too.
    if ((action == CustomAction_CoverMantle || action == CustomAction_CoverClimb || action == CustomAction_ClimbFromTop ||
         action == CustomAction_LadderUp || action == CustomAction_LadderDown || action == CustomAction_ClimbWallUp ||
         action == CustomAction_ClimbWallDown) &&
        m_lastAction == 0 && !(m_ourClimbSpec && now - m_ourClimbAtMs < 150.0)) {
        UObject* pc = eb.PC();
        UObject* path = pc ? Field<UObject*>(pc, Controller_CurrentPath) : nullptr;
        if (m_gameClimbLogs < 30)
            Log("SquadManager: the game started custom action " + std::to_string(action) + " on our " + eb.NameWithNumber(me) +
                " itself (the PC's path " + (path && eb.IsLiveObject(path) ? eb.Name(eb.ClassOf(path)) + std::string(" ") + eb.NameWithNumber(Field<UObject*>(path, ReachSpec_EndActor)) : std::string("none")) +
                "); ours replaces it");
        Parms::NoParms np{};
        eb.Call(me, "EndCustomAction", "BioPawn", &np);
        m_ourClimbSpec = nullptr;
        const bool ours = TryTraversal(me);
        if (m_gameClimbLogs++ < 30 && !ours) Log("SquadManager: no path of ours to replace it with; the game's climb stopped");
        m_climbSinceMs = 0;
        const int32_t nowAction = Field<int32_t>(me, BioPawn_CurrentCustomAction);
        if (nowAction == CustomAction_CoverMantle || nowAction == CustomAction_CoverClimb) {
            m_climbFrom = eb.Location(me);
            m_climbSinceMs = now;
            m_climbRescued = false;
        }
        m_lastAction = nowAction;
        m_pressAtMs = 0;
        return;
    }
    // v0.18.49 (2 Nov 21:48:06-:13: three of our climbs from 75/36/8 units finished in 2.45 s without crossing; the walk to
    // the path's start moved the pawn, so the 1 s check never fired): when our traversal is over, a pawn short of its end is
    // put there by hand. Then the PC's path is cleared.
    if (action != m_lastAction && m_ourClimbSpec && action != m_ourClimbAction) {
        UObject* end = m_ourClimbEnd;
        if (end && eb.IsLiveObject(end) && m_ourClimbAction != CustomAction_JumpDown && m_ourClimbAction != CustomAction_GapJump &&
            m_ourClimbAction != CustomAction_LeapHumanoid && m_ourClimbAction != CustomAction_LeapLarge) {
            const FVector to = eb.Location(static_cast<AActor*>(end));
            const FVector at = eb.Location(me);
            const float off = (to - at).Size2D();
            const bool below = at.Z < to.Z - 40.0f;
            if (off > 70.0f || below) {
                Parms::SetLocation loc{ { to.X, to.Y, to.Z + 10.0f }, 0, 0 };
                eb.Call(me, "SetLocation", "Actor", &loc);
                Parms::SetPhysics ph{ PHYS_Falling, {} };
                eb.Call(me, "SetPhysics", "Actor", &ph);
                char b[96];
                snprintf(b, sizeof(b), "%.0f units short (%.0f below)", off, std::max(0.0f, to.Z - at.Z));
                Log("SquadManager: our " + eb.NameWithNumber(me) + "'s custom action " + std::to_string(m_ourClimbAction) + " ended " + b +
                    " of " + eb.NameWithNumber(end) + "; put it there by hand: " + (loc.ReturnValue ? "OK" : "SetLocation refused"));
            }
        }
        ClearOurClimb(me);
    }
    if (action == CustomAction_DrawWeapon && action == m_lastAction) EndStuckDraw(me, now);   // v0.21.69
    if (action != m_lastAction) {
        if (m_lastAction >= 0 && m_traversalLogs < 200) {
            ++m_traversalLogs;
            if (action != 0) Log("SquadManager: our " + eb.NameWithNumber(me) + " started custom action " + std::to_string(action) + " (" + state() + ")");
            else {
                // v0.18.114 (S6): how far and how high the action took the pawn
                const FVector at = eb.Location(me);
                char b[200];
                snprintf(b, sizeof(b), " after %.0f ms: moved %.0f units (%.0f across, height %+.0f), now at %.0f %.0f %.0f, physics %u",
                         m_actionAtMs > 0 ? now - m_actionAtMs : 0.0, (at - m_actionFrom).Size(), (at - m_actionFrom).Size2D(),
                         at.Z - m_actionFrom.Z, at.X, at.Y, at.Z, static_cast<unsigned>(Field<uint8_t>(me, Actor_Physics)));
                Log("SquadManager: our " + eb.NameWithNumber(me) + " finished custom action " + std::to_string(m_lastAction) + b);
            }
        }
        if (action != 0) { m_actionFrom = eb.Location(me); m_actionAtMs = now; }
        if (action != 0) m_pressAtMs = 0;              // the press did something
        m_lastAction = action;
    }
    {   // v0.18.114 (WORKLIST_2026-11-10 S6, "occasionally fell through the gap"): a fall of more than 150 units, logged on landing
        const bool falling = Field<uint8_t>(me, Actor_Physics) == PHYS_Falling;
        if (falling && !m_wasFalling) { m_fallFrom = eb.Location(me); m_fallAtMs = now; m_fallAction = action; }
        if (!falling && m_wasFalling) {
            const FVector at = eb.Location(me);
            const float drop = m_fallFrom.Z - at.Z;
            if (drop > 150.0f && m_dropLogs < 60) {
                ++m_dropLogs;
                char b[240];
                snprintf(b, sizeof(b), " dropped %.0f units in %.0f ms (from %.0f %.0f %.0f to %.0f %.0f %.0f, %.0f across; custom action %d at the start, %d now, physics %u)",
                         drop, now - m_fallAtMs, m_fallFrom.X, m_fallFrom.Y, m_fallFrom.Z, at.X, at.Y, at.Z, (at - m_fallFrom).Size2D(),
                         m_fallAction, action, static_cast<unsigned>(Field<uint8_t>(me, Actor_Physics)));
                Log("SquadManager: our " + eb.NameWithNumber(me) + b);
            }
        }
        m_wasFalling = falling;
    }
    {   // v0.18.103 (problem 10): the wheel closing (a pad player casts by letting go of it)
        static int s_lastMode = -1;
        const int mode = eb.CurrentGameMode();
        if ((s_lastMode == 3 || s_lastMode == 5) && mode != s_lastMode) {
            UObject* sel = eb.PC() ? Field<UObject*>(eb.PC(), BioPC_PlayerSelection) : nullptr;
            CombatSync::Get().LogWheelPress(me, sel ? Field<UObject*>(sel, PlayerSelection_CurrentTarget) : nullptr,
                                            ((s_lastMode == 3 ? std::string("the power wheel closed (game mode ") : std::string("the command wheel closed (game mode ")) +
                                             std::to_string(mode) + ")").c_str());
        }
        s_lastMode = mode;
    }
    const bool down = Gamepad::KeyDown(LootSync::UseKey()) || PadCombo::Single(GameState::Get().Settings().padUse.load());
    // v0.18.53 (3 Nov session, 18:22:19-18:24:10: no press did anything until the next claim): the press itself was gated by
    // the log cap, so after 200 traversal lines every press was ignored; only the line is capped now
    if (down && !m_actionKeyWasDown) {
        m_pressAtMs = now;
        UObject* sel = eb.PC() ? Field<UObject*>(eb.PC(), BioPC_PlayerSelection) : nullptr;
        UObject* target = sel ? Field<UObject*>(sel, PlayerSelection_CurrentTarget) : nullptr;
        if (m_traversalLogs < 400) {
            ++m_traversalLogs;
            Log("SquadManager: action key on our " + eb.NameWithNumber(me) + " (" + state() + ", game mode " + std::to_string(eb.CurrentGameMode()) +
                ", target " + (target ? eb.NameWithNumber(target) + " " + eb.Name(eb.ClassOf(target)) : std::string("none")) + ")");
            if (m_traversalLogs == 400) Log("SquadManager: no more traversal lines until the next claim (presses still work)");
        }
        // v0.18.103 (6 Nov session report problem 10: six presses at 21:34 with the power wheel open cast nothing)
        // v0.18.104 (QA 001026-001030): also the keyboard's command wheel (game mode 5), which Runt can open
        if (eb.CurrentGameMode() == 3 || eb.CurrentGameMode() == 5)
            CombatSync::Get().LogWheelPress(me, target, eb.CurrentGameMode() == 3 ? "a press with the power wheel open" : "a press with the command wheel open");
        // v0.18.0 (P4.3, "climb and vault": every press said target none and started nothing): the game offers a squadmate
        // no traversal target, so start the traversal the AI would use here.
        // v0.18.4 (WORKLIST_2026-10-20d S8, X3 "cover failed": at 21:42:06 the press meant for cover started a cover-to-cover
        // mantle): the game handles the press first (taking cover, a use); our traversal only 200 ms later if nothing started.
        if (!target && action == 0) {
            m_traversalAtMs = now + 200.0;
            m_traversalWasInCover = Field<UObject*>(me, BioPawn_CurrentLink) != nullptr;
        }
    }
    m_actionKeyWasDown = down;
    if (m_traversalAtMs > 0 && now >= m_traversalAtMs) {
        m_traversalAtMs = 0;
        // v0.18.4 (S6): in cover too, with forward held as the game's own cover mantle wants (a plain press leaves cover).
        UObject* input = eb.PC() ? Field<UObject*>(eb.PC(), PC_PlayerInput) : nullptr;
        const bool forward = input && eb.IsLiveObject(input) && Field<float>(input, PlayerInput_RawJoyUp) > 0.8f;
        const bool inCover = Field<UObject*>(me, BioPawn_CurrentLink) != nullptr;
        if (inCover && !m_traversalWasInCover) {
            if (m_traversalLogs < 200) { ++m_traversalLogs; Log("SquadManager: our " + eb.NameWithNumber(me) + " took cover (" + state() + ")"); }
        } else if (Field<int32_t>(me, BioPawn_CurrentCustomAction) == 0) {
            // v0.18.49: in cover with or without forward held (the game's own cover climb no longer runs without a path)
            (void)forward;
            TryTraversal(me);
        }
    }
    if (m_pressAtMs > 0 && now - m_pressAtMs > 1000.0) {
        m_pressAtMs = 0;
        if (m_traversalLogs < 200) { ++m_traversalLogs; Log("SquadManager: the action key started nothing on our " + eb.NameWithNumber(me) + " within 1 s (" + state() + ")"); }
    }
}

void SquadManager::ClientTick(double now) {
    if (!NetManager::Get().IsHandshaken()) return;
    if (!EngineBridge::Get().WorldSettled()) return;   // don't move or possess pawns during our own load
    UpdatePossession(now);
    // v0.18.15 (WORKLIST_2026-10-25 L1, Player 3's crash in the power tutorial: the game's cover-action code read bCanBlindUp of a
    // null weapon): the squadmate we play never stays in cover without a weapon in hand
    EngineBridge& eb = EngineBridge::Get();
    if (m_possessed && eb.IsA(m_possessed, "BioPawn") && !Field<UObject*>(m_possessed, Pawn_Weapon) &&
        (Field<UObject*>(m_possessed, BioPawn_CurrentLink) || Field<uint8_t>(m_possessed, BioPawn_CoverType) != 0)) {
        if (Field<UObject*>(m_possessed, BioPawn_CurrentLink)) eb.Call(m_possessed, "LeaveCover", "BioPawn", nullptr);
        Parms::SetCoverByte t{ 0, {} };
        eb.Call(m_possessed, "SetCoverType", "BioPawn", &t);
        eb.Call(m_possessed, "SetCoverAction", "BioPawn", &t);
        if (m_unarmedCoverLogs++ < 6) Log("SquadManager: " + eb.NameWithNumber(m_possessed) + " was in cover with no weapon in hand; out of cover (the game's cover code needs one)");
    }
    if (m_possessed && m_originalShepard && now - m_lightCheckMs > 500.0) {   // v0.17.0 (P4.4)
        m_lightCheckMs = now;
        MoveWeaponLights(m_originalShepard, m_possessed, "Kismet lit our hidden Shepard");
    }
    ClientLendTick(now);                    // v0.13.0 (SquadStoryBorrow.cpp)
    TraversalWatch(now);                    // v0.17.0 (P5.5)
    PhysicsWatch(now);                      // v0.18.21 (S1)
    HeavyCleanupTick(now);                  // v0.18.110 (D1)
    HeavyPutDownTick(now);                  // v0.21.4 (A2)
    HeavyAnimTick(now);   // v0.21.71
    ClientReviveTick(now);                  // SquadRevive.cpp
    BleedFxTick(now);                       // v0.18.8 (R1)
    ReticleTick(now);                       // v0.18.9 (22c C1)
    SendLocalTransform(now);
    ApplyRemoteTransforms(now);
}

// v0.21.142 (me3-qa 003735, London): every squadmate's own level file parks it near (261980, -261400) (BioH_*_00.txt: X 261680..262000,
// Y -260540..-262000) until the mission places it. A squadmate elsewhere, however far from Shepard, was put there by the
// level (the geth consensus, BioP_GthLeg: the squad waits in the real server room; host-only by the user, DECISIONS aa5e0152).
static bool AtParkingSpot(const FVector& at) {
    return std::fabs(at.X - 261980.0f) < 2500.0f && std::fabs(at.Y + 261400.0f) < 2500.0f;
}

// v0.21.142: a parked squadmate goes beside the host's Shepard. One spot was tried once (150 back, 120 to the side): in London's
// crashed shuttle it was refused and the client was left at the parking spot. Now: spots round Shepard that have a floor and
// nothing that stops a body between them and Shepard, the old spot first; then Shepard's own spot (its copy here has no actor
// collision), last with collision off for the move only.
static bool PutBesideHost(APawn* comp, const FVector& host, int32_t hostYaw, std::string& how, float side = 0.0f, bool byGun = false, bool floorOnly = false) {
    EngineBridge& eb = EngineBridge::Get();
    auto moveTo = [&](const FVector& at) {
        Parms::SetLocation loc{ { at.X, at.Y, at.Z }, 0, 0 };
        eb.Call(comp, "SetLocation", "Actor", &loc);
        return loc.ReturnValue != 0;
    };
    auto blocked = [&](const FVector& from, const FVector& to, float half, FVector* hit) {
        Parms::ActorTrace t{};
        t.TraceStart = { from.X, from.Y, from.Z };
        t.TraceEnd = { to.X, to.Y, to.Z };
        t.bTraceActors = 0;
        t.Extent = { half, half, half };   // a box: only what stops a body
        const bool stopped = eb.Call(comp, "Trace", "Actor", &t) && t.ReturnValue;
        if (stopped && hit) *hit = FVector(t.HitLocation.X, t.HitLocation.Y, t.HitLocation.Z);
        return stopped;
    };
    // back/side offsets from Shepard: the old spot, its mirror, then a ring at two distances
    static const float kSpots[][2] = { {150, 120}, {150, -120}, {150, 0}, {0, 130}, {0, -130}, {-150, 0}, {-120, 120}, {-120, -120},
                                       {300, 0}, {250, 200}, {250, -200}, {0, 280}, {0, -280}, {-300, 0} };
    const double yaw = hostYaw * (6.283185307179586 / 65536.0);
    const float cy = static_cast<float>(std::cos(yaw)), sy = static_cast<float>(std::sin(yaw));
    int refused = 0, noFloor = 0, walled = 0;
    std::vector<std::array<float, 2>> spots;
    if (byGun) {                                 // v0.21.257: London's barricade, the gun faces +X: clear of its shield, the street in view
        const bool other = (NetManager::Get().MySlot() & 1) == 0;
        spots.push_back({ 50.0f, other ? 530.0f : 400.0f });
        spots.push_back({ 50.0f, other ? 400.0f : 530.0f });
        spots.push_back({ 50.0f, 300.0f });
    }
    if (side != 0.0f) { spots.push_back({ 0.0f, 130.0f * side }); spots.push_back({ 0.0f, -130.0f * side }); }   // v0.21.230: out of the host's camera
    for (const auto& s : kSpots) spots.push_back({ s[0], s[1] });
    for (const auto& s : spots) {
        const FVector spot(host.X - (cy * s[0] - sy * s[1]), host.Y - (sy * s[0] + cy * s[1]), host.Z);
        if (blocked(host + FVector(0.0f, 0.0f, 30.0f), spot + FVector(0.0f, 0.0f, 30.0f), 10.0f, nullptr)) { ++walled; continue; }
        FVector floor;
        if (!blocked(spot, spot - FVector(0.0f, 0.0f, 300.0f), 20.0f, &floor) || floor.Z > spot.Z - 1.0f) { ++noFloor; continue; }
        if (!moveTo(spot)) { ++refused; continue; }
        how = "OK, " + std::to_string(static_cast<int>(s[0])) + " back, " + std::to_string(static_cast<int>(s[1])) + " to the side";
        break;
    }
    if (how.empty() && !floorOnly && moveTo(host)) how = "OK, on Shepard's own spot";   // v0.21.275 (D34): a player who asked can ask again
    if (how.empty() && !floorOnly) {
        uint32_t& flags = Field<uint32_t>(comp, Actor_Flags260);
        const uint32_t keep = flags & (Actor_bCollideWorld | Actor_bCollideActors);
        flags &= ~(Actor_bCollideWorld | Actor_bCollideActors);
        const bool ok = moveTo(host);
        flags = (flags & ~(Actor_bCollideWorld | Actor_bCollideActors)) | keep;
        if (ok) how = "OK, on Shepard's own spot with collision off for the move";
    }
    const bool ok = !how.empty();
    if (!ok) how = "REFUSED everywhere";
    how += " (" + std::to_string(walled) + " spots behind something, " + std::to_string(noFloor) + " with no floor, " + std::to_string(refused) + " refused)";
    return ok;
}

// v0.21.230 (E4507-1): at Shepard's side, not in front of the host's camera; two clients take different sides
bool SquadManager::PutBeside(APawn* pawn, const FVector& host, int32_t hostYaw, std::string& how, bool floorOnly) {
    return PutBesideHost(pawn, host, hostYaw, how, (NetManager::Get().MySlot() & 1) ? 1.0f : -1.0f, false, floorOnly);
}

void SquadManager::UpdatePossession(double now) {
    EngineBridge& eb = EngineBridge::Get();
    const uint8_t me = NetManager::Get().MySlot();
    const SquadmateID mine = m_claims[me];
    if (mine == SquadmateID::None && m_clientLent) { m_clientLent = false; m_haveLentPos = m_snapOnReturn = false; }   // v0.13.0
    // v0.7.0 item 21: during the host's special section (Atlas, turret, ...) we watch the host instead.
    // v0.13.0 (stage 9 §1): also while the host's story borrows our squadmate.
    // v0.18.15 (L6.4, user decision 25 Oct): wherever squadmates are pawns on both screens, not only in combat missions
    const bool want = mine != SquadmateID::None && PawnSection() && m_hostInMission && m_hostSpecialMode == 0 && !m_clientLent;
    // Stage 3 run 1: don't *take* control during a host cutscene (the intro's end places the
    // squad). Never release because of one: dialogue counts as cinematic too.
    // v0.21.259 (E591-2): in the forward base the story's own squadmates stay the story's; we walk there as our body
    const bool storys = !m_possessed && SquadlessSection();
    if (storys && m_returnPending) {
        m_haveLentPos = m_snapOnReturn = m_returnPending = false;
        m_givenBackMs = 0;
        std::string shown;
        GameState::Get().StatusSeq(&shown);
        if (shown.find("back; taking control...") != std::string::npos) GameState::Get().SetStatus("");
    }
    bool canAcquire = want && !storys && !WorldSync::Get().HostInCinematic();
    // v0.18.4 (WORKLIST_2026-10-20d S1.1, Player 2's crash at 20:43): taking the squadmate while our own copy of the scene
    // still played it crashed. v0.18.6 (WORKLIST_2026-10-21 D-a, the user: "the inconsistency in returning control is the
    // issue"; half the give-backs waited the full 30 s for looping or idling copies that never ended): our copy lets go of
    // the squadmate at once (its group's actor None, its anim control ended; the rest of the scene plays on) and we take
    // it; only a cinematic with our camera in it is waited for, 2 s at most.
    if (canAcquire && m_givenBackMs > 0 && !m_possessed) {
        if (!m_givenBackReleased) {
            m_givenBackReleased = true;
            std::string names;
            APawn* comp = FindCompanion(mine);
            const int n = comp ? CutsceneWatch::Get().ReleasePawn(comp, &names) : 0;
            if (n) Log("SquadManager: given back: our copy of the scene let go of " + eb.NameWithNumber(comp) + " (" + names + "); taking control");
        }
        if (CutsceneWatch::LocalSceneRunning() && now - m_givenBackMs < 2000.0) {
            canAcquire = false;
            if (!m_givenBackLogged) { m_givenBackLogged = true; Log("SquadManager: given back during a cutscene on our screen; taking control when it ends (2 s at most)"); }
            m_possessionStatus = "Your squadmate comes back in a moment.";
        } else {
            m_givenBackMs = 0;
        }
    }

    if (m_possessed) {
        const bool alive = std::find(m_pawns.begin(), m_pawns.end(), m_possessed) != m_pawns.end();
        if (!alive) {
            // Our companion was removed by the game (scripted exit, etc.): go back to Shepard.
            m_possessed = nullptr;
            if (m_originalShepard && std::find(m_pawns.begin(), m_pawns.end(), m_originalShepard) != m_pawns.end())
                eb.PossessWithPlayerController(m_originalShepard);
            m_originalShepard = nullptr;
            m_companionAI = nullptr;
            m_possessionStatus = "Companion pawn left the world.";
        }
        else if (!want) ReleasePossession(m_hostSpecialMode ? "the host is in a special section"
                                          : m_clientLent ? "the story needs our squadmate" : "claim released / left mission");
        // v0.11.0 (two-PC 19:57 and 20:26: a new claim mid-mission kept the client on the old squadmate while
        // the host drove the new one): a claim change hands the old one back and takes the new one at once.
        else if (IdentifySquadmate(m_possessed) != mine) {
            ReleasePossession("you claimed another squadmate");
            m_nextPossessAttemptMs = 0;
        }
    }

    // v0.21.243 (E4565-1): said once in a section without squadmates, not over a scene
    if (!SquadlessSection() || WalkBodies::Get().Active()) m_squadlessTold = false;
    else if (GameState::Get().Settings().walkaroundBodies.load() && GameState::Get().Settings().walkaroundHubs.load()) {}   // v0.21.251: we walk there
    else if (!m_squadlessTold && mine != SquadmateID::None && !m_possessed && !m_clientLent && !WorldSync::Get().HostInCinematic() && !FindCompanion(mine)) {
        m_squadlessTold = true;
        const SquadmateInfo* si = GetSquadmateInfo(mine);
        // v0.21.244 (E4567-1): not the status line, which the game's autosave there takes over at once
        CoopHud::Get().Notify("No squadmates here: you watch the host. " + std::string(si ? si->name : "Your squadmate") + " stays yours.",
                              false, 6000.0, "no squad here");
    }

    // v0.18.28 (WORKLIST_2026-10-27 A3: "please log why control doesn't follow"): a claimed squadmate that isn't ours yet, and
    // why, each time the reason changes
    if (mine != SquadmateID::None && !m_possessed) {
        const SquadmateInfo* wi = GetSquadmateInfo(mine);
        const std::string why = !PawnSection() ? "no squadmate pawns on " + eb.MapName() + " here"
            : !m_hostInMission ? "the host's roster says the host isn't where squadmates are pawns"
            : m_hostSpecialMode ? "the host is in a special section"
            : m_clientLent ? "the story has it (lent)"
            : WorldSync::Get().HostInCinematic() ? "the host's cutscene runs"
            : storys ? "the game has no squad in this section"
            : !canAcquire ? "a scene on our screen still has it (given back)"
            : !FindCompanion(mine) ? "its pawn isn't in this world"
            : m_remote[0].Empty() && !NetManager::Get().IsSimulated() ? "no position from the host yet" : std::string();
        if (why != m_claimWaitWhy) {
            m_claimWaitWhy = why;
            if (!why.empty() && m_claimWaitLogs++ < 40) Log(std::string("SquadManager: claimed ") + (wi ? wi->name : "?") + ", not controlled yet: " + why);
        }
    } else {
        m_claimWaitWhy.clear();
    }
    if (want && !canAcquire && !m_possessed) m_possessionStatus = "Waiting for the host's cutscene to end...";
    if (m_hostSpecialMode && mine != SquadmateID::None && !m_possessed)
        m_possessionStatus = "The host is in a special section (" + HostSpecialSection() + "). Watching until it ends.";
    else if (m_clientLent && !m_possessed)
        m_possessionStatus = StoryBorrowBanner();         // v0.18.15: no countdown (the user)
    if (canAcquire && !m_possessed && now >= m_nextPossessAttemptMs) {
        m_nextPossessAttemptMs = now + 2000.0;
        APawn* comp = FindCompanion(mine);
        if (LevelLeaves(comp)) comp = nullptr;        // v0.21.180
        const SquadmateInfo* info = GetSquadmateInfo(mine);
        if (!comp) {
            m_possessionStatus = std::string("Waiting for ") + (info ? info->name : "companion") + " to appear in this mission...";
        } else {
            APawn* shepard = eb.PlayerPawn();
            AController* ai = eb.ControllerOf(comp);
            // Squadmates sit at a parking spot far off the map until the mission script places
            // them. A client that followed with `open` may never run that script, so its companion
            // is still parked (stage 3 run 1: black screen on the client, and the host teleported
            // its Garrus into the void). Start next to the host's Shepard instead.
            TransformSample hostSample;
            bool haveHost = !m_remote[0].Empty() && m_remote[0].Sample(now, hostSample);
            // v0.18.28 (WORKLIST_2026-10-27 A3, 000387/000393: a sim client's claim never took control: no host sends its
            // Shepard's spot there, so this waited for ever): a simulated session starts from our own Shepard instead
            if (!haveHost && NetManager::Get().IsSimulated() && shepard && eb.IsLiveObject(shepard)) {
                const FVector at = eb.Location(shepard);
                hostSample = TransformSample{};
                hostSample.pos[0] = at.X; hostSample.pos[1] = at.Y; hostSample.pos[2] = at.Z;
                hostSample.yaw = eb.Rotation(shepard).Yaw;
                haveHost = true;
            }
            if (!haveHost) m_possessionStatus = "Waiting for the host's position...";
            else {
            // v0.13.0 (stage 9 §1): back from the story: start where the host's copy ended up.
            if (m_snapOnReturn) {
                m_snapOnReturn = false;
                const float off = (eb.Location(comp) - m_lentPos).Size();
                if (off > kStorySnapUnits) {
                    Parms::SetLocation back{ { m_lentPos.X, m_lentPos.Y, m_lentPos.Z }, 0, 0 };
                    eb.Call(comp, "SetLocation", "Actor", &back);
                    Field<FRotator>(comp, Actor_Rotation) = FRotator(0, m_lentYaw, 0);
                    char line[200];
                    snprintf(line, sizeof(line), "SquadManager: back from the story; our copy was %.0f units from the host's, moved there: %s",
                             off, back.ReturnValue ? "OK" : "REFUSED");
                    Log(line);
                }
            }
            const FVector hostPos(hostSample.pos[0], hostSample.pos[1], hostSample.pos[2]);
            const FVector compPos = eb.Location(comp);
            const float dist = (compPos - hostPos).Size();
            // v0.21.142: a parked squadmate is taken only once it stands beside Shepard; until then we watch the host and try again
            bool placed = true;
            if (dist > kMaxCompanionStartDistance && AtParkingSpot(compPos)) {
                std::string how;
                const bool byGun = LondonMap() && m_remoteWeapon[0] == "SFXWeapon_Heavy_MountedGun";
                placed = PutBesideHost(comp, hostPos, byGun ? 0 : hostSample.yaw, how, 0.0f, byGun);
                if (m_parkedLogs++ < 30) {
                    char line[120];
                    snprintf(line, sizeof(line), "SquadManager: companion was %.0f units from the host's Shepard (parked); moved next to Shepard: ", dist);
                    Log(line + how + (placed ? "" : "; not taking control, next try in 2 s"));
                }
            } else if (dist > kMaxCompanionStartDistance) {   // the level put it there: one try, as before
                const double yaw = hostSample.yaw * (6.283185307179586 / 65536.0);
                const FVector start(hostPos.X - static_cast<float>(std::cos(yaw) * 150.0 - std::sin(yaw) * 120.0),
                                    hostPos.Y - static_cast<float>(std::sin(yaw) * 150.0 + std::cos(yaw) * 120.0),
                                    hostPos.Z);
                Parms::SetLocation loc{ { start.X, start.Y, start.Z }, 0, 0 };
                eb.Call(comp, "SetLocation", "Actor", &loc);
                char line[200];
                snprintf(line, sizeof(line), "SquadManager: companion was %.0f units from the host's Shepard (placed there by the level); moved next to Shepard: %s",
                         dist, loc.ReturnValue ? "OK" : "REFUSED");
                Log(line);
            }
            if (!placed) m_possessionStatus = "Waiting for a free spot beside Shepard...";
            else {
            eb.SetAIEnabled(comp, false);
            // v0.10.4 (Cowork H3: a squadmate claimed in AI cover stayed in it until the player pressed Space):
            // the player starts standing; the AI's cover slot is released.
            if (Field<UObject*>(comp, BioPawn_CurrentLink) && eb.IsA(comp, "BioPawn")) {
                eb.Call(comp, "LeaveCover", "BioPawn", nullptr);
                Log("SquadManager: " + eb.NameWithNumber(comp) + " was in its AI's cover; out of cover for you");
            }
            if (eb.PossessWithPlayerController(comp)) {
                ScheduleAnimCheck(comp, "after we took control");   // v0.18.6 (T3)
                if (m_returnPending) {                              // v0.18.6 (D-a): "yours again" only now
                    m_returnPending = false;
                    const double gb = m_givenBackAtMs > 0 ? now - m_givenBackAtMs : 0.0;
                    Log("SquadManager: control back " + std::to_string(static_cast<int>(gb)) + " ms after the host gave " + eb.NameWithNumber(comp) + " back");
                    GameState::Get().SetStatus(std::string(info ? info->name : "Your squadmate") + " is yours again.");
                }
                m_possessed = comp;
                m_originalShepard = shepard;
                m_companionAI = ai;
                m_companionAISlot = ai ? Field<int32_t>(ai, Object_Index) : -1;   // v0.21.236
                m_companionAIClass = ai ? reinterpret_cast<UObject*>(eb.ClassOf(ai)) : nullptr;
                m_companionAIName = ai ? Field<FNameRaw>(ai, Object_Name) : FNameRaw{};
                eb.SetViewTarget(comp);
                eb.SetInputLocked(false);
                eb.SetMin1Health(comp, true);         // only the host may down us
                // v0.13.0 (stage 9 §7): a human-controlled squadmate uses up spare ammo (an AI one never does),
                // but henchmen can't pick up inventory: let ours take thermal clips like Shepard.
                uint32_t& pickFlags = Field<uint32_t>(comp, Pawn_Flags578);
                m_compHadPickup = (pickFlags & Pawn_bCanPickupInventory) != 0;
                pickFlags |= Pawn_bCanPickupInventory;
                // v0.18.6 (WORKLIST_2026-10-21 T6/T7.7, X3: "swat-turning round a corner doesn't work"): the squadmate gets
                // Shepard's traversal abilities while a player plays it (swat turn, cover slip, mantle, climb up, leap).
                {
                    uint32_t& f574 = Field<uint32_t>(comp, Pawn_Flags574);
                    m_compFlags574 = f574;
                    m_compFlags578 = pickFlags;
                    const uint32_t want574 = Pawn_bCanMantle | Pawn_bCanClimbUp, want578 = Pawn_bCanSwatTurn | Pawn_bCanLeap | Pawn_bCanCoverSlip;
                    if ((f574 & want574) != want574 || (pickFlags & want578) != want578) {
                        char line[200];
                        snprintf(line, sizeof(line), "SquadManager: %s had mantle %d, climb up %d, swat turn %d, leap %d, cover slip %d; all on while you play it",
                                 eb.NameWithNumber(comp).c_str(), (f574 & Pawn_bCanMantle) ? 1 : 0, (f574 & Pawn_bCanClimbUp) ? 1 : 0,
                                 (pickFlags & Pawn_bCanSwatTurn) ? 1 : 0, (pickFlags & Pawn_bCanLeap) ? 1 : 0, (pickFlags & Pawn_bCanCoverSlip) ? 1 : 0);
                        Log(line);
                    }
                    f574 |= want574;
                    pickFlags |= want578;
                }
                m_spectating = false;
                m_possessionStatus = std::string("Controlling ") + (info ? info->name : "companion") + ".";
                GameState::Get().SetStatus(m_possessionStatus);
            } else {
                eb.SetAIEnabled(comp, true);
                m_possessionStatus = "Possession failed (see log). Retrying...";
            }
            }   // placed
            }   // haveHost
        }
    }

    // v0.21.142 (me3-qa 003735): the squadmate we play is at the parking spot (a script put it back there, or a claim before this
    // version): beside Shepard again after 3 s, tried every 2 s; never while a scene runs
    if (m_possessed && canAcquire && !WorldSync::Get().LocalCinematic() && !CutsceneWatch::LocalSceneRunning() &&
        eb.IsLiveObject(m_possessed) && AtParkingSpot(eb.Location(m_possessed))) {
        TransformSample h;
        if (m_parkedSinceMs == 0) m_parkedSinceMs = now;
        else if (now - m_parkedSinceMs > 3000.0 && now >= m_nextParkedTryMs && !m_remote[0].Empty() && m_remote[0].Sample(now, h)) {
            m_nextParkedTryMs = now + 2000.0;
            const FVector hostPos(h.pos[0], h.pos[1], h.pos[2]);
            if (!AtParkingSpot(hostPos)) {
                std::string how;
                PutBesideHost(m_possessed, hostPos, h.yaw, how);
                if (m_parkedLogs++ < 30)
                    Log("SquadManager: our " + eb.NameWithNumber(m_possessed) + " was at the parking spot for " +
                        std::to_string(static_cast<int>((now - m_parkedSinceMs) / 1000.0)) + " s; moved next to Shepard: " + how);
            }
        }
    } else {
        m_parkedSinceMs = 0;
    }

    // Spectator mode: no companion under our control -> follow the host's Shepard.
    const bool spectate = !m_possessed && !m_remote[0].Empty() && !WalkBodies::Get().Active();   // v0.7.0: bodies replace it
    if (spectate != m_spectating) {
        m_spectating = spectate;
        eb.SetInputLocked(spectate);
        if (spectate) m_possessionStatus = m_possessionStatus.empty() ? "Spectating the host." : m_possessionStatus;
    }
    // v0.18.79 (QA 000829: a client walking as Javik in Purgatory read "Spectating the host."): in a hub the walk bodies replace
    // spectating, so the old line gives way to what we walk as
    // v0.18.80 (QA 000836: "Walking as Shepard." while playing Javik: the line was made before the claim came): refreshed while shown
    if (!spectate && !m_possessed && WalkBodies::Get().Active() &&
        (m_possessionStatus == "Spectating the host." || m_possessionStatus.rfind("Walking as ", 0) == 0)) {
        const SquadmateInfo* own = GetSquadmateInfo(ClaimOf(NetManager::Get().MySlot()));
        m_possessionStatus = std::string("Walking as ") + (own ? own->name : "Shepard") + ".";
    }
}

void SquadManager::ReleasePossession(const char* why) {
    DropMedigel(why);
    EngineBridge& eb = EngineBridge::Get();
    APawn* comp = m_possessed;
    m_possessed = nullptr;
    if (!comp) return;
    eb.SetMin1Health(comp, false);
    if (!m_compHadPickup) Field<uint32_t>(comp, Pawn_Flags578) &= ~Pawn_bCanPickupInventory;   // v0.13.0
    if (eb.IsLiveObject(comp)) {                                                                 // v0.18.6 (T6/T7.7)
        const uint32_t m574 = Pawn_bCanMantle | Pawn_bCanClimbUp, m578 = Pawn_bCanSwatTurn | Pawn_bCanLeap | Pawn_bCanCoverSlip;
        uint32_t& f574 = Field<uint32_t>(comp, Pawn_Flags574);
        uint32_t& f578 = Field<uint32_t>(comp, Pawn_Flags578);
        f574 = (f574 & ~m574) | (m_compFlags574 & m574);
        f578 = (f578 & ~m578) | (m_compFlags578 & m578);
    }
    if (m_originalShepard) MoveWeaponLights(comp, m_originalShepard, "handing back");   // v0.17.0 (P4.4)
    const bool shepardAlive = m_originalShepard &&
        std::find(m_pawns.begin(), m_pawns.end(), m_originalShepard) != m_pawns.end();
    if (!shepardAlive) m_originalShepard = nullptr;
    if (m_originalShepard) eb.PossessWithPlayerController(m_originalShepard);
    // v0.21.236 (me1-code's E2124-1, a client crash): only if it is still that object and plays nobody else
    if (m_companionAI) {
        AController* kept = eb.IsLiveAt(m_companionAI, m_companionAISlot) && !eb.IsPendingKill(m_companionAI) &&
                            reinterpret_cast<UObject*>(eb.ClassOf(m_companionAI)) == m_companionAIClass ? m_companionAI : nullptr;
        if (kept) {
            const FNameRaw name = Field<FNameRaw>(kept, Object_Name);
            if (memcmp(&name, &m_companionAIName, sizeof(name)) != 0) kept = nullptr;
        }
        APawn* its = kept ? Field<APawn*>(kept, Controller_Pawn) : nullptr;
        if (its && its != comp) kept = nullptr;
        if (kept) eb.PossessWithController(kept, comp);
        else {
            if (eb.IsLiveObject(comp) && !eb.IsPendingKill(comp) && !eb.ControllerOf(comp)) eb.Call(comp, "SpawnDefaultController", "Pawn", nullptr);
            Log(std::string("SquadManager: the squadmate's own AI ") + (its ? "plays somebody else now" : "is gone") + ": not given back; a new one: " +
                (eb.IsLiveObject(comp) && eb.ControllerOf(comp) ? eb.NameWithNumber(eb.ControllerOf(comp)) : std::string("none")));
        }
    }
    eb.SetAIEnabled(comp, true);
    if (m_originalShepard) eb.SetViewTarget(m_originalShepard);
    Log(std::string("SquadManager: released companion (") + why + ")");
    m_originalShepard = nullptr;
    m_companionAI = nullptr;
    m_possessionStatus = std::string("Released companion: ") + why;
}

// ---------------------------------------------------------------------------
// Transforms
// ---------------------------------------------------------------------------
void SquadManager::SendLocalTransform(double now) {
    if (now - m_lastSendMs < 11.0) return;
    EngineBridge& eb = EngineBridge::Get();
    const bool host = NetManager::Get().IsHost();
    // v0.7.0: on the Normandy (WalkBodies) a client walks its own Shepard and sends that.
    APawn* pawn = host ? eb.PlayerPawn() : (m_possessed ? m_possessed : (WalkBodies::Get().Active() ? eb.PlayerPawn() : nullptr));
    if (!pawn) return;
    // ~30 Hz; v0.18.9 (WORKLIST_2026-10-22c N1, "a little jittery on fast turns"): up to ~90 Hz while the yaw has moved more
    // than ~8 degrees since the last packet
    const int32_t yaw = eb.Rotation(pawn).Yaw;
    const int32_t dyaw = static_cast<int16_t>(static_cast<uint16_t>(yaw - m_lastSentYaw));   // wrapped to +-32768
    if (now - m_lastSendMs < 33.0 && std::abs(dyaw) < 1500) return;
    m_lastSentYaw = yaw;
    m_lastSendMs = now;

    PawnTransformPacket p{};
    p.playerIndex = NetManager::Get().MySlot();
    p.sequence = ++m_sendSequence;
    p.senderTimeMs = static_cast<uint32_t>(static_cast<uint64_t>(now));
    FVector l = eb.Location(pawn), v = eb.Velocity(pawn);
    FRotator r = eb.Rotation(pawn);
    p.posX = l.X; p.posY = l.Y; p.posZ = l.Z;
    p.velX = v.X; p.velY = v.Y; p.velZ = v.Z;
    p.pitch = r.Pitch; p.yaw = r.Yaw; p.roll = r.Roll;
    if (UObject* pc = eb.PC()) {
        FRotator aim = Field<FRotator>(pc, Actor_Rotation);
        p.aimPitch = aim.Pitch; p.aimYaw = aim.Yaw;
    }
    if (CombatSync::Get().IsLocalFiring()) p.movementFlags |= MovementFlags::Firing;
    // v0.7.0: tight aim (SFXWeapon.bIsZoomed on the weapon in hand) for the puppet's aim pose elsewhere.
    if (UObject* w = Field<UObject*>(pawn, Pawn_Weapon))
        if (eb.IsA(w, "SFXWeapon_NativeBase") && (Field<uint32_t>(w, SFXWeapon_Flags3BC) & SFXWeapon_bIsZoomed))
            p.movementFlags |= MovementFlags::Aiming;
    // v0.7.0: reload (BioPawn.ReloadWeapon = StartCustomAction(9)).
    if (eb.IsA(pawn, "BioPawn") && Field<int>(pawn, BioPawn_CurrentCustomAction) == BioPawn_CustomActionReload)
        p.movementFlags |= MovementFlags::Reloading;
    // v0.10.0 (stage 6, rest of item 16): cover. InCover + Crouched = mid-level cover, InCover alone = standing.
    if (eb.IsA(pawn, "BioPawn")) {
        const uint8_t cover = Field<uint8_t>(pawn, BioPawn_CoverType);
        if (cover != 0) p.movementFlags |= MovementFlags::InCover;
        // v0.21.210 (protocol 465, me3-qa 004392): the cover action itself, as ME1 and ME2 send it (a turn or aim back, 10 and 11, as none)
        if (const uint8_t ca = Field<uint8_t>(pawn, BioPawn_CoverAction); cover != 0 && (ca <= CoverAction_PeekUp || ca == CoverAction_Aimback))   // v0.21.213: aiming back too
            p.movementFlags |= static_cast<uint16_t>(ca << MovementFlags::CoverActionShift) & MovementFlags::CoverActionMask;
        if (cover == CoverType_MidLevel) p.movementFlags |= MovementFlags::Crouched;
        else if (cover == 0 && Field<int32_t>(pawn, BioPawn_CurrentCustomAction) == 0 && (Field<uint32_t>(pawn, Pawn_Flags574) & Pawn_bIsCrouched))
            p.movementFlags |= MovementFlags::Crouched;   // v0.21.206: outside cover (PuppetCrouch)
        // v0.18.24 (WORKLIST_2026-10-27 S11.1, the clip: on the host's screen BananaBee's Kaidan rose above the crates and
        // dropped back several times instead of climbing): a traversal (any custom action but reload, power and melee) or a
        // flying/ladder move tells the other screens to let the copy float along the path. v0.21.133 (003550): Shepard's
        // melee (58-78) is melee too; it had counted as a climb, so the host's Shepard lost world collision on the client
        const int ca = Field<int32_t>(pawn, BioPawn_CurrentCustomAction);
        const uint8_t phys = Field<uint8_t>(pawn, Actor_Physics);
        // v0.21.239 (E4545-1): handling a weapon is no climb: EAICustomAction 10 MountedGunReload, 11 HolsterWeapon, 12 DrawWeapon,
        // 19 ActivateWeaponFlashlight (every weapon change took the copy's gravity and world collision for ~1.2 s)
        const bool weaponAction = ca == BioPawn_CustomActionReload || (ca >= 10 && ca <= 12) || ca == 19;
        const bool looks = ca >= 20 && ca <= 24;             // v0.21.240 (E4545-2): CA_LookAt_Mantle to CA_LookAt_StdSwatTurn, before the climb or turn
        const bool climbs = (ca != 0 && !weaponAction && !looks && ca != 132 && !SyncActions::IsMeleeAction(ca)) || phys == PHYS_Flying || phys == kPhysLadder;
        if (climbs) p.movementFlags |= MovementFlags::Traversing;
        static int s_climbAction = -1, s_climbLogs = 0;
        const int climbAction = climbs ? ca : -1;
        if (climbAction != s_climbAction) {
            s_climbAction = climbAction;
            if (climbs && s_climbLogs++ < 40)
                Log("SquadManager: we tell the others our " + eb.NameWithNumber(pawn) + " climbs: custom action " + std::to_string(ca) + ", physics " + std::to_string(phys));
        }
    }

    // v0.21.209 (E4380-1): a matinee here moves the squadmate we play: we have no control of it, whatever the host's scene does
    if (!host && pawn == m_possessed) {
        if (now - m_ownSceneCheckMs >= 100.0) {
            m_ownSceneCheckMs = now;
            UObject* scene = Field<uint8_t>(pawn, Actor_Physics) == PHYS_Interpolating ? CutsceneWatch::Get().PlayingHolding(pawn) : nullptr;
            if (scene && !m_ownSceneHolds && m_ownSceneLogs++ < 40)
                Log("SquadManager: " + eb.NameWithNumber(scene) + " here moves the " + eb.NameWithNumber(pawn) + " we play; the host is told");
            else if (!scene && m_ownSceneHolds && m_ownSceneLogs++ < 40)
                Log("SquadManager: the scene here let go of the " + eb.NameWithNumber(pawn) + " we play");
            m_ownSceneHolds = scene != nullptr;
        }
        if (m_ownSceneHolds) p.movementFlags |= kHeldByOwnScene;
    }
    if (host) NetManager::Get().Broadcast(CH_TRANSFORM, p, false);
    else NetManager::Get().SendToHost(CH_TRANSFORM, p, false);

    // v0.18.9 (WORKLIST_2026-10-22c N2): the host's Shepard's weapon goes to the clients too (every 5 s for late joiners)
    if (host && pawn && now - m_lastWeaponCheckMs > 250.0) {
        m_lastWeaponCheckMs = now;
        const std::string w = eb.WeaponClassName(pawn);
        // v0.21.235 (U28-1): empty hands are sent too (a scene took the weapon), once they last: a switch empties them for a moment
        if (!w.empty() || eb.IsDownOrDead(pawn)) m_unarmedSinceMs = 0;
        else if (m_unarmedSinceMs <= 0) m_unarmedSinceMs = now;
        const bool unarmed = m_unarmedSinceMs > 0 && now - m_unarmedSinceMs >= 400.0;
        if ((!w.empty() || unarmed) && (w != m_sentWeapon || pawn != m_sentWeaponPawn || now - m_weaponResendMs > 5000.0)) {
            m_weaponResendMs = now;
            m_sentWeapon = w;
            m_sentWeaponPawn = pawn;
            CompanionWeaponPacket wp{};
            wp.playerIndex = 0;
            CopyToField(wp.weaponClass, w);
            NetManager::Get().Broadcast(CH_COMBAT, wp, true);
        }
    }
    // v0.4.4: tell the host which weapon our companion holds, whenever it changes.
    if (!host && m_possessed && now - m_lastWeaponCheckMs > 250.0) {
        m_lastWeaponCheckMs = now;
        const std::string w = eb.WeaponClassName(pawn);
        if (!w.empty() && (w != m_sentWeapon || pawn != m_sentWeaponPawn)) {
            m_sentWeapon = w;
            m_sentWeaponPawn = pawn;
            CompanionWeaponPacket wp{};
            wp.playerIndex = NetManager::Get().MySlot();
            CopyToField(wp.weaponClass, w);
            NetManager::Get().SendToHost(CH_COMBAT, wp, true);
        }
    }
}

void SquadManager::HandleTransform(uint8_t fromSlot, const PawnTransformPacket& in) {
    PawnTransformPacket p = in;
    auto& net = NetManager::Get();
    if (net.IsHost()) {
        if (fromSlot == 0 || fromSlot >= kMaxPlayers) return;
        if (m_lend[fromSlot].active) return;              // v0.13.0: the story has it; we send its transforms
        if (p.movementFlags & kHeldByOwnScene) {          // v0.21.209
            const double t = EngineBridge::NowMs();
            if (t - m_heldLastMs[fromSlot] > 1000.0) m_heldSinceMs[fromSlot] = t;
            m_heldLastMs[fromSlot] = t;
        }
        if (m_ctrlWaitMs[fromSlot] > 0) {                 // v0.21.207: a client sends its squadmate only while it plays it
            Log("SquadManager: Player " + std::to_string(fromSlot + 1) + " plays its squadmate again " +
                std::to_string(static_cast<int>(EngineBridge::NowMs() - m_ctrlWaitMs[fromSlot])) + " ms after we gave it back");
            m_ctrlWaitMs[fromSlot] = 0;
        }
        p.playerIndex = fromSlot;                         // never trust the claimed slot
        net.Broadcast(CH_TRANSFORM, p, false, fromSlot);  // single source: relay the original
    } else {
        if (p.playerIndex >= kMaxPlayers) return;
        if (p.playerIndex == net.MySlot()) {
            // v0.13.0 (stage 9 §1): while the story borrows our squadmate the host sends where its copy is.
            if (m_clientLent && std::isfinite(p.posX) && std::isfinite(p.posY) && std::isfinite(p.posZ)) {
                m_lentPos = FVector(p.posX, p.posY, p.posZ);
                m_lentYaw = p.yaw;
                m_lentVel = std::isfinite(p.velX) && std::isfinite(p.velY) && std::isfinite(p.velZ) ? FVector(p.velX, p.velY, p.velZ) : FVector();
                m_haveLentPos = true;
            }
            return;
        }
    }
    TransformSample s;
    s.sequence = p.sequence;
    s.senderTimeMs = p.senderTimeMs;
    s.pos[0] = p.posX; s.pos[1] = p.posY; s.pos[2] = p.posZ;
    s.vel[0] = p.velX; s.vel[1] = p.velY; s.vel[2] = p.velZ;
    s.pitch = p.pitch; s.yaw = p.yaw; s.roll = p.roll;
    s.aimPitch = p.aimPitch; s.aimYaw = p.aimYaw;
    s.flags = p.movementFlags;
    for (float f : s.pos) if (!std::isfinite(f) || std::fabs(f) > 1e7f) return;   // reject garbage
    if (m_remote[p.playerIndex].Push(s, EngineBridge::NowMs())) m_remoteRecvMs[p.playerIndex] = EngineBridge::NowMs();
}

// v0.21.83 (15 Dec people session, report SESSION_REPORT_2026-12-15 ME3 #3): "co-op players began floating 4-5 feet off the ground for
// the host and continued that way until a cutscene happened"; nothing in the logs. A pawn's location is its collision cylinder's
// centre and its mesh hangs below by the mesh's Translation, so a copy drawn 130 units up has either a mesh offset or a cylinder
// height other than in normal play (a crouch whose end never ran, the downed pose, a get-up), or a physics mode that holds it up.
// Every 2 s the host compares each player's copy with its own first reading in normal play (walking, not crouched, not down, not
// climbing) and, while it stands, logs a change of 20 units or more, and its return. 40 lines per session.
void SquadManager::PuppetShapeWatch(uint8_t slot, APawn* pawn, bool traversing, double now) {
    EngineBridge& eb = EngineBridge::Get();
    ShapeWatch& w = m_shape[slot];
    if (w.pawn != pawn || w.epoch != eb.WorldEpoch()) { w = ShapeWatch{}; w.pawn = pawn; w.epoch = eb.WorldEpoch(); }
    if (now < w.nextMs) return;
    w.nextMs = now + 2000.0;
    UObject* mesh = Field<UObject*>(pawn, Pawn_Mesh);
    UObject* cyl = Field<UObject*>(pawn, Pawn_CylinderComponent);
    if (!mesh || !cyl || !eb.IsLiveObject(mesh) || !eb.IsLiveObject(cyl)) return;
    const float meshZ = Field<FVector>(mesh, Primitive_Translation).Z;
    const float cylH = Field<float>(cyl, Cylinder_CollisionHeight);
    const uint8_t phys = Field<uint8_t>(pawn, Actor_Physics);
    const bool crouched = (Field<uint32_t>(pawn, Pawn_Flags574) & Pawn_bIsCrouched) != 0;
    const bool down = eb.IsDownOrDead(pawn);
    if (!std::isfinite(meshZ) || !std::isfinite(cylH)) return;
    if (!w.haveBase) {
        if (phys == PHYS_Walking && !crouched && !down && !traversing) { w.haveBase = true; w.meshZ = meshZ; w.cylH = cylH; }
        return;
    }
    if (crouched || down || traversing) { w.offChecks = 0; return; }   // those change the shape on purpose; only a standing copy is compared
    const bool meshOff = std::fabs(meshZ - w.meshZ) >= 20.0f;
    const bool off = meshOff || std::fabs(cylH - w.cylH) >= 20.0f;
    w.offChecks = off ? w.offChecks + 1 : 0;
    // v0.21.85 (me3-qa 003073: the host's hits during the client's mantle left its copy's mesh offset z -55 against -88, 33 units up,
    // for the rest of the run; the 15 Dec 'floating' note): a copy that has stood drawn off for two checks in a row (4 s) gets its
    // height back: first the pawn's own mesh offset (SetMeshTranslationOffset(0, force), the native that moves the mesh for steps
    // and climbs), then, if the mesh is still off at the next check, the mesh's height itself (SetTranslation). 3 times per copy
    // in a world; the climb and crouch ends set it again by their own rules.
    if (meshOff && w.offChecks >= 2 && w.fixes < 3 && eb.IsA(pawn, "BioPawn") && Field<uint8_t>(pawn, BioPawn_CoverType) == 0) {
        const FVector mto = Field<FVector>(pawn, BioPawn_MeshTranslationOffset);
        const FVector want = Field<FVector>(pawn, BioPawn_DesiredMeshTranslationOffset);
        const bool second = w.fixes > 0 && w.offChecks >= 3;
        bool ok = false;
        if (!second) {
            Parms::SetMeshTranslationOffset parms{};
            parms.bForce = 1;
            ok = eb.Call(pawn, "SetMeshTranslationOffset", "BioPawn", &parms);
        } else {
            const FVector t = Field<FVector>(mesh, Primitive_Translation);
            Parms::SetTranslation parms{{t.X, t.Y, w.meshZ}};
            ok = eb.Call(mesh, "SetTranslation", "PrimitiveComponent", &parms);
        }
        ++w.fixes;
        char fix[320];
        snprintf(fix, sizeof(fix), "SquadManager: Player %d's %s has stood drawn %.0f units off its normal height for %d s: %s %s (its mesh "
                 "offset was %.0f,%.0f,%.0f, desired %.0f,%.0f,%.0f; fix %d of 3)", slot + 1, eb.NameWithNumber(pawn).c_str(), meshZ - w.meshZ,
                 w.offChecks * 2, second ? "mesh height set back with SetTranslation" : "mesh offset set to 0 with SetMeshTranslationOffset",
                 ok ? "(called)" : "(call FAILED)", mto.X, mto.Y, mto.Z, want.X, want.Y, want.Z, w.fixes);
        Log(fix);
    }
    if (off == w.off) return;
    w.off = off;
    if (m_shapeLogs >= 40) return;
    ++m_shapeLogs;
    char line[320];
    snprintf(line, sizeof(line), "SquadManager: Player %d's %s %s: mesh offset z %.0f (normal %.0f), collision height %.0f (normal %.0f); "
             "physics %d, crouched %d, down %d, climbing %d, collide world %d",
             slot + 1, eb.NameWithNumber(pawn).c_str(), off ? "is drawn off its normal height" : "is back to its normal height",
             meshZ, w.meshZ, cylH, w.cylH, phys, crouched ? 1 : 0, down ? 1 : 0, traversing ? 1 : 0,
             (Field<uint32_t>(pawn, Actor_Flags260) & Actor_bCollideWorld) ? 1 : 0);
    Log(line);
}

// v0.21.144 (me3-qa 003750/003764, Lev002's shuttle door: the host held W for 8 s and stopped after 17 units, level with the
// client's Garrus 60 units to his side; once Garrus had left, the same walk went out): the game's squadmates step aside for a
// player (SFXAI_Henchman.RespondToBump -> SFXAICmd_MoveAwayFromPlayer, SFXGame.txt #14414), but a player's squadmate has its AI
// off here and is put back at its player's spot every frame. When our pawn pushes for 0.3 s without getting anywhere while it
// touches one, that copy stops blocking until the two are apart.
static bool TouchingCylinders(APawn* a, APawn* b, float slack, float& apart, float& reach) {
    EngineBridge& eb = EngineBridge::Get();
    UObject* ca = Field<UObject*>(a, Pawn_CylinderComponent);
    UObject* cb = Field<UObject*>(b, Pawn_CylinderComponent);
    apart = reach = 0.0f;
    if (!ca || !cb) return false;
    const FVector d = eb.Location(a) - eb.Location(b);
    apart = d.Size2D();
    reach = Field<float>(ca, Cylinder_CollisionRadius) + Field<float>(cb, Cylinder_CollisionRadius);
    return apart <= reach + slack && std::fabs(d.Z) < Field<float>(ca, Cylinder_CollisionHeight) + Field<float>(cb, Cylinder_CollisionHeight);
}

void SquadManager::SetPuppetBlocks(APawn* pawn, bool blocks) {
    Parms::SetCollision sc{ (Field<uint32_t>(pawn, Actor_Flags260) & Actor_bCollideActors) ? 1u : 0u, blocks ? 1u : 0u, 0u };
    EngineBridge::Get().Call(pawn, "SetCollision", "Actor", &sc);
}

void SquadManager::YieldTick(double now) {
    EngineBridge& eb = EngineBridge::Get();
    APawn* mine = eb.PlayerPawn();
    if (mine && (!eb.IsA(mine, "BioPawn") || eb.IsDownOrDead(mine))) mine = nullptr;
    for (uint8_t slot = 0; slot < kMaxPlayers; ++slot) {
        PuppetYield& y = m_yield[slot];
        float apart = 0, reach = 0;
        if (y.pawn) {
            if (!eb.IsLiveObject(y.pawn) || eb.IsPendingKill(y.pawn)) { y = PuppetYield{}; continue; }
            if (eb.IsDownOrDead(y.pawn)) continue;                     // a downed body's collision is the game's
            if (mine && mine != y.pawn && TouchingCylinders(mine, y.pawn, 8.0f, apart, reach)) continue;
            SetPuppetBlocks(y.pawn, true);
            if (m_yieldLogs < 40) Log("SquadManager: " + eb.NameWithNumber(y.pawn) + " blocks our way again (" +
                                      std::to_string(static_cast<int>(now - y.sinceMs)) + " ms later)");
            y = PuppetYield{};
            continue;
        }
        APawn* pawn = slot == NetManager::Get().MySlot() ? nullptr : PawnForSlot(slot);
        const bool pushing = mine && pawn && pawn != mine && eb.CurrentGameMode() == 0 &&
                             Field<FVector>(mine, Actor_Acceleration).Size2D() > 50.0f &&
                             (Field<uint32_t>(pawn, Actor_Flags264) & Actor_bBlockActors) && !eb.IsDownOrDead(pawn) &&
                             TouchingCylinders(mine, pawn, 12.0f, apart, reach);
        if (!pushing) { y.pushSinceMs = 0; continue; }
        const FVector at = eb.Location(mine);
        if (y.pushSinceMs == 0 || (at - y.pushFrom).Size2D() > 15.0f) { y.pushSinceMs = now; y.pushFrom = at; continue; }
        if (now - y.pushSinceMs < 300.0) continue;
        SetPuppetBlocks(pawn, false);
        y.pawn = pawn;
        y.sinceMs = now;
        y.pushSinceMs = 0;
        if (m_yieldLogs++ < 40) {
            char line[260];
            snprintf(line, sizeof(line), "SquadManager: Player %d's %s stood in our way at (%.0f, %.0f, %.0f) (%.1f units apart, bodies touch at %.1f); "
                     "we can pass through it until we are apart (blocks now %d)", slot + 1, eb.NameWithNumber(pawn).c_str(), at.X, at.Y, at.Z,
                     apart, reach, (Field<uint32_t>(pawn, Actor_Flags264) & Actor_bBlockActors) ? 1 : 0);
            Log(line);
        }
    }
}

// v0.21.149 (me3-qa 003804, Leviathan's dive): the host's position is its Atlas's, the spot where our own Kismet spawns our Atlas.
// Our Shepard copy was put there first, our spawner didn't spawn until the host walked off, and the fade back from black comes after
// it in the same chain: 93 s of black. True = keep the copy above the spot (60 s at most) until an Atlas is there on our screen.
bool SquadManager::WaitForOurAtlas(APawn* shepard, const FVector& hostPos, double now) {
    EngineBridge& eb = EngineBridge::Get();
    const auto isAtlas = [&eb](APawn* p) { return p && std::string(eb.Name(eb.ClassOf(p))).find("Atlas") != std::string::npos; };
    if (m_atlasWaitSinceMs > 0 && m_atlasWaitEpoch != eb.WorldEpoch()) { m_atlasWaitSinceMs = 0; m_atlasWaiting = false; }
    // decided once, as the host gets in: one that stood here already may be left behind when the host's walks off
    if (!m_atlasWaiting && m_atlasWaitSinceMs > 0 && m_hostSpecialMode == 2) return false;
    const char* over = nullptr;
    if (!NetManager::Get().IsClient() || m_hostSpecialMode != 2) over = "the host is out of it";
    else if (isAtlas(shepard)) over = "we are in ours";
    else for (APawn* p : m_pawns)
        if (p != shepard && isAtlas(p) && !eb.IsPendingKill(p) && (eb.Location(p) - hostPos).Size() < 500.0f) { over = "one stands there on our screen"; break; }
    if (m_hostSpecialMode == 2 && m_atlasWaitSinceMs == 0) { m_atlasWaitSinceMs = now; m_atlasWaitEpoch = eb.WorldEpoch(); }
    if (!over && now - m_atlasWaitSinceMs > 60000.0) over = "60 s passed without one";
    if (!over) {
        if (!m_atlasWaiting) Log("SquadManager: the host is in an Atlas that isn't on our screen yet; our Shepard copy stays above its spot so ours can appear");
        m_atlasWaiting = true;
        return true;
    }
    if (m_atlasWaiting) {
        char line[200];
        snprintf(line, sizeof(line), "SquadManager: our Shepard copy follows the host's Atlas again after %.1f s (%s)", (now - m_atlasWaitSinceMs) / 1000.0, over);
        Log(line);
    }
    m_atlasWaiting = false;
    if (m_hostSpecialMode != 2) m_atlasWaitSinceMs = 0;   // else it stays set: one wait per special section
    return false;
}

void SquadManager::ApplyRemoteTransforms(double now) {
    EngineBridge& eb = EngineBridge::Get();
    YieldTick(now);   // v0.21.144
    SwapArenaShepard(now);   // v0.21.238: before the check for the hub's bodies: a combat Shepard keeps those off
    ArmArenaSquad(now);
    const uint8_t me = NetManager::Get().MySlot();
    // v0.7.0: on the Normandy remote players are WalkBodies; our own Shepard is ours to walk again
    // (collision back on, so it touches its own streaming triggers).
    if (WalkBodies::Get().Active()) {
        if (NetManager::Get().IsClient()) { SetHostShepardPuppet(nullptr); FollowHostOutOfFight(now); }   // v0.21.177
        return;
    }
    // v0.21.273 (F2-10; ME2's v0.21.163, me2-qa 003384: the host opened the next map while the client stayed, and the client's copy of Shepard
    // was put at that map's coordinates, a deadly spot here): the host's positions belong to the host's map
    if (NetManager::Get().IsClient()) {
        const std::string& hostMap = WorldSync::Get().HostMap();
        if (!hostMap.empty() && _stricmp(hostMap.c_str(), eb.MapName().c_str()) != 0) {
            if (!m_otherMapLogged) Log("SquadManager: the host is on " + hostMap + ", we are on " + eb.MapName() + ": the players' positions wait until we are on its map");
            m_otherMapLogged = true;
            return;
        }
        m_otherMapLogged = false;
    }
    for (uint8_t slot = 0; slot < kMaxPlayers; ++slot) {
        if (slot == me) continue;
        if (m_remote[slot].Empty()) { WatchSkip(slot, "no transforms received", now); continue; }
        APawn* pawn = PawnForSlot(slot);
        if (!pawn) { WatchSkip(slot, "no pawn for this slot (claim? squadmate not in the world?)", now); continue; }
        if (slot != 0 && SquadlessSection()) { WatchSkip(slot, "the story's own squadmate in the forward base", now); continue; }   // v0.21.259 (E591-2)
        if (slot != 0 && NetManager::Get().IsHost() && m_hostSpecialMode) { WatchSkip(slot, "special section", now); continue; }   // v0.7.0 item 21: their AI fights meanwhile
        if (slot != 0 && NetManager::Get().IsHost() && SyncActions::Get().HostHolds(slot)) { WatchSkip(slot, "enemy grab", now); continue; }   // v0.8.0 item 27: grab animation owns it
        if (slot != 0 && NetManager::Get().IsHost() && m_lend[slot].active) { WatchSkip(slot, "lent to the story", now); continue; }   // v0.13.0
        if (slot != 0) SetPuppetAI(pawn, true);
        else if (NetManager::Get().IsClient()) SetHostShepardPuppet(pawn);
        // Host: during our own cutscene the matinee animates the companion; moving it to the
        // client's position every frame froze it (stage 3 run 2: "no animations for the co-op player").
        if (slot != 0 && NetManager::Get().IsHost() && WorldSync::Get().LocalCinematic()) { WatchSkip(slot, "our cutscene", now); continue; }
        if (slot == 0 && pawn == m_ragdollPuppet) continue;   // v0.5.0: the downed host lies where he fell
        // v0.21.256 (E207-1, me3-qa RUNT2 000207): so does a downed squadmate: its body held its place, and was moved to its player's spot each second
        if (slot != 0 && eb.IsA(pawn, "BioPawn") && (Field<uint32_t>(pawn, BioPawn_FlagsE20) & (BioPawn_bIsDead | BioPawn_bIsDowned))) {
            m_moveRefusedSinceMs[slot] = 0;
            WatchSkip(slot, "down: its body lies where it fell", now);
            continue;
        }
        if (CutsceneWatch::Get().AheadSceneHolds(pawn, now)) {   // v0.21.170 (E3978-1)
            m_moveRefusedSinceMs[slot] = 0;
            WatchSkip(slot, "our scene ahead of the host's plays it", now);
            continue;
        }
        TransformSample s;
        // v0.21.175 (E4059-1, me3-qa 004068; ME1's E4053-1): the thresher maw's scene puts the host's Shepard from the arena to (0, 0, 0) and
        // back, 51000 units. Blended over the time between two samples, our copy (we are in it while lent) entered the bridge's and the boss
        // road's stream triggers on the way, and the scene's own level was unloaded. Further than this between two samples is a teleport
        const float snap = slot == 0 && NetManager::Get().IsClient() ? 3000.0f : 0.0f;
        if (!m_remote[slot].Sample(now, s, snap)) {
            if (m_traversePuppet[slot]) {                // v0.18.24 (S11.1): its samples stopped mid-climb: collision back
                m_traversePuppet[slot] = false;
                Field<uint32_t>(pawn, Actor_Flags260) |= Actor_bCollideWorld;
                Parms::SetPhysics ph{ PHYS_Falling, {} };
                eb.Call(pawn, "SetPhysics", "Actor", &ph);
            }
            WatchSkip(slot, "no interpolation sample", now);
            continue;
        }
        // v0.21.245 (E4572-1): our pawn is still the mounted gun when the host has stepped off it (or not yet when the host is on it)
        const bool onGun = slot == 0 && NetManager::Get().IsClient() && eb.IsA(pawn, "SFXVehicle_MountedGun");
        if (onGun) {
            if (!m_hostSpecialMode) { WatchSkip(slot, "our pawn is the mounted gun, the host isn't on it", now); continue; }
            const FVector at = eb.Location(pawn);
            s.pos[0] = at.X; s.pos[1] = at.Y; s.pos[2] = at.Z;
            s.vel[0] = s.vel[1] = s.vel[2] = 0.0f;
            s.flags &= ~MovementFlags::Traversing;
        }
        // Host guard: never move our companion to a client position far from our Shepard (a
        // client in an unloaded world sends its parking-spot or falling position).
        if (slot != 0 && NetManager::Get().IsHost()) {
            const FVector want(s.pos[0], s.pos[1], s.pos[2]);
            APawn* shep = eb.PlayerPawn();
            if (shep && (want - eb.Location(shep)).Size() > kMaxRemoteCompanionDistance) {
                if (!m_warnedFar[slot]) {
                    m_warnedFar[slot] = true;
                    char line[200];
                    snprintf(line, sizeof(line), "SquadManager: ignoring Player %d's companion position %.0f units from Shepard (client world not ready?)",
                             slot + 1, (want - eb.Location(shep)).Size());
                    Log(line);
                }
                WatchSkip(slot, "too far from Shepard (guard)", now);
                continue;
            }
            if (m_warnedFar[slot]) { m_warnedFar[slot] = false; Log("SquadManager: Player " + std::to_string(slot + 1) + "'s companion position is near Shepard again"); }
        }
        // v0.18.24 (S11.1): while its player climbs, our copy has no gravity and no world collision (the crates pushed it up
        // and gravity dropped it back); afterwards both come back and it lands
        const bool traversing = (s.flags & MovementFlags::Traversing) != 0;
        if (traversing && !m_traversePuppet[slot]) {
            m_traversePuppet[slot] = true;
            Field<uint32_t>(pawn, Actor_Flags260) &= ~Actor_bCollideWorld;
            if (m_traverseLogs++ < 30) Log("SquadManager: Player " + std::to_string(slot + 1) + "'s " + eb.NameWithNumber(pawn) + " climbs: our copy follows its path (no gravity, no world collision)");
        } else if (!traversing && m_traversePuppet[slot]) {
            m_traversePuppet[slot] = false;
            Field<uint32_t>(pawn, Actor_Flags260) |= Actor_bCollideWorld;
            Parms::SetPhysics ph{ PHYS_Falling, {} };
            eb.Call(pawn, "SetPhysics", "Actor", &ph);
            if (m_climbEndLogs++ < 30) {   // v0.21.83: the end of a climb (the start had its own line, capped at 30)
                const FVector at = eb.Location(pawn);
                char line[220];
                snprintf(line, sizeof(line), "SquadManager: Player %d's %s climb ends at (%.0f, %.0f, %.0f); world collision back, falling (physics now %d)",
                         slot + 1, eb.NameWithNumber(pawn).c_str(), at.X, at.Y, at.Z, Field<uint8_t>(pawn, Actor_Physics));
                Log(line);
            }
        }
        const bool atlasWait = slot == 0 && WaitForOurAtlas(pawn, FVector(s.pos[0], s.pos[1], s.pos[2]), now);   // v0.21.149
        PuppetCrouch(slot, pawn, s.flags, now);   // v0.21.206: before the move, which its height decides
        const bool moved = eb.ApplyPuppetTransform(pawn, FVector(s.pos[0], s.pos[1], s.pos[2] + (atlasWait ? 600.0f : 0.0f)), FRotator(s.pitch, s.yaw, s.roll),
                                                   FVector(s.vel[0], s.vel[1], s.vel[2]));
        if (!atlasWait && !traversing) PuppetMoveRefused(slot, pawn, FVector(s.pos[0], s.pos[1], s.pos[2]), moved, now);   // v0.21.92
        if (traversing) Field<uint8_t>(pawn, Actor_Physics) = PHYS_None;   // after: ApplyPuppetTransform may set walking
        else if (!atlasWait) PuppetFallWatch(slot, pawn, s.vel[2], now);                    // v0.21.8: the long fall on the other screens
        if (slot != 0 && NetManager::Get().IsHost()) PuppetShapeWatch(slot, pawn, traversing, now);   // v0.21.83
        if (now < m_applyWatchUntilMs) {
            const FVector got = eb.Location(pawn);
            char line[200];
            snprintf(line, sizeof(line), "moved %s to (%.0f, %.0f, %.0f); now at (%.0f, %.0f, %.0f)", eb.NameWithNumber(pawn).c_str(),
                     s.pos[0], s.pos[1], s.pos[2], got.X, got.Y, got.Z);
            WatchSkip(slot, line, now);
        }

        // Host: hold the weapon the client holds (checked once a second; switching takes a moment). v0.18.9 (22c N2): a client
        // the same for the host's Shepard copy and the other players' squadmates
        const bool applyWeapon = NetManager::Get().IsHost() ? slot != 0 : slot != NetManager::Get().MySlot();
        // v0.18.53 (3 Nov session: "SFXPawn_Liara_0 has no SFXWeapon_AssaultRifle_Avenger in its inventory" after the client
        // went from Kaidan to Liara): a weapon sent for the player's last squadmate is not tried on its new one
        if (NetManager::Get().IsHost() && slot != 0 && !m_remoteWeapon[slot].empty() && m_remoteWeaponFor[slot] != m_claims[slot]) {
            m_remoteWeapon[slot].clear();
            m_warnedWeapon[slot] = false;
        }
        // v0.21.235 (U28-1): in a scene our own copy of it takes Shepard's weapon and gives it back; we step in only when it differs for 2 s
        const bool shepardHere = slot == 0 && NetManager::Get().IsClient();
        const bool scene = NetManager::Get().IsClient() && (WorldSync::Get().LocalCinematic() || WorldSync::Get().LocalConversationRunning() ||
                                                            CutsceneWatch::LocalSceneRunning());
        bool settling = false;
        if (shepardHere) {
            if ((m_hostUnarmed || !m_remoteWeapon[0].empty()) && eb.WeaponClassName(pawn) != m_remoteWeapon[0]) {
                if (m_weaponDiffersMs <= 0) m_weaponDiffersMs = now;
            } else m_weaponDiffersMs = 0;
            settling = scene && now - m_weaponDiffersMs < 2000.0;
            if (m_hostUnarmed && m_weaponDiffersMs > 0 && !settling && now - m_weaponAppliedMs[0] > 1000.0 && !HostShepardDead()) {
                m_weaponAppliedMs[0] = now;
                const std::string had = eb.WeaponClassName(pawn);
                UObject* inv = Field<UObject*>(pawn, Pawn_InvManager);
                Parms::SetWeaponImmediately none{ nullptr, 0 };
                const bool ok = inv && !eb.IsPendingKill(inv) && eb.Call(inv, "SetWeaponImmediately", "SFXInventoryManager", &none);
                if (m_unarmedLogs++ < 40)
                    Log("SquadManager: " + eb.NameWithNumber(pawn) + " puts away " + had + ", the host's Shepard holds nothing" + (scene ? " (in a scene)" : "") +
                        (!ok ? ": FAILED" : eb.WeaponClassName(pawn).empty() ? "" : ": still in hand"));
            }
        } else settling = scene;                         // another player's squadmate: the scene's, until it ends
        if (shepardHere) DropLeftSceneWeapon(pawn, scene, now);   // v0.21.238
        if (applyWeapon && !settling && !m_remoteWeapon[slot].empty() && now - m_weaponAppliedMs[slot] > 1000.0) {
            m_weaponAppliedMs[slot] = now;
            const bool differs = eb.WeaponClassName(pawn) != m_remoteWeapon[slot];
            if (differs && scene && m_unarmedLogs++ < 40)
                Log("SquadManager: " + eb.NameWithNumber(pawn) + " takes " + m_remoteWeapon[slot] + " in a scene, as on the host");
            bool equipped = differs && eb.EquipWeaponByClass(pawn, m_remoteWeapon[slot]);
            // v0.18.110 (D1): a heavy weapon the player picked up isn't in this copy's inventory: made here, then held
            if (differs && !equipped) {
                UClass* wc = eb.FindClass(m_remoteWeapon[slot].c_str());
                if (IsHeavyWeaponClass(wc) && GiveHeavyWeapon(pawn, wc, "the player holds it", slot != 0)) equipped = true;
            }
            // v0.8.0 item 31: "changing weapon" callout on the client's squadmate.
            if (equipped && !scene && GameState::Get().Settings().squadVoices.load()) eb.TriggerVocalization(kVocChangingWeapon, pawn);
            if (differs && !equipped &&
                !m_warnedWeapon[slot]) {
                m_warnedWeapon[slot] = true;
                Log("SquadManager: " + eb.NameWithNumber(pawn) + " has no " + m_remoteWeapon[slot] + " in its inventory");
            }
        }

        // Spectating client: our camera looks where the host looks.
        if (slot == 0 && m_spectating && !m_possessed) {
            if (UObject* pc = eb.PC()) {
                FRotator aim(s.aimPitch, s.aimYaw, 0);
                Field<FRotator>(pc, Actor_Rotation) = aim;
                Field<FRotator>(pc, PC_TargetViewRotation) = aim;
                Field<FRotator>(pc, PC_BlendedTargetViewRotation) = aim;
                Field<FVector>(pc, Actor_Location) = FVector(s.pos[0], s.pos[1], s.pos[2]);
            }
        }
    }
}

// ---------------------------------------------------------------------------
// Claims & roster
// ---------------------------------------------------------------------------
void SquadManager::RequestClaim(SquadmateID id) {
    if (!NetManager::Get().IsClient() || !NetManager::Get().IsHandshaken()) return;
    SelectSquadmateRequestPacket p{};
    p.requestedSquadmate = id;
    NetManager::Get().SendToHost(CH_LOBBY, p, true);
}

void SquadManager::HandleClaimRequest(uint8_t fromSlot, const SelectSquadmateRequestPacket& p) {
    if (!NetManager::Get().IsHost() || fromSlot == 0 || fromSlot >= kMaxPlayers) return;
    SelectSquadmateResponsePacket resp{};
    resp.playerIndex = fromSlot;
    resp.assignedSquadmate = p.requestedSquadmate;

    // v0.15.0 (3-player session fix 4): a lent squadmate whose claim is released or changed goes to the host's
    // AI cleanly, and its player is told it is no longer lent (before the claim changes, under the old name).
    auto endLend = [&](const char* why) {
        if (m_lend[fromSlot].active && p.requestedSquadmate != m_claims[fromSlot]) SetLend(fromSlot, false, why);
    };
    if (p.requestedSquadmate == SquadmateID::None) {
        endLend("claim released");
        if (APawn* c = FindCompanion(m_claims[fromSlot])) SetPuppetAI(c, false);
        m_claims[fromSlot] = SquadmateID::None;
        resp.success = 1;
    } else if (!GetSquadmateInfo(p.requestedSquadmate)) {
        CopyToField(resp.reason, "Unknown squadmate.");
    } else if (std::find(m_available.begin(), m_available.end(), p.requestedSquadmate) == m_available.end() &&
               (RefreshAvailable(), true) &&   // v0.6.0: a claim right after joining beat the 1 s refresh (Cowork)
               std::find(m_available.begin(), m_available.end(), p.requestedSquadmate) == m_available.end()) {
        CopyToField(resp.reason, m_hostInMission ? "Not in this mission's squad." : "Not recruited in host save.");
    } else {
        bool taken = false;
        for (uint8_t s = 1; s < kMaxPlayers; ++s) if (s != fromSlot && m_claims[s] == p.requestedSquadmate) taken = true;
        // v0.18.4 (S2.6): a squadmate kept for a player who dropped, for a minute
        std::string reservedFor;
        const std::string me = NetManager::Get().SlotName(fromSlot);
        for (const Reservation& r : m_reserved)
            if (r.squad == p.requestedSquadmate && r.name != me && EngineBridge::NowMs() < r.untilMs) reservedFor = r.name;
        if (taken) {
            CopyToField(resp.reason, "Already claimed by another player.");
        } else if (!reservedFor.empty()) {
            CopyToField(resp.reason, ("Kept for " + reservedFor + " (rejoining).").c_str());
        } else {
            endLend("claim changed");
            if (m_claims[fromSlot] != p.requestedSquadmate)
                if (APawn* old = FindCompanion(m_claims[fromSlot])) SetPuppetAI(old, false);
            m_claims[fromSlot] = p.requestedSquadmate;
            resp.success = 1;
        }
    }
    NetManager::Get().SendToSlot(fromSlot, CH_LOBBY, resp, true);
    if (resp.success && p.requestedSquadmate != SquadmateID::None) LendIfInUse(fromSlot);   // v0.15.0
    if (resp.success && p.requestedSquadmate == SquadmateID::None && fromSlot < kMaxPlayers) {   // v0.21.277 (E366-1): or the same squadmate claimed
        m_remoteWeapon[fromSlot].clear();                                                        // again is given what the player held last
        m_warnedWeapon[fromSlot] = false;
    }
    m_rosterDirty = true;
    const SquadmateInfo* info = GetSquadmateInfo(p.requestedSquadmate);
    Log("SquadManager: Player " + std::to_string(fromSlot + 1) + " claim " + (info ? info->name : "release") +
        (resp.success ? " accepted" : " rejected: " + SafeString(resp.reason)));
}

void SquadManager::HandleClaimResponse(const SelectSquadmateResponsePacket& p) {
    if (p.playerIndex != NetManager::Get().MySlot()) return;
    const SquadmateInfo* info = GetSquadmateInfo(p.assignedSquadmate);
    // v0.9.0 (5.2): the host released our claim (story removed our squadmate, or not in the squad).
    if (p.success && !info && p.reason[0]) {
        m_squadLostNotice = SafeString(p.reason);
        GameState::Get().SetStatus(m_squadLostNotice + ". Pick another squadmate in the overlay.");
        Log("SquadManager: the host released our squadmate: " + m_squadLostNotice);
        return;
    }
    if (p.success && info) m_squadLostNotice.clear();
    if (p.success) {
        // v0.21.115 (me3-qa 003348: a claim of the squadmate we already play put up "Claimed Garrus Vakarian. Taking control...",
        // and no possession followed to replace it): say we control it, as the possession does
        if (info && m_possessed && EngineBridge::Get().IsLiveObject(m_possessed) && FindCompanion(p.assignedSquadmate) == m_possessed) {
            m_possessionStatus = std::string("Controlling ") + info->name + ".";
            GameState::Get().SetStatus(m_possessionStatus);
            Log(std::string("SquadManager: the host accepted our claim of ") + info->name + ", whom we already control");
            return;
        }
        // v0.21.12 (17 Nov L4: "You take control in the next combat mission" was stale since hubs: a claimed squadmate is
        // the player's body in hubs too, 18 Oct decision)
        const char* when = m_hostInMission ? ". Taking control..."
                         : WalkBodies::Get().Active() ? ". You walk as them here."
                                                      : ". You take control when the next mission or hub loads.";
        GameState::Get().SetStatus(info ? std::string("Claimed ") + info->name + when : std::string("Released your squadmate."));
    } else {
        GameState::Get().SetStatus("Claim rejected: " + SafeString(p.reason));
    }
}

void SquadManager::BroadcastRoster() {
    SquadRosterResponsePacket p{};
    p.inMission = m_hostInMission ? 1 : 0;
    p.availableSquadCount = static_cast<uint8_t>(std::min<size_t>(m_available.size(), 8));
    for (uint8_t i = 0; i < p.availableSquadCount; ++i) p.availableSquad[i] = m_available[i];
    for (uint8_t s = 0; s < kMaxPlayers; ++s) {
        p.claimedByPlayer[s] = m_claims[s];
        p.slotConnected[s] = NetManager::Get().IsSlotReady(s) ? 1 : 0;
        if (p.slotConnected[s]) CopyToField(p.playerNames[s], NetManager::Get().SlotName(s));
    }
    const int difficulty = EngineBridge::Get().GetDifficulty();
    p.hostDifficulty = difficulty >= 0 ? static_cast<uint8_t>(difficulty) : 0xFF;
    p.hostSpecialMode = m_hostSpecialMode;
    if (m_hostInMission) CopyToField(p.currentMissionMap, EngineBridge::Get().MapName());
    NetManager::Get().Broadcast(CH_LOBBY, p, true);
}

void SquadManager::HandleRoster(const SquadRosterResponsePacket& p) {
    if (!NetManager::Get().IsClient()) return;
    const bool wasInMission = m_hostInMission;
    m_hostInMission = p.inMission != 0;
    if (m_hostInMission != wasInMission) {            // v0.21.177 (E4099-1)
        (m_hostInMission ? m_hostFightSinceMs : m_hostFightEndMs) = EngineBridge::NowMs();
        m_hostFightEpoch = EngineBridge::Get().WorldEpoch();
        m_fightReturnTries = 0;
        m_fightDroneChecked = false;
        m_fightReturnTryMs = 0;
    }
    if (m_hostInMission) m_hostFightMap = SafeString(p.currentMissionMap);
    m_available.clear();
    for (uint8_t i = 0; i < p.availableSquadCount && i < 8; ++i)
        if (GetSquadmateInfo(p.availableSquad[i])) m_available.push_back(p.availableSquad[i]);
    for (uint8_t s = 0; s < kMaxPlayers; ++s)
        m_claims[s] = GetSquadmateInfo(p.claimedByPlayer[s]) ? p.claimedByPlayer[s] : SquadmateID::None;
    WorldSync::Get().SetHostDifficulty(p.hostDifficulty);
    const uint8_t special = SpecialModeName(p.hostSpecialMode) ? p.hostSpecialMode : 0;
    if (special != m_hostSpecialMode)
        Log(special ? "SquadManager: the host entered a special section (" + std::string(SpecialModeName(special)) + "); watching the host"
                    : std::string("SquadManager: the host's special section ended"));
    m_hostSpecialMode = special;
    for (uint8_t s = 0; s < kMaxPlayers; ++s) {
        m_slotOnline[s] = p.slotConnected[s] != 0;
        m_playerNames[s] = m_slotOnline[s] ? SafeString(p.playerNames[s]) : std::string();
    }
}

// ---------------------------------------------------------------------------
// Vitals (host-authoritative health of every player's pawn)
// ---------------------------------------------------------------------------
// v0.21.183 (me3-qa 004186, 004188: 'RUNT (2) DOWN' on the host's screen in the arena's lobby): a player down when its squadmate goes with
// its level got no further entry, so it stayed down on every screen, also for itself: the next host scene's end put its input lock back.
bool SquadManager::DropGoneDown(uint8_t slot, double now) {
    if (!m_haveVitals[slot] || !m_allVitals[slot].downed || now - m_vitalsMs[slot] < kDownGoneMs) return false;
    m_haveVitals[slot] = false;
    m_allVitals[slot] = PlayerVitalsEntry{};
    m_loggedDowned[slot] = false;
    Log("SquadManager: Player " + std::to_string(slot + 1) + " was down when its squadmate left this world; not down any more");
    return true;
}

void SquadManager::BroadcastVitals() {
    EngineBridge& eb = EngineBridge::Get();
    PlayerVitalsPacket p{};
    for (uint8_t s = 0; s < kMaxPlayers; ++s) {
        if (s != 0 && (m_claims[s] == SquadmateID::None || !NetManager::Get().IsSlotReady(s))) continue;
        APawn* pawn = (s == 0 && NetManager::Get().IsHost()) ? HostShepardBody() : PawnForSlot(s);   // v0.21.89: not the gun
        if (!pawn) { if (s != 0) DropGoneDown(s, EngineBridge::NowMs()); continue; }   // v0.21.183
        PlayerVitalsEntry& e = p.entries[p.count++];
        e.playerIndex = s;
        e.health = eb.GetHealth(pawn);
        e.healthMax = eb.GetMaxHealth(pawn);
        e.shields = eb.GetShields(pawn);
        e.shieldsMax = eb.GetMaxShields(pawn);
        e.downed = (eb.IsDownOrDead(pawn) || (s == 0 && m_hostDowned)) ? 1 : 0;
        m_allVitals[s] = e;
        m_haveVitals[s] = true;
        m_vitalsMs[s] = EngineBridge::NowMs();
        if ((e.downed != 0) != m_loggedDowned[s]) {
            m_loggedDowned[s] = e.downed != 0;
            Log("SquadManager: Player " + std::to_string(s + 1) + "'s " + eb.NameWithNumber(pawn) +
                (e.downed ? " is down" : " is back up"));
        }
    }
    // v0.6.0: the squad's medi-gel and the downed host's bleed-out time.
    // v0.21.61 (me3-qa 002401): a dead Shepard's inventory reads 0 medi-gel; the squad's count stays the last one until the reload.
    APawn* shepBody = HostShepardBody();
    if (shepBody && (m_hostDowned || m_hostMedigel < 0 || !eb.IsDownOrDead(shepBody))) m_hostMedigel = eb.GetMedigel(shepBody);
    p.hostMedigel = static_cast<int16_t>(std::max(-1, std::min(m_hostMedigel, 32767)));
    const float bleed = BleedOutSeconds();
    p.bleedOutTenths = bleed < 0.0f ? 0 : static_cast<uint16_t>(std::min(65535.0f, std::max(1.0f, bleed * 10.0f)));
    if (p.count) NetManager::Get().Broadcast(CH_COMBAT, p, true);
}

void SquadManager::ApplyVitals(const PlayerVitalsPacket& p) {
    if (!NetManager::Get().IsClient()) return;
    EngineBridge& eb = EngineBridge::Get();
    const uint8_t me = NetManager::Get().MySlot();
    m_hostMedigel = p.hostMedigel;
    m_bleedOutTenths = p.bleedOutTenths;
    MirrorMedigel();
    for (uint8_t i = 0; i < p.count && i < kMaxPlayers; ++i) {
        const PlayerVitalsEntry& e = p.entries[i];
        if (e.playerIndex < kMaxPlayers) { m_allVitals[e.playerIndex] = e; m_haveVitals[e.playerIndex] = true; m_vitalsMs[e.playerIndex] = EngineBridge::NowMs(); }
        if (e.playerIndex == 0) {
            const bool wasDown = m_hostVitals.downed != 0, wasDead = HostShepardDead();
            m_hostVitals = e;
            if (HostShepardDead()) {                 // v0.21.61: no revive any more; the host is on its mission failure screen
                if (!wasDead) {
                    GameState::Get().SetStatus("Shepard has died. Waiting for the host to load a save...");
                    Log("SquadManager: the host's Shepard died; no revive until the host loads a save");
                }
            // v0.21.147 (003780): a player still without a squadmate has no power wheel; it must claim one first
            } else if (e.downed && !wasDown)
                GameState::Get().SetStatus(m_possessed ? "Shepard is down! Use Unity (medi-gel) from your power wheel."
                                                       : "Shepard is down! Claim a squadmate, then use Unity (medi-gel) from your power wheel.");
            // v0.21.128 (003484): our squadmate went down while Shepard was down; Shepard is up again and can revive it
            else if (!e.downed && wasDown && !wasDead)
                GameState::Get().SetStatus(m_myVitals.downed ? "Shepard is back up. Wait for the host to revive you." : "Shepard is back up.");
        }
        if (e.playerIndex != me) continue;
        if (!e.downed) m_mySelfUpMs = 0;             // v0.21.275 (D35)
        else if (m_mySelfUpMs <= 0)
            if (const std::string why = HostCantHelp(); !why.empty()) {
                m_mySelfUpMs = EngineBridge::NowMs();
                Log("SquadManager: we are down and " + why + ": up by ourselves in 15 s");
                if (m_myVitals.downed) GameState::Get().SetStatus("You are down and " + why + ": you get up by yourself in 15 seconds.");
            }
        const bool wasDowned = m_myVitals.downed != 0;
        const PlayerVitalsEntry prev = m_myVitals;
        m_myVitals = e;
        if (!m_possessed || !IsLivePawn(m_possessed) || eb.IsPendingKill(m_possessed)) continue;   // v0.17.0 (crash dumps 22:09/22:26)
        // v0.18.0 (P3.4, "health bar jitters", 8:46): our game regenerates shields between packets and every packet snapped
        // them back. Take the host's number only when it changed since the last packet (damage, the host's own regen),
        // or when ours is far off (a quarter of the maximum).
        const bool first = m_vitalsAppliedFor != m_possessed;
        m_vitalsAppliedFor = m_possessed;
        const double nowMs = EngineBridge::NowMs();
        if (e.health >= 0) {
            const float local = eb.GetHealth(m_possessed), want = std::max(1.0f, e.health);
            const bool changed = first || std::fabs(e.health - prev.health) > 1.0f;
            const float maxH = std::max(eb.GetMaxHealth(m_possessed), 1.0f);
            // v0.21.149 (003793: 83 here, 200 on the host for 14 s): once neither number has moved for 2 s the host's is taken too
            if (changed || m_hpHostSinceMs <= 0) m_hpHostSinceMs = nowMs;
            if (first || std::fabs(local - m_hpLocalLast) > 0.5f) m_hpLocalSinceMs = nowMs;
            m_hpLocalLast = local;
            const bool settled = !e.downed && nowMs - m_hpHostSinceMs > 2000.0 && nowMs - m_hpLocalSinceMs > 2000.0;
            if (std::fabs(local - want) > 1.0f && (changed || settled || std::fabs(local - want) > maxH * 0.25f)) {
                if (settled) LogDebug("SquadManager: our health stood at " + std::to_string(static_cast<int>(local)) + ", the host's at " +
                                      std::to_string(static_cast<int>(want)) + "; the host's taken");
                eb.SetHealth(m_possessed, want);
            }
        }
        if (e.shields >= 0) {
            const float local = eb.GetShields(m_possessed);
            const bool changed = first || std::fabs(e.shields - prev.shields) > 1.0f;
            const float maxS = std::max(eb.GetMaxShields(m_possessed), 1.0f);
            // v0.18.4 (WORKLIST_2026-10-20d S8, X15: the shield bar still jittered while regenerating): while the host's shields
            // rise, each packet is a little behind our own regen and pulled our bar back. Rising: only lift ours to it; ours
            // goes down to the host's on damage (the host's number fell) or when it is a quarter off.
            const bool rising = !first && e.shields > prev.shields + 1.0f;
            const bool farOff = std::fabs(local - e.shields) > maxS * 0.25f;   // ("far" is a Windows macro)
            const bool apply = farOff || (changed && (!rising || local < e.shields));
            // v0.21.233 (E4518-1): the host's stand still below their maximum (under fire): ours don't recharge ahead of them
            const bool held = !first && !rising && e.shields < e.shieldsMax - 1.0f && local > e.shields - 1.0f;
            if (std::fabs(local - e.shields) > 1.0f && (apply || held)) eb.SetShields(m_possessed, e.shields);
            if (held || rising)
                for (UObject* s : ShieldLayers(eb, m_possessed)) {
                    float& timer = Field<float>(s, Shield_RegenTimer);
                    timer = held ? std::max(timer, 0.75f) : 0.0f;   // the vitals come every 0.25 s
                }
        }
        // v0.18.6 (WORKLIST_2026-10-21 T7.4, d13: "the redness on the HUD does not appear; players die suddenly"): the
        // host's numbers fell, so our game never ran its own hit path: give the player the hit feedback a player pawn gets.
        if (!first && !e.downed && (e.shields < prev.shields - 1.0f || e.health < prev.health - 1.0f))
            HitFeedback(e.shields < prev.shields - 1.0f && e.health >= prev.health - 1.0f);
        if (e.downed && !wasDowned) {
            eb.SetInputLocked(true);
            // v0.21.128 (003484: "Wait for the host to revive you" while the host's Shepard was down too): say so
            // v0.21.255 (E4586-1): beside the host's gun the 15 s bring us up (FootGunDownTick on the host)
            const std::string cant = m_mySelfUpMs > 0 ? HostCantHelp() : std::string();   // v0.21.275
            GameState::Get().SetStatus(!cant.empty() ? "You are down and " + cant + ": you get up by yourself in 15 seconds."
                                                    : "You are down! Wait for the host to revive you.");
        } else if (!e.downed && wasDowned) {
            eb.SetInputLocked(false);
            GameState::Get().SetStatus("You have been revived.");
        }
    }
    for (uint8_t s = 1; s < kMaxPlayers; ++s) {      // v0.21.183: the slots this packet no longer has
        if (!DropGoneDown(s, EngineBridge::NowMs()) || s != me) continue;
        m_myVitals = PlayerVitalsEntry{};
        if (eb.InputLockedByUs() && !ShouldLockInput() && !WorldSync::Get().HostInCinematic()) eb.SetInputLocked(false);
    }
}

// ---------------------------------------------------------------------------------------------------------------
// v0.18.10 (WORKLIST_2026-10-23 B3, M4/e15): other players' flashlights. The level's SFXSeqAct_AttachWeaponFlashlight
// gives its one light actor to one pawn's SFXInventoryManager (AddWeaponDynamicLights), and SFXWeapon.AttachFlashlight
// reads it from the weapon owner's own manager, so only that pawn shines: the host's Shepard on the host, the squadmate
// we play on a client (EngineBridge::OnSeqOpActivated retargets it). Every other player's body on our screen gets a
// copy of that light (Actor.Spawn with the level light as the template) through its own manager while the level's
// light is on, and loses it when it goes off, the body changes or the world ends. Twice a second, so claims, joins and
// the op's own animation delay are followed.
// ---------------------------------------------------------------------------------------------------------------
void SquadManager::OnLevelFlashlight(UObject* op, bool on) {
    EngineBridge& eb = EngineBridge::Get();
    const int32_t lightOff = eb.PropertyOffset(eb.ClassOf(op), "Flashlight");
    const int32_t vfxOff = eb.PropertyOffset(eb.ClassOf(op), "CE_AdditionalEffect");
    UObject* light = lightOff > 0 ? Field<UObject*>(op, static_cast<size_t>(lightOff)) : nullptr;
    CutsceneWatch::Get().HostSendFlashlight(op, on);   // v0.18.15 (L9): every run goes to the clients (host only)
    if (on && !light) return;   // an op without a weapon light (only the ambient "PlayerLight")
    m_levelLightOn = on;
    if (on) {
        m_levelLight = light;
        m_levelLightVfx = vfxOff > 0 ? Field<UObject*>(op, static_cast<size_t>(vfxOff)) : nullptr;
    }
    m_lightTickMs = 0;   // follow at once
    if (m_lightLogs++ < 20)
        Log(std::string("SquadManager: the level's flashlight is ") + (on ? "on" : "off") + " (" + eb.FullPath(op, 10) + (light ? ", light " + eb.NameWithNumber(light) : std::string()) +
            "); other players' bodies follow");
}

void SquadManager::DropBodyLight(APawn* pawn, const char* why) {
    auto it = m_bodyLights.find(pawn);
    if (it == m_bodyLights.end()) return;
    UObject* light = it->second;
    m_bodyLights.erase(it);
    EngineBridge& eb = EngineBridge::Get();
    if (eb.IsLiveObject(pawn) && !eb.IsPendingKill(pawn)) {
        UObject* inv = Field<UObject*>(pawn, Pawn_InvManager);
        if (inv && eb.IsA(inv, "SFXInventoryManager") && Field<UObject*>(inv, InvManager_AttachedFlashlight) == light)
            eb.Call(inv, "RemoveWeaponDynamicLights", "SFXInventoryManager", nullptr);
    }
    if (light && eb.IsLiveObject(light) && !eb.IsPendingKill(light)) {
        Parms::ActorDestroy d{};
        eb.Call(light, "Destroy", "Actor", &d);
    }
    if (m_lightLogs++ < 30) Log("SquadManager: weapon light off for " + (eb.IsLiveObject(pawn) ? eb.NameWithNumber(pawn) : std::string("a gone body")) + " (" + why + ")");
}

void SquadManager::WeaponLightsTick(double now) {
    EngineBridge& eb = EngineBridge::Get();
    if (eb.WorldEpoch() != m_lightEpoch) {   // the old world's lights and pawns are gone with it
        m_lightEpoch = eb.WorldEpoch();
        m_bodyLights.clear();
        m_levelLightOn = false;
        m_levelLight = m_levelLightVfx = nullptr;
    }
    if (now - m_lightTickMs < 500.0) return;
    m_lightTickMs = now;
    const bool live = m_levelLightOn && m_levelLight && eb.IsLiveObject(m_levelLight) && !eb.IsPendingKill(m_levelLight);
    NetManager& net = NetManager::Get();
    APawn* lit = net.IsClient() && m_possessed ? m_possessed : eb.PlayerPawn();   // the body the level's op lights here
    std::vector<APawn*> want;
    if (live && net.IsActive()) {
        for (uint8_t s = 0; s < kMaxPlayers; ++s) {
            if (s != 0 && m_claims[s] == SquadmateID::None) continue;
            if (net.IsClient() && s == net.MySlot()) continue;
            APawn* body = PawnForSlot(s);
            if (!body || body == lit || !eb.IsLiveObject(body) || eb.IsPendingKill(body) || eb.IsDownOrDead(body)) continue;
            if (std::find(want.begin(), want.end(), body) == want.end()) want.push_back(body);
        }
    }
    std::vector<APawn*> drop;
    for (auto& [pawn, light] : m_bodyLights)
        if (std::find(want.begin(), want.end(), pawn) == want.end()) drop.push_back(pawn);
    for (APawn* p : drop) DropBodyLight(p, live ? "not another player's body now" : "the level's light is off");
    for (APawn* body : want) {
        if (m_bodyLights.count(body)) continue;
        UObject* inv = Field<UObject*>(body, Pawn_InvManager);
        if (!inv || !eb.IsA(inv, "SFXInventoryManager") || (Field<uint32_t>(inv, InvManager_Flags3A4) & InvManager_bFlashlightAttached)) continue;
        const FVector at = eb.Location(body);
        Parms::ActorSpawn sp{};
        sp.SpawnClass = eb.ClassOf(m_levelLight);
        sp.SpawnLocation = { at.X, at.Y, at.Z + 60.0f };
        sp.ActorTemplate = m_levelLight;   // same class: brightness, colour, cone and radius come along
        sp.bNoCollisionFail = 1;
        eb.Call(body, "Spawn", "Actor", &sp);
        UObject* light = static_cast<UObject*>(sp.ReturnValue);
        bool ok = false;
        if (light && eb.IsLiveObject(light)) {
            Parms::AddWeaponDynamicLights a{ light, nullptr, m_levelLightVfx };
            ok = eb.Call(inv, "AddWeaponDynamicLights", "SFXInventoryManager", &a) &&
                 (Field<uint32_t>(inv, InvManager_Flags3A4) & InvManager_bFlashlightAttached) && Field<UObject*>(inv, InvManager_AttachedFlashlight) == light;
            if (ok) m_bodyLights[body] = light;
            else { Parms::ActorDestroy d{}; eb.Call(light, "Destroy", "Actor", &d); }
        }
        if (m_lightLogs++ < 30) {
            UObject* weapon = Field<UObject*>(body, Pawn_Weapon);
            Log("SquadManager: weapon light on for " + eb.NameWithNumber(body) + " (a copy of " + eb.NameWithNumber(m_levelLight) + "): " +
                (ok ? "OK, on " + (weapon ? eb.NameWithNumber(weapon) : std::string("no weapon yet")) : light ? std::string("AddWeaponDynamicLights FAILED") : std::string("Spawn FAILED")));
        }
    }
}

} // namespace ME3Coop

namespace ME3Coop {

// v0.8.1 probe (applywatch, Cowork: injected client transforms never moved Garrus on a sim host): why
// ApplyRemoteTransforms skips each slot, or where it moved its pawn, for 3 s (twice a second per slot).
void SquadManager::WatchSkip(uint8_t slot, const std::string& what, double now) {
    if (now >= m_applyWatchUntilMs || slot >= kMaxPlayers) return;
    if (what == m_applyWatchLast[slot] && now - m_applyWatchLastMs[slot] < 500.0) return;
    m_applyWatchLast[slot] = what;
    m_applyWatchLastMs[slot] = now;
    Log("SquadManager: applywatch Player " + std::to_string(slot + 1) + ": " + what);
}

void SquadManager::ProbeApplyWatch() {
    m_applyWatchUntilMs = EngineBridge::NowMs() + 3000.0;
    for (auto& s : m_applyWatchLast) s.clear();
    Log("SquadManager: applywatch for 3 s (role " + std::string(NetManager::Get().IsHost() ? "host" : NetManager::Get().IsClient() ? "client" : "none") + ")");
}

} // namespace ME3Coop

namespace ME3Coop {

// v0.9.0 (stage 5.2): the story removes a claimed squadmate (Thessia, Horizon, the Virmire survivor,
// squad changes) or the host's squad simply doesn't include it. When the claimed squadmate is missing
// from the host's available list for long enough, release the claim and tell that player why, so it
// watches the host and picks someone else instead of waiting for a pawn that never comes.
// v0.21.243 (E4565-1, me3-qa 004565)
bool SquadManager::SquadlessSection() {
    EngineBridge& eb = EngineBridge::Get();
    if (!eb.InMission() || _stricmp(eb.MapName().c_str(), "BioP_End001") != 0) return false;
    APawn* p = eb.PlayerPawn();
    const char* cls = p ? eb.Name(eb.ClassOf(p)) : nullptr;
    return cls && strstr(cls, "NonCombat") != nullptr;
}

void SquadManager::HostClaimWatch(double now) {
    EngineBridge& eb = EngineBridge::Get();
    if (eb.WorldEpoch() != m_claimWatchEpoch) {
        m_claimWatchEpoch = eb.WorldEpoch();
        m_claimWatchStartMs = now;
        for (uint8_t s = 0; s < kMaxPlayers; ++s) { m_claimMissingSince[s] = 0; m_claimSeenThisWorld[s] = false; m_claimSquadlessMs[s] = -1e9; }
    }
    if (!eb.WorldSettled() || now - m_claimWatchStartMs < 10000.0) return;
    const bool cine = eb.InMission() && WorldSync::Get().LocalCinematic();   // scenes hide or move squadmates
    for (uint8_t s = 1; s < kMaxPlayers; ++s) {
        const SquadmateID id = m_claims[s];
        if (id == SquadmateID::None || !NetManager::Get().IsSlotReady(s) || cine) { m_claimMissingSince[s] = 0; continue; }
        // v0.13.0: lent to the story and still in the world (e.g. hidden for a scene): not gone.
        if (m_lend[s].active && FindCompanion(id)) { m_claimMissingSince[s] = 0; continue; }
        // v0.21.149 (003804): Leviathan's dive sends the squad away while Shepard is in the Atlas. The player only watches then and
        // could pick nobody else, so the claim stays; if the squadmate is still gone 4 s after the section, it is released as before
        if (m_hostSpecialMode) { m_claimMissingSince[s] = 0; continue; }
        if (std::find(m_available.begin(), m_available.end(), id) != m_available.end()) {
            m_claimSeenThisWorld[s] = true;
            m_claimMissingSince[s] = 0;
            continue;
        }
        // v0.21.243 (E4565-1): no squad at all in this section, and none back yet after it: the claim stays
        if (SquadlessSection()) { m_claimSquadlessMs[s] = now; m_claimMissingSince[s] = 0; continue; }
        if (m_available.empty() && now - m_claimSquadlessMs[s] < 60000.0) { m_claimMissingSince[s] = 0; continue; }
        if (m_claimMissingSince[s] == 0) { m_claimMissingSince[s] = now; continue; }
        // Missing for 4 s after being here (left the squad), or 30 s into a world it never appeared in.
        const double wait = m_claimSeenThisWorld[s] ? 4000.0 : 30000.0;   // v0.11.0: 10 s felt late (two-PC: 12 s)
        if (now - m_claimMissingSince[s] < wait) continue;
        const SquadmateInfo* info = GetSquadmateInfo(id);
        const std::string name = info ? info->name : "Your squadmate";
        const std::string reason = m_claimSeenThisWorld[s] ? name + " left the squad"
                                   : name + (eb.InMission() ? " isn't in this mission's squad" : " isn't in the squad");
        m_claims[s] = SquadmateID::None;
        m_claimMissingSince[s] = 0;
        m_rosterDirty = true;
        SelectSquadmateResponsePacket r{};
        r.playerIndex = s;
        r.assignedSquadmate = SquadmateID::None;
        r.success = 1;
        CopyToField(r.reason, reason);
        NetManager::Get().SendToSlot(s, CH_LOBBY, r, true);
        Log("SquadManager: released Player " + std::to_string(s + 1) + "'s claim: " + reason);
    }
}


// ---------------------------------------------------------------------------
// squadwatch (v0.10.3, Cowork D2): every henchman pawn's tag, controller, hidden/parked state, logged on
// change, so one play through the prologue shows where the story swaps or hides Anderson. Works without
// a session.
// ---------------------------------------------------------------------------
void SquadManager::ProbeSquadWatch(const std::string& args) {
    const double secs = args.empty() ? 600.0 : std::max(10.0, std::min(atof(args.c_str()), 7200.0));
    if (args == "off") { m_squadWatchUntilMs = 0; Log("SquadManager: squadwatch off"); return; }
    m_squadWatchUntilMs = EngineBridge::NowMs() + secs * 1000.0;
    m_squadWatchLast.clear();
    m_squadWatchPick = nullptr;
    Log("SquadManager: squadwatch on for " + std::to_string(static_cast<int>(secs)) + " s (logs henchman changes; `squadwatch off` ends it)");
}

void SquadManager::SquadWatchTick(double now) {
    if (now >= m_squadWatchUntilMs) {
        if (m_squadWatchUntilMs > 0) { m_squadWatchUntilMs = 0; Log("SquadManager: squadwatch done"); }
        return;
    }
    if (now < m_squadWatchNextMs) return;
    m_squadWatchNextMs = now + 500.0;
    EngineBridge& eb = EngineBridge::Get();
    UClass* hench = eb.FindClass("SFXPawn_Henchman");
    if (!hench) return;
    APawn* me = m_originalShepard ? m_originalShepard : eb.PlayerPawn();
    const FVector at = me ? eb.Location(me) : FVector();
    std::unordered_map<APawn*, std::string> seen;
    APawn* andersonPick = nullptr;
    float andersonD = 0;
    for (APawn* p : eb.CollectPawns()) {
        if (!eb.IsA(p, hench)) continue;
        const float d = me ? (eb.Location(p) - at).Size() : 0.0f;
        AController* c = eb.ControllerOf(p);
        const bool hidden = (Field<uint32_t>(p, Actor_Flags25C) & Actor_bHidden) != 0;
        const SquadmateID id = IdentifyUncached(p);
        std::string desc = "tag " + eb.FNameToString(eb.TagOf(p)) + ", " + (c ? eb.Name(eb.ClassOf(c)) : "no controller") +
                           (hidden ? ", hidden" : ", visible") + (d > 10000.0f ? ", parked/far" : d > 2500.0f ? ", away" : ", near Shepard") +
                           (p == m_possessed ? ", OURS" : "");
        if (id == SquadmateID::Anderson && (!andersonPick || d < andersonD)) { andersonPick = p; andersonD = d; }
        auto old = m_squadWatchLast.find(p);
        if (old == m_squadWatchLast.end()) Log("SquadManager: squadwatch + " + eb.NameWithNumber(p) + ": " + desc);
        else if (old->second != desc) Log("SquadManager: squadwatch ~ " + eb.NameWithNumber(p) + ": " + desc + " (was " + old->second + ")");
        seen.emplace(p, desc);
    }
    for (const auto& [p, desc] : m_squadWatchLast)
        if (!seen.count(p)) Log("SquadManager: squadwatch - a henchman left the world (was " + desc + ")");
    m_squadWatchLast.swap(seen);
    if (andersonPick != m_squadWatchPick) {
        m_squadWatchPick = andersonPick;
        Log("SquadManager: squadwatch: a claim of Anderson would now use " + (andersonPick ? eb.NameWithNumber(andersonPick) : std::string("nobody")));
    }
}
} // namespace ME3Coop
