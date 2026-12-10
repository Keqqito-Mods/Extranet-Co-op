#pragma once
// IP2PBackend (v0.12.0, stage 8): a peer-to-peer connection provider that NetTransport drives on its
// network thread next to ENet. SteamBackend (SteamService.cpp) is the real one; tests/ProtocolTests.cpp
// has an in-memory fake. NetTransport owns the slot table for both, so fixed slots, kick, hard kick,
// rejoin and PacketRules validation are the same whichever way a player came in.
//
// Threading: every method is called on NetTransport's network thread, except Shutdown(), which is also
// called by NetTransport::Stop() after that thread has ended. Implementations must not touch engine
// memory. No Steam headers here: this file is compiled into the native protocol tests.

#include <cstddef>
#include <cstdint>
#include <string>
#include <vector>

namespace ME3Coop {

struct P2PEvent {
    enum class Kind : uint8_t {
        Incoming,    // host: a peer asks to connect (call Accept or Close)
        Connected,   // the connection is up (both sides)
        Closed,      // closed by the peer or a problem; the backend has already freed it
        Message      // data from a connected peer
    };
    Kind kind = Kind::Message;
    uint32_t conn = 0;            // backend connection handle (never 0 for a live one)
    uint64_t peer = 0;            // the peer's identity (Steam ID)
    uint8_t channel = 0;          // NetworkChannel the sender used
    std::vector<uint8_t> data;    // Message payload
    std::string why;              // Closed: the reason, for the log
};

class IP2PBackend {
public:
    virtual ~IP2PBackend() = default;
    virtual const char* Name() const = 0;                       // "Steam"
    virtual bool Listen() = 0;                                  // host: accept incoming connections
    virtual uint32_t Connect(uint64_t peer) = 0;                // client: 0 = could not start
    virtual void Accept(uint32_t conn) = 0;                     // host: take an Incoming connection
    virtual void Close(uint32_t conn, bool linger, const char* why) = 0;   // no Closed event follows
    virtual bool Send(uint32_t conn, uint8_t channel, const uint8_t* data, size_t size, bool reliable) = 0;
    virtual void Poll(std::vector<P2PEvent>& out) = 0;          // events since the last call
    virtual bool Stats(uint32_t conn, uint32_t& rttMs, float& loss) = 0;   // loss 0..1
    virtual std::string Describe(uint32_t conn) = 0;            // e.g. "relay" or "direct"
    virtual void Shutdown() = 0;                                // stop listening, close everything
};

} // namespace ME3Coop
