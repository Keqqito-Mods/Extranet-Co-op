#pragma once
// NetManager: game-side session logic on top of NetTransport.
//
// * Start/Connect/Disconnect may be called from the overlay (render thread); they only
//   touch the transport, and queue game-state resets onto the game thread.
// * Pump() runs on the game thread once per tick and dispatches every received packet to
//   its registered handler, so handlers can use EngineBridge freely.
// * Handshake (version + optional password) and slot bookkeeping live here.

#include <atomic>
#include <cstdint>
#include <functional>
#include <mutex>
#include <string>
#include <unordered_map>
#include <vector>

#include "NetTransport.hpp"
#include "PacketDefs.hpp"

namespace ME3Coop {

class NetManager {
public:
    static NetManager& Get();

    using Handler = std::function<void(uint8_t fromSlot, const uint8_t* data, size_t size)>;
    void RegisterHandler(PacketType type, Handler handler);

    // Session control (any thread).
    bool StartHost(uint16_t port, const std::string& password, const std::string& playerName = "");
    bool Connect(const std::string& host, uint16_t port, const std::string& password, const std::string& playerName);
    // v0.12.0: join a host over Steam (its Steam ID); the host listens on Steam and/or IP.
    bool ConnectSteam(uint64_t hostSteamId, const std::string& password, const std::string& playerName);
    std::string SlotTransport(uint8_t slot) const { return m_transport.SlotTransport(slot); }   // "IP" / "Steam, relay 35 ms"
    bool HostingOnSteam() const { return m_transport.ListeningP2P(); }
    bool HostingOnIp() const { return m_transport.ListeningEnet(); }
    void ProbeSteam(const std::string& args);   // v0.12.0 probe: status | host | join <id> | friends | invite <id>
    void Disconnect();

    // Game thread.
    void Pump();

    // Single-PC test harness (v0.6.0, game thread). A simulated session makes Role(), IsSlotReady()
    // and ConnectedClientCount() report a host with fake clients (or a client in a slot) while the
    // transport stays stopped, so sends are dropped and InjectPacket() feeds packets into the same
    // dispatch path real ones take. Refused while a real session runs; a real session ends it.
    bool StartSimulation(NetRole role, uint8_t count, std::string& why);   // host: count clients; client: our slot
    void StopSimulation(const char* why);
    bool IsSimulated() const { return m_simRole.load() != static_cast<uint8_t>(NetRole::None); }
    bool InjectPacket(uint8_t fromSlot, const std::vector<uint8_t>& bytes, std::string& why);
    // v0.21.26 (automation plan item 6, DECISIONS 054549c3), game thread:
    //   `netsim [<latency ms> <jitter ms> <loss %> | off]`: this copy's network conditioning now (NetTransport::SetConditioning;
    //       the ini's [Net] SimLatencyMs/SimJitterMs/SimLossPct set it at each session start);
    //   `fakeclient on [slot 2] [name] | off [slot] | status`: a host's fake third client: a virtual slot (NetTransport) that
    //       joins through the real handshake (our own DLC list and password), counts as a connected, handshaken player in
    //       every check, receives nothing (sends to it are dropped), and sends what a recipe injects (`inject ... from=<slot>`
    //       works in a real host session for that slot). Off = it leaves as a disconnect.
    std::string ProbeNet(const std::string& cmd, const std::string& args);
    bool IsFakeClient(uint8_t slot) const { return m_transport.IsVirtualSlot(slot); }

    // Status (any thread).
    NetRole Role() const {
        const uint8_t sim = m_simRole.load();
        return sim ? static_cast<NetRole>(sim) : m_transport.GetRole();
    }
    bool IsHost() const { return Role() == NetRole::Host; }
    bool IsClient() const { return Role() == NetRole::Client; }
    bool IsActive() const { return Role() != NetRole::None; }
    bool IsHandshaken() const { return m_handshaken.load(); }    // client: accepted by host
    uint8_t MySlot() const { return m_mySlot.load(); }           // 0 on host, 1/2 on clients
    int ConnectedClientCount() const;
    bool IsSlotReady(uint8_t slot) const;                        // connected AND handshaken
    uint32_t RoundTripMs() const;
    uint64_t RejectedPackets() const { return m_transport.RejectedPackets(); }
    uint16_t Port() const { return m_transport.GetPort(); }
    const std::string& HostAddress() const { return m_transport.GetHostAddress(); }
    // v0.6.0 names (game thread): host: slot 0 = our name, 1-2 = joined players; our own name anywhere.
    std::string SlotName(uint8_t slot) const;
    std::string LocalName() const;
    void SetLocalName(const std::string& name);   // any thread (the lobby's name field)
    bool NameIsDefault() const;                   // v0.12.0: still the Windows user name (Steam may replace it)

