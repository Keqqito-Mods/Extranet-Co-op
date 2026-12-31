#include "PortRevive.hpp"
#include "PortPad.hpp"

#include <algorithm>
#include <cmath>
#include <cstring>

#include "Core/GameInfo.hpp"
#include "Core/Log.hpp"
#include "Network/NetManager.hpp"
#include "Util/KeyNames.hpp"
#include "GameState.hpp"
#include "Gamepad.hpp"
#include "PortGame.hpp"
#include "PortSelfUp.hpp"
#include "PortSolo.hpp"
#include "PortSquad.hpp"

namespace ME3Coop {

using namespace Sdk;

namespace {
constexpr double kHoldMs = 2000.0;            // hold Use this long next to the downed host
constexpr float kReviveReach = 300.0f;        // our squadmate within this of the host's Shepard (about 3 m)
constexpr float kRevivedHealth = 0.5f;        // of his maximum
constexpr double kNoMedigelGraceMs = 3000.0;  // no medi-gel at all: he dies after this (the banner says why first)
}

PortRevive& PortRevive::Get() {
    static PortRevive instance;
    return instance;
}

void PortRevive::Initialize() {
    NetManager::Get().RegisterHandler(PacketType::ReviveRequest, [this](uint8_t slot, const uint8_t* d, size_t) {
        ReviveRequestPacket p; memcpy(&p, d, sizeof(p));
        HandleRequest(slot, p);
    });
}

void PortRevive::OnSessionEnded() {
    if (m_downed) Die("the session ended");
    SetFloor(false);
    m_hostDowned = false;
    m_hostDiedSeen = false;
    m_hostMedigel = -1;
    m_hostBleedTenths = 0;
}

int PortRevive::MedigelForVitals() const {
    const float m = PortGame::SquadMedigel();
    return m < 0 ? -1 : static_cast<int>(std::floor(m + 0.001f));
}

// Host: how long he has left, -1 = no limit. ME1 v0.21.200 (me1-qa 002377: 'SHEPARD IS DOWN 43 S' over 'No medi-gel left', and he died
// 3 s after going down): with no medi-gel the short grace counts, not the bleed-out.
double PortRevive::LeftMs(double now) const {
    double left = m_deadlineMs > 0 ? std::max(0.0, m_deadlineMs - now) : -1.0;
    if (m_noMedigelSinceMs > 0) {
        const double grace = std::max(0.0, m_noMedigelSinceMs + kNoMedigelGraceMs - now);
        left = left < 0 ? grace : std::min(left, grace);
    }
    return left;
}

uint16_t PortRevive::BleedTenths() const {
    const double left = m_downed ? LeftMs(EngineBridge::NowMs()) : -1.0;
    return left < 0 ? 0 : static_cast<uint16_t>(std::max(1.0, std::min(65535.0, left / 100.0)));
}

void PortRevive::OnHostVitals(bool downed, int16_t medigel, uint16_t bleedTenths, float health) {
    // v0.21.64 (me2-qa 002165: the host's Shepard died after his 45 s, and this said 'up again'): a down that ends with no health is his death
    if (downed != m_hostDowned)
        Log(std::string("PortRevive: the host's Shepard is ") +
            (downed ? "DOWN: revive him with medi-gel" : (health >= 0.0f && health < 1.0f) ? "no longer down: health 0, he died (the host's game is over)" : "up again"));
    if (downed) m_hostDiedSeen = false;
    else if (m_hostDowned) m_hostDiedSeen = health >= 0.0f && health < 1.0f;   // ME1 v0.21.224: DownPoseLE1 leaves a dead Shepard lying
    m_hostDowned = downed;
    m_hostMedigel = medigel;
    m_hostBleedTenths = bleedTenths;
    m_hostVitalsMs = EngineBridge::NowMs();
}

void PortRevive::Tick() {
    NetManager& net = NetManager::Get();
    EngineBridge& eb = EngineBridge::Get();
    if (!net.IsActive() || !eb.InGame()) { if (m_floor) SetFloor(false); return; }
    const double now = EngineBridge::NowMs();
    if (net.IsHost()) HostTick(now); else ClientTick(now);
}

// ---------------------------------------------------------------------------------------------------------------
// Host
// ---------------------------------------------------------------------------------------------------------------
void PortRevive::SetFloor(bool on) {
    if (on == m_floor) return;
    APawn* shep = EngineBridge::Get().PlayerPawn();
    if (shep) EngineBridge::Get().SetMin1Health(shep, on);
    m_floor = on;
    Log(std::string("PortRevive: ") + (on ? "co-op players can revive Shepard: he goes down instead of dying" : "Shepard dies normally again"));
}

// A co-op player who can still help: connected, and its squadmate (if it has one here) isn't down.
bool PortRevive::AnyHelperUp() const {
    NetManager& net = NetManager::Get();
    EngineBridge& eb = EngineBridge::Get();
    for (uint8_t s = 1; s < kMaxPlayers; ++s) {
        if (!net.IsSlotReady(s)) continue;
        APawn* p = PortSquad::Get().FindCompanion(PortSquad::Get().ClaimOf(s));
        if (!p || !eb.IsDownOrDead(p)) return true;
    }
    return false;
}

void PortRevive::HostTick(double now) {
    EngineBridge& eb = EngineBridge::Get();
    NetManager& net = NetManager::Get();
    APawn* shep = eb.PlayerPawn();
    // Not again on a Shepard who just died here (the game over runs; a reload gives a new pawn).
    const bool want = GameState::Get().Settings().hostRevive.load() && net.ConnectedClientCount() > 0 && eb.InMission() &&
                      eb.WorldSettled() && shep && shep != m_diedPawn;
    if (m_downed && (!shep || net.ConnectedClientCount() == 0)) { Die("the last co-op player left"); return; }
    if (!want && !m_downed) { SetFloor(false); m_lastHealth = -1.0f; return; }
    SetFloor(true);
    if (!shep) return;
    const float h = eb.GetHealth(shep);
    if (!m_downed) {
        // The floor holds him at 1 where he would have died: that is down. ME2 regenerates from wherever health is (row
        // C2), so a tick may already read a little above 1: up to 1% of his maximum counts.
        const float maxH = eb.GetMaxHealth(shep);
        if (h >= 0 && maxH > 1.0f && h <= std::max(1.01f, maxH * 0.01f) && !eb.IsDead(shep)) {
            if (PortSolo::Get().On()) eb.SetHealth(shep, maxH);   // the solo test mode: nobody is there to be revived
            else GoDown("a lethal hit");
        }
        m_lastHealth = h;
        return;
    }
    if (h > 1.01f) eb.SetHealth(shep, 1.0f);                // no regeneration while down
    const int bleed = GameState::Get().Settings().bleedOutSeconds.load();
    if (bleed > 0 && now >= m_deadlineMs) { Die("nobody revived him in time"); return; }
    // PortSelfUp (the user, 30 Dec): with the host down too, a player gets up by themselves after 15 s and can still help
    if (!AnyHelperUp() && !PortSelfUp::Get().SomebodyUpBefore(m_deadlineMs) && now - m_downSinceMs > 250.0) { Die("every co-op player is down too"); return; }
    if (PortGame::SquadMedigel() < 1.0f && PortGame::SquadMedigel() >= 0) {
        if (m_noMedigelSinceMs <= 0) { m_noMedigelSinceMs = now; Log("PortRevive: the squad has no medi-gel left; Shepard can't be revived"); }
        if (now - m_noMedigelSinceMs >= kNoMedigelGraceMs) { Die("the squad has no medi-gel"); return; }
    } else {
        m_noMedigelSinceMs = 0;
    }
}

void PortRevive::GoDown(const char* why) {
    EngineBridge& eb = EngineBridge::Get();
    m_downed = true;
    m_downSinceMs = EngineBridge::NowMs();
    m_noMedigelSinceMs = 0;
    const int bleed = GameState::Get().Settings().bleedOutSeconds.load();
    m_deadlineMs = bleed > 0 ? m_downSinceMs + bleed * 1000.0 : 0;
    eb.SetInputLocked(true);
    GameState::Get().SetStatus("You're down: a co-op player can revive you with medi-gel.");
    Log("PortRevive: SHEPARD DOWN (" + std::string(why) + "); " + (bleed > 0 ? std::to_string(bleed) + " s" : std::string("no time limit")) +
        " for a co-op player's medi-gel; squad medi-gel " + std::to_string(MedigelForVitals()));
}

void PortRevive::GetUp(const std::string& why) {
    EngineBridge& eb = EngineBridge::Get();
    APawn* shep = eb.PlayerPawn();
    if (shep) eb.SetHealth(shep, std::max(1.0f, eb.GetMaxHealth(shep) * kRevivedHealth));
    eb.SetInputLocked(false);
    m_downed = false;
    m_deadlineMs = 0;
    GameState::Get().SetStatus("You're up again.");
    Log("PortRevive: Shepard is up again (" + why + "), " + std::to_string(static_cast<int>(kRevivedHealth * 100)) + "% health; squad medi-gel " +
        std::to_string(MedigelForVitals()));
}

// The game's own death: a game over, everyone reloads (clients follow the host's load).
void PortRevive::Die(const char* why) {
    EngineBridge& eb = EngineBridge::Get();
    APawn* shep = eb.PlayerPawn();
    m_downed = false;
    m_deadlineMs = 0;
    SetFloor(false);
    eb.SetInputLocked(false);
    Log(std::string("PortRevive: Shepard dies (") + why + ")");
    GameState::Get().SetStatus(std::string("Shepard died (") + why + "): the game is over; everyone reloads.");
    m_diedPawn = shep;
    if (!shep || eb.IsDead(shep)) return;
    eb.SetHealth(shep, 0.0f);
    if (PortGame::EndGameFor(shep)) { Log(std::string("PortRevive: the game over called (") + (GameInfo::kGameId == 1 ? "BioWorldInfo.EndGame" : "SFXGame.SignalEndGame") + ")"); return; }
    Parms::Died d{};
    d.DamageType = eb.FindClass(GameInfo::kGameId == 1 ? "BioDamageType" : "SFXDamageType_Default");
    const FVector l = eb.Location(shep);
    d.HitLocation = { l.X, l.Y, l.Z };
    eb.Call(shep, "Died", "BioPawn", &d);
}

void PortRevive::HandleRequest(uint8_t slot, const ReviveRequestPacket& p) {
    NetManager& net = NetManager::Get();
    if (!net.IsHost() || slot == 0 || slot >= kMaxPlayers) return;
    const std::string who = "Player " + std::to_string(slot + 1);
    if (p.method != 1 || p.targetSlot != 0) { Log("PortRevive: " + who + "'s revive request refused (only the host, with medi-gel)"); return; }
    if (!m_downed) { Log("PortRevive: " + who + " asked to revive Shepard; he isn't down"); return; }
    APawn* comp = PortSquad::Get().FindCompanion(PortSquad::Get().ClaimOf(slot));
    if (comp && EngineBridge::Get().IsDownOrDead(comp)) { Log("PortRevive: " + who + " asked to revive Shepard while down itself; refused"); return; }
    const float before = PortGame::SquadMedigel();
    if (before >= 0 && before < 1.0f) { Log("PortRevive: " + who + " asked to revive Shepard; the squad has no medi-gel"); return; }
    const bool spent = PortGame::SpendMedigel(1.0f);
    GetUp(who + " used 1 medi-gel" + (spent ? std::string() : std::string(" (AdjustMediGel failed; revived anyway)")));
}

// ---------------------------------------------------------------------------------------------------------------
// Client
// ---------------------------------------------------------------------------------------------------------------
void PortRevive::RequestRevive(const char* how) {
    NetManager& net = NetManager::Get();
    if (!net.IsClient() || !m_hostDowned) return;
    const double now = EngineBridge::NowMs();
    if (now - m_lastAskMs < 1500.0) return;
    m_lastAskMs = now;
    ReviveRequestPacket r{};
    r.playerIndex = net.MySlot();
    r.targetSlot = 0;
    r.method = 1;
    net.SendToHost(CH_COMBAT, r, true);
    Log(std::string("PortRevive: asked the host to revive Shepard with medi-gel (") + how + ")");
    GameState::Get().SetStatus("Reviving Shepard...");
}

void PortRevive::ClientTick(double now) {
    if (m_hostDowned && now - m_hostVitalsMs > 5000.0) m_hostDowned = false;   // no vitals for a while: stale
    if (!m_hostDowned) { m_holdSinceMs = 0; return; }
    EngineBridge& eb = EngineBridge::Get();
    APawn* me = PortSquad::Get().PossessedPawn();
    APawn* host = PortSquad::Get().LocalShepard();   // our copy of the host's Shepard, where he lies
    const CoopSettings& c = GameState::Get().Settings();
    uint32_t key = c.keyUse.load();
    if (key == kKeyFollowGame) key = PortGame::DefaultUseKey();
    const bool down = Gamepad::KeyDown(key) || PortPad::Single(c.padUse.load());
    const bool inReach = me && host && (eb.Location(me) - eb.Location(host)).Size() <= kReviveReach;
    if (down && !inReach && !m_farLogged) {
        m_farLogged = true;
        Log(me && host ? "PortRevive: Use held, but our squadmate is " + std::to_string(static_cast<int>((eb.Location(me) - eb.Location(host)).Size())) +
                             " units from Shepard (needs " + std::to_string(static_cast<int>(kReviveReach)) + "): use the overlay button, or walk over"
                       : std::string("PortRevive: Use held, but we control no squadmate here (the overlay button works from anywhere)"));
    }
    if (!down) m_farLogged = m_waitRelease = false;
    if (!down || !inReach || m_waitRelease) { m_holdSinceMs = 0; return; }
    if (m_holdSinceMs <= 0) { m_holdSinceMs = now; Log("PortRevive: holding Use next to the downed Shepard..."); }
    if (now - m_holdSinceMs >= kHoldMs) { m_holdSinceMs = 0; m_waitRelease = true; RequestRevive("held Use next to him"); }   // once per hold
}

void PortRevive::FillSnapshot(GameSnapshot& s) const {
    NetManager& net = NetManager::Get();
    if (net.IsHost()) {
        s.hostDowned = m_downed;
        const double left = m_downed ? LeftMs(EngineBridge::NowMs()) : -1.0;
        s.bleedOutSeconds = left < 0 ? -1.0f : static_cast<float>(left / 1000.0);
        s.squadMedigel = m_downed ? MedigelForVitals() : -1;
        s.reviverDistance = m_downed ? (AnyHelperUp() ? 0.0f : -1.0f) : -1.0f;
        return;
    }
    s.hostDowned = m_hostDowned;
    s.bleedOutSeconds = m_hostDowned && m_hostBleedTenths ? static_cast<float>(m_hostBleedTenths / 10.0 - (EngineBridge::NowMs() - m_hostVitalsMs) / 1000.0) : -1.0f;
    s.squadMedigel = m_hostMedigel;
    s.reviveHoldProgress = m_holdSinceMs > 0 ? static_cast<float>(std::min(1.0, (EngineBridge::NowMs() - m_holdSinceMs) / kHoldMs)) : -1.0f;
}

// v0.19.33 (me2-qa 000519): the co-op death path on its own (the game over and the reload that should follow).
void PortRevive::ProbeGameOver() {
    if (!NetManager::Get().IsHost()) { Log("PortRevive: probe gameover: host only"); return; }
    Die("probe gameover");
}

void PortRevive::ProbeDown() {
    if (!NetManager::Get().IsHost()) { Log("PortRevive: probe down: host only (`sim host 1`)"); return; }
    if (!m_floor) { Log("PortRevive: probe down: the revive isn't armed (needs a client and a mission)"); return; }
    if (m_downed) { Log("PortRevive: probe down: Shepard is down already"); return; }
    // As a lethal hit with the floor: health 1, then down (ME2 regenerates a field write before the next tick, 000118).
    if (APawn* shep = EngineBridge::Get().PlayerPawn()) EngineBridge::Get().SetHealth(shep, 1.0f);
    GoDown("probe");
}

} // namespace ME3Coop
