#include "SteamService.hpp"

#include <windows.h>

#include <steam/steam_api_flat.h>
#include <steam/isteamnetworkingsockets.h>
#include <steam/isteamnetworkingutils.h>

#include <algorithm>
#include <chrono>
#include <cstdlib>
#include <cstring>
#include <deque>

#include "Core/Log.hpp"

namespace ME3Coop {

namespace {
double NowMs() {
    return std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now().time_since_epoch()).count();
}
void HereMarker() {}

// The flat API, resolved with GetProcAddress (decltype keeps each signature exactly as the SDK declares it).
#define STEAM_FNS(X)                                                              \
    X(SteamAPI_InitFlat) X(SteamAPI_IsSteamRunning) X(SteamAPI_GetHSteamPipe)     \
    X(SteamAPI_ManualDispatch_Init) X(SteamAPI_ManualDispatch_RunFrame)           \
    X(SteamAPI_ManualDispatch_GetNextCallback) X(SteamAPI_ManualDispatch_FreeLastCallback) \
    X(SteamAPI_SteamUser_v023) X(SteamAPI_SteamFriends_v018) X(SteamAPI_SteamUtils_v011) \
    X(SteamAPI_SteamNetworkingSockets_SteamAPI_v013) X(SteamAPI_SteamNetworkingUtils_SteamAPI_v004) \
    X(SteamAPI_ISteamUser_GetSteamID) X(SteamAPI_ISteamUtils_GetAppID)            \
    X(SteamAPI_ISteamFriends_GetPersonaName) X(SteamAPI_ISteamFriends_GetFriendCount) \
    X(SteamAPI_ISteamFriends_GetFriendByIndex) X(SteamAPI_ISteamFriends_GetFriendPersonaName) \
    X(SteamAPI_ISteamFriends_GetFriendGamePlayed) X(SteamAPI_ISteamFriends_SetRichPresence) \
    X(SteamAPI_ISteamFriends_ClearRichPresence) X(SteamAPI_ISteamFriends_GetFriendRichPresence) \
    X(SteamAPI_ISteamFriends_InviteUserToGame) X(SteamAPI_ISteamFriends_ActivateGameOverlayInviteDialogConnectString) \
    X(SteamAPI_ISteamNetworkingSockets_CreateListenSocketP2P) X(SteamAPI_ISteamNetworkingSockets_ConnectP2P) \
    X(SteamAPI_ISteamNetworkingSockets_AcceptConnection) X(SteamAPI_ISteamNetworkingSockets_CloseConnection) \
    X(SteamAPI_ISteamNetworkingSockets_CloseListenSocket) X(SteamAPI_ISteamNetworkingSockets_SendMessageToConnection) \
    X(SteamAPI_ISteamNetworkingSockets_ReceiveMessagesOnPollGroup) X(SteamAPI_ISteamNetworkingSockets_CreatePollGroup) \
    X(SteamAPI_ISteamNetworkingSockets_SetConnectionPollGroup) X(SteamAPI_ISteamNetworkingSockets_GetConnectionInfo) \
    X(SteamAPI_ISteamNetworkingSockets_GetConnectionRealTimeStatus) \
    X(SteamAPI_ISteamNetworkingUtils_InitRelayNetworkAccess) X(SteamAPI_ISteamNetworkingUtils_GetRelayNetworkStatus) \
    X(SteamAPI_SteamNetworkingIdentity_SetSteamID64) X(SteamAPI_SteamNetworkingIdentity_GetSteamID64) \
    X(SteamAPI_SteamNetworkingMessage_t_Release)

struct Fns {
#define DECL(n) decltype(&::n) n = nullptr;
    STEAM_FNS(DECL)
#undef DECL
};

const char* AvailabilityName(int a) {
    switch (a) {
    case k_ESteamNetworkingAvailability_CannotTry: return "cannot try";
    case k_ESteamNetworkingAvailability_Failed: return "failed";
    case k_ESteamNetworkingAvailability_Previously: return "lost";
    case k_ESteamNetworkingAvailability_Retrying: return "retrying";
    case k_ESteamNetworkingAvailability_NeverTried: return "not tried yet";
    case k_ESteamNetworkingAvailability_Waiting: return "waiting";
    case k_ESteamNetworkingAvailability_Attempting: return "connecting";
    case k_ESteamNetworkingAvailability_Current: return "OK";
    default: return "unknown";
    }
}
}  // namespace

