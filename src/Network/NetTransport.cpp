#include "NetTransport.hpp"
#include "PacketRules.hpp"

#include <enet/enet.h>
#include <algorithm>
#include <chrono>
#include <cstring>

namespace ME3Coop {

std::atomic<int> NetTransport::s_enetRefs{0};

namespace {
constexpr size_t kMaxIncomingEvents = 8192;
constexpr enet_uint32 kTimeoutLimit = 32;
constexpr enet_uint32 kTimeoutMinMs = 15000;
constexpr enet_uint32 kTimeoutMaxMs = 60000;
constexpr int kServiceIntervalMs = 4;

void* SlotToData(uint8_t slot) { return reinterpret_cast<void*>(static_cast<uintptr_t>(slot) + 1); }
}

NetTransport::NetTransport() = default;

NetTransport::~NetTransport() { Stop(); }

bool NetTransport::StartHost(uint16_t port, IP2PBackend* p2p, bool enet, const char* bindAddress) {
    Stop();
    for (auto& a : m_auth) a.store(false);
    for (auto& c : m_slotConnected) c.store(false);
    for (auto& p : m_slots) p = nullptr;
    for (auto& c : m_p2pConn) c = 0;
    for (auto& u : m_p2pUp) u = false;
    if (enet) {
        if (s_enetRefs.fetch_add(1) == 0 && enet_initialize() != 0) {
            s_enetRefs.fetch_sub(1);
            Log("NetTransport: enet_initialize failed");
        } else {
            ENetAddress addr{};
            addr.host = ENET_HOST_ANY;
            addr.port = port;
            if (bindAddress && enet_address_set_host_ip(&addr, bindAddress) != 0) {
                Log(std::string("NetTransport: bad bind address ") + bindAddress + "; not hosting on ENet");
                addr.host = ENET_HOST_BROADCAST;   // marks the failure below
            }
            // A couple of spare peers so a third client gets a clean "session full" instead of silence.
            m_host = addr.host == ENET_HOST_BROADCAST ? nullptr : enet_host_create(&addr, kMaxClients + 2, CH_COUNT, 0, 0);
            if (!m_host) {
                Log("NetTransport: could not bind UDP port " + std::to_string(port) + " (already in use?)");
                if (s_enetRefs.fetch_sub(1) == 1) enet_deinitialize();
            }
        }
    }
    // v0.12.0: the P2P listen socket (Steam) next to ENet.
    m_p2p = nullptr;
    if (p2p) {
        if (p2p->Listen()) m_p2p = p2p;
        else Log(std::string("NetTransport: could not listen on ") + p2p->Name());
    }
    if (!m_host && !m_p2p) return false;
    m_listenEnet.store(m_host != nullptr);
    m_listenP2P.store(m_p2p != nullptr);
    m_auth[kSlotHost].store(true);
    m_port = port;
    m_role.store(NetRole::Host);
    m_stopRequested.store(false);
    m_running.store(true);
    m_thread = std::thread(&NetTransport::ThreadMain, this);
    Log(std::string("NetTransport: hosting") + (m_host ? " on UDP " + std::to_string(port) : std::string()) +
        (m_host && m_p2p ? " and" : "") + (m_p2p ? std::string(" on ") + m_p2p->Name() + " P2P" : std::string()));
    return true;
}

bool NetTransport::Connect(const std::string& hostName, uint16_t port) {
    Stop();
    if (s_enetRefs.fetch_add(1) == 0 && enet_initialize() != 0) {
        s_enetRefs.fetch_sub(1);
        Log("NetTransport: enet_initialize failed");
        return false;
    }
    m_host = enet_host_create(nullptr, 1, CH_COUNT, 0, 0);
    if (!m_host) {
        Log("NetTransport: could not create client socket");
        if (s_enetRefs.fetch_sub(1) == 1) enet_deinitialize();
        return false;
    }
    ENetAddress addr{};
    if (enet_address_set_host(&addr, hostName.c_str()) != 0) {
        Log("NetTransport: could not resolve '" + hostName + "'");
        enet_host_destroy(m_host);
        m_host = nullptr;
        if (s_enetRefs.fetch_sub(1) == 1) enet_deinitialize();
        return false;
    }
    addr.port = port;
    m_serverPeer = enet_host_connect(m_host, &addr, CH_COUNT, ME3LE_COOP_PROTOCOL_VERSION);
    if (!m_serverPeer) {
        Log("NetTransport: enet_host_connect failed");
        enet_host_destroy(m_host);
        m_host = nullptr;
        if (s_enetRefs.fetch_sub(1) == 1) enet_deinitialize();
        return false;
    }
    for (auto& a : m_auth) a.store(false);
    m_hostAddress = hostName;
    m_port = port;
    { std::lock_guard<std::mutex> lk(m_inMutex); m_slotVia[kSlotHost] = "IP"; }
    m_clientConnected.store(false);
    m_role.store(NetRole::Client);
    m_stopRequested.store(false);
    m_running.store(true);
    m_thread = std::thread(&NetTransport::ThreadMain, this);
    Log("NetTransport: connecting to " + hostName + ":" + std::to_string(port));
    return true;
}

// v0.12.0: a client over the P2P backend. The host is identified by its ID (a Steam ID).
bool NetTransport::ConnectP2P(IP2PBackend* p2p, uint64_t hostId) {
    Stop();
    if (!p2p || !hostId) return false;
    const uint32_t conn = p2p->Connect(hostId);
    if (!conn) {
        Log(std::string("NetTransport: could not start a ") + p2p->Name() + " connection to " + std::to_string(hostId));
        return false;
    }
    m_p2p = p2p;
    m_p2pServer = conn;
    for (auto& a : m_auth) a.store(false);
    m_hostAddress = std::string(p2p->Name()) + ":" + std::to_string(hostId);
    m_port = 0;
    { std::lock_guard<std::mutex> lk(m_inMutex); m_slotVia[kSlotHost] = p2p->Name(); }
    m_clientConnected.store(false);
    m_role.store(NetRole::Client);
    m_stopRequested.store(false);
    m_running.store(true);
    m_thread = std::thread(&NetTransport::ThreadMain, this);
    Log(std::string("NetTransport: connecting to ") + p2p->Name() + " user " + std::to_string(hostId));
    return true;
}

void NetTransport::Stop() {
    if (!m_running.load() && !m_thread.joinable()) return;
    m_stopRequested.store(true);
    if (m_thread.joinable()) {
        if (m_thread.get_id() == std::this_thread::get_id()) {
            m_thread.detach();      // never join ourselves
        } else {
            m_thread.join();
        }
    }
    if (m_host) {
        enet_host_destroy(m_host);
        m_host = nullptr;
        if (s_enetRefs.fetch_sub(1) == 1) enet_deinitialize();
    }
    if (m_p2p) m_p2p->Shutdown();   // the thread closed every connection with linger
    m_p2p = nullptr;
    m_p2pServer = 0;
    for (auto& c : m_p2pConn) c = 0;
    for (auto& u : m_p2pUp) u = false;
    m_serverPeer = nullptr;
    for (auto& p : m_slots) p = nullptr;
    for (auto& a : m_auth) a.store(false);
    for (auto& c : m_slotConnected) c.store(false);
    for (auto& r : m_rtt) r.store(0);
    for (auto& l : m_loss) l.store(0);
    m_listenEnet.store(false);
    m_listenP2P.store(false);
    m_clientConnected.store(false);
    m_running.store(false);
    m_role.store(NetRole::None);
    {
        std::lock_guard<std::mutex> lk(m_outMutex);
        m_outgoing.clear();
    }
    m_delayed.clear();          // v0.21.26: the conditioning queue (the thread has stopped)
    m_lastReliableRelease = 0;
    m_virtual.store(0);
}

void NetTransport::SetConditioning(const Conditioning& c) {
    m_condLatency.store(std::min<uint32_t>(c.latencyMs, 5000));
    m_condJitter.store(std::min<uint32_t>(c.jitterMs, 5000));
    const float loss = c.lossPct < 0 ? 0.0f : c.lossPct > 90.0f ? 90.0f : c.lossPct;
    m_condLossBp.store(static_cast<uint32_t>(loss * 100.0f + 0.5f));
}

NetTransport::Conditioning NetTransport::GetConditioning() const {
    Conditioning c;
    c.latencyMs = m_condLatency.load();
    c.jitterMs = m_condJitter.load();
    c.lossPct = static_cast<float>(m_condLossBp.load()) / 100.0f;
    return c;
}

bool NetTransport::AddVirtualSlot(uint8_t slot) {
    if (m_role.load() != NetRole::Host || slot == 0 || slot >= kMaxPlayers) return false;
    const uint8_t bit = static_cast<uint8_t>(1u << slot);
    if (m_virtual.fetch_or(bit) & bit) return false;              // already virtual
    if (m_slotConnected[slot].load()) { m_virtual.fetch_and(static_cast<uint8_t>(~bit)); return false; }   // a real player has it
    {
        std::lock_guard<std::mutex> lk(m_inMutex);
        m_slotIp[slot] = "virtual";
        m_slotVia[slot] = "virtual (fake client)";
    }
    m_slotConnected[slot].store(true);
    Log("NetTransport: slot " + std::to_string(slot) + " is a virtual client (sends to it are dropped)");
    return true;
}

void NetTransport::RemoveVirtualSlot(uint8_t slot) {
    if (!IsVirtualSlot(slot)) return;
    m_auth[slot].store(false);
    const bool was = m_slotConnected[slot].exchange(false);
    {
        std::lock_guard<std::mutex> lk(m_inMutex);
        m_slotIp[slot].clear();
        m_slotVia[slot].clear();
    }
    m_virtual.fetch_and(static_cast<uint8_t>(~(1u << slot)));
    if (was) PushEvent({ NetEvent::Kind::Disconnected, slot, 0, {} });
    Log("NetTransport: virtual slot " + std::to_string(slot) + " removed");
}

void NetTransport::SendTo(uint8_t slot, NetworkChannel ch, const void* data, size_t size, bool reliable) {
    if (!m_running.load() || !data || size == 0) return;
    OutPacket p{ slot, kSlotNone, static_cast<uint8_t>(ch), reliable,
                 std::vector<uint8_t>(static_cast<const uint8_t*>(data), static_cast<const uint8_t*>(data) + size) };
    std::lock_guard<std::mutex> lk(m_outMutex);
    m_outgoing.push_back(std::move(p));
}

void NetTransport::Broadcast(NetworkChannel ch, const void* data, size_t size, bool reliable, uint8_t exceptSlot) {
    if (!m_running.load() || !data || size == 0) return;
    OutPacket p{ kSlotAllClients, exceptSlot, static_cast<uint8_t>(ch), reliable,
                 std::vector<uint8_t>(static_cast<const uint8_t*>(data), static_cast<const uint8_t*>(data) + size) };
    std::lock_guard<std::mutex> lk(m_outMutex);
    m_outgoing.push_back(std::move(p));
}

std::vector<NetEvent> NetTransport::PollEvents() {
    std::vector<NetEvent> out;
    std::lock_guard<std::mutex> lk(m_inMutex);
    out.reserve(m_incoming.size());
    while (!m_incoming.empty()) {
        out.push_back(std::move(m_incoming.front()));
        m_incoming.pop_front();
    }
    return out;
}

void NetTransport::SetAuthenticated(uint8_t slot, bool value) {
    if (slot < kMaxPlayers) m_auth[slot].store(value);
}

bool NetTransport::IsAuthenticated(uint8_t slot) const {
    return slot < kMaxPlayers && m_auth[slot].load();
}

void NetTransport::Kick(uint8_t slot) {
    if (slot >= 1 && slot < kMaxPlayers) m_kickRequest.fetch_or(static_cast<uint8_t>(1u << slot));
}

void NetTransport::HardKick(uint8_t slot) {
    if (slot >= 1 && slot < kMaxPlayers) m_hardKickRequest.fetch_or(static_cast<uint8_t>(1u << slot));
}

std::string NetTransport::SlotIp(uint8_t slot) const {
    std::lock_guard<std::mutex> lk(m_inMutex);
    return slot < kMaxPlayers ? m_slotIp[slot] : std::string();
}

std::string NetTransport::SlotTransport(uint8_t slot) const {
    std::lock_guard<std::mutex> lk(m_inMutex);
    return slot < kMaxPlayers ? m_slotVia[slot] : std::string();
}

bool NetTransport::IsSlotConnected(uint8_t slot) const {
    return slot < kMaxPlayers && m_slotConnected[slot].load();
}

int NetTransport::ConnectedClientCount() const {
    int n = 0;
    for (uint8_t s = 1; s < kMaxPlayers; ++s) n += m_slotConnected[s].load() ? 1 : 0;
    return n;
}

float NetTransport::GetPacketLoss(uint8_t slot) const {
    return slot < kMaxPlayers ? static_cast<float>(m_loss[slot].load()) / 65536.0f : 0.0f;
}

uint32_t NetTransport::GetRoundTripTime(uint8_t slot) const {
    return slot < kMaxPlayers ? m_rtt[slot].load() : 0;
}

int NetTransport::SlotOfPeer(ENetPeer* peer) const {
    if (!peer || !peer->data) return -1;
    return static_cast<int>(reinterpret_cast<uintptr_t>(peer->data) - 1);
}

int NetTransport::SlotOfConn(uint32_t conn) const {
    if (!conn) return -1;
    for (uint8_t s = 1; s < kMaxPlayers; ++s) if (m_p2pConn[s] == conn) return s;
    return -1;
}

// Host: free a slot (ENet peer or P2P connection). The caller has closed the connection already.
namespace {
double SlotClockMs() { return std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now().time_since_epoch()).count(); }
constexpr double kSlotMemoryMs = 600000.0;
}

