#pragma once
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

class CoopHud {
public:
    static CoopHud& Get();
    void Initialize();                       // packet handlers
    void Tick();                             // game thread: ping key, expiry
    void SendChat(const std::string& text, bool showHere = true);  // game thread (queued from the overlay); v0.18.53: showHere false = for the others only
    // v0.18.34 (WORKLIST_2026-10-31b, the user: everything the mod would put in the chat becomes a pop-up): a notice for our
    // own screen. wait: it stays up until something newer comes (or the status that made it changes); else holdMs.
    void Notify(const std::string& text, bool wait, double holdMs = 4000.0, const char* source = "co-op");
    void EndSaveWait();                      // v0.21.178 (004113): client: the host saved, so its "can't save for you yet" box is over
    void Ping(const char* why);              // game thread: mark what we aim at
    void FillSnapshot(GameSnapshot& s);
    void OnSessionEnded();

private:
    CoopHud() = default;
    void HandleChat(uint8_t fromSlot, const ChatMessagePacket& p);
    void HandlePing(uint8_t fromSlot, const PingMarkerPacket& p);
    void StatsTick(double now);
    // v0.18.34 (WORKLIST_2026-10-31b I1-I3)
    struct Notice { std::string text; bool wait = false; double holdMs = 4000.0; bool fromStatus = false; std::string source; };
    std::deque<Notice> m_noticeQueue;
    Notice m_notice;                         // the one shown now
    double m_noticeShownMs = 0;
    bool m_noticeShowing = false;
    Notice m_pendingStatus;                  // a status waits kStatusQuietMs before it shows (a replacement drops it)
    double m_pendingStatusMs = 0;
    bool m_hasPendingStatus = false;
    uint32_t m_statusSeqSeen = 0;
    uint64_t m_noticeEpoch = 0;
    void NoticeTick(double now);
    void StatusTick(double now);
    void ShowNext(double now);
    static bool IsWaitStatus(const std::string& s);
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
