#include "PortHelm.hpp"

#include <algorithm>
#include <cstring>

#include "Core/Log.hpp"
#include "Network/NetManager.hpp"
#include "Util/Validation.hpp"
#include "EngineBridge.hpp"
#include "PortGame.hpp"
#include "PortHooks.hpp"
#include "PortKismet.hpp"
#include "PortSquad.hpp"
#include "PortWorld.hpp"

namespace ME3Coop {

namespace {
constexpr double kOffFreeMs = 3000.0;      // the pilot's map off this long frees the helm (its transitions pass through a cinematic mode)
// v0.19.153 (ME2 QA 001169: the host freed the helm 3 s after the client's first state, which it repeated only every 5 s): a client
// pilot repeats its state every second while its map is open; the host frees on 3 s after an explicit "off", or 8 s of silence
constexpr double kPilotBeatMs = 1000.0;
constexpr double kSilenceFreeMs = 8000.0;
constexpr double kOpenGraceMs = 10000.0;   // after a grant, the client's map has this long to open
constexpr double kStateEveryMs = 5000.0;
constexpr double kAskTimeoutMs = 5000.0;
constexpr double kTravelTalkHoldMs = 300000.0;   // v0.21.58: a travel's conversation (the transmission after a relay jump)
constexpr double kTravelHoldMs = 60000.0;  // v0.21.53 (30 s), v0.21.57 60 s: a travel's scenes (the relay movie, undocking, Joker's talk) may keep our map off this long

// Our own map, as GalaxySupport (or IsGalaxyMode) says; fills `where` with the state and names.
bool OurMap(PortGame::GalaxyWhere& where) {
    where = {};
    const PortGame::GalaxySupport* gs = PortGame::GetGalaxySupport();
    if (gs && gs->where) return gs->where(where) && where.state != kGalaxyOff;
    const bool on = PortGame::IsGalaxyMode(EngineBridge::Get().CurrentGameMode());
    where.state = on ? kGalaxyOn : kGalaxyOff;
    return on;
}
}

namespace PortHooks {   // v0.19.157 (resolved by ME2's detour; ME1 leaves them unresolved)
std::atomic<uint32_t> g_inputEventName{ 0xFFFFFFFFu };
std::atomic<const void*> g_galaxyHandlerClass{ nullptr };
std::atomic<bool> g_galaxyInputArmed{ false };
void OnGalaxyInput(UObject*, uint8_t nEvent) {
    const PortGame::GalaxySupport* gs = PortGame::GetGalaxySupport();
    if (gs && gs->input) gs->input(nEvent);
}
}

PortHelm& PortHelm::Get() {
    static PortHelm instance;
    return instance;
}

void PortHelm::Initialize() {
    NetManager& net = NetManager::Get();
    net.RegisterHandler(PacketType::Helm, [this](uint8_t slot, const uint8_t* d, size_t) {
        HelmPacket p; memcpy(&p, d, sizeof(p));
        NetManager& n = NetManager::Get();
        if (n.IsHost()) {
            if (p.op == HelmOp::Request) {
                if (m_pilot == kHelmNobody || m_pilot == slot) {
                    HostSetPilot(slot, "asked");
                } else {
                    Log("PortHelm: " + PlayerName(slot) + " asked for the helm: refused, " + PlayerName(m_pilot) + " holds it");
                    HostSendState(slot, true);
                }
            } else if (p.op == HelmOp::Release) {
                if (m_pilot == slot) HostSetPilot(kHelmNobody, "released");
            }
            return;
        }
        if (!n.IsClient() || p.op != HelmOp::State) return;
        const uint8_t me = n.MySlot();
        const uint8_t was = m_pilot;
        m_pilot = p.pilotSlot;
        if (was != m_pilot) Log("PortHelm: the helm: " + (m_pilot == kHelmNobody ? std::string("nobody") : PlayerName(m_pilot)));
        if (m_asking && (p.flags & kHelmRefused)) {
            m_asking = false;
            GameState::Get().SetStatus(PlayerName(m_pilot) + " is at the galaxy map; you can use it when they close it.");
            return;
        }
        if (m_asking && m_pilot == me) {
            m_asking = false;
            m_granted = true;
            m_grantMs = EngineBridge::NowMs();
            m_mapSeen = false;
#if ME_GAME == 2
            PortSquad::Get().HandBackForHelm();   // v0.21.6 (B1, +0xbe3e7a): the map opens with our Shepard
#endif
            const bool fired = PortKismet::Get().GalaxyUseOpen(m_askHash);
            Log("PortHelm: the helm is ours: " + m_askWhat + (fired ? " opened here" : " could NOT be opened here; releasing"));
            if (!fired) ClientRelease("the map didn't open");
        } else if (m_granted && m_pilot != me) {
            Log("PortHelm: the host gave the helm to " + PlayerName(m_pilot) + " while we held it");
            m_granted = false;
            PortKismet::Get().GalaxyUseRestore();
        }
    });
}

std::string PortHelm::PlayerName(uint8_t slot) const {
    if (slot == kHelmNobody) return "nobody";
    return slot == 0 ? std::string("The host") : "Player " + std::to_string(slot + 1);
}

bool PortHelm::WeArePilot() const {
    NetManager& net = NetManager::Get();
    return net.IsActive() && m_pilot == net.MySlot();
}

void PortHelm::HostSendState(uint8_t toSlot, bool refused) {
    HelmPacket p{};
    p.op = HelmOp::State;
    p.pilotSlot = m_pilot;
    p.flags = refused ? kHelmRefused : 0;
    NetManager& net = NetManager::Get();
    if (toSlot == kSlotNone) net.Broadcast(CH_WORLD, p, true);
    else net.SendToSlot(toSlot, CH_WORLD, p, true);
}

void PortHelm::HostSetPilot(uint8_t slot, const char* why) {
    if (slot == m_pilot) { HostSendState(kSlotNone, false); return; }
    Log("PortHelm: the helm: " + (slot == kHelmNobody ? std::string("nobody") : PlayerName(slot)) + " (" + why + "; was " + PlayerName(m_pilot) + ")");
    const uint8_t was = m_pilot;
    m_pilot = slot;
    m_pilotState = GalaxyStatePacket{};   // v0.21.126
    if (was != kHelmNobody && was != 0) {   // a client's map: the other clients' boxes close (its own off may never come: a crash)
        GalaxyStatePacket off{};
        off.active = kGalaxyOff;
        NetManager::Get().Broadcast(CH_WORLD, off, true);
    }
    const double now = EngineBridge::NowMs();
    m_pilotOnMs = slot != kHelmNobody && slot != 0 ? now + kOpenGraceMs : now;   // a client's map gets time to open
    m_pilotOffMs = 0;
    m_lastStateMs = now;
    HostSendState(kSlotNone, false);
}

void PortHelm::Tick() {
    NetManager& net = NetManager::Get();
    const double now = EngineBridge::NowMs();
    if (!net.IsActive()) return;
    if (now - m_pollMs < 250.0) return;
    m_pollMs = now;
    if (net.IsHost()) HostTick(now);
    else if (net.IsClient() && net.IsHandshaken()) ClientTick(now);
}

void PortHelm::HostTick(double now) {
    PortGame::GalaxyWhere where;
    const bool ours = OurMap(where);
    if (ours) {
        if (m_pilot == kHelmNobody) HostSetPilot(0, "the host opened its map");
        if (m_pilot == 0) m_pilotOnMs = now;
        else if (m_pilot != kHelmNobody) {
            static double s_logMs = 0;
            if (now - s_logMs > 10000.0) { s_logMs = now; Log("PortHelm: the host's map is open while " + PlayerName(m_pilot) + " holds the helm"); }
        }
    }
    if (m_pilot == 0 && now - m_pilotOnMs > kOffFreeMs) HostSetPilot(kHelmNobody, "the host's map closed");
    else if (m_pilot != kHelmNobody && m_pilot != 0) {
        if (m_pilotOffMs > 0 && now - m_pilotOffMs > kOffFreeMs) HostSetPilot(kHelmNobody, "the pilot's map closed");
        else if (now - m_pilotOnMs > kSilenceFreeMs) HostSetPilot(kHelmNobody, "no word from the pilot's map for 8 s");
    }
    // "the host waits": our own galaxy-map uses are off while a client holds the helm (checked every poll: our Kismet may switch one on)
    const bool block = m_pilot != kHelmNobody && m_pilot != 0;
    if (block || m_hostBlocked) {
        const int n = PortKismet::Get().GalaxyUseBlock(block);
        if (block != m_hostBlocked) Log(std::string("PortHelm: our galaxy-map use(s) ") + (block ? "off while " + PlayerName(m_pilot) + " holds the helm" : "back on") +
                                        " (" + std::to_string(n) + ")");
        m_hostBlocked = block;
    }
    if (now - m_lastStateMs > kStateEveryMs) { m_lastStateMs = now; HostSendState(kSlotNone, false); }
}

void PortHelm::HostClientGalaxy(uint8_t slot, const GalaxyStatePacket& p) {
    if (slot != m_pilot || slot == 0 || slot == kHelmNobody) return;   // only the pilot's map is relayed
    const double now = EngineBridge::NowMs();
    if (p.active != kGalaxyOff) { m_pilotOnMs = std::max(m_pilotOnMs, now); m_pilotOffMs = 0; }   // the grace after a grant stays
    else if (m_pilotOffMs <= 0) m_pilotOffMs = now;
    m_pilotState = p;   // v0.21.126: for the host's own box (it showed only "PLAYER N AT THE GALAXY MAP")
    NetManager::Get().Broadcast(CH_WORLD, p, true, slot);
}

bool PortHelm::ClientPress(uint32_t useHash, const std::string& what) {
    NetManager& net = NetManager::Get();
    if (!net.IsClient() || !net.IsHandshaken()) return false;
    const double now = EngineBridge::NowMs();
    if (m_granted) return true;   // the map is ours already (a second press while it opens)
    if (m_asking && now - m_askMs < kAskTimeoutMs) return true;
    if (m_pilot != kHelmNobody && m_pilot != net.MySlot()) {
        GameState::Get().SetStatus(PlayerName(m_pilot) + " is at the galaxy map; you can use it when they close it.");
        Log("PortHelm: " + what + ": " + PlayerName(m_pilot) + " holds the helm; not asked");
        return true;
    }
    m_asking = true;
    m_askMs = now;
    m_askHash = useHash;
    m_askWhat = what;
    HelmPacket p{};
    p.op = HelmOp::Request;
    net.SendToHost(CH_WORLD, p, true);
    Log("PortHelm: " + what + ": asked the host for the helm");
    return true;
}

void PortHelm::NoteTravel() {
    if (!m_granted || !NetManager::Get().IsClient()) return;
    m_travelMs = EngineBridge::NowMs();
    m_travelHeld = false;
}

void PortHelm::ClientRelease(const char* why) {
    GalaxyStatePacket off{};   // first, while we still hold the helm: the host relays it, so the other boxes close
    off.active = kGalaxyOff;
    NetManager::Get().SendToHost(CH_WORLD, off, true);
    HelmPacket p{};
    p.op = HelmOp::Release;
    NetManager::Get().SendToHost(CH_WORLD, p, true);
    Log(std::string("PortHelm: the helm released (") + why + ")");
    m_granted = false;
    m_mapSeen = false;
    m_travelMs = 0;
    m_travelHeld = false;
    m_sentKey.clear();
    PortKismet::Get().GalaxyUseRestore();
}

void PortHelm::ClientTick(double now) {
    if (m_asking && now - m_askMs > kAskTimeoutMs) {
        m_asking = false;
        GameState::Get().SetStatus("The host didn't answer about the galaxy map.");
        Log("PortHelm: no answer about the helm in 5 s");
    }
    if (!m_granted) return;
    PortGame::GalaxyWhere where;
    const bool on = OurMap(where);
    if (on) {
        m_mapSeen = true; m_mapOnMs = now;
        if (m_travelHeld) { Log("PortHelm: our map is back after the travel scene; the helm stays ours"); m_travelMs = 0; m_travelHeld = false; }
    } else if (m_mapSeen && m_travelMs > 0 &&
               ((now - m_travelMs < kTravelHoldMs && (PortGame::IsCinematicMode(EngineBridge::Get().CurrentGameMode()) ||
                                                     PortGame::IsGalaxyMode(EngineBridge::Get().CurrentGameMode()))) ||
                // v0.21.58 (me1-qa 001574: Kahoku's transmission after the jump, a talk with a reply wheel, ran past 60 s): a travel's
                // conversation holds the helm as long as it lasts (up to 5 minutes)
                (now - m_travelMs < kTravelTalkHoldMs && PortGame::IsConversationMode(EngineBridge::Get().CurrentGameMode())))) {
        // v0.21.57 (me1-qa 001570: the map stayed open ~8 s after the confirm before the relay movie, and v0.21.53's 5 s rule had
        // dropped the hold): held only while a scene of the travel plays (movie, cinematic or conversation mode), not while we walk
        // v0.21.53 (H4): the travel's scene has our map off: the helm stays ours, the host hears our last state every second
        if (!m_travelHeld) { m_travelHeld = true; Log("PortHelm: our map is off for the travel's scene: the helm stays ours (while its scenes play: up to 60 s, a talk up to 5 min)"); }
        m_mapOnMs = now;
        if (now - m_sentMs >= kPilotBeatMs && m_lastState.active != kGalaxyOff) {
            m_sentMs = now;
            NetManager::Get().SendToHost(CH_WORLD, m_lastState, true);
        }
        return;
    }
    if (!m_mapSeen && now - m_grantMs > kOpenGraceMs) { ClientRelease("our map never opened"); return; }
    if (m_mapSeen && !on && now - m_mapOnMs > kOffFreeMs) { ClientRelease("our map closed"); return; }
    if (!on) return;
    // our position, as the host sends its own (PortWorld): on change, and every 5 s
    if (!GameState::Get().Settings().galaxyView.load()) { where = {}; where.state = kGalaxyOn; }
    const std::string key = std::to_string(where.state) + "|" + where.cluster + "|" + where.system + "|" + where.planet;
    if (key == m_sentKey && now - m_sentMs < kPilotBeatMs) return;
    if (key != m_sentKey) Log("PortHelm: our galaxy map: state " + std::to_string(where.state) + ", '" + where.cluster + "' / '" + where.system + "' / '" + where.planet + "'");
    m_sentKey = key;
    m_sentMs = now;
    GalaxyStatePacket p{};
    p.active = where.state;
    CopyToField(p.cluster, where.cluster);
    CopyToField(p.system, where.system);
    CopyToField(p.planet, where.planet);
    m_lastState = p;   // v0.21.53
    NetManager::Get().SendToHost(CH_WORLD, p, true);
}

void PortHelm::OnPlayerLeft(uint8_t slot) {
    if (NetManager::Get().IsHost() && m_pilot == slot) HostSetPilot(kHelmNobody, "the pilot left");
}

void PortHelm::OnSessionEnded() {
    if (m_hostBlocked) PortKismet::Get().GalaxyUseBlock(false);
    if (m_granted) PortKismet::Get().GalaxyUseRestore();
    m_pilot = kHelmNobody;
    m_hostBlocked = m_asking = m_granted = m_mapSeen = false;
    m_sentKey.clear();
}

void PortHelm::FillSnapshot(GameSnapshot& s) const {
    NetManager& net = NetManager::Get();
    s.galaxyTitle.clear();
    if (!net.IsActive() || m_pilot == kHelmNobody || m_pilot == 0) return;   // nobody, or the host: PortLayer's box as before
    if (net.IsHost()) {
        s.galaxyTitle = "PLAYER " + std::to_string(m_pilot + 1) + " AT THE GALAXY MAP";
        // v0.21.126 (the 15 Dec session, ME1 #3 / ME2 #1: "The host did not see the 'Traveling through...' messages"): the pilot's own
        // map state, as the clients' boxes show it
        const std::string where = m_pilotState.active != kGalaxyOff
            ? PortWorld::GalaxyLine(m_pilotState.active, SafeString(m_pilotState.cluster), SafeString(m_pilotState.system), SafeString(m_pilotState.planet))
            : std::string();
        s.hostGalaxy = (where.empty() ? PlayerName(m_pilot) + " is at the galaxy map" : PlayerName(m_pilot) + ": " + where) + "; you can use it when they close it";
        return;
    }
    if (m_pilot == net.MySlot()) { s.hostGalaxy.clear(); return; }   // we fly it ourselves
    s.galaxyTitle = "PLAYER " + std::to_string(m_pilot + 1) + " ON THE GALAXY MAP";
    const std::string where = PortWorld::Get().HostGalaxyLine();
    s.hostGalaxy = (where.empty() ? std::string("At the galaxy map") : where) + "; a landing there asks the host";
}

void PortHelm::Probe(const std::string& args) {
    NetManager& net = NetManager::Get();
    if (args.rfind("ask", 0) == 0) { ClientPress(0, "cooptest helm ask"); return; }
    if (args.rfind("release", 0) == 0) {
        if (net.IsClient()) ClientRelease("cooptest");
        else if (net.IsHost()) HostSetPilot(kHelmNobody, "cooptest");
        return;
    }
    Log("PortHelm: helm " + PlayerName(m_pilot) + (net.IsHost() ? std::string(m_hostBlocked ? ", our galaxy uses off" : "") :
        std::string(m_asking ? ", asking" : "") + (m_granted ? ", ours" : "")) + "; cooptest helm [state | ask | release]");
}

} // namespace ME3Coop