uint8_t NetTransport::PickSlot(const std::string& key) {
    const double now = SlotClockMs();
    auto it = m_slotMemory.find(key);
    if (!key.empty() && it != m_slotMemory.end() && now - it->second.ms < kSlotMemoryMs && SlotFree(it->second.slot)) return it->second.slot;
    auto keptForOther = [&](uint8_t s) {
        for (const auto& [k, m] : m_slotMemory) if (k != key && m.slot == s && now - m.ms < kSlotMemoryMs) return true;
        return false;
    };
    for (uint8_t s = 1; s < kMaxPlayers; ++s) if (SlotFree(s) && !keptForOther(s)) return s;
    for (uint8_t s = 1; s < kMaxPlayers; ++s) if (SlotFree(s)) return s;
    return kSlotNone;
}

void NetTransport::ClearSlot(uint8_t s, bool pushDisconnect, const char* why) {
    {                                                   // v0.18.15 (L12.5): when this address left its slot
        // ME1 v0.20.56 (the 5 Nov ME1 session: after a crash the player came back as Player 3): only a player's slot is
        // remembered. A connection that never finished the handshake (the rejoin the host turned away while it dropped the
        // player's old slot) left later from the same address and overwrote the old slot's memory with its own.
        std::lock_guard<std::mutex> lk(m_inMutex);
        if (!m_slotIp[s].empty() && m_slotConnected[s].load() && m_auth[s].load()) m_slotMemory[m_slotIp[s]] = SlotMemory{ s, SlotClockMs() };
    }
    m_slots[s] = nullptr;
    m_p2pConn[s] = 0;
    m_p2pUp[s] = false;
    const bool was = m_slotConnected[s].exchange(false);
    m_auth[s].store(false);
    m_rtt[s].store(0);
    m_loss[s].store(0);
    if (pushDisconnect && was) PushEvent({ NetEvent::Kind::Disconnected, s, 0, {} });
    Log("NetTransport: slot " + std::to_string(s) + " " + why);
}

