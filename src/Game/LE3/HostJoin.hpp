#pragma once
// HostJoin (v0.21.275, D34; the user, 27 Dec: "after a few seconds the mod offers the co-op player a key to join the host; nobody is moved without
// pressing it"; 30 Dec: in every game). ME3's side of ME1's and ME2's PortRejoin, with the same rules:
//   Client only, nothing new is sent. Offered once all of this held for 10 s: a mission, the host in a fight with a living enemy within 40 m of him, our
//   squadmate up and played by us, more than 15 m from him, with no clear line to him or to a living enemy, and not getting closer. Not in cover, not
//   within 10 s of our own last shot, hit or cast, and not in scenes, talks, menus or the host's special sections.
//   The accept key (F7, or Back + D-pad Up; only the host uses it otherwise) puts our squadmate beside our copy of the host's Shepard, only where this
//   game has a floor and a clear line from him; else a line says so and the offer stays.
//   v0.21.280 (E383-1; the user, 30 Dec): the same key when the host has left on a one-way lift without us: 400 units above or below, for 10 s.
//   v0.21.284 (E388-1; the user, 30 Dec): fallen out of the world, we are put beside the host by ourselves, no key; for this case only.
//   v0.21.280 (E415-1): aboard when a one-way lift started and still down there when it has stopped: put onto its platform, once.
// Game thread only.
#include <cstdint>
#include <string>
#include <vector>

#include "EngineBridge.hpp"
#include "KismetSync.hpp"

namespace ME3Coop {

struct GameSnapshot;

class HostJoin {
public:
    static HostJoin& Get();
    void Tick();
    void OnSessionEnded();
    void NoteHostLift(const std::string& path);   // client: the host used a one-way lift (KismetSync)
    void FillSnapshot(GameSnapshot& s) const;
    void Probe(const std::string& args);         // rejoin status | offer (shown now, for 60 s) | press | drop [units] (us under the floor)

private:
    HostJoin() = default;
    bool ShutOut(APawn* me, APawn* host, double now, std::string& why);   // why: what speaks against it
    bool NotNow(APawn* me, APawn* host, std::string& why, bool fallen = false);
    void FallTick(APawn* me, APawn* host, double now);
    void HostTick(double now);
    bool LeftByLift(APawn* me, APawn* host, double now, std::string& why);
    void LiftTick(APawn* me, APawn* host, double now);
    void Press(const std::string& how, double now);
    void Drop(const std::string& why);

    bool m_offered = false, m_keyDown = false;
    double m_sinceMs = 0, m_okMs = 0, m_checkMs = 0, m_forcedUntilMs = 0, m_pressMs = 0, m_failMs = 0, m_activeMs = 0;
    float m_startDist = 0, m_myHp = -1;
    uint64_t m_reports = 0;
    std::string m_cast, m_why;
    uint64_t m_epoch = 0;
    int m_logs = 0;
    bool m_byLift = false;                         // what the offer is for
    double m_liftMs = 0, m_hostMovedMs = 0;
    float m_hostZ = 0;
    std::string m_liftPath;
    struct LiftWatch { KismetSync::LiftSpot spot; FVector last, rest, mine; double stillMs = 0, untilMs = 0; FVector by; bool seen = false, moving = false, aboard = false, refused = false; };
    std::vector<LiftWatch> m_lifts;                // this level's one-way lifts, by their platforms here
    double m_liftScanMs = 0;
    double m_fallMs = 0, m_underMs = 0, m_rescueMs = 0;
    float m_fallZ = 0;
    int m_fallLogs = 0;
};

} // namespace ME3Coop
