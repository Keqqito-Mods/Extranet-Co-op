#pragma once
// PortSolo (the user, 30 Dec 2026, DECISIONS "a solo test mode"; ME3's SoloMode, for ME1 and ME2): a test tool for playing the co-op
// squadmate alone, on a second copy or PC, with nobody at the host. Host only, off at every start of the game, never saved.
//   * Shepard can't be shot dead or downed; a scripted kill of the level still kills.
//   * Shepard follows the player along the path the player walked, in short steps, so that the host's triggers on it go off; one
//     put-beside when the path is broken. It waits in scenes, talks, menus, vehicles and loads.
//   * The players' requests are accepted after a second, through the same answer as F7. What the host refuses stays refused.
//   * Enemies don't pick Shepard as a target. Somebody at the host plays Shepard as usual: following and that pause until 15 s after
//     the last input there.
//   * A player's downed squadmate gets up after 15 s (its own switch).
// Conversations are left alone (the user answers them at the host). What differs per game is PortGame::SoloSupport; a game that
// registers none doesn't offer the mode. Game thread only, except the *AnyThread readers.

#include <atomic>
#include <cstdint>
#include <deque>
#include <string>

#include "Network/PacketDefs.hpp"
#include "EngineBridge.hpp"

namespace ME3Coop {

class PortSolo {
public:
    enum class State : uint8_t { Off, NoPlayer, Following, AtHost, Paused, Scene, Waiting, NoFloor };
    static PortSolo& Get();
    static bool Available();                       // this game has registered its half
    void Tick();                                   // after PortSquad, PortBorrow and PortRevive
    void OnSessionEnded();
    void SetOn(bool on, const char* how);
    void SetFollowPaused(bool paused);
    void SetGetUp(bool on);
    void BringHere();                              // Shepard beside the player now
    void Probe(const std::string& args);           // solo on|off|pause|resume|here|down|getup on|getup off|status
    bool On() const;                               // on, and we are the host
    static bool OnAnyThread() { return s_on.load(); }
    static bool PausedAnyThread() { return s_paused.load(); }
    static bool GetUpAnyThread() { return s_getUp.load(); }
    static const char* StateTextAnyThread();

private:
    PortSolo() = default;
    struct Down { APawn* pawn = nullptr; double sinceMs = 0, askedMs = 0; int asks = 0; };
    bool PlayerSpot(uint8_t& slot, FVector& at, int32_t& yaw);
    bool FloorUnder(APawn* me, const FVector& at, float& z, UObject** what);
    void Protect(APawn* shep, double now);
    void SetPassive(APawn* shep, bool on);
    void Release(const char* why);
    bool SomebodyAtHost(APawn* me, double now);
    bool PutBesidePlayer(APawn* me, const FVector& at, int32_t yaw, const char* why, double now);
    void Follow(APawn* me, const FVector& at, int32_t yaw, bool floor, UObject* floorActor, double now);
    void GetUpTick(double now);
    void SetState(State s, const std::string& why);
    void SoloLog(const std::string& s) { if (m_logs++ < 400) LogLine(s); }
    static void LogLine(const std::string& s);

    static std::atomic<bool> s_on, s_paused, s_getUp;
    static std::atomic<uint8_t> s_state;
    std::deque<FVector> m_trail;
    uint64_t m_epoch = 0;
    APawn* m_passivePawn = nullptr;
    uint32_t m_passiveOld = 0;                     // the game's own state of what SoloSupport::setPassive changes
    Down m_down[kMaxPlayers];
    uint8_t m_slot = 0;
    FVector m_lastAt{}, m_stillAt{};
    bool m_haveLast = false, m_rejoin = false;
    double m_stillMs = 0, m_quietUntilMs = 0, m_movedMs = 0, m_healthMs = 0, m_putMs = 0, m_farMs = 0, m_fallMs = 0, m_actionMs = 0;
    double m_driveMs = 0, m_reportMs = 0, m_noFloorMs = 0;
    int m_fails = 0, m_standTries = 0, m_steps = 0, m_puts = 0, m_logs = 0;
    UObject* m_floorActor = nullptr;
    FVector m_floorAt{};
    std::string m_why;
};

} // namespace ME3Coop
