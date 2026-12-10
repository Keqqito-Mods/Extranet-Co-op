#include "PortHud.hpp"
#include "PortPad.hpp"

#include <windows.h>

#include <algorithm>
#include <cmath>
#include <cstdio>
#include <cstring>

#include "Core/Log.hpp"
#include "Network/NetManager.hpp"
#include "Util/Validation.hpp"
#include "Util/KeyNames.hpp"
#include "EngineBridge.hpp"
#include "Gamepad.hpp"
#include "GameState.hpp"
#include "PortCombat.hpp"
#include "PortSquad.hpp"

namespace ME3Coop {

using namespace Sdk;

static constexpr double kPingLifeMs = 5000.0;
static constexpr double kChatLifeMs = 10000.0;
static constexpr size_t kChatKeep = 8;

PortHud& PortHud::Get() {
    static PortHud instance;
    return instance;
}

void PortHud::Initialize() {
    NetManager& net = NetManager::Get();
    net.RegisterHandler(PacketType::ChatMessage, [this](uint8_t slot, const uint8_t* d, size_t) {
        ChatMessagePacket p; memcpy(&p, d, sizeof(p));
        HandleChat(slot, p);
    });
    net.RegisterHandler(PacketType::PingMarker, [this](uint8_t slot, const uint8_t* d, size_t) {
        PingMarkerPacket p; memcpy(&p, d, sizeof(p));
        HandlePing(slot, p);
    });
    net.RegisterHandler(PacketType::ConnectionStats, [this](uint8_t, const uint8_t* d, size_t) {
        if (!NetManager::Get().IsClient()) return;
        memcpy(&m_stats, d, sizeof(m_stats));
        if (m_stats.count > kMaxPlayers) m_stats.count = kMaxPlayers;
        m_statsAtMs = EngineBridge::NowMs();
    });
}

// v0.6.0 (roadmap stage 1 item 12): the host measures every link (ENet RTT and loss, packets per
// second) and sends the whole table to everyone once a second.
void PortHud::StatsTick(double now) {
    NetManager& net = NetManager::Get();
    if (!net.IsHost() || now - m_lastStatsMs < 1000.0) return;
    m_lastStatsMs = now;
    ConnectionStatsPacket p{};
    for (uint8_t s = 0; s < kMaxPlayers; ++s) {
        if (!net.IsSlotReady(s)) continue;
        ConnectionStatsEntry& e = p.entries[p.count++];
        e.playerIndex = s;
        e.snapshotsPerSec = static_cast<uint8_t>(std::min(255, net.TxSnapshotRate()));
        if (s == 0) continue;
        e.rttMs = static_cast<uint16_t>(std::min<uint32_t>(65535, net.RoundTripTo(s)));
        e.lossPermille = static_cast<uint16_t>(std::min(1000.0f, net.PacketLoss(s) * 1000.0f));
        e.transformsPerSec = static_cast<uint8_t>(std::min(255, net.RxTransformRate(s)));
    }
    m_stats = p;
    m_statsAtMs = now;
    if (net.ConnectedClientCount() > 0) net.Broadcast(CH_LOBBY, p, false);
}

std::string PortHud::NameOf(uint8_t slot) const {
    return PortSquad::Get().PlayerName(slot);
}

void PortHud::OnSessionEnded() {
    m_stats = ConnectionStatsPacket{};
    m_statsAtMs = 0;
    m_pings.clear();
    m_chat.clear();
    for (uint8_t s = 0; s < kMaxPlayers; ++s) m_lastRelayPingMs[s] = m_lastRelayChatMs[s] = -1e9;
}

void PortHud::AddChat(const std::string& who, const std::string& text, bool system) {
    m_chat.push_back({ who, text, EngineBridge::NowMs(), system });
    while (m_chat.size() > kChatKeep) m_chat.pop_front();
    Log("PortHud: chat " + (who.empty() ? std::string() : who + ": ") + text);
}

void PortHud::AddPing(const std::string& who, uint8_t kind, float x, float y, float z) {
    m_pings.push_back({ who, kind, x, y, z, EngineBridge::NowMs() });
    while (m_pings.size() > 8) m_pings.pop_front();
}

// ---------------------------------------------------------------------------
// Chat
// ---------------------------------------------------------------------------
void PortHud::SendChat(const std::string& raw) {
    NetManager& net = NetManager::Get();
    std::string text = raw.substr(0, kChatTextLen - 1);
    while (!text.empty() && (text.back() == ' ' || text.back() == '\t')) text.pop_back();
    if (text.empty() || !net.IsActive()) return;
    ChatMessagePacket p{};
    p.playerIndex = net.MySlot();
    CopyToField(p.text, text);
    if (net.IsHost()) {
        CopyToField(p.senderName, NameOf(0));
        net.Broadcast(CH_LOBBY, p, true);
    } else {
        net.SendToHost(CH_LOBBY, p, true);
    }
    AddChat(NameOf(net.MySlot()), text, false);    // our own line shows at once
}

void PortHud::HandleChat(uint8_t fromSlot, const ChatMessagePacket& in) {
    NetManager& net = NetManager::Get();
    ChatMessagePacket p = in;
    const std::string text = SafeString(p.text);
    if (text.empty()) return;
    if (net.IsHost()) {
        if (fromSlot == 0 || fromSlot >= kMaxPlayers) return;
        const double now = EngineBridge::NowMs();
        if (now - m_lastRelayChatMs[fromSlot] < 400.0) { LogDebug("PortHud: chat from slot flood-limited"); return; }
        m_lastRelayChatMs[fromSlot] = now;
        p.playerIndex = fromSlot;                     // never trust the sender's own claim
        CopyToField(p.senderName, NameOf(fromSlot));
        net.Broadcast(CH_LOBBY, p, true, fromSlot);   // the sender already shows its own line
        AddChat(NameOf(fromSlot), text, false);
    } else {
        std::string who = SafeString(p.senderName);
        if (who.empty()) who = NameOf(p.playerIndex);
        AddChat(who, text, false);
    }
}

// ---------------------------------------------------------------------------
// Ping
// ---------------------------------------------------------------------------
void PortHud::Tick() {
    const double now = EngineBridge::NowMs();
    StatsTick(now);
    while (!m_pings.empty() && now - m_pings.front().atMs > kPingLifeMs) m_pings.pop_front();
    while (!m_chat.empty() && now - m_chat.front().atMs > kChatLifeMs * 3) m_chat.pop_front();

    GameState& gs = GameState::Get();
    const bool down = Gamepad::KeyDown(gs.Settings().keyPing.load()) || PortPad::Single(gs.Settings().padPing.load());
    const bool free = !gs.chatOpen.load() && !gs.overlayVisible.load();
    if (down && !m_keyWasDown && free && NetManager::Get().IsActive() && EngineBridge::Get().CurrentGameMode() == 0)
        Ping("ping key");
    m_keyWasDown = down;
}

// What the player aims at: the game's selection target (what "Use" would act on, and the target
// the reticle locks), else the first thing along the camera's forward line.
bool PortHud::PickTarget(PingMarkerPacket& p) {
    EngineBridge& eb = EngineBridge::Get();
    UObject* pc = eb.PC();
    if (!pc) return false;
    AActor* target = nullptr;   // v0.19.0: the ports ping along the camera's forward line only
    FVector camLoc; FRotator camRot; float fov = 70.0f;
    if (!target) {
        if (!eb.GetCameraPOV(camLoc, camRot, fov)) return false;
        const double k = 6.283185307179586 / 65536.0;
        const double P = camRot.Pitch * k, Y = camRot.Yaw * k;
        const float fx = static_cast<float>(std::cos(P) * std::cos(Y)), fy = static_cast<float>(std::cos(P) * std::sin(Y)),
                    fz = static_cast<float>(std::sin(P));
        Parms::ActorTrace t{};
        t.TraceStart = { camLoc.X, camLoc.Y, camLoc.Z };
        t.TraceEnd = { camLoc.X + fx * 30000.0f, camLoc.Y + fy * 30000.0f, camLoc.Z + fz * 30000.0f };
        t.bTraceActors = 1;
        if (!eb.Call(pc, "Trace", "Actor", &t) || !t.ReturnValue) return false;
        p.x = t.HitLocation.X; p.y = t.HitLocation.Y; p.z = t.HitLocation.Z;
        target = static_cast<AActor*>(t.ReturnValue);
        if (!eb.IsA(target, "Pawn")) { p.kind = PingKind::Point; return true; }
    }
    const FVector l = eb.Location(target);
    const bool pawn = eb.IsA(target, "Pawn");
    p.x = l.X; p.y = l.Y; p.z = l.Z + (pawn ? 60.0f : 0.0f);
    if (pawn && !PortSquad::Get().IsPlayerPawn(static_cast<APawn*>(target))) {
        p.kind = PingKind::Enemy;
        p.targetNetId = PortCombat::Get().NetIdOf(static_cast<APawn*>(target));
    } else {
        p.kind = PingKind::Actor;
    }
    return true;
}

void PortHud::Ping(const char* why) {
    NetManager& net = NetManager::Get();
    const double now = EngineBridge::NowMs();
    if (!net.IsActive() || now - m_lastPingMs < 1000.0) return;
    PingMarkerPacket p{};
    if (!PickTarget(p)) { Log(std::string("PortHud: ping (") + why + "): nothing under the crosshair"); return; }
    m_lastPingMs = now;
    p.playerIndex = net.MySlot();
    if (net.IsHost()) net.Broadcast(CH_COMBAT, p, true);
    else net.SendToHost(CH_COMBAT, p, true);
    AddPing(NameOf(net.MySlot()), p.kind, p.x, p.y, p.z);
    char line[160];
    snprintf(line, sizeof(line), "PortHud: pinged %s at (%.0f, %.0f, %.0f)",
             p.kind == PingKind::Enemy ? "an enemy" : p.kind == PingKind::Actor ? "an actor" : "a spot", p.x, p.y, p.z);
    Log(line);
}

void PortHud::HandlePing(uint8_t fromSlot, const PingMarkerPacket& in) {
    NetManager& net = NetManager::Get();
    PingMarkerPacket p = in;
    if (!std::isfinite(p.x) || !std::isfinite(p.y) || !std::isfinite(p.z) || p.kind > PingKind::Actor) return;
    if (net.IsHost()) {
        if (fromSlot == 0 || fromSlot >= kMaxPlayers) return;
        const double now = EngineBridge::NowMs();
        if (now - m_lastRelayPingMs[fromSlot] < 900.0) return;   // 1 per second per player
        m_lastRelayPingMs[fromSlot] = now;
        p.playerIndex = fromSlot;
        net.Broadcast(CH_COMBAT, p, true, fromSlot);
    } else if (p.playerIndex >= kMaxPlayers) {
        return;
    }
    const std::string who = NameOf(p.playerIndex);
    AddPing(who, p.kind, p.x, p.y, p.z);
    Log("PortHud: " + who + " pinged " + (p.kind == PingKind::Enemy ? "an enemy" : p.kind == PingKind::Actor ? "an actor" : "a spot"));
}

void PortHud::FillSnapshot(GameSnapshot& s) {
    const double now = EngineBridge::NowMs();
    s.pings.clear();
    for (const Mark& m : m_pings) {
        HudPing h;
        h.who = m.who; h.kind = m.kind; h.x = m.x; h.y = m.y; h.z = m.z;
        h.ageSeconds = static_cast<float>((now - m.atMs) / 1000.0);
        s.pings.push_back(h);
    }
    s.netStats.clear();
    if (m_statsAtMs > 0 && now - m_statsAtMs < 5000.0) {
        for (uint8_t i = 0; i < m_stats.count && i < kMaxPlayers; ++i) {
            const ConnectionStatsEntry& e = m_stats.entries[i];
            if (e.playerIndex >= kMaxPlayers) continue;
            HudNetStat h;
            h.slot = e.playerIndex;
            h.name = NameOf(e.playerIndex);
            h.rttMs = e.rttMs;
            h.lossPct = e.lossPermille / 10.0f;
            h.snapshotsPerSec = e.snapshotsPerSec;
            h.transformsPerSec = e.transformsPerSec;
            s.netStats.push_back(h);
        }
    }
    s.rxSnapshotsPerSec = NetManager::Get().RxSnapshotRate();
    s.chat.clear();
    for (const Line& l : m_chat) {
        HudChatLine h;
        h.who = l.who; h.text = l.text; h.system = l.system;
        h.ageSeconds = static_cast<float>((now - l.atMs) / 1000.0);
        s.chat.push_back(h);
    }
}

} // namespace ME3Coop
