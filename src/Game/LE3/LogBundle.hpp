#pragma once
// Log bundle (v0.6.0, roadmap stage 1 item 13).
//
// One button (Diagnostics) writes Logs\ME3LECoop_bundle_<date>_<time>.zip with ME3LECoop.log,
// ME3LECoop.prev.log, bink2w64_proxy.log, the newest ME3LECoop_*.dmp (+ .crash.txt), a session.txt
// (versions, map, role, DLC list, settings) and, on a client, the host's log: the client asks with
// LogRequest; the host, if it shares its log (setting), answers with the last 2 MB. The bundle is
// written after the host's answer or after 10 s without one. Gathering runs on the game thread;
// reading files and writing the zip run on a worker thread (no engine access there).

#include <cstdint>
#include <string>
#include <vector>

#include "Network/PacketDefs.hpp"

namespace ME3Coop {

class LogBundle {
public:
    static LogBundle& Get();
    void Initialize();                 // packet handlers
    void Request();                    // game thread: start a bundle
    void Tick();                       // game thread: host-log timeout
    bool Busy() const { return m_waitingForHost; }

private:
    LogBundle() = default;
    void HandleRequest(uint8_t fromSlot);
    void HandleResponse(const uint8_t* data, size_t size);
    void Write(std::vector<uint8_t> hostLog, const std::string& hostNote);
    std::string SessionText();

    bool m_waitingForHost = false;
    double m_waitUntilMs = 0;
    double m_lastServedMs[kMaxPlayers] = { -1e9, -1e9, -1e9 };
};

} // namespace ME3Coop
