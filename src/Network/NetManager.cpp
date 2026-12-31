#include "NetManager.hpp"
#include "Core/GameInfo.hpp"
#include <windows.h>

#include "Core/Config.hpp"
#include "Core/Log.hpp"
#include "EngineBridge.hpp"
#include "GameLayer.hpp"
#include "GameState.hpp"
#include "Util/Validation.hpp"
#include "Util/InstallInfo.hpp"
#include "PacketRules.hpp"
#include "SteamService.hpp"

#include <algorithm>
#include <cstdio>
#include <cstring>

namespace ME3Coop {

NetManager& NetManager::Get() {
    static NetManager instance;
    return instance;
}

NetManager::NetManager() {
    m_transport.SetLogger([](const std::string& s) { Log(s); });
    // v0.6.0: our name defaults to the Windows user name (Cowork single-PC run: a simulated session
    // used "Co-op Player" because only the lobby field had the Windows name).
    wchar_t user[64] = {0};
    DWORD n = 64;
    if (GetUserNameW(user, &n) && user[0]) {
        char utf8[32] = {0};
        if (WideCharToMultiByte(CP_UTF8, 0, user, -1, utf8, sizeof(utf8) - 1, nullptr, nullptr) > 1) m_playerName = utf8;
        if (GetCoopSlot() >= 2) {
            m_playerName = (m_playerName + " (" + std::to_string(GetCoopSlot()) + ")").substr(0, 31);
        }
        m_defaultName = m_playerName;
    }
}

void NetManager::RegisterHandler(PacketType type, Handler handler) {
    m_handlers[static_cast<uint8_t>(type)] = std::move(handler);
}

bool NetManager::StartHost(uint16_t port, const std::string& password, const std::string& playerName) {
    StopSimulation("a real session is starting");
    Disconnect();
    ApplyConditioningFromConfig();   // v0.21.26 (item 6)
    m_passwordHash = HashSessionPassword(password.c_str());
    m_mySlot.store(0);
    if (!playerName.empty()) { std::lock_guard<std::mutex> lk(m_nameMutex); m_playerName = playerName; }
    m_handshaken.store(true);
    // v0.12.0: listen on Steam P2P and/or ENet (IP) at once; Steam only when it is on and the setting allows.
    const CoopSettings& c = GameState::Get().Settings();
    IP2PBackend* p2p = c.steamNetworking.load() ? SteamService::Get().Backend() : nullptr;
    const bool enet = !p2p || c.hostAlsoOnIp.load();
    if (!m_transport.StartHost(port, p2p, enet)) {
        GameState::Get().SetStatus("Could not host on UDP port " + std::to_string(port) + " (in use?)" +
                                   (p2p ? " or on Steam." : "."));
        return false;
    }
    EngineBridge::Get().QueueGameThreadTask([] { GameLayer::OnSessionStarted(); });
    std::string where;
    if (m_transport.ListeningEnet()) where = "UDP " + std::to_string(port);
    if (m_transport.ListeningP2P()) where += (where.empty() ? "" : " and ") + std::string("Steam");
    GameState::Get().SetStatus("Hosting on " + where + (m_passwordHash ? " (password protected)." : ". No password set."));
    m_nextPresenceMs = 0;   // rich presence on the next Pump
    return true;
}

// v0.12.0: join a host by Steam ID over Steam Networking Sockets (NAT traversal and relay by Steam).
bool NetManager::ConnectSteam(uint64_t hostSteamId, const std::string& password, const std::string& playerName) {
    if (hostSteamId != 0 && hostSteamId == SteamService::Get().MySteamId()) {
        Log("NetManager: Steam join target is our own Steam account (same PC); connecting over IP 127.0.0.1:" +
            std::to_string(GameInfo::kDefaultPort));
        return Connect("127.0.0.1", GameInfo::kDefaultPort, password, playerName);
    }
    m_lastHost.clear(); m_lastPort = 0; m_lastPassword = password; m_rejoinAtMs = 0;
    m_lastSteamHost = hostSteamId;
    StopSimulation("a real session is starting");
    Disconnect();
    ApplyConditioningFromConfig();   // v0.21.26 (item 6)
    IP2PBackend* p2p = GameState::Get().Settings().steamNetworking.load() ? SteamService::Get().Backend() : nullptr;
    if (!p2p) {
        GameState::Get().SetStatus(SteamService::Get().StatusLine() + ": join over IP instead.");
        return false;
    }
    m_passwordHash = HashSessionPassword(password.c_str());
    { std::lock_guard<std::mutex> lk(m_nameMutex); m_playerName = playerName.empty() ? "Co-op Player" : playerName; }
    m_handshaken.store(false);
    if (!m_transport.ConnectP2P(p2p, hostSteamId)) {
        GameState::Get().SetStatus("Could not start a Steam connection to " + std::to_string(hostSteamId) + ".");
        return false;
    }
    GameState::Get().SetStatus("Connecting over Steam to " + std::to_string(hostSteamId) + "...");
    return true;
}

// v0.12.0 probe (game thread): "steam status|host|join <id>|friends|invite <id>".
void NetManager::ProbeSteam(const std::string& args) {
    SteamService& s = SteamService::Get();
    char cmd[16] = {0};
    unsigned long long id = 0;
    sscanf(args.c_str(), "%15s %llu", cmd, &id);
    const std::string c = cmd;
    if (c.empty() || c == "status") {
        Log("NetManager: " + s.StatusLine() + "; hosting on " + (HostingOnIp() ? "IP " : "") + (HostingOnSteam() ? "Steam" : "") +
            (IsActive() ? "" : " (no session)") + (IsClient() ? "; client via " + SlotTransport(kSlotHost) : std::string()));
    } else if (c == "host") {
        StartHost(DEFAULT_COOP_PORT, "", LocalName());
    } else if (c == "join") {
        if (!id) { Log("NetManager: steam join <steamid64>"); return; }
        ConnectSteam(id, "", LocalName());
    } else if (c == "friends") {
        const auto rows = s.Friends();
        Log("NetManager: " + std::to_string(rows.size()) + " Steam friends in ME LE or hosting co-op");
        for (const auto& r : rows)
            Log("NetManager:   " + r.name + " (" + std::to_string(r.id) + ")" + (r.playingThisGame ? ", playing ME LE" : "") +
                (r.joinable ? ", hosting co-op: steam join " + std::to_string(r.joinHost) : ""));
    } else if (c == "invite") {
        if (!id) { Log("NetManager: steam invite <steamid64>"); return; }
        s.Invite(id);
    } else {
        Log("NetManager: steam status | host | join <steamid64> | friends | invite <steamid64>");
    }
}

bool NetManager::Connect(const std::string& host, uint16_t port, const std::string& password, const std::string& playerName) {
    m_lastHost = host; m_lastPort = port; m_lastPassword = password; m_rejoinAtMs = 0;   // v0.11.0
    m_lastSteamHost = 0;                                                                   // v0.12.0
    StopSimulation("a real session is starting");
    Disconnect();
    ApplyConditioningFromConfig();   // v0.21.26 (item 6)
    m_passwordHash = HashSessionPassword(password.c_str());
    { std::lock_guard<std::mutex> lk(m_nameMutex); m_playerName = playerName.empty() ? "Co-op Player" : playerName; }
    m_handshaken.store(false);
    if (!m_transport.Connect(host, port)) {
        GameState::Get().SetStatus("Could not start connection to " + host + ":" + std::to_string(port) + ".");
        return false;
    }
    GameState::Get().SetStatus("Connecting to " + host + ":" + std::to_string(port) + "...");
    return true;
}

void NetManager::Disconnect() {
    if (IsSimulated()) {                             // overlay Disconnect during a simulation
        EngineBridge::Get().QueueGameThreadTask([this] { StopSimulation("Disconnect"); });
        return;
    }
    const NetRole role = m_transport.GetRole();
    if (role == NetRole::None) return;
    m_transport.Stop();
    m_handshaken.store(false);
    m_mySlot.store(0);
    const bool wasClient = role == NetRole::Client;
    // Stage 1 nit: the status line kept saying "Hosting on UDP ..." after Stop hosting.
    GameState::Get().SetStatus(wasClient ? "Left the session. Host a session or join one."
                                         : "Stopped hosting. Host a session or join one.");
    EngineBridge::Get().QueueGameThreadTask([wasClient] { CleanUpAfterSession(wasClient, "Left the session."); });
    Log("NetManager: session closed");
}

void NetManager::OnSessionEnded(const std::string& reason) {
    GameState::Get().SetStatus(reason);
    const bool wasClient = IsClient();
    m_transport.Stop();
    m_handshaken.store(false);
    m_mySlot.store(0);
    CleanUpAfterSession(wasClient, reason);
}

// Game thread. A client's world was driven by the host (streaming, doors, a teleported Shepard,
// input locks), so it cannot simply carry on in single player: send it back to the main menu.
void NetManager::CleanUpAfterSession(bool wasClient, const std::string& reason) {
    GameState::Get().ClearWarnings();
    SteamService::Get().ClearRichPresence();   // v0.12.0
    GameLayer::OnSessionEnded();            // v0.16.0: every module's cleanup (ME3: Game/LE3/GameLayer.cpp)
    if (wasClient) EngineBridge::Get().ReturnToMainMenu(reason);
}

bool NetManager::IsSlotReady(uint8_t slot) const {
    if (slot == 0) return true;
    if (IsSimulated()) return slot < kMaxPlayers && (m_simReady.load() & (1u << slot)) != 0;
    return m_transport.IsSlotConnected(slot) && m_transport.IsAuthenticated(slot);
}

std::string NetManager::LocalName() const {
    std::lock_guard<std::mutex> lk(m_nameMutex);
    return m_playerName;
}

void NetManager::SetLocalName(const std::string& name) {
    if (name.empty()) return;
    std::lock_guard<std::mutex> lk(m_nameMutex);
    m_playerName = name.substr(0, 31);
}

bool NetManager::NameIsDefault() const {
    std::lock_guard<std::mutex> lk(m_nameMutex);
    return m_playerName == m_defaultName;
}

std::string NetManager::SlotName(uint8_t slot) const {
    if (slot >= kMaxPlayers) return {};
    if (slot == MySlot() && (IsHost() || IsClient())) return LocalName();
    return m_slotNames[slot];
}

int NetManager::ConnectedClientCount() const {
    if (!IsSimulated()) return m_transport.ConnectedClientCount();
    int n = 0;
    for (uint8_t s = 1; s < kMaxPlayers; ++s) n += (m_simReady.load() & (1u << s)) ? 1 : 0;
    return n;
}

uint32_t NetManager::RoundTripMs() const {
    // v0.21.284 (ME2): netsim holds packets back before the transport measures them, so its delay is added: both ways, the other copy set alike
    const NetTransport::Conditioning c = m_transport.GetConditioning();
    const uint32_t simulated = 2 * c.latencyMs + c.jitterMs;
    if (IsClient()) return m_transport.GetRoundTripTime(kSlotHost) + simulated;
    uint32_t worst = 0;
    for (uint8_t s = 1; s < kMaxPlayers; ++s) worst = std::max(worst, m_transport.GetRoundTripTime(s));
    return worst + simulated;
}

void NetManager::Pump() {
    if (m_rejoinAtMs > 0 && EngineBridge::NowMs() >= m_rejoinAtMs && !IsActive()) {   // v0.11.0
        m_rejoinAtMs = 0;
        Log("NetManager: joining again (the host closed our old connection)");
        if (m_lastSteamHost) ConnectSteam(m_lastSteamHost, m_lastPassword, LocalName());   // v0.12.0
        else Connect(m_lastHost, m_lastPort, m_lastPassword, LocalName());
    }
    CountRates();
    // v0.12.0: Steam join requests (an accepted invite, "Join game" in the friends list, the command line).
    if (const uint64_t join = SteamService::Get().TakePendingJoin()) {
        if (IsActive()) Log("NetManager: Steam join request for " + std::to_string(join) + " ignored: already in a session");
        else { Log("NetManager: joining " + std::to_string(join) + " over Steam (Steam join request)"); ConnectSteam(join, "", LocalName()); }
    }
    // v0.12.0: the host's rich presence, so friends see the session and can join from Steam.
    if (IsHost() && !IsSimulated() && HostingOnSteam()) {
        const double now = EngineBridge::NowMs();
        if (now >= m_nextPresenceMs) {
            struct Timed { double t0; ~Timed() { EngineBridge::Get().Trace().Part("Steam rich presence", EngineBridge::NowMs() - t0); } } timed{ now };
            m_nextPresenceMs = now + 10000.0;
            if (GameState::Get().Settings().steamJoinable.load()) {
                const int players = 1 + ConnectedClientCount();
                SteamService::Get().SetRichPresence(std::string(SteamService::kJoinPrefix) + std::to_string(SteamService::Get().MySteamId()),
                                                    std::string(GameInfo::kShortTitle) + ": " + EngineBridge::Get().MapName() + " (" + std::to_string(players) + "/" +
                                                    std::to_string(kMaxPlayers) + ")");
            } else {
                SteamService::Get().ClearRichPresence();
            }
        }
    }
    const double pollAt = EngineBridge::NowMs();
    std::vector<NetEvent> events = m_transport.PollEvents();
    EngineBridge::Get().Trace().Part("taking the network thread's packets", EngineBridge::NowMs() - pollAt);
    for (NetEvent& ev : events) {
        switch (ev.kind) {
        case NetEvent::Kind::Connected:
            if (IsClient()) {
                HandshakeRequestPacket req{};
                CopyToField(req.playerName, LocalName());
                req.passwordHash = m_passwordHash;
                const std::vector<DlcInfo>& dlc = InstalledDlc();
                for (const DlcInfo& d : dlc) {
                    if (req.dlcCount >= kMaxDlcEntries) { req.dlcTruncated = 1; break; }
                    CopyToField(req.dlc[req.dlcCount].name, d.name);
                    req.dlc[req.dlcCount].tocCrc = d.tocCrc;
                    ++req.dlcCount;
                }
                SendToHost(CH_LOBBY, req, true);
                Log("NetManager: connected, sent handshake (protocol " + std::to_string(ME3LE_COOP_PROTOCOL_VERSION) + ")");
            }
            break;
        case NetEvent::Kind::Disconnected:
            if (IsHost()) {
                Log("NetManager: player in slot " + std::to_string(ev.slot + 1) + " (" + m_slotNames[ev.slot] + ") left");
                // v0.18.12 (WORKLIST_2026-10-23c G5.1, "keeping Kaidan Alenko for  for a minute"): the game layer still needs
                // the name (the squadmate kept for a rejoin is kept under it), so it is cleared afterwards
                GameLayer::OnPlayerLeft(ev.slot);
                m_slotNames[ev.slot].clear();
                GameState::Get().SetWarning(ev.slot, "");
                GameState::Get().SetStatus("Player " + std::to_string(ev.slot + 1) + " disconnected.");
            } else {
                OnSessionEnded("Disconnected from host.");
            }
            break;
        case NetEvent::Kind::ConnectFailed:
            OnSessionEnded("Could not reach the host (timed out). Check the IP, port and firewall.");
            break;
        case NetEvent::Kind::Packet: {
            if (!ev.data.empty()) {
                const double t0 = EngineBridge::NowMs();
                Dispatch(ev.slot, ev.data.data(), ev.data.size());
                const double ms = EngineBridge::NowMs() - t0;
                EngineBridge::TickTrace& trace = EngineBridge::Get().Trace();   // v0.21.257
                ++trace.packets;
                if (ms > trace.packetMs) { trace.packetMs = ms; trace.packetType = ev.data[0]; }
            }
            break;
        }
        }
        if (!IsActive()) break;   // session ended inside a handler
    }
}

void NetManager::CountRates() {
    const double now = EngineBridge::NowMs();
    if (m_rateWindowMs == 0) m_rateWindowMs = now;
    if (now - m_rateWindowMs < 1000.0) return;
    const double secs = (now - m_rateWindowMs) / 1000.0;
    m_rateWindowMs = now;
    for (uint8_t s = 0; s < kMaxPlayers; ++s) { m_rxTransformRate[s] = static_cast<int>(m_rxTransforms[s] / secs + 0.5); m_rxTransforms[s] = 0; }
    m_rxSnapshotRate = static_cast<int>(m_rxSnapshots / secs + 0.5); m_rxSnapshots = 0;
    m_txSnapshotRate = static_cast<int>(m_txSnapshots / secs + 0.5); m_txSnapshots = 0;
}

void NetManager::Dispatch(uint8_t slot, const uint8_t* data, size_t size) {
    const auto type = static_cast<PacketType>(data[0]);
    if (type == PacketType::PawnTransformSync && slot < kMaxPlayers) ++m_rxTransforms[slot];
    else if (type == PacketType::EnemySnapshotSync) ++m_rxSnapshots;
    if (type == PacketType::HandshakeRequest) { HandleHandshakeRequest(slot, data, size); return; }
    if (type == PacketType::HandshakeResponse) { HandleHandshakeResponse(data, size); return; }
    if (type == PacketType::Ping || type == PacketType::Pong) return;
    auto it = m_handlers.find(data[0]);
    if (it != m_handlers.end()) it->second(slot, data, size);
    else LogDebug("NetManager: no handler for packet type " + std::to_string(data[0]));
}

// ===========================================================================
// Single-PC test harness
// ===========================================================================
bool NetManager::StartSimulation(NetRole role, uint8_t count, std::string& why) {
    if (m_transport.GetRole() != NetRole::None) { why = "a real session is active"; return false; }
    if (role == NetRole::None) { why = "no role"; return false; }
    if (IsSimulated()) StopSimulation("restarting the simulation");
    uint8_t ready = 0;
    if (role == NetRole::Host) {
        if (count < 1 || count > kMaxClients) count = 1;
        for (uint8_t s = 1; s <= count; ++s) {
            ready |= static_cast<uint8_t>(1u << s);
            m_slotNames[s] = "Sim Player " + std::to_string(s + 1);
        }
        m_mySlot.store(0);
    } else {
        if (count < 1 || count >= kMaxPlayers) count = 1;
        m_mySlot.store(count);
    }
    m_simReady.store(ready);
    m_handshaken.store(true);
    m_simRole.store(static_cast<uint8_t>(role));
    GameLayer::OnSessionStarted();
    for (uint8_t s = 1; s < kMaxPlayers; ++s) {
        if (!(ready & (1u << s))) continue;
        GameLayer::OnPlayerJoined(s, false);
    }
    Log(std::string("NetManager: simulated ") + (role == NetRole::Host ? "host with " : "client in slot ") +
        std::to_string(count) + (role == NetRole::Host ? " client(s)" : "") + " (sends are dropped)");
    GameState::Get().SetStatus(std::string("SIMULATED ") + (role == NetRole::Host ? "host" : "client") + " session (single-PC test).");
    return true;
}

void NetManager::StopSimulation(const char* why) {
    if (!IsSimulated()) return;
    const bool wasClient = IsClient();
    m_simRole.store(0);
    m_simReady.store(0);
    m_handshaken.store(false);
    m_mySlot.store(0);
    for (uint8_t s = 0; s < kMaxPlayers; ++s) { m_transport.SetAuthenticated(s, false); if (s) m_slotNames[s].clear(); }
    Log(std::string("NetManager: simulation ended (") + why + ")");
    GameState::Get().ClearWarnings();
    SteamService::Get().ClearRichPresence();   // v0.12.0
    // Same cleanup as a real session, but a simulated client stays in its world.
    GameLayer::OnSessionEnded();
    GameState::Get().SetStatus("Simulation ended. Host a session or join one.");
    (void)wasClient;
}

void NetManager::ApplyConditioningFromConfig() {
    const Config::NetSim n = Config::NetConditioning();
    NetTransport::Conditioning c;
    c.latencyMs = n.latencyMs;
    c.jitterMs = n.jitterMs;
    c.lossPct = n.lossPct;
    m_transport.SetConditioning(c);
    if (c.latencyMs || c.jitterMs || c.lossPct > 0)
        Log("NetManager: network conditioning on (ini [Net]): latency " + std::to_string(c.latencyMs) + " ms, jitter " + std::to_string(c.jitterMs) +
            " ms, loss " + std::to_string(static_cast<int>(c.lossPct)) + "%");
}

std::string NetManager::ProbeNet(const std::string& cmd, const std::string& args) {
    std::vector<std::string> w;
    for (size_t i = 0, j; i < args.size(); i = j) {
        while (i < args.size() && args[i] == ' ') ++i;
        j = args.find(' ', i);
        if (j == std::string::npos) j = args.size();
        if (j > i) w.push_back(args.substr(i, j - i));
    }
    std::string reply;
    if (cmd == "netsim") {
        NetTransport::Conditioning c = m_transport.GetConditioning();
        if (w.size() == 1 && w[0] == "off") c = NetTransport::Conditioning{};
        else if (w.size() >= 1) {
            c.latencyMs = static_cast<uint32_t>(std::max(0, atoi(w[0].c_str())));
            c.jitterMs = w.size() >= 2 ? static_cast<uint32_t>(std::max(0, atoi(w[1].c_str()))) : 0;
            c.lossPct = w.size() >= 3 ? static_cast<float>(atof(w[2].c_str())) : 0.0f;
        }
        if (!w.empty()) m_transport.SetConditioning(c);
        c = m_transport.GetConditioning();
        char b[160];
        snprintf(b, sizeof(b), "network conditioning: latency %u ms, jitter %u ms, loss %.1f%%%s; %llu packets dropped so far", c.latencyMs, c.jitterMs,
                 c.lossPct, (c.latencyMs || c.jitterMs || c.lossPct > 0) ? "" : " (off)", static_cast<unsigned long long>(m_transport.ConditionedDrops()));
        reply = b;
    } else if (cmd == "fakeclient") {
        const std::string what = w.empty() ? "status" : w[0];
        uint8_t slot = static_cast<uint8_t>(w.size() >= 2 ? atoi(w[1].c_str()) : 2);
        if (what == "on") {
            const std::string name = w.size() >= 3 ? w[2] : "Fake Player " + std::to_string(slot + 1);
            if (!IsHost() || IsSimulated()) reply = "fakeclient: host a real session first (a simulation fakes its own clients)";
            else if (slot == 0 || slot >= kMaxPlayers) reply = "fakeclient: slot must be 1 or 2";
            else if (!m_transport.AddVirtualSlot(slot)) reply = "fakeclient: slot " + std::to_string(slot) + " is taken (a player or already fake)";
            else {
                HandshakeRequestPacket req{};   // as a joining client builds it (NetManager::Pump, Connected)
                CopyToField(req.playerName, name);
                req.passwordHash = m_passwordHash;
                for (const DlcInfo& d : InstalledDlc()) {
                    if (req.dlcCount >= kMaxDlcEntries) { req.dlcTruncated = 1; break; }
                    CopyToField(req.dlc[req.dlcCount].name, d.name);
                    req.dlc[req.dlcCount].tocCrc = d.tocCrc;
                    ++req.dlcCount;
                }
                Log("NetManager: fake client '" + name + "' joins in slot " + std::to_string(slot) + " (Player " + std::to_string(slot + 1) + ")");
                Dispatch(slot, reinterpret_cast<const uint8_t*>(&req), sizeof(req));
                reply = IsSlotReady(slot) ? "fake client '" + name + "' joined as Player " + std::to_string(slot + 1)
                                          : "fake client in slot " + std::to_string(slot) + " was refused (see the NetManager line above)";
                if (!IsSlotReady(slot)) m_transport.RemoveVirtualSlot(slot);
            }
        } else if (what == "off") {
            int n = 0;
            for (uint8_t s = 1; s < kMaxPlayers; ++s)
                if (m_transport.IsVirtualSlot(s) && (w.size() < 2 || s == slot)) { m_transport.RemoveVirtualSlot(s); ++n; }
            reply = std::to_string(n) + " fake client(s) leaving";
        } else {
            std::string list;
            for (uint8_t s = 1; s < kMaxPlayers; ++s)
                if (m_transport.IsVirtualSlot(s)) list += (list.empty() ? "" : ", ") + std::string("slot ") + std::to_string(s) + " '" + m_slotNames[s] + "'" + (IsSlotReady(s) ? "" : " (not handshaken)");
            reply = "fake clients: " + (list.empty() ? std::string("none") : list);
        }
    }
    Log("NetManager: probe " + cmd + ": " + reply);
    return reply;
}

bool NetManager::InjectPacket(uint8_t fromSlot, const std::vector<uint8_t>& bytes, std::string& why) {
    // v0.21.26 (item 6): a host's fake client's slot takes injected packets in a real session too
    const bool fake = !IsSimulated() && IsHost() && m_transport.IsVirtualSlot(fromSlot);
    if (!IsSimulated() && !fake) { why = "start a simulation first (probe: sim host [n] / sim client [slot]), or inject from a fake client's slot (fakeclient on)"; return false; }
    if (bytes.empty()) { why = "empty packet"; return false; }
    const bool fromHost = IsClient();               // a simulated client receives from the host
    if (fromHost) fromSlot = kSlotHost;
    else if (fromSlot == 0 || fromSlot >= kMaxPlayers) { why = "slot must be 1 or 2"; return false; }
    // Handshake requests come before authentication; everything else needs a ready slot.
    const bool handshake = static_cast<PacketType>(bytes[0]) == PacketType::HandshakeRequest;
    const bool auth = fromHost || handshake || IsSlotReady(fromSlot);
    const PacketVerdict v = CheckPacket(bytes.data(), bytes.size(), fromHost, auth);
    if (v != PacketVerdict::Accept) { why = std::string("rejected by PacketRules: ") + VerdictName(v); return false; }
    Log("NetManager: injected packet type 0x" + [&] { char b[8]; snprintf(b, sizeof(b), "%02X", bytes[0]); return std::string(b); }() +
        " (" + std::to_string(bytes.size()) + " bytes) from slot " + std::to_string(fromSlot));
    Dispatch(fromSlot, bytes.data(), bytes.size());
    return true;
}

void NetManager::HandleHandshakeRequest(uint8_t slot, const uint8_t* data, size_t size) {
    if (!IsHost() || slot == 0 || slot >= kMaxPlayers) return;
    // Protocol 411 grew the request; an older client sends the short form (zero-filled here).
    HandshakeRequestPacket reqCopy{};
    reqCopy.dlcCount = 0;
    std::memcpy(&reqCopy, data, std::min(size, sizeof(reqCopy)));
    const HandshakeRequestPacket* req = &reqCopy;

    HandshakeResponsePacket resp{};
    auto reject = [&](const std::string& why) {
        resp.accepted = 0;
        CopyToField(resp.rejectionReason, why);
        SendToSlot(slot, CH_LOBBY, resp, true);
        m_transport.Kick(slot);
        if (IsSimulated()) m_simReady.fetch_and(static_cast<uint8_t>(~(1u << slot)));
        Log("NetManager: rejected slot " + std::to_string(slot) + ": " + why);
    };

    // v0.17.0 (user request 2026-10-18): any version difference is refused, not only a protocol change.
    if (req->protocolVersion != ME3LE_COOP_PROTOCOL_VERSION || !VersionMatches(req->versionString)) {
        reject("Version mismatch: host v" ME3LE_COOP_VERSION_STRING ", you v" + SafeString(req->versionString) +
               ". Every player needs the same mod version.");
        return;
    }
    // v0.16.0 (protocol 429): the three games share protocol numbers; the handshake says which game it is.
    if (!HandshakeGameMatches(*req)) {
        reject(std::string("Wrong game: the host plays ") + GameInfo::kGameTitle + ", you " + GameInfo::GameName(req->gameId) + ".");
        return;
    }
    if (m_passwordHash != 0 && req->passwordHash != m_passwordHash) {
        reject("Wrong session password.");
        return;
    }
    if (m_transport.IsAuthenticated(slot)) return;   // duplicate handshake

    // v0.11.0 (two-PC: after a crash the client rejoined as Player 3; its dead slot lingered 10 s): the
    // same name from the same address while that player's old slot is still open is the same player. Drop
    // the old slot at once and ask the client to connect again; it gets its old slot back.
    if (!IsSimulated()) {
        const std::string name = SafeString(req->playerName), ip = m_transport.SlotIp(slot);
        for (uint8_t s = 1; s < kMaxPlayers; ++s) {
            if (s == slot || !m_transport.IsAuthenticated(s) || m_slotNames[s] != name || ip.empty() || m_transport.SlotIp(s) != ip) continue;
            Log("NetManager: '" + name + "' is connecting again from " + ip + " while Player " + std::to_string(s + 1) +
                " (the same player) is still open; dropping that slot and asking them to rejoin");
            m_transport.HardKick(s);
            reject(std::string(kRejoinPrefix) + "Old connection closed; joining again...");   // fits rejectionReason[64]
            return;
        }
    }

    // v0.6.0: installed DLC must match; mods may differ (warning) unless the host requires them.
    std::vector<DlcInfo> theirs;
    for (uint8_t i = 0; i < req->dlcCount && i < kMaxDlcEntries; ++i) {
        DlcInfo d;
        d.name = SafeString(req->dlc[i].name);
        d.tocCrc = req->dlc[i].tocCrc;
        if (!d.name.empty()) theirs.push_back(d);
    }
    const DlcDiff diff = CompareDlc(InstalledDlc(), theirs);
    const std::string who = "Player " + std::to_string(slot + 1) + " (" + SafeString(req->playerName) + ")";
    if (diff.OfficialMismatch()) {
        CopyToField(resp.warning, diff.Describe());
        Log("NetManager: " + who + " DLC differs from the host's: " + diff.Describe(1000));
        reject("Your DLC install differs from the host's (repair the game).");
        return;
    }
    std::string modWarning;
    if (diff.ModMismatch() || req->dlcTruncated) {
        modWarning = diff.ModMismatch() ? "Mods differ: " + diff.Describe() : "Too many DLC folders to compare all of them.";
        Log("NetManager: " + who + " mods differ from the host's: " + diff.Describe(1000) +
            (req->dlcTruncated ? " (client list truncated)" : ""));
        if (GameState::Get().Settings().requireMatchingMods.load()) {
            CopyToField(resp.warning, modWarning);
            reject("Your mods differ from the host's (the host requires matching mods).");
            return;
        }
    }

    m_slotNames[slot] = SafeString(req->playerName);
    m_transport.SetAuthenticated(slot, true);       // before responding: see NetTransport gating
    if (IsSimulated()) m_simReady.fetch_or(static_cast<uint8_t>(1u << slot));

    resp.accepted = 1;
    resp.assignedPlayerIndex = slot;
    GameLayer::FillHandshakeResponse(resp);   // v0.16.0: mission map, the host's save
    CopyToField(resp.warning, modWarning);
    GameState::Get().SetWarning(slot, modWarning.empty() ? "" : "Player " + std::to_string(slot + 1) + ": " + modWarning);
    SendToSlot(slot, CH_LOBBY, resp, true);
    Log("NetManager: accepted '" + m_slotNames[slot] + "' as Player " + std::to_string(slot + 1));
    GameState::Get().SetStatus("Player " + std::to_string(slot + 1) + " (" + m_slotNames[slot] + ") joined.");

    GameLayer::OnPlayerJoined(slot, true);
}

void NetManager::HandleHandshakeResponse(const uint8_t* data, size_t size) {
    if (!IsClient()) return;
    (void)size;
    auto* resp = reinterpret_cast<const HandshakeResponsePacket*>(data);
    if (!resp->accepted) {
        const std::string reason = SafeString(resp->rejectionReason);
        if (reason.rfind(kRejoinPrefix, 0) == 0) {   // v0.11.0: not an end; the host freed our old slot
            Log("NetManager: " + reason.substr(strlen(kRejoinPrefix)));
            GameState::Get().SetStatus(reason.substr(strlen(kRejoinPrefix)));
            m_transport.Stop();
            m_handshaken.store(false);
            m_rejoinAtMs = EngineBridge::NowMs() + 2000.0;
            return;
        }
        const std::string detail = SafeString(resp->warning);
        OnSessionEnded("Rejected by host: " + SafeString(resp->rejectionReason) + (detail.empty() ? "" : " (" + detail + ")"));
        return;
    }
    if (resp->assignedPlayerIndex < 1 || resp->assignedPlayerIndex >= kMaxPlayers) {
        OnSessionEnded("Host assigned an invalid player slot.");
        return;
    }
    // v0.17.0: a host older than this check accepts other versions; the client refuses them too.
    if (!VersionMatches(resp->serverVersionString)) {
        OnSessionEnded("Version mismatch: host v" + SafeString(resp->serverVersionString) + ", you v" ME3LE_COOP_VERSION_STRING
                       ". Every player needs the same mod version.");
        return;
    }
    m_mySlot.store(resp->assignedPlayerIndex);
    m_handshaken.store(true);
    m_transport.SetAuthenticated(kSlotHost, true);

    std::string msg = "Connected as Player " + std::to_string(resp->assignedPlayerIndex + 1) +
                      " (host v" + SafeString(resp->serverVersionString) + ").";
    GameLayer::OnHostSaveAdvertised(*resp);
    GameState::Get().SetStatus(msg);
    const std::string warning = SafeString(resp->warning);
    if (!warning.empty()) {
        GameState::Get().SetWarning(0, "Host: " + warning);
        Log("NetManager: the host warns: " + warning);
    }
    Log("NetManager: " + msg);
    GameLayer::OnJoinedHost(*resp);   // v0.16.0: await the host's save, start the squad, the host's mission map
}

} // namespace ME3Coop
