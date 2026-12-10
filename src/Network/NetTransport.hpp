#pragma once
// NetTransport: the ONLY code that touches ENet.
//
// * Owns a dedicated network thread that services ENet every few milliseconds, so
//   connections survive loading screens, alt-tab and any stall of the game/render
//   threads (v0.3.x only serviced ENet from IDXGISwapChain::Present).
// * Other threads interact through two mutex-protected queues:
//     - Send*()     -> outgoing queue -> network thread -> enet_peer_send
//     - PollEvents() <- incoming queue <- network thread (connect / disconnect / packet)
// * Every incoming packet is validated against PacketRules (direction, size, handshake)
//   on the network thread; rejected packets never reach game code.
// * Host uses FIXED slots (1 = Player 2, 2 = Player 3). A disconnect frees its slot;
//   other players keep theirs.
//
// No engine or Windows-specific dependencies: tests/ProtocolTests.cpp runs it natively.

#include <atomic>
#include <cstdint>
#include <deque>
#include <functional>
#include <mutex>
#include <random>
#include <string>
#include <thread>
#include <unordered_map>
#include <vector>

#include "Channels.hpp"
#include "P2PBackend.hpp"
#include "PacketDefs.hpp"

typedef struct _ENetHost ENetHost;
typedef struct _ENetPeer ENetPeer;

namespace ME3Coop {

enum class NetRole : uint8_t { None, Host, Client };

constexpr uint8_t kSlotHost = 0;        // on a client, all packets come from slot 0 (the host)
constexpr uint8_t kSlotAllClients = 0xFF;
constexpr uint8_t kSlotNone = 0xFE;

struct NetEvent {
    enum class Kind : uint8_t { Connected, Disconnected, Packet, ConnectFailed };
    Kind kind = Kind::Packet;
    uint8_t slot = kSlotNone;
    uint8_t channel = 0;
    std::vector<uint8_t> data;
};

class NetTransport {
public:
    using LogFn = std::function<void(const std::string&)>;

    NetTransport();
    ~NetTransport();
    NetTransport(const NetTransport&) = delete;
    NetTransport& operator=(const NetTransport&) = delete;

    void SetLogger(LogFn fn) { m_log = std::move(fn); }

    // v0.12.0: a host listens on ENet (enet = true) and/or a P2P backend (Steam) at the same time; one
    // slot table for both. At least one must come up.
    // 2026-11-01 (user, docs/COORDINATOR/DECISIONS.md ~03:00): bindAddress (e.g. "127.0.0.1") limits the ENet socket to one
    // interface; nullptr = every interface (the game). ProtocolTests bind loopback so a new test exe raises no firewall prompt.
    bool StartHost(uint16_t port, IP2PBackend* p2p = nullptr, bool enet = true, const char* bindAddress = nullptr);
    bool Connect(const std::string& host, uint16_t port);
    bool ConnectP2P(IP2PBackend* p2p, uint64_t hostId);  // v0.12.0: client over the P2P backend (Steam ID)
    void Stop();                                   // joins the thread, destroys the ENet host

    // Thread-safe sends. On a client, `slot` is ignored (everything goes to the host).
    void SendTo(uint8_t slot, NetworkChannel ch, const void* data, size_t size, bool reliable);
    void Broadcast(NetworkChannel ch, const void* data, size_t size, bool reliable, uint8_t exceptSlot = kSlotNone);
    template <class T> void SendTo(uint8_t slot, NetworkChannel ch, const T& p, bool reliable) { SendTo(slot, ch, &p, sizeof(T), reliable); }
    template <class T> void Broadcast(NetworkChannel ch, const T& p, bool reliable, uint8_t exceptSlot = kSlotNone) { Broadcast(ch, &p, sizeof(T), reliable, exceptSlot); }

    // Drains everything received since the last call (game thread).
    std::vector<NetEvent> PollEvents();

