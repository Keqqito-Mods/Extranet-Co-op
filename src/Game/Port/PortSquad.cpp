#include "PortSquad.hpp"
#include "PortTalk.hpp"
#include "PortFx.hpp"

#include <algorithm>
#include <cmath>
#include <cstdio>
#include <cctype>
#include <cstring>

#include "Core/GameInfo.hpp"
#include "Core/Log.hpp"
#include "Network/NetManager.hpp"
#include "Util/Validation.hpp"
#include "GameState.hpp"
#include "PortBorrow.hpp"
#include "PortRevive.hpp"
#include "PortGame.hpp"
#include "PortScenes.hpp"
#include "PortHelm.hpp"
#include "PortWorld.hpp"
#include "PortStateNet.hpp"
#include "StateNet.hpp"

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
#if ME_GAME == 1 || ME_GAME == 2   // ME1 v0.21.184: the host-copy vitals (me2-code v0.21.64-66) in ME1 too (me1-qa 002211)
    ReleaseHoldRegen(false);   // v0.21.66: the old world's module is gone; nothing written
#endif
    m_hostCopyHold = nullptr;   // v0.21.65
    for (auto& c : m_claims) c = 0;
    for (auto& b : m_remote) b.Reset();
    for (double& t : m_remoteRecvMs) t = 0;
    for (uint8_t s = 0; s < kMaxPlayers; ++s) { m_names[s].clear(); m_online[s] = false; m_haveVitals[s] = false; m_loggedDown[s] = false; }
    m_available.clear();
    m_hostInMission = m_hostCinematic = false;
    m_hostSpecialMode = 0;
    for (auto& w : m_remoteWeapon) w.clear();
    m_sentWeapon.clear();
    m_myVitals = PlayerVitalsEntry{};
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
#if ME_GAME == 1 || ME_GAME == 2   // ME1 v0.21.184: the host-copy vitals (me2-code v0.21.64-66) in ME1 too (me1-qa 002211)
    ReleaseHoldRegen(false);   // v0.21.66: the old world's module is gone; nothing written
#endif
    m_hostCopyHold = nullptr;   // v0.21.65: a new world's copy may sit at the old address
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
    const bool ok = eb.Call(pawn, "SetCollision", "Actor", &sc);
    PortGame::SetSelectable(pawn, false);   // ME1: no "Talk" prompt on it for the squadmate we control
    m_mirror = pawn;
    Log("PortSquad: " + eb.NameWithNumber(pawn) + " mirrors the host's Shepard; actor collision " + (ok ? "off" : "could NOT be turned off"));
}

