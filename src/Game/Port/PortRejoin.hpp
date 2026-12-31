#pragma once
// PortRejoin (ME1/ME2; the user, 27 Dec: "after a few seconds the mod offers the co-op player a key to join the host; nobody is moved without
// pressing it"; 30 Dec ~12:29: in every game). A level can lock a door behind the host for a fight; a co-op player on the other side of it
// sits the fight out.
//   Client only, nothing new is sent. Offered once all of this held for 10 s: a mission, the host in a fight (shots at the party, or Shepard
//   losing health or shields, in the last 10 s, and a living enemy within 40 m of him), our squadmate up and played by us, more than 15 m from him, with no
//   clear line to him or to a living enemy, and not getting closer. Not in cover, not within 10 s of our own last shot, hit or cast, and not in scenes,
//   talks, menus or the host's special sections.
//   The accept key (F7, or Back + D-pad Up; the host's own answer key, free on a client) puts our squadmate beside our copy of the host's
//   Shepard, only where this game has a floor and a clear line from him; else a line says so and the offer stays.
// Game thread only.
#include <cstdint>
#include <string>

#include "EngineBridge.hpp"

namespace ME3Coop {

struct GameSnapshot;

class PortRejoin {
public:
    static PortRejoin& Get();
    void Tick();                                 // after PortFx and PortCombat: this frame's shots and copies
    void OnSessionEnded();
    void FillSnapshot(GameSnapshot& s) const;
    void Probe(const std::string& args);         // rejoin status | offer (shown now, for 60 s) | press

private:
    PortRejoin() = default;
    bool ShutOut(APawn* me, APawn* host, double now, std::string& why);   // why: what speaks against it
    bool Place(APawn* me, APawn* host, std::string& how);
    void Press(const char* how, double now);
    void Drop(const std::string& why);

    bool m_offered = false, m_keyDown = false;
    double m_sinceMs = 0, m_okMs = 0, m_checkMs = 0, m_forcedUntilMs = 0, m_pressMs = 0, m_failMs = 0;
    double m_hostHurtMs = 0, m_activeMs = 0;
    float m_startDist = 0, m_hostHp = -1, m_myHp = -1;
    uint32_t m_reports = 0;
    std::string m_cast, m_why, m_fail;
    uint64_t m_epoch = 0;
    int m_logs = 0;
};

} // namespace ME3Coop
