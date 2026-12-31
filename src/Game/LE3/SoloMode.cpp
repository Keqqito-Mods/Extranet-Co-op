// SoloMode: see the header.
#include "SoloMode.hpp"

#include <windows.h>

#include <algorithm>
#include <cmath>
#include <cstdio>

#include "Core/Log.hpp"
#include "Network/NetManager.hpp"
#include "CutsceneWatch.hpp"
#include "Gamepad.hpp"
#include "GameState.hpp"
#include "SdkLayout.hpp"
#include "SquadManager.hpp"
#include "WalkBodies.hpp"
#include "WorldSync.hpp"

namespace ME3Coop {
using namespace Sdk;

namespace {
constexpr double kAtHostMs = 15000.0;      // after the last key, mouse move or stick at the host
constexpr float kStep = 60.0f;             // one step of the path
constexpr float kBehind = 260.0f;          // along the path, while the player moves
constexpr float kBehindStill = 130.0f;     // ... and once they stand still
constexpr float kJump = 600.0f;            // a longer move of the player within one tick is a put, not a walk
constexpr size_t kTrailMax = 600;
constexpr uint32_t SFXPawn_bIgnoreTarget = 0x00008000;   // SFXGame_classes.h ASFXPawn, bitfield 0x0FF4
static_assert(SFXPawn_bIgnoreTarget << 3 == SFXPawn_bIsPet, "bIgnoreTarget, bIgnoresPets, bScoreDistributed, bIsPet");
}

std::atomic<bool> SoloMode::s_on{false}, SoloMode::s_paused{false}, SoloMode::s_getUp{true};
std::atomic<uint8_t> SoloMode::s_state{0};

SoloMode& SoloMode::Get() { static SoloMode s; return s; }
bool SoloMode::On() const { return s_on.load() && NetManager::Get().IsHost(); }

const char* SoloMode::StateTextAnyThread() {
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

void SoloMode::SetState(State s, const std::string& why) {
    if (s_state.load() == static_cast<uint8_t>(s) && why == m_why) return;
    s_state.store(static_cast<uint8_t>(s));
    m_why = why;
    if (m_logs++ < 400) Log("SoloMode: " + why);
}

void SoloMode::SetOn(bool on, const char* how) {
    if (on && !NetManager::Get().IsHost()) { Log("SoloMode: refused: only the host can switch it on"); return; }
    if (on == s_on.load()) return;
    s_on.store(on);
    s_paused.store(false);
    m_trail.clear();
    m_haveLast = false;
    m_rejoin = true;
    m_logs = 0;
    if (on) Log(std::string("SoloMode: ON (") + how + "): THIS IS A TEST MODE. Shepard can't be shot dead, follows the player, is no target for enemies, and "
                "players' requests are accepted by themselves. Conversations stay yours.");
    else { Release("switched off"); SetState(State::Off, std::string("off (") + how + ")"); }
}

void SoloMode::SetFollowPaused(bool paused) {
    if (!s_on.load()) return;
    s_paused.store(paused);
    m_rejoin = true;
    Log(std::string("SoloMode: following ") + (paused ? "paused" : "goes on"));
}

void SoloMode::SetGetUp(bool on) {
    if (on == s_getUp.load()) return;
    s_getUp.store(on);
    Log(std::string("SoloMode: a player's downed squadmate ") + (on ? "gets up by itself after 15 s" : "stays down until the host revives it"));
}

void SoloMode::OnSessionEnded() { if (s_on.load()) SetOn(false, "the session ended"); }

void SoloMode::SetPassive(APawn* shep, bool on) {
    EngineBridge& eb = EngineBridge::Get();
    if (on) {
        uint32_t& f = Field<uint32_t>(shep, SFXPawn_Flags0FF4);
        if (m_passivePawn == shep && (f & SFXPawn_bIgnoreTarget)) return;
        if (f & SFXPawn_bIgnoreTarget) return;               // the game's own: not ours to take back
        f |= SFXPawn_bIgnoreTarget;
        m_passivePawn = shep;
        Log("SoloMode: enemies skip " + eb.NameWithNumber(shep) + " as a target");
        return;
    }
    if (!m_passivePawn) return;
    if (eb.IsLiveObject(m_passivePawn) && eb.IsA(m_passivePawn, "SFXPawn")) {
        Field<uint32_t>(m_passivePawn, SFXPawn_Flags0FF4) &= ~SFXPawn_bIgnoreTarget;
        Log("SoloMode: Shepard is a target for enemies again");
    }
    m_passivePawn = nullptr;
}

void SoloMode::Release(const char* why) {
    EngineBridge& eb = EngineBridge::Get();
    SetPassive(nullptr, false);
    // With players in a mission SquadRevive holds the 1-health floor itself (down instead of dead)
    APawn* shep = SquadManager::Get().HostShepardBody();
    const bool revive = eb.InMission() && NetManager::Get().ConnectedClientCount() > 0 && GameState::Get().Settings().hostRevive.load();
    if (shep && !revive && eb.IsLiveObject(shep) && eb.IsA(shep, "SFXPawn")) eb.SetMin1Health(shep, false);
    Log(std::string("SoloMode: Shepard is as usual again (") + why + ")");
}

void SoloMode::Protect(APawn* shep, double now) {
    EngineBridge& eb = EngineBridge::Get();
    if (!eb.InMission() || SquadManager::Get().HostDowned() || eb.IsDead(shep)) return;   // a forced down (the revive test) runs its course
    eb.SetMin1Health(shep, true);
    if (now < m_healthMs) return;
    m_healthMs = now + 250.0;
    const float maxH = eb.GetMaxHealth(shep);
    if (maxH > 0.0f && eb.GetHealth(shep) < maxH * 0.5f) eb.SetHealth(shep, maxH);
}

bool SoloMode::SomebodyAtHost(APawn* me, double now) {
    // The host's window has the focus and this PC had input: the keyboard and the mouse. On one PC the player's copy has the focus.
    LASTINPUTINFO li{ sizeof(li), 0 };
    if (Gamepad::GameFocused() && GetLastInputInfo(&li) && GetTickCount() - li.dwTime < static_cast<DWORD>(kAtHostMs)) return true;
    // A controller doesn't count as input for Windows: its buttons, or Shepard walking without us
    if (Gamepad::Get().Connected()) {
        const FVector v = me ? EngineBridge::Get().Velocity(me) : FVector();
        if (Gamepad::Get().ButtonsAnyThread() != 0 || (v.Size2D() > 60.0f && now - m_movedMs > 1500.0)) m_driveMs = now;
    }
    return m_driveMs > 0 && now - m_driveMs < kAtHostMs;
}

// The first player who has a body in this map: in a mission its squadmate as our game has it, in a hub the place it sent last
bool SoloMode::PlayerSpot(uint8_t& slot, FVector& at, int32_t& yaw) {
    EngineBridge& eb = EngineBridge::Get();
    SquadManager& sm = SquadManager::Get();
    for (uint8_t s = 1; s < kMaxPlayers; ++s) {
        if (!NetManager::Get().IsSlotReady(s) || sm.RemoteAgeMs(s) > 1500.0) continue;
        if (eb.InMission() && !WalkBodies::Get().MissionWalk()) {
            if (sm.ClaimOf(s) == SquadmateID::None || sm.LentToStory(s)) continue;
            APawn* p = sm.PawnForSlot(s);
            if (!p || !eb.IsLiveObject(p) || eb.IsPendingKill(p) || !eb.IsA(p, "Pawn")) continue;
            at = eb.Location(p);
            yaw = eb.Rotation(p).Yaw;
        } else {
            TransformSample t;
            if (!sm.RemoteSample(s, t)) continue;
            at = FVector(t.pos[0], t.pos[1], t.pos[2]);
            yaw = t.yaw;
        }
        slot = s;
        return true;
    }
    return false;
}

bool SoloMode::FloorUnder(APawn* me, const FVector& at, float& z, UObject** what) {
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

bool SoloMode::PutBesidePlayer(APawn* me, const FVector& at, int32_t yaw, const char* why, double now) {
    EngineBridge& eb = EngineBridge::Get();
    m_putMs = m_movedMs = now;
    m_trail.clear();
    m_fails = 0;
    if (Field<UObject*>(me, BioPawn_CurrentLink)) eb.Call(me, "LeaveCover", "BioPawn", nullptr);
    std::string how;
    const float before = (eb.Location(me) - at).Size();
    const bool ok = SquadManager::PutBeside(me, at, yaw, how);
    if (ok) Field<FVector>(me, Actor_Velocity) = FVector();
    ++m_puts;
    if (m_logs++ < 400) Log("SoloMode: Shepard put beside Player " + std::to_string(m_slot + 1) + " from " + std::to_string(static_cast<int>(before)) + " units (" + why + "): " + how);
    return ok;
}

void SoloMode::Follow(APawn* me, const FVector& at, int32_t yaw, bool floor, float floorZ, UObject* floorActor, double now) {
    EngineBridge& eb = EngineBridge::Get();
    const FVector mine = eb.Location(me);
    const float dist = (mine - at).Size();
    if (m_rejoin) {                                // after a pause: go on from the nearest step of the path, if one is near
        m_rejoin = false;
        size_t best = m_trail.size();
        float bestD = 400.0f;
        for (size_t i = 0; i < m_trail.size(); ++i) {
            const float d = (m_trail[i].at - mine).Size();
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
    const float length = (m_trail.front().at - mine).Size() + kStep * static_cast<float>(m_trail.size() - 1) + (m_trail.back().at - at).Size();
    if (length <= want || (m_trail.front().at - at).Size() < 100.0f) return;
    if (Field<UObject*>(me, BioPawn_CurrentLink)) { eb.Call(me, "LeaveCover", "BioPawn", nullptr); return; }
    const int steps = length > 1500.0f ? 3 : 1;    // one a tick is faster than anybody runs
    for (int i = 0; i < steps && !m_trail.empty(); ++i) {
        const FVector to = m_trail.front().at;
        Parms::SetLocation loc{ { to.X, to.Y, to.Z }, 0, 0 };
        const bool ok = eb.Call(me, "SetLocation", "Actor", &loc) && loc.ReturnValue != 0;
        m_movedMs = now;
        if (ok) { m_trail.pop_front(); m_fails = 0; ++m_steps; continue; }
        ++m_fails;                                 // something stands there: wait a little, then the next step
        if (m_fails % 10 == 0) m_trail.pop_front();
        if (m_fails >= 60 && floor) PutBesidePlayer(me, at, yaw, "the path is blocked", now);
        break;
    }
}

void SoloMode::BringHere() {
    EngineBridge& eb = EngineBridge::Get();
    APawn* me = eb.PlayerPawn();
    FVector at; int32_t yaw = 0; float z = 0;
    std::string no;
    if (!On()) no = "the mode is off";
    else if (!eb.WorldSettled() || !me || !eb.IsLiveObject(me) || !eb.IsA(me, "SFXPawn")) no = "Shepard isn't on foot in a map";
    else if (CutsceneWatch::LocalSceneRunning() || WorldSync::Get().LocalConversationRunning()) no = "a scene or conversation runs";
    else if (!PlayerSpot(m_slot, at, yaw)) no = "no player with a body in this map";
    else if (!FloorUnder(me, at, z, nullptr)) no = "nothing is loaded here where the player stands";
    if (!no.empty()) { Log("SoloMode: bring Shepard here: no: " + no); return; }
    PutBesidePlayer(me, at, yaw, "asked for", EngineBridge::NowMs());
}

void SoloMode::Tick() {
    if (!s_on.load()) return;
    if (!On()) { SetOn(false, "we aren't the host"); return; }
    EngineBridge& eb = EngineBridge::Get();
    SquadManager& sm = SquadManager::Get();
    const double now = EngineBridge::NowMs();
    if (eb.WorldEpoch() != m_epoch) {              // nothing of the last world is read again
        m_epoch = eb.WorldEpoch();
        m_passivePawn = nullptr;
        m_floorActor = nullptr;
        m_trail.clear();
        m_haveLast = false;
        m_rejoin = true;
        m_fallMs = m_actionMs = m_farMs = 0;
        m_quietUntilMs = now + 3000.0;
    }
    APawn* me = eb.PlayerPawn();
    if (!eb.WorldSettled() || !me || !eb.IsLiveObject(me)) { SetState(State::Waiting, "waiting: no settled map"); m_haveLast = false; m_trail.clear(); m_rejoin = true; return; }
    APawn* shep = sm.HostShepardBody();
    const bool body = shep && eb.IsLiveObject(shep) && eb.IsA(shep, "SFXPawn");
    const bool atHost = SomebodyAtHost(me, now);
    if (body) { Protect(shep, now); SetPassive(shep, !atHost); }

    // The player's path is kept through our pauses
    FVector at; int32_t yaw = 0; float floorZ = 0; uint8_t slot = 0; UObject* floorActor = nullptr;
    const bool havePlayer = PlayerSpot(slot, at, yaw);
    const bool onFoot = eb.IsA(me, "SFXPawn");
    bool floor = false;
    FVector spot = at;                             // v0.21.268: where Shepard would stand in the player's place
    if (havePlayer && onFoot) {
        floor = FloorUnder(me, at, floorZ, &floorActor);
        if (slot != m_slot || !m_haveLast || (at - m_lastAt).Size() > kJump) { m_trail.clear(); m_stillAt = at; m_stillMs = now; m_slot = slot; }
        m_lastAt = at;
        m_haveLast = true;
        if ((at - m_stillAt).Size() > 30.0f) { m_stillAt = at; m_stillMs = now; }
        if (floor) {
            UObject* cyl = Field<UObject*>(me, Pawn_CylinderComponent);
            const float hh = cyl ? Field<float>(cyl, Cylinder_CollisionHeight) : 90.0f;
            const FVector step(at.X, at.Y, floorZ + hh + 2.0f);
            const float mine = (step - eb.Location(me)).Size();
            spot = step;
            if (m_trail.empty() ? mine >= kStep && (mine < kJump || atHost) : (step - m_trail.back().at).Size() >= kStep) m_trail.push_back({ step });
            if (m_trail.size() > kTrailMax) { m_trail.clear(); m_rejoin = true; }
        }
    } else m_haveLast = false;

    const int mode = eb.CurrentGameMode();
    WorldSync& ws = WorldSync::Get();
    const bool scene = mode == 7 || mode == 8 || mode == 10 || ws.LocalCinematic() || ws.LocalConversationRunning() || CutsceneWatch::LocalSceneRunning();
    const uint8_t phys = Field<uint8_t>(me, Actor_Physics);
    State st = State::Following;
    std::string why;
    double quiet = 1000.0;
    if (scene) { st = State::Scene; why = "waiting: a scene or conversation runs here"; quiet = 4000.0; }   // the players are put beside us first
    else if (CutsceneWatch::Get().MissionFailedShown()) { st = State::Waiting; why = "waiting: the mission failed; load a save at the host"; }
    else if (sm.HostDowned()) { st = State::Waiting; why = "waiting: Shepard is down"; }
    else if (!onFoot || mode == 1 || mode == 2) { st = State::Waiting; why = "waiting: Shepard is on a gun or in a vehicle"; }
    else if (mode != 0 && mode != 18) { st = State::Waiting; why = "waiting: a menu is open here (game mode " + std::to_string(mode) + ")"; }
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
    if (phys != PHYS_Walking && phys != PHYS_Falling) { m_fallMs = 0; SetState(State::Waiting, "waiting: something else moves Shepard (physics " + std::to_string(phys) + ")"); m_rejoin = true; return; }
    if (phys == PHYS_Falling && now - m_movedMs > 500.0) {
        if (m_fallMs <= 0) m_fallMs = now;
        if (now - m_fallMs > 3000.0 && floor) { m_fallMs = 0; PutBesidePlayer(me, at, yaw, "Shepard falls", now); }
        return;
    }
    m_fallMs = 0;
    if (Field<int32_t>(me, BioPawn_CurrentCustomAction) != 0) {
        if (m_actionMs <= 0) m_actionMs = now;
        if (now - m_actionMs < 5000.0) return;
    } else m_actionMs = 0;
    if (floor) m_noFloorMs = 0;
    if (!floor && m_trail.empty() && (eb.Location(me) - at).Size() > kJump) {
        if (m_noFloorMs <= 0) m_noFloorMs = now;
        if (now - m_noFloorMs < 500.0) return;     // v0.21.268: levels come and go for a moment after an elevator ride
        SetState(State::NoFloor, "the player stands where nothing is loaded here (another deck?); Shepard stays");
        return;
    }
    SetState(State::Following, "Shepard follows Player " + std::to_string(m_slot + 1));
    Follow(me, spot, yaw, floor, floorZ, floorActor, now);
    if (now >= m_reportMs) {
        if (m_reportMs > 0 && (m_steps || m_puts))
            Log("SoloMode: last minute: " + std::to_string(m_steps) + " steps along the path, " + std::to_string(m_puts) + " puts; Shepard is " +
                std::to_string(static_cast<int>((eb.Location(me) - at).Size())) + " units from the player");
        m_steps = m_puts = 0;
        m_reportMs = now + 60000.0;
    }
}

void SoloMode::Probe(const std::string& a) {
    if (a == "on" || a == "off") SetOn(a == "on", "probe");
    else if (a == "pause" || a == "resume") SetFollowPaused(a == "pause");
    else if (a == "here") BringHere();
    else if (a == "down") { if (On()) SquadManager::Get().ProbeDownHost(); else Log("SoloMode: down: the mode is off"); }
    else if (a == "getup on" || a == "getup off") SetGetUp(a == "getup on");
    else if (a != "status") { Log("SoloMode: solo on|off|pause|resume|here|down|getup on|getup off|status"); return; }
    Log(std::string("SoloMode: status: ") + (s_on.load() ? "on" : "off") + "; " + StateTextAnyThread() + "; path " + std::to_string(m_trail.size()) +
        " steps; up after 15 s: " + (s_getUp.load() ? "on" : "off"));
}

} // namespace ME3Coop