    // Handshake gating. Host: mark a client slot authenticated after accepting its
    // HandshakeRequest. Client: mark the host authenticated after an accepting response.
    void SetAuthenticated(uint8_t slot, bool value);
    bool IsAuthenticated(uint8_t slot) const;
    void Kick(uint8_t slot);                       // host: disconnect a client slot (after flushing)
    void HardKick(uint8_t slot);                   // v0.11.0: host: drop a slot at once (a crashed client rejoining)
    std::string SlotIp(uint8_t slot) const;        // v0.11.0: the peer's IP as seen at connect ("steam:<id>" over P2P)
    std::string SlotTransport(uint8_t slot) const; // v0.12.0: "IP" or e.g. "Steam, relay" (client: slot 0 = the host)
    bool ListeningEnet() const { return m_listenEnet.load(); }
    bool ListeningP2P() const { return m_listenP2P.load(); }

    NetRole GetRole() const { return m_role.load(); }
    bool IsRunning() const { return m_running.load(); }
    bool IsConnectedToHost() const { return m_clientConnected.load(); }
    bool IsSlotConnected(uint8_t slot) const;
    int ConnectedClientCount() const;
    uint32_t GetRoundTripTime(uint8_t slot) const;
    float GetPacketLoss(uint8_t slot) const;     // v0.6.0: ENet packetLoss / 65536, 0..1
    uint16_t GetPort() const { return m_port; }
    const std::string& GetHostAddress() const { return m_hostAddress; }

    // v0.21.26 (automation plan item 6, DECISIONS 054549c3): network conditioning for tests, off unless set. Every send waits
    // latency + a random 0..jitter ms on the network thread; an unreliable packet is dropped at lossPct (each one its own delay,
    // so they reorder as on a real network); a reliable one keeps its order (ENet guarantees it) and a "lost" one waits two
    // latencies more, as a resend would. Applies to what this side sends: set it on both copies for both directions.
    struct Conditioning { uint32_t latencyMs = 0, jitterMs = 0; float lossPct = 0; };
    void SetConditioning(const Conditioning& c);
    Conditioning GetConditioning() const;
    uint64_t ConditionedDrops() const { return m_condDrops.load(); }
    // v0.21.26 (item 6): a host slot with no connection behind it (the fake third client): it counts as connected, sends to
    // it are dropped, no real join takes it. Add pushes nothing (NetManager runs the join); Remove pushes Disconnected.
    bool AddVirtualSlot(uint8_t slot);
    void RemoveVirtualSlot(uint8_t slot);
    bool IsVirtualSlot(uint8_t slot) const { return slot < kMaxPlayers && (m_virtual.load() & (1u << slot)) != 0; }

    // Stats for the overlay.
    uint64_t RejectedPackets() const { return m_rejected.load(); }
    uint64_t DroppedEvents() const { return m_droppedEvents.load(); }

private:
    struct OutPacket {
        uint8_t target;      // slot or kSlotAllClients
        uint8_t except;
        uint8_t channel;
        bool reliable;
        std::vector<uint8_t> data;
    };