// ---------------------------------------------------------------------------------------------------------------
// Tick
// ---------------------------------------------------------------------------------------------------------------
void PortSquad::Tick() {
    EngineBridge& eb = EngineBridge::Get();
    NetManager& net = NetManager::Get();
    if (!net.IsActive() || !eb.InGame()) {
        if (PortGame::HubBodyMode() && PortGame::HostBody()) PortGame::HostBodyTick(false, FVector(0, 0, 0), FRotator{}, FVector(0, 0, 0), nullptr);
        return;
    }
    const double now = EngineBridge::NowMs();
    if (net.IsHost()) HostTick(now); else ClientTick(now);
    if (PortGame::HubBodyMode()) HostBodyTick(now);   // v0.20.45 (ME1 F3)
    if (PortGame::HubBodyMode() && !eb.InMission() && eb.WorldSettled()) { ScanHubSquad(now); KeepBodyLevelsShown(now); }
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

void PortSquad::HostTick(double now) {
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
#if ME_GAME == 1 || ME_GAME == 2   // ME1 v0.21.184: the host-copy vitals (me2-code v0.21.64-66) in ME1 too (me1-qa 002211)
    HoldHostCopy();
#endif
    SendLocalTransform(now);
    ApplyRemoteTransforms(now);
}

#if ME_GAME == 1 || ME_GAME == 2   // ME1 v0.21.184: the host-copy vitals (me2-code v0.21.64-66) in ME1 too (me1-qa 002211)
// v0.21.65 (me2-qa 002185): client: while the host is down or dead, our copy of his Shepard keeps the host's numbers every tick
// v0.21.66 (me2-qa 002197: 'EXPECT FAIL V265.hold ... climbed to 28 while held at 1' 46 s after the death, after the squad menu): the
// copy's regen ran between our ticks. Its regen is off while held (PortGame::WriteRegen / HoldEffectRegen, as PortRegen's down), and
// the expect counts only ticks that follow a held tick within 250 ms.
void PortSquad::ReleaseHoldRegen(bool live) {
    if (live && m_holdRegenModule) PortGame::WriteRegen(m_holdRegenModule, m_holdRegenRate, true);
    if (live && m_holdEffectHeld && m_hostCopyHold) PortGame::HoldEffectRegen(m_hostCopyHold, false);
    m_holdRegenModule = nullptr;
    m_holdEffectHeld = false;
}

void PortSquad::HoldHostCopy() {
    if (!m_hostCopyHold) return;
    EngineBridge& eb = EngineBridge::Get();
    APawn* shep = LocalShepard();
    if (shep != m_hostCopyHold || shep == m_possessed || !IsLivePawn(shep) || eb.IsPendingKill(shep) || eb.IsDead(shep)) {
        ReleaseHoldRegen(shep == m_hostCopyHold && IsLivePawn(shep) && !eb.IsPendingKill(shep));
        m_hostCopyHold = nullptr;
        return;
    }
    if (m_holdTicks == 0) {
        PortGame::RegenState st;
        if (PortGame::ReadRegen(shep, st) && st.regenerates && st.module) {
            m_holdRegenModule = st.module;
            m_holdRegenRate = st.rate;
            PortGame::WriteRegen(st.module, st.rate, false);
        }
        if (PortGame::HoldEffectRegen(shep, true) > 0) m_holdEffectHeld = true;
        Log("PortSquad: our copy of the host's " + eb.NameWithNumber(shep) + ": its health regen off while held" +
            (m_holdRegenModule ? std::string() : std::string(" (no regen module found)")) + (m_holdEffectHeld ? ", a regen effect held" : ""));
    }
    const double now = EngineBridge::NowMs();
    const float h = eb.GetHealth(shep), s = eb.GetShields(shep);
    // the hold keeps it within a tick's regen; a climb past 5% of the maximum right after a held tick means it isn't holding
    if (m_holdTicks++ > 0 && now - m_holdLastMs < 250.0)
        COOP_EXPECT_MSG(h <= m_holdHealth + std::max(2.0f, eb.GetMaxHealth(shep) * 0.05f), "V265.hold",
                    "our copy of the host's " + eb.NameWithNumber(shep) + " climbed to " + std::to_string(static_cast<int>(h)) + " while held at " +
                    std::to_string(static_cast<int>(m_holdHealth)) + ", " + std::to_string(static_cast<int>(now - m_holdLastMs)) + " ms after the last held tick");
    m_holdLastMs = now;
    bool set = false;
    if (h > m_holdHealth + 0.5f && eb.SetHealth(shep, m_holdHealth)) set = true;
    if (s > m_holdShields + 0.5f && eb.SetShields(shep, m_holdShields)) set = true;
    if (set && !m_holdLogged) {
        m_holdLogged = true;
        char line[200];
        snprintf(line, sizeof(line), "PortSquad: our copy of the host's %s is held at the host's numbers every tick while he is down or dead: health %.0f -> %.0f, shields %.0f -> %.0f",
                 eb.NameWithNumber(shep).c_str(), h, m_holdHealth, s, m_holdShields);
        Log(line);
    }
}
#endif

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
    for (uint8_t id : m_available) {
        if (IsClaimed(id) || !FindCompanion(id)) continue;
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

void PortSquad::UpdatePossession(double now) {
    EngineBridge& eb = EngineBridge::Get();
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
    const bool want = mine && !lent && !watching && !atHelm && m_hostInMission && !special && (eb.InMission() || FindCompanion(mine) != nullptr);
    // v0.19.134: nor while our copy of the host's ended conversation still runs here (PortTalk ends it; ME1's +0xc856f6)
    const bool canAcquire = want && !m_hostCinematic && !PortTalk::Get().StaleHostTalkHere();   // never take control during the host's cutscene (it places the squad)

    if (m_possessed) {
        if (!want && (lent || watching || atHelm) && !eb.InMission()) {   // R3: in a hub, control comes back where we stood
            m_preLendPos = eb.Location(m_possessed);
            m_preLendYaw = eb.Rotation(m_possessed).Yaw;
            m_preLendValid = true;
            {   // v0.19.97 (P95-1, 000834/000837: "back where we stood: OK", then Jacob outside the hull): where it was kept
                char line[200];
                snprintf(line, sizeof(line), "PortSquad: keeping our spot for after the host's scene: (%.0f, %.0f, %.0f) yaw %d (%s)",
                         m_preLendPos.X, m_preLendPos.Y, m_preLendPos.Z, m_preLendYaw, lent ? "lent" : "watching");
                Log(line);
            }
        }
        if (!want) Release(lent ? "the story needs it" : watching ? "we watch the host's hub talk" : atHelm ? "we are at the galaxy map (Shepard's)" : m_hostSpecialMode ? "the host is in a special section" : "claim released or left the mission");
        else if (Identify(m_possessed) != mine) { Release("you claimed another squadmate"); m_nextPossessMs = 0; }
    }
    if (want && !canAcquire && !m_possessed) m_status = "Waiting for the host's cutscene to end...";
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
                char line[220];
                snprintf(line, sizeof(line), "PortSquad: %s was %.0f units from the host's Shepard (parked%s); moved beside him: %s",
                         eb.NameWithNumber(comp).c_str(), dist, parkedInHub ? ", in a hub, after the possession" : "", loc.ReturnValue ? "OK" : "REFUSED");
                Log(line);
            };
            if (dist > kMaxCompanionStartDistance && eb.InMission()) moveBesideHost();   // a hub squadmate stays where it stands
            {
                const std::vector<APawn*> squadBefore = PortGame::SquadMembers();
                m_compWasInSquad = std::find(squadBefore.begin(), squadBefore.end(), comp) != squadBefore.end();
            }
            PortGame::BeforePossess(comp);
            if (eb.PossessWithPlayerController(comp)) {
                m_possessed = comp;
                m_originalShepard = shepard;
                m_companionAI = ai;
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
        SetPuppet(comp, true);
        const uint32_t f = Field<uint32_t>(comp, Actor_CollideFlags);
        m_bodyHadCollide = (f & Actor_bCollideActors) != 0;
        m_bodyHadBlock = (f & Actor_bBlockActors) != 0;
        Parms::SetCollision sc{ 0u, 0u, 0u };
        eb.Call(comp, "SetCollision", "Actor", &sc);
        PortGame::SetSelectable(comp, false);   // H2.1 (WORKLIST_2026-10-22b): no "<name> Talk" on the body we play
        m_bodyShowsShepard = true;   // forces the first hide below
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
    if (scene != m_bodyShowsShepard) {
        m_bodyShowsShepard = scene;
        Parms::SetHidden hs{ scene ? 0u : 1u };
        eb.Call(shepard, "SetHidden", "Actor", &hs);
        Parms::SetHidden hb{ scene ? 1u : 0u };
        eb.Call(m_body, "SetHidden", "Actor", &hb);
        Log(std::string("PortSquad: ") + (scene ? "a scene: our Shepard shows, our body hides" : "our body shows, our Shepard hides"));
    }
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
    bool want = net.IsClient() && !eb.InMission() && eb.WorldSettled() && !m_possessed && !m_watching;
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
    if (m_hostBodyWantMs <= 0) m_hostBodyWantMs = now;
    if (now - m_hostBodyWantMs < 1000.0) return;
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
    for (int32_t i = 0; i < objs->Count; ++i) {
        UObject* o = objs->Data[i];
        if (!o || !eb.IsA(o, bioPawn) || eb.IsPendingKill(o) || strncmp(eb.Name(o), "Default__", 9) == 0) continue;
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
    for (int32_t i = 0; i < objs->Count; ++i) {
        UObject* o = objs->Data[i];
        if (!o || !eb.IsA(o, hench) || eb.IsPendingKill(o) || strncmp(eb.Name(o), "Default__", 9) == 0) continue;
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
    if (m_companionAI && eb.IsLiveObject(m_companionAI) && !eb.IsPendingKill(m_companionAI)) eb.PossessWithController(m_companionAI, comp);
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
                (m_companionAI ? (eb.IsLiveObject(m_companionAI) ? "its " + eb.NameWithNumber(m_companionAI) + " didn't take it" : std::string("its kept AI is gone"))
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
    if (!pawn) return;
    // v0.20.82 (ME1 QA's 000957): a client sends only on the host's map. At the main menu InMission() is false, so ME1's
    // hub-Shepard rule sent our menu pawn, and the host took the claimed Garrus's AI away for it mid-fight.
    if (!host && (!eb.WorldSettled() || !PortWorld::Get().SameMapAsHost())) return;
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
    if (p.movementFlags & MovementFlags::OwnVehicle) {   // v0.19.177: a player's own vehicle, not its squadmate
        if (const PortGame::RemoteVehicleSupport* rv = PortGame::GetRemoteVehicleSupport(); rv && rv->sample) rv->sample(p.playerIndex, p);
        return;
    }
    if (m_remote[p.playerIndex].Push(s, EngineBridge::NowMs())) m_remoteRecvMs[p.playerIndex] = EngineBridge::NowMs();
}

void PortSquad::ApplyRemoteTransforms(double now) {
    EngineBridge& eb = EngineBridge::Get();
    NetManager& net = NetManager::Get();
    const uint8_t me = net.MySlot();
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
            }
            SetShepardMirror(pawn);
#if ME_GAME == 1
            // v0.21.59 (me1-qa 001576): our scene's player group plays on our copy of the host's Shepard now (EngineBridgeGame's
            // player group swap); while that matinee moves it, the host's transforms wait
            if (net.IsClient() && Field<uint8_t>(pawn, Actor_Physics) == Physics_Interpolating && PortGame::IsCinematicMode(eb.CurrentGameMode())) continue;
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
            const bool sceneHere = PortGame::IsCinematicMode(eb.CurrentGameMode()) || PortGame::IsConversationMode(eb.CurrentGameMode());
#if ME_GAME == 1
            const bool sceneRule = true;
#else
            const bool sceneRule = !eb.InMission();
#endif
            if (slot == me && net.IsClient() && sceneRule && sceneHere) {
                if (eb.InMission() && !m_lentSceneLogged) { m_lentSceneLogged = true; Log("PortSquad: our lent " + eb.NameWithNumber(pawn) + " is in a scene of ours: our scene moves it, not the host's transforms"); }
                continue;
            }
            if (slot == me) m_lentSceneLogged = false;
            if (net.IsHost() && PortGame::HubBodyMode() && !eb.InMission()) StationTick(pawn, now);   // v0.20.35 (F2)
            // v0.20.82 (ME1 QA's 000957: a joiner held at the main menu by CantSaveHere claimed Garrus, and the host's Garrus lost
            // his AI mid-fight to a player with no world): the host makes a claimed squadmate its player's puppet only once that
            // player's transforms come in, and gives its AI back when they stop for 10 s (a trip to the menu, a load)
            if (net.IsHost() && !HostPlayerLive(slot, now, pawn)) continue;   // v0.20.82/83: HostTick gave it its AI back
            SetPuppet(pawn, true);
        }
        TransformSample s;
        if (!m_remote[slot].Sample(now, s)) continue;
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
    p.inMission = m_hostInMission ? 1 : 0;
    p.availableSquadCount = static_cast<uint8_t>(std::min<size_t>(m_available.size(), 8));
    for (uint8_t i = 0; i < p.availableSquadCount; ++i) p.availableSquad[i] = Wire(m_available[i]);
    for (uint8_t s = 0; s < kMaxPlayers; ++s) {
        p.claimedByPlayer[s] = Wire(m_claims[s]);
        p.slotConnected[s] = net.IsSlotReady(s) ? 1 : 0;
        if (p.slotConnected[s]) CopyToField(p.playerNames[s], net.SlotName(s));
    }
    const int d = PortGame::Difficulty();
    p.hostDifficulty = d >= 0 ? static_cast<uint8_t>(d) : 0xFF;
    p.hostSpecialMode = m_hostSpecialMode;
    if (m_hostInMission) CopyToField(p.currentMissionMap, EngineBridge::Get().MapName());
    net.Broadcast(CH_LOBBY, p, true);
}

void PortSquad::HandleRoster(const SquadRosterResponsePacket& p) {
    if (!NetManager::Get().IsClient()) return;
    m_hostInMission = p.inMission != 0;
    const uint8_t special = PortGame::SpecialSectionName(p.hostSpecialMode) ? p.hostSpecialMode : 0;
    if (special != m_hostSpecialMode)
        Log(special ? std::string("PortSquad: the host entered ") + PortGame::SpecialSectionName(special) + "; watching the host"
                    : std::string("PortSquad: the host's special section ended"));
    m_hostSpecialMode = special;
    m_available.clear();
    for (uint8_t i = 0; i < p.availableSquadCount && i < 8; ++i) if (const uint8_t id = FromWire(p.availableSquad[i])) m_available.push_back(id);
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
        if (!pawn) continue;
        PlayerVitalsEntry& e = p.entries[p.count++];
        e.playerIndex = s;
        e.health = eb.GetHealth(pawn);
        e.healthMax = eb.GetMaxHealth(pawn);
        e.shields = eb.GetShields(pawn);
        e.shieldsMax = eb.GetMaxShields(pawn);
        e.downed = eb.IsDownOrDead(pawn) ? 1 : 0;
        if (s == 0 && PortRevive::Get().HostDowned()) e.downed = 1;   // R5: held at 1 health by the co-op revive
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
#if ME_GAME == 1 || ME_GAME == 2   // ME1 v0.21.184: the host-copy vitals (me2-code v0.21.64-66) in ME1 too (me1-qa 002211)
        // v0.21.64 (ME2, me2-qa 002165: the host's Shepard went down and 'DIVERGE player1 health host=2/0 client=1000/1000' held 66 s): our
        // copy of the host's Shepard never took the host's numbers. It takes the host's share of health and shields onto its own maximums
        // (at least 1 health: the copy must not die here), when they differ by more than 2%.
        if (e.playerIndex == 0 && e.playerIndex != me) {
            APawn* shep = LocalShepard();
            if (shep && shep != m_possessed && shep != eb.PlayerPawn() && IsLivePawn(shep) && !eb.IsPendingKill(shep) && !eb.IsA(shep, "Vehicle") && !eb.IsDead(shep)) {
                static APawn* s_floored = nullptr;   // the host decides his death; a hit here must not kill the copy at 1 health
                if (s_floored != shep) { s_floored = shep; eb.SetMin1Health(shep, true); }
                const float mh = eb.GetMaxHealth(shep), ms = eb.GetMaxShields(shep);
                int changed = 0;
                if (e.healthMax > 1.0f && mh > 1.0f) {
                    const float want = std::max(1.0f, std::max(0.0f, e.health) / e.healthMax * mh);
                    if (std::fabs(eb.GetHealth(shep) - want) > mh * 0.02f && eb.SetHealth(shep, want)) changed |= 1;
                }
                if (e.shieldsMax > 1.0f && ms > 1.0f && e.shields >= 0.0f) {
                    const float want = std::max(0.0f, e.shields) / e.shieldsMax * ms;
                    if (std::fabs(eb.GetShields(shep) - want) > ms * 0.02f && eb.SetShields(shep, want)) changed |= 2;
                }
                // v0.21.65 (me2-qa 002185: during the down 'DIVERGE player1 health host=2/0 client=65/63', after the death 0 vs 51-126
                // per mille): between these 250 ms packets the copy's own regen climbed again. While the host is down or dead it is held
                // at the host's numbers every tick (ClientTick).
                const bool hold = e.downed || (e.healthMax > 1.0f && e.health < 1.0f);
                if (hold) {
                    if (m_hostCopyHold != shep) { if (m_hostCopyHold) ReleaseHoldRegen(false); m_holdLogged = false; m_holdTicks = 0; }
                    m_hostCopyHold = shep;
                    m_holdHealth = (e.healthMax > 1.0f && mh > 1.0f) ? std::max(1.0f, std::max(0.0f, e.health) / e.healthMax * mh) : 1.0f;
                    m_holdShields = (e.shieldsMax > 1.0f && ms > 1.0f) ? std::max(0.0f, e.shields) / e.shieldsMax * ms : 0.0f;
                } else if (m_hostCopyHold) {
                    ReleaseHoldRegen(m_hostCopyHold == shep);   // v0.21.66: its regen back
                    m_hostCopyHold = nullptr;
                    Log("PortSquad: our copy of the host's " + eb.NameWithNumber(shep) + " is no longer held (the host is up)");
                }
                static int s_copyLogs = 0;
                static bool s_lastDown = false;
                const bool downFlip = (e.downed != 0) != s_lastDown;   // a down or a get-up is logged past the cap
                s_lastDown = e.downed != 0;
                if (changed && (s_copyLogs < 10 || downFlip)) {
                    ++s_copyLogs;
                    char line[200];
                    snprintf(line, sizeof(line), ": health %.0f/%.0f, shields %.0f/%.0f (the host's %.0f/%.0f, %.0f/%.0f)%s",
                             eb.GetHealth(shep), mh, eb.GetShields(shep), ms, e.health, e.healthMax, e.shields, e.shieldsMax, e.downed ? ", down" : "");
                    Log("PortSquad: our copy of the host's " + eb.NameWithNumber(shep) + " takes the host's numbers" + line);
                }
            }
        }
#endif
        if (e.playerIndex != me) continue;
        const PlayerVitalsEntry prev = m_myVitals;
        m_myVitals = e;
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
