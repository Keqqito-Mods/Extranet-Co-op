// PortSolo: see the header.
#include "PortSolo.hpp"

#include <windows.h>

#include <algorithm>
#include <cmath>

#include "Core/Log.hpp"
#include "Network/NetManager.hpp"
#include "Gamepad.hpp"
#include "GameState.hpp"
#include "PortBorrow.hpp"
#include "PortGame.hpp"
#include "PortRevive.hpp"
#include "PortSquad.hpp"
#include "SdkLayout.hpp"

namespace ME3Coop {
using namespace Sdk;

namespace PortGame {
namespace { const SoloSupport* s_soloSupport = nullptr; }
const SoloSupport* GetSoloSupport() { return s_soloSupport; }
void RegisterSoloSupport(const SoloSupport* support) { s_soloSupport = support; }
}

namespace {
constexpr double kAtHostMs = 15000.0;      // after the last key, mouse move or stick at the host
constexpr double kGetUpMs = 15000.0;       // a player's squadmate lies this long
constexpr float kStep = 60.0f;             // one step of the path
constexpr float kBehind = 260.0f;          // along the path, while the player moves
constexpr float kBehindStill = 130.0f;     // ... and once they stand still
constexpr float kJump = 600.0f;            // a longer move of the player within one tick is a put, not a walk
constexpr size_t kTrailMax = 600;
constexpr uint8_t kPhysFalling = 2;        // Engine EPhysics PHYS_Falling, the same in both games
}

std::atomic<bool> PortSolo::s_on{false}, PortSolo::s_paused{false}, PortSolo::s_getUp{true};
std::atomic<uint8_t> PortSolo::s_state{0};

PortSolo& PortSolo::Get() { static PortSolo s; return s; }
bool PortSolo::Available() { return PortGame::GetSoloSupport() != nullptr; }
bool PortSolo::On() const { return s_on.load() && NetManager::Get().IsHost(); }
void PortSolo::LogLine(const std::string& s) { Log("PortSolo: " + s); }

const char* PortSolo::StateTextAnyThread() {
    switch (static_cast<State>(s_state.load())) {
        case State::Off: return "off";
        case State::NoPlayer: return "waiting for a player with a body in this map";
        case State::Following: return "Shepard follows the player";
        case State::AtHost: return "you play Shepard; following goes on 15 s after your last input here";
        case State::Paused: return "following is paused (button)";
        case State::Scene: return "waiting for a scene or a conversation";
        case State::Waiting: return "waiting (menu, vehicle, down or loading)";
        case State::NoFloor: return "the player stands where nothing is loaded here; bring Shepard there yourself";
    }
    return "";
}

void PortSolo::SetState(State s, const std::string& why) {
    if (s_state.load() == static_cast<uint8_t>(s) && why == m_why) return;
    s_state.store(static_cast<uint8_t>(s));
    m_why = why;
    SoloLog(why);
}

void PortSolo::SetOn(bool on, const char* how) {
    if (on && !Available()) { LogLine("refused: this game has no solo test mode"); return; }
    if (on && !NetManager::Get().IsHost()) { LogLine("refused: only the host can switch it on"); return; }
    if (on == s_on.load()) return;
    s_on.store(on);
    s_paused.store(false);
    m_trail.clear();
    for (Down& d : m_down) d = Down{};
    m_haveLast = false;
    m_rejoin = true;
    m_driveMs = m_reportMs = 0;
    m_logs = 0;
    if (on) LogLine(std::string("ON (") + how + "): THIS IS A TEST MODE. Shepard can't be shot dead, follows the player, is no target for enemies, and "
                    "players' requests are accepted by themselves. Conversations stay yours.");
    else { Release("switched off"); SetState(State::Off, std::string("off (") + how + ")"); }
}

void PortSolo::SetFollowPaused(bool paused) {
    if (!s_on.load()) return;
    s_paused.store(paused);
    m_rejoin = true;
    LogLine(std::string("following ") + (paused ? "paused" : "goes on"));
}

void PortSolo::SetGetUp(bool on) {
    if (on == s_getUp.load()) return;
    s_getUp.store(on);
    for (Down& d : m_down) d = Down{};             // switched on again: a full 15 s from now
    LogLine(std::string("a player's downed squadmate ") + (on ? "gets up by itself after 15 s" : "stays down until the host revives it"));
}

void PortSolo::OnSessionEnded() { if (s_on.load()) SetOn(false, "the session ended"); }

void PortSolo::SetPassive(APawn* shep, bool on) {
    EngineBridge& eb = EngineBridge::Get();
    const PortGame::SoloSupport* su = PortGame::GetSoloSupport();
    if (!su || !su->passiveState || !su->setPassive) return;
    if (on) {
        const bool first = m_passivePawn != shep;
        if (first) {
            if (m_passivePawn) SetPassive(nullptr, false);
            if (!su->passiveState(shep, m_passiveOld)) return;
            m_passivePawn = shep;
        }
        su->setPassive(shep, true, m_passiveOld);  // every tick: a level's own op may write it too
        if (first) SoloLog("enemies skip " + eb.NameWithNumber(shep) + " as a target");
        return;
    }
    if (!m_passivePawn) return;
    if (eb.IsLiveObject(m_passivePawn) && eb.IsA(m_passivePawn, "BioPawn")) {
        su->setPassive(m_passivePawn, false, m_passiveOld);
        SoloLog("Shepard is a target for enemies again");
    }
    m_passivePawn = nullptr;
}

void PortSolo::Release(const char* why) {
    EngineBridge& eb = EngineBridge::Get();
    if (m_epoch != eb.WorldEpoch()) m_passivePawn = nullptr;      // the last world's pawn is never read again
    SetPassive(nullptr, false);
    // With players in a mission PortRevive holds the 1-health floor itself (down instead of dead)
    APawn* shep = eb.PlayerPawn();
    const bool revive = eb.InMission() && NetManager::Get().ConnectedClientCount() > 0 && GameState::Get().Settings().hostRevive.load();
    if (shep && !revive && eb.IsLiveObject(shep) && eb.IsA(shep, "BioPawn")) eb.SetMin1Health(shep, false);
    LogLine(std::string("Shepard is as usual again (") + why + ")");
}

void PortSolo::Protect(APawn* shep, double now) {
    EngineBridge& eb = EngineBridge::Get();
    if (!eb.InMission() || PortRevive::Get().HostDowned() || eb.IsDead(shep)) return;   // a forced down (the revive test) runs its course
    eb.SetMin1Health(shep, true);
    if (now < m_healthMs) return;
    m_healthMs = now + 250.0;
    const float maxH = eb.GetMaxHealth(shep);
    if (maxH > 0.0f && eb.GetHealth(shep) < maxH * 0.5f) eb.SetHealth(shep, maxH);
}

bool PortSolo::SomebodyAtHost(APawn* me, double now) {
    // The host's window has the focus and this PC had input: the keyboard and the mouse. On one PC the player's copy has the focus.
    LASTINPUTINFO li{ sizeof(li), 0 };
    if (Gamepad::GameFocused() && GetLastInputInfo(&li) && GetTickCount() - li.dwTime < static_cast<DWORD>(kAtHostMs)) return true;
    // A controller doesn't count as input for Windows: its buttons, or Shepard walking without us
    if (Gamepad::Get().Connected()) {
        const FVector v = me ? EngineBridge::Get().Velocity(me) : FVector();
        if (Gamepad::Get().ButtonsAnyThread() != 0 || (std::hypot(v.X, v.Y) > 60.0f && now - m_movedMs > 1500.0)) m_driveMs = now;
    }
    return m_driveMs > 0 && now - m_driveMs < kAtHostMs;
}

// The first player who has a body in this map: in a mission its squadmate as our game has it, in a hub the place it sent last
bool PortSolo::PlayerSpot(uint8_t& slot, FVector& at, int32_t& yaw) {
    EngineBridge& eb = EngineBridge::Get();
    PortSquad& sq = PortSquad::Get();
    for (uint8_t s = 1; s < kMaxPlayers; ++s) {
        FRotator rot;
        if (!NetManager::Get().IsSlotReady(s) || !sq.RecentPosition(s, at, 1500.0) || !sq.RecentRotation(s, rot, 1500.0)) continue;
        yaw = rot.Yaw;
        if (eb.InMission()) {
            if (sq.ClaimOf(s) == 0 || PortBorrow::Get().IsLent(s)) continue;
            APawn* p = sq.FindCompanion(sq.ClaimOf(s));
            if (!p || !eb.IsLiveObject(p) || eb.IsPendingKill(p)) continue;
            at = eb.Location(p);
            yaw = eb.Rotation(p).Yaw;
        }
        if (at.Size() < 5.0f) continue;            // the origin: a body parked for a scene
        slot = s;
        return true;
    }
    return false;
}

bool PortSolo::FloorUnder(APawn* me, const FVector& at, float& z, UObject** what) {
    constexpr float half = 15.0f;
    Parms::ActorTrace t{};
    t.TraceStart = { at.X, at.Y, at.Z + 20.0f };
    t.TraceEnd = { at.X, at.Y, at.Z - 250.0f };
    t.Extent = { half, half, half };
    if (what) *what = nullptr;
    if (!EngineBridge::Get().Call(me, "Trace", "Actor", &t) || !t.ReturnValue || t.HitLocation.Z > at.Z + 19.0f) return false;
    z = t.HitLocation.Z - half;
    if (what) *what = static_cast<UObject*>(t.ReturnValue);
    return true;
}

// Spots around the player (behind first), each with nothing of the level between it and them and a floor at about their height
bool PortSolo::PutBesidePlayer(APawn* me, const FVector& at, int32_t yaw, const char* why, double now) {
    EngineBridge& eb = EngineBridge::Get();
    const PortGame::SoloSupport* su = PortGame::GetSoloSupport();
    m_putMs = m_movedMs = now;
    m_trail.clear();
    m_fails = 0;
    if (su->leaveCover) su->leaveCover(me);
    const float before = (eb.Location(me) - at).Size();
    const float hh = su->halfHeight(me);
    const double a = yaw * (3.14159265358979 / 32768.0);
    static const float kSpots[][2] = { { -130, 0 }, { -110, 90 }, { -110, -90 }, { 0, 130 }, { 0, -130 }, { 130, 0 }, { -80, 0 }, { 0, 80 }, { 0, -80 }, { 80, 0 },
                                       { -220, 0 }, { 0, 220 }, { 0, -220 } };   // forward, right of the player's facing
    int tried = 0;
    bool ok = false;
    for (const auto& k : kSpots) {
        const FVector c(at.X + static_cast<float>(std::cos(a) * k[0] - std::sin(a) * k[1]), at.Y + static_cast<float>(std::sin(a) * k[0] + std::cos(a) * k[1]), at.Z);
        Parms::ActorTrace t{};
        t.TraceStart = { at.X, at.Y, at.Z };
        t.TraceEnd = { c.X, c.Y, c.Z };
        float z = 0;
        if (!eb.Call(me, "Trace", "Actor", &t) || t.ReturnValue || !FloorUnder(me, c, z, nullptr) || std::fabs(z + hh - at.Z) > 120.0f) continue;
        ++tried;
        Parms::SetLocation loc{ { c.X, c.Y, z + hh + 2.0f }, 0 };
        if (eb.Call(me, "SetLocation", "Actor", &loc) && loc.ReturnValue) { ok = true; break; }
    }
    if (ok) Field<FVector>(me, Actor_Velocity) = FVector();
    ++m_puts;
    SoloLog("Shepard put beside Player " + std::to_string(m_slot + 1) + " from " + std::to_string(static_cast<int>(before)) + " units (" + why + "): " +
            (ok ? "OK, spot " + std::to_string(tried) : tried ? "REFUSED at " + std::to_string(tried) + " spots" : std::string("NO spot with a floor and a clear way")));
    return ok;
}

void PortSolo::Follow(APawn* me, const FVector& at, int32_t yaw, bool floor, UObject* floorActor, double now) {
    EngineBridge& eb = EngineBridge::Get();
    const PortGame::SoloSupport* su = PortGame::GetSoloSupport();
    const FVector mine = eb.Location(me);
    const float dist = (mine - at).Size();
    if (m_rejoin) {                                // after a pause: go on from the nearest step of the path, if one is near
        m_rejoin = false;
        size_t best = m_trail.size();
        float bestD = 400.0f;
        for (size_t i = 0; i < m_trail.size(); ++i) {
            const float d = (m_trail[i] - mine).Size();
            if (d <= bestD) { bestD = d; best = i; }
        }
        if (best < m_trail.size()) m_trail.erase(m_trail.begin(), m_trail.begin() + static_cast<std::ptrdiff_t>(best));
        else if (dist > kJump) { if (floor) PutBesidePlayer(me, at, yaw, "after a pause", now); return; }
        else m_trail.clear();
    }
    const bool still = now - m_stillMs > 1500.0;
    // Lifts and other movers: Shepard has to be on it before it goes, and then stands still on it
    if (floorActor && eb.IsA(floorActor, "InterpActor")) {
        const FVector fa = eb.Location(static_cast<AActor*>(floorActor));
        const bool moving = floorActor == m_floorActor && (fa - m_floorAt).Size() > 0.5f;
        if (floorActor != m_floorActor) m_standTries = 0;
        m_floorActor = floorActor;
        m_floorAt = fa;
        const bool aboard = Field<UObject*>(me, Actor_Base) == floorActor;
        if (moving) m_trail.clear();
        if (moving && aboard) return;
        if (!aboard && (moving || still) && now - m_putMs > 1500.0 && m_standTries < 3) {
            ++m_standTries;
            PutBesidePlayer(me, at, yaw, moving ? "the player's floor moves" : "onto the player's platform", now);
            return;
        }
        if (moving) return;
    } else { m_floorActor = nullptr; m_standTries = 0; }

    if (m_trail.empty()) {
        if (dist < kJump) { m_farMs = 0; return; }
        if (m_farMs <= 0) m_farMs = now;
        if (now - m_farMs > 1000.0 && now - m_putMs > 3000.0 && floor) { m_farMs = 0; PutBesidePlayer(me, at, yaw, "too far", now); }
        return;
    }
    m_farMs = 0;
    const float want = still ? kBehindStill : kBehind;
    const float length = (m_trail.front() - mine).Size() + kStep * static_cast<float>(m_trail.size() - 1) + (m_trail.back() - at).Size();
    if (length <= want || (m_trail.front() - at).Size() < 100.0f) return;
    if (su->leaveCover && su->leaveCover(me)) return;
    const int steps = length > 1500.0f ? 3 : 1;    // one a tick is faster than anybody runs
    for (int i = 0; i < steps && !m_trail.empty(); ++i) {
        const FVector to = m_trail.front();
        Parms::SetLocation loc{ { to.X, to.Y, to.Z }, 0 };
        const bool ok = eb.Call(me, "SetLocation", "Actor", &loc) && loc.ReturnValue != 0;
        m_movedMs = now;
        if (ok) { m_trail.pop_front(); m_fails = 0; ++m_steps; continue; }
        ++m_fails;                                 // something stands there: wait a little, then the next step
        if (m_fails % 10 == 0) m_trail.pop_front();
        if (m_fails >= 60 && floor) PutBesidePlayer(me, at, yaw, "the path is blocked", now);
        break;
    }
}

// The user, 30 Dec ("Yes."): nobody is at the host to help, so a player's downed squadmate gets up after 15 s
void PortSolo::GetUpTick(double now) {
    EngineBridge& eb = EngineBridge::Get();
    PortSquad& sq = PortSquad::Get();
    const PortGame::SoloSupport* su = PortGame::GetSoloSupport();
    if (!s_getUp.load() || !su->raise || !eb.InMission() || PortGame::GameOver()) { for (Down& d : m_down) d = Down{}; return; }
    for (uint8_t s = 1; s < kMaxPlayers; ++s) {
        Down& d = m_down[s];
        const uint8_t id = sq.ClaimOf(s);
        APawn* p = NetManager::Get().IsSlotReady(s) && id && !PortBorrow::Get().IsLent(s) ? sq.FindCompanion(id) : nullptr;
        const bool down = p && eb.IsLiveObject(p) && !eb.IsPendingKill(p) && eb.IsDownOrDead(p);
        if (!down) {
            if (d.pawn && d.pawn == p) SoloLog("Player " + std::to_string(s + 1) + "'s squadmate is up again after " + std::to_string(static_cast<int>((now - d.sinceMs) / 1000.0)) + " s");
            d = Down{};
            continue;
        }
        if (d.pawn != p) {
            d = Down{};
            d.pawn = p;
            d.sinceMs = now;
            SoloLog("Player " + std::to_string(s + 1) + "'s " + eb.NameWithNumber(p) + " is down: up by itself in 15 s");
        }
        if (now - d.sinceMs < kGetUpMs || now - d.askedMs < 2000.0) continue;
        d.askedMs = now;
        const bool took = su->raise(p);
        if (++d.asks <= 5) SoloLog("Player " + std::to_string(s + 1) + "'s " + eb.NameWithNumber(p) + " asked to get up: " + (took ? "accepted" : "refused, again in 2 s"));
    }
}

void PortSolo::BringHere() {
    EngineBridge& eb = EngineBridge::Get();
    APawn* me = eb.PlayerPawn();
    const int mode = eb.CurrentGameMode();
    const PortGame::SoloSupport* su = PortGame::GetSoloSupport();
    FVector at; int32_t yaw = 0; float z = 0;
    std::string no;
    if (!On() || !su) no = "the mode is off";
    else if (!eb.WorldSettled() || !me || !eb.IsLiveObject(me) || !eb.IsA(me, "BioPawn")) no = "Shepard isn't on foot in a map";
    else if (PortGame::IsConversationMode(mode) || PortGame::IsCinematicMode(mode) || PortSquad::Get().HostInCinematic()) no = "a scene or conversation runs";
    else if (su->busy && su->busy(me, no)) {}
    else if (!PlayerSpot(m_slot, at, yaw)) no = "no player with a body in this map";
    else if (!FloorUnder(me, at, z, nullptr)) no = "nothing is loaded here where the player stands";
    if (!no.empty()) { LogLine("bring Shepard here: no: " + no); return; }
    PutBesidePlayer(me, at, yaw, "asked for", EngineBridge::NowMs());
}

void PortSolo::Tick() {
    if (!s_on.load()) return;
    if (!On()) { SetOn(false, "we aren't the host"); return; }
    EngineBridge& eb = EngineBridge::Get();
    const PortGame::SoloSupport* su = PortGame::GetSoloSupport();
    const double now = EngineBridge::NowMs();
    if (eb.WorldEpoch() != m_epoch) {              // nothing of the last world is read again
        m_epoch = eb.WorldEpoch();
        m_passivePawn = nullptr;
        m_floorActor = nullptr;
        for (Down& d : m_down) d = Down{};
        m_trail.clear();
        m_haveLast = false;
        m_rejoin = true;
        m_fallMs = m_actionMs = m_farMs = m_noFloorMs = 0;
        m_quietUntilMs = now + 3000.0;
    }
    APawn* me = eb.PlayerPawn();
    if (!eb.InGame() || !eb.WorldSettled() || !me || !eb.IsLiveObject(me)) {
        SetState(State::Waiting, "waiting: no settled map");
        m_haveLast = false;
        m_trail.clear();
        m_rejoin = true;
        return;
    }
    const bool onFoot = eb.IsA(me, "BioPawn");
    const bool atHost = SomebodyAtHost(me, now);
    if (onFoot) { Protect(me, now); SetPassive(me, !atHost); }
    GetUpTick(now);

    // The player's path is kept through our pauses
    FVector at; int32_t yaw = 0; float floorZ = 0; uint8_t slot = 0; UObject* floorActor = nullptr;
    const bool havePlayer = PlayerSpot(slot, at, yaw);
    bool floor = false;
    FVector spot = at;                             // where Shepard would stand in the player's place
    if (havePlayer && onFoot) {
        floor = FloorUnder(me, at, floorZ, &floorActor);
        if (slot != m_slot || !m_haveLast || (at - m_lastAt).Size() > kJump) { m_trail.clear(); m_stillAt = at; m_stillMs = now; m_slot = slot; }
        m_lastAt = at;
        m_haveLast = true;
        if ((at - m_stillAt).Size() > 30.0f) { m_stillAt = at; m_stillMs = now; }
        if (floor) {
            const FVector step(at.X, at.Y, floorZ + su->halfHeight(me) + 2.0f);
            const float mine = (step - eb.Location(me)).Size();
            spot = step;
            if (m_trail.empty() ? mine >= kStep && (mine < kJump || atHost) : (step - m_trail.back()).Size() >= kStep) m_trail.push_back(step);
            if (m_trail.size() > kTrailMax) { m_trail.clear(); m_rejoin = true; }
        }
    } else m_haveLast = false;

    const int mode = eb.CurrentGameMode();
    const uint8_t phys = Field<uint8_t>(me, Actor_Physics);
    State st = State::Following;
    std::string why, busy;
    double quiet = 1000.0;
    if (PortGame::IsConversationMode(mode) || PortGame::IsCinematicMode(mode) || PortSquad::Get().HostInCinematic()) {
        st = State::Scene; why = "waiting: a scene or conversation runs here"; quiet = 4000.0;   // the players are put beside us first
    }
    else if (PortGame::GameOver()) { st = State::Waiting; why = "waiting: the mission failed; load a save at the host"; }
    else if (PortRevive::Get().HostDowned() || eb.IsDead(me)) { st = State::Waiting; why = "waiting: Shepard is down"; }
    else if (!onFoot || PortGame::SpecialSectionName(mode)) { st = State::Waiting; why = "waiting: Shepard is in a vehicle"; }
    else if (su->busy && su->busy(me, busy)) { st = State::Waiting; why = "waiting: " + busy; }
    else if (mode != 0) { st = State::Waiting; why = std::string("waiting: a menu is open here (game mode ") + PortGame::ModeName(mode) + ")"; }
    else if (s_paused.load()) { st = State::Paused; why = "following is paused (button)"; }
    else if (atHost) { st = State::AtHost; why = "somebody plays Shepard here; following waits until 15 s after the last input"; }
    else if (!havePlayer) { st = State::NoPlayer; why = "waiting: no player has a body in this map"; }
    if (st != State::Following) {
        SetState(st, why);
        m_quietUntilMs = std::max(m_quietUntilMs, now + quiet);
        m_rejoin = true;
        m_fallMs = m_actionMs = 0;
        return;
    }
    if (now < m_quietUntilMs) return;
    // The engine moves Shepard itself (a climb, a fall, a hit): not in the middle of it, but not for ever either
    if (phys != Physics_Walking && phys != kPhysFalling) { m_fallMs = 0; SetState(State::Waiting, "waiting: something else moves Shepard (physics " + std::to_string(phys) + ")"); m_rejoin = true; return; }
    if (phys == kPhysFalling && now - m_movedMs > 500.0) {
        if (m_fallMs <= 0) m_fallMs = now;
        if (now - m_fallMs > 3000.0 && floor) { m_fallMs = 0; PutBesidePlayer(me, at, yaw, "Shepard falls", now); }
        return;
    }
    m_fallMs = 0;
    if (su->acting && su->acting(me)) {
        if (m_actionMs <= 0) m_actionMs = now;
        if (now - m_actionMs < 5000.0) return;
    } else m_actionMs = 0;
    if (floor) m_noFloorMs = 0;
    if (!floor && m_trail.empty() && (eb.Location(me) - at).Size() > kJump) {
        if (m_noFloorMs <= 0) m_noFloorMs = now;
        if (now - m_noFloorMs < 500.0) return;     // levels come and go for a moment after an elevator ride
        SetState(State::NoFloor, "the player stands where nothing is loaded here (another deck?); Shepard stays");
        return;
    }
    SetState(State::Following, "Shepard follows Player " + std::to_string(m_slot + 1));
    Follow(me, spot, yaw, floor, floorActor, now);
    if (now >= m_reportMs) {
        if (m_reportMs > 0 && (m_steps || m_puts))
            SoloLog("last minute: " + std::to_string(m_steps) + " steps along the path, " + std::to_string(m_puts) + " puts; Shepard is " +
                    std::to_string(static_cast<int>((eb.Location(me) - at).Size())) + " units from the player");
        m_steps = m_puts = 0;
        m_reportMs = now + 60000.0;
    }
}

void PortSolo::Probe(const std::string& a) {
    if (a == "on" || a == "off") SetOn(a == "on", "probe");
    else if (a == "pause" || a == "resume") SetFollowPaused(a == "pause");
    else if (a == "here") BringHere();
    else if (a == "down") { if (On()) PortRevive::Get().ProbeDown(); else LogLine("down: the mode is off"); }
    else if (a == "getup on" || a == "getup off") SetGetUp(a == "getup on");
    else if (a != "status") { LogLine("solo on|off|pause|resume|here|down|getup on|getup off|status"); return; }
    LogLine(std::string("status: ") + (s_on.load() ? "on" : "off") + "; " + StateTextAnyThread() + "; path " + std::to_string(m_trail.size()) +
            " steps; up after 15 s: " + (s_getUp.load() ? "on" : "off"));
}

} // namespace ME3Coop