namespace {
std::string HexByte(uint8_t b) {
    char buf[8];
    snprintf(buf, sizeof(buf), "0x%02X", b);
    return buf;
}
} // namespace

bool NetTransport::HoldPreAuth(uint8_t channel, const uint8_t* data, size_t size) {
    if (!data || !size || m_auth[kSlotHost].load() || m_preAuth.size() >= kMaxPreAuth) return false;
    if (m_preAuth.empty()) Log("NetTransport: a host packet (type " + HexByte(data[0]) + ") came before the handshake answer; holding it");
    m_preAuth.emplace_back(channel, std::vector<uint8_t>(data, data + size));
    return true;
}

void NetTransport::HandleClientPacket(uint8_t channel, const uint8_t* data, size_t size) {
    const bool accepted = data[0] == static_cast<uint8_t>(PacketType::HandshakeResponse) && size >= 2 && data[1] == 1;
    if (accepted) m_auth[kSlotHost].store(true);
    NetEvent ne;
    ne.kind = NetEvent::Kind::Packet;
    ne.slot = kSlotHost;
    ne.channel = channel;
    ne.data.assign(data, data + size);
    PushEvent(std::move(ne));
    if (data[0] != static_cast<uint8_t>(PacketType::HandshakeResponse) || m_preAuth.empty()) return;
    std::vector<std::pair<uint8_t, std::vector<uint8_t>>> held;
    held.swap(m_preAuth);
    if (!accepted) return;   // refused: the session ends, the held packets with it
    size_t n = 0;
    for (auto& h : held) {
        if (CheckPacket(h.second.data(), h.second.size(), /*fromHost=*/true, true) != PacketVerdict::Accept) continue;
        NetEvent he;
        he.kind = NetEvent::Kind::Packet;
        he.slot = kSlotHost;
        he.channel = h.first;
        he.data = std::move(h.second);
        PushEvent(std::move(he));
        ++n;
    }
    Log("NetTransport: replayed " + std::to_string(n) + " host packet(s) held until the handshake answer");
}