    void ThreadMain();
    void FlushOutgoing();
    void HandleEnetEvents(int firstTimeoutMs);
    void PushEvent(NetEvent&& ev);
    void Log(const std::string& s) const { if (m_log) m_log(s); }
    int SlotOfPeer(ENetPeer* peer) const;
    // v0.12.0 P2P side (network thread only, except the strings under m_inMutex).
    void HandleP2PEvents();
    int SlotOfConn(uint32_t conn) const;
    bool SlotFree(uint8_t s) const { return !m_slots[s] && !m_p2pConn[s] && !IsVirtualSlot(s); }
    void ClearSlot(uint8_t s, bool pushDisconnect, const char* why);
    // v0.18.15 (WORKLIST_2026-10-25 L12.5: after both clients left and rejoined, the host numbered them the other way round): a
    // slot per remote address (IP, or "steam:<id>"), kept 10 min after it leaves. A reconnecting address gets its old slot when
    // free; a new one takes a free slot nobody left in the last 10 min if there is one. Network thread only.
    struct SlotMemory { uint8_t slot = 0; double ms = 0; };
    std::unordered_map<std::string, SlotMemory> m_slotMemory;
    uint8_t PickSlot(const std::string& key);
    // v0.18.8: client only, network thread. ENet (and Steam) channels aren't ordered against each other, so a host
    // broadcast on another channel can beat the HandshakeResponse: hold those (up to kMaxPreAuth) and replay them once
    // the host is authenticated. HoldPreAuth = true when the packet was kept.
    bool HoldPreAuth(uint8_t channel, const uint8_t* data, size_t size);
    void HandleClientPacket(uint8_t channel, const uint8_t* data, size_t size);   // accepted host packet + replay
    static constexpr size_t kMaxPreAuth = 32;
    std::vector<std::pair<uint8_t, std::vector<uint8_t>>> m_preAuth;   // network thread only
    IP2PBackend* m_p2p = nullptr;
    uint32_t m_p2pConn[kMaxPlayers] = {};        // host: the slot's P2P connection (0 = none)
    bool m_p2pUp[kMaxPlayers] = {};              // host: Connected seen (Incoming reserves the slot first)
    uint32_t m_p2pServer = 0;                    // client: the connection to the host
    std::string m_slotVia[kMaxPlayers];          // under m_inMutex: "IP" / "Steam, relay 35 ms"
    std::atomic<bool> m_listenEnet{false}, m_listenP2P{false};

    LogFn m_log;
    std::atomic<NetRole> m_role{NetRole::None};
    std::atomic<bool> m_running{false};
    std::atomic<bool> m_stopRequested{false};
    std::atomic<bool> m_clientConnected{false};
    std::thread m_thread;

    ENetHost* m_host = nullptr;          // touched only by the network thread while running
    ENetPeer* m_serverPeer = nullptr;    // client
    ENetPeer* m_slots[kMaxPlayers] = {}; // host: index 1..2 used
    std::atomic<bool> m_auth[kMaxPlayers] = {};
    std::atomic<uint32_t> m_rtt[kMaxPlayers] = {};
    std::atomic<uint32_t> m_loss[kMaxPlayers] = {};   // ENet packetLoss (ENET_PEER_PACKET_LOSS_SCALE = 65536)
    std::atomic<bool> m_slotConnected[kMaxPlayers] = {};
    std::atomic<uint8_t> m_kickRequest{0};   // bitmask of slots to kick
    std::atomic<uint8_t> m_hardKickRequest{0};   // v0.11.0: bitmask of slots to reset without a goodbye
    std::string m_slotIp[kMaxPlayers];           // v0.11.0: under m_inMutex

    mutable std::mutex m_outMutex;
    std::vector<OutPacket> m_outgoing;
    mutable std::mutex m_inMutex;
    std::deque<NetEvent> m_incoming;

    uint16_t m_port = DEFAULT_COOP_PORT;
    std::string m_hostAddress;
    std::atomic<uint64_t> m_rejected{0};
    std::atomic<uint64_t> m_droppedEvents{0};

    static std::atomic<int> s_enetRefs;

    // v0.21.26 (item 6): conditioning (settings any thread, the queue network thread only) and the virtual slots
    std::atomic<uint32_t> m_condLatency{0}, m_condJitter{0}, m_condLossBp{0};   // loss in basis points (1/100 %)
    std::atomic<uint64_t> m_condDrops{0};
    struct Delayed { double releaseMs; uint64_t seq; OutPacket p; };
    std::vector<Delayed> m_delayed;
    double m_lastReliableRelease = 0;
    uint64_t m_delaySeq = 0;
    std::mt19937 m_rng{12345u};
    std::atomic<uint8_t> m_virtual{0};
};

} // namespace ME3Coop
