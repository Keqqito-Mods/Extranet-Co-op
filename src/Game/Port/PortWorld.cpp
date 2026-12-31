#include "PortWorld.hpp"
#if ME_GAME == 2
#include "JokerWatchLE2.hpp"  // v0.21.286 (src/Game/LE2)
#endif

#include <map>
#include <algorithm>
#include <cctype>
#include <cstdio>
#include <cstring>
#include <vector>

#include "Core/Log.hpp"
#include "Network/NetManager.hpp"
#include "Util/Validation.hpp"
#include "GameState.hpp"
#include "PortGame.hpp"
#include "PortHelm.hpp"
#include "PortHooks.hpp"
#include "PortKismet.hpp"
#include "PortScenes.hpp"
#include "PortSave.hpp"
#include "PortSquad.hpp"
#include "PortIntro.hpp"
#include "ClassScan.hpp"

namespace ME3Coop {

using namespace Sdk;

namespace PortHooks {   // v0.19.11 (Track 3 item 8)
std::atomic<uint32_t> g_updateCameraName{ 0xFFFFFFFFu };
std::atomic<const void*> g_observedCamera{ nullptr };
void OnCameraUpdated() { PortWorld::Get().OnCameraUpdated(); }
std::atomic<uint32_t> g_viewPointName{ 0xFFFFFFFFu };     // v0.19.13 (Q3)
std::atomic<const void*> g_observedController{ nullptr };
void OnViewPoint(void* parms) { PortWorld::Get().OnViewPoint(parms); }
}

static bool SameNoCase(const std::string& a, const std::string& b) {
    return a.size() == b.size() && std::equal(a.begin(), a.end(), b.begin(), [](char x, char y) {
        return tolower(static_cast<unsigned char>(x)) == tolower(static_cast<unsigned char>(y));
    });
}

namespace PortGame {   // v0.19.118 (census N1)
static const StreamStateSupport*& StreamStateSlot() { static const StreamStateSupport* s = nullptr; return s; }
const StreamStateSupport* GetStreamStateSupport() { return StreamStateSlot(); }
void RegisterStreamStateSupport(const StreamStateSupport* support) { StreamStateSlot() = support; }
static const GalaxySupport*& GalaxySlot() { static const GalaxySupport* s = nullptr; return s; }   // v0.19.147
const GalaxySupport* GetGalaxySupport() { return GalaxySlot(); }
void RegisterGalaxySupport(const GalaxySupport* support) { GalaxySlot() = support; }
static DoorPressFn s_doorPress = nullptr;   // v0.21.126 (ME2 registers; constant-initialised)
void RegisterDoorPress(DoorPressFn fn) { s_doorPress = fn; }
DoorPressFn DoorPress() { return s_doorPress; }
}

PortWorld& PortWorld::Get() {
    static PortWorld instance;
    return instance;
}

void PortWorld::Initialize() {
    NetManager& net = NetManager::Get();
    net.RegisterHandler(PacketType::LevelStreamRequest, [this](uint8_t, const uint8_t* d, size_t) {
        if (!NetManager::Get().IsClient()) return;
        LevelTransitionPacket p; memcpy(&p, d, sizeof(p));
        OnHostMapAnnounced(SafeString(p.mapName));
    });
    net.RegisterHandler(PacketType::CutsceneStateSync, [this](uint8_t, const uint8_t* d, size_t) {
        if (!NetManager::Get().IsClient()) return;
        CutsceneStateSyncPacket p; memcpy(&p, d, sizeof(p));
        const bool on = p.inCinematic != 0;
        const double now = EngineBridge::NowMs();
        // v0.19.11: the 20 Hz camera packets are unreliable; one sent just before the scene's (reliable) end can come after it
        if (on && !m_hostCinematic && now - m_hostCineOffMs < 300.0) return;
        if (!on && m_hostCinematic) m_hostCineOffMs = now;
        if (on != m_hostCinematic) {
            Log(std::string("PortWorld: the host's cutscene ") + (on ? "started" : "ended"));
            m_cineSinceMs = on ? now : 0;   // v0.19.11 (Track 3 item 8)
            m_blackSinceMs = 0;
            m_sceneLogMs = 0;
            m_liftedThisScene = false;
        }
        m_hostCinematic = on;
        PortSquad::Get().SetHostCinematic(on);
        // v0.19.11 (Track 3 item 8): the host's camera (20 a second while its scene plays) and its black screen
        m_hostBlack = on && (p.inCinematic & kCinematicHostBlackScreen) != 0;
        if (on && (p.camX != 0.0f || p.camY != 0.0f || p.camZ != 0.0f)) {
            m_camLoc = FVector(p.camX, p.camY, p.camZ);
            m_camRot = FRotator(p.pitch, p.yaw, p.roll);
            m_camFov = (p.fov > 10.0f && p.fov < 170.0f) ? p.fov : 70.0f;
            m_camMs = now;
#if ME_GAME == 1
            m_camHist.push_back({ m_camLoc, m_camRot, now });
            while (m_camHist.size() > 200 || (!m_camHist.empty() && now - m_camHist.front().ms > 4500.0)) m_camHist.pop_front();
#endif
        }
    });
    net.RegisterHandler(PacketType::GalaxyState, [this](uint8_t slot, const uint8_t* d, size_t) {
        GalaxyStatePacket p; memcpy(&p, d, sizeof(p));
        if (NetManager::Get().IsHost()) { PortHelm::Get().HostClientGalaxy(slot, p); return; }   // v0.19.152: a client pilot's own map
        if (!NetManager::Get().IsClient()) return;
        const bool on = p.active != kGalaxyOff;   // any non-zero state is "on the map"
        if (on != m_hostGalaxy) Log(std::string("PortWorld: the host ") + (on ? "opened" : "left") + " the galaxy map");
        m_hostGalaxy = on;
        // v0.19.147: where on it
        const std::string cl = SafeString(p.cluster), sy = SafeString(p.system), pl = SafeString(p.planet);
        if (on && (p.active != m_hostGalaxyState || cl != m_hostGalaxyCluster || sy != m_hostGalaxySystem || pl != m_hostGalaxyPlanet)) {
            m_hostGalaxyState = p.active; m_hostGalaxyCluster = cl; m_hostGalaxySystem = sy; m_hostGalaxyPlanet = pl;
            Log("PortWorld: the host's galaxy map: " + (HostGalaxyLine().empty() ? std::string("(no detail)") : HostGalaxyLine()));
        }
        if (!on) { m_hostGalaxyState = kGalaxyOff; m_hostGalaxyCluster.clear(); m_hostGalaxySystem.clear(); m_hostGalaxyPlanet.clear(); }
    });
    net.RegisterHandler(PacketType::WorldStreamStates, [this](uint8_t, const uint8_t* d, size_t) {   // v0.19.118 (census N1)
        if (!NetManager::Get().IsClient()) return;
        WorldStreamStatesPacket p; memcpy(&p, d, sizeof(p));
        m_hostStates = p;   // v0.21.204
        m_hostStatesMs = EngineBridge::NowMs();
        m_hostStatesEpoch = EngineBridge::Get().WorldEpoch();
        ApplyStreamStates(p);
    });
    net.RegisterHandler(PacketType::DoorStateSync, [this](uint8_t, const uint8_t* d, size_t n) {
        if (!NetManager::Get().IsClient()) return;
        DoorStateHeader h; memcpy(&h, d, sizeof(h));
        if (sizeof(h) + h.count * sizeof(DoorStateEntry) > n) return;
        for (uint8_t i = 0; i < h.count; ++i) {
            DoorStateEntry e; memcpy(&e, d + sizeof(h) + i * sizeof(DoorStateEntry), sizeof(e));
            m_hostDoors[e.doorNetID] = e.state;
        }
    });
}

// v0.19.147 (the user 11 Nov ~16:25): what the clients' galaxy-map box says
std::string PortWorld::HostGalaxyLine() const {
    if (!m_hostGalaxy) return {};
    return GalaxyLine(m_hostGalaxyState, m_hostGalaxyCluster, m_hostGalaxySystem, m_hostGalaxyPlanet);
}

std::string PortWorld::GalaxyLine(uint8_t state, const std::string& cluster, const std::string& system, const std::string& planet) {
    const std::string& place = !system.empty() ? system : cluster;
    switch (state) {
        case kGalaxyOrbiting: if (!planet.empty()) return "Orbiting " + planet; break;
        case kGalaxyScanning: if (!planet.empty() || !system.empty()) return "Scanning " + (!planet.empty() ? planet : system);
                              break;
        case kGalaxyFlying: break;
        default: return {};
    }
    return place.empty() ? std::string() : "Flying through " + place;
}

void PortWorld::OnSessionEnded() {
    m_hostMap.clear();
    m_announcedMap.clear();
    m_announcedEpoch = 0;
    m_hostCinematic = m_sentCinematic = false;
    m_hostGalaxy = m_sentGalaxy = false;
    m_hostGalaxyState = kGalaxyOff;   // v0.19.147
    m_hostGalaxyCluster.clear(); m_hostGalaxySystem.clear(); m_hostGalaxyPlanet.clear(); m_sentGalaxyKey.clear();
    m_sentDoors.clear();
    m_hostDoors.clear();
    PortSquad::Get().SetHostCinematic(false);
    m_streamStatesHash = m_streamStatesRecvHash = 0;   // v0.19.118 (census N1)
    m_streamStatesSendMs = m_streamStatesFullMs = 0;
    m_streamStateMissing.clear();
    // v0.19.11 (Track 3 item 8)
    PortHooks::g_observedController.store(nullptr);
    PortHooks::g_observedCamera.store(nullptr);
    m_mirror = m_sceneHere = m_hostBlack = m_liftedThisScene = false;
    m_camMs = m_cineSinceMs = m_blackSinceMs = m_sceneLogMs = 0;
#if ME_GAME == 1
    OwnCameraOff("the session ended");
    m_camHist.clear();
    m_ownScene.clear();
#endif
    m_blackScreen = nullptr;
}

void PortWorld::OnPlayerJoined(uint8_t) {
    m_announcedMap.clear();       // send the map again
    m_lastDoorFullMs = 0;         // and every door
    m_lastCinematicSendMs = 0;
    m_galaxySendMs = 0;
    m_streamStatesHash = 0;       // v0.19.118 (census N1): and the streaming state names
}

bool PortWorld::SameMapAsHost() const {
    return !m_hostMap.empty() && SameNoCase(m_hostMap, EngineBridge::Get().MapName());
}

bool PortWorld::HostAnnouncedThisWorld() const {
    EngineBridge& eb = EngineBridge::Get();
    return eb.WorldSettled() && m_announcedEpoch == eb.WorldEpoch() && SameNoCase(m_announcedMap, eb.MapName());
}

bool PortWorld::LocalCinematic() const { return PortGame::IsCinematicMode(EngineBridge::Get().CurrentGameMode()); }

void PortWorld::OnHostMapAnnounced(const std::string& map) {
    if (map.empty()) return;
    const bool changed = !SameNoCase(map, m_hostMap);
    m_hostMap = map;
    if (!changed) return;
    EngineBridge& eb = EngineBridge::Get();
    Log("PortWorld: the host is on " + map + " (we are on " + eb.MapName() + ")");
    if (SameNoCase(map, eb.MapName()) || SameNoCase(map, "EntryMenu")) return;
    if (!GameState::Get().Settings().autoFollowMap.load()) {
        GameState::Get().SetStatus("The host went to " + map + ". Diagnostics > Get host save follows it.");
        return;
    }
    PortSave::Get().AwaitMissionSave(map);
    GameState::Get().SetStatus("The host went to " + map + ". Waiting for its save there...");
}

// ---------------------------------------------------------------------------------------------------------------
void PortWorld::Tick() {
    NetManager& net = NetManager::Get();
    if (!net.IsActive()) return;
    PauseTick();
    EngineBridge& eb = EngineBridge::Get();
    if (!eb.InGame()) return;
    const double now = EngineBridge::NowMs();
    if (net.IsHost()) HostTick(now); else ClientTick(now);
}

void PortWorld::PauseTick() {
    if (!GameState::Get().Settings().noPauseInCoop.load()) return;
    const std::string what = PortGame::ClearPause();
    if (what.empty()) return;
    ++m_pauseClears;
    const double now = EngineBridge::NowMs();
    // H2.3 (WORKLIST_2026-10-22b): an unfocused window pauses every frame (two copies on one screen, alt-tab); that is
    // not a pause anyone asked for, so it is logged once when focus goes and not every 30 s while it stays away.
    if (what.find("focus loss") != std::string::npos) {
        const bool fresh = now - m_focusClearMs > 2000.0;
        m_focusClearMs = now;
        if (fresh) Log("PortWorld: the window lost focus; the game's focus-loss pause stays off in co-op (" + what + ")");
        m_pauseLogged = what;
        m_pauseLogMs = now;
        return;
    }
    if (what != m_pauseLogged || now - m_pauseLogMs > 30000.0) {
        Log("PortWorld: cleared the pause (" + what + ", game mode " + PortGame::ModeName(EngineBridge::Get().CurrentGameMode()) + "; " +
            std::to_string(m_pauseClears) + " clears so far): the world keeps running in co-op");
        m_pauseLogged = what;
        m_pauseLogMs = now;
    }
}

void PortWorld::HostTick(double now) {
    EngineBridge& eb = EngineBridge::Get();
    NetManager& net = NetManager::Get();
    const bool clients = net.ConnectedClientCount() > 0;
    // The map, once this world has settled (and again for a joining player).
    if (eb.WorldSettled() && (eb.WorldEpoch() != m_announcedEpoch || !SameNoCase(m_announcedMap, eb.MapName()))) {
        const bool newMap = !m_announcedMap.empty() && !SameNoCase(m_announcedMap, eb.MapName());
        m_announcedEpoch = eb.WorldEpoch();
        m_announcedMap = eb.MapName();
        LevelTransitionPacket p{};
        CopyToField(p.mapName, m_announcedMap);
        if (clients) net.Broadcast(CH_WORLD, p, true);
        Log("PortWorld: host map " + m_announcedMap + " announced" + (clients ? "" : " (no clients yet)"));
        if (newMap && clients) PortSave::Get().HostRequestSave("the host reached " + m_announcedMap);
    }
    // Cutscenes.
    // v0.19.11 (Track 3 item 8, ME3's WorldSync::SendCinematic): while it plays, also 20 times a second with our camera
    // and whether our black screen is up (unreliable; the change and every 2 s stay reliable).
#if ME_GAME == 2
    // v0.21.307 (E209-2): the host's talks as Joker count as its scenes: its camera goes to the players
    const bool cine = LocalCinematic() || (PortSquad::Get().HostPlaysJoker() && PortGame::IsConversationMode(EngineBridge::Get().CurrentGameMode()));
#else
    const bool cine = LocalCinematic();
#endif
    const bool change = cine != m_sentCinematic;
    const bool reliable = change || now - m_lastCinematicSendMs > 2000.0;
    if (clients && cine) SceneTimeLog(now);   // v0.21.214: beside the client's
    if (clients && (reliable || (cine && now - m_lastCamSendMs >= 50.0))) {
        if (change) Log(std::string("PortWorld: host cutscene ") + (cine ? "started" : "ended") + " (game mode " +
                        PortGame::ModeName(eb.CurrentGameMode()) + ")");
        m_sentCinematic = cine;
        if (reliable) m_lastCinematicSendMs = now;
        m_lastCamSendMs = now;
        CutsceneStateSyncPacket p{};
        p.inCinematic = cine ? 1 : 0;
        FVector loc; FRotator rot; float fov = 70.0f;
        if (cine && eb.GetCameraPOV(loc, rot, fov)) {
            p.camX = loc.X; p.camY = loc.Y; p.camZ = loc.Z;
            p.pitch = rot.Pitch; p.yaw = rot.Yaw; p.roll = rot.Roll;
            p.fov = fov;
        }
        if (cine && BlackScreenUp()) p.inCinematic |= kCinematicHostBlackScreen;
        net.Broadcast(CH_WORLD, p, reliable);
    }
    // The galaxy map: clients wait for the destination's save meanwhile; their box says why.
    // v0.19.147 (the user 11 Nov ~16:25): and where the host is on it, from the game's GalaxySupport (4 times a second)
    if (clients && now - m_galaxyPollMs >= 250.0) {
        m_galaxyPollMs = now;
        PortGame::GalaxyWhere where;
        const PortGame::GalaxySupport* gs = PortGame::GetGalaxySupport();
        bool galaxy;
        if (gs && gs->where) galaxy = gs->where(where) && where.state != kGalaxyOff;
        else { galaxy = PortGame::IsGalaxyMode(eb.CurrentGameMode()); where = {}; where.state = kGalaxyOn; }
        if (!galaxy) where = {};
        if (galaxy && !GameState::Get().Settings().galaxyView.load()) { where = {}; where.state = kGalaxyOn; }   // the host's setting: no position
        const std::string key = std::to_string(where.state) + "|" + where.cluster + "|" + where.system + "|" + where.planet;
        if (galaxy != m_sentGalaxy || (galaxy && (key != m_sentGalaxyKey || now - m_galaxySendMs > 5000.0))) {
            if (galaxy != m_sentGalaxy) Log(std::string("PortWorld: host galaxy map ") + (galaxy ? "open" : "closed"));
            if (galaxy && key != m_sentGalaxyKey)
                Log("PortWorld: host galaxy map: state " + std::to_string(where.state) + ", cluster '" + where.cluster + "', system '" + where.system +
                    "', planet '" + where.planet + "'");
            m_sentGalaxy = galaxy;
            m_sentGalaxyKey = key;
            m_galaxySendMs = now;
            GalaxyStatePacket p{};
            p.active = galaxy ? where.state : static_cast<uint8_t>(kGalaxyOff);
            CopyToField(p.cluster, where.cluster);
            CopyToField(p.system, where.system);
            CopyToField(p.planet, where.planet);
            net.Broadcast(CH_WORLD, p, true);
        }
    }
    // Doors.
    if (clients && GameState::Get().Settings().doorSync.load() && eb.WorldSettled() && now - m_lastDoorMs > 500.0) {
        m_lastDoorMs = now;
        const bool all = now - m_lastDoorFullMs > 10000.0;
        if (all) m_lastDoorFullMs = now;
        SendDoors(all);
    }
    // v0.19.118 (census N1): the streaming state names that are on (on a change, at most 4 a second; all every 3 s)
    if (clients && GameState::Get().Settings().streamingSync.load() && eb.WorldSettled() && now - m_streamStatesSendMs >= 250.0) {
        m_streamStatesSendMs = now;
        SendStreamStates(false);
    }
}

// v0.19.118 (census N1): ME3's WorldSync::SendStreamStates (v0.18.35: only the names that are on; `truncated` = more on
// than fit, and the client then keeps its own value for names not listed).
void PortWorld::SendStreamStates(bool force) {
    const PortGame::StreamStateSupport* ss = PortGame::GetStreamStateSupport();
    if (!ss) return;
    EngineBridge& eb = EngineBridge::Get();
    UObject* wi = eb.WorldInfo();
    if (!wi || !eb.IsA(wi, "BioWorldInfo")) return;
    if (eb.WorldEpoch() != m_streamStatesEpoch) { m_streamStatesEpoch = eb.WorldEpoch(); m_streamStatesHash = 0; m_streamStateLogs = 0; }
    WorldStreamStatesPacket p{};
    CopyToField(p.mapName, eb.MapName());
    const auto& states = Field<TArray<uint8_t>>(wi, ss->worldStates);
    const int n = states.Data ? std::min(states.Count, 256) : 0;
    int total = 0, on = 0;
    std::string onList;
    for (int i = 0; i < n; ++i) {
        const uint8_t* e = states.Data + static_cast<size_t>(i) * ss->entrySize;
        const std::string name = eb.FNameToString(*reinterpret_cast<const FNameRaw*>(e + ss->entryName));
        if (name.empty() || name == "None") continue;
        ++total;
        if (!(*reinterpret_cast<const uint32_t*>(e + ss->entryFlags) & 1u)) continue;
        ++on;
        onList += " " + name;
        if (p.count >= kMaxWorldStreamStates || name.size() >= kWorldStreamStateName) { p.truncated = 1; continue; }
        CopyToField(p.names[p.count], name);
        p.enabledBits |= 1u << p.count;
        ++p.count;
    }
    // ME3's E3956-1 (003956): a host whose world has just loaded may have no names at all yet; its empty list would switch the client's own
    // off. Names with none on is a real answer (usual in ME1) and is still sent.
    if (total == 0) return;
    const uint32_t hash = Crc32(reinterpret_cast<const uint8_t*>(&p), sizeof(p));
    const double now = EngineBridge::NowMs();
    if (!force && hash == m_streamStatesHash && now - m_streamStatesFullMs < 3000.0) return;
    if (hash != m_streamStatesHash && m_streamStateLogs < 40) {
        ++m_streamStateLogs;
        Log("PortWorld: host streaming states on " + eb.MapName() + " (" + std::to_string(total) + " names, " +
            std::to_string(on) + " on): on:" + (onList.empty() ? std::string(" none") : onList) +
            (p.truncated ? " (more on than fit: sent the first " + std::to_string(p.count) + ")" : ""));
    }
    m_streamStatesHash = hash;
    m_streamStatesFullMs = now;
    NetManager::Get().Broadcast(CH_WORLD, p, true);
}

// v0.21.204 (client): the host's own level state, whether or not our world takes it over (ApplyStreamStates wants a squadmate here).
// Only its word on our map, received in this world within 10 s (it sends all every 3 s).
bool PortWorld::HostStreamStateOn(const char* name) const {
    EngineBridge& eb = EngineBridge::Get();
    if (m_hostStatesMs <= 0 || EngineBridge::NowMs() - m_hostStatesMs > 10000.0 || m_hostStatesEpoch != eb.WorldEpoch() ||
        !SameNoCase(SafeString(m_hostStates.mapName), eb.MapName())) return false;
    for (int k = 0; k < std::min<int>(m_hostStates.count, kMaxWorldStreamStates); ++k)
        if (((m_hostStates.enabledBits >> k) & 1u) && SameNoCase(SafeString(m_hostStates.names[k]), name)) return true;
    return false;
}

// v0.19.118 (census N1): ME3's WorldSync::ApplyStreamStates. Only the name list changes here: no streaming, no retouch;
// our triggers choose by it the next time they are touched (as the host's did).
void PortWorld::ApplyStreamStates(const WorldStreamStatesPacket& p) {
    const PortGame::StreamStateSupport* ss = PortGame::GetStreamStateSupport();
    EngineBridge& eb = EngineBridge::Get();
    if (!ss || !eb.InMission() || !eb.WorldSettled() || !GameState::Get().Settings().streamingSync.load()) return;
    UObject* wi = eb.WorldInfo();
    if (!wi || !eb.PC() || !eb.IsA(wi, "BioWorldInfo") || !SameNoCase(SafeString(p.mapName), eb.MapName())) return;
    if (eb.WorldEpoch() != m_streamStatesEpoch) {
        m_streamStatesEpoch = eb.WorldEpoch();
        m_streamStatesRecvHash = 0;
        m_streamStateLogs = 0;
        m_streamStateMissing.clear();
    }
    const int count = std::min<int>(p.count, kMaxWorldStreamStates);
    {
        const uint32_t h = Crc32(reinterpret_cast<const uint8_t*>(&p), sizeof(p));
        if (h != m_streamStatesRecvHash && m_streamStateLogs < 40) {
            ++m_streamStateLogs;
            std::string list;
            for (int k = 0; k < count; ++k) list += " " + SafeString(p.names[k]);
            Log("PortWorld: the host's streaming states arrived: " + std::to_string(count) + " on" +
                (p.truncated ? " (truncated)" : "") + ":" + (list.empty() ? std::string(" none") : list));
        }
        m_streamStatesRecvHash = h;
    }
    std::string changes;
    std::vector<bool> seen(static_cast<size_t>(count), false);
    auto& states = Field<TArray<uint8_t>>(wi, ss->worldStates);
    const int n = states.Data ? std::min(states.Count, 256) : 0;
    for (int i = 0; i < n; ++i) {
        uint8_t* e = states.Data + static_cast<size_t>(i) * ss->entrySize;
        const std::string name = eb.FNameToString(*reinterpret_cast<const FNameRaw*>(e + ss->entryName));
        if (name.empty() || name == "None") continue;
        int host = -1;
        for (int k = 0; k < count && host < 0; ++k) if (SameNoCase(SafeString(p.names[k]), name)) host = k;
        uint32_t& flags = *reinterpret_cast<uint32_t*>(e + ss->entryFlags);
        const bool ours = (flags & 1u) != 0;
        if (host >= 0) seen[static_cast<size_t>(host)] = true;
        const bool want = host >= 0 ? ((p.enabledBits >> host) & 1u) != 0 : (p.truncated ? ours : false);
        if (want == ours) continue;
        flags = want ? (flags | 1u) : (flags & ~1u);
        changes += " " + name + (want ? "(on)" : "(off)");
    }
    for (int k = 0; k < count; ++k) {
        if (seen[static_cast<size_t>(k)] || !((p.enabledBits >> k) & 1u)) continue;
        const std::string name = SafeString(p.names[k]);
        if (m_streamStateMissing.count(name)) continue;
        if (!ss->add) {
            m_streamStateMissing.insert(name);
            changes += " " + name + "(not in our list; this game can't add one)";
            continue;
        }
        FNameRaw fn{};
        std::string from;
        // ME3 v0.18.35 (K2): the name as a stream trigger of ours holds it, else FindName; a name neither knows changes
        // nothing here
        if (!StateNameFromTriggers(name, fn, from) && !eb.FindName(name.c_str(), fn)) {
            m_streamStateMissing.insert(name);
            changes += " " + name + "(no such name here)";
            continue;
        }
        const bool ok = ss->add(wi, fn);
        if (!ok) m_streamStateMissing.insert(name);
        changes += " " + name + (ok ? "(added, on" : "(adding it FAILED") + (from.empty() ? std::string(")") : "; the name from " + from + ")");
    }
    // v0.21.193 (ME2, me2-qa 003660): the host's op retouched its triggers after the change; a trigger we already stand in picks
    // again now, by the host's names (only games that give a retouch)
    std::string retouched;
    if (!changes.empty() && ss->retouch) {
        const std::string why = ss->retouch();
        retouched = why.empty() ? "; our stream triggers retouched, as the host's op did" : "; the retouch failed: " + why;
    }
    if (!changes.empty() && m_streamStateLogs < 40) {
        ++m_streamStateLogs;
        Log("PortWorld: our streaming states set as the host's (our stream triggers now pick its states):" + changes + retouched);
    }
}

// The FName of a state name as our own BioTriggerStreams hold it (case-insensitive, as UE3 compares names); only actors
// of our world, not class defaults.
bool PortWorld::StateNameFromTriggers(const std::string& name, FNameRaw& out, std::string& from) {
    const PortGame::StreamStateSupport* ss = PortGame::GetStreamStateSupport();
    EngineBridge& eb = EngineBridge::Get();
    UClass* cls = eb.FindClass("BioTriggerStream");
    TArray<UObject*>* objs = eb.GObjects();
    if (!ss || !cls || !objs) return false;
    for (int32_t i = 0; i < objs->Count; ++i) {
        UObject* o = objs->Data[i];
        if (!o || !eb.IsA(o, cls) || eb.IsPendingKill(o)) continue;
        if (strncmp(eb.Name(o), "Default__", 9) == 0) continue;
        if (Field<UObject*>(o, Actor_WorldInfo) != eb.WorldInfo()) continue;
        const auto& st = Field<TArray<uint8_t>>(o, ss->triggerStates);
        if (!st.Data || st.Count <= 0 || st.Count > 64) continue;
        for (int s = 0; s < st.Count; ++s) {
            const FNameRaw fn = *reinterpret_cast<const FNameRaw*>(st.Data + static_cast<size_t>(s) * ss->triggerEntrySize + ss->triggerEntryName);
            if (!SameNoCase(eb.FNameToString(fn), name)) continue;
            out = fn;
            from = eb.FullPath(o, 3);
            return true;
        }
    }
    return false;
}

void PortWorld::SendDoors(bool all) {
    EngineBridge& eb = EngineBridge::Get();
    if (eb.WorldEpoch() != m_doorEpoch) { m_doorEpoch = eb.WorldEpoch(); m_sentDoors.clear(); all = true; }
    std::vector<DoorStateEntry> out;
    for (const auto& d : PortGame::Doors()) {
        const uint32_t id = Fnv1a32(eb.FullPath(d.door, 16).c_str());
        auto it = m_sentDoors.find(id);
        if (!all && it != m_sentDoors.end() && it->second == d.state) continue;
        m_sentDoors[id] = d.state;
        out.push_back({ id, d.state });
    }
    for (size_t off = 0; off < out.size(); off += kMaxDoorsPerPacket) {
        const size_t n = std::min<size_t>(kMaxDoorsPerPacket, out.size() - off);
        std::vector<uint8_t> buf(sizeof(DoorStateHeader) + n * sizeof(DoorStateEntry));
        DoorStateHeader h{};
        h.count = static_cast<uint8_t>(n);
        memcpy(buf.data(), &h, sizeof(h));
        memcpy(buf.data() + sizeof(h), out.data() + off, n * sizeof(DoorStateEntry));
        NetManager::Get().BroadcastRaw(CH_WORLD, buf.data(), buf.size(), true);
    }
}

void PortWorld::ClientTick(double now) {
    EngineBridge& eb = EngineBridge::Get();
    MirrorTick(now);                 // v0.19.11 (Track 3 item 8)
    if (m_sceneHere) BlackScreenTick(now);
    else PlayBlackScreenTick(now);   // v0.21.53 (ME1); ME2 v0.21.32 too (me2-qa 001915)
#if ME_GAME == 2
    // v0.21.323 (E291-1, 000291: 7.5 minutes of black): a client that waits out the Collector attack in its own CIC (jokerwatch off) got a black screen as
    // the launch talk ended. What lifts it is the host's, and the host counts as in a scene all the while, so neither rule above does. Up for 2 s of
    // plain play: lifted. Not while JokerWatchLE2 is at work: black until its levels are in is right there, and BlackScreenTick lifts it as it watches
    static double s_jokerBlackMs = 0;
    static int s_jokerLifts = 0;
    if (PortSquad::Get().HostPlaysJoker() && !JokerWatchLE2::Active() && !m_sceneHere && static_cast<int>(eb.CurrentGameMode()) == 0 && eb.WorldSettled() && SameMapAsHost() && BlackScreenUp()) {
        if (s_jokerBlackMs <= 0) s_jokerBlackMs = now;
        else if (now - s_jokerBlackMs >= 2000.0) {
            s_jokerBlackMs = 0;
            const bool ok = PortGame::SetBlackScreen(m_blackScreen, false);
            if (s_jokerLifts++ < 20) Log(std::string("PortWorld: the host plays Joker and we wait: our black screen was up for 2 s of play: ") + (ok ? "lifted" : "Hide FAILED"));
        }
    } else s_jokerBlackMs = 0;
#endif
    if (eb.WorldEpoch() != m_doorEpoch) { m_doorEpoch = eb.WorldEpoch(); m_appliedDoors.clear(); m_localDoors.clear(); m_lendDoors.clear(); m_localShut.clear(); m_doorPressUntil.clear(); m_loadWaitLogged.clear(); }
    if (!GameState::Get().Settings().doorSync.load() || !eb.WorldSettled() || !SameMapAsHost() || now - m_lastApplyMs < 500.0) return;
    m_lastApplyMs = now;
    ApplyDoors();
}

// Doors are listed fresh each time (a level that streamed out took its doors with it: ME3's v0.18.0 client crash was
// a cached door freed by streaming).
void PortWorld::ApplyDoors() {
    if (m_hostDoors.empty()) return;
    EngineBridge& eb = EngineBridge::Get();
    const double now = EngineBridge::NowMs();
    int changed = 0;
    APawn* me = PortSquad::Get().PossessedPawn();
    if (!me) me = eb.PlayerPawn();
    for (const auto& d : PortGame::Doors()) {
        const uint32_t id = Fnv1a32(eb.FullPath(d.door, 16).c_str());
        auto it = m_hostDoors.find(id);
#if ME_GAME == 1
        // v0.21.399 (RUNT2 000124): in the lend the game shut this door itself (our PlayerController's pawn, the host's Shepard, is far from it)
        if (auto ld = m_lendDoors.find(id); ld != m_lendDoors.end() && PortSquad::Get().PossessedPawn()) {
            const float off = (eb.Location(me) - eb.Location(d.door)).Size();
            if (now - ld->second > 15000.0 || off >= 600.0f) m_lendDoors.erase(ld);
            else if (d.state == 0) {
                const bool ok = PortGame::SetDoorState(d.door, 1);
                m_localDoors[id] = 1;   // ours to open here: not a new press for the host
                static uint32_t s_refusedDoor = 0;
                if (ok || s_refusedDoor != id)
                    Log("PortWorld: door " + eb.NameWithNumber(d.door) + " had shut while the scene had our squadmate, " + std::to_string(static_cast<int>(off)) +
                        " units from it: " + (ok ? "opened again" : "it doesn't take 'open' now (perhaps it is opening already); tried again while we stand here"));
                s_refusedDoor = ok ? 0 : id;
                if (ok) m_lendDoors.erase(ld);
                continue;
            }
        }
#endif
        // R1.6 (ME3 X8): our game opened or closed a door the host's hasn't, with us right there: that was our press. The
        // host does the same to its door (and so to everyone's); meanwhile ours isn't put back.
        auto prev = m_localDoors.find(id);
        // v0.19.53 (ME2, the 3 Nov session's B4: "we closed SFXDoor_6 here; asked the host" every 3.5 s, and the host closed its
        // door each time): ME1/ME2 doors close by themselves when nobody is near (ours does when the host's copy of us isn't
        // there), so only an open is a press of ours; a close of ours is never sent.
        const bool moved = prev != m_localDoors.end() && prev->second != d.state && d.state == 1;
#if ME_GAME == 1
        if (prev != m_localDoors.end() && prev->second == 1 && d.state == 0) m_localShut[id] = now;
#endif
        m_localDoors[id] = d.state;
#if ME_GAME == 2
        const bool ours = !JokerWatchLE2::Watching();   // v0.21.294 (000156): only the host's Joker walks there
#else
        constexpr bool ours = true;
#endif
        if (moved && ours && it != m_hostDoors.end() && it->second != d.state && me &&
            (eb.Location(me) - eb.Location(d.door)).Size() < 600.0f && NetManager::Get().IsClient()) {
            KismetUseRequestPacket r{};
            r.flags = kUseFlagPress;
            r.triggerCount = d.state;
            CopyToField(r.path, kDoorUsePath);
            r.pathHash = Fnv1a32(r.path);
            CopyToField(r.originator, eb.FullPath(d.door, 16));
            NetManager::Get().SendToHost(CH_WORLD, r, true);
            m_doorPressUntil[id] = now + 6000.0;
            Log("PortWorld: we opened " + eb.NameWithNumber(d.door) + " here; asked the host to do the same");
        }
        auto press = m_doorPressUntil.find(id);
        if (press != m_doorPressUntil.end()) {
            if (now < press->second && (it == m_hostDoors.end() || it->second != d.state)) continue;   // the host's answer is on its way
            m_doorPressUntil.erase(press);
        }
        // v0.21.366 (me1-qa 004243: 'refused here' twice, yet both doors read closed within 30 s): how long a refused door stayed wrong, once each
        static std::map<uint32_t, double> s_refused;
        static uint64_t s_refusedEpoch = 0;
        if (s_refusedEpoch != eb.WorldEpoch()) { s_refusedEpoch = eb.WorldEpoch(); s_refused.clear(); }
        if (auto r = s_refused.find(id); r != s_refused.end() && r->second > 0 && it != m_hostDoors.end() && it->second == d.state) {
            Log("PortWorld: door " + eb.NameWithNumber(d.door) + " is " + std::to_string(d.state) + " as the host's now, " +
                std::to_string(static_cast<int>(now - r->second)) + " ms after it was refused here");
            r->second = 0;   // logged
        }
        if (it == m_hostDoors.end() || it->second == d.state) continue;
        // v0.19.23 (docs/LE2/WORKLIST_2026-10-31 item 5, the Normandy at 00:20:28-00:21:08: 13 presses on SFXDoor_3): the
        // host's copy of a door we walk through shuts again with nobody at it on the host's screen, and its "closed" shut
        // ours in front of us every few seconds. A plain close (state 0) isn't applied to our open door while we stand
        // within 600 units of it; a lock or an open from the host still is.
        if (ours && it->second == 0 && d.state == 1 && me && NetManager::Get().IsClient() && (eb.Location(me) - eb.Location(d.door)).Size() < 600.0f) continue;
#if ME_GAME == 1
        // v0.21.397 (RUNT2 000051, the clinic's door): in a lend 'me' is the host's Shepard, far away; our squadmate still stands at the door
        FVector stood;
        if (it->second == 0 && d.state == 1 && NetManager::Get().IsClient() && PortSquad::Get().StoodBeforeLend(stood) && (stood - eb.Location(d.door)).Size() < 600.0f) {
            m_lendDoors[id] = now;
            static int s_lendDoorLogs = 0;
            static uint32_t s_lendDoorLast = 0;
            if (s_lendDoorLast != id && s_lendDoorLogs < 20 && ++s_lendDoorLogs) {
                s_lendDoorLast = id;
                Log("PortWorld: door " + eb.NameWithNumber(d.door) + " stays open here though the host's is shut: our squadmate stood at it when the scene began");
            }
            continue;
        }
#endif
        // Once per host state, then at most every 3 s (a door here may close itself again with nobody near it).
        auto found = m_appliedDoors.find(id);
        const bool firstTry = found == m_appliedDoors.end() || found->second.first != it->second;
#if ME_GAME == 1
        if (it->second == 1 && d.state == 0) {   // v0.21.400
            // E2128-1: ours has just shut (the host's use replayed here); his state says 'open' until his door has closed
            if (auto sh = m_localShut.find(id); sh != m_localShut.end() && now - sh->second < 3000.0) continue;
            // E2129-1: far from it the game shuts it again by range (BioDoor, 1000 units): not again before we are near
            if (!firstTry && me && (eb.Location(me) - eb.Location(d.door)).Size() > 1000.0f) continue;
        }
#endif
        if (!firstTry && now - found->second.second < 3000.0) continue;
        m_appliedDoors[id] = { it->second, now };
        const bool ok = PortGame::SetDoorState(d.door, it->second);
        if (ok) ++changed;
        else if (s_refused.size() < 32) s_refused.emplace(id, now);
        if (firstTry && changed <= 3)   // later tries (a door that closes itself again, or won't move) stay quiet
            Log("PortWorld: door " + eb.NameWithNumber(d.door) + " " + std::to_string(d.state) + " -> " + std::to_string(it->second) +
                " (the host's)" + (ok ? "" : ": refused here"));
    }
}

bool PortWorld::LevelStillLoading(const std::string& objectPath, bool stillWaiting) {
    const size_t dot = objectPath.find('.');
    const std::string pkg = dot == std::string::npos ? objectPath : objectPath.substr(0, dot);
    if (pkg.empty()) return false;
    EngineBridge& eb = EngineBridge::Get();
    UObject* wi = eb.WorldInfo();
    if (!wi) return false;
    auto& levels = Field<TArray<UObject*>>(wi, WorldInfo_StreamingLevels);
    for (int i = 0; levels.Data && i < levels.Count && i < 1024; ++i) {
        UObject* ls = levels.Data[i];
        if (!ls || !SameNoCase(eb.FNameToString(Field<FNameRaw>(ls, LevelStreaming_PackageName)), pkg)) continue;
        const bool ready = Field<UObject*>(ls, LevelStreaming_LoadedLevel) != nullptr && (Field<uint32_t>(ls, LevelStreaming_Flags) & LevelStreaming_bIsVisible);
        if (ready) return false;              // loaded: what is missing is missing for another reason
        int& logged = m_loadWaitLogged[pkg];
        if (!stillWaiting) {
            if (logged < 2) { logged = 2; Log("PortWorld: " + pkg + " still isn't loaded here after 3 minutes; the host's events for it are dropped"); }
            return false;
        }
        if (logged == 0) { logged = 1; Log("PortWorld: the host's events for " + pkg + " wait here until it loads (it is streaming in, or we aren't there yet)"); }
        return true;
    }
    return false;                             // not a streaming level of this world
}

std::vector<std::string> PortWorld::VisibleLevelList() const {
    EngineBridge& eb = EngineBridge::Get();
    std::vector<std::string> out;
    UObject* wi = eb.WorldInfo();
    if (!wi) return out;
    auto& levels = Field<TArray<UObject*>>(wi, WorldInfo_StreamingLevels);
    for (int i = 0; levels.Data && i < levels.Count && i < 1024; ++i)
        if (UObject* ls = levels.Data[i])
            if (Field<uint32_t>(ls, LevelStreaming_Flags) & LevelStreaming_bIsVisible)
                out.push_back(eb.FNameToString(Field<FNameRaw>(ls, LevelStreaming_PackageName)));
    return out;
}

void PortWorld::HostDoorRequest(uint8_t slot, const std::string& doorPath, int wanted) {
    EngineBridge& eb = EngineBridge::Get();
    const std::string who = "Player " + std::to_string(slot + 1);
    if (wanted < 0 || wanted > 1) return;
    for (const auto& d : PortGame::Doors()) {
        if (eb.FullPath(d.door, 16) != doorPath) continue;
        if (d.state == wanted) { Log("PortWorld: " + who + " pressed " + eb.NameWithNumber(d.door) + "; it is already " + (wanted ? "open" : "closed") + " here"); return; }
        if (d.state > 1) { Log("PortWorld: " + who + " pressed " + eb.NameWithNumber(d.door) + "; refused, it is locked or broken here (state " + std::to_string(d.state) + ")"); return; }
        APawn* comp = PortSquad::Get().FindCompanion(PortSquad::Get().ClaimOf(slot));
        if (comp && (eb.Location(comp) - eb.Location(d.door)).Size() > 1500.0f) {
            Log("PortWorld: " + who + " pressed " + eb.NameWithNumber(d.door) + "; refused, its squadmate is too far from it here");
            return;
        }
        // v0.21.126 (ME2 #4 of the 15 Dec session): an open goes through the door's own use where the game has one (its interaction
        // event fires here as for a press of ours, so a story door's talk runs on the host); SetDoorState if it stayed closed
        bool used = false, ok = false;
        if (wanted == 1 && d.state == 0)
            if (PortGame::DoorPressFn press = PortGame::DoorPress()) used = ok = press(d.door, eb.PlayerPawn());
        if (!ok) ok = PortGame::SetDoorState(d.door, static_cast<uint8_t>(wanted));
        Log("PortWorld: " + who + " pressed " + eb.NameWithNumber(d.door) + ": " + (wanted ? "opened" : "closed") + " here too" +
            (used ? " (the door's own use, by our Shepard)" : "") + (ok ? "" : " (REFUSED by the door)"));
        m_lastDoorMs = 0;                     // send the new state at once
        return;
    }
    Log("PortWorld: " + who + " pressed a door that isn't here (" + doorPath + ")");
}

void PortWorld::ProbeDoors() {
    EngineBridge& eb = EngineBridge::Get();
    std::string line = "PortWorld: doors here:";
    int n = 0;
    for (const auto& d : PortGame::Doors()) {
        if (++n > 30) { line += " ..."; break; }
        const uint32_t id = Fnv1a32(eb.FullPath(d.door, 16).c_str());
        auto it = m_hostDoors.find(id);
        line += " " + eb.NameWithNumber(d.door) + "=" + std::to_string(d.state) + (it != m_hostDoors.end() ? "(host " + std::to_string(it->second) + ")" : "");
    }
    Log(line + "; host map '" + m_hostMap + "', host cutscene " + std::to_string(m_hostCinematic ? 1 : 0));
}

// ---------------------------------------------------------------------------------------------------------------
// v0.19.11 (overnight Track 3 item 8): the host's cutscene camera and black screen on clients (ME3's WorldSync
// OnCameraUpdated / BlackScreenTick). The host's scene counts here on its map once our world has settled, in a mission
// or while we watch its hub scene (PortScenes D1); elsewhere in a hub our own game goes on.
void PortWorld::SceneTimeLog(double now) {
#if ME_GAME == 2
    EngineBridge& eb = EngineBridge::Get();
    std::string scene;
    float t = 0, fov = 0;
    if (now - m_timeLogMs < 2000.0 || !PortScenes::Get().OurCinematicAt(&scene, &t)) return;
    m_timeLogMs = now;
    FVector at; FRotator r;
    if (!eb.GetCameraPOV(at, r, fov)) return;
    char line[260];
    snprintf(line, sizeof line, "PortWorld: scene time: %s at %.2f s; camera (%.0f %.0f %.0f) yaw %d fov %.0f%s", scene.c_str(), t, at.X, at.Y, at.Z, r.Yaw & 0xFFFF, fov,
             m_mirror ? " (the host's)" : "");
    std::string out = line;
    if (m_mirror) {
        snprintf(line, sizeof line, ", ours (%.0f %.0f %.0f)", m_ownCamLoc.X, m_ownCamLoc.Y, m_ownCamLoc.Z);
        out += line;
    }
    std::vector<APawn*> who{ PortSquad::Get().LocalShepard() };
    for (uint8_t slot = 1; slot < kMaxPlayers; ++slot) who.push_back(PortSquad::Get().FindCompanion(PortSquad::Get().ClaimOf(slot)));
    for (APawn* p : who) {
        if (!p || !eb.IsLiveObject(p)) continue;
        const FVector l = eb.Location(p);
        snprintf(line, sizeof line, " (%.0f %.0f %.0f) yaw %d physics %d", l.X, l.Y, l.Z, Field<FRotator>(p, Actor_Rotation).Yaw & 0xFFFF, Field<uint8_t>(p, Actor_Physics));
        out += "; " + eb.NameWithNumber(p) + line;
    }
    Log(out);
#else
    (void)now;
#endif
}

#if ME_GAME == 1
// v0.21.375 (E4352-1, me1-qa 004363: Saren missing from the client's picture as he leaps to his flyer). Our copy of a cutscene runs a little
// behind the host's (0.24 to 0.78 s in five runs), and the host's camera has then left the spot our actors are at. Our own camera belongs to
// them. It is used only once it has stood, for five frames, where the host's stood at some moment of the last 4.5 s: so it is the same scene
bool g_ownSceneCam = true;   // probe ownscenecam 0|1
void PortWorld::OwnCameraOff(const char* why) {
    if (m_ownCam) Log("PortWorld: our own copy's camera is no longer the picture: " + std::string(why));
    m_ownCam = false;
    m_ownCamOp = nullptr;
    m_ownHits = 0;
}

bool PortWorld::OwnCameraFits(const FVector& loc, const FRotator& rot, double now) {
    if (!g_ownSceneCam || m_ownScene.empty()) { OwnCameraOff(g_ownSceneCam ? "our cutscene is over" : "switched off"); return false; }
    // v0.21.376 (E4371-1, 004371: half a second of sky as the next scene began): it ends with its scene, not with the wait below
    if (m_ownCam && !PortScenes::Get().StillPlays(m_ownCamOp)) { OwnCameraOff("its cutscene is over"); return false; }
    // our own write read back would always fit (me2-code's point). A still shot both copies stand in reads the same: that waits for the next cut
    if (!m_ownCam && m_wrote && loc.X == m_wroteLoc.X && loc.Y == m_wroteLoc.Y && loc.Z == m_wroteLoc.Z) { m_ownHits = 0; return false; }
    const float reach = m_ownCam ? 100.0f : 15.0f;   // looser once in use: a camera shake differs on each screen
    const int turn = m_ownCam ? 2731 : 728;          // 15 and 4 degrees
    auto off = [](int32_t a, int32_t b) { return static_cast<int>(static_cast<int16_t>((a - b) & 0xFFFF)); };
    double hitMs = 0;
    float nearest = 1.0e9f;
    for (size_t i = m_camHist.size(); i-- > 0 && hitMs <= 0;) {   // newest first
        const CamSample& a = m_camHist[i];
        if (now - a.ms > 4500.0) break;
        FVector d(0.0f, 0.0f, 0.0f);
        int dp = 0, dy = 0;
        double dms = 0;
        if (i + 1 < m_camHist.size() && m_camHist[i + 1].ms - a.ms <= 150.0) {   // 20 a second: on the way to the next one, unless that is a cut
            const CamSample& b = m_camHist[i + 1];
            const FVector step = b.loc - a.loc;
            if (step.Size() <= 300.0f) { d = step; dp = off(b.rot.Pitch, a.rot.Pitch); dy = off(b.rot.Yaw, a.rot.Yaw); dms = b.ms - a.ms; }
        }
        const FVector to = loc - a.loc;
        const float len2 = d.SizeSquared();
        // where on the way: by the place, or by the turn when it only turns
        float t = len2 > 1.0f ? (to.X * d.X + to.Y * d.Y + to.Z * d.Z) / len2 : dy != 0 ? static_cast<float>(off(rot.Yaw, a.rot.Yaw)) / static_cast<float>(dy) : 0.0f;
        t = std::min(1.0f, std::max(0.0f, t));
        const FVector gap = to - d * t;
        nearest = std::min(nearest, gap.Size());
        if (gap.Size() > reach) continue;
        if (std::abs(off(rot.Pitch, a.rot.Pitch) - static_cast<int>(dp * t)) > turn || std::abs(off(rot.Yaw, a.rot.Yaw) - static_cast<int>(dy * t)) > turn) continue;
        hitMs = a.ms + dms * t;
    }
    if (hitMs > 0) {
        m_ownHitMs = now;
        if (!m_ownCam && ++m_ownHits >= 5) {
            m_ownCamOp = PortScenes::Get().OurCinematicOp();
            if (!m_ownCamOp) { m_ownHits = 0; return false; }
            m_ownCam = true;
            char b[120];
            snprintf(b, sizeof b, " shows the host's shots of %.2f s ago: our own camera is the picture", (now - hitMs) / 1000.0);
            Log("PortWorld: our own " + m_ownScene + b);
        }
    } else if (!m_ownCam) {
        m_ownHits = 0;
    } else if (now - m_ownHitMs > (nearest > 1000.0f ? 150.0 : 500.0)) {   // v0.21.376: far from all of them: lost
        OwnCameraOff("it isn't where the host's was any more");
    }
    return m_ownCam;
}
#endif

void PortWorld::MirrorTick(double now) {
    EngineBridge& eb = EngineBridge::Get();
#if ME_GAME == 2
    const bool watchJoker = JokerWatchLE2::Watching();   // v0.21.286
#else
    const bool watchJoker = false;
#endif
    const bool here = m_hostCinematic && eb.WorldSettled() && SameMapAsHost() && (eb.InMission() || PortScenes::Get().HubWatching() || watchJoker);
    if (here != m_sceneHere) {
        m_sceneHere = here;
        m_blackSinceMs = 0;
        if (here && m_cineSinceMs <= 0) m_cineSinceMs = now;
    }
    const bool fresh = m_camMs > 0 && now - m_camMs < 500.0;
    bool leads = false;
#if ME_GAME == 2
    // v0.21.214 (me2-qa 003896, the shuttle on Exp1Lvl3: a crate and an empty wall while the host saw Liara and Shepard): our own copy of the
    // scene runs ahead of the host's, so its own camera is the one that fits our actors; the host's again once ours is over
    std::string ownScene;
    float ownTime = 0;
    const bool apart = here && PortScenes::Get().OurSceneApart(&ownScene, &ownTime);   // v0.21.273 (F4378-1)
    leads = apart || (here && PortScenes::Get().OurSceneLeads(&ownScene, &ownTime));
    if (leads != m_ownLeads) {
        m_ownLeads = leads;
        char t[32];
        snprintf(t, sizeof t, "%.1f s", ownTime);
        Log(leads ? "PortWorld: our own " + ownScene + (apart ? " isn't level with the host's (at " : " runs ahead of the host's (at ") + t + "): our own camera"
                  : std::string("PortWorld: our own scene that wasn't level with the host's is over"));
    }
    if (here) SceneTimeLog(now);
#endif
#if ME_GAME == 1
    if (!here) m_ownScene.clear();
    else if (now - m_ownSceneMs >= 100.0) {
        m_ownSceneMs = now;
        std::string own;
        PortScenes::Get().OurCinematicAt(&own, nullptr);
        m_ownScene = own;
    }
#endif
    const bool mirror = here && fresh && !leads && GameState::Get().Settings().cinematicMirror.load();
    UObject* pc = eb.PC();
    UObject* cam = (mirror && pc && eb.IsLiveObject(pc)) ? Field<UObject*>(pc, PC_PlayerCamera) : nullptr;
    if (cam && (!eb.IsLiveObject(cam) || eb.IsPendingKill(cam))) cam = nullptr;
    PortHooks::g_observedCamera.store(cam);
    // v0.19.13 (Q3): the renderer's view is GetPlayerViewPoint's; its name is resolved once (a walk, every 2 s until found)
    if (cam && PortHooks::g_viewPointName.load() == 0xFFFFFFFFu && now >= m_nextViewNameMs) {
        m_nextViewNameMs = now + 2000.0;
        FNameRaw n{};
        if (eb.FindName("GetPlayerViewPoint", n)) PortHooks::g_viewPointName.store(n.Index);
    }
    PortHooks::g_observedController.store(cam ? pc : nullptr);
    const bool on = cam != nullptr;
    if (on != m_mirror) {
        if (on) {
            m_mirrorFrames = 0;
            m_viewFrames = 0;
            Log("PortWorld: showing the host's cutscene camera (" + eb.MapName() + (eb.InMission() ? "" : ", the host's hub scene") + ")");
        } else {
            Log("PortWorld: our own camera again after " + std::to_string(m_mirrorFrames) + " frames of the host's (" + std::to_string(m_viewFrames) +
                " view points the renderer read)" +
                std::string("") +
                (m_hostCinematic ? (fresh ? std::string(" (the scene doesn't count here now)") : std::string(" (no camera from the host for 0.5 s)"))
                                 : std::string(" (its scene ended)")));
        }
        m_mirror = on;
    }
#if ME_GAME == 1
    if (!on) OwnCameraOff("the host's camera isn't shown here now");
#endif
    // The first 4 s of a scene: once a second, our camera against the host's and both black screens; v0.19.83 (000785: the
    // client showed its own view 9 s into the host's part4 with no line after 3.5 s): then every 5 s while it lasts
    const double inScene = now - m_cineSinceMs;
    if (here && m_cineSinceMs > 0 && now - m_sceneLogMs >= (inScene <= 4500.0 ? 1000.0 : 5000.0) && inScene <= 180000.0) {
        m_sceneLogMs = now;
        FVector at; FRotator r; float fov = 0;
        float alpha = 0; int mode = -1;
        const bool up = BlackScreenUp(&alpha, &mode);
        if (eb.GetCameraPOV(at, r, fov)) {
            char line[300];
            snprintf(line, sizeof(line), "PortWorld: host scene %.1f s in: our camera %.0f units from the host's (%s); our black screen %s (mode %d, alpha %.2f), the host's %s; view points read %d; our game mode %d",
                     (now - m_cineSinceMs) / 1000.0, (at - m_camLoc).Size(), m_mirror ? "mirrored" : fresh ? "not mirrored: setting off" : "no host camera yet",
                     up ? "UP" : "down", mode, alpha, m_hostBlack ? "UP" : "down", m_viewFrames, static_cast<int>(eb.CurrentGameMode()));
#if ME_GAME == 1
            char own[120];
            snprintf(own, sizeof own, "; the picture is %s, our copy's camera %.0f units from the host's now", m_ownCam ? "our copy's" : m_mirror ? "the host's" : "ours",
                     (m_ownCamLoc - m_camLoc).Size());
            Log(std::string(line) + (m_mirror ? own : ""));
#else
            Log(line);
#endif
        }
    }
}

// v0.19.13 (Cowork's WORKLIST_0400 Q3): the camera cache write alone didn't reach the screen; the view the renderer asks
// for (PlayerController.GetPlayerViewPoint, out_Location / out_Rotation) gets the host's camera after the call.
void PortWorld::OnViewPoint(void* parms) {
    if (!m_mirror || !NetManager::Get().IsClient()) return;
    if (!EngineBridge::Get().WorldSettled()) return;
#if ME_GAME == 1
    if (m_ownCam) return;   // v0.21.375
#endif
    *static_cast<FVector*>(parms) = m_camLoc;
    *reinterpret_cast<FRotator*>(static_cast<uint8_t*>(parms) + 0x0C) = m_camRot;
    if (m_viewFrames++ == 0) Log("PortWorld: the renderer's view point (GetPlayerViewPoint) now gets the host's camera");
}

void PortWorld::OnCameraUpdated() {
    if (!m_mirror || !NetManager::Get().IsClient()) return;
    EngineBridge& eb = EngineBridge::Get();
    if (!eb.WorldSettled()) return;
    { FRotator r; float f = 0; const bool have = eb.GetCameraPOV(m_ownCamLoc, r, f);
#if ME_GAME == 1
      if (have && OwnCameraFits(m_ownCamLoc, r, EngineBridge::NowMs())) return;   // v0.21.375
      m_wroteLoc = m_camLoc; m_wrote = true;
#else
      (void)have;
#endif
    }
    eb.SetCameraPOV(m_camLoc, m_camRot, m_camFov);
    ++m_mirrorFrames;
}

UObject* PortWorld::BlackScreen() {
    EngineBridge& eb = EngineBridge::Get();
    const double now = EngineBridge::NowMs();
    // v0.20.2 (ME1 WORKLIST_2026-10-27 item 2): a handler whose panel ME1 already removed lingers until collected, so one
    // that reads up wins over the first one found, and a kept one that reads down is looked past every 2 s
    if (m_blackScreen && eb.IsLiveObject(m_blackScreen) && !eb.IsPendingKill(m_blackScreen)) {
        float a = 0.0f; int m = -1;
        if (PortGame::ReadBlackScreen(m_blackScreen, a, m) || now - m_blackScanMs < 2000.0) return m_blackScreen;
    } else {
        m_blackScreen = nullptr;
        if (now - m_blackScanMs < 2000.0) return nullptr;   // a GObjects walk at most every 2 s
    }
    m_blackScanMs = now;
    m_blackScreen = nullptr;
    UClass* cls = eb.FindClass("BioSFHandler_BlackScreen");
    TArray<UObject*>* objs = eb.GObjects();
    UObject* first = nullptr;
    ClassScan handlers(cls);   // v0.21.253
    for (int32_t i = 0; cls && objs && objs->Data && i < objs->Count; ++i) {
        UObject* o = objs->Data[i];
        if (!o || !handlers.Is(o) || eb.IsPendingKill(o) || strncmp(eb.Name(o), "Default__", 9) == 0) continue;
        float a = 0.0f; int m = -1;
        if (PortGame::ReadBlackScreen(o, a, m)) { m_blackScreen = o; break; }
        if (!first) first = o;
    }
    if (!m_blackScreen) m_blackScreen = first;
    return m_blackScreen;
}

bool PortWorld::BlackScreenUp(float* alpha, int* mode) {
    float a = 0.0f;
    int m = -1;
    UObject* bs = BlackScreen();
    const bool up = bs && PortGame::ReadBlackScreen(bs, a, m);
    if (alpha) *alpha = a;
    if (mode) *mode = m;
    return up;
}

// ME3 v0.18.18 (N3): while the host's scene plays here and its black screen is down, ours being up for 1.5 s is a black
// screen the scene would have lifted here too (its fade key ran before our late start). Lifted with a fade, once a scene.
void PortWorld::BlackScreenTick(double now) {
    if (m_liftedThisScene) return;
    float alpha = 0.0f;
    int mode = -1;
    const bool up = BlackScreenUp(&alpha, &mode);
    if (!up || m_hostBlack) { m_blackSinceMs = 0; return; }
    if (m_blackSinceMs <= 0) { m_blackSinceMs = now; return; }
#if ME_GAME == 2
    // v0.21.300 (E171-1, 000164 to 000171: 1.5 s black and a 2 s fade at CollectArrive_1_3's start): the attack's own BlackScreen steps don't run while we
    // watch; that one is TurnBlackOff, without a fade, right before the scene
    if (JokerWatchLE2::Watching() && now - m_blackSinceMs >= 100.0) {
        Parms::BlackScreenHide h{ 0u };
        const bool off = EngineBridge::Get().Call(m_blackScreen, "Hide", "BioSFHandler_BlackScreen", &h);
        m_liftedThisScene = true;
        Log(std::string("PortWorld: we watch: our black screen was still up while the host's was down: ") + (off ? "off, without a fade" : "Hide FAILED") + " after " +
            std::to_string(static_cast<int>(now - m_blackSinceMs)) + " ms");
        m_blackSinceMs = 0;
        return;
    }
#endif
    if (now - m_blackSinceMs < 1500.0) return;
    m_blackSinceMs = 0;
    m_liftedThisScene = true;
    const bool ok = PortGame::SetBlackScreen(m_blackScreen, false);
    if (m_blackLifts++ < 20) {
        char line[220];
        snprintf(line, sizeof(line), "PortWorld: our black screen was up (mode %d, alpha %.2f) for 1.5 s of the host's scene while the host's wasn't: %s",
                 mode, alpha, ok ? "lifted (Hide with a fade)" : "Hide FAILED");
        Log(line);
    }
}

// v0.21.53 (ME1, the 23 Nov session's H5: after the automatic landing on the MSV Worthington, Player 2 "loaded into a black screen
// and saw nothing else" while the mission went on; the black screen read UP at the next host scene): the landing's own fade-in is in
// the host's chain, so a client that came in by the host's save can keep the black screen up through play. In a mission, our world
// settled on the host's map, the host in no scene and we in no cinematic of our own: ours up for 5 s is lifted. Once per world.
void PortWorld::PlayBlackScreenTick(double now) {
    EngineBridge& eb = EngineBridge::Get();
    if (eb.WorldEpoch() != m_playBlackEpoch) { m_playBlackEpoch = eb.WorldEpoch(); m_playBlackSinceMs = -1; }
    // ME2 v0.21.32 (me2-qa 001915, BlbGtl: the client's own Opening_Convo chain turned its black screen on after its late arrival
    // cutscene (BioToggleCinematicMode_0 -> BioSeqAct_BlackScreen_1), and only its StartConversation's "PreLoad Done" turns it off
    // (BlackScreen_0); the conversation was the host's, already watched here, so ours never preloaded and the screen stayed black for
    // the rest of the run, StuckWatch's orphan-fade 76/136/196 s). A whole ME2 mission is one world, so a lift is no longer once per
    // world: after one, it is armed again once our black screen has gone down.
    if (m_playBlackSinceMs == -2) {   // lifted already: armed again once ours is down
#if ME_GAME == 2
        // v0.21.54 (automation round 9 Dec): the v0.21.32 fix checked in every run: 3 s after the lift our black screen is down, unless
        // a scene (the host's or ours) or a new world came meanwhile
        if (m_playBlackLiftMs > 0 && now - m_playBlackLiftMs >= 3000.0) {
            if (!m_hostCinematic && !LocalCinematic() && eb.WorldSettled() && (eb.InMission() || PortGame::SoloCombatMap())) {
                float a = 0.0f;
                int m = -1;
                const bool up = BlackScreenUp(&a, &m);
                COOP_EXPECT_MSG(!up, "V232.blackplay", "our black screen still up (mode " + std::to_string(m) + ", alpha " + std::to_string(a) + ") 3 s after it was lifted for play");
            }
            m_playBlackLiftMs = 0;
        }
#endif
        if (!BlackScreenUp()) m_playBlackSinceMs = -1;
        return;
    }
    // v0.21.149 (me2-qa 003313/003309, N7DriveBy): a mission world whose squad the level stored for a drive counts too (PortGame::
    // SoloCombatMap; ME2 only): the client's own late pre-mission chain closed Squad Weapons, whose next op turns the black screen on
    // for the launch (BioP_N7DriveBy.txt Show_Squad_Level_Weapons: ChooseLoadout_0 -> BlackScreen_1, TurnBlackOn), and the launch was long over
#if ME_GAME == 1
    // v0.21.304 (me1-qa 003615/003619: the landing-bay briefing played ~45 s behind a black screen): in a hub too while a conversation runs here
    const bool playHere = eb.InMission() || PortGame::SoloCombatMap() || PortGame::IsConversationMode(eb.CurrentGameMode());
#else
    const bool playHere = eb.InMission() || PortGame::SoloCombatMap();
#endif
    if (m_hostCinematic || LocalCinematic() || !eb.WorldSettled() || !playHere || !SameMapAsHost()) { if (m_playBlackSinceMs > 0) m_playBlackSinceMs = -1; return; }
    float alpha = 0.0f;
    int mode = -1;
    if (!BlackScreenUp(&alpha, &mode)) { if (m_playBlackSinceMs > 0) m_playBlackSinceMs = -1; return; }
    if (m_playBlackSinceMs <= 0) { m_playBlackSinceMs = now; return; }
#if ME_GAME == 1
    // v0.21.394 (004437): after a squad swap in this map we needn't wait 5 s once we play our squadmate again
    const bool swapped = now - PortIntro::Get().OwnScreenClosedMs() < 15000.0 && !m_hostBlack && PortSquad::Get().PossessedPawn();
    if (swapped && now - m_playBlackSinceMs >= 1500.0 && now - m_playBlackSinceMs < 5000.0) {
        Log("PortWorld: our squad was changed and we play our squadmate again: the black screen needn't wait 5 s (up " + std::to_string(static_cast<int>(now - m_playBlackSinceMs)) + " ms)");
        m_playBlackSinceMs = now - 5000.0;
    }
#endif
    if (now - m_playBlackSinceMs < 5000.0) return;
    m_playBlackSinceMs = -2;
    m_playBlackLiftMs = now;   // v0.21.54
    const bool ok = PortGame::SetBlackScreen(m_blackScreen, false);
    if (m_playBlackLifts++ < 20) {
        char line[240];
        snprintf(line, sizeof(line), "PortWorld: our black screen was up (mode %d, alpha %.2f) for 5 s of play on the host's map, the host in no scene: %s",
                 mode, alpha, ok ? "lifted (Hide with a fade)" : "Hide FAILED");
        Log(line);
    }
}

void PortWorld::ProbeCamera() {
    EngineBridge& eb = EngineBridge::Get();
    const double now = EngineBridge::NowMs();
    FVector at; FRotator r; float fov = 0;
    const bool have = eb.GetCameraPOV(at, r, fov);
    char line[480];
    snprintf(line, sizeof(line), "PortWorld: camera: ours %s(%.0f, %.0f, %.0f) yaw %d fov %.0f; the host's scene %s, counts here %d, mirroring %d (%d frames, %d view points), "
             "host camera %s (%.0f, %.0f, %.0f) %.0f units from ours; host black screen %s; setting cinematicMirror %d; UpdateCamera name %s, GetPlayerViewPoint name %s",
             have ? "" : "unknown ", at.X, at.Y, at.Z, r.Yaw, fov, m_hostCinematic ? "on" : "off", m_sceneHere ? 1 : 0, m_mirror ? 1 : 0, m_mirrorFrames, m_viewFrames,
             m_camMs > 0 ? (now - m_camMs < 500.0 ? "fresh" : "old") : "none", m_camLoc.X, m_camLoc.Y, m_camLoc.Z, have ? (at - m_camLoc).Size() : -1.0f,
             m_hostBlack ? "UP" : "down", GameState::Get().Settings().cinematicMirror.load() ? 1 : 0,
             PortHooks::g_updateCameraName.load() != 0xFFFFFFFFu ? "resolved" : "NOT resolved",
             PortHooks::g_viewPointName.load() != 0xFFFFFFFFu ? "resolved" : "NOT resolved");
    Log(line);
}

void PortWorld::ProbeBlackScreen(const std::string& how) {
    EngineBridge& eb = EngineBridge::Get();
    m_blackScanMs = -1e9;   // look again now
    UObject* bs = BlackScreen();
    float alpha = 0; int mode = -1;
    const bool up = BlackScreenUp(&alpha, &mode);
    char line[260];
    snprintf(line, sizeof(line), "PortWorld: black screen %s: %s (mode %d, alpha %.2f)", bs ? eb.NameWithNumber(bs).c_str() : "(no BioSFHandler_BlackScreen here)",
             up ? "UP" : "down", mode, alpha);
    Log(line);
    // v0.19.13 (Cowork's WORKLIST_0400 Q4): ME1 makes its black screen handler only when a black screen is first shown (none
    // on BIOA_END00). v0.20.2 (ME1 WORKLIST_2026-10-27 item 2): `show` always asks the GUI manager
    // (MassEffectGuiManager.ShowBlackScreen: the 'BlackScreen' panel by tag, made if missing, then its own handler's Show). A
    // handler found by the GObjects walk can be one whose panel is gone (ME1: mode 2, its fade-out over and RemoveBlackScreen
    // done): its Show draws nothing, and it is collected a moment later (000392: "no BioSFHandler_BlackScreen here").
    if (how == "show") {
        UObject* pc = eb.PC();
        Parms::ObjectReturn r{};
        UObject* mgr = (pc && eb.IsLiveObject(pc) && eb.Call(pc, "GetScaleFormManager", "PlayerController", &r)) ? static_cast<UObject*>(r.ReturnValue) : nullptr;
        if (mgr && eb.IsA(mgr, "MassEffectGuiManager")) {
            Parms::GuiShowBlackScreen sb{};
            sb.bWithFade = 1u;
            const bool ok = eb.Call(mgr, "ShowBlackScreen", "MassEffectGuiManager", &sb);
            m_blackScreen = nullptr;
            m_blackScanMs = -1e9;
            UObject* made = BlackScreen();
            float a2 = 0; int m2 = -1;
            const bool up2 = BlackScreenUp(&a2, &m2);
            snprintf(line, sizeof(line), "PortWorld: black screen show: MassEffectGuiManager.ShowBlackScreen %s (the handler before: %s); handler now %s: %s (mode %d, alpha %.2f)",
                     ok ? "called" : "FAILED", bs ? eb.NameWithNumber(bs).c_str() : "none", made ? eb.NameWithNumber(made).c_str() : "none", up2 ? "UP" : "down", m2, a2);
            Log(line);
            return;
        }
        if (!bs) { Log("PortWorld: black screen show: no MassEffectGuiManager and no handler"); return; }
        Log("PortWorld: black screen show: no MassEffectGuiManager: the handler's own Show");
    }
    if (bs && (how == "show" || how == "hide")) {
        const bool ok = PortGame::SetBlackScreen(bs, how == "show");
        Log("PortWorld: black screen " + how + ": " + (ok ? "called" : "FAILED") + " (look again with 'cooptest blackscreen' in a second)");
    }
}

} // namespace ME3Coop