void NetTransport::PushEvent(NetEvent&& ev) {
    std::lock_guard<std::mutex> lk(m_inMutex);
    if (m_incoming.size() >= kMaxIncomingEvents && ev.kind == NetEvent::Kind::Packet && ev.channel == CH_TRANSFORM) {
        m_droppedEvents.fetch_add(1);   // game thread stalled (loading): shed stale transforms only
        return;
    }
    m_incoming.push_back(std::move(ev));
}

void NetTransport::FlushOutgoing() {
    std::vector<OutPacket> batch;
    {
        std::lock_guard<std::mutex> lk(m_outMutex);
        batch.swap(m_outgoing);
    }
    // v0.21.26 (item 6): conditioning: hold each packet until its release time; drop unreliable ones at the loss rate
    const uint32_t lat = m_condLatency.load(), jit = m_condJitter.load(), lossBp = m_condLossBp.load();
    if (lat || jit || lossBp || !m_delayed.empty()) {
        const double now = SlotClockMs();
        for (auto& p : batch) {
            const bool lost = lossBp && (m_rng() % 10000u) < lossBp;
            if (lost && !p.reliable) { m_condDrops.fetch_add(1); continue; }
            double rel = now + lat + (jit ? static_cast<double>(m_rng() % (jit + 1)) : 0.0);
            if (p.reliable) {
                if (lost) rel += 2.0 * std::max<uint32_t>(lat, 50u);   // a resend
                rel = std::max(rel, m_lastReliableRelease);           // reliable packets keep their order
                m_lastReliableRelease = rel;
            }
            m_delayed.push_back({ rel, m_delaySeq++, std::move(p) });
        }
        batch.clear();
        std::sort(m_delayed.begin(), m_delayed.end(), [](const Delayed& a, const Delayed& b) {
            return a.releaseMs != b.releaseMs ? a.releaseMs < b.releaseMs : a.seq < b.seq; });
        size_t due = 0;
        while (due < m_delayed.size() && m_delayed[due].releaseMs <= now) ++due;
        for (size_t i = 0; i < due; ++i) batch.push_back(std::move(m_delayed[i].p));
        m_delayed.erase(m_delayed.begin(), m_delayed.begin() + static_cast<std::ptrdiff_t>(due));
    }
    for (auto& p : batch) {
        const enet_uint32 flags = p.reliable ? ENET_PACKET_FLAG_RELIABLE : 0;
        auto sendOne = [&](ENetPeer* peer) {
            if (!peer || peer->state != ENET_PEER_STATE_CONNECTED) return;
            ENetPacket* pkt = enet_packet_create(p.data.data(), p.data.size(), flags);
            if (pkt && enet_peer_send(peer, p.channel, pkt) != 0) enet_packet_destroy(pkt);
        };
        auto sendSlot = [&](uint8_t s) {
            if (IsVirtualSlot(s)) return;   // v0.21.26: the fake client has no connection
            if (m_slots[s]) sendOne(m_slots[s]);
            else if (m_p2pConn[s] && m_p2pUp[s] && m_p2p) m_p2p->Send(m_p2pConn[s], p.channel, p.data.data(), p.data.size(), p.reliable);
        };
        if (m_role.load() == NetRole::Client) {
            if (m_p2pServer && m_p2p) {
                if (m_clientConnected.load()) m_p2p->Send(m_p2pServer, p.channel, p.data.data(), p.data.size(), p.reliable);
            } else {
                sendOne(m_serverPeer);
            }
        } else if (p.target == kSlotAllClients) {
            for (uint8_t s = 1; s < kMaxPlayers; ++s) {
                if (s == p.except || !m_auth[s].load()) continue;   // never stream to unauthenticated peers
                sendSlot(s);
            }
        } else if (p.target < kMaxPlayers) {
            sendSlot(p.target);   // direct sends are allowed pre-auth (handshake response)
        }
    }

    // v0.11.0: a hard kick resets the peer at once (no disconnect event follows), so clean the slot here.
    uint8_t hard = m_hardKickRequest.exchange(0);
    for (uint8_t s = 1; s < kMaxPlayers; ++s) {
        if (!(hard & (1u << s))) continue;
        if (m_slots[s]) {
            m_slots[s]->data = nullptr;
            enet_peer_reset(m_slots[s]);
        } else if (m_p2pConn[s] && m_p2p) {
            m_p2p->Close(m_p2pConn[s], false, "replaced by a rejoin");
        } else {
            continue;
        }
        ClearSlot(s, true, "dropped at once (its player is rejoining)");
    }
    uint8_t kicks = m_kickRequest.exchange(0);
    for (uint8_t s = 1; s < kMaxPlayers; ++s) {
        if (!(kicks & (1u << s))) continue;
        if (m_slots[s]) {
            enet_peer_disconnect_later(m_slots[s], 0);
        } else if (m_p2pConn[s] && m_p2p) {
            // v0.12.0: a P2P close we start gives no Closed event; linger sends what is queued first.
            m_p2p->Close(m_p2pConn[s], true, "kicked");
            ClearSlot(s, true, "disconnected (kicked)");
        }
    }
}