// ---------------------------------------------------------------------------
// The P2P backend NetTransport drives (its network thread).
// ---------------------------------------------------------------------------
class SteamBackend : public IP2PBackend {
public:
    explicit SteamBackend(SteamService::Impl& s) : m_s(s) {}
    const char* Name() const override { return "Steam"; }
    bool Listen() override;
    uint32_t Connect(uint64_t peer) override;
    void Accept(uint32_t conn) override;
    void Close(uint32_t conn, bool linger, const char* why) override;
    bool Send(uint32_t conn, uint8_t channel, const uint8_t* data, size_t size, bool reliable) override;
    void Poll(std::vector<P2PEvent>& out) override;
    bool Stats(uint32_t conn, uint32_t& rttMs, float& loss) override;
    std::string Describe(uint32_t conn) override;
    void Shutdown() override;
private:
    SteamService::Impl& m_s;
    std::vector<uint8_t> m_buf;
};

struct SteamService::Impl {
    Fns f;
    HMODULE dll = nullptr;
    bool tried = false, on = false;
    std::string reason = "not started";
    HSteamPipe pipe = 0;
    ISteamUser* user = nullptr;
    ISteamFriends* friends = nullptr;
    ISteamUtils* utils = nullptr;
    ISteamNetworkingSockets* sockets = nullptr;
    ISteamNetworkingUtils* netUtils = nullptr;
    uint64_t myId = 0;
    uint32_t appId = 0;
    std::string persona;
    int relay = k_ESteamNetworkingAvailability_Unknown;
    // Filled by Pump, drained by the backend (network thread).
    std::deque<SteamNetConnectionStatusChangedCallback_t> status;
    HSteamListenSocket listen = k_HSteamListenSocket_Invalid;
    HSteamNetPollGroup poll = k_HSteamNetPollGroup_Invalid;
    uint64_t pendingJoin = 0;
    std::vector<SteamFriendRow> friendRows;
    double nextFriendsMs = 0, lastPumpMs = 0;
    bool presenceSet = false;
    std::mutex* mu = nullptr;          // the service mutex (the backend takes the status queue under it)
    SteamBackend backend{ *this };
};

SteamService& SteamService::Get() {
    static SteamService instance;
    return instance;
}

uint64_t SteamService::ParseJoin(const std::string& connect) {
    const size_t at = connect.find(kJoinPrefix);
    if (at == std::string::npos) return 0;
    const char* p = connect.c_str() + at + strlen(kJoinPrefix);
    char* end = nullptr;
    const unsigned long long id = strtoull(p, &end, 10);
    return end != p ? static_cast<uint64_t>(id) : 0;
}