    // Sending (any thread). Host: SendToSlot / Broadcast. Client: SendToHost.
    template <class T> void SendToHost(NetworkChannel ch, const T& p, bool reliable) { m_transport.SendTo(kSlotHost, ch, p, reliable); }
    template <class T> void SendToSlot(uint8_t slot, NetworkChannel ch, const T& p, bool reliable) { m_transport.SendTo(slot, ch, p, reliable); }
    template <class T> void Broadcast(NetworkChannel ch, const T& p, bool reliable, uint8_t except = kSlotNone) { m_transport.Broadcast(ch, p, reliable, except); }
    void SendRawToSlot(uint8_t slot, NetworkChannel ch, const void* d, size_t n, bool reliable) { m_transport.SendTo(slot, ch, d, n, reliable); }
    void BroadcastRaw(NetworkChannel ch, const void* d, size_t n, bool reliable, uint8_t except = kSlotNone) {
        if (n && static_cast<const uint8_t*>(d)[0] == static_cast<uint8_t>(PacketType::EnemySnapshotSync)) ++m_txSnapshots;
        m_transport.Broadcast(ch, d, n, reliable, except);
    }

    // v0.6.0 connection stats (item 12). Game thread; rates are per second, refreshed once a second.
    float PacketLoss(uint8_t slot) const { return m_transport.GetPacketLoss(slot); }
    uint32_t RoundTripTo(uint8_t slot) const { return m_transport.GetRoundTripTime(slot); }
    int RxTransformRate(uint8_t slot) const { return slot < kMaxPlayers ? m_rxTransformRate[slot] : 0; }
    int RxSnapshotRate() const { return m_rxSnapshotRate; }   // client: enemy snapshot chunks from the host
    int TxSnapshotRate() const { return m_txSnapshotRate; }   // host: enemy snapshot chunks sent

private:
    NetManager();
    void HandleHandshakeRequest(uint8_t slot, const uint8_t* data, size_t size);
    void HandleHandshakeResponse(const uint8_t* data, size_t size);
    void Dispatch(uint8_t slot, const uint8_t* data, size_t size);   // one received packet (game thread)
    void OnSessionEnded(const std::string& reason);
    void ApplyConditioningFromConfig();   // v0.21.26 (item 6)
    static void CleanUpAfterSession(bool wasClient, const std::string& reason);   // game thread

    NetTransport m_transport;
    std::unordered_map<uint8_t, Handler> m_handlers;
    std::atomic<bool> m_handshaken{false};
    std::atomic<uint8_t> m_mySlot{0};
    uint64_t m_passwordHash = 0;
    // v0.11.0: rejoin after the host dropped our stale slot ("[rejoin]" rejection): connect again with the
    // same address, port, password and name.
    std::string m_lastHost, m_lastPassword;
    uint16_t m_lastPort = 0;
    double m_rejoinAtMs = 0;
    uint64_t m_lastSteamHost = 0;                    // v0.12.0: rejoin over Steam when the last join was
    double m_nextPresenceMs = 0;                     // v0.12.0: host rich presence refresh
    std::string m_playerName = "Co-op Player";       // guarded by m_nameMutex (set from the overlay thread)
    std::string m_defaultName = "Co-op Player";      // v0.12.0: what the constructor picked
    mutable std::mutex m_nameMutex;
    std::string m_slotNames[kMaxPlayers];
    std::atomic<uint8_t> m_simRole{0};               // NetRole while simulating, else None
    std::atomic<uint8_t> m_simReady{0};              // simulated host: bit per ready client slot
    // v0.6.0 per-second counters (game thread)
    void CountRates();
    int m_rxTransforms[kMaxPlayers] = {}, m_rxTransformRate[kMaxPlayers] = {};
    int m_rxSnapshots = 0, m_rxSnapshotRate = 0, m_txSnapshots = 0, m_txSnapshotRate = 0;
    double m_rateWindowMs = 0;
};

} // namespace ME3Coop