void NetTransport::HandleEnetEvents(int firstTimeoutMs) {
    ENetEvent ev;
    int timeout = firstTimeoutMs;
    while (m_host && enet_host_service(m_host, &ev, static_cast<enet_uint32>(timeout)) > 0) {
        timeout = 0;
        switch (ev.type) {
        case ENET_EVENT_TYPE_CONNECT: {
            enet_peer_timeout(ev.peer, kTimeoutLimit, kTimeoutMinMs, kTimeoutMaxMs);
            if (m_role.load() == NetRole::Client) {
                m_clientConnected.store(true);
                ev.peer->data = SlotToData(kSlotHost);
                m_slotConnected[kSlotHost].store(true);
                m_preAuth.clear();
                PushEvent({ NetEvent::Kind::Connected, kSlotHost, 0, {} });
                Log("NetTransport: connected to host");
            } else {
                char peerIp[64] = {0};
                enet_address_get_host_ip(&ev.peer->address, peerIp, sizeof(peerIp));
                const uint8_t slot = PickSlot(peerIp);         // v0.18.15 (L12.5): a rejoining address keeps its slot
                if (slot == kSlotNone) {
                    Log("NetTransport: rejecting connection, session full");
                    enet_peer_disconnect(ev.peer, 1);
                    break;
                }
                m_slots[slot] = ev.peer;
                ev.peer->data = SlotToData(slot);
                m_auth[slot].store(false);
                m_slotConnected[slot].store(true);
                PushEvent({ NetEvent::Kind::Connected, slot, 0, {} });
                char ip[64] = {0};
                enet_address_get_host_ip(&ev.peer->address, ip, sizeof(ip));
                {
                    std::lock_guard<std::mutex> lk(m_inMutex);
                    m_slotIp[slot] = ip;   // v0.11.0
                    m_slotVia[slot] = "IP";
                }
                Log(std::string("NetTransport: peer ") + ip + " connected -> slot " + std::to_string(slot) +
                    " (awaiting handshake)");
            }
            break;
        }
        case ENET_EVENT_TYPE_RECEIVE: {
            int slot = SlotOfPeer(ev.peer);
            const bool isClient = m_role.load() == NetRole::Client;
            if (slot < 0 || slot >= kMaxPlayers) { enet_packet_destroy(ev.packet); break; }
            PacketVerdict v = CheckPacket(ev.packet->data, ev.packet->dataLength,
                                          /*fromHost=*/isClient, m_auth[slot].load());
            if (v == PacketVerdict::NotAuthenticated && isClient && HoldPreAuth(ev.channelID, ev.packet->data, ev.packet->dataLength)) {
                // replayed after the HandshakeResponse
            } else if (v != PacketVerdict::Accept) {
                uint64_t n = m_rejected.fetch_add(1) + 1;
                if (n <= 20 || (n % 500) == 0) {
                    Log("NetTransport: dropped packet type " + HexByte(ev.packet->dataLength ? ev.packet->data[0] : 0) + " from slot " +
                        std::to_string(slot) + " (" + VerdictName(v) + ", " +
                        std::to_string(ev.packet->dataLength) + " bytes)");
                }
            } else if (isClient) {
                HandleClientPacket(ev.channelID, ev.packet->data, ev.packet->dataLength);
            } else {
                // Client packets go through HandleClientPacket: an accepting HandshakeResponse authenticates the host
                // right here on the network thread, so the roster/state packets the host sends immediately afterwards
                // (often in the same datagram batch) are not dropped.
                NetEvent ne;
                ne.kind = NetEvent::Kind::Packet;
                ne.slot = static_cast<uint8_t>(slot);
                ne.channel = ev.channelID;
                ne.data.assign(ev.packet->data, ev.packet->data + ev.packet->dataLength);
                PushEvent(std::move(ne));
            }
            enet_packet_destroy(ev.packet);
            break;
        }
        case ENET_EVENT_TYPE_DISCONNECT: {
            int slot = SlotOfPeer(ev.peer);
            if (m_role.load() == NetRole::Client) {
                bool wasConnected = m_clientConnected.exchange(false);
                m_slotConnected[kSlotHost].store(false);
                m_auth[kSlotHost].store(false);
                m_preAuth.clear();
                m_serverPeer = nullptr;
                PushEvent({ wasConnected ? NetEvent::Kind::Disconnected : NetEvent::Kind::ConnectFailed, kSlotHost, 0, {} });
                Log(wasConnected ? "NetTransport: disconnected from host" : "NetTransport: connection attempt failed / timed out");
            } else if (slot >= 1 && slot < kMaxPlayers) {
                ClearSlot(static_cast<uint8_t>(slot), true, "disconnected");
            }
            ev.peer->data = nullptr;
            break;
        }
        default:
            break;
        }
    }
}