bool SteamService::Init() {
    std::lock_guard<std::mutex> lk(m_mu);
    if (m) return m->on;
    m = new Impl();
    m->mu = &m_mu;
    Impl& s = *m;
    s.tried = true;
    auto off = [&](const std::string& why) {
        s.reason = why;
        Log("SteamService: Steam: off (" + why + "); IP (LAN/ENet) works as before");
        return false;
    };
    // Our ASI's folder first (the zip ships the DLL next to the ASI), then the game's folder.
    wchar_t path[MAX_PATH] = {0};
    HMODULE self = nullptr;
    GetModuleHandleExW(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS | GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT,
                       reinterpret_cast<LPCWSTR>(&HereMarker), &self);
    GetModuleFileNameW(self, path, MAX_PATH);
    std::wstring dir(path);
    dir = dir.substr(0, dir.find_last_of(L"\\/") + 1);
    s.dll = LoadLibraryW((dir + L"steam_api64.dll").c_str());
    if (!s.dll) {
        GetModuleFileNameW(nullptr, path, MAX_PATH);
        std::wstring exeDir(path);
        exeDir = exeDir.substr(0, exeDir.find_last_of(L"\\/") + 1);
        s.dll = LoadLibraryW((exeDir + L"steam_api64.dll").c_str());
    }
    if (!s.dll) return off("steam_api64.dll not found next to the ASI or the game");
#define LOAD(n) s.f.n = reinterpret_cast<decltype(&::n)>(reinterpret_cast<void*>(GetProcAddress(s.dll, #n))); \
                if (!s.f.n) return off(std::string("steam_api64.dll has no ") + #n + " (other SDK version)");
    STEAM_FNS(LOAD)
#undef LOAD
    if (!s.f.SteamAPI_IsSteamRunning()) return off("the Steam client isn't running");
    SteamErrMsg err = {0};
    const ESteamAPIInitResult r = s.f.SteamAPI_InitFlat(&err);
    if (r != k_ESteamAPIInitResult_OK) return off("SteamAPI_InitFlat failed (" + std::to_string(static_cast<int>(r)) + ": " + err + ")");
    s.f.SteamAPI_ManualDispatch_Init();
    s.pipe = s.f.SteamAPI_GetHSteamPipe();
    s.user = s.f.SteamAPI_SteamUser_v023();
    s.friends = s.f.SteamAPI_SteamFriends_v018();
    s.utils = s.f.SteamAPI_SteamUtils_v011();
    s.sockets = s.f.SteamAPI_SteamNetworkingSockets_SteamAPI_v013();
    s.netUtils = s.f.SteamAPI_SteamNetworkingUtils_SteamAPI_v004();
    if (!s.user || !s.friends || !s.utils || !s.sockets || !s.netUtils) return off("a Steam interface is missing");
    s.myId = s.f.SteamAPI_ISteamUser_GetSteamID(s.user);
    s.appId = s.f.SteamAPI_ISteamUtils_GetAppID(s.utils);
    const char* name = s.f.SteamAPI_ISteamFriends_GetPersonaName(s.friends);
    s.persona = name ? name : "";
    s.f.SteamAPI_ISteamNetworkingUtils_InitRelayNetworkAccess(s.netUtils);
    s.on = true;
    s.reason.clear();
    Log("SteamService: Steam: on, app " + std::to_string(s.appId) + ", " + std::to_string(s.myId) + " (" + s.persona +
        "); relay network access requested");
    // Launched from an invite while the game wasn't running: Steam adds the connect string to the command line.
    const uint64_t cmd = ParseJoin(GetCommandLineA());
    if (cmd) { s.pendingJoin = cmd; Log("SteamService: the command line asks to join " + std::to_string(cmd)); }
    return true;
}

bool SteamService::On() const { std::lock_guard<std::mutex> lk(m_mu); return m && m->on; }
uint64_t SteamService::MySteamId() const { std::lock_guard<std::mutex> lk(m_mu); return m && m->on ? m->myId : 0; }
std::string SteamService::PersonaName() const { std::lock_guard<std::mutex> lk(m_mu); return m && m->on ? m->persona : std::string(); }
uint32_t SteamService::AppId() const { std::lock_guard<std::mutex> lk(m_mu); return m && m->on ? m->appId : 0; }
IP2PBackend* SteamService::Backend() { std::lock_guard<std::mutex> lk(m_mu); return m && m->on ? &m->backend : nullptr; }

std::string SteamService::StatusLine() const {
    std::lock_guard<std::mutex> lk(m_mu);
    if (!m) return "Steam: not started";
    if (!m->on) return "Steam: off (" + m->reason + ")";
    return "Steam: on, app " + std::to_string(m->appId) + ", " + std::to_string(m->myId) + " (" + m->persona + "), relay " +
           AvailabilityName(m->relay);
}

void SteamService::Pump() {
    std::lock_guard<std::mutex> lk(m_mu);
    if (!m || !m->on) return;
    Impl& s = *m;
    s.lastPumpMs = NowMs();
    s.f.SteamAPI_ManualDispatch_RunFrame(s.pipe);
    CallbackMsg_t msg;
    while (s.f.SteamAPI_ManualDispatch_GetNextCallback(s.pipe, &msg)) {
        switch (msg.m_iCallback) {
        case SteamNetConnectionStatusChangedCallback_t::k_iCallback:
            if (msg.m_cubParam >= static_cast<int>(sizeof(SteamNetConnectionStatusChangedCallback_t)) && s.status.size() < 256)
                s.status.push_back(*reinterpret_cast<const SteamNetConnectionStatusChangedCallback_t*>(msg.m_pubParam));
            break;
        case GameRichPresenceJoinRequested_t::k_iCallback: {
            auto* j = reinterpret_cast<const GameRichPresenceJoinRequested_t*>(msg.m_pubParam);
            char connect[k_cchMaxRichPresenceValueLength + 1] = {0};
            memcpy(connect, j->m_rgchConnect, k_cchMaxRichPresenceValueLength);
            const uint64_t id = ParseJoin(connect);
            Log("SteamService: Steam asks us to join (" + std::string(connect) + ")" + (id ? "" : ": not a co-op connect string"));
            if (id) s.pendingJoin = id;
            break;
        }
        case SteamRelayNetworkStatus_t::k_iCallback: {
            auto* r = reinterpret_cast<const SteamRelayNetworkStatus_t*>(msg.m_pubParam);
            if (r->m_eAvail != s.relay) {
                s.relay = r->m_eAvail;
                Log(std::string("SteamService: relay network ") + AvailabilityName(s.relay) + (r->m_debugMsg[0] ? std::string(" (") + r->m_debugMsg + ")" : ""));
            }
            break;
        }
        default:
            break;   // call results and other callbacks: nothing we asked for
        }
        s.f.SteamAPI_ManualDispatch_FreeLastCallback(s.pipe);
    }
}

void SteamService::Tick(double nowMs, TickTimes* times) {
    const double t0 = NowMs();
    bool pump = false;
    {
        std::lock_guard<std::mutex> lk(m_mu);
        if (!m || !m->on) return;
        pump = nowMs - m->lastPumpMs > 50.0;       // nobody (no Steam session thread) pumped lately
    }
    if (pump) Pump();
    const double t1 = NowMs();
    if (times) times->callbacksMs = t1 - t0;
    std::lock_guard<std::mutex> lk(m_mu);
    Impl& s = *m;
    if (nowMs < s.nextFriendsMs) return;
    s.nextFriendsMs = nowMs + 3000.0;
    std::vector<SteamFriendRow> rows;
    const int flags = k_EFriendFlagImmediate;
    const int n = s.f.SteamAPI_ISteamFriends_GetFriendCount(s.friends, flags);
    for (int i = 0; i < n && i < 500; ++i) {
        const uint64_t id = s.f.SteamAPI_ISteamFriends_GetFriendByIndex(s.friends, i, flags);
        FriendGameInfo_t game{};
        const bool playing = s.f.SteamAPI_ISteamFriends_GetFriendGamePlayed(s.friends, id, &game) &&
                             static_cast<uint32_t>(game.m_gameID.ToUint64() & 0xFFFFFFu) == s.appId;
        const char* connect = s.f.SteamAPI_ISteamFriends_GetFriendRichPresence(s.friends, id, "connect");
        const uint64_t host = connect ? ParseJoin(connect) : 0;
        if (!playing && !host) continue;
        SteamFriendRow r;
        r.id = id;
        const char* name = s.f.SteamAPI_ISteamFriends_GetFriendPersonaName(s.friends, id);
        r.name = name ? name : std::to_string(id);
        r.playingThisGame = playing;
        r.joinable = host != 0;
        r.joinHost = host;
        rows.push_back(r);
    }
    s.friendRows.swap(rows);
    if (times) times->friendsMs = NowMs() - t1;
}

void SteamService::SetRichPresence(const std::string& connect, const std::string& status) {
    std::lock_guard<std::mutex> lk(m_mu);
    if (!m || !m->on) return;
    m->f.SteamAPI_ISteamFriends_SetRichPresence(m->friends, "connect", connect.c_str());
    m->f.SteamAPI_ISteamFriends_SetRichPresence(m->friends, "status", status.c_str());
    if (!m->presenceSet) Log("SteamService: rich presence set (" + connect + ", " + status + ")");
    m->presenceSet = true;
}

void SteamService::ClearRichPresence() {
    std::lock_guard<std::mutex> lk(m_mu);
    if (!m || !m->on || !m->presenceSet) return;
    m->f.SteamAPI_ISteamFriends_ClearRichPresence(m->friends);
    m->presenceSet = false;
    Log("SteamService: rich presence cleared");
}

bool SteamService::Invite(uint64_t friendId) {
    std::lock_guard<std::mutex> lk(m_mu);
    if (!m || !m->on) return false;
    const std::string connect = std::string(kJoinPrefix) + std::to_string(m->myId);
    const bool ok = m->f.SteamAPI_ISteamFriends_InviteUserToGame(m->friends, friendId, connect.c_str());
    Log("SteamService: invited " + std::to_string(friendId) + (ok ? "" : " (Steam refused)"));
    return ok;
}

void SteamService::OpenInviteOverlay() {
    std::lock_guard<std::mutex> lk(m_mu);
    if (!m || !m->on) return;
    const std::string connect = std::string(kJoinPrefix) + std::to_string(m->myId);
    m->f.SteamAPI_ISteamFriends_ActivateGameOverlayInviteDialogConnectString(m->friends, connect.c_str());
    Log("SteamService: asked Steam for its invite dialog (it shows in game when ME LE was started from a Steam install; S3)");
}

std::vector<SteamFriendRow> SteamService::Friends() const {
    std::lock_guard<std::mutex> lk(m_mu);
    return m ? m->friendRows : std::vector<SteamFriendRow>();
}

uint64_t SteamService::TakePendingJoin() {
    std::lock_guard<std::mutex> lk(m_mu);
    if (!m) return 0;
    const uint64_t id = m->pendingJoin;
    m->pendingJoin = 0;
    return id;
}

// ---------------------------------------------------------------------------
// SteamBackend (NetTransport's network thread). Steam's networking calls are thread-safe; the status
// queue is shared with Pump under the service mutex.
// ---------------------------------------------------------------------------
bool SteamBackend::Listen() {
    if (m_s.listen == k_HSteamListenSocket_Invalid)
        m_s.listen = m_s.f.SteamAPI_ISteamNetworkingSockets_CreateListenSocketP2P(m_s.sockets, 0, 0, nullptr);
    if (m_s.poll == k_HSteamNetPollGroup_Invalid) m_s.poll = m_s.f.SteamAPI_ISteamNetworkingSockets_CreatePollGroup(m_s.sockets);
    const bool ok = m_s.listen != k_HSteamListenSocket_Invalid && m_s.poll != k_HSteamNetPollGroup_Invalid;
    Log(std::string("SteamService: P2P listen socket ") + (ok ? "up (virtual port 0)" : "FAILED"));
    return ok;
}

uint32_t SteamBackend::Connect(uint64_t peer) {
    if (m_s.poll == k_HSteamNetPollGroup_Invalid) m_s.poll = m_s.f.SteamAPI_ISteamNetworkingSockets_CreatePollGroup(m_s.sockets);
    SteamNetworkingIdentity id;
    memset(&id, 0, sizeof(id));
    m_s.f.SteamAPI_SteamNetworkingIdentity_SetSteamID64(&id, peer);
    const HSteamNetConnection c = m_s.f.SteamAPI_ISteamNetworkingSockets_ConnectP2P(m_s.sockets, id, 0, 0, nullptr);
    if (c != k_HSteamNetConnection_Invalid) m_s.f.SteamAPI_ISteamNetworkingSockets_SetConnectionPollGroup(m_s.sockets, c, m_s.poll);
    return c;
}

void SteamBackend::Accept(uint32_t conn) {
    const EResult r = m_s.f.SteamAPI_ISteamNetworkingSockets_AcceptConnection(m_s.sockets, conn);
    m_s.f.SteamAPI_ISteamNetworkingSockets_SetConnectionPollGroup(m_s.sockets, conn, m_s.poll);
    if (r != k_EResultOK) Log("SteamService: AcceptConnection " + std::to_string(conn) + " returned " + std::to_string(static_cast<int>(r)));
}

void SteamBackend::Close(uint32_t conn, bool linger, const char* why) {
    m_s.f.SteamAPI_ISteamNetworkingSockets_CloseConnection(m_s.sockets, conn, 0, why, linger);
}

bool SteamBackend::Send(uint32_t conn, uint8_t channel, const uint8_t* data, size_t size, bool reliable) {
    // One connection carries every channel: a 1-byte channel prefix keeps NetEvent::channel (reliable
    // messages are ordered on the connection; unreliable transforms don't need order).
    m_buf.resize(size + 1);
    m_buf[0] = channel;
    memcpy(m_buf.data() + 1, data, size);
    const int flags = reliable ? k_nSteamNetworkingSend_ReliableNoNagle : k_nSteamNetworkingSend_UnreliableNoDelay;
    const EResult r = m_s.f.SteamAPI_ISteamNetworkingSockets_SendMessageToConnection(m_s.sockets, conn, m_buf.data(),
                                                                                   static_cast<uint32>(m_buf.size()), flags, nullptr);
    return r == k_EResultOK;
}

void SteamBackend::Poll(std::vector<P2PEvent>& out) {
    SteamService::Get().Pump();
    std::deque<SteamNetConnectionStatusChangedCallback_t> status;
    {
        // Pump already returned; take the queue (the service mutex guards it).
        std::lock_guard<std::mutex> lk(*m_s.mu);
        status.swap(m_s.status);
    }
    for (auto& cb : status) {
        SteamNetworkingIdentity remote = cb.m_info.m_identityRemote;
        const uint64_t peer = m_s.f.SteamAPI_SteamNetworkingIdentity_GetSteamID64(&remote);
        P2PEvent e;
        e.conn = cb.m_hConn;
        e.peer = peer;
        switch (cb.m_info.m_eState) {
        case k_ESteamNetworkingConnectionState_Connecting:
            if (cb.m_info.m_hListenSocket == k_HSteamListenSocket_Invalid || cb.m_info.m_hListenSocket != m_s.listen) continue;   // our own outgoing
            e.kind = P2PEvent::Kind::Incoming;
            break;
        case k_ESteamNetworkingConnectionState_Connected:
            e.kind = P2PEvent::Kind::Connected;
            break;
        case k_ESteamNetworkingConnectionState_ClosedByPeer:
        case k_ESteamNetworkingConnectionState_ProblemDetectedLocally:
            e.kind = P2PEvent::Kind::Closed;
            e.why = std::string(cb.m_info.m_eState == k_ESteamNetworkingConnectionState_ClosedByPeer ? "closed by peer" : "problem") +
                    (cb.m_info.m_szEndDebug[0] ? std::string(": ") + cb.m_info.m_szEndDebug : std::string());
            m_s.f.SteamAPI_ISteamNetworkingSockets_CloseConnection(m_s.sockets, cb.m_hConn, 0, nullptr, false);   // free it
            break;
        default:
            continue;   // FindingRoute, None (after our own close)
        }
        out.push_back(std::move(e));
    }
    if (m_s.poll == k_HSteamNetPollGroup_Invalid) return;
    SteamNetworkingMessage_t* msgs[32];
    for (int round = 0; round < 16; ++round) {
        const int n = m_s.f.SteamAPI_ISteamNetworkingSockets_ReceiveMessagesOnPollGroup(m_s.sockets, m_s.poll, msgs, 32);
        if (n <= 0) break;
        for (int i = 0; i < n; ++i) {
            SteamNetworkingMessage_t* msg = msgs[i];
            if (msg->m_cbSize >= 2) {
                P2PEvent e;
                e.kind = P2PEvent::Kind::Message;
                e.conn = msg->m_conn;
                e.peer = m_s.f.SteamAPI_SteamNetworkingIdentity_GetSteamID64(&msg->m_identityPeer);
                const uint8_t* p = static_cast<const uint8_t*>(msg->m_pData);
                e.channel = p[0];
                e.data.assign(p + 1, p + msg->m_cbSize);
                out.push_back(std::move(e));
            }
            m_s.f.SteamAPI_SteamNetworkingMessage_t_Release(msg);
        }
        if (n < 32) break;
    }
}

bool SteamBackend::Stats(uint32_t conn, uint32_t& rttMs, float& loss) {
    SteamNetConnectionRealTimeStatus_t st;
    memset(&st, 0, sizeof(st));
    if (m_s.f.SteamAPI_ISteamNetworkingSockets_GetConnectionRealTimeStatus(m_s.sockets, conn, &st, 0, nullptr) != k_EResultOK) return false;
    rttMs = st.m_nPing > 0 ? static_cast<uint32_t>(st.m_nPing) : 0;
    loss = st.m_flConnectionQualityLocal >= 0.0f ? std::max(0.0f, std::min(1.0f, 1.0f - st.m_flConnectionQualityLocal)) : 0.0f;
    return true;
}

std::string SteamBackend::Describe(uint32_t conn) {
    SteamNetConnectionInfo_t info;
    memset(&info, 0, sizeof(info));
    if (!m_s.f.SteamAPI_ISteamNetworkingSockets_GetConnectionInfo(m_s.sockets, conn, &info)) return "?";
    return (info.m_nFlags & k_nSteamNetworkConnectionInfoFlags_Relayed) ? "relay" : "direct";
}

void SteamBackend::Shutdown() {
    if (m_s.listen != k_HSteamListenSocket_Invalid) {
        m_s.f.SteamAPI_ISteamNetworkingSockets_CloseListenSocket(m_s.sockets, m_s.listen);
        m_s.listen = k_HSteamListenSocket_Invalid;
        Log("SteamService: P2P listen socket closed");
    }
}

} // namespace ME3Coop
