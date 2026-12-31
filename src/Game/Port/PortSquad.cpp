#include "PortSquad.hpp"
#include "ClassScan.hpp"
#include "PortTalk.hpp"
#include "PortFx.hpp"

#include <algorithm>
#include <cmath>
#include <cstdio>
#include <cctype>
#include <cstring>
#include <map>

#include "Core/GameInfo.hpp"
#include "Core/Log.hpp"
#include "Network/NetManager.hpp"
#include "Util/Validation.hpp"
#include "GameState.hpp"
#include "PortBorrow.hpp"
#include "PortCombat.hpp"
#include "PortRevive.hpp"
#include "PortSelfUp.hpp"
#include "PortGame.hpp"
#include "PortScenes.hpp"
#include "PortHelm.hpp"
#include "PortWorld.hpp"
#include "PortStateNet.hpp"
#include "PortIntro.hpp"   // v0.21.124 (the host body waits while the host chooses the squad)
#include "StateNet.hpp"
#if ME_GAME == 1
#include "DownPoseLE1.hpp"   // v0.21.224 (src/Game/LE1)
#include "FallGuardLE1.hpp"  // v0.21.254 (src/Game/LE1)
#endif
#if ME_GAME == 2
#include "JokerWatchLE2.hpp"  // v0.21.285 (src/Game/LE2)
#endif

