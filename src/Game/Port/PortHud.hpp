#pragma once
// v0.19.0 PortHud (ME1/ME2): ME3's CoopHud (chat, pings, connection stats) on the port modules.
// CoopHud: session HUD features that aren't simulation (v0.6.0, roadmap stage 1 items 9 and 10).
//
//   * Ping marker: the ping key (default G; middle mouse is the game's Cover Turn) marks what the
//     player is aiming at: the game's current selection target, else the crosshair trace point.
//     The marker shows on every screen for 5 s. Rate limit 1 per second per player.
//   * Text chat: Enter opens a one-line input in the overlay; the last 8 messages fade after 10 s.
//
// Both travel client -> host -> everyone. The host stamps the sender's slot and name from the
// connection (never from the packet). Game thread only; the overlay reads the GameSnapshot.

#include <cstdint>
#include <deque>
#include <string>

#include "Network/PacketDefs.hpp"

namespace ME3Coop {

struct GameSnapshot;

class PortHud {
public:
    static PortHud& Get();
    void Initialize();                       // packet handlers
    void Tick();                             // game thread: ping key, expiry
    void SendChat(const std::string& text);  // game thread (queued from the overlay)
    void Ping(const char* why);              // game thread: mark what we aim at
    void FillSnapshot(GameSnapshot& s);
    void OnSessionEnded();

private:
    PortHud() = default;
    void HandleChat(uint8_t fromSlot, const ChatMessagePacket& p);
    void HandlePing(uint8_t fromSlot, const PingMarkerPacket& p);
    void StatsTick(double now);
    ConnectionStatsPacket m_stats{};
    double m_lastStatsMs = 0, m_statsAtMs = 0;
    void AddChat(const std::string& who, const std::string& text, bool system);
    void AddPing(const std::string& who, uint8_t kind, float x, float y, float z);
    bool PickTarget(PingMarkerPacket& p);
    std::string NameOf(uint8_t slot) const;

    struct Line { std::string who, text; double atMs; bool system; };
    struct Mark { std::string who; uint8_t kind; float x, y, z; double atMs; };
    std::deque<Line> m_chat;
    std::deque<Mark> m_pings;
    double m_lastPingMs = -1e9;
    double m_lastRelayPingMs[kMaxPlayers] = { -1e9, -1e9, -1e9 };
    double m_lastRelayChatMs[kMaxPlayers] = { -1e9, -1e9, -1e9 };
    bool m_keyWasDown = false;
};

} // namespace ME3Coop