// v0.12.0: the P2P backend's events, mapped onto the same slots and the same PacketRules gate.
void NetTransport::HandleP2PEvents() {
    if (!m_p2p) return;
    std::vector<P2PEvent> events;
    m_p2p->Poll(events);
    const bool isClient = m_role.load() == NetRole::Client;
    for (P2PEvent& e : events) {
        switch (e.kind) {
        case P2PEvent::Kind::Incoming: {
            if (isClient) { m_p2p->Close(e.conn, false, "clients don't accept connections"); break; }
            const uint8_t slot = PickSlot("steam:" + std::to_string(e.peer));   // v0.18.15 (L12.5)
            if (slot == kSlotNone) {
                Log(std::string("NetTransport: rejecting ") + m_p2p->Name() + " user " + std::to_string(e.peer) + ", session full");
                m_p2p->Close(e.conn, false, "session full");
                break;
            }
            m_p2pConn[slot] = e.conn;   // reserved until Connected
            m_p2pUp[slot] = false;
            m_p2p->Accept(e.conn);
            {
                std::lock_guard<std::mutex> lk(m_inMutex);
                m_slotIp[slot] = "steam:" + std::to_string(e.peer);   // rejoin matching (name + this) uses the Steam ID
                m_slotVia[slot] = m_p2p->Name();
            }
            Log(std::string("NetTransport: ") + m_p2p->Name() + " user " + std::to_string(e.peer) + " connecting -> slot " + std::to_string(slot));
            break;
        }
        case P2PEvent::Kind::Connected: {
            if (isClient) {
                if (e.conn != m_p2pServer) break;
                m_clientConnected.store(true);
                m_slotConnected[kSlotHost].store(true);
                m_preAuth.clear();
                PushEvent({ NetEvent::Kind::Connected, kSlotHost, 0, {} });
                Log(std::string("NetTransport: connected to host over ") + m_p2p->Name() + " (" + m_p2p->Describe(e.conn) + ")");
                break;
            }
            const int slot = SlotOfConn(e.conn);
            if (slot < 1) break;
            m_p2pUp[slot] = true;
            m_auth[slot].store(false);
            m_slotConnected[slot].store(true);
            PushEvent({ NetEvent::Kind::Connected, static_cast<uint8_t>(slot), 0, {} });
            Log(std::string("NetTransport: ") + m_p2p->Name() + " user " + std::to_string(e.peer) + " connected -> slot " +
                std::to_string(slot) + " (" + m_p2p->Describe(e.conn) + ", awaiting handshake)");
            break;
        }
        case P2PEvent::Kind::Closed: {
            if (isClient) {
                if (e.conn != m_p2pServer) break;
                const bool wasConnected = m_clientConnected.exchange(false);
                m_slotConnected[kSlotHost].store(false);
                m_auth[kSlotHost].store(false);
                m_preAuth.clear();
                m_p2pServer = 0;
                PushEvent({ wasConnected ? NetEvent::Kind::Disconnected : NetEvent::Kind::ConnectFailed, kSlotHost, 0, {} });
                Log(std::string(wasConnected ? "NetTransport: disconnected from host (" : "NetTransport: connection attempt failed (") + e.why + ")");
                break;
            }
            const int slot = SlotOfConn(e.conn);
            if (slot >= 1) ClearSlot(static_cast<uint8_t>(slot), true, ("disconnected (" + e.why + ")").c_str());
            break;
        }
        case P2PEvent::Kind::Message: {
            const int slot = isClient ? (e.conn == m_p2pServer ? static_cast<int>(kSlotHost) : -1) : SlotOfConn(e.conn);
            if (slot < 0 || (!isClient && !m_p2pUp[slot])) break;
            PacketVerdict v = CheckPacket(e.data.data(), e.data.size(), /*fromHost=*/isClient, m_auth[slot].load());
            if (v == PacketVerdict::NotAuthenticated && isClient && HoldPreAuth(e.channel, e.data.data(), e.data.size())) break;
            if (v != PacketVerdict::Accept) {
                uint64_t n = m_rejected.fetch_add(1) + 1;
                if (n <= 20 || (n % 500) == 0)
                    Log("NetTransport: dropped packet type " + HexByte(e.data.empty() ? 0 : e.data[0]) + " from slot " +
                        std::to_string(slot) + " (" + VerdictName(v) + ", " + std::to_string(e.data.size()) + " bytes)");
                break;
            }
            if (isClient) { HandleClientPacket(e.channel, e.data.data(), e.data.size()); break; }
            NetEvent ne;
            ne.kind = NetEvent::Kind::Packet;
            ne.slot = static_cast<uint8_t>(slot);
            ne.channel = e.channel;
            ne.data = std::move(e.data);
            PushEvent(std::move(ne));
            break;
        }
        }
    }
}

