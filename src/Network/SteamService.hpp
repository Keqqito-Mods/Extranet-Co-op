#pragma once
// SteamService (v0.12.0, stage 8): optional Steam networking.
//
// * steam_api64.dll is loaded with LoadLibrary from the ASI folder (then the exe folder) and the flat API
//   is resolved with GetProcAddress, so no import library: a missing DLL, Steam not running or an EA app
//   install just leaves Steam off (logged once) and ENet works exactly as before.
// * Callbacks use manual dispatch (Pump), under one mutex, from the network thread while a Steam session
//   runs and from the game thread's Tick otherwise. Nothing here touches engine memory.
// * Backend() is the IP2PBackend NetTransport drives (Steam Networking Sockets P2P, virtual port 0, Steam
//   Datagram Relay for NAT traversal). Peers are authenticated by Steam ID; packets are still validated by
//   PacketRules like ENet's, and the host stays authoritative.
// * Finding each other: rich presence "connect" = "+me3coop_join <host Steam ID>", invites, a cached
//   friends list for the overlay, and join requests (an accepted invite / "Join game" in Steam).

#include <cstdint>
#include "Core/GameInfo.hpp"
#include <mutex>
#include <string>
#include <vector>

#include "P2PBackend.hpp"

namespace ME3Coop {

struct SteamFriendRow {
    uint64_t id = 0;
    std::string name;
    bool playingThisGame = false;   // running ME LE (our app ID)
    bool joinable = false;          // its rich presence has our "+me3coop_join" connect string
    uint64_t joinHost = 0;          // the host ID from that connect string
};

class SteamBackend;

class SteamService {
public:
    static SteamService& Get();

    bool Init();                            // once; any thread except DllMain itself. Logs why Steam stays off.
    bool On() const;
    std::string StatusLine() const;         // "Steam: on, app 1328670, <id> (<name>), relay ..." / "Steam: off (...)"
    uint64_t MySteamId() const;
    std::string PersonaName() const;
    uint32_t AppId() const;
    IP2PBackend* Backend();                 // nullptr while Steam is off

    void Pump();                            // manual callback dispatch (network or game thread)
    struct TickTimes { double callbacksMs = 0, friendsMs = 0; };   // v0.21.261
    void Tick(double nowMs, TickTimes* times = nullptr);                // game thread: pump when no session does, refresh friends

    void SetRichPresence(const std::string& connect, const std::string& status);
    void ClearRichPresence();
    bool Invite(uint64_t friendId);         // InviteUserToGame with our connect string
    void OpenInviteOverlay();
    std::vector<SteamFriendRow> Friends() const;   // cached, refreshed every 3 s by Tick
    uint64_t TakePendingJoin();             // an accepted invite / "Join game" / +me3coop_join on the command line

    static uint64_t ParseJoin(const std::string& connect);   // "+me3coop_join 7656..." -> ID (0 = not ours)
    static constexpr const char* kJoinPrefix = GameInfo::kSteamJoinPrefix;   // v0.16.0: per game

private:
    SteamService() = default;
    friend class SteamBackend;
public:
    struct Impl;   // public so SteamBackend (SteamService.cpp) can hold one; defined only there
private:
    Impl* m = nullptr;
    mutable std::mutex m_mu;
};

} // namespace ME3Coop