namespace ME3Coop {

using namespace Sdk;

static constexpr float kMaxCompanionStartDistance = 3000.0f;   // client: a squadmate farther from the host's Shepard is parked
static constexpr float kParkedHubDistance = 50000.0f;   // v0.21.3 (ME2): a hub squadmate this far from the host's Shepard is off the ship
static constexpr float kMaxRemoteCompanionDistance = 25000.0f; // host: a client position this far from Shepard is ignored

PortSquad& PortSquad::Get() {
    static PortSquad instance;
    return instance;
}

static SquadmateID Wire(uint8_t id) { return static_cast<SquadmateID>(id); }
static uint8_t FromWire(SquadmateID id) {
    const uint8_t v = static_cast<uint8_t>(id);
    return PortGame::Info(v) ? v : 0;
}
static const char* NameOf(uint8_t id) {
    const PortGame::SquadInfo* i = PortGame::Info(id);
    return i ? i->name : "nobody";
}

void PortSquad::Initialize() {
    NetManager& net = NetManager::Get();
    net.RegisterHandler(PacketType::PawnTransformSync, [this](uint8_t slot, const uint8_t* d, size_t) {
        PawnTransformPacket p; memcpy(&p, d, sizeof(p)); HandleTransform(slot, p);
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
    // The weapon a client's squadmate holds (ME3 protocol 403): the host's copy holds the same one. v0.19.10 (Track 3 item
    // 9, ME3 v0.18.9's N2; protocol 501): the host also sends its Shepard's weapon and relays each player's (playerIndex =
    // whose), so a client's copies of the host's Shepard and of the other players' squadmates switch too.
    net.RegisterHandler(PacketType::CompanionWeapon, [this](uint8_t slot, const uint8_t* d, size_t) {
        NetManager& n = NetManager::Get();
        CompanionWeaponPacket p; memcpy(&p, d, sizeof(p));
        const std::string w = SafeString(p.weaponClass);
        if (n.IsClient()) {
            const uint8_t whose = p.playerIndex;
            if (whose >= kMaxPlayers || whose == n.MySlot() || w == m_remoteWeapon[whose]) return;
            m_remoteWeapon[whose] = w;
            m_remoteWeaponFor[whose] = m_claims[whose];
            m_weaponAppliedMs[whose] = 0;
            m_warnedWeapon[whose] = false;
            m_weaponMisses[whose] = 0;
            Log("PortSquad: " + (whose == 0 ? std::string("the host's Shepard") : PlayerName(whose) + "'s squadmate") + " holds " + w);
            return;
        }
        if (!n.IsHost() || slot == 0 || slot >= kMaxPlayers) return;
        const bool changed = w != m_remoteWeapon[slot];
        m_remoteWeapon[slot] = w;
        m_remoteWeaponFor[slot] = m_claims[slot];
        m_weaponAppliedMs[slot] = 0;
        m_warnedWeapon[slot] = false;
        m_weaponMisses[slot] = 0;
        Log("PortSquad: Player " + std::to_string(slot + 1) + "'s squadmate holds " + m_remoteWeapon[slot]);
        if (changed) {
            p.playerIndex = slot;                        // relayed to the other players
            n.Broadcast(CH_COMBAT, p, true, slot);
        }
    });
}

// ---------------------------------------------------------------------------------------------------------------
// Session
// ---------------------------------------------------------------------------------------------------------------
void PortSquad::OnSessionStarted() {
    for (auto& b : m_remote) b.Reset();
    for (double& t : m_remoteRecvMs) t = 0;
    m_rosterDirty = true;
    m_autoClaimEpoch = 0;
}

void PortSquad::OnSessionEnded() {
    EngineBridge& eb = EngineBridge::Get();
    if (m_possessed) Release("session ended");
    EndBody("session ended");
    RestoreLentSelectable();
    for (APawn* p : m_othersUnselectable)
        if (IsLivePawn(p) && !eb.IsPendingKill(p)) PortGame::SetSelectable(p, true);
    m_othersUnselectable.clear();
    for (APawn* p : std::vector<APawn*>(m_puppets.begin(), m_puppets.end())) SetPuppet(p, false);
    m_puppets.clear();
    SetShepardMirror(nullptr);
    if (m_watching || m_downLocked) eb.SetInputLocked(false);
    m_watching = m_downLocked = false;
    // ME1 v0.21.200: the 1-health floor off our own Shepard again (ApplyVitals put it there while he stood in for the host's)
    if (m_flooredCopy && m_flooredCopy == eb.PlayerPawn() && IsLivePawn(m_flooredCopy) && !eb.IsPendingKill(m_flooredCopy)) eb.SetMin1Health(m_flooredCopy, false);
    m_flooredCopy = nullptr;
    for (auto& c : m_claims) c = 0;
    for (auto& b : m_remote) b.Reset();
    for (double& t : m_remoteRecvMs) t = 0;
    for (uint8_t s = 0; s < kMaxPlayers; ++s) { m_names[s].clear(); m_online[s] = false; m_haveVitals[s] = false; m_loggedDown[s] = false; }
    m_available.clear();
    m_hostInMission = m_hostCinematic = false;
    m_hostSpecialMode = 0;
    m_hostJoker = false;
    for (auto& w : m_remoteWeapon) w.clear();
    m_sentWeapon.clear();
    m_myVitals = PlayerVitalsEntry{};
    m_myVitalsMs = m_hostShieldRiseMs = 0;
    m_shieldLeadLogs = 0;
    m_status.clear();
    for (auto& l : m_bodyLevel) l.clear();
    m_bodyMissingWhy.clear();
    m_hiddenSquad.clear();
    m_hiddenSquadMs = m_lastClaimLevelMs = 0;
}

void PortSquad::OnPlayerJoined(uint8_t slot) {
    if (slot < kMaxPlayers) { m_remote[slot].Reset(); m_remoteRecvMs[slot] = 0; m_haveVitals[slot] = false; }
    m_rosterDirty = true;
}

void PortSquad::OnPlayerLeft(uint8_t slot) {
    if (slot == 0 || slot >= kMaxPlayers) return;
    if (APawn* p = FindCompanion(m_claims[slot])) SetPuppet(p, false);   // back to its AI
    m_claims[slot] = 0;
    m_remote[slot].Reset();
    m_remoteRecvMs[slot] = 0;
    m_haveVitals[slot] = false;
    m_remoteWeapon[slot].clear();
    m_rosterDirty = true;
}

std::string PortSquad::PlayerName(uint8_t slot) const {
    NetManager& net = NetManager::Get();
    if (slot >= kMaxPlayers) return {};
    std::string n = net.IsHost() ? net.SlotName(slot) : (slot == net.MySlot() ? net.LocalName() : m_names[slot]);
    return n.empty() ? "Player " + std::to_string(slot + 1) : n;
}

// ---------------------------------------------------------------------------------------------------------------
// Pawns
// ---------------------------------------------------------------------------------------------------------------
void PortSquad::ResetWorld() {
    // A new world: every pointer from the old one is garbage. Nothing to restore.
    m_possessed = nullptr;
    m_originalShepard = nullptr;
    m_companionAI = nullptr;
    m_body = m_bodyShepard = nullptr;
    m_lentUnselectable = nullptr;
    m_othersUnselectable.clear();
    m_bodyShowsShepard = false;
    m_puppets.clear();
    m_homeSpots.clear();
    m_preLendCheckMs = 0;
    m_preLendCheckPawn = nullptr;
    m_ident.clear();
    m_pawns.clear();
    m_mirror = nullptr;
    m_watching = false;
    m_downLocked = false;
    m_flooredCopy = nullptr;   // a new world's copy may sit at the old address
    m_nextPossessMs = 0;
    for (auto& b : m_remote) b.Reset();
    for (double& t : m_remoteRecvMs) t = 0;
    for (bool& w : m_warnedFar) w = false;
    for (bool& w : m_warnedWeapon) w = false;
    for (uint8_t& m : m_weaponMisses) m = 0;
    for (double& t : m_weaponAppliedMs) t = 0;
    m_sentWeaponPawn = nullptr;                 // resend our weapon in the new world
    for (auto& l : m_bodyLevel) l.clear();
    m_bodyLevelShows.clear();
    m_bodyMissingWhy.clear();
    m_hiddenSquad.clear();
    m_hiddenSquadMs = m_lastClaimLevelMs = 0;
}

#if ME_GAME == 2
// v0.21.5 (me2-qa 001377: a parked hub squadmate moved beside the host left the pawn list 16-28 ms after the possession, before any
// keep of ours ran; once the keep's watch got there first, Mordin held): PortGameLE2's level keep, asked from here too
namespace PortGame { std::string KeepPossessedLevelLE2(APawn* me, const std::string& why); }
static APawn* s_hubGracePawn = nullptr;   // the played squadmate whose level we are asking back
static double s_hubGraceSinceMs = 0;
static constexpr double kHubGraceMs = 3000.0;
static std::vector<APawn*> s_hubNoMove;   // v0.21.5: squadmates whose level didn't come back after the move: left parked (as v0.21.2)
static uint64_t s_hubNoMoveEpoch = 0;
#endif

void PortSquad::RefreshPawnCache() {
    EngineBridge& eb = EngineBridge::Get();
    if (eb.WorldEpoch() != m_epoch) { m_epoch = eb.WorldEpoch(); ResetWorld(); }
    m_pawns = eb.CollectPawns();
    std::unordered_map<APawn*, uint8_t> kept;
    for (APawn* p : m_pawns) {
        auto it = m_ident.find(p);
        if (it != m_ident.end()) kept.emplace(p, it->second);
    }
    m_ident.swap(kept);
    // A pawn that left the world without a new world (its level streamed out): forget it before handlers use it.
#if ME_GAME == 2
    // v0.21.5: in a hub, a played squadmate still alive but out of the pawn list (its level hidden) gets 3 s while its level is
    // asked back every tick, before control goes back to Shepard
    if (m_possessed && IsLivePawn(m_possessed) && s_hubGracePawn == m_possessed) {
        Log("PortSquad: " + eb.NameWithNumber(m_possessed) + " is back in the world after " +
            std::to_string(static_cast<int>(EngineBridge::NowMs() - s_hubGraceSinceMs)) + " ms (its level asked back)");
        s_hubGracePawn = nullptr;
    }
    if (m_possessed && !IsLivePawn(m_possessed) && !eb.InMission() && eb.IsLiveObject(m_possessed) && !eb.IsPendingKill(m_possessed)) {
        const double now = EngineBridge::NowMs();
        if (s_hubGracePawn != m_possessed) {
            s_hubGracePawn = m_possessed;
            s_hubGraceSinceMs = now;
            Log("PortSquad: " + eb.NameWithNumber(m_possessed) + " left the pawn list (its level hidden here); asking its level back for up to 3 s: " +
                PortGame::KeepPossessedLevelLE2(m_possessed, "it left the pawn list"));
        } else {
            PortGame::KeepPossessedLevelLE2(m_possessed, "it is still out of the pawn list");
        }
        if (now - s_hubGraceSinceMs < kHubGraceMs) return;
        s_hubGracePawn = nullptr;
        if (s_hubNoMoveEpoch != eb.WorldEpoch()) { s_hubNoMoveEpoch = eb.WorldEpoch(); s_hubNoMove.clear(); }
        if (std::find(s_hubNoMove.begin(), s_hubNoMove.end(), m_possessed) == s_hubNoMove.end()) s_hubNoMove.push_back(m_possessed);
        Log("PortSquad: " + eb.NameWithNumber(m_possessed) + "'s level didn't come back in 3 s; next time it is claimed where it stands (no move)");
    }
#endif
    if (m_possessed && !IsLivePawn(m_possessed)) {
        Log("PortSquad: the squadmate we controlled left the world; control goes back to our Shepard until it is here again");
        m_possessed = nullptr;
        m_companionAI = nullptr;
        if (m_originalShepard && IsLivePawn(m_originalShepard)) {
            eb.PossessWithPlayerController(m_originalShepard);
            eb.SetViewTarget(m_originalShepard);
        }
        m_originalShepard = nullptr;
        m_status = "Your squadmate left the area here; you get it back when it is here again.";
        m_nextPossessMs = EngineBridge::NowMs() + 2000.0;
    }
    if (m_originalShepard && !IsLivePawn(m_originalShepard)) m_originalShepard = nullptr;
    // v0.20.136 (ME1 QA 001267): while we hold a squadmate, the game may name another pawn for our Shepard (ME1: the Mako's driver
    // once the host has left the Mako); the mirror follows on the next transform
    if (m_possessed && m_originalShepard) m_originalShepard = PortGame::OwnShepard(m_originalShepard);
#if ME_GAME == 1
    // v0.21.240 (me1-qa 002932, n20 on .239: after Eden Prime's RiverAmbush scene gave Kaidan back, something re-possessed our copy
    // of the host's Shepard within 28 s with no line of ours, so the probe's goto and the revive's distance used the wrong pawn
    // and the second revive failed): while we hold a squadmate, our PlayerController driving the host's Shepard copy is never ours;
    // the squadmate is taken back (the moment logged, so the cause can be found)
    {
        static double s_retakeMs = 0;
        static int s_retakeLogs = 0;
        const double nowMs = EngineBridge::NowMs();
        if (m_possessed && m_originalShepard && IsLivePawn(m_possessed) && NetManager::Get().IsClient() &&
            eb.PlayerPawn() == m_originalShepard && nowMs - s_retakeMs > 1000.0) {
            s_retakeMs = nowMs;
            PortGame::BeforePossess(m_possessed);
            const bool ok = eb.PossessWithPlayerController(m_possessed);
            if (ok) eb.SetViewTarget(m_possessed);
            if (s_retakeLogs < 20 && ++s_retakeLogs)
                Log("PortSquad: our PlayerController was driving " + eb.NameWithNumber(m_originalShepard) + " (the host's Shepard copy) while we hold " +
                    eb.NameWithNumber(m_possessed) + "; took " + eb.NameWithNumber(m_possessed) + " back: " + (ok ? "OK" : "FAILED"));
        }
    }
#endif
    if (m_mirror && !IsLivePawn(m_mirror)) m_mirror = nullptr;
    for (auto it = m_puppets.begin(); it != m_puppets.end();) it = IsLivePawn(*it) ? std::next(it) : m_puppets.erase(it);
}

bool PortSquad::IsLivePawn(const APawn* p) const {
    return p && std::find(m_pawns.begin(), m_pawns.end(), p) != m_pawns.end();
}

uint8_t PortSquad::Identify(APawn* p) {
    if (!p) return 0;
    auto it = m_ident.find(p);
    if (it != m_ident.end()) return it->second;
    const uint8_t id = PortGame::Identify(p);
    m_ident.emplace(p, id);
    return id;
}

bool PortSquad::IsClaimed(uint8_t id) const {
    if (!id) return false;
    for (uint8_t s = 1; s < kMaxPlayers; ++s) if (m_claims[s] == id) return true;
    return false;
}

// Squad members first (ME1 hub copies share the hench_* tags: only the party's counts), then any pawn with the id.
APawn* PortSquad::FindCompanion(uint8_t id) {
    if (!id) return nullptr;
    if (m_possessed && Identify(m_possessed) == id) return m_possessed;
    for (APawn* p : PortGame::SquadMembers())
        if (p != m_originalShepard && IsLivePawn(p) && Identify(p) == id) return p;
    // v0.19.0 (ME3's hub rule, user decision 2026-10-18: in hubs a co-op player is its claimed squadmate): where no squad
    // follows, the squadmate's own pawn standing in the world.
    if (!EngineBridge::Get().InMission())
        for (APawn* p : m_pawns)
            if (p != m_originalShepard && Identify(p) == id && (p == m_possessed || IsPuppet(p) || PortGame::IsHubSquadmate(p) || PortGame::IsHubBody(p))) return p;
    return nullptr;
}

namespace PortGame {   // v0.19.160: see PortGame.hpp
static OwnVehicleFn s_ownVehicle = nullptr;
void RegisterOwnVehicle(OwnVehicleFn fn) { s_ownVehicle = fn; }
bool IsOwnVehicle(APawn* pawn) { return pawn && s_ownVehicle && s_ownVehicle(pawn); }
static HostVehicleCopyFn s_hostVehicleCopy = nullptr;   // v0.19.161
void RegisterHostVehicleCopy(HostVehicleCopyFn fn) { s_hostVehicleCopy = fn; }
APawn* HostVehicleCopy() { return s_hostVehicleCopy ? s_hostVehicleCopy() : nullptr; }
static OwnShepardFn s_ownShepard = nullptr;   // v0.20.136
void RegisterOwnShepard(OwnShepardFn fn) { s_ownShepard = fn; }
APawn* OwnShepard(APawn* playerPawn) { return s_ownShepard && playerPawn ? s_ownShepard(playerPawn) : playerPawn; }
static bool s_fallbackHostBody = false;   // v0.21.122 (ME2 registers; constant-initialised, so any registration order works)
void RegisterFallbackHostBody(bool on) { s_fallbackHostBody = on; }
bool FallbackHostBody() { return s_fallbackHostBody; }
static SoloCombatMapFn s_soloCombatMap = nullptr;   // v0.21.141 (ME2 registers)
void RegisterSoloCombatMap(SoloCombatMapFn fn) { s_soloCombatMap = fn; }
bool SoloCombatMap() { return s_soloCombatMap && s_soloCombatMap(); }
static OnFootInSpecialFn s_onFootInSpecial = nullptr;   // v0.21.41 (ME1)
void RegisterOnFootInSpecial(OnFootInSpecialFn fn) { s_onFootInSpecial = fn; }
bool OnFootInSpecial(uint8_t slot) { return s_onFootInSpecial && s_onFootInSpecial(slot); }
static const RemoteVehicleSupport* s_remoteVehicle = nullptr;   // v0.19.177
const RemoteVehicleSupport* GetRemoteVehicleSupport() { return s_remoteVehicle; }
void RegisterRemoteVehicleSupport(const RemoteVehicleSupport* support) { s_remoteVehicle = support; }
}

APawn* PortSquad::LocalShepard() {
    EngineBridge& eb = EngineBridge::Get();
    return m_possessed ? m_originalShepard : eb.PlayerPawn();
}

APawn* PortSquad::PawnForSlot(uint8_t slot) {
    NetManager& net = NetManager::Get();
    if (slot == 0) return LocalShepard();
    if (net.IsClient() && slot == net.MySlot()) return m_possessed;
    return FindCompanion(m_claims[slot]);
}

bool PortSquad::IsPlayerPawn(APawn* p) {
    if (!p) return false;
    if (p == LocalShepard() || p == m_possessed) return true;
    const uint8_t id = Identify(p);
    return id && IsClaimed(id) && FindCompanion(id) == p;
}

void PortSquad::RefreshAvailable() {
    EngineBridge& eb = EngineBridge::Get();
    std::vector<uint8_t> out;
    if (eb.InMission()) {
        for (APawn* p : PortGame::SquadMembers()) {
            if (p == LocalShepard()) continue;
            const uint8_t id = Identify(p);
#if ME_GAME == 2
            // v0.21.279: levels find the two squad members by unique tag (ShpCr2's kill volumes: Hench_1, Hench_2): logged when it changes
            static std::map<uint8_t, std::string> s_tags;
            const std::string tag = eb.FNameToString(Field<FNameRaw>(p, Actor_UniqueTag));
            if (id && s_tags[id] != tag) {
                s_tags[id] = tag;
                Log("PortSquad: " + eb.NameWithNumber(p) + " (" + NameOf(id) + ") has the unique tag '" + tag + "'");
            }
#endif
            if (id && std::find(out.begin(), out.end(), id) == out.end()) out.push_back(id);
        }
    } else {
        // A hub: the squadmates standing here whose AI we can switch off (and those already claimed).
        for (APawn* p : m_pawns) {
            const uint8_t id = Identify(p);
            if (!id || std::find(out.begin(), out.end(), id) != out.end()) continue;
            if (IsPuppet(p) || PortGame::IsHubSquadmate(p) || PortGame::IsHubBody(p)) out.push_back(id);
        }
        // v0.21.21 (ME1 body mode): and every squadmate body seen in this world's rooms, shown or not (ScanHubSquad)
        if (PortGame::HubBodyMode() && m_hubSeenEpoch == eb.WorldEpoch())
            for (const auto& [id, pkg] : m_hubSeen)
                if (std::find(out.begin(), out.end(), id) == out.end()) out.push_back(id);
        // v0.19.23 (WORKLIST_2026-10-31 item 8): and those in loaded rooms our game hides (RefreshHiddenSquad)
        for (APawn* p : m_hiddenSquad) {
            if (!EngineBridge::Get().IsLiveObject(p) || EngineBridge::Get().IsPendingKill(p)) continue;
            const uint8_t id = PortGame::Identify(p);
            if (id && std::find(out.begin(), out.end(), id) == out.end()) out.push_back(id);
        }
    }
    std::sort(out.begin(), out.end());
    if (out != m_available) { m_available = out; m_rosterDirty = true; }
    // "The host has squadmates here": a mission, or a hub with squadmates to claim. Clients take control only then.
    const bool here = eb.InMission() || !out.empty();
    if (here != m_hostInMission) { m_hostInMission = here; m_rosterDirty = true; }
#if ME_GAME == 1
    // v0.21.282: and whether our own squad is Shepard alone here (the clients' games may still hold theirs: MirrorHostSoloSquad)
    const bool solo = here && !eb.InMission();
    if (solo != m_hostSoloSquad) { m_hostSoloSquad = solo; m_rosterDirty = true; }
#endif
    // v0.19.21 (docs/LE2/WORKLIST_2026-10-29b): say when this world turns into a mission or back into a hub (a squad
    // follows Shepard), with the squad, so a hub that turns into a mission mid-way shows in the log.
    const int nowMission = eb.InMission() ? 1 : 0;
    if (m_lastInMission >= 0 && nowMission != m_lastInMission) {
        std::string squad;
        for (APawn* p : PortGame::SquadMembers()) squad += (squad.empty() ? "" : ", ") + eb.NameWithNumber(p);
        Log(std::string("PortSquad: ") + eb.MapName() + " counts as " + (nowMission ? "a mission" : "a hub") +
            " now (squad [" + squad + "], possessing " + (m_possessed ? eb.NameWithNumber(m_possessed) : std::string("nothing")) + ")");
    }
    m_lastInMission = nowMission;
}

void PortSquad::SetPuppet(APawn* pawn, bool puppet) {
    if (!pawn) return;
    EngineBridge& eb = EngineBridge::Get();
    if (puppet) {
        if (m_puppets.insert(pawn).second) {
#if ME_GAME == 2
            // v0.19.95 (3 Nov A5): its spot before any player moved it, for the host's hub talks with it (first time per world)
            if (!eb.InMission() && NetManager::Get().IsHost()) m_homeSpots.emplace(pawn, std::make_pair(eb.Location(pawn), eb.Rotation(pawn).Yaw));
#endif
            const bool ok = eb.SetAIEnabled(pawn, false);
            Log("PortSquad: " + eb.NameWithNumber(pawn) + " is a player's puppet here (AI " + (ok ? "off)" : "could not be switched off)"));
        }
    } else if (m_puppets.erase(pawn)) {
        if (IsLivePawn(pawn)) eb.SetAIEnabled(pawn, true);
    }
}

// Our own Shepard, while it mirrors the host's, must not touch the client's triggers (stage 2 in ME3: the client's
// Shepard ran Kismet the host never ran). The host owns triggers and doors.
void PortSquad::SetShepardMirror(APawn* pawn) {
    if (pawn == m_mirror) return;
    EngineBridge& eb = EngineBridge::Get();
    APawn* old = m_mirror;
    m_mirror = nullptr;
    if (old && IsLivePawn(old) && !eb.IsPendingKill(old)) {
#if ME_GAME == 1
        // v0.21.214 (E2450-1): its touches were skipped while it mirrored (LE1 EngineBridgeGame); its untouches go the same way
        // before it is ours again, so no trigger keeps a touch it never saw
        m_mirror = old;
        Parms::SetCollision none{ 0u, 0u, 0u };
        eb.Call(old, "SetCollision", "Actor", &none);
        m_mirror = nullptr;
#endif
        Parms::SetCollision sc{ m_mirrorHadCollide ? 1u : 0u, m_mirrorHadBlock ? 1u : 0u, 0u };
        eb.Call(old, "SetCollision", "Actor", &sc);
        PortGame::SetSelectable(old, true);
        Log("PortSquad: collision back on " + eb.NameWithNumber(old));
    }
    if (!pawn) return;
    const uint32_t f = Field<uint32_t>(pawn, Actor_CollideFlags);
    m_mirrorHadCollide = (f & Actor_bCollideActors) != 0;
    m_mirrorHadBlock = (f & Actor_bBlockActors) != 0;
    Parms::SetCollision sc{ 0u, 0u, 0u };
    bool ok = eb.Call(pawn, "SetCollision", "Actor", &sc);   // its touches end here the game's own way
    PortGame::SetSelectable(pawn, false);   // ME1: no "Talk" prompt on it for the squadmate we control
    m_mirror = pawn;
#if ME_GAME == 1
    // v0.21.214 (E2450-1, me1-qa n47-n53): in ME1 a pawn with actor collision off leaves the collision hash, and its body then renders
    // black until the host walks. So ME1's mirror collides (no blocking); its script touches are skipped while it mirrors (LE1
    // EngineBridgeGame), the host's Shepard touching the host's triggers.
    Parms::SetCollision on{ 1u, 0u, 0u };
    ok = eb.Call(pawn, "SetCollision", "Actor", &on) && ok;
    Log("PortSquad: " + eb.NameWithNumber(pawn) + " mirrors the host's Shepard; actor collision on without blocking, its touches skipped" + (ok ? "" : " (a SetCollision call FAILED)"));
#else
    Log("PortSquad: " + eb.NameWithNumber(pawn) + " mirrors the host's Shepard; actor collision " + (ok ? "off" : "could NOT be turned off"));
#endif
}

// ---------------------------------------------------------------------------------------------------------------
// Tick
// ---------------------------------------------------------------------------------------------------------------
void PortSquad::Tick() {
    EngineBridge& eb = EngineBridge::Get();
    NetManager& net = NetManager::Get();
    if (!net.IsActive() || !eb.InGame()) {
        if ((PortGame::HubBodyMode() || PortGame::FallbackHostBody()) && PortGame::HostBody()) PortGame::HostBodyTick(false, FVector(0, 0, 0), FRotator{}, FVector(0, 0, 0), nullptr);
        return;
    }
    const double now = EngineBridge::NowMs();
    if (net.IsHost()) HostTick(now); else ClientTick(now);
    if (PortGame::HubBodyMode() || PortGame::FallbackHostBody()) HostBodyTick(now);   // v0.20.45 (ME1 F3); v0.21.122 (ME2's fallback)
    if (PortGame::HubBodyMode() && !eb.InMission() && eb.WorldSettled()) { ScanHubSquad(now); KeepBodyLevelsNow("our game's streaming"); KeepBodyLevelsShown(now); }
    if (!PortGame::HubBodyMode() && !eb.InMission() && eb.WorldSettled()) { RefreshHiddenSquad(now); KeepClaimLevelsShown(now); }   // v0.19.23
    OthersSelectTick();
}

// v0.20.28: in a mission, no "Talk" on another player's squadmate (their game drives it; a talk here would start the host's
// banter with a pawn someone else plays). Hubs keep theirs: the host's talk there lends it (PortBorrow), and ME1's hub
// bodies handle their own. ME2's SetSelectable does nothing.
void PortSquad::OthersSelectTick() {
    EngineBridge& eb = EngineBridge::Get();
    std::unordered_set<APawn*> want;
    if (eb.InMission() && eb.WorldSettled()) {
        const uint8_t me = NetManager::Get().MySlot();
        for (uint8_t s = 0; s < kMaxPlayers; ++s) {
            if (s == me || !m_claims[s]) continue;
            APawn* p = FindCompanion(m_claims[s]);
            if (p && p != m_possessed && IsLivePawn(p) && !eb.IsPendingKill(p)) want.insert(p);
        }
#if ME_GAME == 1
        // v0.20.51 (the 5 Nov people session, B7: on the client the host's own AI squadmate showed "Talk", which did nothing):
        // on a client every squadmate we don't play is unselectable in a mission (its talks are the host's)
        if (NetManager::Get().IsClient())
            for (APawn* p : m_pawns)
                if (p && p != m_possessed && IsLivePawn(p) && !eb.IsPendingKill(p) && !eb.IsA(p, "SFXPawn_Player") && Identify(p)) want.insert(p);
#endif
    }
    for (auto it = m_othersUnselectable.begin(); it != m_othersUnselectable.end();) {
        if (want.count(*it)) { ++it; continue; }
        if (IsLivePawn(*it) && !eb.IsPendingKill(*it)) {
            PortGame::SetSelectable(*it, true);
            Log("PortSquad: " + eb.NameWithNumber(*it) + " is selectable here again (no other player plays it in this mission)");
        }
        it = m_othersUnselectable.erase(it);
    }
    for (APawn* p : want) {
        if (!m_othersUnselectable.insert(p).second) continue;
        PortGame::SetSelectable(p, false);
        const uint8_t id = PortGame::Identify(p);
        Log("PortSquad: " + eb.NameWithNumber(p) + " (" + (id ? NameOf(id) : "?") + ") is unselectable here: " +
            (NetManager::Get().IsClient() ? "a squadmate we don't play" : "another player plays it"));
    }
}

// v0.20.82/83 (ME1 QA's 000957, 000960): whether a claimed squadmate's player is in our world: its transforms under 10 s old
// (a client sends only in a settled world on our map). Until then, and when they stop, the squadmate keeps its AI (logged once).
bool PortSquad::HostPlayerLive(uint8_t slot, double now, APawn* pawn) {
    const bool live = slot < kMaxPlayers && m_remoteRecvMs[slot] > 0 && now - m_remoteRecvMs[slot] < 10000.0;
    if (live) { m_waitLogged.erase(slot); return true; }
    if (m_waitLogged.insert(slot).second) {
        EngineBridge& eb = EngineBridge::Get();
        Log("PortSquad: Player " + std::to_string(slot + 1) + "'s " + NameOf(m_claims[slot]) + " (" + (pawn ? eb.NameWithNumber(pawn) : std::string("?")) +
            ") keeps its AI: " + (m_remoteRecvMs[slot] > 0 ? "that player has sent no position for 10 s" : "that player isn't in our world yet (no position from it)"));
    }
    return false;
}

constexpr uint8_t kHostPlaysJoker = 200;   // v0.21.280 (ME2), the roster's hostSpecialMode: no game mode has it
#if ME_GAME == 2
// The attack's own levels on the Normandy's map (BioD_Nor_CR3_Start is its opening scene; the debrief after it, BioD_Nor_122DebriefCR3, isn't one).
bool PortSquad::JokerLevelShown() {
    EngineBridge& eb = EngineBridge::Get();
    UObject* wi = eb.WorldInfo();
    if (!wi || eb.InMission() || !PortGame::IsHubMap(eb.MapName())) return false;
    if (JokerWatchLE2::Active()) return false;   // v0.21.285: we only watch the host's
    auto& levels = Field<TArray<UObject*>>(wi, WorldInfo_StreamingLevels);
    for (int i = 0; levels.Data && i < levels.Count && i < 1024; ++i) {
        UObject* ls = levels.Data[i];
        if (!ls || !(Field<uint32_t>(ls, LevelStreaming_Flags) & LevelStreaming_bIsVisible)) continue;
        if (_strnicmp(eb.FNameToString(Field<FNameRaw>(ls, LevelStreaming_PackageName)).c_str(), "BioD_Nor_CR3", 12) == 0) return true;
    }
    return false;
}
#endif

void PortSquad::HostTick(double now) {
#if ME_GAME == 2
    static double s_jokerCheckMs = 0;
    if (now - s_jokerCheckMs > 250.0) {
        s_jokerCheckMs = now;
        const bool joker = JokerLevelShown();
        // v0.21.282 (RUNT2 000053): after our Resume as Joker the new world shows the attack's levels only 1.4 s in; the clients read meanwhile
        // that it was over. A new world has 2 s, or until it has settled, to show them
        static uint64_t s_epoch = 0;
        static double s_worldMs = 0;
        if (s_epoch != EngineBridge::Get().WorldEpoch()) { s_epoch = EngineBridge::Get().WorldEpoch(); s_worldMs = now; }
        const bool wait = m_hostJoker && !joker && now - s_worldMs < 2000.0 && !EngineBridge::Get().WorldSettled();
        if (joker != m_hostJoker && !wait) {
            m_hostJoker = joker;
            m_rosterDirty = true;
            Log(joker ? "PortSquad: the Collectors' attack on the Normandy is on: the clients are told that we play Joker" : "PortSquad: the attack on the Normandy is over here");
        }
    }
#endif
    if (now - m_lastAvailMs > 1000.0) { m_lastAvailMs = now; RefreshAvailable(); }
    // A section only we can play (Hammerhead, Mako): clients watch, their squadmates fight under our AI meanwhile.
    const int mode = EngineBridge::Get().CurrentGameMode();
    uint8_t special = PortGame::SpecialSectionName(mode) ? static_cast<uint8_t>(mode) : 0;
    // v0.21.126 (ME1 G8, me1-qa 001779: the host's "Return to Normandy?" box over the Mako is game mode GUI, so the section "ended" and
    // every client left the Mako before the host chose): a menu or box over our section (GUI mode) keeps it; leaving the vehicle
    // (another mode) or a load ends it
    if (!special && m_hostSpecialMode && PortGame::ModeName(mode) && std::strcmp(PortGame::ModeName(mode), "GUI") == 0) special = m_hostSpecialMode;
    if (special != m_hostSpecialMode) {
        Log(special ? std::string("PortSquad: we entered ") + PortGame::SpecialSectionName(mode) + "; clients watch until it ends"
                    : std::string("PortSquad: our special section ended"));
        m_hostSpecialMode = special;
        m_rosterDirty = true;
    }
    for (uint8_t s = 1; s < kMaxPlayers; ++s) {
        if (!m_claims[s] || !NetManager::Get().IsSlotReady(s)) continue;
        // a squadmate lent to the story has its AI back (PortBorrow); v0.20.83: and one whose player isn't in our world yet
        // v0.21.41 (ME1 G6): a player on foot by choice during our special section keeps its squadmate a puppet
        if (APawn* p = FindCompanion(m_claims[s]))
            SetPuppet(p, (m_hostSpecialMode == 0 || PortGame::OnFootInSpecial(s)) && !PortBorrow::Get().IsLent(s) && HostPlayerLive(s, now, p));
    }
    WeaponTick(now);
    SendLocalTransform(now);
    ApplyRemoteTransforms(now);
    if (m_rosterDirty || now - m_lastRosterMs > 2000.0) { m_lastRosterMs = now; m_rosterDirty = false; BroadcastRoster(); }
    if (now - m_lastVitalsMs > 250.0) { m_lastVitalsMs = now; BroadcastVitals(); }
}

// v0.21.273 (F4377-1): the host's copy of our squadmate takes the hits, so only its recharge counts. Ours starts by itself, as the hits don't
// restart our copy's delay: while the host's shields don't rise, ours stay at most at the host's number. While they rise, ours recharges
// freely between two packets (every 250 ms), so the bar stays smooth.
void PortSquad::HoldShieldLead(double now) {
    if (!m_possessed || m_myVitals.healthMax <= 0 || m_myVitals.shields < 0 || m_myVitals.downed) return;
    if (now - m_myVitalsMs > 1000.0 || now - m_hostShieldRiseMs < 400.0) return;
    EngineBridge& eb = EngineBridge::Get();
    if (!IsLivePawn(m_possessed) || eb.IsPendingKill(m_possessed)) return;
    const float local = eb.GetShields(m_possessed);
    if (local <= 0.0f) return;
    const float maxS = eb.GetMaxShields(m_possessed);   // an engine call, so last (me1-code)
    const float want = (m_myVitals.shieldsMax > 1.0f && maxS > 1.0f) ? m_myVitals.shields / m_myVitals.shieldsMax * maxS : m_myVitals.shields;
    if (local <= want + 1.0f) return;
    eb.SetShields(m_possessed, want);
    if (m_shieldLeadLogs < 20 && local - want > 5.0f && ++m_shieldLeadLogs) {
        char line[200];
        snprintf(line, sizeof(line), "PortSquad: our shields were ahead of the host's: %.0f -> %.0f (the host's don't rise)", local, want);
        Log(line);
    }
}

void PortSquad::ClientTick(double now) {
    if (!NetManager::Get().IsHandshaken()) return;
    if (!EngineBridge::Get().WorldSettled()) return;   // no possession or puppets during our own load
    AutoClaim(now);
    UpdatePossession(now);
    if (m_preLendCheckMs > 0 && now >= m_preLendCheckMs) {   // v0.19.97: 2 s after the restore, did something move it?
        m_preLendCheckMs = 0;
        EngineBridge& eb = EngineBridge::Get();
        if (m_preLendCheckPawn && m_preLendCheckPawn == m_possessed && IsLivePawn(m_possessed)) {
            const FVector at = eb.Location(m_possessed);
            char line[200];
            snprintf(line, sizeof(line), "PortSquad: 2 s after the restore our squadmate is at (%.0f, %.0f, %.0f), %.0f units from the kept spot, physics %u",
                     at.X, at.Y, at.Z, (at - m_preLendPos).Size(), Field<uint8_t>(m_possessed, Actor_Physics));
            Log(line);
        }
        m_preLendCheckPawn = nullptr;
    }
    WeaponTick(now);
    HoldShieldLead(now);   // v0.21.273
    SendLocalTransform(now);
    ApplyRemoteTransforms(now);
}

// A client with no squadmate in a mission takes the first free one the host offers (once per world): the core loop
// starts without a trip to the overlay. Overlay -> Squad changes it.
void PortSquad::AutoClaim(double now) {
    EngineBridge& eb = EngineBridge::Get();
    const uint8_t me = NetManager::Get().MySlot();
    const uint8_t mine = m_claims[me];
    // A claim the host's squad here doesn't have (ME2 takes 2 of up to 12 squadmates on each mission; ME3's 5.2): after
    // 5 s in the mission it counts as no claim, so the first free squadmate is taken instead.
    const bool missing = mine && m_hostInMission && eb.InMission() && !m_available.empty() &&
                         std::find(m_available.begin(), m_available.end(), mine) == m_available.end();
    if (!missing) m_claimMissingSinceMs = 0;
    else if (m_claimMissingSinceMs <= 0) m_claimMissingSinceMs = now;
    const bool stale = missing && now - m_claimMissingSinceMs > 5000.0;
    if ((mine && !stale) || !m_hostInMission || !eb.InMission() || now < m_autoClaimMs) return;
    if (!stale && m_autoClaimEpoch == eb.WorldEpoch()) return;
    // v0.21.307 (me1-qa 003642: the host's last snapshot had both squadmates down, and the claim took one of them): one the host
    // reports as down only when there is no other
    uint8_t pick = 0, downPick = 0;
    bool downAtHost = false;
    for (uint8_t id : m_available) {
        APawn* body = IsClaimed(id) ? nullptr : FindCompanion(id);
        if (!body) continue;
        bool dead = false;
        const bool hostDown = PortCombat::Get().HostHas(PortCombat::Get().NetIdOf(body), &dead) && dead;
        if (!hostDown && !eb.IsDownOrDead(body)) { pick = id; break; }
        if (!downPick) { downPick = id; downAtHost = hostDown; }
    }
    if (downPick) Log(std::string("PortSquad: ") + NameOf(downPick) + (downAtHost ? " is down on the host; " : " is down here (not on the host); ") + (pick ? std::string("claiming ") + NameOf(pick) + " instead" : "no other squadmate is free"));
    if (!pick) pick = downPick;
    if (const uint8_t id = pick) {
        m_autoClaimEpoch = eb.WorldEpoch();
        m_autoClaimMs = now + 3000.0;
        m_claimMissingSinceMs = 0;
        Log(std::string("PortSquad: ") + (stale ? std::string(NameOf(mine)) + " isn't in the host's squad here; claiming " : "no squadmate yet; claiming ") + NameOf(id));
        if (stale) GameState::Get().SetStatus(std::string(NameOf(mine)) + " isn't in this squad; you take " + NameOf(id) + ".");
        RequestClaim(id);
        return;
    }
}

// v0.21.8 (me2-qa 001407: 50 ms after the hand-back "companion none, hidden no": its level was hidden once the keep stopped,
// and the hidden-squad list doesn't name it): the pawn we handed back for the galaxy map, so its level can be shown again
static APawn* s_helmHanded = nullptr;
static uint64_t s_helmHandedEpoch = 0;
// v0.21.9 (me2-qa 001409: "showing BioH_Leading_00 (not loaded here)" twice, then nothing: the map unloads the level, and the pawn
// we remembered is gone with it; the reloaded level brings a new one): the level's package and the squadmate, asked for every second
// until it is found again (60 s at most after the helm is free)
static std::string PackageOfPawn(UObject* o);   // below
static std::string s_helmPkg;
static uint8_t s_helmId = 0;
static double s_helmFreeMs = 0;
#if ME_GAME == 2
namespace PortGame { void HoldLevelLE2(const std::string& pkg, const std::string& why); }
#endif
// v0.21.12 (me2-qa 001412/001440: the map unloaded that level, and nothing loaded it again, not even a re-claim of the same
// squadmate): ME2 holds the level loaded from the hand-back until the squadmate is ours again (PortGameLE2, HoldLevelLE2)
static void HoldHelmLevel(const std::string& pkg, const char* why) {
#if ME_GAME == 2
    if (pkg.empty() && JokerWatchLE2::HoldsMate()) return;   // v0.21.287 (RUNT2 000118: ended 0.6 s after it began): the watch's own hold
    PortGame::HoldLevelLE2(pkg, why);
#else
    (void)pkg; (void)why;
#endif
}

void PortSquad::HandBackForHelm() {
    EngineBridge& eb = EngineBridge::Get();
    if (!m_possessed || eb.InMission() || !IsLivePawn(m_possessed)) return;
    m_preLendPos = eb.Location(m_possessed);
    m_preLendYaw = eb.Rotation(m_possessed).Yaw;
    m_preLendValid = true;
    m_preLendHostValid = false;
    m_lendGiveBack = true;
    m_lendGiveBackEpoch = eb.WorldEpoch();
    char line[200];
    snprintf(line, sizeof(line), "PortSquad: keeping our spot for after the galaxy map: (%.0f, %.0f, %.0f) yaw %d", m_preLendPos.X, m_preLendPos.Y,
             m_preLendPos.Z, m_preLendYaw);
    Log(line);
    APawn* handed = m_possessed;
    Release("we take the galaxy map (Shepard's)");
    s_helmHanded = handed;
    s_helmHandedEpoch = eb.WorldEpoch();
    s_helmPkg = handed ? PackageOfPawn(handed) : std::string();
    s_helmId = handed ? Identify(handed) : 0;
    s_helmFreeMs = 0;
    HoldHelmLevel(s_helmPkg, "our squadmate handed back for the galaxy map");
}

#if ME_GAME == 1
// v0.21.282 (me1-qa 003419 against 003381/003385/003390, Virmire's salarian camp): the host's squad goes in Kirrahe's script
// (jug20_sal_captainkirrahe_dlg: his ambient action station, SequenceReference_6, fires Interrupted -> SequenceReference_3 "Mark the
// squad empty" / "Delete the henchmen", SeqAct_Destroy). That output is native: on a client it fired in 003375/003378/003419 (our
// own Kirrahe touch on the drive-in; the squad went, the camp's Kaidan was our body) and not in 003381/003385/003390 (one run of
// SequenceReference_6 here against the host's two), so the beach's squad stayed and 3 s after the Mako we possessed its Kaidan,
// with 3 squadmates on different pawns on the two screens. When the host's own squad is Shepard alone here (roster bit 0x2) for
// kSoloMirrorMs and ours still holds squadmates, ours go as the host's did; our game then counts this as a hub (BodyTick).
void PortSquad::MirrorHostSoloSquad(double now) {
    constexpr double kSoloMirrorMs = 1500.0;
    EngineBridge& eb = EngineBridge::Get();
    if (!NetManager::Get().IsClient()) return;
    // v0.21.301 (me1-qa 003611: our drop to Eden Prime ran 25 s before the host's; the host's roster still said Shepard alone, from the
    // Normandy, 814 s old, and our new mission squad was destroyed for good): a squad that came to us after the host's roster said so means we are ahead
    // of the host, not behind it; it is kept for kSoloAheadMs (the host's own squad comes meanwhile and ends its solo)
    constexpr double kSoloAheadMs = 120000.0;
    if (m_ourSquadEpoch != eb.WorldEpoch()) { m_ourSquadEpoch = eb.WorldEpoch(); m_ourSquadSinceMs = 0; }
    bool held = false;
    if (eb.InMission())
        for (APawn* p : PortGame::SquadMembers())
            if (p != eb.PlayerPawn() && p != m_originalShepard && eb.IsA(p, "BioPawn") && !eb.IsA(p, "SFXPawn_Player")) { held = true; break; }
    if (!held) m_ourSquadSinceMs = 0;
    else if (m_ourSquadSinceMs <= 0) m_ourSquadSinceMs = now;
    if (!m_hostSoloSquad || m_hostSpecialMode != 0 || !eb.InMission()) return;
    if (held && m_ourSquadSinceMs > m_hostSoloSinceMs && now - m_ourSquadSinceMs < kSoloAheadMs) {
        if (m_soloAheadLoggedMs != m_ourSquadSinceMs) {
            m_soloAheadLoggedMs = m_ourSquadSinceMs;
            Log("PortSquad: our squad here is newer than the host's roster (Shepard alone for " +
                std::to_string(static_cast<int>((now - m_hostSoloSinceMs) / 1000.0)) + " s): we are ahead of the host; our squadmates stay, and we wait for its squad");
        }
        return;
    }
    if (now - m_hostSoloSinceMs < kSoloMirrorMs || !eb.WorldSettled() || !PortWorld::Get().SameMapAsHost()) return;
    if (m_possessed) { Release("the host's squad left it here (the host plays Shepard alone)"); return; }
    APawn* me = eb.PlayerPawn();
    std::string gone;
    for (APawn* p : PortGame::SquadMembers()) {
        if (p == me || p == m_originalShepard || !eb.IsA(p, "BioPawn") || eb.IsA(p, "SFXPawn_Player")) continue;
        Parms::BoolReturn d{};
        eb.Call(p, "Destroy", "Actor", &d);
        gone += (gone.empty() ? "" : ", ") + eb.NameWithNumber(p) + (d.ReturnValue ? "" : " (refused)");
    }
    if (!gone.empty() && m_soloMirrorLogs < 20) {
        ++m_soloMirrorLogs;
        Log("PortSquad: the host's squad is Shepard alone here, ours still held " + gone + ": destroyed, as the host's game did (" +
            std::to_string(static_cast<int>(now - m_hostSoloSinceMs)) + " ms after the host's roster said so)");
    }
}
#endif

#if ME_GAME == 1
// v0.21.315 (me1-qa 003740: a client that rode to Virmire's camp stood in the host's Shepard, and stepping aside didn't last): a client
// that watched the host in the Mako was still watching when the map became a hub (the host's squad is stored there), and in a hub nothing
// ended that: our Shepard mirrored the host's and our input stayed locked for as long as we were there. The watch ends once our PC is
// out of our copy of the Mako and has walked with the host for 1 s, outside talks and cutscenes; then we step aside from the host.
void PortSquad::EndWatchInHub(double now) {
    static double s_sinceMs = 0;
    if (!m_watching) { s_sinceMs = 0; return; }
    EngineBridge& eb = EngineBridge::Get();
    APawn* me = eb.PlayerPawn();
    const int mode = eb.CurrentGameMode();
    const bool ready = eb.WorldSettled() && me && IsLivePawn(me) && !eb.IsA(me, "Vehicle") && m_hostSpecialMode == 0 && m_mirror == me &&
                       !PortGame::IsConversationMode(mode) && !PortGame::IsCinematicMode(mode);
    if (!ready) { s_sinceMs = 0; return; }
    if (s_sinceMs <= 0) { s_sinceMs = now; return; }
    if (now - s_sinceMs < 1000.0) return;
    s_sinceMs = 0;
    m_watching = false;
    eb.SetInputLocked(false);
    SetShepardMirror(nullptr);
    // its collision when the mirror began was the Mako seat's (off): a walking Shepard's again
    Parms::SetCollision sc{ 1u, 1u, 0u };
    eb.Call(me, "SetCollision", "Actor", &sc);
    Field<uint32_t>(me, Actor_CollideFlags) |= Actor_bCollideWorld;
    const uint8_t phys = Field<uint8_t>(me, Actor_Physics);
    if (phys == Physics_None) {
        Parms::SetPhysics ph{ Physics_Falling, {} };
        eb.Call(me, "SetPhysics", "Actor", &ph);
    }
    if (m_body) { m_bodyTakenMs = now; m_stepAfterScene = true; }
    Log("PortSquad: this map is a hub now and the host is on foot: we no longer watch it; " + eb.NameWithNumber(me) +
        " is ours to walk again (physics was " + std::to_string(phys) + ")");
}
#endif

void PortSquad::UpdatePossession(double now) {
    EngineBridge& eb = EngineBridge::Get();
#if ME_GAME == 1
    MirrorHostSoloSquad(now);   // v0.21.282
#endif
#if ME_GAME == 1
    if (PortGame::HubBodyMode() && !eb.InMission()) EndWatchInHub(now);   // v0.21.315
#endif
    if (PortGame::HubBodyMode() && !eb.InMission()) { BodyTick(); return; }   // R2: no possession in these hubs
    if (m_body) EndBody("we left the hub");
    if (m_lentUnselectable) RestoreLentSelectable();
    const uint8_t me = NetManager::Get().MySlot();
    const uint8_t mine = m_claims[me];
    // Ours to control: in a mission, or in a hub where our squadmate's own pawn stands (and the host offers it).
    const bool lent = PortBorrow::Get().MineLent();   // the host's story uses it: its copy follows the host's
    // v0.20.5 (ME1 WORKLIST_2026-10-29 item 1): the host's hub talk plays here (we are near it or asked for it): Shepard is
    // its player, so we let our squadmate go until it is over
    const bool watching = !eb.InMission() && PortScenes::Get().HubWatching();
    bool atHelm = false;   // v0.21.6 (ME2): the galaxy map is Shepard's (HandBackForHelm)
#if ME_GAME == 2
    atHelm = !eb.InMission() && PortHelm::Get().WeArePilot();
#endif
    // v0.21.41 (ME1 G6): a player on foot by choice keeps its squadmate through the host's special section
    const bool special = m_hostSpecialMode != 0 && !PortGame::OnFootInSpecial(me);
    bool want = mine && !lent && !watching && !atHelm && m_hostInMission && !special && (eb.InMission() || FindCompanion(mine) != nullptr);
#if ME_GAME == 2
    // v0.21.313 (E246-1, 000246): the host's reload in the Joker section ends the lend and nothing lends again; on the next deck the host's roster
    // said "a hub with squadmates", and we took Jacob in the middle of watching. One we don't play stays away until that section is over
    if (want && !m_possessed && m_hostJoker) {
        want = false;
        static double s_jokerWaitMs = -1e9;
        if (now - s_jokerWaitMs > 30000.0) {
            s_jokerWaitMs = now;
            Log("PortSquad: " + std::string(NameOf(mine)) + " waits: the host still plays Joker");
        }
    }
#endif
    // v0.19.134: nor while our copy of the host's ended conversation still runs here (PortTalk ends it; ME1's +0xc856f6)
    // v0.21.145 (me2-qa 003297: the host launched BioP_N7DriveBy while we were still on BioP_N7ShipWreck waiting for its save; we
    // possessed Tali there, moved her to the host's DriveBy coordinates, and she fell out of our level and died): a squadmate is
    // taken only in the host's own map, never while we wait to follow it to another one
    bool otherMap = false;
    {
        std::string ours = eb.MapName(), host = PortWorld::Get().HostMap();
        for (char& c : ours) c = static_cast<char>(tolower(static_cast<unsigned char>(c)));
        for (char& c : host) c = static_cast<char>(tolower(static_cast<unsigned char>(c)));
        otherMap = !ours.empty() && !host.empty() && ours != host;
    }
    bool settling = false;   // v0.21.278
    bool canAcquire = want && !otherMap && !m_hostCinematic && !PortTalk::Get().StaleHostTalkHere();   // never take control during the host's cutscene (it places the squad)
#if ME_GAME == 2
    // v0.21.273: nor before our own copy of that cutscene is over, when it runs behind (a client slow to load)
    // v0.21.275 (F4395-1, me2-qa 004395): nor in the first 500 ms after it: what the level does to "the player" at the scene's end
    // (Exp1Lvl4: SFXSeqAct_ForcePlayerIntoCover) is meant for Shepard, and our PC's pawn must still be our copy of him then
    {
        constexpr double kAfterOwnSceneMs = 500.0;
        static double s_ownSceneMs = -1.0e9;
        static bool s_waitLogged = true;
        const double nowMs = EngineBridge::NowMs();
        if (PortScenes::Get().OurSceneApart()) { s_ownSceneMs = nowMs; s_waitLogged = false; }
        if (canAcquire && !m_possessed && nowMs - s_ownSceneMs < kAfterOwnSceneMs) {
            if (!s_waitLogged && nowMs > s_ownSceneMs) {
                s_waitLogged = true;
                Log("PortSquad: our own late scene is over: " + std::string(NameOf(mine)) + " is taken 500 ms later (the scene's end places the player first)");
            }
            canAcquire = false;
        }
    }
#endif
#if ME_GAME == 1
    // v0.21.278 (me1-qa 003369, 003350: Virmire, the host got out of the Mako at the salarian camp; we possessed the beach's Kaidan,
    // BioPawn_5, 0.01 s after "the host's special section ended", and our game hung, then crashed at +0xC7592B. On the host the camp's
    // JUG00 ADD_HENCHMEN touch (Sequence_235's NoncombatZone) took the squad away 0.5 s after the exit, "BIOA_JUG00 counts as a hub
    // now"; its replay here then took away the squadmate we had just possessed): after the host's special section a squadmate is
    // taken kSpecialSettleMs later, once the host's next roster (its hub or mission) and the level's replayed runs are here
    constexpr double kSpecialSettleMs = 3000.0;
    if (canAcquire && !m_possessed && m_specialEndMs > 0 && now - m_specialEndMs < kSpecialSettleMs) {
        canAcquire = false;
        settling = true;
        static double s_settleLoggedFor = -1;
        if (s_settleLoggedFor != m_specialEndMs) {
            s_settleLoggedFor = m_specialEndMs;
            Log("PortSquad: the host's special section just ended: " + std::string(NameOf(mine)) + " is taken in " +
                std::to_string(static_cast<int>(kSpecialSettleMs)) + " ms (the host's squad and the level's runs settle first)");
        }
        m_status = std::string("The host got out. You get ") + NameOf(mine) + " in a moment...";
    }
    // v0.21.282: nor while the host's own squad is Shepard alone here (MirrorHostSoloSquad takes our squad's leftovers away)
    if (canAcquire && !m_possessed && m_hostSoloSquad) { canAcquire = false; settling = true; }
#endif
    if (want && otherMap && !m_possessed) {
        static uint64_t s_otherMapEpoch = 0;
        if (s_otherMapEpoch != eb.WorldEpoch()) {
            s_otherMapEpoch = eb.WorldEpoch();
            Log("PortSquad: the host is on " + PortWorld::Get().HostMap() + ", we are on " + eb.MapName() + ": " + NameOf(mine) + " is taken once we follow it there");
        }
        m_status = std::string("The host is on another map. You get ") + NameOf(mine) + " when you follow it there.";
    }

    if (m_possessed) {
        if (!want && (lent || watching || atHelm) && !eb.InMission()) {   // R3: in a hub, control comes back where we stood
            m_preLendPos = eb.Location(m_possessed);
            m_preLendYaw = eb.Rotation(m_possessed).Yaw;
            m_preLendValid = true;
            m_lendGiveBack = true;
            m_lendGiveBackEpoch = eb.WorldEpoch();
            // ME2 v0.21.187 (me2-qa 003560, PtyMtL vault: the spot kept at the lend read (0, 0, 0); after the vault scene Kasumi went
            // back there, out of every art level, and fell 260000 units): the world origin is no spot to keep, and where the host's
            // Shepard stood is kept too, so a scene that takes the party elsewhere doesn't send us back (the restore below)
            if (std::fabs(m_preLendPos.X) < 1.0f && std::fabs(m_preLendPos.Y) < 1.0f && std::fabs(m_preLendPos.Z) < 1.0f) m_preLendValid = false;
            {
                TransformSample hs;
                m_preLendHostValid = !m_remote[0].Empty() && m_remote[0].Sample(now, hs);
                if (m_preLendHostValid) m_preLendHostPos = FVector(hs.pos[0], hs.pos[1], hs.pos[2]);
            }
            {   // v0.19.97 (P95-1, 000834/000837: "back where we stood: OK", then Jacob outside the hull): where it was kept
                char line[220];
                snprintf(line, sizeof(line), "PortSquad: keeping our spot for after the host's scene: (%.0f, %.0f, %.0f) yaw %d (%s)%s",
                         m_preLendPos.X, m_preLendPos.Y, m_preLendPos.Z, m_preLendYaw, lent ? "lent" : "watching",
                         m_preLendValid ? "" : ": the world origin, not kept");
                Log(line);
            }
        }
#if ME_GAME == 1
        if (!want) {
            TransformSample hs;
            m_stoodPawn = nullptr;
            if ((lent || watching) && eb.InMission() && !m_remote[0].Empty() && m_remote[0].Sample(now, hs)) {
                m_stoodPawn = m_possessed;
                m_stoodEpoch = eb.WorldEpoch();
                m_stoodPos = eb.Location(m_possessed);
                m_stoodHostPos = FVector(hs.pos[0], hs.pos[1], hs.pos[2]);
            }
        }
#endif
        if (!want) Release(lent ? "the story needs it" : watching ? "we watch the host's hub talk" : atHelm ? "we are at the galaxy map (Shepard's)" : m_hostSpecialMode ? "the host is in a special section" : "claim released or left the mission");
        else if (Identify(m_possessed) != mine) { Release("you claimed another squadmate"); m_nextPossessMs = 0; }
    }
    if (want && !canAcquire && !m_possessed && !settling) m_status = "Waiting for the host's cutscene to end...";
    if (lent && !m_possessed) m_status = std::string(NameOf(mine)) + " is needed by the story. Watching the host until the scene is over.";
    else if (watching && mine && !m_possessed) m_status = "Watching the host's talk. You get " + std::string(NameOf(mine)) + " back when it is over.";
    else if (atHelm && mine && !m_possessed) m_status = "At the galaxy map. You get " + std::string(NameOf(mine)) + " back when you close it.";
    if (m_hostSpecialMode && mine && !m_possessed) {
        const char* what = PortGame::SpecialSectionName(m_hostSpecialMode);
        m_status = std::string("The host is driving ") + (what ? what : "a vehicle") + ". Watching until it ends.";
    }
    // v0.21.7 (me2-qa 001403: after the galaxy map, no take-back for 27 s, no menu up, no line): while we hold a claim in a hub but
    // play no squadmate, why not (on each change, and every 10 s; at most 40 per world)
    if (mine && !m_possessed && !eb.InMission()) {
        static std::string s_lastWhy;
        static double s_lastWhyMs = 0;
        static int s_whyLogs = 0;
        static uint64_t s_whyEpoch = 0;
        if (s_whyEpoch != eb.WorldEpoch()) { s_whyEpoch = eb.WorldEpoch(); s_whyLogs = 0; s_lastWhy.clear(); }
        APawn* c = FindCompanion(mine);
        TransformSample hs;
        const bool hostSample = !m_remote[0].Empty() && m_remote[0].Sample(now, hs);
        std::string why = std::string("lent ") + (lent ? "1" : "0") + ", watching " + (watching ? "1" : "0") + ", at the helm " + (atHelm ? "1" : "0") +
                          ", host in mission/hub " + (m_hostInMission ? "1" : "0") + ", special " + std::to_string(m_hostSpecialMode) +
                          ", companion " + (c ? eb.NameWithNumber(c) : std::string("none")) + ", hidden " + (HiddenSquadmate(mine) ? "yes" : "no") +
                          ", host cinematic " + (m_hostCinematic ? "1" : "0") + ", stale talk " + (PortTalk::Get().StaleHostTalkHere() ? "1" : "0") +
                          ", host sample " + (hostSample ? "yes" : "no");
        if (s_whyLogs < 40 && (why != s_lastWhy || now - s_lastWhyMs > 10000.0)) {
            ++s_whyLogs;
            s_lastWhy = why;
            s_lastWhyMs = now;
            Log("PortSquad: we hold " + std::string(NameOf(mine)) + " but play no squadmate: want " + (want ? "1" : "0") + ", can take " +
                (canAcquire ? "1" : "0") + " (" + why + "); next try in " + std::to_string(static_cast<int>(m_nextPossessMs > now ? m_nextPossessMs - now : 0)) + " ms");
        }
    }
    if (canAcquire && !m_possessed && now >= m_nextPossessMs) {
        m_nextPossessMs = now + 2000.0;
        APawn* comp = FindCompanion(mine);
#if ME_GAME == 1
        if (LevelLeaves(comp)) comp = nullptr;   // v0.21.360
#endif
        TransformSample host;
        const bool haveHost = !m_remote[0].Empty() && m_remote[0].Sample(now, host);
        if (!comp) m_status = std::string("Waiting for ") + NameOf(mine) + " to appear here...";
        else if (!haveHost) m_status = "Waiting for the host's position...";
        else {
            APawn* shepard = eb.PlayerPawn();
            AController* ai = eb.ControllerOf(comp);
            // A squadmate parked off the map (the mission script hasn't placed it here) starts next to the host's Shepard.
            const FVector hostPos(host.pos[0], host.pos[1], host.pos[2]);
            const float dist = (eb.Location(comp) - hostPos).Size();
            // v0.21.3 (ME2 people session 13 Nov B1, me2-qa 001352): in ME2's Normandy a claimed squadmate can stand in its parking
            // spot (Jacob at (261984, -261712, 3), 370000 units off the deck), where nothing can be used; one that far starts beside
            // the host's Shepard in a hub too (a hub squadmate at its station, within the ship, stays where it stands)
            bool parkedInHub = false;
#if ME_GAME == 2
            parkedInHub = !eb.InMission() && dist > kParkedHubDistance;
            if (parkedInHub && s_hubNoMoveEpoch == eb.WorldEpoch() && std::find(s_hubNoMove.begin(), s_hubNoMove.end(), comp) != s_hubNoMove.end()) {
                parkedInHub = false;
                Log("PortSquad: " + eb.NameWithNumber(comp) + " is parked, but its level didn't come back after the last move: claimed where it stands");
            }
#endif
            // v0.21.4 (me2-qa 001368: moved before the possession, Jacob left the world 50 ms after it, 11 times): the move takes the
            // pawn out of its parking area's streaming triggers, which hide its BioH_ level, and ME2's level keep (PortGameLE2) asks a
            // level back only for the pawn we already play. So a parked hub squadmate is moved right after the possession.
            auto moveBesideHost = [&]() {
                const double yaw = host.yaw * (6.283185307179586 / 65536.0);
                const FVector start(hostPos.X - static_cast<float>(std::cos(yaw) * 150.0 - std::sin(yaw) * 120.0),
                                    hostPos.Y - static_cast<float>(std::sin(yaw) * 150.0 + std::cos(yaw) * 120.0), hostPos.Z);
                Parms::SetLocation loc{ { start.X, start.Y, start.Z }, 0 };
                eb.Call(comp, "SetLocation", "Actor", &loc);
                // v0.21.356 (me1-qa E4077-1: after Saren's talk the one spot was refused, and Kaidan was given back 5500 units away): other
                // spots around him, each only with nothing between him and it
                int spot = 1;
                static const float kSpots[][2] = { { -150, 0 }, { -150, -120 }, { 0, 150 }, { 0, -150 }, { 150, 0 }, { -300, 0 }, { 0, 0 } };
                for (const auto& s : kSpots) {   // forward, right of the host's facing
                    if (loc.ReturnValue) break;
                    ++spot;
                    const FVector to(hostPos.X + static_cast<float>(std::cos(yaw) * s[0] - std::sin(yaw) * s[1]),
                                     hostPos.Y + static_cast<float>(std::sin(yaw) * s[0] + std::cos(yaw) * s[1]), hostPos.Z);
                    Parms::ActorTrace t{};
                    t.TraceStart = { hostPos.X, hostPos.Y, hostPos.Z };
                    t.TraceEnd = { to.X, to.Y, to.Z };
                    t.bTraceActors = 0;
                    UObject* tpc = eb.PC();
                    if ((s[0] != 0 || s[1] != 0) && (!tpc || !eb.Call(tpc, "Trace", "Actor", &t) || t.ReturnValue)) continue;
#if ME_GAME == 2   // v0.21.249: ME2 takes the spots too, each only with a floor under it (its squadmates fell out of levels before)
                    if (s[0] != 0 || s[1] != 0) {
                        Parms::ActorTrace f{};
                        f.TraceStart = { to.X, to.Y, to.Z + 40.0f };
                        f.TraceEnd = { to.X, to.Y, to.Z - 400.0f };
                        f.bTraceActors = 0;
                        if (!eb.Call(tpc, "Trace", "Actor", &f) || !f.ReturnValue) continue;
                    }
#endif
                    loc = Parms::SetLocation{ { to.X, to.Y, to.Z }, 0 };
                    eb.Call(comp, "SetLocation", "Actor", &loc);
                }
                char line[240];
                snprintf(line, sizeof(line), "PortSquad: %s was %.0f units from the host's Shepard (parked%s); moved beside him: %s (spot %d)",
                         eb.NameWithNumber(comp).c_str(), dist, parkedInHub ? ", in a hub, after the possession" : "", loc.ReturnValue ? "OK" : "REFUSED", spot);
                Log(line);
            };
            // ME2 v0.21.189 (me2-qa 003578, PtyMtL vault: the give-back moved Kasumi beside the host, but our copy hadn't shown the
            // vault's art level BioA_PtyMtL_300Vault (our game shows it only on our own pawn's trigger touch), so she fell 95000
            // units): a give-back with no kept spot that goes beside the host first needs a floor there. Without one, the art levels
            // the host shows are shown here and the possession waits (up to 15 s) for the floor
            bool holdForFloor = false;
            if (m_lendGiveBack && m_lendGiveBackEpoch == eb.WorldEpoch() && !m_preLendValid && !eb.InMission()) {
                const FVector at = eb.Location(comp);
                const bool origin = std::fabs(at.X) < 1.0f && std::fabs(at.Y) < 1.0f;
                if (origin || dist > kMaxCompanionStartDistance) {
                    Parms::ActorTrace t{};
                    t.TraceStart = { hostPos.X, hostPos.Y, hostPos.Z + 40.0f };
                    t.TraceEnd = { hostPos.X, hostPos.Y, hostPos.Z - 400.0f };
                    t.bTraceActors = 0;
                    UObject* tpc = eb.PC();
                    const bool floor = tpc && eb.Call(tpc, "Trace", "Actor", &t) && t.ReturnValue;
                    if (!floor) {
                        if (m_giveBackWaitMs <= 0.0) m_giveBackWaitMs = now;
                        const int asked = ShowHostArtLevels(now);
                        if (now - m_giveBackWaitMs < 15000.0) {
                            holdForFloor = true;
                            m_nextPossessMs = now + 500.0;
                            static uint64_t s_holdLogEpoch = 0;
                            if (s_holdLogEpoch != eb.WorldEpoch() || asked) {
                                s_holdLogEpoch = eb.WorldEpoch();
                                char line[200];
                                snprintf(line, sizeof(line), "PortSquad: given back with no spot kept, but no floor under the host's Shepard here yet (%.0f, %.0f, %.0f); "
                                         "%d of the host's art levels asked; we wait to take %s", hostPos.X, hostPos.Y, hostPos.Z, asked, NameOf(mine));
                                Log(line);
                            }
                            m_status = "Waiting for the level by the host...";
                        } else {
                            Log("PortSquad: no floor under the host's Shepard here after 15 s; we take our squadmate anyway");
                        }
                    } else if (m_giveBackWaitMs > 0.0) {
                        char line[120];
                        snprintf(line, sizeof(line), "PortSquad: a floor under the host's Shepard here after %.1f s", (now - m_giveBackWaitMs) / 1000.0);
                        Log(line);
                    }
                }
            }
            if (!holdForFloor) {
            m_giveBackWaitMs = 0.0;
            bool stoodThere = false;
#if ME_GAME == 1
            // v0.21.382 (RUNT2 000023, the clinic's door): far from the host, but still where its player stood as the lend began, and the scene
            // took the host nowhere: not parked, it stays. Moved by the scene, or the host moved: beside him as before
            stoodThere = m_stoodPawn == comp && m_stoodEpoch == eb.WorldEpoch() && (eb.Location(comp) - m_stoodPos).Size() < 300.0f &&
                         (hostPos - m_stoodHostPos).Size() < kMaxCompanionStartDistance && (m_stoodPos - m_stoodHostPos).Size() > kMaxCompanionStartDistance;
            if (stoodThere && dist > kMaxCompanionStartDistance && eb.InMission())
                Log("PortSquad: " + eb.NameWithNumber(comp) + " is " + std::to_string(static_cast<int>(dist)) + " units from the host's Shepard, where we stood before the scene: it stays there");
            m_stoodPawn = nullptr;
#endif
            if (dist > kMaxCompanionStartDistance && eb.InMission() && !stoodThere) moveBesideHost();   // a hub squadmate stays where it stands
            {
                const std::vector<APawn*> squadBefore = PortGame::SquadMembers();
                m_compWasInSquad = std::find(squadBefore.begin(), squadBefore.end(), comp) != squadBefore.end();
            }
#if ME_GAME == 1
            PortCombat::Get().ReviveIfDeadOnlyHere(comp, "we take it now", true);   // v0.21.341 (E3994-1)
#endif
            PortGame::BeforePossess(comp);
            if (eb.PossessWithPlayerController(comp)) {
                m_possessed = comp;
                m_originalShepard = shepard;
                m_companionAI = ai;
                m_companionAISlot = ai ? Field<int32_t>(ai, Object_Index) : -1;
                m_companionAIClass = ai ? eb.ClassOf(ai) : nullptr;
                m_companionAIName = ai ? Field<FNameRaw>(ai, Object_Name) : FNameRaw{};
                if (parkedInHub) moveBesideHost();   // v0.21.4: now its level's keep sees the triggers it leaves
                eb.SetViewTarget(comp);
                if (m_watching) { eb.SetInputLocked(false); m_watching = false; }
                eb.SetMin1Health(comp, true);          // only the host may down us
                // A player-controlled squadmate uses up spare ammo (an AI one never does) but henchmen can't pick up
                // inventory: let ours take thermal clips like Shepard (ME3 v0.13.0 §7).
                uint32_t& pick = Field<uint32_t>(comp, Pawn_PickupFlags);
                m_compHadPickup = (pick & Pawn_bCanPickupInventory) != 0;
                pick |= Pawn_bCanPickupInventory;
                // v0.19.98 (P97-2, 000848: the kept spot by the deck-2 elevator was restored exactly, then Jacob fell 170 units out
                // of the hull: its floor was gone by the end of the talk): a floor under the kept spot first, else we stay put
                // ME2 v0.21.187 (me2-qa 003560): a scene that moved the host's Shepard far (the PtyMtL vault door's scene) took
                // the party elsewhere: we stay where the scene left us (beside him if that is far from him too)
                if (m_preLendValid && m_preLendHostValid && !eb.InMission() && (hostPos - m_preLendHostPos).Size() > kMaxCompanionStartDistance) {
                    char line[220];
                    snprintf(line, sizeof(line), "PortSquad: the host's scene moved its Shepard %.0f units (to (%.0f, %.0f, %.0f)): not back to our kept spot; "
                             "we stay where the scene left us", (hostPos - m_preLendHostPos).Size(), hostPos.X, hostPos.Y, hostPos.Z);
                    Log(line);
                    m_preLendValid = false;
                    if (dist > kMaxCompanionStartDistance) moveBesideHost();
                }
                m_preLendHostValid = false;
                // ME2 v0.21.188 (me2-qa 003572, PtyMtL vault: no spot was kept (the origin), and the give-back left Kasumi where the
                // story had parked her, (0, 0, -74), 8000 units from the host; she fell): a give-back with no spot to go back to,
                // far from the host's Shepard or at the world origin, goes beside him
                if (m_lendGiveBack && m_lendGiveBackEpoch == eb.WorldEpoch() && !m_preLendValid && !eb.InMission()) {
                    const FVector at = eb.Location(comp);
                    const bool origin = std::fabs(at.X) < 1.0f && std::fabs(at.Y) < 1.0f;
                    if (origin || dist > kMaxCompanionStartDistance) {
                        Log(std::string("PortSquad: given back with no spot kept, ") + (origin ? "at the world origin" : "far from the host's Shepard") +
                            ": beside him");
                        moveBesideHost();
                    }
                }
                m_lendGiveBack = false;
                if (m_preLendValid && !eb.InMission()) {
                    Parms::ActorTrace t{};
                    t.TraceStart = { m_preLendPos.X, m_preLendPos.Y, m_preLendPos.Z + 40.0f };
                    t.TraceEnd = { m_preLendPos.X, m_preLendPos.Y, m_preLendPos.Z - 250.0f };
                    t.bTraceActors = 1;
                    UObject* pc = eb.PC();
                    const bool hit = pc && eb.Call(pc, "Trace", "Actor", &t) && t.ReturnValue;
                    if (!hit || t.HitLocation.Z < m_preLendPos.Z - 150.0f) {
                        char line[200];
                        snprintf(line, sizeof(line), "PortSquad: no floor under our kept spot (%.0f, %.0f, %.0f) any more (%s); we stay where the host's scene left us",
                                 m_preLendPos.X, m_preLendPos.Y, m_preLendPos.Z, hit ? "the trace hit 150+ units lower" : "the trace hit nothing");
                        Log(line);
                        m_preLendValid = false;
                        // v0.21.179 (me2-qa 003450, PtyMtL: the scene ended in another room, the car ride's set; Kasumi stayed there):
                        // far from the host's Shepard as well, it goes beside him
                        if (dist > kMaxCompanionStartDistance) moveBesideHost();
                    }
                }
                if (m_preLendValid && !eb.InMission()) {   // R3: back where we stood before the host's scene
                    m_preLendValid = false;
                    Parms::SetLocation sl{ { m_preLendPos.X, m_preLendPos.Y, m_preLendPos.Z }, 0 };
                    eb.Call(comp, "SetLocation", "Actor", &sl);
                    Parms::SetRotation sr{ { 0, m_preLendYaw, 0 }, 0 };
                    eb.Call(comp, "SetRotation", "Actor", &sr);
                    {   // v0.19.97: from where, to where, and where it really is
                        const FVector nowAt = eb.Location(comp);
                        char line[220];
                        snprintf(line, sizeof(line), "PortSquad: back where we stood before the host's scene: %s; to (%.0f, %.0f, %.0f), now at (%.0f, %.0f, %.0f)",
                                 sl.ReturnValue ? "OK" : "SetLocation refused", m_preLendPos.X, m_preLendPos.Y, m_preLendPos.Z, nowAt.X, nowAt.Y, nowAt.Z);
                        Log(line);
                    }
                    m_preLendCheckMs = now + 2000.0;
                    m_preLendCheckPawn = comp;
                }
                m_preLendValid = m_preLendValid && !eb.InMission();
                m_status = std::string("Controlling ") + NameOf(mine) + ".";
                {   // v0.19.22 (docs/LE2/WORKLIST_2026-10-31 item 7: "no powers to cast"): the game's own power keys
                    // don't reach the host yet; Alt+1..4 do. Say which is which.
                    std::string keys;
                    int k = 0;
                    for (const auto& pw : PortGame::PowersOf(comp))
                        if (!pw.passive && pw.rank >= 1.0f && k < 4) {
                            if (k) keys += ", ";
                            ++k;
                            keys += "Alt+" + std::to_string(k) + " " + pw.label;
                        }
                    if (!keys.empty()) m_status += " Powers: " + keys + ".";
                }
                GameState::Get().SetStatus(m_status);
                Log("PortSquad: possessed " + eb.NameWithNumber(comp) + " (" + NameOf(mine) + "); its AI controller was " +
                    (ai ? eb.NameWithNumber(ai) : std::string("None")));
            } else {
                PortGame::AfterHandBack(comp);
                m_status = "Possession failed (see the log). Retrying...";
            }
            }   // !holdForFloor (v0.21.189)
        }
    }

    // No squadmate of ours in a mission: watch the host (input locked; our Shepard mirrors the host's below).
    const bool watch = !m_possessed && eb.InMission() && m_hostInMission && !m_remote[0].Empty();
    if (watch != m_watching) {
        m_watching = watch;
        eb.SetInputLocked(watch);
        if (watch && m_status.empty()) m_status = "Watching the host. Claim a squadmate in the overlay (F11 -> Squad).";
        if (!watch) SetShepardMirror(nullptr);
    }
}

// R2 (WORKLIST_2026-10-20; ME3's WalkBodies SelfTick/DriveBody for our slot): in ME1's hubs our claimed squadmate is a
// body: its real pawn with the AI off and no collision, put where our Shepard stands every tick; our Shepard is hidden,
// except in our conversations and cutscenes (then the body hides and Shepard shows). The host and the other players
// move their copy from our transforms, as for any puppet.
// v0.20.35 (WORKLIST_2026-11-03 F2): ME1's Normandy squadmates stand in action stations (Kaidan: kaidan.SequenceReference_7, a
// BioSeqAct_ActionStation with gesture matinees), whose pose holds while we move the body, so it slid. A body we move (the client's
// own, the host's copy of a player's) is asked to leave the station the game's way: m_nLeaveActionStation = BIO_AS_EXIT, then
// BIO_AS_COMBAT_EXIT (what damage sets) if it is still there 3 s later. A Kismet loop that sends it back is answered again.
void PortSquad::StationTick(APawn* body, double now) {
    EngineBridge& eb = EngineBridge::Get();
    const uint64_t epoch = eb.WorldEpoch();
    for (auto it = m_stationLeave.begin(); it != m_stationLeave.end();) it = it->second.epoch != epoch ? m_stationLeave.erase(it) : std::next(it);
    auto it = m_stationLeave.find(body);
    const bool in = PortGame::InActionStation(body);
    auto log = [&](const std::string& s) { if (m_stationLogs < 30) { ++m_stationLogs; Log("PortSquad: " + eb.NameWithNumber(body) + " " + s); } };
    if (!in) {
        if (it != m_stationLeave.end()) {
            log("left its action station " + std::to_string(static_cast<int>(now - it->second.sinceMs)) + " ms after we asked (step " +
                std::to_string(it->second.step) + ")");
            m_stationLeave.erase(it);
        }
        return;
    }
    if (it == m_stationLeave.end()) {
        StationLeave s; s.sinceMs = now; s.epoch = epoch; s.step = 1;
        m_stationLeave[body] = s;
        // v0.20.38 (000669): exit (1) alone never moved Kaidan; the combat exit (2, what damage sets) did, 3.1 s in: ask for 2 at once
        log(std::string("stands in an action station while we move it: asked to leave it (combat exit) ") + (PortGame::LeaveActionStation(body, 2) ? "ok" : "FAILED (no behavior)"));
        return;
    }
    StationLeave& s = it->second;
    if (s.step == 1 && now - s.sinceMs > 3000.0) {
        s.step = 2;
        log(std::string("still in its action station 3 s later: combat exit again ") + (PortGame::LeaveActionStation(body, 2) ? "ok" : "FAILED"));
    } else if (s.step == 2 && now - s.sinceMs > 10000.0) {
        s.step = 3;
        log("still in its action station 10 s after we asked; it keeps the station's pose");
    }
}

#if ME_GAME == 1
// v0.21.303 (me1-qa 003616: a client that reloaded during the host's talk with Chakwas stood inside the host's Shepard, half of each face
// in the host's close-up): a client loads the host's save, so it starts where the host's Shepard stood; it walks off by itself, but not
// when the host's talk goes on. Within 15 s of taking our body, if it stands in the host's Shepard, it steps 130 units aside once.
void PortSquad::StepAsideFromHost(APawn* shepard, double now) {
    if (m_bodyTakenMs <= 0) return;
    // v0.21.305: after a scene, only once the watch is over (it may put our Shepard back where it stood)
    if (m_stepAfterScene && PortScenes::Get().HubWatching()) { m_bodyTakenMs = now; return; }
    if (now - m_bodyTakenMs > 15000.0) { m_bodyTakenMs = 0; return; }
    FVector host;
    if (!RecentPosition(0, host, 1000.0)) return;   // no sample from it yet
    m_bodyTakenMs = 0;
    EngineBridge& eb = EngineBridge::Get();
    const FVector at = eb.Location(shepard);
    if ((at - host).Size2D() > 60.0f || std::fabs(at.Z - host.Z) > 150.0f) return;
    UObject* pc = eb.PC();
    if (!pc) return;
    const double yaw = eb.Rotation(shepard).Yaw * (3.14159265358979 / 32768.0);
    static const double kTurns[] = { 3.93, 2.36, 3.14, 4.71, 1.57, 5.5, 0.79 };   // behind left, behind right, behind, left, right, ahead
    for (const double turn : kTurns) {
        const float cx = static_cast<float>(std::cos(yaw + turn)), cy = static_cast<float>(std::sin(yaw + turn));
        Parms::ActorTrace wall{};   // room for the body too: 40 units more than the step
        wall.TraceStart = { at.X, at.Y, at.Z };
        wall.TraceEnd = { at.X + cx * 170.0f, at.Y + cy * 170.0f, at.Z };
        wall.bTraceActors = 0;
        if (!eb.Call(pc, "Trace", "Actor", &wall) || wall.ReturnValue) continue;
        Parms::ActorTrace floor{};
        floor.TraceStart = { at.X + cx * 130.0f, at.Y + cy * 130.0f, at.Z };
        floor.TraceEnd = { at.X + cx * 130.0f, at.Y + cy * 130.0f, at.Z - 160.0f };
        floor.bTraceActors = 0;
        if (!eb.Call(pc, "Trace", "Actor", &floor) || !floor.ReturnValue) continue;
        Parms::SetLocation loc{ { at.X + cx * 130.0f, at.Y + cy * 130.0f, at.Z }, 0 };
        eb.Call(shepard, "SetLocation", "Actor", &loc);
        if (!loc.ReturnValue) continue;
        Log(std::string("PortSquad: ") + (m_stepAfterScene ? "after the scene we stand" : "we loaded in") + " where the host's Shepard stands (" + std::to_string(static_cast<int>((at - host).Size2D())) + " units): stepped 130 units aside");
        return;
    }
    Log(std::string("PortSquad: ") + (m_stepAfterScene ? "after the scene we stand" : "we loaded in") + " where the host's Shepard stands, and no free spot was found beside it: left there");
}
#endif

#if ME_GAME == 1
// v0.21.412 (E249-1, RUNT2 000249: Kirrahe's talk 690 without our Kaidan here, with him on the host): does the running talk have this pawn on its stage?
bool PortSquad::OnTalkStage(APawn* pawn) {
    EngineBridge& eb = EngineBridge::Get();
    PortGame::ConvState cs;
    if (!pawn || !PortGame::ReadConversation(cs) || cs.ended) return false;
    UObject* stage = Field<UObject*>(cs.conv, Conversation_Stage);
    if (!stage || !eb.IsLiveObject(stage) || eb.IsPendingKill(stage) || !eb.IsA(stage, "BioStage")) return false;
    for (int n = 0; n < BioStage_PlacementOverrideCount; ++n)
        if (Field<UObject*>(stage, BioStage_PlacementOverride + static_cast<size_t>(n) * sizeof(void*)) == pawn) return true;
    return false;
}
#endif

void PortSquad::BodyTick() {
    EngineBridge& eb = EngineBridge::Get();
    if (m_possessed) Release("ME1 hubs use a body instead");
    if (PortBorrow::Get().MineLent()) {   // the host's story has it: its copy follows the host's (PortBorrow), we are Shepard
        // v0.19.8 (WORKLIST_2026-10-26c E3.2, run 000338: "Kaidan Talk" on the client while the host talked to Kaidan):
        // it stays unselectable while lent; the host's talk is the host's.
        EndBody("the story needs it", true);
        // v0.19.9 (WORKLIST_2026-10-26d D3, 000351 `p35_client_lent`: the Squad section kept "Walking as Kaidan ..."): the
        // lend line, as ME2's (UpdatePossession)
        if (const uint8_t lentId = m_claims[NetManager::Get().MySlot()])
            m_status = std::string(NameOf(lentId)) + " is needed by the story. Watching the host until the scene is over.";
        return;
    }
    const uint8_t me = NetManager::Get().MySlot();
    const uint8_t mine = m_claims[me];
    // v0.20.5 (item 2): a body we have stays ours while the host's list of squadmates here changes (its room may be hidden
    // there for a moment)
    APawn* comp = (mine && (m_hostInMission || m_body)) ? FindCompanion(mine) : nullptr;
    APawn* shepard = eb.PlayerPawn();
    if (m_lentUnselectable && m_lentUnselectable != comp) RestoreLentSelectable();   // not ours to take again
    m_lentUnselectable = nullptr;   // or it is our body again below (unselectable as a body)
    // v0.21.21 (item 3, 001436: 5 s after a claim our body left the pawn list as our game hid its room, our Shepard showed, and the
    // room was shown again 130 ms later): a body that is only out of our pawn list (its room hidden, the pawn still loaded) stays
    // ours for up to 3 s while KeepBodyLevelsShown shows its room again
    if (!comp && m_body && mine && eb.IsLiveObject(m_body) && !eb.IsPendingKill(m_body) && PortGame::Identify(m_body) == mine) {
        const double t = EngineBridge::NowMs();
        if (m_bodyGoneMs <= 0) m_bodyGoneMs = t;
        if (t - m_bodyGoneMs < 3000.0) return;
    }
    if (comp) m_bodyGoneMs = 0;
    if (comp != m_body) {
        m_bodyGoneMs = 0;
        EndBody(comp ? "another squadmate" : "no squadmate of ours here");
        if (!comp || !shepard) {
            if (mine) { m_status = std::string("Waiting for ") + NameOf(mine) + " to appear here..."; LogBodyMissing(mine); }
            return;
        }
        m_bodyMissingWhy.clear();
        m_body = comp;
        m_bodyShepard = shepard;
        m_bodyHomePos = eb.Location(comp); m_bodyHomeRot = eb.Rotation(comp); m_bodyHasHome = true;   // v0.21.27
#if ME_GAME == 1
        m_bodyTakenMs = EngineBridge::NowMs();
        m_stepAfterScene = m_bodySceneSeen = false;
#endif
        SetPuppet(comp, true);
        const uint32_t f = Field<uint32_t>(comp, Actor_CollideFlags);
        m_bodyHadCollide = (f & Actor_bCollideActors) != 0;
        m_bodyHadBlock = (f & Actor_bBlockActors) != 0;
        Parms::SetCollision sc{ 0u, 0u, 0u };
        eb.Call(comp, "SetCollision", "Actor", &sc);
        PortGame::SetSelectable(comp, false);   // H2.1 (WORKLIST_2026-10-22b): no "<name> Talk" on the body we play
        m_bodyShowsShepard = true;   // forces the first hide below
        m_bodyStaged = false;
        m_status = std::string("Walking as ") + NameOf(mine) + " (your Shepard is hidden; " + NameOf(mine) + " follows you).";
        GameState::Get().SetStatus(m_status);
        Log(std::string("PortSquad: our ") + NameOf(mine) + " (" + eb.NameWithNumber(comp) + ", controller " +
            (eb.ControllerOf(comp) ? eb.Name(eb.ClassOf(eb.ControllerOf(comp))) : std::string("None")) +
            ") is our body here: it follows our hidden Shepard (no possession in ME1's hubs)");
    }
    if (!m_body || !IsLivePawn(m_body) || !shepard) return;
    StationTick(m_body, EngineBridge::NowMs());
    const int mode = eb.CurrentGameMode();
    // v0.20.51 (the 5 Nov people session, A5: our Shepard stood inside the lent Kaidan during the host's talk): while the host's
    // story has our body, the body stays shown and our Shepard hidden; our Shepard shows only in a scene of our own
    const bool scene = (PortGame::IsConversationMode(mode) || PortGame::IsCinematicMode(mode)) && !PortBorrow::Get().MineLent();
#if ME_GAME == 1
    // v0.21.305 (me1-qa 003622: a squadmate claimed in a running talk, and one that had stepped aside before it, stood in the host's
    // Shepard once the talk was over; the talk places our Shepard): the check runs again when a scene ends here
    if (scene) m_bodySceneSeen = true;
    else if (m_bodySceneSeen) { m_bodySceneSeen = false; m_bodyTakenMs = EngineBridge::NowMs(); m_stepAfterScene = true; }
#endif
#if ME_GAME == 1
    // v0.21.412 (E249-1): a body taken before the talk was hidden in it, one taken a moment after its start was not (RUNT2 000141). A talk that places
    // our body shows it, as the host's does. Once on the stage it stays shown until the scene is over (the stage's list empties a little earlier)
    if (!scene) m_bodyStaged = false;
    else if (!m_bodyStaged && OnTalkStage(m_body)) {
        m_bodyStaged = true;
        Parms::SetHidden show{ 0u };
        eb.Call(m_body, "SetHidden", "Actor", &show);
        Log("PortSquad: the talk has our body " + eb.NameWithNumber(m_body) + " on its stage: it stays shown");
    }
#endif
    if (scene != m_bodyShowsShepard) {
        m_bodyShowsShepard = scene;
        Parms::SetHidden hs{ scene ? 0u : 1u };
        eb.Call(shepard, "SetHidden", "Actor", &hs);
        Parms::SetHidden hb{ scene && !m_bodyStaged ? 1u : 0u };
        eb.Call(m_body, "SetHidden", "Actor", &hb);
        Log(std::string("PortSquad: ") + (!scene ? "our body shows, our Shepard hides" : m_bodyStaged ? "a scene: our Shepard shows, and our body with it" : "a scene: our Shepard shows, our body hides"));
    }
#if ME_GAME == 1
    if (!scene) StepAsideFromHost(shepard, EngineBridge::NowMs());   // v0.21.303
#endif
    if (!scene) eb.ApplyPuppetTransform(m_body, eb.Location(shepard), eb.Rotation(shepard), eb.Velocity(shepard));
}

// v0.20.45 (ME1 F3, user decision 4 Nov: the next ME1 people session waits for it): on a client in ME1's hubs our Shepard is our
// own hidden walker, so the host had no body here. PortGame's host body stands for it at the host's received transform, lit by our
// visible body's light environment (its own lights nothing, E62-1/E62-2). Hidden in scenes (our Shepard plays the host's part
// there), while we control a squadmate or watch the host (our Shepard mirrors it), and with no host position for 3 s.
void PortSquad::HostBodyTick(double now) {
    EngineBridge& eb = EngineBridge::Get();
    NetManager& net = NetManager::Get();
    TransformSample s{};
    // v0.21.122 (ME2, PortGame::FallbackHostBody): outside ME1's hub mode, only while we play our own Shepard as the fallback (the
    // host has no squad here: no squadmate to claim, so LocalShepard is our player pawn, not the host's copy), in a mission or not
    // v0.21.123 (me2-qa 003011): (1) right after a join, before its claim landed, a client plays its Shepard too and got a body for 3 s
    // (N7ShipWreck): the fallback also needs the host's word that it has no squad here (a roster from the last 5 s listing none);
    // (2) the body stood in view during the host's opening cinematic while we were on our pre-mission screens: hidden then too
    const bool hubMode = PortGame::HubBodyMode();
    bool want = net.IsClient() && eb.WorldSettled() && !m_possessed && !m_watching &&
                (hubMode ? !eb.InMission() : (LocalShepard() && LocalShepard() == eb.PlayerPawn() && m_available.empty() &&
                                              m_rosterRecvMs > 0 && now - m_rosterRecvMs < 5000.0 && !m_hostCinematic &&
                                              !PortIntro::Get().ClientWaitingForSquad() &&   // v0.21.124 (003012: the host at its squad screen)
                                              m_rosterSquadEpoch != eb.WorldEpoch()));
    // v0.21.125 (me2-qa 003020): never in a world where the host's roster named a squad: leaving N7ShipWreck for Arrival, the host's
    // last rosters there listed none (its world was going) and a body showed for 1.5 s before the host's map change was announced
    // v0.20.50 (the 5 Nov ME1 people session: every client load failed with "The save cannot currently be accessed" after a host
    // body was spawned in the client's main-menu world): only in the host's own map, never at the main menu
    if (want) {
        std::string ours = eb.MapName(), host = PortWorld::Get().HostMap();
        for (char& c : ours) c = static_cast<char>(tolower(static_cast<unsigned char>(c)));
        for (char& c : host) c = static_cast<char>(tolower(static_cast<unsigned char>(c)));
        if (ours.empty() || ours == "entrymenu" || ours != host) want = false;
    }
    if (want) {
        const int mode = eb.CurrentGameMode();
        if (PortGame::IsConversationMode(mode) || PortGame::IsCinematicMode(mode)) want = false;
    }
    if (want && !(m_remoteRecvMs[0] > 0 && now - m_remoteRecvMs[0] < 3000.0 && m_remote[0].Sample(now, s))) want = false;
    // v0.20.47 (000705: `shown` then `hidden` 60 ms apart at a talk's start): hidden at once, shown only after 1 s of wanting it
    if (!want) {
        m_hostBodyWantMs = 0;
        if (PortGame::HostBody()) PortGame::HostBodyTick(false, FVector(0, 0, 0), FRotator{}, FVector(0, 0, 0), nullptr);
        return;
    }
#if ME_GAME == 1
    // v0.21.309 (me1-qa 003690: a client with no squadmate to claim is its own Shepard, loaded in where the host's stands, both seen in
    // one spot): it steps aside too, once each time the host's body comes up (a load, a scene's end)
    const bool ownShepard = hubMode && !m_body && LocalShepard() && LocalShepard() == eb.PlayerPawn();
    if (ownShepard && m_hostBodyWantMs <= 0) {
        static uint64_t s_epoch = 0;
        m_stepAfterScene = s_epoch == eb.WorldEpoch();
        s_epoch = eb.WorldEpoch();
        m_bodyTakenMs = now;
    }
#endif
    if (m_hostBodyWantMs <= 0) m_hostBodyWantMs = now;
    // v0.21.122: the fallback waits 5 s (a client plays its Shepard for a moment after a load too, until its claim lands)
    if (now - m_hostBodyWantMs < (hubMode ? 1000.0 : 5000.0)) return;
#if ME_GAME == 1
    if (ownShepard) StepAsideFromHost(eb.PlayerPawn(), now);
#endif
    APawn* lightFrom = (m_body && IsLivePawn(m_body)) ? m_body : eb.PlayerPawn();
    PortGame::HostBodyTick(true, FVector(s.pos[0], s.pos[1], s.pos[2]), FRotator(s.pitch, s.yaw, s.roll), FVector(s.vel[0], s.vel[1], s.vel[2]), lightFrom);
}

bool PortSquad::RecentPosition(uint8_t slot, FVector& out, double maxAgeMs) const {
    if (slot >= kMaxPlayers || m_remoteRecvMs[slot] <= 0 || EngineBridge::NowMs() - m_remoteRecvMs[slot] > maxAgeMs) return false;
    const TransformSample* s = m_remote[slot].Newest();
    if (!s) return false;
    out = FVector(s->pos[0], s->pos[1], s->pos[2]);
    return true;
}

bool PortSquad::RecentRotation(uint8_t slot, FRotator& out, double maxAgeMs) const {
    if (slot >= kMaxPlayers || m_remoteRecvMs[slot] <= 0 || EngineBridge::NowMs() - m_remoteRecvMs[slot] > maxAgeMs) return false;
    const TransformSample* s = m_remote[slot].Newest();
    if (!s) return false;
    out = FRotator(s->pitch, s->yaw, s->roll);
    return true;
}

static std::string PackageOfPawn(UObject* o) {
    const std::string path = EngineBridge::Get().FullPath(o, 12);
    const size_t dot = path.find('.');
    return dot == std::string::npos ? path : path.substr(0, dot);
}
static const char* LevelStateName(int st) {
    return st == 2 ? "shown" : st == 1 ? "loaded, not shown" : st == 0 ? "not loaded" : "not a streaming level";
}

// v0.21.21 (ME1, second fix queue item 2): every 3 s, the squadmate bodies in this world's loaded rooms (shown or not): a
// BioPawn with a squadmate's tag and a controller that the deck doesn't hide (parked or unrecruited ones are hidden; cutscene
// copies have no controller). Kept for the world; a change is logged.
void PortSquad::ScanHubSquad(double now) {
    EngineBridge& eb = EngineBridge::Get();
    if (m_hubSeenEpoch != eb.WorldEpoch()) { m_hubSeen.clear(); m_hubSeenEpoch = eb.WorldEpoch(); m_hubSeenMs = 0; m_hubRoomsAsked = false; }
    if (now - m_hubSeenMs < 3000.0) return;
    m_hubSeenMs = now;
#if ME_GAME == 1
    // v0.21.22 (me1-qa 001437: only Kaidan and Liara were ever seen; the rooms of Ashley, Garrus, Wrex (BIOA_NOR10_11_DSG) and Tali
    // (BIOA_NOR10_12_DSG) were never loaded on either copy while the players were on the crew deck): the squadmates' Normandy rooms
    // (their hub bodies in the dumps: Kaidan 06A, Liara 08, the others 11 and 12; the 01/04A/09 copies are scenes') are asked
    // loaded, not shown, once per world, so their own Kismet decides who is aboard (it hides the others) and the scan sees them
    if (!m_hubRoomsAsked && eb.PC()) {
        m_hubRoomsAsked = true;
        static const char* const kRooms[] = { "BIOA_NOR10_06A_DSG", "BIOA_NOR10_08_DSG", "BIOA_NOR10_11_DSG", "BIOA_NOR10_12_DSG" };
        UObject* wi = eb.WorldInfo();
        std::string asked;
        for (const char* room : kRooms) {
            if (!wi || eb.StreamingLevelState(room) != 0) continue;   // not this world's, or already loaded
            auto& levels = Field<TArray<UObject*>>(wi, WorldInfo_StreamingLevels);
            for (int i = 0; levels.Data && i < levels.Count && i < 1024; ++i) {
                UObject* ls = levels.Data[i];
                if (!ls || _stricmp(eb.FNameToString(Field<FNameRaw>(ls, LevelStreaming_PackageName)).c_str(), room) != 0) continue;
                Parms::UpdateLevelStreaming u{ Field<FNameRaw>(ls, LevelStreaming_PackageName), 1u, 0u, 0u };
                const bool ok = eb.Call(eb.PC(), "ClientUpdateLevelStreamingStatus", "PlayerController", &u);
                asked += (asked.empty() ? "" : ", ") + std::string(room) + (ok ? "" : " (FAILED)");
                break;
            }
        }
        if (!asked.empty()) Log("PortSquad: the Normandy's squadmate rooms asked loaded, not shown, to see who is aboard: " + asked);
        m_hubRoomsAskedMs = now;
    }
    // v0.21.23 (me1-qa 001445: the rooms were asked but no squadmate of 11/12 was ever seen): once, 10 s after the ask, each asked
    // room's state and every squadmate pawn in it, with why the scan took it or not
    if (m_hubRoomsAskedMs > 0 && now - m_hubRoomsAskedMs > 10000.0) {
        m_hubRoomsAskedMs = 0;
        std::string rep;
        for (const char* room : { "BIOA_NOR10_06A_DSG", "BIOA_NOR10_08_DSG", "BIOA_NOR10_11_DSG", "BIOA_NOR10_12_DSG" })
            rep += std::string(rep.empty() ? "" : "; ") + room + " " + LevelStateName(eb.StreamingLevelState(room));
        TArray<UObject*>* objs0 = eb.GObjects();
        int n = 0;
        for (int32_t i = 0; objs0 && objs0->Data && i < objs0->Count && n < 16; ++i) {
            UObject* o = objs0->Data[i];
            if (!o || eb.IsPendingKill(o) || !eb.IsA(o, "BioPawn") || strncmp(eb.Name(o), "Default__", 9) == 0) continue;
            const uint8_t id = PortGame::Identify(static_cast<APawn*>(o));
            if (!id) continue;
            const std::string pkg = PackageOfPawn(o);
            if (pkg.find("NOR10_11") == std::string::npos && pkg.find("NOR10_12") == std::string::npos) continue;
            ++n;
            rep += std::string("; ") + NameOf(id) + " " + eb.NameWithNumber(o) + " in " + pkg + ((Field<uint32_t>(o, Actor_HiddenFlags) & Actor_bHidden) ? " hidden" : " not hidden") +
                   (eb.ControllerOf(static_cast<APawn*>(o)) ? ", a controller" : ", no controller");
        }
        if (!n) rep += "; no squadmate pawn in NOR10_11/12 at all";
        Log("PortSquad: the asked rooms 10 s on: " + rep);
    }
#endif
    UClass* bioPawn = eb.FindClass("BioPawn");
    TArray<UObject*>* objs = eb.GObjects();
    if (!bioPawn || !objs || !objs->Data) return;
    std::string added;
    ClassScan pawns(bioPawn);   // v0.21.253
    for (int32_t i = 0; i < objs->Count; ++i) {
        UObject* o = objs->Data[i];
        if (!o || !pawns.Is(o) || eb.IsPendingKill(o) || strncmp(eb.Name(o), "Default__", 9) == 0) continue;
        APawn* p = static_cast<APawn*>(o);
        const uint8_t id = PortGame::Identify(p);
        if (!id || p == eb.PlayerPawn() || p == LocalShepard()) continue;
        const bool hidden = (Field<uint32_t>(p, Actor_HiddenFlags) & Actor_bHidden) && !IsPuppet(p);
        const std::string pkg = PackageOfPawn(o);
        const int st = eb.StreamingLevelState(pkg);
        if (st < 1) continue;   // a room of this world's that is loaded (a persistent-level pawn: -1)
        // v0.21.22: a room we asked loaded but nobody showed yet may not have spawned its pawns' controllers; those rooms' bodies
        // count without one (the others' controller-less pawns are scene copies)
        bool askedRoom = false;
#if ME_GAME == 1
        for (const char* r : { "BIOA_NOR10_06A_DSG", "BIOA_NOR10_08_DSG", "BIOA_NOR10_11_DSG", "BIOA_NOR10_12_DSG" }) if (_stricmp(pkg.c_str(), r) == 0) askedRoom = true;
#endif
        if (!eb.ControllerOf(p) && !(askedRoom && st == 1)) continue;
        // v0.21.24 (me1-qa 001450: in the never-shown rooms 11/12 Garrus, Wrex, Ashley and Tali were hidden, with no controller; the
        // game unloaded the rooms again within 1.5 min): in a room nobody has shown, hidden says nothing yet. Such a squadmate is
        // offered; claiming it shows its room, whose own Kismet then decides whether it is aboard (shown) or not (stays hidden)
        if (hidden && !(askedRoom && st == 1)) continue;
        std::string& known = m_hubSeen[id];
        if (known == pkg) continue;
        known = pkg;
        added += (added.empty() ? "" : ", ") + std::string(NameOf(id)) + " in " + pkg + " (" + LevelStateName(st) + (eb.ControllerOf(p) ? "" : ", no controller yet") + (hidden ? ", hidden until its room shows" : "") + ")";
    }
    if (!added.empty()) Log("PortSquad: squadmates seen in this world's rooms: " + added + " (" + std::to_string(m_hubSeen.size()) + " known)");
}

// v0.20.5 (ME1 WORKLIST_2026-10-29 item 2, 000460: after the client's `goto hub:chakwas` its overlay read "Waiting for
// Kaidan to appear here..."): ME1's Normandy rooms are streaming levels (BIOA_NOR10_0x_DSG) each game shows by where its
// own Shepard stands, and a room's pawns leave the world while it isn't shown. A player's squadmate is that player's body,
// so its room stays shown wherever the players walk: on a client the room of our body, on the host the room of every
// claimed squadmate (its copy there follows its player, and the roster keeps it). Checked every 0.5 s; the first 20 shows
// of a level are logged, and a level our game hides again more than 6 times in 30 s is left to the game in this world
// (its streaming volumes want it hidden every frame: showing it again would only churn it).
void PortSquad::KeepBodyLevelsShown(double now) {
    if (now - m_lastBodyLevelMs < 500.0) return;
    m_lastBodyLevelMs = now;
    EngineBridge& eb = EngineBridge::Get();
    NetManager& net = NetManager::Get();
    UObject* wi = eb.WorldInfo();
    if (!wi || !eb.PC()) return;
    const uint8_t me = net.MySlot();
    for (uint8_t s = 1; s < kMaxPlayers; ++s) {
        if (net.IsClient() ? s != me : !net.IsSlotReady(s)) continue;
        if (!m_claims[s]) { m_bodyLevel[s].clear(); m_bodyLevelId[s] = 0; continue; }
        // v0.21.26 (me1-qa 001454: a claim of Garrus straight after Kaidan kept Kaidan's room, BIOA_NOR10_06A_DSG, so Garrus's room
        // was never seeded or shown): a room found for another squadmate is forgotten when the claim changes
        if (m_bodyLevelId[s] != m_claims[s]) { m_bodyLevel[s].clear(); m_bodyLevelId[s] = m_claims[s]; }
        if (APawn* p = (net.IsClient() ? m_body : FindCompanion(m_claims[s]))) {
            const std::string pkg = PackageOfPawn(p);
            if (eb.StreamingLevelState(pkg) >= 0) m_bodyLevel[s] = pkg;   // the persistent level is always there
        } else if (m_bodyLevel[s].empty() && m_hubSeenEpoch == eb.WorldEpoch()) {
            // v0.21.21: a squadmate claimed while its room isn't shown here: the room it was seen in
            auto it = m_hubSeen.find(m_claims[s]);
            if (it != m_hubSeen.end() && eb.StreamingLevelState(it->second) >= 0) {
                m_bodyLevel[s] = it->second;
                Log(std::string("PortSquad: ") + (net.IsClient() ? std::string("our ") : PlayerName(s) + "'s ") + NameOf(m_claims[s]) +
                    " isn't in a room our game shows; its room " + it->second + " (" + LevelStateName(eb.StreamingLevelState(it->second)) + ") is shown for it");
            }
        }
        const std::string pkg = m_bodyLevel[s];
        if (pkg.empty()) continue;
        auto& levels = Field<TArray<UObject*>>(wi, WorldInfo_StreamingLevels);
        UObject* ls = nullptr;
        for (int i = 0; levels.Data && i < levels.Count && i < 1024 && !ls; ++i)
            if (levels.Data[i] && _stricmp(eb.FNameToString(Field<FNameRaw>(levels.Data[i], LevelStreaming_PackageName)).c_str(), pkg.c_str()) == 0)
                ls = levels.Data[i];
        if (!ls) continue;
        const uint32_t f = Field<uint32_t>(ls, LevelStreaming_Flags);
        if ((f & LevelStreaming_bShouldBeVisible) && (f & LevelStreaming_bShouldBeLoaded)) continue;   // the game shows it
        BodyLevelShows& b = m_bodyLevelShows[pkg];
        // v0.21.21 (the user's second fix queue item 3, me1-qa 001436: "a client sometimes stays a Shepard copy after claiming"):
        // a body's room hidden again 6 times in 30 s was left to the game for the rest of the world, so the body stayed gone and
        // its player was its Shepard. Now it pauses 5 s and shows it again.
        if (now < b.pauseUntilMs) continue;
        if (now - b.windowMs > 30000.0) { b.windowMs = now; b.inWindow = 0; }
        if (++b.inWindow > 6) {
            b.pauseUntilMs = now + 5000.0;
            b.windowMs = now; b.inWindow = 0;
            Log("PortSquad: our game hid " + pkg + " again 6 times in 30 s; showing it again in 5 s");
            continue;
        }
        Parms::UpdateLevelStreaming u{ Field<FNameRaw>(ls, LevelStreaming_PackageName), 1u, 1u, 0u };
        const bool called = eb.Call(eb.PC(), "ClientUpdateLevelStreamingStatus", "PlayerController", &u);
        const int n = ++b.total;
        if (n <= 20) {
            const PortGame::SquadInfo* info = PortGame::Info(m_claims[s]);
            Log(std::string("PortSquad: ") + (net.IsClient() ? std::string("our body's") : PlayerName(s) + "'s") + " " + (info ? info->name : "squadmate") +
                " stands in " + pkg + ", which our game " + ((f & LevelStreaming_bIsVisible) ? "is hiding" : "doesn't show") +
                " (state: " + LevelStateName(eb.StreamingLevelState(pkg)) + "); shown again: " + (called ? "OK" : "FAILED") +
                (n > 1 ? " (" + std::to_string(n) + " times in this world)" : ""));
        }
    }
}

#if ME_GAME == 1
// v0.21.425 (E429-1): the comm room's copies are a debriefing's; the hub bodies stand in these rooms (ScanHubSquad's note of v0.21.22)
void PortSquad::SeekHomeRoom(uint8_t slot) {
    if (slot == 0 || slot >= kMaxPlayers || !m_claims[slot]) return;
    const char* name = NameOf(m_claims[slot]);
    const char* home = "BIOA_NOR10_11_DSG";   // Ashley, Garrus, Wrex
    if (strncmp(name, "Kaidan", 6) == 0) home = "BIOA_NOR10_06A_DSG";
    else if (strncmp(name, "Liara", 5) == 0) home = "BIOA_NOR10_08_DSG";
    else if (strncmp(name, "Tali", 4) == 0) home = "BIOA_NOR10_12_DSG";
    if (EngineBridge::Get().StreamingLevelState(home) < 0) return;   // not the Normandy
    Log("PortSquad: " + PlayerName(slot) + "'s " + name + " is hidden in " + (m_bodyLevel[slot].empty() ? std::string("no known room") : m_bodyLevel[slot]) +
        "; its own room " + home + " (" + LevelStateName(EngineBridge::Get().StreamingLevelState(home)) + ") is used from here");
    m_bodyLevel[slot] = home;
    m_bodyLevelId[slot] = m_claims[slot];
}
#endif

// v0.21.244 (ME1, 15 Dec people session note 1, "frequent loading screens" with Wrex claimed: KeepBodyLevelsShown found
// BIOA_NOR10_11_DSG "not loaded" every 2-3 s on the host and on Alex's client while Wrex walked the upper decks, each streaming
// trigger the players crossed having asked his room away; each show was then a load from disk, and Alex's Wrex was a new pawn each
// time). A room the game asks away while still in memory (LoadedLevel set) is asked back here before the engine's streaming update
// acts on it. More than 40 in 10 s pauses this for 10 s (a trigger storm); a room already gone is left to KeepBodyLevelsShown.
void PortSquad::KeepBodyLevelsNow(const char* why) {
    if (!PortGame::HubBodyMode()) return;
    EngineBridge& eb = EngineBridge::Get();
    NetManager& net = NetManager::Get();
    if (!net.IsActive() || !eb.InGame() || eb.InMission() || !eb.WorldSettled()) return;
    UObject* wi = eb.WorldInfo();
    if (!wi || !eb.PC()) return;
    const double now = EngineBridge::NowMs();
    if (now < m_keptPauseUntilMs) return;
    const uint64_t epoch = eb.WorldEpoch();
    if (m_bodyLevelLsEpoch != epoch) {
        for (auto& l : m_bodyLevelLs) l = nullptr;
        for (auto& p : m_bodyLevelLsPkg) p.clear();
        m_bodyLevelLsEpoch = epoch;
    }
    for (uint8_t s = 1; s < kMaxPlayers; ++s) {
        const std::string& pkg = m_bodyLevel[s];
        if (pkg.empty() || !m_claims[s]) continue;
        if (m_bodyLevelLsPkg[s] != pkg) {
            m_bodyLevelLsPkg[s] = pkg;
            m_bodyLevelLs[s] = nullptr;
            auto& levels = Field<TArray<UObject*>>(wi, WorldInfo_StreamingLevels);
            for (int i = 0; levels.Data && i < levels.Count && i < 1024; ++i)
                if (levels.Data[i] && _stricmp(eb.FNameToString(Field<FNameRaw>(levels.Data[i], LevelStreaming_PackageName)).c_str(), pkg.c_str()) == 0) {
                    m_bodyLevelLs[s] = levels.Data[i];
                    break;
                }
        }
        UObject* ls = m_bodyLevelLs[s];
        if (!ls || !eb.IsLiveObject(ls)) continue;
        const uint32_t f = Field<uint32_t>(ls, LevelStreaming_Flags);
        if ((f & LevelStreaming_bShouldBeVisible) && (f & LevelStreaming_bShouldBeLoaded)) continue;
        if (!Field<UObject*>(ls, LevelStreaming_LoadedLevel)) continue;   // gone already: KeepBodyLevelsShown loads it again
        if (now - m_keptWindowMs > 10000.0) { m_keptWindowMs = now; m_keptInWindow = 0; }
        if (++m_keptInWindow > 40) {
            m_keptPauseUntilMs = now + 10000.0;
            Log("PortSquad: our game asked a body's room away more than 40 times in 10 s; not keeping it at once for 10 s (" + pkg + ")");
            return;
        }
        Parms::UpdateLevelStreaming u{ Field<FNameRaw>(ls, LevelStreaming_PackageName), 1u, 1u, 0u };
        const bool called = eb.Call(eb.PC(), "ClientUpdateLevelStreamingStatus", "PlayerController", &u);
        const int n = ++m_keptNow;
        if (n <= 20 || n % 100 == 0)
            Log(std::string("PortSquad: ") + why + " asked " + pkg + " away (" + (net.IsClient() ? std::string("our body's room") : PlayerName(s) + "'s squadmate's room") +
                ", still loaded" + ((f & LevelStreaming_bIsVisible) ? ", shown" : "") + "); kept at once: " + (called ? "OK" : "FAILED") + " (" + std::to_string(n) + " in all)");
    }
    // v0.21.296: the room of the host's talk we started here (KeepTalkLevel)
    if (m_talkLevelPkg.empty()) return;
    if (m_talkLevelEpoch != epoch) { m_talkLevelPkg.clear(); m_talkLevelLs = nullptr; return; }
    {
        PortGame::ConvState c;
        if (PortGame::ReadConversation(c) && c.active && !c.ended && !c.ambient) m_talkLevelUntilMs = std::max(m_talkLevelUntilMs, now + 1500.0);
    }
    if (now > m_talkLevelUntilMs) {
        Log("PortSquad: the host's talk here is over: " + m_talkLevelPkg + " is left to our game again (" + std::to_string(m_talkKept) + " keep(s))");
        m_talkLevelPkg.clear(); m_talkLevelLs = nullptr;
        return;
    }
    if (!m_talkLevelLs) {
        auto& levels = Field<TArray<UObject*>>(wi, WorldInfo_StreamingLevels);
        for (int i = 0; levels.Data && i < levels.Count && i < 1024; ++i)
            if (levels.Data[i] && _stricmp(eb.FNameToString(Field<FNameRaw>(levels.Data[i], LevelStreaming_PackageName)).c_str(), m_talkLevelPkg.c_str()) == 0) {
                m_talkLevelLs = levels.Data[i];
                break;
            }
        if (!m_talkLevelLs) {   // the persistent level, or not a streaming level: nothing to keep
            m_talkLevelPkg.clear();
            return;
        }
    }
    for (UObject* mate : m_talkMates) {   // E330-1
        if (!eb.IsLiveObject(mate)) continue;
        const uint32_t mf = Field<uint32_t>(mate, LevelStreaming_Flags);
        if (((mf & LevelStreaming_bShouldBeVisible) && (mf & LevelStreaming_bShouldBeLoaded)) || !Field<UObject*>(mate, LevelStreaming_LoadedLevel)) continue;
        if (now - m_keptWindowMs > 10000.0) { m_keptWindowMs = now; m_keptInWindow = 0; }
        if (++m_keptInWindow > 40) break;   // the same limit as below, which pauses and says so
        Parms::UpdateLevelStreaming mu{ Field<FNameRaw>(mate, LevelStreaming_PackageName), 1u, 1u, 0u };
        eb.Call(eb.PC(), "ClientUpdateLevelStreamingStatus", "PlayerController", &mu);
        ++m_talkKept;
    }
    UObject* ls = m_talkLevelLs;
    if (!eb.IsLiveObject(ls)) { m_talkLevelPkg.clear(); m_talkLevelLs = nullptr; return; }
    const uint32_t f = Field<uint32_t>(ls, LevelStreaming_Flags);
    if ((f & LevelStreaming_bShouldBeVisible) && (f & LevelStreaming_bShouldBeLoaded)) return;
    if (!Field<UObject*>(ls, LevelStreaming_LoadedLevel)) return;   // gone already: the talk's start (PortScenes) shows it again
    if (now - m_keptWindowMs > 10000.0) { m_keptWindowMs = now; m_keptInWindow = 0; }
    if (++m_keptInWindow > 40) {
        m_keptPauseUntilMs = now + 10000.0;
        Log("PortSquad: our game asked the host's talk's room away more than 40 times in 10 s; not keeping it at once for 10 s (" + m_talkLevelPkg + ")");
        return;
    }
    Parms::UpdateLevelStreaming u{ Field<FNameRaw>(ls, LevelStreaming_PackageName), 1u, 1u, 0u };
    const bool called = eb.Call(eb.PC(), "ClientUpdateLevelStreamingStatus", "PlayerController", &u);
    if (++m_talkKept <= 20 || m_talkKept % 100 == 0)
        Log(std::string("PortSquad: ") + why + " asked " + m_talkLevelPkg + " away (the room of the host's talk that plays here, still loaded" +
            ((f & LevelStreaming_bIsVisible) ? ", shown" : "") + "); kept at once: " + (called ? "OK" : "FAILED") + " (" + std::to_string(m_talkKept) + " in this talk)");
}

// E330-1 (me1-qa RUNT2 000330: a client 6600 units from the comm room was pulled into the briefing and saw black figures before a grey void): only
// the talk's own level (BIOA_NOR10_04_DS1) was shown; the room's walls and lights are BIOA_NOR10_04_ART and _LAY (level list: ME1 dump BIOA_NOR00.txt).
// The levels of the same room number that are nothing but looks and sound; the logic levels (_DSG) stay the game's.
std::vector<std::string> PortSquad::TalkRoomLevels(const std::string& pkg) {
    std::vector<std::string> out;
#if ME_GAME == 1
    constexpr size_t kRoom = 13;   // "BIOA_NOR10_04"
    if (pkg.size() <= kRoom || _strnicmp(pkg.c_str(), "BIOA_NOR10_", 11) != 0 || pkg[11] < '0' || pkg[11] > '9' || pkg[12] < '0' || pkg[12] > '9') return out;
    EngineBridge& eb = EngineBridge::Get();
    UObject* wi = eb.WorldInfo();
    if (!wi) return out;
    auto& levels = Field<TArray<UObject*>>(wi, WorldInfo_StreamingLevels);
    for (int i = 0; levels.Data && i < levels.Count && i < 1024; ++i) {
        if (!levels.Data[i]) continue;
        const std::string name = eb.FNameToString(Field<FNameRaw>(levels.Data[i], LevelStreaming_PackageName));
        if (name.size() <= kRoom || _strnicmp(name.c_str(), pkg.c_str(), kRoom) != 0) continue;
        const char* end = name.c_str() + kRoom;
        if (!_stricmp(end, "_ART") || !_stricmp(end, "_LAY") || !_stricmp(end, "_PLC") || !_stricmp(end, "_SND")) out.push_back(name);
    }
#else
    (void)pkg;
#endif
    return out;
}

void PortSquad::KeepTalkLevel(const std::string& pkg, double untilMs) {
    EngineBridge& eb = EngineBridge::Get();
    if (pkg.empty()) return;
    if (_stricmp(pkg.c_str(), m_talkLevelPkg.c_str()) != 0 || m_talkLevelEpoch != eb.WorldEpoch()) {
        m_talkLevelPkg = pkg; m_talkLevelLs = nullptr; m_talkKept = 0;
        m_talkLevelEpoch = eb.WorldEpoch();
        m_talkLevelUntilMs = untilMs;
        Log("PortSquad: keeping " + pkg + " shown while the host's talk there plays here (a streaming change that asks it away is undone at once)");
        m_talkMates.clear();
        std::string mates;
        for (const std::string& m : TalkRoomLevels(pkg)) {
            auto& levels = Field<TArray<UObject*>>(eb.WorldInfo(), WorldInfo_StreamingLevels);
            for (int i = 0; levels.Data && i < levels.Count && i < 1024; ++i)
                if (levels.Data[i] && _stricmp(eb.FNameToString(Field<FNameRaw>(levels.Data[i], LevelStreaming_PackageName)).c_str(), m.c_str()) == 0) {
                    m_talkMates.push_back(levels.Data[i]);
                    mates += (mates.empty() ? "" : ", ") + m + " " + LevelStateName(eb.StreamingLevelState(m));
                    break;
                }
        }
        if (!mates.empty()) Log("PortSquad: the talk's room with it: " + mates);
    }
    m_talkLevelUntilMs = std::max(m_talkLevelUntilMs, untilMs);
}

// v0.20.5 (item 2): once per reason, why the body isn't here: the host's list, else every pawn of ours with that id
// (level and its state, in the pawn list, hidden, controller, distance from our Shepard)
void PortSquad::LogBodyMissing(uint8_t id) {
    EngineBridge& eb = EngineBridge::Get();
    std::string why, key;   // key: the line without distances, so walking doesn't log it again
    if (!m_hostInMission) why = "the host lists no squadmates here; ";
    APawn* shepard = eb.PlayerPawn();
    TArray<UObject*>* objs = eb.GObjects();
    int n = 0;
    for (int i = 0; objs && objs->Data && i < objs->Count && n < 4; ++i) {
        UObject* o = objs->Data[i];
        if (!o || eb.IsPendingKill(o) || !eb.IsA(o, "BioPawn") || strncmp(eb.Name(o), "Default__", 9) == 0) continue;
        if (PortGame::Identify(static_cast<APawn*>(o)) != id) continue;
        ++n;
        const std::string pkg = PackageOfPawn(o);
        UObject* wi = Field<UObject*>(o, Actor_WorldInfo);
        char d[32] = "?";
        if (shepard) snprintf(d, sizeof(d), "%.0f", (eb.Location(static_cast<AActor*>(o)) - eb.Location(shepard)).Size());
        const std::string part = eb.NameWithNumber(o) + " in " + pkg + " (" + LevelStateName(eb.StreamingLevelState(pkg)) + "), " +
               (IsLivePawn(static_cast<APawn*>(o)) ? "in the pawn list" : wi == eb.WorldInfo() ? "not in the pawn list" : "WorldInfo none") +
               ((Field<uint32_t>(o, Actor_HiddenFlags) & Actor_bHidden) ? ", hidden" : "") +
               (eb.ControllerOf(static_cast<APawn*>(o)) ? "" : ", no controller");
        why += part + ", " + d + " units from our Shepard; ";
        key += part + "|";
    }
    if (!n) why += "no pawn of it here; ";
    key += why.substr(0, 40);
    if (key == m_bodyMissingWhy) return;
    m_bodyMissingWhy = key;
    const std::string& stood = m_bodyLevel[NetManager::Get().MySlot()];
    Log(std::string("PortSquad: no body for our ") + NameOf(id) + " here: " + why.substr(0, why.size() - 2) +
        (stood.empty() ? "" : " (it stood in " + stood + ")"));
}

// v0.19.23 (docs/LE2/WORKLIST_2026-10-31 item 8, the 30 Oct session's J1 "no squadmates available on the Normandy"):
// a hub's squadmates are listed from the pawn list, which holds only the rooms our game shows (around our Shepard). ME2's
// crew rooms are streaming levels (BioD_Nor_141Jacob, ...): a squadmate in a loaded room our game hides is listed too, and
// once claimed its room is shown (on the host: so our copy of it follows its player; on that player's game: so it can take
// control where the squadmate stands). Only where hub squadmates are possessed (not ME1's body mode).
void PortSquad::RefreshHiddenSquad(double now) {
    if (now - m_hiddenSquadMs < 5000.0) return;
    m_hiddenSquadMs = now;
    m_hiddenSquad.clear();
    EngineBridge& eb = EngineBridge::Get();
    UClass* hench = eb.FindClass("SFXPawn_Henchman");
    TArray<UObject*>* objs = eb.GObjects();
    if (!hench || !objs || !objs->Data) return;
    ClassScan pawns(hench);   // v0.21.253
    for (int32_t i = 0; i < objs->Count; ++i) {
        UObject* o = objs->Data[i];
        if (!o || !pawns.Is(o) || eb.IsPendingKill(o) || strncmp(eb.Name(o), "Default__", 9) == 0) continue;
        APawn* p = static_cast<APawn*>(o);
        if (std::find(m_pawns.begin(), m_pawns.end(), p) != m_pawns.end()) continue;   // in our world: the usual path
        if (eb.StreamingLevelState(PackageOfPawn(o)) != 1 || !PortGame::Identify(p)) continue;
        m_hiddenSquad.push_back(p);
    }
}

APawn* PortSquad::HiddenSquadmate(uint8_t id) {
    EngineBridge& eb = EngineBridge::Get();
    for (APawn* p : m_hiddenSquad)
        if (eb.IsLiveObject(p) && !eb.IsPendingKill(p) && PortGame::Identify(p) == id) return p;
    return nullptr;
}

bool PortSquad::ShowLevel(const std::string& pkg, const std::string& why, double now) {
    EngineBridge& eb = EngineBridge::Get();
    UObject* wi = eb.WorldInfo();
    if (!wi || !eb.PC() || pkg.empty()) return false;
    auto& levels = Field<TArray<UObject*>>(wi, WorldInfo_StreamingLevels);
    UObject* ls = nullptr;
    for (int i = 0; levels.Data && i < levels.Count && i < 1024 && !ls; ++i)
        if (levels.Data[i] && _stricmp(eb.FNameToString(Field<FNameRaw>(levels.Data[i], LevelStreaming_PackageName)).c_str(), pkg.c_str()) == 0)
            ls = levels.Data[i];
    if (!ls) return false;
    const uint32_t f = Field<uint32_t>(ls, LevelStreaming_Flags);
    if ((f & LevelStreaming_bShouldBeVisible) && (f & LevelStreaming_bShouldBeLoaded)) return true;   // on its way in
    BodyLevelShows& b = m_bodyLevelShows[pkg];
    if (b.gaveUp) return false;
    if (now - b.windowMs > 30000.0) { b.windowMs = now; b.inWindow = 0; }
    if (++b.inWindow > 6) {
        b.gaveUp = true;
        Log("PortSquad: our game hid " + pkg + " again 6 times in 30 s; it is left to the game in this world");
        return false;
    }
    Parms::UpdateLevelStreaming u{ Field<FNameRaw>(ls, LevelStreaming_PackageName), 1u, 1u, 0u };
    const bool called = eb.Call(eb.PC(), "ClientUpdateLevelStreamingStatus", "PlayerController", &u);
    if (++b.total <= 20)
        Log("PortSquad: showing " + pkg + " (" + LevelStateName(eb.StreamingLevelState(pkg)) + " here): " + why + ": " +
            (called ? "OK" : "FAILED") + (b.total > 1 ? " (" + std::to_string(b.total) + " times in this world)" : ""));
    return called;
}

// v0.21.189 (me2-qa 003578): every art level (bioa_) the host shows (its StateNet stream.<package> value a & 2: should show) that
// isn't shown or on its way in here is asked through ShowLevel. ME1 reports no stream values: nothing is asked there.
int PortSquad::ShowHostArtLevels(double now) {
    EngineBridge& eb = EngineBridge::Get();
    UObject* wi = eb.WorldInfo();
    if (!wi || !eb.PC()) return 0;
    auto& levels = Field<TArray<UObject*>>(wi, WorldInfo_StreamingLevels);
    std::vector<std::string> pkgs;
    for (int i = 0; levels.Data && i < levels.Count && i < 1024; ++i) {
        UObject* ls = levels.Data[i];
        if (!ls || !eb.IsLiveObject(ls)) continue;
        const uint32_t f = Field<uint32_t>(ls, LevelStreaming_Flags);
        if ((f & LevelStreaming_bShouldBeVisible) && (f & LevelStreaming_bShouldBeLoaded)) continue;
        std::string pkg = eb.FNameToString(Field<FNameRaw>(ls, LevelStreaming_PackageName));
        std::string lower = pkg;
        for (char& c : lower) c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
        if (lower.rfind("bioa_", 0) != 0) continue;
        int32_t host[3] = {};
        if (!StateNet::PeerValue(kSlotHost, "stream." + lower, StateNet::Field::Custom, host) || !(host[0] & 2)) continue;
        pkgs.push_back(pkg);
    }
    int asked = 0;
    for (const std::string& pkg : pkgs)
        if (ShowLevel(pkg, "the host shows it, and our squadmate is given back beside the host's Shepard", now)) ++asked;
    return asked;
}

void PortSquad::KeepClaimLevelsShown(double now) {
    if (now - m_lastClaimLevelMs < 1000.0) return;
    m_lastClaimLevelMs = now;
    NetManager& net = NetManager::Get();
    const uint8_t me = net.MySlot();
    for (uint8_t s = 1; s < kMaxPlayers; ++s) {
        if (net.IsClient() ? s != me : !net.IsSlotReady(s)) continue;
        const uint8_t id = m_claims[s];
        // v0.21.12: another squadmate claimed: the held level is let go
        if (s == me && !s_helmPkg.empty() && id && id != s_helmId) { s_helmPkg.clear(); HoldHelmLevel("", "another squadmate claimed"); }
        // v0.21.12: while the map is ours the held level's squadmate is found here too; the hold stays until the helm is free
        if (!id || FindCompanion(id)) {
            if (s == me && (!id || !PortHelm::Get().WeArePilot())) {
                s_helmHanded = nullptr; s_helmPkg.clear();
                HoldHelmLevel("", id ? "our squadmate is here again" : "our claim released");
            }
            continue;   // already in our world
        }
        APawn* p = HiddenSquadmate(id);
        // v0.21.10 (me2-qa 001411): v0.21.8's branch by the remembered pawn always won (the pawn object outlives the unload), so
        // v0.21.9's by-name branch never ran; only the level's name is used now
        if (!p && s == me && !s_helmPkg.empty() && s_helmId == id && s_helmHandedEpoch == EngineBridge::Get().WorldEpoch() &&
            !PortHelm::Get().WeArePilot()) {   // v0.21.9: by its level's name (the pawn may be a new one after a reload)
            if (s_helmFreeMs <= 0) s_helmFreeMs = now;
            if (now - s_helmFreeMs > 60000.0) {
                Log("PortSquad: our " + std::string(NameOf(id)) + " didn't come back in 60 s after the galaxy map (" + s_helmPkg + ": " +
                    LevelStateName(EngineBridge::Get().StreamingLevelState(s_helmPkg)) + "); claim it again");
                s_helmPkg.clear();
                HoldHelmLevel("", "the take-back gave up");
                continue;
            }
            ShowLevel(s_helmPkg, "our " + std::string(NameOf(id)) + " was handed back for the galaxy map", now);
            static double s_helmLogMs = 0;
            if (now - s_helmLogMs > 5000.0) {
                s_helmLogMs = now;
                Log("PortSquad: waiting for our " + std::string(NameOf(id)) + " after the galaxy map: " + s_helmPkg + " " +
                    LevelStateName(EngineBridge::Get().StreamingLevelState(s_helmPkg)) + ", " + std::to_string(static_cast<int>((now - s_helmFreeMs) / 1000)) + " s");
            }
            continue;
        }
        if (!p) continue;
        ShowLevel(PackageOfPawn(p), (net.IsClient() ? std::string("our ") : PlayerName(s) + "'s ") + NameOf(id) + " stands in it", now);
    }
}

void PortSquad::RestoreLentSelectable() {
    APawn* p = m_lentUnselectable;
    m_lentUnselectable = nullptr;
    if (p && IsLivePawn(p) && !EngineBridge::Get().IsPendingKill(p)) PortGame::SetSelectable(p, true);
}

void PortSquad::EndBody(const char* why, bool keepUnselectable) {
    if (!m_body) return;
    EngineBridge& eb = EngineBridge::Get();
    if (IsLivePawn(m_body) && !eb.IsPendingKill(m_body)) {
        Parms::SetCollision sc{ m_bodyHadCollide ? 1u : 0u, m_bodyHadBlock ? 1u : 0u, 0u };
        eb.Call(m_body, "SetCollision", "Actor", &sc);
        if (keepUnselectable) m_lentUnselectable = m_body;
        else PortGame::SetSelectable(m_body, true);
        Parms::SetHidden hb{ 0u };
        eb.Call(m_body, "SetHidden", "Actor", &hb);
        SetPuppet(m_body, false);
        // v0.21.27 (me1-qa 001456: after Garrus -> Wrex, the released Garrus stood inside the host's Shepard copy in the medbay): a body
        // we let go goes back where it stood when we took it (not for the story's lend: the host's scene places it)
        if (m_bodyHasHome && !keepUnselectable) {
            Parms::SetLocation sl{ { m_bodyHomePos.X, m_bodyHomePos.Y, m_bodyHomePos.Z }, 0 };
            eb.Call(m_body, "SetLocation", "Actor", &sl);
            Parms::SetRotation sr{ { m_bodyHomeRot.Pitch, m_bodyHomeRot.Yaw, m_bodyHomeRot.Roll }, 0 };
            eb.Call(m_body, "SetRotation", "Actor", &sr);
            Log("PortSquad: " + eb.NameWithNumber(m_body) + " goes back to where it stood when we took it" + (sl.ReturnValue ? "" : " (SetLocation refused)"));
        }
    }
    m_bodyHasHome = false;
    if (m_bodyShepard && IsLivePawn(m_bodyShepard) && !eb.IsPendingKill(m_bodyShepard)) {
        Parms::SetHidden hs{ 0u };
        eb.Call(m_bodyShepard, "SetHidden", "Actor", &hs);
    }
    Log("PortSquad: our body " + eb.NameWithNumber(m_body) + " is back to its own AI (" + why + "); our Shepard shows");
    m_body = m_bodyShepard = nullptr;
    m_bodyShowsShepard = false;
}

void PortSquad::ResetRemote(uint8_t slot) {
    if (slot >= kMaxPlayers) return;
    m_remote[slot].Reset();
    m_remoteRecvMs[slot] = 0;
}

// Client: the host gave our squadmate back: its copy stops following the host's (AI on until we take control again).
void PortSquad::EndLentPuppet(const char* why) {
    const uint8_t me = NetManager::Get().MySlot();
    ResetRemote(me);
    m_nextPossessMs = 0;
    APawn* pawn = FindCompanion(m_claims[me]);
    if (pawn && pawn != m_possessed && IsPuppet(pawn)) {
        SetPuppet(pawn, false);
        Log(std::string("PortSquad: our ") + EngineBridge::Get().NameWithNumber(pawn) + " stops following the host's copy (" + why + ")");
    }
}

#if ME_GAME == 1
// v0.21.360 (ME3 v0.21.180, E4117-4: a played squadmate's level unloaded, the game destroyed it with the controller on it and crashed): a
// precaution. ME1's mission squadmates are spawned into the map's main level; one added from a streaming level (AddToParty) is handed back first
bool PortSquad::LevelLeaves(APawn* pawn) const {
    EngineBridge& eb = EngineBridge::Get();
    if (!pawn || !eb.WorldInfo() || !IsLivePawn(pawn)) return false;
    UObject* level = Field<UObject*>(pawn, Object_Outer);
    const auto& levels = Field<TArray<UObject*>>(eb.WorldInfo(), WorldInfo_StreamingLevels);
    if (!level || !levels.Data) return false;
    for (int i = 0; i < std::min(levels.Count, 1024); ++i) {
        UObject* s = levels.Data[i];
        if (!s || Field<UObject*>(s, LevelStreaming_LoadedLevel) != level) continue;
        const uint32_t both = LevelStreaming_bShouldBeLoaded | LevelStreaming_bShouldBeVisible;
        return (Field<uint32_t>(s, LevelStreaming_Flags) & both) != both;
    }
    return false;
}

// v0.21.381 (G7, G11): the game is about to give the player a new Shepard and destroy the old squad; what we play goes back first
void PortSquad::ReleaseForSquadSwap() {
    if (!m_possessed) return;
    Log("PortSquad: the game changes the squad; handing " + EngineBridge::Get().NameWithNumber(m_possessed) + " back first");
    Release("the game changes the squad");
    m_nextPossessMs = EngineBridge::NowMs() + 2000.0;
}

void PortSquad::ReleaseIfLevelLeaves() {
    if (!m_possessed || !NetManager::Get().IsClient() || !LevelLeaves(m_possessed)) return;
    Log("PortSquad: the level of " + EngineBridge::Get().NameWithNumber(m_possessed) + " is being unloaded; handing it back first");
    Release("its level is being unloaded");
    m_nextPossessMs = EngineBridge::NowMs() + 2000.0;
}
#endif

// v0.21.399 (ME1 E2124-1, RUNT2 000124: a client crash at MassEffect1.exe+0xc6367e): the AI our squadmate had, if it is still that object. The
// address alone isn't enough: the kept AI was freed and a level character's controller made there; the hand-back took it from its own pawn.
AController* PortSquad::CompanionAI() const {
    EngineBridge& eb = EngineBridge::Get();
    if (!m_companionAI || !eb.IsLiveAt(m_companionAI, m_companionAISlot) || eb.IsPendingKill(m_companionAI)) return nullptr;
    const FNameRaw name = Field<FNameRaw>(m_companionAI, Object_Name);
    if (eb.ClassOf(m_companionAI) != m_companionAIClass || memcmp(&name, &m_companionAIName, sizeof(name)) != 0) return nullptr;
    return m_companionAI;
}

void PortSquad::Release(const char* why) {
    EngineBridge& eb = EngineBridge::Get();
    APawn* comp = m_possessed;
    m_possessed = nullptr;
    if (!comp) return;
    // v0.19.21: in the squad before our Possess (in a mission, as before; a hub squadmate only joined it through our Possess)
    const bool wasInSquad = m_compWasInSquad;
    m_compWasInSquad = false;
    eb.SetMin1Health(comp, false);
    if (!m_compHadPickup) Field<uint32_t>(comp, Pawn_PickupFlags) &= ~Pawn_bCanPickupInventory;
    if (m_originalShepard && !IsLivePawn(m_originalShepard)) m_originalShepard = nullptr;
    // v0.21.33 (ME1, the 17 Nov G3): the game may name another pawn for our Shepard by now (ME1: the Mako's driver, or the Mako again
    // once the host drives on); the hand-back takes the current one
    if (m_originalShepard) m_originalShepard = PortGame::OwnShepard(m_originalShepard);
    if (m_originalShepard) {
        SetShepardMirror(nullptr);
        if (const PortGame::CastSupport* cs = PortGame::GetCastSupport(); cs && cs->releaseCopy) cs->releaseCopy(m_originalShepard);   // v0.20.16 (ME1)
        eb.PossessWithPlayerController(m_originalShepard);
    }
    AController* kept = CompanionAI();
    if (kept)
        if (APawn* its = Field<APawn*>(kept, Controller_Pawn); its && its != comp) {   // v0.21.399: it plays somebody else by now
            Log("PortSquad: the AI kept for " + eb.NameWithNumber(comp) + " (" + eb.NameWithNumber(kept) + ") plays " + (eb.IsLiveObject(its) ? eb.NameWithNumber(its) : std::string("another pawn")) + " now: left there");
            kept = nullptr;
        }
    if (kept) eb.PossessWithController(kept, comp);
    // v0.20.16b (ME1 000538): the squadmate's AI's Possess calls UnPossess on the squadmate's Controller field; when that still
    // named our PlayerController, it took Shepard from us (both links None, ME1 then stopped calling PlayerTick). Check and
    // possess Shepard again if it happened.
    if (m_originalShepard && eb.PC() && IsLivePawn(m_originalShepard)) {
        APawn* now = Field<APawn*>(eb.PC(), Controller_Pawn);
        if (now != m_originalShepard) {
            Log(std::string("PortSquad: our PlayerController lost ") + eb.NameWithNumber(m_originalShepard) + " while " + eb.NameWithNumber(comp) +
                " was handed back (it has " + (now ? eb.NameWithNumber(now) : std::string("no pawn")) + "); possessing it again");
            eb.PossessWithPlayerController(m_originalShepard);
        }
    }
    // v0.20.53 (ME1 QA's 000761, E72-1: Tali handed back for Gianna's talk kept no controller ("AI could not be switched off"), and
    // 23 s later BioSquadPlayer.ClearPathHistory read a member's None controller: MassEffect1.exe+0xc856f6, every time): a
    // squadmate never goes back without an AI. If its own controller is gone (or the field still names our PlayerController),
    // the field is cleared (so the new AI's Possess unpossesses nobody, v0.20.16b) and Pawn.SpawnDefaultController makes one.
    {
        AController* now = eb.ControllerOf(comp);
        if (!now || now == eb.PC() || !eb.IsLiveObject(now) || eb.IsPendingKill(now)) {
            if (now) Field<AController*>(comp, Pawn_Controller) = nullptr;
            eb.Call(comp, "SpawnDefaultController", "Pawn", nullptr);
            AController* made = eb.ControllerOf(comp);
            Log(std::string("PortSquad: ") + eb.NameWithNumber(comp) + " had no AI of its own at the hand-back (" +
                (m_companionAI ? (kept ? "its " + eb.NameWithNumber(kept) + " didn't take it" : std::string("its kept AI is gone"))
                               : std::string("none was kept")) + "); SpawnDefaultController -> " +
                (made && made != eb.PC() ? eb.NameWithNumber(made) : std::string("still none")));
        }
    }
    PortGame::AfterHandBack(comp);
    // ME2 drops a squadmate from the squad when the PlayerController lets it go (run 000096: Miranda never came back
    // after a lend); put it back so the squad, FindCompanion and the next possession see it.
    if (wasInSquad) {
        const std::vector<APawn*> after = PortGame::SquadMembers();
        if (std::find(after.begin(), after.end(), comp) == after.end()) {
            const int idx = PortGame::RejoinSquad(comp);
            Log(std::string("PortSquad: ") + eb.NameWithNumber(comp) + " left the squad at the hand-back; AddMember -> " + std::to_string(idx));
        }
    } else {
        const std::vector<APawn*> after = PortGame::SquadMembers();
        const bool still = std::find(after.begin(), after.end(), comp) != after.end();
        Log(std::string("PortSquad: ") + eb.NameWithNumber(comp) + " wasn't in the squad before we took it (a hub squadmate): " +
            (still ? "STILL in the squad after the hand-back" : "not re-added, out of the squad again"));
    }
    if (m_originalShepard) eb.SetViewTarget(m_originalShepard);
    Log(std::string("PortSquad: handed ") + eb.NameWithNumber(comp) + " back (" + why + ")");
    m_originalShepard = nullptr;
    m_companionAI = nullptr;
    m_status = std::string("Released your squadmate: ") + why;
}

// v0.20.57 (ME1 review O2): what a pawn holds and taking it, by the game's WeaponSupport (ME1: its quick slot), else by class.
namespace {
PortGame::WeaponSupport const*& WeaponSlot() { static PortGame::WeaponSupport const* s = nullptr; return s; }
std::string HeldWeapon(APawn* pawn) {
    const PortGame::WeaponSupport* ws = WeaponSlot();
    if (!pawn) return {};
    return ws && ws->held ? ws->held(pawn) : EngineBridge::Get().WeaponClassName(pawn);
}
bool TakeWeapon(APawn* pawn, const std::string& w) {
    const PortGame::WeaponSupport* ws = WeaponSlot();
    return ws && ws->take ? ws->take(pawn, w) : EngineBridge::Get().EquipWeaponByClass(pawn, w);
}
} // namespace
namespace PortGame {
const WeaponSupport* GetWeaponSupport() { return WeaponSlot(); }
void RegisterWeaponSupport(const WeaponSupport* support) { WeaponSlot() = support; }
static const CoverSupport*& CoverSlot() { static const CoverSupport* s = nullptr; return s; }
const CoverSupport* GetCoverSupport() { return CoverSlot(); }
void RegisterCoverSupport(const CoverSupport* support) { CoverSlot() = support; }
static const SpecialSupport*& SpecialSlot() { static const SpecialSupport* s = nullptr; return s; }   // v0.20.113 (ME1 D2)
const SpecialSupport* GetSpecialSupport() { return SpecialSlot(); }
void RegisterSpecialSupport(const SpecialSupport* support) { SpecialSlot() = support; }
}

// Client: the weapon our squadmate holds goes to the host when it changes. Host: its copy of each client's squadmate holds
// that weapon too (checked once a second; switching takes a moment).
void PortSquad::WeaponTick(double now) {
    EngineBridge& eb = EngineBridge::Get();
    NetManager& net = NetManager::Get();
    if (net.IsClient()) {
        // v0.19.144 (ME2 QA 001062: after a release and re-claim of the same squadmate, its first weapon equal to the one sent
        // before the release never went to the host, whose copy had changed since): nothing is "sent" while we play no squadmate
        if (!m_possessed) { m_sentWeapon.clear(); m_sentWeaponPawn = nullptr; }
        if (m_possessed && now - m_lastWeaponCheckMs >= 250.0) {
            m_lastWeaponCheckMs = now;
            const std::string w = HeldWeapon(m_possessed);
            if (!w.empty() && (w != m_sentWeapon || m_possessed != m_sentWeaponPawn)) {
                m_sentWeapon = w;
                m_sentWeaponPawn = m_possessed;
                CompanionWeaponPacket p{};
                p.playerIndex = net.MySlot();
                CopyToField(p.weaponClass, w);
                net.SendToHost(CH_COMBAT, p, true);
            }
        }
        // v0.19.10 (item 9): our Shepard while it mirrors the host's holds the host's weapon (never the Shepard we walk
        // ourselves), the other players' squadmates theirs.
        if (m_mirror) ApplyRemoteWeapon(0, m_mirror, now);
        for (uint8_t s = 1; s < kMaxPlayers; ++s)
            if (s != net.MySlot()) ApplyRemoteWeapon(s, FindCompanion(m_claims[s]), now);
        return;
    }
    // v0.19.10 (item 9): our Shepard's weapon to the clients when it changes, and everyone's every 5 s (late joiners).
    // ME2 by class name; ME1 since v0.20.57 by its WeaponSupport (every ME1 ranged weapon is a BioWeaponRanged).
    if ((GameInfo::kGameId == 2 || WeaponSlot()) && now - m_lastWeaponCheckMs >= 250.0) {
        m_lastWeaponCheckMs = now;
        APawn* shep = eb.PlayerPawn();
        const std::string w = HeldWeapon(shep);
        const bool resend = now - m_weaponResendMs > 5000.0;
        if (!w.empty() && (w != m_sentWeapon || shep != m_sentWeaponPawn || resend)) {
            if (w != m_sentWeapon) Log("PortSquad: our Shepard holds " + w + "; sent to the clients");
            m_sentWeapon = w;
            m_sentWeaponPawn = shep;
            CompanionWeaponPacket p{};
            p.playerIndex = 0;
            CopyToField(p.weaponClass, w);
            net.Broadcast(CH_COMBAT, p, true);
        }
        if (resend) {
            m_weaponResendMs = now;
            for (uint8_t s = 1; s < kMaxPlayers; ++s) {
                if (m_remoteWeapon[s].empty() || !net.IsSlotReady(s)) continue;
                CompanionWeaponPacket p{};
                p.playerIndex = s;
                CopyToField(p.weaponClass, m_remoteWeapon[s]);
                net.Broadcast(CH_COMBAT, p, true, s);
            }
        }
    }
    for (uint8_t s = 1; s < kMaxPlayers; ++s) ApplyRemoteWeapon(s, FindCompanion(m_claims[s]), now);
}

// Our copy of another player's pawn holds the weapon that player's game says (checked once a second; switching takes a
// moment). Nothing if the pawn's inventory has no such weapon (logged once).
#if ME_GAME == 2
// v0.21.223 (me2-qa 003947: Shepard's copy held the rifle on the shuttle's bench, the host's Shepard had empty hands): the game takes a
// pawn's weapon away for a scene, and the weapon sync gave it back 0.1 s later. Empty hands in a matinee stay empty until it is over
static bool EmptyHandsInScene(APawn* pawn, const std::string& held) {
    EngineBridge& eb = EngineBridge::Get();
    if (!held.empty() || !eb.IsA(pawn, "BioPawn")) return false;
    UObject* b = Field<UObject*>(pawn, BioPawn_Behavior);
    return b && eb.IsLiveObject(b) && eb.IsA(b, "BioPawnBehavior") && (Field<uint32_t>(b, PawnBehavior_Flags33C) & 4) != 0;
}
#endif
void PortSquad::ApplyRemoteWeapon(uint8_t slot, APawn* pawn, double now) {
    EngineBridge& eb = EngineBridge::Get();
    if (slot >= kMaxPlayers || m_remoteWeapon[slot].empty() || now - m_weaponAppliedMs[slot] < 1000.0) return;
    // v0.19.22 (docs/LE2/WORKLIST_2026-10-31 item 6): a weapon reported for the squadmate that player had before isn't
    // for the new one (Exp1Lvl5: Liara got the shotgun of the claim before); the player's game sends the new one
    if (m_remoteWeaponFor[slot] != m_claims[slot]) { m_remoteWeapon[slot].clear(); return; }
    m_weaponAppliedMs[slot] = now;
    if (!pawn || !eb.IsLiveObject(pawn) || eb.IsPendingKill(pawn) || HeldWeapon(pawn) == m_remoteWeapon[slot]) {
        m_weaponMisses[slot] = 0;
        return;
    }
#if ME_GAME == 2
    if (EmptyHandsInScene(pawn, HeldWeapon(pawn))) {
        static int s_sceneLogs = 0;
        static APawn* s_sceneLast[kMaxPlayers] = {};
        if (s_sceneLast[slot] != pawn && s_sceneLogs++ < 20)
            Log("PortSquad: " + eb.NameWithNumber(pawn) + " has empty hands in a scene: its weapon waits until the scene is over");
        s_sceneLast[slot] = pawn;
        m_weaponMisses[slot] = 0;
        return;
    }
#endif
    if (TakeWeapon(pawn, m_remoteWeapon[slot])) {
        m_weaponMisses[slot] = 0;
        if (m_weaponLogs++ < 40) Log("PortSquad: " + eb.NameWithNumber(pawn) + " switched to " + m_remoteWeapon[slot] + " (" + (slot == 0 ? std::string("the host's Shepard") : PlayerName(slot)) + ")");
    } else if (m_weaponMisses[slot] < 255 && ++m_weaponMisses[slot] >= 3 && !m_warnedWeapon[slot]) {
        // v0.19.24 (000475): a pawn just possessed or handed back has its inventory rebuilt over a moment (our Shepard 200 ms
        // after a hand-back had no weapons yet); only three misses in a row, a second apart, are worth a line
        m_warnedWeapon[slot] = true;
        Log("PortSquad: " + eb.NameWithNumber(pawn) + " has no " + m_remoteWeapon[slot] + " in its inventory here (3 tries, 1 s apart)");
    }
}

// ---------------------------------------------------------------------------------------------------------------
// Transforms
// ---------------------------------------------------------------------------------------------------------------
void PortSquad::SendLocalTransform(double now) {
    if (now - m_lastSendMs < 33.0) return;   // ~30 Hz
    EngineBridge& eb = EngineBridge::Get();
    NetManager& net = NetManager::Get();
    const bool host = net.IsHost();
    // v0.20.5 (ME1 WORKLIST_2026-10-29 items 1-2): in ME1's hubs a client sends its Shepard even without a body here (its
    // squadmate's copy on the host follows it, and the host knows who is near its talks)
    const bool hubShepard = PortGame::HubBodyMode() && !eb.InMission();
    APawn* pawn = host ? eb.PlayerPawn() : (m_possessed ? m_possessed : ((m_body || hubShepard) ? eb.PlayerPawn() : nullptr));
    // v0.19.177 (ME2 stage 2): a client driving its own vehicle sends the vehicle, flagged, for the host's copy of it
    const PortGame::RemoteVehicleSupport* rv = PortGame::GetRemoteVehicleSupport();
    const bool ownVehicle = !host && rv && rv->sample && eb.PlayerPawn() && PortGame::IsOwnVehicle(eb.PlayerPawn());
    if (ownVehicle) pawn = eb.PlayerPawn();
    // v0.21.283 (ME1, me1-qa 003429/003434: on the host's screen our Kaidan, BioPawn_9, stood inside the host's Shepard through
    // Kirrahe's talk): in a scene our Shepard shows here on the talk's stage, where the host's stands, and our body hides where it was;
    // the host's copy of our body follows what we send, so in that scene we send the body's own spot
    if (!host && !ownVehicle && !m_possessed && m_body && m_bodyShowsShepard && IsLivePawn(m_body)) pawn = m_body;
    if (!pawn) return;
    // v0.20.82 (ME1 QA's 000957): a client sends only on the host's map. At the main menu InMission() is false, so ME1's
    // hub-Shepard rule sent our menu pawn, and the host took the claimed Garrus's AI away for it mid-fight.
    if (!host && (!eb.WorldSettled() || !PortWorld::Get().SameMapAsHost())) return;
    // v0.21.166 (me2-qa 003391/003398: the host's first samples from a new map came ~8 s before its map announce, and a client still on
    // the old map put its squadmate on those coordinates: it fell out of the level, again and again): the host sends only once this
    // world's map has gone out
    if (host && !PortWorld::Get().HostAnnouncedThisWorld()) return;
    m_lastSendMs = now;
    PawnTransformPacket p{};
    p.playerIndex = net.MySlot();
    p.sequence = ++m_seq;
    p.senderTimeMs = static_cast<uint32_t>(static_cast<uint64_t>(now));
    const FVector l = eb.Location(pawn), v = eb.Velocity(pawn);
    const FRotator r = eb.Rotation(pawn);
    p.posX = l.X; p.posY = l.Y; p.posZ = l.Z;
    p.velX = v.X; p.velY = v.Y; p.velZ = v.Z;
    p.pitch = r.Pitch; p.yaw = r.Yaw; p.roll = r.Roll;
    if (UObject* pc = eb.PC()) {
        const FRotator aim = Field<FRotator>(pc, Actor_Rotation);
        p.aimPitch = aim.Pitch; p.aimYaw = aim.Yaw;
    }
    if (ownVehicle) p.movementFlags = MovementFlags::OwnVehicle;   // v0.19.177: no pawn flags for a vehicle
    else {
        if (eb.IsDownOrDead(pawn)) p.movementFlags |= MovementFlags::Downed;
        if (const PortGame::CoverSupport* cs = PortGame::GetCoverSupport(); cs && cs->flags) p.movementFlags |= cs->flags(pawn);   // v0.20.63 (O3)
#if ME_GAME == 2
        if (host && eb.IsA(pawn, "Vehicle")) p.movementFlags |= MovementFlags::HostVehicle;   // v0.21.74 (protocol 518)
#endif
    }
    if (host) net.Broadcast(CH_TRANSFORM, p, false);
    else net.SendToHost(CH_TRANSFORM, p, false);
}

void PortSquad::HandleTransform(uint8_t fromSlot, const PawnTransformPacket& in) {
    PawnTransformPacket p = in;
    NetManager& net = NetManager::Get();
    if (net.IsHost()) {
        if (fromSlot == 0 || fromSlot >= kMaxPlayers) return;
        p.playerIndex = fromSlot;                          // never trust the slot in the packet
        net.Broadcast(CH_TRANSFORM, p, false, fromSlot);   // relay to the other clients
    } else if (p.playerIndex >= kMaxPlayers || (p.playerIndex == net.MySlot() && !PortBorrow::Get().MineLent())) {
        return;   // our own slot comes back only from the host's story (PortBorrow)
    }
    TransformSample s;
    s.sequence = p.sequence;
    s.senderTimeMs = p.senderTimeMs;
    s.pos[0] = p.posX; s.pos[1] = p.posY; s.pos[2] = p.posZ;
    s.vel[0] = p.velX; s.vel[1] = p.velY; s.vel[2] = p.velZ;
    s.pitch = p.pitch; s.yaw = p.yaw; s.roll = p.roll;
    s.aimPitch = p.aimPitch; s.aimYaw = p.aimYaw;
    s.flags = p.movementFlags;
    for (float f : s.pos) if (!std::isfinite(f) || std::fabs(f) > 1e7f) return;
    for (float f : s.vel) if (!std::isfinite(f) || std::fabs(f) > 1e6f) return;
#if ME_GAME != 3
    // v0.21.379 (E4398-1, me1-qa 004398): a scene that moves a pawn in one step gives it that step as a velocity (96331 units/s as Virmire's bomb scene
    // parked the host's Shepard). Followed past the newest message it put our copy of him 19266 units further, into the salarian camp's streaming
    // triggers, and our levels went. No character or vehicle is this fast: it is a jump, and he stands where it ended
    // ME2 v0.21.276: characters only, its taxi chase runs at up to 15010 units/s
    const bool mayBeFast = ME_GAME == 2 && (p.movementFlags & (MovementFlags::HostVehicle | MovementFlags::OwnVehicle));
    constexpr float kJumpSpeed = 8000.0f;
    if (const float speed = FVector(s.vel[0], s.vel[1], s.vel[2]).Size(); speed > kJumpSpeed && !mayBeFast) {
        s.vel[0] = s.vel[1] = s.vel[2] = 0.0f;
        static int s_jumpLogs = 0;
        if (s_jumpLogs < 40 && ++s_jumpLogs)
            Log("PortSquad: Player " + std::to_string(p.playerIndex + 1) + "'s character jumped (" + std::to_string(static_cast<int>(speed)) + " units/s) to (" +
                std::to_string(static_cast<int>(s.pos[0])) + ", " + std::to_string(static_cast<int>(s.pos[1])) + ", " + std::to_string(static_cast<int>(s.pos[2])) + "): taken as standing there");
    }
#endif
    if (p.movementFlags & MovementFlags::OwnVehicle) {   // v0.19.177: a player's own vehicle, not its squadmate
        if (const PortGame::RemoteVehicleSupport* rv = PortGame::GetRemoteVehicleSupport(); rv && rv->sample) rv->sample(p.playerIndex, p);
        return;
    }
    // ME2 v0.21.74 (me2-qa 002116/002323: our copy of the host's Hammerhead slid onto its Shepard as it got out): the host in or out of
    // its vehicle is another body, so nothing is interpolated between the two
    if (const TransformSample* last = m_remote[p.playerIndex].Newest();
        last && ((last->flags ^ s.flags) & MovementFlags::HostVehicle) && static_cast<int32_t>(s.sequence - last->sequence) > 0)
        m_remote[p.playerIndex].Reset();
    if (m_remote[p.playerIndex].Push(s, EngineBridge::NowMs())) m_remoteRecvMs[p.playerIndex] = EngineBridge::NowMs();
}

void PortSquad::ApplyRemoteTransforms(double now) {
    EngineBridge& eb = EngineBridge::Get();
    NetManager& net = NetManager::Get();
    const uint8_t me = net.MySlot();
    // v0.21.163 (ME2 me2-qa 003384: the host opened the prologue while we stayed on ShipWreck; our copy of its Shepard took the
    // prologue's coordinates, a deadly spot here, and our Shepard died there 214 times after the claim's hand-back): a client on
    // another map than the host's puts no transforms of the host's world on its pawns
    if (net.IsClient() && !PortWorld::Get().HostMap().empty() && !PortWorld::Get().SameMapAsHost()) {   // v0.21.164 (me1-code): only a known other map
        if (!m_otherMapLogged) {
            m_otherMapLogged = true;
            // v0.21.165 (me2-qa 003391: the host's announce came ~8 s after its first samples from the new map, so our copy of its Shepard
            // already stood on the new map's coordinates here and died at the claim's hand-back): our copy of the host's Shepard goes
            // beside the squadmate we play, on this map
            std::string moved;
            APawn* shep = LocalShepard();
            if (shep && m_possessed && shep != m_possessed && eb.IsLiveObject(shep) && eb.IsLiveObject(m_possessed) && !eb.IsA(shep, "Vehicle")) {
                const FVector at = eb.Location(m_possessed);
                Parms::SetLocation sl{ { at.X + 120.0f, at.Y, at.Z + 20.0f }, 0 };
                moved = eb.Call(shep, "SetLocation", "Actor", &sl) ? "; our copy of its Shepard put beside " + eb.NameWithNumber(m_possessed) : "; our copy of its Shepard could NOT be moved here";
            }
            Log("PortSquad: the host is on another map: its transforms wait until we are on its map" + moved);
        }
        return;
    }
    m_otherMapLogged = false;
    for (uint8_t slot = 0; slot < kMaxPlayers; ++slot) {
        // Client: our own slot only while the host's story has our squadmate (its copy follows the host's, PortBorrow).
        if ((slot == me && !(net.IsClient() && PortBorrow::Get().MineLent())) || m_remote[slot].Empty()) continue;
        APawn* pawn = nullptr;
        if (slot == 0) {
            // Client: our Shepard mirrors the host's only while we control a squadmate or watch the host.
            if (!m_possessed && !m_watching) continue;
            pawn = LocalShepard();
            if (!pawn) continue;
            if (PortGame::IsOwnVehicle(pawn)) {   // v0.19.160 (ME2 QA 001219): our own vehicle isn't the host's Shepard
                if (m_mirror == pawn) Log("PortSquad: " + eb.NameWithNumber(pawn) + " is our own vehicle: it doesn't mirror the host's Shepard");
                // v0.19.161: our copy of the host's vehicle follows the host's transforms instead (the host sends its vehicle)
                pawn = PortGame::HostVehicleCopy();
                if (!pawn || PortGame::IsOwnVehicle(pawn)) { SetShepardMirror(nullptr); continue; }
                SetShepardMirror(pawn);
                continue;   // ME2 v0.21.74: HammerLE2's HoldHostCopy moves it (two movers: this one ignored its hold)
            }
            SetShepardMirror(pawn);
#if ME_GAME == 2
            // v0.21.214 (003896): our own scene runs ahead of the host's and moves our copy of the host's Shepard itself
            if (net.IsClient() && Field<uint8_t>(pawn, Actor_Physics) == Physics_Interpolating &&
                (PortScenes::Get().OurSceneLeads(nullptr, nullptr) || PortScenes::Get().OurSceneApart())) continue;   // v0.21.273: or behind
#endif
#if ME_GAME == 1
            // v0.21.59 (me1-qa 001576): our scene's player group plays on our copy of the host's Shepard now (EngineBridgeGame's
            // player group swap); while that matinee moves it, the host's transforms wait
            // v0.21.346 (E4014-1, me1-qa 004014/004019: Saren's death scene played here in mode Default): whatever the mode, while a cutscene of ours plays
            if (net.IsClient() && Field<uint8_t>(pawn, Actor_Physics) == Physics_Interpolating && !PortScenes::Get().LateSceneDrives(now) &&
                (PortGame::IsCinematicMode(eb.CurrentGameMode()) || PortScenes::Get().OurCinematicPlaying(nullptr))) continue;
            // v0.21.224 (DownPoseLE1): while our copy of the downed host's Shepard lies in its ragdoll, the host's transforms wait
            if (DownPoseLE1::HoldsTransforms(pawn)) continue;
            // v0.21.254 (me1-qa 003110): our copy of the host's Mako, still our PC's pawn after the host got out, took the host's walking
            // Shepard samples until our exit and ended on the host's Shepard (our camera in its hull)
            if (FallGuardLE1::HoldsHostSamples(pawn)) continue;
#endif
        } else {
            pawn = FindCompanion(m_claims[slot]);
            if (!pawn || pawn == m_possessed) continue;
            if (net.IsHost() && eb.IsDownOrDead(pawn)) continue;      // a downed squadmate lies where it fell
            if (net.IsHost() && m_hostSpecialMode && !PortGame::OnFootInSpecial(slot)) continue;   // our AI drives it during the special section (v0.21.41: unless its player is on foot)
            if (net.IsHost() && PortBorrow::Get().IsLent(slot)) continue;   // the story drives it (its AI is on)
            // Host: during our cutscene or conversation the scene animates the squadmate; moving it to its player's spot
            // every frame froze it (ME3 stage 3 run 2).
            if (net.IsHost() && PortGame::IsCinematicMode(eb.CurrentGameMode())) continue;
            // v0.19.9 (WORKLIST_2026-10-26d D1): a client watching the host's hub talk with our lent squadmate plays that talk
            // here too; its scene places and animates the squadmate, as on the host
            // v0.21.57 (ME1, me1-qa 001557/001568: the Eden Ashley intro's copy here took our lent Kaidan, and he sat at (0, 0, 0)
            // with the scene's anim stopped while the host's transforms were put on him every frame): in a mission too, our own scene
            // places and animates our lent squadmate (ME1 only for now; ME2 as before)
            bool sceneHere = PortGame::IsCinematicMode(eb.CurrentGameMode()) || PortGame::IsConversationMode(eb.CurrentGameMode());
#if ME_GAME == 1
            const bool sceneRule = true;
            // v0.21.346 (E4014-1): lent before our own copy of the scene began, she was still driven in mode Default while our matinee moved her
            // (its start gives her a new anim tree). Probe latescene drives her on purpose, as before this
            if (slot == me && net.IsClient()) {
                if (PortScenes::Get().LateSceneDrives(now)) sceneHere = false;
                else if (!sceneHere && Field<uint8_t>(pawn, Actor_Physics) == Physics_Interpolating) sceneHere = PortScenes::Get().OurCinematicPlaying(nullptr);
            }
#else
            const bool sceneRule = !eb.InMission();
#endif
            if (slot == me && net.IsClient() && sceneRule && sceneHere) {
                if (eb.InMission() && !m_lentSceneLogged) { m_lentSceneLogged = true; Log("PortSquad: our lent " + eb.NameWithNumber(pawn) + " is in a scene of ours: our scene moves it, not the host's transforms"); }
#if ME_GAME == 2
                // v0.21.310 (000228: Jacob spoke in the debriefing from his old spot, an empty wall in the picture): the host's story puts him in the
                // room before the talk, the talk itself doesn't. Until he is there he goes by the host's; once there, the talk has him
                const TransformSample* at = m_remote[slot].Newest();
                const bool place = PortScenes::Get().DebriefHereLE2() && at && !(at->flags & MovementFlags::HostVehicle) && Field<uint8_t>(pawn, Actor_Physics) != Physics_Interpolating &&
                    std::fabs(at->pos[0]) + std::fabs(at->pos[1]) + std::fabs(at->pos[2]) > 1.0f && (FVector(at->pos[0], at->pos[1], at->pos[2]) - eb.Location(pawn)).Size() > 100.0f;
                static double s_placeLogMs = -1e9;
                if (place && now - s_placeLogMs > 5000.0) { s_placeLogMs = now; Log("PortSquad: the debriefing: our lent " + eb.NameWithNumber(pawn) + " goes to the host's place for it"); }
                // v0.21.311 (E231-1, 000231 and 000232: 67 units off, half behind Shepard, his close-up beside him): the engine's collision check may put
                // him on a free spot nearby, and within 100 units he was left alone: then onto the exact spot without that check, four times at most
                static double s_exactMs = -1e9;
                static int s_exact = 0;
                if (place) s_exact = 0;
                else if (PortScenes::Get().DebriefHereLE2() && at && !(at->flags & MovementFlags::HostVehicle) && Field<uint8_t>(pawn, Actor_Physics) != Physics_Interpolating &&
                         std::fabs(at->pos[0]) + std::fabs(at->pos[1]) + std::fabs(at->pos[2]) > 1.0f && s_exact < 4 && now - s_exactMs > 500.0) {
                    const FVector was = eb.Location(pawn), want(at->pos[0], at->pos[1], at->pos[2]);
                    // v0.21.314 (000251): he stood right already and was never turned
                    const int off = static_cast<int16_t>(static_cast<uint16_t>(at->yaw - eb.Rotation(pawn).Yaw));
                    if ((want - was).Size() > 50.0f || off > 1500 || off < -1500) {
                        s_exactMs = now; ++s_exact;
                        JokerWatchLE2::PutThere(pawn, want.X, want.Y, want.Z);   // nothing within 50 units
                        const int yawWas = eb.Rotation(pawn).Yaw & 0xFFFF;   // v0.21.312 (E234-1, 000234: about 30 degrees off, he looked past the camera)
                        // v0.21.315 (000264: back at 43644 within 0.5 s each time): the yaw his own physics turns him to is the host's too
                        const std::string wanted = JokerWatchLE2::FaceThere(pawn, at->yaw);
                        Parms::SetRotation turn{ { 0, at->yaw, 0 }, 0 };
                        eb.Call(pawn, "SetRotation", "Actor", &turn);
                        Log("PortSquad: the debriefing: " + wanted + "; his yaw " + std::to_string(yawWas) + ", the host's " + std::to_string(at->yaw & 0xFFFF) + ", now " + std::to_string(eb.Rotation(pawn).Yaw & 0xFFFF));
                        const FVector is = eb.Location(pawn);
                        Log("PortSquad: the debriefing: " + eb.NameWithNumber(pawn) + " stood " + std::to_string(static_cast<int>((want - was).Size())) + " units from the host's place, " +
                            std::to_string(static_cast<int>((want - is).Size())) + " now (" + std::to_string(s_exact) + ")");
                    }
                }
                if (!place)
#endif
                continue;
            }
#if ME_GAME == 2
            if (net.IsClient() && Field<uint8_t>(pawn, Actor_Physics) == Physics_Interpolating &&
                ((slot == me && PortScenes::Get().OurSceneLeads(nullptr, nullptr)) || PortScenes::Get().OurSceneApart())) continue;   // v0.21.214; .273: any player's
#endif
            if (slot == me) m_lentSceneLogged = false;
            if (net.IsHost() && PortGame::HubBodyMode() && !eb.InMission()) StationTick(pawn, now);   // v0.20.35 (F2)
            // v0.20.82 (ME1 QA's 000957: a joiner held at the main menu by CantSaveHere claimed Garrus, and the host's Garrus lost
            // his AI mid-fight to a player with no world): the host makes a claimed squadmate its player's puppet only once that
            // player's transforms come in, and gives its AI back when they stop for 10 s (a trip to the menu, a load)
            if (net.IsHost() && !HostPlayerLive(slot, now, pawn)) continue;   // v0.20.82/83: HostTick gave it its AI back
            SetPuppet(pawn, true);
        }
        TransformSample s;
        // ME1 v0.21.353 (E4053-1, me1-qa 004064: the client lost Saren's talk on Virmire): as a scene ends the host's Shepard goes from the
        // scene's (0, 0, 0) back to the arena, 94000 units off; blended over 0.1 s our copy touched BioTriggerStream_149 and _141 on the way. We
        // play that copy while our squadmate is lent, so our streaming followed it: 4.4 s of loading, and the level with the talk was let go
#if ME_GAME == 2
        // ME2 v0.21.276 (me2-qa 004395: the host's Garrus was put at 48 and 97 % of the way from the client's scene's (0, 0, 0) to his spot)
        const TransformSample* newest = m_remote[slot].Newest();
        const float snap = newest && !(newest->flags & MovementFlags::HostVehicle) ? 1000.0f : 0.0f;
#else
        const float snap = ME_GAME == 1 && slot == 0 && net.IsClient() ? 3000.0f : 0.0f;
#endif
        if (!m_remote[slot].Sample(now, s, snap)) continue;
        if (slot != 0 && net.IsHost()) {
            APawn* shep = eb.PlayerPawn();
            const FVector want(s.pos[0], s.pos[1], s.pos[2]);
            // v0.21.44 (ME1 QA 001516: the Mako drove away from the player on foot, and its position was ignored): not for a player on
            // foot by choice during our special section (our Shepard is the vehicle then)
            if (shep && !PortGame::OnFootInSpecial(slot) && (want - eb.Location(shep)).Size() > kMaxRemoteCompanionDistance) {
                if (!m_warnedFar[slot]) {
                    m_warnedFar[slot] = true;
                    Log("PortSquad: ignoring Player " + std::to_string(slot + 1) + "'s position far from Shepard (its world not ready?)");
                }
                continue;
            }
            m_warnedFar[slot] = false;
        }
        PortGame::SetPuppetAimPitch(true, s.aimPitch);   // v0.21.133 (ME1 K2): the sender's view pitch for the copy's aim
        eb.ApplyPuppetTransform(pawn, FVector(s.pos[0], s.pos[1], s.pos[2]), FRotator(s.pitch, s.yaw, s.roll),
                                FVector(s.vel[0], s.vel[1], s.vel[2]));
        PortGame::SetPuppetAimPitch(false, 0);
        if (const PortGame::CoverSupport* cs = PortGame::GetCoverSupport(); cs && cs->apply) cs->apply(pawn, s.flags);   // v0.20.63 (O3)
    }
}

// ---------------------------------------------------------------------------------------------------------------
// Claims and roster
// ---------------------------------------------------------------------------------------------------------------
void PortSquad::RequestClaim(uint8_t id) {
    NetManager& net = NetManager::Get();
    if (!net.IsClient() || !net.IsHandshaken()) return;
    SelectSquadmateRequestPacket p{};
    p.requestedSquadmate = Wire(id);
    net.SendToHost(CH_LOBBY, p, true);
}

void PortSquad::HandleClaimRequest(uint8_t fromSlot, const SelectSquadmateRequestPacket& p) {
    if (!NetManager::Get().IsHost() || fromSlot == 0 || fromSlot >= kMaxPlayers) return;
    const uint8_t want = static_cast<uint8_t>(p.requestedSquadmate);
    SelectSquadmateResponsePacket resp{};
    resp.playerIndex = fromSlot;
    resp.assignedSquadmate = p.requestedSquadmate;
    if (want == 0) {
        if (APawn* c = FindCompanion(m_claims[fromSlot])) SetPuppet(c, false);
        m_claims[fromSlot] = 0;
        resp.success = 1;
    } else if (!PortGame::Info(want)) {
        CopyToField(resp.reason, "Unknown squadmate.");
    } else {
        if (std::find(m_available.begin(), m_available.end(), want) == m_available.end()) RefreshAvailable();
        if (std::find(m_available.begin(), m_available.end(), want) == m_available.end()) {
            CopyToField(resp.reason, m_hostInMission ? "Not in the host's squad here." : "The host has no squad here.");
        } else {
            bool taken = false;
            for (uint8_t s = 1; s < kMaxPlayers; ++s) if (s != fromSlot && m_claims[s] == want) taken = true;
            if (taken) CopyToField(resp.reason, "Already claimed by another player.");
            else {
                if (m_claims[fromSlot] != want) if (APawn* old = FindCompanion(m_claims[fromSlot])) SetPuppet(old, false);
                m_claims[fromSlot] = want;
                resp.success = 1;
            }
        }
    }
    NetManager::Get().SendToSlot(fromSlot, CH_LOBBY, resp, true);
    m_rosterDirty = true;
    Log("PortSquad: Player " + std::to_string(fromSlot + 1) + " claim " + (want ? NameOf(want) : "release") +
        (resp.success ? " accepted" : " rejected: " + SafeString(resp.reason)));
}

void PortSquad::HandleClaimResponse(const SelectSquadmateResponsePacket& p) {
    if (p.playerIndex != NetManager::Get().MySlot()) return;
    const uint8_t id = FromWire(p.assignedSquadmate);
    if (p.success) {
        m_claims[p.playerIndex] = id;
        // v0.20.13 (ME1 000510: "Claimed Garrus. Taking control..." stayed up after Garrus was possessed; the roster had
        // started the possession before this answer came): a squadmate we already control keeps the "Controlling" line.
        if (id && m_possessed && FindCompanion(id) == m_possessed && !m_status.empty()) { GameState::Get().SetStatus(m_status); return; }
        GameState::Get().SetStatus(id ? std::string("Claimed ") + NameOf(id) + (m_hostInMission ? ". Taking control..." : ". You take control when the squad is here.")
                                      : std::string("Released your squadmate."));
    } else {
        GameState::Get().SetStatus("Claim rejected: " + SafeString(p.reason));
    }
}

void PortSquad::BroadcastRoster() {
    NetManager& net = NetManager::Get();
    SquadRosterResponsePacket p{};
    p.inMission = m_hostInMission ? (m_hostSoloSquad ? 3 : 1) : 0;   // v0.21.282: bit 0x2 = the host's squad is Shepard alone (ME1)
    p.availableSquadCount = static_cast<uint8_t>(std::min<size_t>(m_available.size(), 8));
    for (uint8_t i = 0; i < p.availableSquadCount; ++i) p.availableSquad[i] = Wire(m_available[i]);
    for (uint8_t s = 0; s < kMaxPlayers; ++s) {
        p.claimedByPlayer[s] = Wire(m_claims[s]);
        p.slotConnected[s] = net.IsSlotReady(s) ? 1 : 0;
        if (p.slotConnected[s]) CopyToField(p.playerNames[s], net.SlotName(s));
    }
    const int d = PortGame::Difficulty();
    p.hostDifficulty = d >= 0 ? static_cast<uint8_t>(d) : 0xFF;
    p.hostSpecialMode = m_hostSpecialMode ? m_hostSpecialMode : m_hostJoker ? kHostPlaysJoker : 0;
    if (m_hostInMission) CopyToField(p.currentMissionMap, EngineBridge::Get().MapName());
    net.Broadcast(CH_LOBBY, p, true);
}

void PortSquad::HandleRoster(const SquadRosterResponsePacket& p) {
    if (!NetManager::Get().IsClient()) return;
    m_rosterRecvMs = EngineBridge::NowMs();
    m_hostInMission = (p.inMission & 1) != 0;
    const bool solo = (p.inMission & 2) != 0;   // v0.21.282
    if (solo && !m_hostSoloSquad) m_hostSoloSinceMs = m_rosterRecvMs;
    m_hostSoloSquad = solo;
    const uint8_t special = PortGame::SpecialSectionName(p.hostSpecialMode) ? p.hostSpecialMode : 0;
    if ((p.hostSpecialMode == kHostPlaysJoker) != m_hostJoker) {
        m_hostJoker = !m_hostJoker;
        Log(m_hostJoker ? "PortSquad: the host plays Joker now (the attack on the Normandy); we stay here" : "PortSquad: the host's Joker section is over");
    }
    if (special != m_hostSpecialMode)
        Log(special ? std::string("PortSquad: the host entered ") + PortGame::SpecialSectionName(special) + "; watching the host"
                    : std::string("PortSquad: the host's special section ended"));
    if (m_hostSpecialMode && !special) m_specialEndMs = EngineBridge::NowMs();   // v0.21.278
    m_hostSpecialMode = special;
    m_available.clear();
    for (uint8_t i = 0; i < p.availableSquadCount && i < 8; ++i) if (const uint8_t id = FromWire(p.availableSquad[i])) m_available.push_back(id);
    if (!m_available.empty()) m_rosterSquadEpoch = EngineBridge::Get().WorldEpoch();   // v0.21.125 (host body)
    for (uint8_t s = 0; s < kMaxPlayers; ++s) {
        m_claims[s] = FromWire(p.claimedByPlayer[s]);
        m_online[s] = p.slotConnected[s] != 0;
        m_names[s] = m_online[s] ? SafeString(p.playerNames[s]) : std::string();
    }
}

// ---------------------------------------------------------------------------------------------------------------
// Vitals (the host's numbers for every player's pawn)
// ---------------------------------------------------------------------------------------------------------------
void PortSquad::BroadcastVitals() {
    EngineBridge& eb = EngineBridge::Get();
    NetManager& net = NetManager::Get();
    PlayerVitalsPacket p{};
    for (uint8_t s = 0; s < kMaxPlayers; ++s) {
        if (s != 0 && (!m_claims[s] || !net.IsSlotReady(s))) continue;
        APawn* pawn = PawnForSlot(s);
        // v0.21.243 (ME1): while the host drives, its player pawn is the vehicle (no pawn health): Shepard's numbers are its driver's
        if (s == 0 && pawn)
            if (const PortGame::SpecialSupport* sp = PortGame::GetSpecialSupport(); sp && sp->vitalsPawn)
                if (APawn* v = sp->vitalsPawn(pawn)) pawn = v;
        if (!pawn) continue;
        PlayerVitalsEntry& e = p.entries[p.count++];
        e.playerIndex = s;
        e.health = eb.GetHealth(pawn);
        e.healthMax = eb.GetMaxHealth(pawn);
        e.shields = eb.GetShields(pawn);
        e.shieldsMax = eb.GetMaxShields(pawn);
        e.downed = eb.IsDownOrDead(pawn) ? 1 : 0;
        if (s == 0 && PortRevive::Get().HostDowned()) e.downed = 1;   // R5: held at 1 health by the co-op revive
#if ME_GAME == 1
        if (s > 0 && e.downed && PortSelfUp::Get().WaitsFor(s)) e.downed = 2;   // its player sees the countdown
#endif
        m_vitals[s] = e;
        m_haveVitals[s] = true;
        if ((e.downed != 0) != m_loggedDown[s]) {
            m_loggedDown[s] = e.downed != 0;
            // v0.21.65 (me2-qa 002185: 'is up again' 80 ms after 'Shepard dies'): Die leaves him at 0 health before the game marks him dead
            const bool died = s == 0 && PortRevive::Get().DiedHere(pawn);
            Log("PortSquad: Player " + std::to_string(s + 1) + "'s " + eb.NameWithNumber(pawn) +
                (e.downed ? " is down" : died ? " is no longer down: he died (the game is over)" : " is up again"));
        }
    }
    p.hostMedigel = static_cast<int16_t>(PortRevive::Get().MedigelForVitals());
    p.bleedOutTenths = PortRevive::Get().BleedTenths();
    if (p.count && net.ConnectedClientCount() > 0) net.Broadcast(CH_COMBAT, p, true);
}

void PortSquad::ApplyVitals(const PlayerVitalsPacket& p) {
    if (!NetManager::Get().IsClient()) return;
    EngineBridge& eb = EngineBridge::Get();
    const uint8_t me = NetManager::Get().MySlot();
    for (uint8_t i = 0; i < p.count && i < kMaxPlayers; ++i) {
        const PlayerVitalsEntry& e = p.entries[i];
        if (e.playerIndex >= kMaxPlayers) continue;
        m_vitals[e.playerIndex] = e;
        m_haveVitals[e.playerIndex] = true;
        if (e.playerIndex == 0) PortRevive::Get().OnHostVitals(e.downed != 0, p.hostMedigel, p.bleedOutTenths, e.health);   // R5
        // ME1 v0.21.200, both games (me1-qa 002377 E2377-1, ME2 002269): v0.21.64-66 wrote the host's health and shields onto our copy of
        // his Shepard. The game's HUD arc and its near-death screen read that pawn, not the squadmate we control, so a hurt or downed
        // host turned our screen dark and red. Our copy keeps its own numbers now; the co-op bars, the down state and StateNet
        // read the packet (m_vitals, PortRevive, HostVitals). Only the 1-health floor stays: the host decides his death.
        if (e.playerIndex == 0 && e.playerIndex != me) {
            APawn* shep = LocalShepard();
            if (shep && shep != m_flooredCopy && shep != m_possessed && shep != eb.PlayerPawn() && IsLivePawn(shep) && !eb.IsPendingKill(shep) &&
                !eb.IsA(shep, "Vehicle") && !eb.IsDead(shep)) {
                m_flooredCopy = shep;
                eb.SetMin1Health(shep, true);
            }
        }
        if (e.playerIndex != me) continue;
        const PlayerVitalsEntry prev = m_myVitals;
        m_myVitals = e;
        m_myVitalsMs = EngineBridge::NowMs();
        if (prev.healthMax > 0 && e.shields > prev.shields + 1.0f) m_hostShieldRiseMs = m_myVitalsMs;   // v0.21.273
        if (!m_possessed || !IsLivePawn(m_possessed) || eb.IsPendingKill(m_possessed)) continue;
        // v0.19.115 (O6): the host's numbers fell since its last packet (its regen only raises them): we were hit there
        if (prev.healthMax > 0 && !e.downed && !prev.downed) {
            const float drop = (std::max(0.0f, prev.health) + std::max(0.0f, prev.shields)) - (std::max(0.0f, e.health) + std::max(0.0f, e.shields));
            if (drop >= 1.0f) PortFx::Get().OnOwnHit(m_possessed, drop);
        }
        // Take the host's number when it changed since the last packet (damage, its regen) or ours is far off: our game
        // regenerates between packets too, and snapping every packet made the bar jitter (ME3 v0.18.0 P3.4).
        // v0.19.40 (000553): a downed squadmate's health on the host can be far below 0 (-35469 after the probe's hits);
        // only a not-downed negative means "unknown", so a downed one still takes the host's floor of 1.
        // ME2 v0.21.31 (me2-qa 001901: the client's Jacob read 769/1000 health right after the claim and its shields dipped every
        // 25-40 s with no hit; 1000/1.30 = 769, Jacob's SFXGameEffect_PassiveHealthBonus 1.30): the host's numbers were taken as they
        // are, so a different maximum here (a passive counted on one copy only) turned the host's full bar into a part of ours and
        // every change of the host's shields knocked ours down again. The host's fraction is carried onto our maximum now; when the
        // maximums differ it is logged once per pawn and kind.
        const float myMaxH = std::max(eb.GetMaxHealth(m_possessed), 1.0f), myMaxS = std::max(eb.GetMaxShields(m_possessed), 1.0f);
        auto scaled = [](float v, float hostMax, float myMax) { return (hostMax > 1.0f && v > 0.0f) ? v / hostMax * myMax : v; };
        {
            static UObject* s_loggedPawn = nullptr;
            static int s_loggedKinds = 0;
            if (s_loggedPawn != m_possessed) { s_loggedPawn = m_possessed; s_loggedKinds = 0; }
            auto note = [&](int bit, const char* what, float hostMax, float myMax) {
                if (hostMax <= 1.0f || std::fabs(hostMax - myMax) <= std::max(1.0f, myMax * 0.02f) || (s_loggedKinds & bit)) return;
                s_loggedKinds |= bit;
                char line[200];
                snprintf(line, sizeof(line), "PortSquad: %s's maximum %s is %.0f on the host's copy, %.0f here: the host's numbers are taken as a share of ours",
                         eb.NameWithNumber(m_possessed).c_str(), what, hostMax, myMax);
                Log(line);
            };
            note(1, "health", e.healthMax, myMaxH);
            note(2, "shields", e.shieldsMax, myMaxS);
        }
        if (e.health >= 0 || e.downed) {
            const float local = eb.GetHealth(m_possessed), want = std::max(1.0f, scaled(e.health, e.healthMax, myMaxH));
            const float maxH = myMaxH;
            // v0.19.33 (000519): while down, always the host's (our copy doesn't go down; its own regen ran up to 103).
            if (std::fabs(local - want) > 1.0f && (e.downed || std::fabs(e.health - prev.health) > 1.0f || std::fabs(local - want) > maxH * 0.25f))
                eb.SetHealth(m_possessed, want);
        }
        if (e.shields >= 0) {
            const float local = eb.GetShields(m_possessed), want = scaled(e.shields, e.shieldsMax, myMaxS);
            const float maxS = myMaxS;
            if (std::fabs(local - want) > 1.0f && (std::fabs(e.shields - prev.shields) > 1.0f || std::fabs(local - want) > maxS * 0.25f))
                eb.SetShields(m_possessed, want);
        }
#if ME_GAME == 1
        if (e.downed == 2) PortSelfUp::Get().HostSaidAlone();
#endif
        if (e.downed && !m_downLocked) {
            m_downLocked = true;
            eb.SetInputLocked(true);
            GameState::Get().SetStatus("You are down. The host's Shepard can revive you with medi-gel.");
        } else if (!e.downed && m_downLocked) {
            m_downLocked = false;
            eb.SetInputLocked(false);
            GameState::Get().SetStatus("You are back up.");
        }
    }
}

// ---------------------------------------------------------------------------------------------------------------
// Overlay and probes
// ---------------------------------------------------------------------------------------------------------------
void PortSquad::FillSnapshot(GameSnapshot& s) {
    static constexpr float kHeadOffset = 95.0f;
    EngineBridge& eb = EngineBridge::Get();
    NetManager& net = NetManager::Get();
    for (uint8_t i = 0; i < kMaxPlayers; ++i) s.claims[i] = Wire(m_claims[i]);
    s.roster.clear();
    for (const auto& info : PortGame::SquadTable()) {
        RosterEntry e;
        e.id = Wire(info.id);
        e.name = info.name;
        e.role = info.role;
        e.available = std::find(m_available.begin(), m_available.end(), info.id) != m_available.end();
        for (uint8_t slot = 0; slot < kMaxPlayers; ++slot) if (m_claims[slot] == info.id) e.claimedBySlot = slot;
        if (e.available || e.claimedBySlot != 0xFF) s.roster.push_back(e);
    }
    s.possessing = m_possessed != nullptr;
    s.possessionStatus = m_status;
    s.myVitals = m_myVitals;
    s.myDowned = m_myVitals.downed != 0;
    // v0.19.8 (WORKLIST_2026-10-26c E3.2: "You: 1 / 1 health, -1 / 0 shields" in ME1's hubs): a body has no fight to
    // show; the Combat section hides the line.
    if (PortGame::HubBodyMode() && !eb.InMission() && net.IsClient()) { s.myVitals.healthMax = 0; s.myDowned = false; }
#if ME_GAME == 2
    // v0.19.113 (the 3 Nov session's C6, the user's yes 6 Nov): ME2's HUD shows no health for a possessed squadmate, so a
    // client gets its own bar (the host's numbers, as the rows) while it plays one in a mission
    s.selfBar = net.IsClient() && m_possessed && eb.InMission() && m_myVitals.healthMax > 0;
#endif
    // v0.20.113 (ME1 D2): the special-section banner, only in a game with a seat in it (ME2 shows none, as before)
    s.hostSpecialSection.clear();
    s.hostSpecialLine.clear();
    s.hostSpecialTitle.clear();
    if (net.IsClient() && m_hostJoker && !eb.InMission()) {   // v0.21.280 (ME2)
        const uint8_t mine = m_claims[net.MySlot()];
        s.hostSpecialSection = "Joker";
        s.hostSpecialTitle = "The Collectors attack the Normandy: the host is playing Joker";
        if (m_ownJoker) s.hostSpecialLine = "This is your own copy of the attack. You rejoin the host when it's over.";   // v0.21.281
#if ME_GAME == 2
        else if (JokerWatchLE2::Watching()) s.hostSpecialLine = mine ? std::string("You watch the host. You get ") + NameOf(mine) + " back when it's over." : std::string("You watch the host until it's over.");   // v0.21.287
#endif
        else s.hostSpecialLine = mine ? std::string("You wait here meanwhile. You get ") + NameOf(mine) + " back when it's over." : std::string("You wait here until it's over.");
    }
    if (const PortGame::SpecialSupport* sp = PortGame::GetSpecialSupport(); sp && net.IsClient() && m_hostSpecialMode) {
        const char* what = PortGame::SpecialSectionName(m_hostSpecialMode);
        s.hostSpecialSection = what ? what : "a vehicle";
        if (sp->line) s.hostSpecialLine = sp->line();
    }
    s.hudPlayers.clear();
    s.camValid = false;
    if (!net.IsActive() || !eb.InGame()) return;
    const uint8_t me = net.MySlot();
    for (uint8_t slot = 0; slot < kMaxPlayers; ++slot) {
        const bool present = net.IsHost() ? net.IsSlotReady(slot) : (slot == me || m_online[slot]);
        if (!present) continue;
        HudPlayer h;
        h.slot = slot;
        h.me = slot == me;
        h.name = PlayerName(slot);
        h.squad = slot == 0 ? "Shepard" : (m_claims[slot] ? NameOf(m_claims[slot]) : "no squadmate");
        // v0.21.161 (me2-qa 003360, N7Mmnt6: Shepard goes alone; our list read 'Tali (you)' while we played our own Shepard): with
        // the host's word that it has no squad here (as HostBodyTick's fallback), a client playing no squadmate is its Shepard
        if (h.me && net.IsClient() && !m_possessed && !m_watching && m_available.empty() && m_rosterRecvMs > 0 &&
            EngineBridge::NowMs() - m_rosterRecvMs < 5000.0 && m_rosterSquadEpoch != eb.WorldEpoch() && (eb.InMission() || !PortGame::HubBodyMode()))
            h.squad = "Shepard (no squad here)";
        if (m_haveVitals[slot]) {
            const PlayerVitalsEntry& v = m_vitals[slot];
            h.hasVitals = true;
            h.health = v.health; h.healthMax = v.healthMax;
            h.shields = v.shields; h.shieldsMax = v.shieldsMax;
            h.downed = v.downed != 0;
        }
        // v0.20.33 (ME1 QA's e513 screenshot): in ME1's hubs a client's Shepard is our own hidden walker, not the host's
        // copy, so the host's tag stood over us; it follows the host's received position there (no host body yet, F3)
        TransformSample hostAt{};
        if (!h.me && slot == 0 && net.IsClient() && PortGame::HubBodyMode() && !eb.InMission() && !m_possessed && !m_watching) {
            if (APawn* hb = PortGame::HostBody(); hb && !(Field<uint32_t>(hb, Actor_HiddenFlags) & Actor_bHidden)) {   // v0.20.45 (F3)
                const FVector l = eb.Location(hb);
                h.hasHead = true;
                h.headX = l.X; h.headY = l.Y; h.headZ = l.Z + kHeadOffset;
            } else if (m_remoteRecvMs[0] > 0 && EngineBridge::NowMs() - m_remoteRecvMs[0] < 3000.0 && m_remote[0].Sample(EngineBridge::NowMs(), hostAt)) {
                h.hasHead = true;
                h.headX = hostAt.pos[0]; h.headY = hostAt.pos[1]; h.headZ = hostAt.pos[2] + kHeadOffset;
            }
        } else if (!h.me && slot == 0 && net.IsClient() && LocalShepard() && LocalShepard() == eb.PlayerPawn()) {
            // v0.21.118 (me2-qa 002969, Arrival by `open`: the host has no squad, we play our own Shepard as the fallback): our
            // Shepard is ours to walk, not the host's copy, so the host's tag stood over our own head (tag1 882 units off). It
            // follows the host's received position then, as ME1's hub tag does
            if (m_remoteRecvMs[0] > 0 && EngineBridge::NowMs() - m_remoteRecvMs[0] < 3000.0 && m_remote[0].Sample(EngineBridge::NowMs(), hostAt)) {
                h.hasHead = true;
                h.headX = hostAt.pos[0]; h.headY = hostAt.pos[1]; h.headZ = hostAt.pos[2] + kHeadOffset;
            }
        } else if (!h.me) {
            AActor* pawn = (slot == 0 || m_claims[slot]) ? PawnForSlot(slot) : nullptr;
            // v0.21.2 (ME2 people session 13 Nov, A2: the tags stayed where each co-op player's Hammerhead first appeared): a
            // player driving their own vehicle has the tag over that vehicle's copy here (their squadmate stays where it got in)
            // v0.21.24 (the 26 Nov ME2 people session, A2: "client name tags say the host's name on the clients' screens"): a client
            // drives its own Hammerhead with the host's Shepard copy, so the host's tag stood over our own car; while the host's
            // section runs its tag goes over the host's vehicle (vehicleFor(0) is the level's Hammerhead on a client; only ME2 registers)
            if (const PortGame::RemoteVehicleSupport* rv = PortGame::GetRemoteVehicleSupport(); rv && rv->vehicleFor && (slot != 0 || m_hostSpecialMode))
                if (APawn* v = rv->vehicleFor(slot); v && IsLivePawn(v) && !eb.IsPendingKill(v)) pawn = v;
            // v0.21.53 (me2-qa 002051): no tag over a body the game hides (in the Hammerhead missions the story hides the
            // henchmen and parks them off the map; after the host's section the tag stood over that parked squadmate)
            if (pawn && IsLivePawn(pawn) && !eb.IsPendingKill(pawn) && !(Field<uint32_t>(pawn, Actor_HiddenFlags) & Actor_bHidden)) {
                const FVector l = eb.Location(pawn);
                h.hasHead = true;
                h.headX = l.X; h.headY = l.Y; h.headZ = l.Z + kHeadOffset;
            }
        }
        s.hudPlayers.push_back(h);
    }
    // v0.21.50 (ME2 automation, the people sessions' A2/F3 tag rows): StateNet compares the name tags. Each screen reports
    // "tag<n>" for every other player's tag it would draw (where it stands, under the head offset, and its text), and for
    // its own player where the others' tag should stand (our vehicle while we drive one, else our squadmate or Shepard) and
    // the text the others should show. A tag over the wrong body or with the wrong name then logs a DIVERGE after 5 s.
    // Not while a scene plays here (its teleports); a watching client still reports the tags it draws.
    static double s_tagReportMs = 0;
    if (const double now = EngineBridge::NowMs(); now - s_tagReportMs >= 1000.0 && !PortStateNet::SceneHere()) {
        s_tagReportMs = now;
        for (const HudPlayer& h : s.hudPlayers) {
            const std::string name = "tag" + std::to_string(h.slot + 1);
            const std::string text = h.name + " / " + h.squad;
            if (!h.me) {
                if (!h.hasHead) continue;
                StateNet::ReportLocation(name, h.headX, h.headY, h.headZ - kHeadOffset);
                StateNet::ReportText(name, StateNet::Field::Text, text);
                continue;
            }
            // v0.21.51 (me2-qa 002039: a client without a claim, as in the Hammerhead missions, reported nothing): our own
            // vehicle carries our tag on the other screens with or without a claim; on foot only a claimed squadmate (or the
            // host's Shepard) does, and not while we watch (no claim in a mission)
            APawn* self = eb.PlayerPawn();
            if (!(self && eb.IsA(self, "Vehicle"))) {
                if ((h.slot != 0 && !m_claims[h.slot]) || m_watching) continue;   // no tag for us on the other screens
                self = PawnForSlot(h.slot);
            }
            if (self && IsLivePawn(self) && !eb.IsPendingKill(self)) {
                const FVector l = eb.Location(self);
                StateNet::ReportLocation(name, l.X, l.Y, l.Z);
            }
            StateNet::ReportText(name, StateNet::Field::Text, text);
        }
    }
    FVector loc; FRotator rot; float fov = 70.0f;
    if (eb.GetCameraPOV(loc, rot, fov)) {
        s.camValid = true;
        s.camX = loc.X; s.camY = loc.Y; s.camZ = loc.Z;
        s.camPitch = rot.Pitch; s.camYaw = rot.Yaw; s.camRoll = rot.Roll;
        s.camFov = (fov > 10.0f && fov < 170.0f) ? fov : 70.0f;
    }
}

void PortSquad::ProbeStatus() {
    EngineBridge& eb = EngineBridge::Get();
    std::string line = "PortSquad: status: in mission " + std::to_string(eb.InMission() ? 1 : 0) + ", host in mission " +
                       std::to_string(m_hostInMission ? 1 : 0) + " (a mission or a hub with squadmates to claim), claims [";
    for (uint8_t s = 0; s < kMaxPlayers; ++s) line += std::string(s ? ", " : "") + NameOf(m_claims[s]);
    line += "], available [";
    for (size_t i = 0; i < m_available.size(); ++i) line += std::string(i ? ", " : "") + NameOf(m_available[i]);
    line += "], squad [";
    bool first = true;
    for (APawn* p : PortGame::SquadMembers()) {
        line += std::string(first ? "" : ", ") + eb.NameWithNumber(p) + " (" + eb.FNameToString(eb.TagOf(p)) + " = " + NameOf(Identify(p)) + ")";
        first = false;
    }
    line += "], possessing " + (m_possessed ? eb.NameWithNumber(m_possessed) : std::string("nothing")) + ", puppets " +
            std::to_string(m_puppets.size()) + ", mirror " + (m_mirror ? eb.NameWithNumber(m_mirror) : std::string("none")) +
            ", watching " + std::to_string(m_watching ? 1 : 0) + ", status '" + m_status + "'";
    Log(line);
}

} // namespace ME3Coop
