#pragma once
// PortSelfUp (ME1/ME2; the user, 29 Dec: "If they are downed during a fight where the host is blocked from helping - have them get up after 15
// seconds"; 30 Dec ~12:29: in every such fight, all three games). A co-op player's squadmate that is down while the host can't help gets up by
// itself 15 s later. The host can't help: the host's Shepard is down or dead, in a vehicle or special section, or has nothing to get a
// squadmate up with (SoloSupport::hostCanRaise; without it ME2 asks for 1 medi-gel, and ME1 has no such case).
// A wait that has begun runs to its end, as in ME3 (v0.21.254); medi-gel still works before. While the host can help, the game's rule stays.
//   Host:   finds the downed squadmates and gets them up (SoloSupport::raise). With the host's Shepard down too, PortRevive doesn't end the
//           game over "every co-op player is down" while one of them gets up before Shepard's time is over.
//   Client: counts the same 15 s for its own screen, from what the host's vitals say. Nothing new is sent, so in ME1 the last case shows no
//           countdown there.
// Game thread only.
#include <cstdint>
#include <string>

#include "Network/PacketDefs.hpp"
#include "EngineBridge.hpp"

namespace ME3Coop {

struct GameSnapshot;

class PortSelfUp {
public:
    static PortSelfUp& Get();
    void Tick();                                       // after PortRevive
    void OnSessionEnded();
    bool SomebodyUpBefore(double deadlineMs) const;    // host; deadline 0 = no limit
    void FillSnapshot(GameSnapshot& s) const;
    bool WaitsFor(uint8_t slot) const { return slot < kMaxPlayers && m_down[slot].pawn && m_down[slot].sinceMs > 0; }   // host: that player's 15 s run
    void HostSaidAlone() { m_hostSaid = true; }        // client, ME1: the host's vitals say we get up by ourselves

private:
    PortSelfUp() = default;
    struct Down { APawn* pawn = nullptr; double sinceMs = 0, askedMs = 0; int asks = 0; };   // since 0: the host can help
    void HostTick(double now);
    void ClientTick(double now);
    bool HostCantHelp(std::string& why) const;
    Down m_down[kMaxPlayers];
    uint64_t m_epoch = 0;
    double m_mySinceMs = 0;                            // client
    bool m_hostSaid = false;                           // client
    int m_logs = 0;
};

} // namespace ME3Coop
