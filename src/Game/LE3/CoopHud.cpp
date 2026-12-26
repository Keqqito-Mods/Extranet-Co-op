#include "CoopHud.hpp"

#include <windows.h>

#include <algorithm>
#include <cmath>
#include <cstdio>
#include <cstring>

#include "Core/Log.hpp"
#include "Network/NetManager.hpp"
#include "Util/Validation.hpp"
#include "Util/KeyNames.hpp"
#include "CombatSync.hpp"
#include "EngineBridge.hpp"
#include "Gamepad.hpp"
#include "PadCombos.hpp"
#include "GameState.hpp"
#include "SaveSync.hpp"
#include "SquadManager.hpp"

namespace ME3Coop {

using namespace Sdk;

static constexpr double kPingLifeMs = 5000.0;
static constexpr double kChatLifeMs = 10000.0;
static constexpr size_t kChatKeep = 8;
static constexpr double kStatusQuietMs = 400.0;    // v0.18.34 (I2): "Hold on" / "Go ahead" 50 ms apart show nothing
static constexpr double kNoticeMinMs = 2500.0;     // a notice with others behind it stays at least this long
static constexpr double kWaitCapMs = 120000.0;     // a wait from a host line with nothing after it goes after 2 min
static constexpr size_t kNoticeQueue = 4;
static const char kCoopPrefix[] = "[co-op] ";

CoopHud& CoopHud::Get() {
    static CoopHud instance;
    return instance;
}

void CoopHud::Initialize() {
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
void CoopHud::StatsTick(double now) {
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

std::string CoopHud::NameOf(uint8_t slot) const {
    return SquadManager::Get().PlayerName(slot);
}

void CoopHud::OnSessionEnded() {
    m_stats = ConnectionStatsPacket{};
    m_statsAtMs = 0;
    m_pings.clear();
    m_chat.clear();
    m_noticeQueue.clear();
    m_notice = Notice{};
    m_noticeShowing = false;
    m_hasPendingStatus = false;
    for (uint8_t s = 0; s < kMaxPlayers; ++s) m_lastRelayPingMs[s] = m_lastRelayChatMs[s] = -1e9;
}

void CoopHud::AddChat(const std::string& who, const std::string& text, bool system) {
    m_chat.push_back({ who, text, EngineBridge::NowMs(), system });
    while (m_chat.size() > kChatKeep) m_chat.pop_front();
    Log("CoopHud: chat " + (who.empty() ? std::string() : who + ": ") + text);
}

void CoopHud::AddPing(const std::string& who, uint8_t kind, float x, float y, float z) {
    m_pings.push_back({ who, kind, x, y, z, EngineBridge::NowMs() });
    while (m_pings.size() > 8) m_pings.pop_front();
}

// ---------------------------------------------------------------------------
// Chat
// ---------------------------------------------------------------------------
void CoopHud::SendChat(const std::string& raw, bool showHere) {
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
    // v0.18.34 (WORKLIST_2026-10-31b I1): the mod's own "[co-op] ..." lines go out as before (the clients route them too)
    // but show here as a pop-up, never in the chat
    if (!showHere) return;   // v0.18.53 (3 Nov session: the host saw "can't save for you yet" 8 times)
    if (text.rfind(kCoopPrefix, 0) == 0) { Notify(text.substr(sizeof(kCoopPrefix) - 1), IsWaitStatus(text), 6000.0, "co-op line"); return; }
    AddChat(NameOf(net.MySlot()), text, false);    // our own line shows at once
}

void CoopHud::HandleChat(uint8_t fromSlot, const ChatMessagePacket& in) {
    NetManager& net = NetManager::Get();
    ChatMessagePacket p = in;
    const std::string text = SafeString(p.text);
    if (text.empty()) return;
    if (net.IsHost()) {
        if (fromSlot == 0 || fromSlot >= kMaxPlayers) return;
        const double now = EngineBridge::NowMs();
        if (now - m_lastRelayChatMs[fromSlot] < 400.0) { LogDebug("CoopHud: chat from slot flood-limited"); return; }
        m_lastRelayChatMs[fromSlot] = now;
        p.playerIndex = fromSlot;                     // never trust the sender's own claim
        CopyToField(p.senderName, NameOf(fromSlot));
        net.Broadcast(CH_LOBBY, p, true, fromSlot);   // the sender already shows its own line
        AddChat(NameOf(fromSlot), text, false);
    } else {
        std::string who = SafeString(p.senderName);
        if (who.empty()) who = NameOf(p.playerIndex);
        // v0.18.34 (I1): the host's mod lines are pop-ups here (the host stamps a relayed player's own slot)
        if (p.playerIndex == 0 && text.rfind(kCoopPrefix, 0) == 0) {
            Notify(text.substr(sizeof(kCoopPrefix) - 1), IsWaitStatus(text), 6000.0, "the host's co-op line");
            return;
        }
        AddChat(who, text, false);
    }
}

// ---------------------------------------------------------------------------
// v0.18.34 (WORKLIST_2026-10-31b): pop-ups instead of chat lines
// ---------------------------------------------------------------------------
// Waits stay up until what they wait for changes: the save, the host at the menu, a level loading.
bool CoopHud::IsWaitStatus(const std::string& s) {
    auto has = [&](const char* w) { return s.find(w) != std::string::npos; };
    return (s.size() >= 3 && s.compare(s.size() - 3, 3, "...") == 0) || s.rfind("Hold on", 0) == 0 || s.rfind("Waiting", 0) == 0 ||
           has("Keep waiting") || has("can't save for you yet") || has("still loading");
}

void CoopHud::Notify(const std::string& text, bool wait, double holdMs, const char* source) {
    if (text.empty()) return;
    if (m_noticeShowing && m_notice.text == text) { m_noticeShownMs = EngineBridge::NowMs(); return; }   // the same again: no stacking
    for (const Notice& n : m_noticeQueue) if (n.text == text) return;
    Notice n;
    n.text = text; n.wait = wait; n.holdMs = holdMs; n.source = source ? source : "";
    // a newer wait replaces older queued ones (they are out of date)
    if (wait) m_noticeQueue.erase(std::remove_if(m_noticeQueue.begin(), m_noticeQueue.end(), [](const Notice& q) { return q.wait; }), m_noticeQueue.end());
    m_noticeQueue.push_back(n);
    while (m_noticeQueue.size() > kNoticeQueue) m_noticeQueue.pop_front();
}

void CoopHud::EndSaveWait() {
    auto over = [](const Notice& n) { return n.wait && !n.fromStatus && n.text.find("can't save for you yet") != std::string::npos; };
    m_noticeQueue.erase(std::remove_if(m_noticeQueue.begin(), m_noticeQueue.end(), over), m_noticeQueue.end());
    if (m_noticeShowing && over(m_notice)) ShowNext(EngineBridge::NowMs());
}

void CoopHud::ShowNext(double now) {
    m_noticeShowing = false;
    m_notice = Notice{};
    if (m_noticeQueue.empty()) return;
    m_notice = m_noticeQueue.front();
    m_noticeQueue.pop_front();
    m_noticeShowing = true;
    m_noticeShownMs = now;
    Log("CoopHud: pop-up \"" + m_notice.text + "\" (" + m_notice.source + (m_notice.wait ? ", stays up while it waits" : "") + ")");   // I3
}

// The overlay's status line is where players don't look: in a session in a game, a new status shows as a pop-up too.
void CoopHud::StatusTick(double now) {
    std::string text;
    const uint32_t seq = GameState::Get().StatusSeq(&text);
    if (seq != m_statusSeqSeen) {
        const bool first = m_statusSeqSeen == 0;
        m_statusSeqSeen = seq;
        if (first) return;                                                     // what was there before we looked
        // v0.21.156 (E3904-1): a status wait still queued behind another box is over too. "Hold on" waited behind "You have been
        // revived.", its "Go ahead" said nothing (no "Hold on" showed), and then "Hold on" came up and stayed through the car scene
        m_noticeQueue.erase(std::remove_if(m_noticeQueue.begin(), m_noticeQueue.end(), [](const Notice& q) { return q.fromStatus && q.wait; }), m_noticeQueue.end());
        const bool skip = text.empty() ||   // v0.21.185: only ends the wait that shows
                          !NetManager::Get().IsActive() || !EngineBridge::Get().InGame() ||
                          text.find("needed by the story") != std::string::npos;   // the story banner says it already
        // a new status replaces one that hasn't shown yet ("Hold on" then "Go ahead" 50 ms later: neither shows)
        const bool cancels = m_hasPendingStatus && m_pendingStatus.text.rfind("Hold on", 0) == 0 && text == "Go ahead.";
        m_hasPendingStatus = false;
        if (cancels) {
            // v0.18.91 (QA 000920: "Hold on: BioH_Liara_00 is still loading." stayed up 3 min 45 s): Hold on (shown), Go ahead
            // (pending), Hold on (replaced it), Go ahead (cancelled that) left the first Hold on showing; the wait is over
            if (m_noticeShowing && m_notice.fromStatus && m_notice.wait) ShowNext(now);
            return;
        }
        if (skip) {
            if (m_noticeShowing && m_notice.fromStatus && m_notice.wait) ShowNext(now);   // the wait it showed is over
            return;
        }
        m_pendingStatus = Notice{};
        m_pendingStatus.text = text;
        m_pendingStatus.wait = IsWaitStatus(text);
        m_pendingStatus.holdMs = text == "Go ahead." ? 1500.0 : 4000.0;
        m_pendingStatus.fromStatus = true;
        m_pendingStatus.source = "status";
        m_pendingStatusMs = now;
        m_hasPendingStatus = true;
        return;
    }
    if (!m_hasPendingStatus || now - m_pendingStatusMs < kStatusQuietMs) return;
    m_hasPendingStatus = false;
    // "Go ahead." after a "Hold on" that never showed: nothing to say
    if (m_pendingStatus.text == "Go ahead." && !(m_noticeShowing && m_notice.text.rfind("Hold on", 0) == 0)) return;
    if (m_noticeShowing && m_notice.fromStatus && m_notice.wait) {   // the status it waited on changed: the new one at once
        m_noticeQueue.push_front(m_pendingStatus);
        ShowNext(now);
        return;
    }
    if (m_noticeShowing && m_notice.text == m_pendingStatus.text) { m_noticeShownMs = now; return; }
    for (const Notice& n : m_noticeQueue) if (n.text == m_pendingStatus.text) return;
    if (m_pendingStatus.wait)
        m_noticeQueue.erase(std::remove_if(m_noticeQueue.begin(), m_noticeQueue.end(), [](const Notice& q) { return q.wait; }), m_noticeQueue.end());
    m_noticeQueue.push_back(m_pendingStatus);
    while (m_noticeQueue.size() > kNoticeQueue) m_noticeQueue.pop_front();
}

void CoopHud::NoticeTick(double now) {
    EngineBridge& eb = EngineBridge::Get();
    StatusTick(now);
    // a wait from a host line (the save, the menu) is over once our own world changes
    if (eb.WorldEpoch() != m_noticeEpoch) {
        m_noticeEpoch = eb.WorldEpoch();
        if (m_noticeShowing && m_notice.wait && !m_notice.fromStatus) ShowNext(now);
    }
    // v0.21.146 (me3-qa 003775, BioP_End002: "The host can't save for you yet ..." went after 2 min while the client waited on at the
    // main menu, where status lines don't show, so nothing said it was still in the session): one box stays for the whole wait
    static const char kMenuWait[] = "menu wait";
    const bool menuWait = NetManager::Get().IsClient() && NetManager::Get().IsHandshaken() && !eb.InGame() &&
                          SaveSync::Get().AwaitingHostSave() && SaveSync::Get().HostWhere() == HostMenuWhere::CantSaveHere;
    if (m_noticeShowing && m_notice.source == kMenuWait) {
        if (!menuWait || !m_noticeQueue.empty()) ShowNext(now);
        return;
    }
    if (menuWait && !m_noticeShowing && m_noticeQueue.empty())
        Notify("You're in the session. The host's game can't save here yet; you join as soon as it can.", true, 6000.0, kMenuWait);
    if (!m_noticeShowing) { ShowNext(now); return; }
    const double shown = now - m_noticeShownMs;
    if (m_notice.wait) {
        if (!m_noticeQueue.empty() && shown >= kNoticeMinMs) ShowNext(now);   // something newer ends the wait's box
        else if (!m_notice.fromStatus && shown > kWaitCapMs) ShowNext(now);
        return;
    }
    if (shown >= m_notice.holdMs || (!m_noticeQueue.empty() && shown >= kNoticeMinMs)) ShowNext(now);
}

// ---------------------------------------------------------------------------
// Ping
// ---------------------------------------------------------------------------
void CoopHud::Tick() {
    const double now = EngineBridge::NowMs();
    StatsTick(now);
    NoticeTick(now);                         // v0.18.34 (WORKLIST_2026-10-31b)
    while (!m_pings.empty() && now - m_pings.front().atMs > kPingLifeMs) m_pings.pop_front();
    while (!m_chat.empty() && now - m_chat.front().atMs > kChatLifeMs * 3) m_chat.pop_front();

    GameState& gs = GameState::Get();
    const bool down = Gamepad::KeyDown(gs.Settings().keyPing.load()) || PadCombo::Single(gs.Settings().padPing.load());
    const bool free = !gs.chatOpen.load() && !gs.overlayVisible.load();
    if (down && !m_keyWasDown && free && NetManager::Get().IsActive() && EngineBridge::Get().CurrentGameMode() == 0)
        Ping("ping key");
    m_keyWasDown = down;
}

// What the player aims at: the game's selection target (what "Use" would act on, and the target
// the reticle locks), else the first thing along the camera's forward line.
bool CoopHud::PickTarget(PingMarkerPacket& p) {
    EngineBridge& eb = EngineBridge::Get();
    UObject* pc = eb.PC();
    if (!pc) return false;
    AActor* target = nullptr;
    if (eb.IsA(pc, "BioPlayerController")) {
        UObject* sel = Field<UObject*>(pc, BioPC_PlayerSelection);
        if (sel) target = Field<AActor*>(sel, PlayerSelection_CurrentTarget);
        if (target && eb.IsPendingKill(target)) target = nullptr;
    }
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
    if (pawn && !SquadManager::Get().IsPartyPawn(static_cast<APawn*>(target))) {
        p.kind = PingKind::Enemy;
        p.targetNetId = CombatSync::Get().NetIdOf(static_cast<APawn*>(target));
    } else {
        p.kind = PingKind::Actor;
    }
    return true;
}

void CoopHud::Ping(const char* why) {
    NetManager& net = NetManager::Get();
    const double now = EngineBridge::NowMs();
    if (!net.IsActive() || now - m_lastPingMs < 1000.0) return;
    PingMarkerPacket p{};
    if (!PickTarget(p)) { Log(std::string("CoopHud: ping (") + why + "): nothing under the crosshair"); return; }
    m_lastPingMs = now;
    p.playerIndex = net.MySlot();
    if (net.IsHost()) net.Broadcast(CH_COMBAT, p, true);
    else net.SendToHost(CH_COMBAT, p, true);
    AddPing(NameOf(net.MySlot()), p.kind, p.x, p.y, p.z);
    char line[160];
    snprintf(line, sizeof(line), "CoopHud: pinged %s at (%.0f, %.0f, %.0f)",
             p.kind == PingKind::Enemy ? "an enemy" : p.kind == PingKind::Actor ? "an actor" : "a spot", p.x, p.y, p.z);
    Log(line);
}

void CoopHud::HandlePing(uint8_t fromSlot, const PingMarkerPacket& in) {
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
    Log("CoopHud: " + who + " pinged " + (p.kind == PingKind::Enemy ? "an enemy" : p.kind == PingKind::Actor ? "an actor" : "a spot"));
}

void CoopHud::FillSnapshot(GameSnapshot& s) {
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
    s.noticeTitle.clear();
    s.noticeText.clear();
    s.noticeFrac = -1.0f;
    if (m_noticeShowing) {                   // v0.18.34 (WORKLIST_2026-10-31b)
        s.noticeTitle = "Extranet Co-op";    // the mod's name (user decision 12 Nov, DECISIONS dc12663d)
        s.noticeText = m_notice.text;
        s.noticeFrac = m_notice.wait ? -2.0f
                                     : static_cast<float>(std::max(0.0, 1.0 - (now - m_noticeShownMs) / std::max(1.0, m_notice.holdMs)));
    }
    s.chat.clear();
    for (const Line& l : m_chat) {
        HudChatLine h;
        h.who = l.who; h.text = l.text; h.system = l.system;
        h.ageSeconds = static_cast<float>((now - l.atMs) / 1000.0);
        s.chat.push_back(h);
    }
}

} // namespace ME3Coop