void NetTransport::ThreadMain() {
    double nextStatsMs = 0;
    while (!m_stopRequested.load()) {
        FlushOutgoing();
        if (m_host) HandleEnetEvents(kServiceIntervalMs);
        else std::this_thread::sleep_for(std::chrono::milliseconds(kServiceIntervalMs));
        HandleP2PEvents();
        if (m_role.load() == NetRole::Client) {
            if (m_serverPeer) { m_rtt[kSlotHost].store(m_serverPeer->roundTripTime); m_loss[kSlotHost].store(m_serverPeer->packetLoss); }
        } else {
            for (uint8_t s = 1; s < kMaxPlayers; ++s) {
                if (m_p2pConn[s]) continue;   // P2P stats below
                m_rtt[s].store(m_slots[s] ? m_slots[s]->roundTripTime : 0);
                m_loss[s].store(m_slots[s] ? m_slots[s]->packetLoss : 0);
            }
        }
        // v0.12.0: P2P round trip and loss once a second (the backend asks Steam), and the status text.
        const double now = std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now().time_since_epoch()).count();
        if (m_p2p && now >= nextStatsMs) {
            nextStatsMs = now + 1000.0;
            auto update = [&](uint8_t s, uint32_t conn) {
                uint32_t rtt = 0; float loss = 0;
                if (!conn || !m_p2p->Stats(conn, rtt, loss)) return;
                m_rtt[s].store(rtt);
                m_loss[s].store(static_cast<uint32_t>(loss * 65536.0f));
                std::lock_guard<std::mutex> lk(m_inMutex);
                m_slotVia[s] = std::string(m_p2p->Name()) + ", " + m_p2p->Describe(conn) + " " + std::to_string(rtt) + " ms";
            };
            if (m_role.load() == NetRole::Client) { if (m_clientConnected.load()) update(kSlotHost, m_p2pServer); }
            else for (uint8_t s = 1; s < kMaxPlayers; ++s) if (m_p2pUp[s]) update(s, m_p2pConn[s]);
        }
    }

    // Graceful shutdown: send what is queued, then tell peers we are leaving.
    FlushOutgoing();
    if (m_p2p) {
        if (m_p2pServer) m_p2p->Close(m_p2pServer, true, "left the session");
        for (uint8_t s = 1; s < kMaxPlayers; ++s) if (m_p2pConn[s]) m_p2p->Close(m_p2pConn[s], true, "host stopped");
    }
    if (m_host) {
        if (m_role.load() == NetRole::Client && m_serverPeer) {
            enet_peer_disconnect(m_serverPeer, 0);
        } else {
            for (uint8_t s = 1; s < kMaxPlayers; ++s) if (m_slots[s]) enet_peer_disconnect(m_slots[s], 0);
        }
        auto deadline = std::chrono::steady_clock::now() + std::chrono::milliseconds(250);
        ENetEvent ev;
        while (std::chrono::steady_clock::now() < deadline) {
            int r = enet_host_service(m_host, &ev, 10);
            if (r < 0) break;
            if (r > 0 && ev.type == ENET_EVENT_TYPE_RECEIVE) enet_packet_destroy(ev.packet);
        }
        enet_host_flush(m_host);
    }
}

} // namespace ME3Coop
