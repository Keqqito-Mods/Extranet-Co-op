#include "ClassScan.hpp"
#include "WorldSync.hpp"
#include "SaveSync.hpp"

#include <algorithm>
#include <cmath>
#include <cstdio>
#include <cstring>

#include "Core/Config.hpp"
#include "Core/Log.hpp"
#include "Network/NetManager.hpp"
#include "Util/KeyNames.hpp"
#include "Util/Validation.hpp"
#include "Util/VoteTally.hpp"
#include "GameState.hpp"
#include "Gamepad.hpp"
#include "PadCombos.hpp"
#include "SquadManager.hpp"
#include "WalkBodies.hpp"
#include "MissionIntro.hpp"
#include "CutsceneWatch.hpp"
#include "CombatSync.hpp"

namespace ME3Coop {

using namespace Sdk;

static bool SameMap(const std::string& a, const std::string& b) {
    if (a.size() != b.size()) return false;
    for (size_t i = 0; i < a.size(); ++i)
        if (tolower(static_cast<unsigned char>(a[i])) != tolower(static_cast<unsigned char>(b[i]))) return false;
    return true;
}

// v0.18.6 (T1.2): BioP_Global and the persistent map's own Bio?_ levels (BioP_ProMar -> BioA_ProMar, BioD_ProMar,
// BioSnd_ProMar): the parts of the map the game keeps loaded the whole time.
static bool IsBaseLevel(const std::string& level, const std::string& map) {
    if (SameMap(level, "BioP_Global")) return true;
    const size_t lu = level.find('_'), mu = map.find('_');
    if (lu == std::string::npos || mu == std::string::npos || level.compare(0, 3, "Bio") != 0) return false;
    return SameMap(level.substr(lu + 1), map.substr(mu + 1));
}

WorldSync& WorldSync::Get() {
    static WorldSync instance;
    return instance;
}

void WorldSync::Initialize() {
    NetManager::Get().RegisterHandler(PacketType::FractureHit, [this](uint8_t slot, const uint8_t* d, size_t) {   // v0.17.0
        FractureHitPacket p;
        memcpy(&p, d, sizeof(p));
        p.path[kMaxKismetPath - 1] = 0;
        if (p.flags & kFractureHitPlaceable) {   // v0.18.90: a destroyed web or egg
            if (NetManager::Get().IsHost()) { if (slot != 0 && slot < kMaxPlayers) HandlePlaceable(p, slot); return; }
            if (NetManager::Get().IsClient()) HandlePlaceable(p, 0);
            return;
        }
        // v0.18.73 (QA review O3): a client's own shot broke glass in its world: the host breaks it too and tells the others
        if (NetManager::Get().IsHost()) { if (slot != 0 && slot < kMaxPlayers) HandleFractureHit(p, slot); return; }
        if (NetManager::Get().IsClient()) HandleFractureHit(p);
    });
    auto& net = NetManager::Get();
    net.RegisterHandler(PacketType::LevelStreamRequest, [this](uint8_t, const uint8_t* d, size_t) {
        LevelTransitionPacket p; memcpy(&p, d, sizeof(p));
        if (NetManager::Get().IsClient()) OnHostMapAnnounced(SafeString(p.mapName));
    });
    net.RegisterHandler(PacketType::SubLevelStreamingSync, [this](uint8_t, const uint8_t* d, size_t n) {
        if (!NetManager::Get().IsClient()) return;
        // v0.21.287 (E466-1's cause, me3-qa 000466): this list is newer than the one kept for a retry. That one stayed when this one had nothing to
        // wait for, and won 3 s later: a scene's level hidden, levels the host had dropped asked back
        if (!m_pendingStreaming.empty()) {
            static int s_logs = 0;
            if ((m_pendingStreaming.size() != n || memcmp(m_pendingStreaming.data(), d, n) != 0) && s_logs < 60) { ++s_logs; Log("WorldSync: a newer host level list came; the one that waited is dropped"); }
            m_pendingStreaming.clear();
        }
        ApplyStreaming(d, n);
    });
    net.RegisterHandler(PacketType::DoorStateSync, [this](uint8_t, const uint8_t* d, size_t n) {
        if (NetManager::Get().IsClient()) ApplyDoors(d, n);
    });
    net.RegisterHandler(PacketType::WorldStreamStates, [this](uint8_t, const uint8_t* d, size_t) {   // v0.18.34 (H1)
        if (!NetManager::Get().IsClient()) return;
        WorldStreamStatesPacket p; memcpy(&p, d, sizeof(p));
        ApplyStreamStates(p);
    });
    net.RegisterHandler(PacketType::CutsceneStateSync, [this](uint8_t, const uint8_t* d, size_t) {
        if (!NetManager::Get().IsClient()) return;
        CutsceneStateSyncPacket p; memcpy(&p, d, sizeof(p));
        // v0.14.0 (F3): not while we load or sit at our own squad screen for the mission intro.
        // v0.18.2 (P6.4): in a hub, only a client watching the host's scene takes its camera.
        const bool hubOut = WalkBodies::Get().Active() && !EngineBridge::Get().InMission() && !CutsceneWatch::Get().HubWatching();
        const bool active = p.inCinematic != 0 && GameState::Get().Settings().cinematicMirror.load() && !MissionIntro::Get().ClientIntroBusy() && !hubOut;
        if (active) {
            m_camLoc = FVector(p.camX, p.camY, p.camZ);
            m_camRot = FRotator(p.pitch, p.yaw, p.roll);
            m_camFov = (p.fov > 10.0f && p.fov < 170.0f) ? p.fov : 70.0f;
        }
        m_hostBlack = active && (p.inCinematic & kCinematicHostBlackScreen) != 0;   // v0.18.18 (N3)
        m_hostNoSceneCam = active && (p.inCinematic & kCinematicHostNoSceneCam) != 0;   // v0.21.158 (E3910-1)
        if (p.inCinematic & 1) ApplyHostHelmetOption((p.inCinematic & kCinematicHostHideHelmet) != 0);   // v0.21.19
        if (active != m_remoteCinematic) {
            m_remoteCinematic = active;
            m_cineSinceMs = active ? EngineBridge::NowMs() : 0;
            m_blackSinceMs = 0;
            m_sceneEndMs = active ? 0 : EngineBridge::NowMs();   // v0.18.28 (A1)
            m_sceneEndNextMs = m_sceneEndMs + 1500.0;
            m_leftCineMs = 0;   // v0.21.161
            m_sceneEndViewFixed = m_sceneEndBlackFixed = m_sceneEndFadeFixed = false;
            EngineBridge::Get().SetInputLocked(active || SquadManager::Get().ShouldLockInput());
        }
    });
    net.RegisterHandler(PacketType::DialogueStateSync, [this](uint8_t, const uint8_t* d, size_t) {
        if (!NetManager::Get().IsClient()) return;
        memcpy(&m_remoteDialogue, d, sizeof(m_remoteDialogue));
        m_remoteDialogueMs = EngineBridge::NowMs();   // v0.15.1: the vote countdown runs on from here between resends
        // v0.18.8 (R2): the host's path through its conversation (states are sent on every change)
        if (!m_remoteDialogue.active || m_remoteDialogue.conversationResRef != m_trailResRef) m_trailBase += static_cast<int64_t>(m_hostTrail.size());   // v0.21.274: both cleared below
        if (!m_remoteDialogue.active) { m_trailResRef = 0; m_hostTrail.clear(); m_hostTrailMs.clear(); m_hostTrailLeftMs.clear(); m_hostTrailLineEndMs.clear(); }
        else {
            if (m_remoteDialogue.conversationResRef != m_trailResRef) { m_trailResRef = m_remoteDialogue.conversationResRef; m_hostTrail.clear(); m_hostTrailMs.clear(); m_hostTrailLeftMs.clear(); m_hostTrailLineEndMs.clear(); }
            const int32_t e = m_remoteDialogue.currentEntry;
            // v0.21.110 (me3-qa 003320): Shepard's lines are replies, and while one plays the entry is -1; the time an entry was
            // left is when the entry changed at all, not when the next entry came (that included the reply's whole line)
            if (!m_hostTrail.empty() && e != m_hostTrail.back() && m_hostTrailLeftMs.back() < 0) m_hostTrailLeftMs.back() = m_remoteDialogueMs;
            // v0.21.112 (me3-qa 003331: the entry stays the same while Shepard's reply plays, so an entry's time held the
            // reply too): the host's own line on an entry ends when its subtitle first changes (the host resends on every change)
            const std::string sub = SafeString(m_remoteDialogue.subtitle);
            if (!m_hostTrail.empty() && e != m_hostTrail.back() && m_hostTrailLineEndMs.back() < 0) m_hostTrailLineEndMs.back() = m_remoteDialogueMs;
            if (e >= 0 && (m_hostTrail.empty() || m_hostTrail.back() != e)) {
                m_hostTrail.push_back(e);
                m_hostTrailMs.push_back(m_remoteDialogueMs);
                m_hostTrailLeftMs.push_back(-1.0);
                m_hostTrailLineEndMs.push_back(-1.0);
                m_hostLineText = sub;
                if (m_hostTrail.size() > 128) { ++m_trailBase; m_hostTrail.erase(m_hostTrail.begin()); m_hostTrailMs.erase(m_hostTrailMs.begin()); m_hostTrailLeftMs.erase(m_hostTrailLeftMs.begin()); m_hostTrailLineEndMs.erase(m_hostTrailLineEndMs.begin()); }
            } else if (e >= 0 && !m_hostTrail.empty() && m_hostTrail.back() == e) {
                if (m_remoteDialogueMs - m_hostTrailMs.back() < kLineTextSettleMs) m_hostLineText = sub;
                else if (m_hostTrailLineEndMs.back() < 0 && sub != m_hostLineText) m_hostTrailLineEndMs.back() = m_remoteDialogueMs;
            }
        }
    });
    net.RegisterHandler(PacketType::DialogueVote, [this](uint8_t slot, const uint8_t* d, size_t) {   // v0.10.0
        DialogueVotePacket v; memcpy(&v, d, sizeof(v));
        HandleVote(slot, v);
    });
    net.RegisterHandler(PacketType::DialogueChoice, [this](uint8_t, const uint8_t* d, size_t) {
        if (!NetManager::Get().IsClient()) return;
        PendingChoice c{};
        memcpy(&c.pkt, d, sizeof(c.pkt));
        c.recvMs = c.nextTryMs = EngineBridge::NowMs();
        if (m_choices.size() >= 32) m_choices.pop_front();
        m_choices.push_back(c);
        LogDebug("WorldSync: host choice #" + std::to_string(c.pkt.seq) + " received");
    });
}

void WorldSync::Tick() {
    EngineBridge& eb = EngineBridge::Get();
    if (eb.WorldEpoch() != m_epoch) {
        m_epoch = eb.WorldEpoch();
        m_doors.clear();
        m_lastDoorScanMs = -1e9;
        m_streamingHash = 0;
        m_streamStatesHash = 0;   // v0.18.34 (H1)
        m_streamStatesRecvHash = 0;   // v0.18.35 (K3)
        m_streamStateMissing.clear();
        m_localCinematic = false;
        m_streamingLogsThisWorld = 0;
        m_localStreaming.clear();
        m_ownStreamLoadMs.clear();
        m_standLevels.clear();
        m_streamHoldWhy.clear();
        m_streamUnknownLogged.clear();
        m_localChangeMs.clear();
        m_deferWhy.clear();
        m_deferSinceMs = 0;
        m_hostLevelState.clear();
        m_hubPutBack.clear();
        m_holdEndedMs.clear();
        m_fractureSentMs.clear();
        m_fractureCache.clear();
        m_fractureLogs = 0;
        m_placeables.clear();          // v0.18.90
        m_placeScanMs = -1e9;
        m_placeLogs = 0;
        m_placeHudPath.clear();        // v0.21.67
        ReleaseBoundaryHold("new world");
        m_localStreamingBaselined = false;
        m_localStreamLogsThisWorld = 0;
        m_sceneEndMs = 0;                       // v0.18.28 (A1)
    }
    {
        NetManager& net = NetManager::Get();
        const bool connected = net.IsActive() && (net.IsClient() || net.ConnectedClientCount() > 0);
        KeepWorldRunning((connected || m_forceKeepRunning) && GameState::Get().Settings().noPauseInCoop.load());
    }
    if (m_convWatch) LogConversationState();
    if (m_convAutoMs >= 0) ConvAutoTick(EngineBridge::NowMs());   // v0.21.223 (probe)
    MirrorCosmeticsTick();                       // v0.21.15 (A1 hardening)
    // v0.21.2 (S7): the host's conversation we started is over here, or never came within 30 s
    if (m_hostConvResRef != 0 && LocalFullConversation() == nullptr) { m_hostConvResRef = 0; m_hostConvStartMs = 0; }
    if (m_hostConvResRef == 0 && m_hostConvStartMs > 0 && EngineBridge::NowMs() - m_hostConvStartMs > 30000.0) m_hostConvStartMs = 0;
    // v0.21.57 (E.1/S7): a wheel we showed as our own talk turns out to be the host's conversation
    if (m_shownWheelResRef != 0) {
        if (!NetManager::Get().IsClient() || LocalFullConversation() == nullptr) m_shownWheelResRef = 0;
        else if (m_remoteDialogue.active && m_remoteDialogue.conversationResRef == m_shownWheelResRef) {
            COOP_EXPECT_MSG(false, "E.1", "our reply wheel showed in conversation " + std::to_string(m_shownWheelResRef) +
                " as our own talk, but it is the host's (an early wheel)");
            m_shownWheelResRef = 0;
        }
    }
    {
        // v0.18.4 (WORKLIST_2026-10-20d S3.1, the cafeteria at 20:57: clients picked replies on their own wheel and their
        // conversation went its own way): while our game runs a conversation the host is also in, the wheel's mouse and
        // Space don't reach the game (Hooks.cpp); the host picks, the vote box (1-6) stays. The pick itself is an exec
        // function (SelectResponse -> SelectConversationSegment), which never passes ProcessEvent, so it can't be refused there.
        NetManager& net = NetManager::Get();
        const bool mirrored = net.IsClient() && GameState::Get().Settings().dialogueMirror.load() &&
                              (m_remoteDialogue.active || m_hostConvResRef != 0) &&   // v0.21.2 (S7): or one the host's op started here
                              LocalFullConversation() != nullptr;
        if (mirrored != GameState::Get().blockConversationInput.load()) {
            GameState::Get().blockConversationInput.store(mirrored);
            Log(std::string("WorldSync: our reply wheel ") + (mirrored ? "takes no clicks now (the host picks; vote with the vote box's number keys)" : "is ours again"));
        }
    }
    if (!NetManager::Get().IsActive() || !eb.WorldInfo()) return;
    const double now = EngineBridge::NowMs();
    VoteTick(now);                                // v0.10.0 (stage 6): dialogue voting
    PlaceableTick(now);                           // v0.18.90: webs and eggs
    if (NetManager::Get().IsHost()) HostTick(now); else ClientTick(now);
}

// ===========================================================================
// Host
// ===========================================================================
void WorldSync::OnPlayerJoined(uint8_t slot) {
    std::vector<SubLevelEntry> mine;
    CollectStreaming(mine);
    std::string names;
    for (const SubLevelEntry& e : mine)
        if (e.shouldBeLoaded || e.shouldBeVisible)
            names += " " + SafeString(e.packageName) + (e.shouldBeVisible ? "(vis)" : "(load)");
    Log("WorldSync: host streaming on " + EngineBridge::Get().MapName() + " (" + std::to_string(mine.size()) + " levels):" + names);
    SendMapTransition(slot);
    SendStreaming(slot, true);
    SendDoors(slot, true);
    if (m_lastDialogue.active) NetManager::Get().SendToSlot(slot, CH_WORLD, m_lastDialogue, true);
}

void WorldSync::HostTick(double now) {
    EngineBridge& eb = EngineBridge::Get();
    auto& settings = GameState::Get().Settings();
    const bool anyone = NetManager::Get().ConnectedClientCount() > 0;

    // Map transitions into combat missions.
    if (eb.InMission()) {
        if (!SameMap(m_lastAnnouncedMap, eb.MapName())) {
            m_lastAnnouncedMap = eb.MapName();
            m_announcedHere = m_lastAnnouncedMap;      // v0.21.224
            m_announcedHereEpoch = eb.WorldEpoch();
            Log("WorldSync: host entered mission map " + m_lastAnnouncedMap);
            SendMapTransition(kSlotAllClients);
            // v0.4.4: clients join the mission through our save; make one as soon as we may.
            if (anyone) SaveSync::Get().HostRequestSave("mission " + m_lastAnnouncedMap);
        }
    } else {
        m_lastAnnouncedMap.clear();
        // v0.17.0 (P5.1): travel outside missions (galaxy map docking, the Normandy, hubs) is announced too, and the
        // clients load the save the host makes there.
        const std::string& map = eb.MapName();
        const bool real = eb.InGame() && eb.WorldSettled() && !map.empty() && !SameMap(map, "None") && !SameMap(map, "EntryMenu") &&
                          !SameMap(map, "BioP_Char");
        if (real && !SameMap(map, m_lastHostAnyMap)) {
            if (!m_lastHostAnyMap.empty() && anyone) {
                LevelTransitionPacket p{};
                CopyToField(p.mapName, map);
                NetManager::Get().Broadcast(CH_WORLD, p, true);
                Log("WorldSync: host went from " + m_lastHostAnyMap + " to " + map + "; told the clients, saving for them");
                SaveSync::Get().HostRequestSave("travel to " + map);
            }
            m_lastHostAnyMap = map;
        }
    }
    if (eb.InMission()) m_lastHostAnyMap = eb.MapName();

    if (now - m_lastStreamMs > 250.0) {
        m_lastStreamMs = now;
        // v0.7.0: with walkaround bodies each game streams around its own Shepard (ARCHITECTURE §5a). v0.18.15 (L6.3): the
        // state still goes out there; clients only record it, for the levels a host scene needs.
        if (settings.streamingSync.load() && anyone) SendStreaming(kSlotAllClients, false);
    }
    if (now - m_lastDoorPollMs > 250.0) {
        m_lastDoorPollMs = now;
        if (settings.doorSync.load() && anyone && (!WalkBodies::Get().Active() || WalkBodies::Get().MissionWalk())) {   // v0.21.251
            // v0.21.189 (me3-qa 004235: 20 ms, four times a second, on a map without doors): an empty list is tried again every 2 s
            if (now - m_lastDoorScanMs > (m_doors.empty() ? 2000.0 : 10000.0)) ScanDoors();
            static double s_lastFull = 0;
            bool full = now - s_lastFull > 5000.0;     // periodic full refresh heals late loads
            if (full) s_lastFull = now;
            SendDoors(kSlotAllClients, full);
        }
    }
    if (now - m_lastDialogueMs > 200.0) { m_lastDialogueMs = now; PollDialogue(now); }
    if (anyone && settings.dialogueMirror.load()) PollHostReplies();

    bool cine = DetectCinematic();
    if (cine) {
        if (anyone) SendCinematic(now);
    } else if (m_localCinematic && anyone) {
        CutsceneStateSyncPacket off{};
        NetManager::Get().Broadcast(CH_WORLD, off, true);
    }
    m_localCinematic = cine;
}

void WorldSync::SendMapTransition(uint8_t toSlot) {
    EngineBridge& eb = EngineBridge::Get();
    if (!eb.InMission()) return;
    LevelTransitionPacket p{};
    CopyToField(p.mapName, eb.MapName());
    if (toSlot == kSlotAllClients) NetManager::Get().Broadcast(CH_WORLD, p, true);
    else NetManager::Get().SendToSlot(toSlot, CH_WORLD, p, true);
}

void WorldSync::CollectStreaming(std::vector<SubLevelEntry>& out) {
    EngineBridge& eb = EngineBridge::Get();
    auto& levels = Field<TArray<UObject*>>(eb.WorldInfo(), WorldInfo_StreamingLevels);
    if (!levels.Data || levels.Count <= 0) return;
    const int n = std::min(levels.Count, 512);
    for (int i = 0; i < n && static_cast<int>(out.size()) < kMaxSubLevels; ++i) {
        UObject* lvl = levels.Data[i];
        if (!lvl) continue;
        std::string name = eb.FNameToString(Field<FNameRaw>(lvl, LevelStreaming_PackageName));
        if (name.empty() || name == "None") continue;
        const uint32_t flags = Field<uint32_t>(lvl, LevelStreaming_Flags);
        SubLevelEntry e{};
        CopyToField(e.packageName, name);
        e.shouldBeLoaded = (flags & LevelStreaming_bShouldBeLoaded) ? 1 : 0;
        e.shouldBeVisible = (flags & LevelStreaming_bShouldBeVisible) ? 1 : 0;
        out.push_back(e);
    }
}

void WorldSync::SendStreaming(uint8_t toSlot, bool force) {
    // v0.18.6 (WORKLIST_2026-10-21 T1.2): a world still loading here reports its base levels as unloaded (17:31:13, one
    // second after the host loaded Save_0004); nothing goes out until it has settled (the periodic send follows).
    if (!EngineBridge::Get().WorldSettled()) return;
    SendStreamStates(toSlot, force);   // v0.18.34 (H1)
    std::vector<SubLevelEntry> entries;
    CollectStreaming(entries);
    std::vector<uint8_t> buf(sizeof(SubLevelStreamingHeader) + entries.size() * sizeof(SubLevelEntry));
    SubLevelStreamingHeader h{};
    h.count = static_cast<uint8_t>(entries.size());
    CopyToField(h.mapName, EngineBridge::Get().MapName());
    memcpy(buf.data(), &h, sizeof(h));
    if (!entries.empty()) memcpy(buf.data() + sizeof(h), entries.data(), entries.size() * sizeof(SubLevelEntry));

    const uint32_t hash = Crc32(buf.data(), buf.size());
    static double s_lastFull = 0;
    const double now = EngineBridge::NowMs();
    if (!force && hash == m_streamingHash && now - s_lastFull < 3000.0) return;
    if (!force) { m_streamingHash = hash; s_lastFull = now; }
    if (toSlot == kSlotAllClients) NetManager::Get().BroadcastRaw(CH_WORLD, buf.data(), buf.size(), true);
    else NetManager::Get().SendRawToSlot(toSlot, CH_WORLD, buf.data(), buf.size(), true);
}

// v0.18.34 (WORKLIST_2026-10-31 H1: both clients crashed at the Eva chase's MassEffect3.exe+0x8bddd1 in the tick their own
// game streamed BioD_ProMar_530Gondolas/610CoreStation/620Security back in and 700Eva/710Chase out). That set is the default
// state (None) of BioD_ProMar.BioTriggerStream_27; its ChaseStarted state is the chase's levels. The chase's Kismet
// (BioD_ProMar_710Chase EVA_RunFromVault.BioSeqAct_SetStreamingState_*) turns ChaseStarted on, but a client in a mission
// skips its own SetStreamingState ops (v0.18.4, EngineBridgeGame), so a client that fell behind and touched the trigger got
// the pre-chase state, and our put-back of the chase levels in the same tick met the engine's own unload. The host now sends
// its state names; a client sets the same (the field for a name it has, BioWorldInfo.SetStreamingState for a new one: only
// the name list, no streaming, no retouch), so its triggers choose what the host's would.
void WorldSync::SendStreamStates(uint8_t toSlot, bool force) {
    EngineBridge& eb = EngineBridge::Get();
    UObject* wi = eb.WorldInfo();
    if (!wi || !eb.IsA(wi, "BioWorldInfo")) return;
    // v0.18.35 (WORKLIST_2026-10-31c K1): Mars has more than 32 states, and the first 32 (stream_<hench>_00, SS_*) were all
    // the packet held: ChaseStarted, appended by SetStreamingState at the chase, never went out and nothing past the 32
    // changed the hash. Only the names that are on go out now (bit set for each); the client turns off every name not
    // listed, as it already did for a full list. `truncated` = more names on than fit (the client then keeps its own value
    // for unlisted names). The wire format is unchanged.
    WorldStreamStatesPacket p{};
    CopyToField(p.mapName, eb.MapName());
    auto& states = Field<TArray<uint8_t>>(wi, BioWorldInfo_WorldStreamingStates);
    const int n = states.Data ? std::min(states.Count, 256) : 0;
    int total = 0, on = 0;
    std::string onList;
    for (int i = 0; i < n; ++i) {
        const uint8_t* e = states.Data + static_cast<size_t>(i) * WorldStreamingState_Size;
        const std::string name = eb.FNameToString(*reinterpret_cast<const FNameRaw*>(e + WorldStreamingState_Name));
        if (name.empty() || name == "None") continue;
        ++total;
        if (!(*reinterpret_cast<const uint32_t*>(e + WorldStreamingState_Flags) & 1u)) continue;
        ++on;
        onList += " " + name;
        if (p.count >= kMaxWorldStreamStates || name.size() >= kWorldStreamStateName) { p.truncated = 1; continue; }
        CopyToField(p.names[p.count], name);
        p.enabledBits |= 1u << p.count;
        ++p.count;
    }
    // v0.21.166 (E3956-1, me3-qa 003956: the host's world had just settled after a slow load and had no state names yet; the client
    // switched all of its own off in the middle of the shuttle scene, its squad's levels went, and its game crashed 2 s later)
    if (total == 0) return;
    const uint32_t hash = Crc32(reinterpret_cast<const uint8_t*>(&p), sizeof(p));
    const double now = EngineBridge::NowMs();
    if (!force && hash == m_streamStatesHash && now - m_streamStatesFullMs < 3000.0) return;
    if (!force) {
        if (hash != m_streamStatesHash && m_streamStateLogs < 40) {
            ++m_streamStateLogs;
            Log("WorldSync: host streaming states on " + eb.MapName() + " (" + std::to_string(total) + " names, " +
                std::to_string(on) + " on): on:" + (onList.empty() ? std::string(" none") : onList) +
                (p.truncated ? " (more on than fit: sent the first " + std::to_string(p.count) + ")" : ""));
        }
        m_streamStatesHash = hash;
        m_streamStatesFullMs = now;
    }
    if (toSlot == kSlotAllClients) NetManager::Get().Broadcast(CH_WORLD, p, true);
    else NetManager::Get().SendToSlot(toSlot, CH_WORLD, p, true);
}

// v0.21.140 (me2-code's ME2 v0.21.193, 003660: a client standing in a stream trigger kept the atrium after the host's chain
// had set new names): BioSeqAct_SetStreamingState.Activated is SetState then the native RetouchTriggers (ME3 SFXGame.txt
// #18316); our names followed the host's but no trigger picked again until it was touched anew. Called on any live op of
// that class in our world (it takes no parameters and writes nothing to the op).
static std::string RetouchStreamTriggers() {
    EngineBridge& eb = EngineBridge::Get();
    UClass* cls = eb.FindClass("BioSeqAct_SetStreamingState");
    TArray<UObject*>* objs = eb.GObjects();
    if (!cls || !objs || !objs->Data || !eb.WorldInfo()) return "no BioSeqAct_SetStreamingState class or world";
    static UObject* s_op = nullptr;
    static uint64_t s_epoch = 0;
    if (s_epoch != eb.WorldEpoch() || !s_op || !eb.IsLiveObject(s_op) || !eb.IsA(s_op, cls)) {
        s_op = nullptr;
        s_epoch = eb.WorldEpoch();
        ClassScan is(cls);   // v0.21.196 (me3-qa 004257: 59 ms for the host's streaming states, with StateNameFromTriggers)
        for (int32_t i = 0; i < objs->Count && !s_op; ++i) {
            UObject* o = objs->Data[i];
            if (!o || !is.Is(o) || eb.IsPendingKill(o)) continue;
            if (strncmp(eb.Name(o), "Default__", 9) == 0) continue;
            s_op = o;
        }
    }
    if (!s_op) return "no BioSeqAct_SetStreamingState op in this world";
    return eb.Call(s_op, "RetouchTriggers", "BioSeqAct_SetStreamingState", nullptr) ? std::string() : "the RetouchTriggers call failed";
}

void WorldSync::ApplyStreamStates(const WorldStreamStatesPacket& p) {
    EngineBridge& eb = EngineBridge::Get();
    // the same rule as the skipped SetStreamingState ops: in a settled mission with streaming sync on, the host's names win
    // v0.21.177 (E4099-1): also while the host fights on our map and we aren't in it yet (the Citadel DLC's arena: BioP_Global_CitSim is
    // only shown under the name stream_citsim, so our own trigger took it out each time our level sync put it in), and for 10 s after,
    // so the arena's names go off here too
    const SquadManager& squad = SquadManager::Get();
    if (!eb.InMission() && !squad.HostFightsHere() && !squad.HostFightEndedHere(10000.0)) return;
    if (!eb.WorldSettled() || !GameState::Get().Settings().streamingSync.load()) return;
    UObject* wi = eb.WorldInfo();
    if (!wi || !eb.PC() || !eb.IsA(wi, "BioWorldInfo") || !SameMap(SafeString(p.mapName), eb.MapName())) return;
    const int count = std::min<int>(p.count, kMaxWorldStreamStates);
    {   // v0.18.35 (K3): a line for every packet that differs from the last one received
        const uint32_t h = Crc32(reinterpret_cast<const uint8_t*>(&p), sizeof(p));
        if (h != m_streamStatesRecvHash && m_streamStateLogs < 40) {
            ++m_streamStateLogs;
            std::string list;
            for (int k = 0; k < count; ++k) list += " " + SafeString(p.names[k]) + (((p.enabledBits >> k) & 1u) ? "(on)" : "(off)");
            Log("WorldSync: the host's streaming states arrived: " + std::to_string(count) + " names" +
                (p.truncated ? " (truncated)" : "") + ":" + (list.empty() ? std::string(" none on") : list));
        }
        m_streamStatesRecvHash = h;
    }
    // v0.21.166 (E3956-1): a client that loaded faster is ahead in the mission's opening scene; the host turns the same names on some
    // seconds later (003956: LevelTransGlobal, LandingComplete). While our own scene runs, a name the host has never had on in this
    // world stays on here, for 30 s from its first list; the list comes again every 3 s.
    const double nowMs = EngineBridge::NowMs();
    if (m_hostNamedEpoch != eb.WorldEpoch()) { m_hostNamedEpoch = eb.WorldEpoch(); m_hostNamedSinceMs = nowMs; m_hostNamedStates.clear(); }
    for (int k = 0; k < count; ++k) if ((p.enabledBits >> k) & 1u) m_hostNamedStates.insert(SafeString(p.names[k]));
    const bool hostBehind = nowMs - m_hostNamedSinceMs < kHostBehindMs && (LocalConversationRunning() || CutsceneWatch::LocalSceneRunning());
    std::string kept;
    std::string changes;
    bool changed = false;   // v0.21.140: a name really changed here (not only "no such name" notes)
    std::vector<bool> seen(static_cast<size_t>(count), false);
    auto& states = Field<TArray<uint8_t>>(wi, BioWorldInfo_WorldStreamingStates);
    const int n = states.Data ? std::min(states.Count, 256) : 0;
    for (int i = 0; i < n; ++i) {
        uint8_t* e = states.Data + static_cast<size_t>(i) * WorldStreamingState_Size;
        const std::string name = eb.FNameToString(*reinterpret_cast<const FNameRaw*>(e + WorldStreamingState_Name));
        if (name.empty() || name == "None") continue;
        int host = -1;
        for (int k = 0; k < count && host < 0; ++k) if (SafeString(p.names[k]) == name) host = k;
        uint32_t& flags = *reinterpret_cast<uint32_t*>(e + WorldStreamingState_Flags);
        const bool ours = (flags & 1u) != 0;
        if (host >= 0) seen[static_cast<size_t>(host)] = true;
        const bool want = host >= 0 ? ((p.enabledBits >> host) & 1u) != 0 : (p.truncated ? ours : false);
        if (want == ours) continue;
        if (!want && hostBehind && !m_hostNamedStates.count(name)) { kept += " " + name; continue; }   // v0.21.166
        flags = want ? (flags | 1u) : (flags & ~1u);
        changes += " " + name + (want ? "(on)" : "(off)");
        changed = true;
    }
    for (int k = 0; k < count; ++k) {
        if (seen[static_cast<size_t>(k)] || !((p.enabledBits >> k) & 1u)) continue;
        FNameRaw fn{};
        const std::string name = SafeString(p.names[k]);
        if (m_streamStateMissing.count(name)) continue;   // already logged for this world
        std::string from;
        if (!eb.FindName(name.c_str(), fn)) {
            // v0.18.35 (K2, 000478: `ChaseStarted(no such name here)` on Mars, though BioP_ProMar's name table has it): take
            // the FName from a stream trigger of ours whose state has that name; a name no trigger uses changes nothing here
            if (!StateNameFromTriggers(name, fn, from)) {
                m_streamStateMissing.insert(name);
                changes += " " + name + "(no such name here; no stream trigger of ours uses it)";
                continue;
            }
        }
        Parms::SetStreamingState s{ fn, 1u };
        const bool ok = eb.Call(wi, "SetStreamingState", "BioWorldInfo", &s);
        if (ok) changed = true;
        changes += " " + name + (ok ? "(added, on" : "(SetStreamingState FAILED") +
                   (from.empty() ? std::string(")") : "; FindName missed it, the name from " + from + ")");
    }
    if (!kept.empty() && m_streamStateLogs < 40) {
        ++m_streamStateLogs;
        Log("WorldSync: our streaming states stay on although the host's list lacks them (our opening scene runs, the host is behind):" + kept);
    }
    // v0.21.140: as the host's op does after its name change, the triggers we stand in pick again now
    const std::string retouch = changed ? RetouchStreamTriggers() : std::string();
    if (!changes.empty() && m_streamStateLogs < 40) {
        ++m_streamStateLogs;
        Log("WorldSync: our streaming states set as the host's (our stream triggers now pick its states):" + changes +
            (!changed ? std::string() : retouch.empty() ? std::string("; triggers retouched") : "; no retouch: " + retouch));
    }
}

// v0.18.35 (WORKLIST_2026-10-31c K2): the FName of a state name as our own BioTriggerStreams hold it (case-insensitive,
// as UE3 compares names). Only actors of our world, not class defaults.
bool WorldSync::StateNameFromTriggers(const std::string& name, FNameRaw& out, std::string& from) {
    EngineBridge& eb = EngineBridge::Get();
    UClass* cls = eb.FindClass("BioTriggerStream");
    TArray<UObject*>* objs = eb.GObjects();
    if (!cls || !objs) return false;
    ClassScan is(cls);   // v0.21.196
    for (int32_t i = 0; i < objs->Count; ++i) {
        UObject* o = objs->Data[i];
        if (!o || !is.Is(o) || eb.IsPendingKill(o)) continue;
        if (Field<UObject*>(o, Actor_WorldInfo) != eb.WorldInfo()) continue;
        if (strncmp(eb.Name(o), "Default__", 9) == 0) continue;
        auto& st = Field<TArray<uint8_t>>(o, BioTriggerStream_StreamingStates);
        if (!st.Data || st.Count <= 0 || st.Count > 64) continue;
        for (int s = 0; s < st.Count; ++s) {
            const FNameRaw fn = *reinterpret_cast<const FNameRaw*>(st.Data + static_cast<size_t>(s) * BioStreamingState_Size +
                                                                  BioStreamingState_StateName);
            if (_stricmp(eb.FNameToString(fn).c_str(), name.c_str()) != 0) continue;
            out = fn;
            from = eb.FullPath(o, 3);
            return true;
        }
    }
    return false;
}

void WorldSync::ScanDoors() {
    EngineBridge& eb = EngineBridge::Get();
    m_lastDoorScanMs = EngineBridge::NowMs();
    UClass* doorClass = eb.FindClass("SFXDoor");
    if (!doorClass) return;
    std::unordered_map<UObject*, uint8_t> previous;
    for (auto& d : m_doors) previous[d.door] = d.lastState;
    m_doors.clear();
    TArray<UObject*>* objs = eb.GObjects();
    if (!objs) return;
    ClassScan is(doorClass);
    for (int32_t i = 0; i < objs->Count; ++i) {
        UObject* o = objs->Data[i];
        if (!o || !is.Is(o) || eb.IsPendingKill(o)) continue;
        if (Field<UObject*>(o, Actor_WorldInfo) != eb.WorldInfo()) continue;   // archetypes / other worlds
        if (strncmp(eb.Name(o), "Default__", 9) == 0) continue;
        DoorRef ref{ o, Fnv1a32(eb.FullPath(o).c_str()), 0xFF };
        auto it = previous.find(o);
        if (it != previous.end()) ref.lastState = it->second;
        m_doors.push_back(ref);
    }
    LogDebug("WorldSync: tracking " + std::to_string(m_doors.size()) + " doors");
}

// v0.18.0 (four client crash dumps, 2026-10-18 session): doors of a level that streamed out are freed, but the list was
// rescanned only every 10 s and the host's 5 s door refresh called SetDoorState on them. Forget them first.
bool WorldSync::DropDeadDoors() {
    EngineBridge& eb = EngineBridge::Get();
    const size_t before = m_doors.size();
    m_doors.erase(std::remove_if(m_doors.begin(), m_doors.end(),
                                 [&](const DoorRef& d) { return !eb.IsLiveObject(d.door) || eb.IsPendingKill(d.door); }),
                  m_doors.end());
    if (m_doors.size() == before) return false;
    LogDebug("WorldSync: forgot " + std::to_string(before - m_doors.size()) + " doors that left the world");
    return true;
}

void WorldSync::SendDoors(uint8_t toSlot, bool full) {
    if (DropDeadDoors()) ScanDoors();
    std::vector<DoorStateEntry> changes;
    for (auto& d : m_doors) {
        const uint8_t st = Field<uint8_t>(d.door, Door_CurrentDoorState);
        if (full || st != d.lastState) changes.push_back({ d.id, st });
        if (toSlot == kSlotAllClients) d.lastState = st;
    }
    for (size_t off = 0; off < changes.size(); off += kMaxDoorsPerPacket) {
        size_t n = std::min<size_t>(kMaxDoorsPerPacket, changes.size() - off);
        std::vector<uint8_t> buf(sizeof(DoorStateHeader) + n * sizeof(DoorStateEntry));
        DoorStateHeader h{};
        h.count = static_cast<uint8_t>(n);
        memcpy(buf.data(), &h, sizeof(h));
        memcpy(buf.data() + sizeof(h), changes.data() + off, n * sizeof(DoorStateEntry));
        if (toSlot == kSlotAllClients) NetManager::Get().BroadcastRaw(CH_WORLD, buf.data(), buf.size(), true);
        else NetManager::Get().SendRawToSlot(toSlot, CH_WORLD, buf.data(), buf.size(), true);
    }
}

bool WorldSync::DetectCinematic() {
    EngineBridge& eb = EngineBridge::Get();
    UObject* pc = eb.PC();
    if (!pc) return false;
    if (Field<uint32_t>(pc, PC_Flags77C) & PC_bCinematicMode) return true;
    if (m_lastDialogue.active) return true;
    AActor* vt = Field<AActor*>(pc, PC_ViewTarget);
    if (vt && vt != pc && vt != eb.PlayerPawn()) {
        const char* cls = eb.Name(eb.ClassOf(vt));
        if (strstr(cls, "Camera") || strstr(cls, "Matinee") || strstr(cls, "Interp")) return true;
    }
    return false;
}

void WorldSync::ApplyHostHelmetOption(bool hide) {
    EngineBridge& eb = EngineBridge::Get();
    UObject* pc = eb.PC();
    UObject* pri = pc && eb.IsLiveObject(pc) ? Field<UObject*>(pc, Controller_PlayerReplicationInfo) : nullptr;
    if (!pri || !eb.IsA(pri, "SFXPRI_NativeBase")) return;
    uint32_t& flags = Field<uint32_t>(pri, SFXPRI_Flags34C);
    const bool mine = (flags & SFXPRI_bHideCinematicHelmetPreference) != 0;
    if (mine != hide) {
        if (hide) flags |= SFXPRI_bHideCinematicHelmetPreference; else flags &= ~SFXPRI_bHideCinematicHelmetPreference;
        if (m_helmetLogs++ < 10)
            Log(std::string("WorldSync: the host's 'hide helmet in cinematics' is ") + (hide ? "on" : "off") +
                "; ours follows it (the game applies it at each cinematic's start)");
    }
    // A cinematic that started here before the host's option came: the helmet of our copy of the host's Shepard goes off now.
    // (Showing it again isn't done mid-scene: a scene without helmet support forces it off the same way.)
    if (!hide || eb.CurrentGameMode() != 8) { if (eb.CurrentGameMode() != 8) m_helmetForcedOn = nullptr; return; }
    APawn* shep = SquadManager::Get().LocalShepard();
    if (!shep || !eb.IsLiveObject(shep) || !eb.IsA(shep, "SFXPawn_PlayerParty") || shep == m_helmetForcedOn) return;
    const uint8_t st = *(reinterpret_cast<const uint8_t*>(shep) + PlayerParty_ForcedHelmetState + HelmetController_Cinematic);
    if (st != HelmetState_Default) return;
    Parms::ForceSquadHelmet f{ HelmetController_Cinematic, HelmetState_ForcedOff };
    const bool ok = eb.Call(shep, "ForceSquadHelmet", "SFXPawn_PlayerParty", &f);
    m_helmetForcedOn = shep;
    if (m_helmetLogs++ < 10) Log(std::string("WorldSync: the host hides its helmet in cinematics: our copy of its Shepard's helmet off for this scene: ") + (ok ? "OK" : "FAILED"));
}

void WorldSync::SendCinematic(double now) {
    if (now - m_lastCineMs < 50.0) return;      // 20 Hz
    m_lastCineMs = now;
    FVector loc; FRotator rot; float fov = 70.0f;
    if (!EngineBridge::Get().GetCameraPOV(loc, rot, fov)) return;
    CutsceneStateSyncPacket p{};
    p.inCinematic = 1 | (BlackScreenUp() ? kCinematicHostBlackScreen : 0);   // v0.18.18 (N3)
    {                                                // v0.21.19 (protocol 459): our "hide helmet in cinematics" option
        EngineBridge& eb = EngineBridge::Get();
        UObject* pc = eb.PC();
        UObject* pri = pc && eb.IsLiveObject(pc) ? Field<UObject*>(pc, Controller_PlayerReplicationInfo) : nullptr;
        if (pri && eb.IsA(pri, "SFXPRI_NativeBase") && (Field<uint32_t>(pri, SFXPRI_Flags34C) & SFXPRI_bHideCinematicHelmetPreference))
            p.inCinematic |= kCinematicHostHideHelmet;
        // v0.21.158 (protocol 462, E3910-1): while a movie track covers the screen the view target is our own pawn
        UObject* cam = pc && eb.IsLiveObject(pc) ? Field<UObject*>(pc, PC_PlayerCamera) : nullptr;
        UObject* vt = cam && eb.IsLiveObject(cam) ? Field<UObject*>(cam, Camera_ViewTargetActor) : nullptr;
        if (vt && (vt == pc || vt == reinterpret_cast<UObject*>(eb.PlayerPawn()))) p.inCinematic |= kCinematicHostNoSceneCam;
    }
    p.camX = loc.X; p.camY = loc.Y; p.camZ = loc.Z;
    p.pitch = rot.Pitch; p.yaw = rot.Yaw; p.roll = rot.Roll;
    p.fov = fov;
    NetManager::Get().Broadcast(CH_WORLD, p, false);
}

void WorldSync::ResolveTlk(int32_t strRef, std::string& out) {
    out.clear();
    if (strRef <= 0) return;
    auto it = m_tlkCache.find(strRef);
    if (it != m_tlkCache.end()) { out = it->second; return; }
    EngineBridge& eb = EngineBridge::Get();
    UObject* game = Field<UObject*>(eb.WorldInfo(), WorldInfo_Game);
    if (game && eb.IsA(game, "SFXGame")) {
        Parms::GetSimpleString p{ strRef, 0, { nullptr, 0, 0 } };
        if (eb.Call(game, "GetSimpleString", "SFXGame", &p)) out = EngineBridge::FStringToUtf8(p.ReturnValue);
    }
    if (m_tlkCache.size() > 4096) m_tlkCache.clear();
    m_tlkCache[strRef] = out;   // engine string is intentionally not freed; caching bounds the leak
}

void WorldSync::PollDialogue(double now) {
    (void)now;
    EngineBridge& eb = EngineBridge::Get();
    DialogueStatePacket p{};
    if (GameState::Get().Settings().dialogueVoting.load())   // protocol 424: clients vote when the host votes
        p.voteSeconds = static_cast<uint8_t>(std::max(1, std::min(GameState::Get().Settings().voteSeconds.load(), 60)));
    UObject* wi = eb.WorldInfo();
    if (GameState::Get().Settings().dialogueMirror.load() && wi && eb.IsA(wi, "BioWorldInfo")) {
        UObject* mgr = Field<UObject*>(wi, BioWorldInfo_ConversationManager);
        if (mgr) {
            auto& active = Field<TArray<UObject*>>(mgr, ConvManager_ActiveConversations);
            for (int i = 0; active.Data && i < active.Count && i < 16; ++i) {
                UObject* ctrl = active.Data[i];
                if (!ctrl) continue;
                const uint32_t flags = Field<uint32_t>(ctrl, ConvController_Flags358);
                if (flags & (ConvController_bCurrentlyAmbient | ConvController_bConversationEnded)) continue;
                UObject* conv = Field<UObject*>(ctrl, ConvController_ConvData);
                p.active = 1;
                p.conversationResRef = conv ? Field<int32_t>(conv, Conversation_ResRefID) : 0;
                p.currentEntry = Field<int32_t>(ctrl, ConvController_CurrentEntry);
                CopyToField(p.subtitle, EngineBridge::FStringToUtf8(Field<FStringRaw>(ctrl, ConvController_SubTitle)));
                if (conv && p.currentEntry >= 0) {
                    auto& entries = Field<TArray<uint8_t>>(conv, Conversation_EntryList);
                    if (entries.Data && p.currentEntry < entries.Count) {
                        uint8_t* node = entries.Data + static_cast<size_t>(p.currentEntry) * EntryNode_Stride;
                        auto& replies = Field<TArray<uint8_t>>(node, EntryNode_ReplyListNew);
                        // v0.18.70 (protocol 450): up to 16 replies (it was 6: a wheel reply at list position 6+, such as
                        // Aria's investigate options, never reached clients)
                        for (int r = 0; replies.Data && r < replies.Count && r < kMaxDialogueReplies; ++r) {
                            uint8_t* det = replies.Data + static_cast<size_t>(r) * ReplyDetails_Stride;
                            std::string text = EngineBridge::FStringToUtf8(Field<FStringRaw>(det, ReplyDetails_sParaphrase));
                            if (text.empty()) ResolveTlk(Field<int32_t>(det, ReplyDetails_srParaphrase), text);
                            CopyToField(p.replies[p.numReplies], text.empty() ? "..." : text);
                            ++p.numReplies;
                        }
                    }
                }
                break;
            }
        }
    }
    // v0.15.0 (3-player session fix 8: Player 3 voted on replies of its own wheel after the host's vote had closed):
    // say whether the host's vote is open, how long for, and which of the replies are on the host's wheel.
    if (p.active && p.numReplies >= 2 && VotingOn() && m_voteEntry >= 0 && !m_voteDone &&
        p.conversationResRef == m_voteResRef && p.currentEntry == m_voteEntry) {
        m_voteInvestigate = -1;
        m_voteReturn = -1;
        if (UObject* ctrl = LocalFullConversation()) {
            uint16_t shown = 0;
            int invPos = -1, retPos = -1;
            // v0.21.49 (V2119-2, 002130: Liara's Investigate wheel showed 2 entries, but the client's box listed all 5 available
            // replies): the vote opens in the tick the wheel's entry comes up, before UpdateConversationOptions has filled the
            // wheel's slots for it, and the first list sent fell back to every available reply. Wait up to 1 s for the slots.
            const bool slots = HostWheelSlots(ctrl, shown, invPos, &retPos);
            const bool waitSlots = !slots && EngineBridge::NowMs() - m_voteStartMs < 1000.0;
            if (slots) {
                // v0.21.19 (DECISIONS 4f541bed): the replies the host's wheel shows, plus its Investigate entry as one more line
                for (int i = 0; i < p.numReplies; ++i) if (shown & (1u << i)) p.voteMask |= static_cast<uint16_t>(1u << i);
                if (invPos >= 0 && p.numReplies < kMaxDialogueReplies) {
                    std::string label;
                    if (m_convHandler) ResolveTlk(Field<int32_t>(m_convHandler, ConvHandler_srTextInvestigate), label);
                    m_voteInvestigate = p.numReplies;
                    CopyToField(p.replies[p.numReplies], label.empty() ? std::string("Investigate") : label);
                    p.voteMask |= static_cast<uint16_t>(1u << p.numReplies);
                    ++p.numReplies;
                }
                // v0.21.53 (DECISIONS 088492eb, 9 Dec: "the sub-menu should allow for a return vote"): the sub-menu's Return, one more line
                if (retPos >= 0 && p.numReplies < kMaxDialogueReplies) {
                    // v0.21.220: never at Investigate's position (left empty and out of the mask), so a late vote for one can't be the other
                    if (invPos < 0 && p.numReplies + 1 < kMaxDialogueReplies) ++p.numReplies;
                    std::string label;
                    if (m_convHandler) ResolveTlk(Field<int32_t>(m_convHandler, ConvHandler_srTextReturn), label);
                    m_voteReturn = p.numReplies;
                    CopyToField(p.replies[p.numReplies], label.empty() ? std::string("Return") : label);
                    p.voteMask |= static_cast<uint16_t>(1u << p.numReplies);
                    ++p.numReplies;
                }
            } else if (!waitSlots) {
                auto& avail = Field<TArray<int32_t>>(ctrl, ConvController_CurrentReplyIndices);
                for (int k = 0; avail.Data && k < avail.Count && k < 16; ++k)
                    if (avail.Data[k] >= 0 && avail.Data[k] < p.numReplies) p.voteMask |= static_cast<uint16_t>(1u << avail.Data[k]);
            }
            // v0.21.56 (002183, n05: the Primarch's radio talk inside the norkro_pre_mission2 matinee): the fallback list goes out
            // after 1 s so clients can vote, but the slots are still checked every tick; when they match later the list narrows to
            // the wheel's, logged once. The V2119-2 check fails only for a vote that ends with the slots never matched.
            const bool newList = m_voteListLoggedResRef != m_voteResRef || m_voteListLoggedEntry != m_voteEntry || m_voteListLoggedStartMs != m_voteStartMs;
            if (!waitSlots && (newList || (slots && m_voteListFellBack))) {
                const bool late = !newList;
                m_voteListLoggedResRef = m_voteResRef;
                m_voteListLoggedEntry = m_voteEntry;
                m_voteListLoggedStartMs = m_voteStartMs;
                m_voteListFellBack = !slots;
                int n = 0;
                for (int i = 0; i < p.numReplies; ++i) if (p.voteMask & (1u << i)) ++n;
                Log("WorldSync: vote list for conversation " + std::to_string(m_voteResRef) + " entry " + std::to_string(m_voteEntry) + ": " +
                    (late ? "now " : "") + std::to_string(n) + " lines, " +
                    (slots ? std::string("as the wheel shows them") + (invPos >= 0 ? " (with Investigate)" : "") + (retPos >= 0 ? " (with Return)" : "") +
                                 (late ? " (its slots came late)" : "")
                           : std::string("every available reply (the wheel's slots don't match this entry yet; checked on)")) +
                    ", " + std::to_string(static_cast<int>(EngineBridge::NowMs() - m_voteStartMs)) + " ms after the vote opened");
            }
        }
        p.voteOpen = p.voteMask ? 1 : 0;
        const double left = GameState::Get().Settings().voteSeconds.load() - (EngineBridge::NowMs() - m_voteStartMs) / 1000.0;
        p.voteSecondsLeft = static_cast<uint8_t>(std::max(0.0, std::min(255.0, std::ceil(left))));
        if (left <= 0.0 && m_voteGraceMs >= 0)   // v0.21.218: the others' last seconds; 0 = open without a clock (nobody has voted)
            p.voteSecondsLeft = static_cast<uint8_t>(std::max(1.0, std::ceil((kVoteGraceMs - (EngineBridge::NowMs() - m_voteGraceMs)) / 1000.0)));
    }
    if (memcmp(&p, &m_lastDialogue, sizeof(p)) != 0) {
        m_lastDialogue = p;
        if (NetManager::Get().ConnectedClientCount() > 0) NetManager::Get().Broadcast(CH_WORLD, p, true);
    }
}

// ===========================================================================
// Client
// ===========================================================================
bool WorldSync::HostAnnouncedMap(const std::string& map) const {
    if (!m_lastAnnouncedMap.empty() && SameMap(m_lastAnnouncedMap, map)) return true;
    // v0.21.224 (E4469-1): Shepard can turn into a NonCombat pawn in the same world (Earth's intro), which clears the line above
    return !m_announcedHere.empty() && m_announcedHereEpoch == EngineBridge::Get().WorldEpoch() && SameMap(m_announcedHere, map);
}

void WorldSync::OnHostMapAnnounced(const std::string& map) {
    m_hostMap = map;
    FollowHostMap(map);
}

void WorldSync::FollowHostMap(const std::string& map) {
    EngineBridge& eb = EngineBridge::Get();
    if (SameMap(eb.MapName(), map)) return;
    if (!EngineBridge::IsCombatMissionMap(map)) {
        // v0.17.0 (P5.1): the host travelled outside a mission; its save from there brings us along.
        if (SameMap(map, "EntryMenu") || SameMap(map, "BioP_Char") || !GameState::Get().Settings().autoFollowMap.load()) return;
        Log("WorldSync: the host went to " + map + "; waiting for its save there");
        SaveSync::Get().AwaitHostSave("the host went to " + map);
        return;
    }
    // v0.14.0 (stage 9 F3): we are on our way in through the mission intro (chapter save, squad screen).
    if (MissionIntro::Get().ClientIntroBusy()) {
        Log("WorldSync: host started " + map + "; we follow through the mission intro (not the main menu)");
        return;
    }
    if (!GameState::Get().Settings().autoFollowMap.load()) {
        GameState::Get().SetStatus("Host is in " + map + ". Load the host's save from inside that mission to join.");
        return;
    }
    // v0.21.188 (E4229-2): the host came here by a load we follow already; its save for the mission would only load us a second time
    if (SaveSync::Get().TakeHostLoadUnderWay()) {
        Log("WorldSync: host started " + map + " by loading a save; we load the same save, no other one is waited for");
        return;
    }
    // v0.4.3: follow through the host's save, never `open <map>`. Stage 3 run 1: `open` gave the
    // client a default Shepard (Soldier), the squad-selection flow, no plot state and every
    // squadmate parked off-map, so the client possessed a parked Garrus in the void.
    m_awaitingMissionSave = map;
    Log("WorldSync: host started " + map + "; waiting in the main menu for the host's save there");
    SaveSync::Get().LeaveForMenu("Host started a mission.", false);   // v0.17.0: once the world is idle
    GameState::Get().SetStatus("Host started " + map + ". Wait here: the host's game saves as soon as it can (after "
                               "its opening cutscene); that save downloads and loads by itself.");
}

UObject* WorldSync::LocalFullConversation() {
    EngineBridge& eb = EngineBridge::Get();
    UObject* wi = eb.WorldInfo();
    if (!wi || !eb.IsA(wi, "BioWorldInfo")) return nullptr;
    UObject* mgr = Field<UObject*>(wi, BioWorldInfo_ConversationManager);
    if (!mgr) return nullptr;
    auto& active = Field<TArray<UObject*>>(mgr, ConvManager_ActiveConversations);
    for (int i = 0; active.Data && i < active.Count && i < 16; ++i) {
        UObject* ctrl = active.Data[i];
        if (!ctrl) continue;
        const uint32_t flags = Field<uint32_t>(ctrl, ConvController_Flags358);
        if (flags & (ConvController_bCurrentlyAmbient | ConvController_bConversationEnded)) continue;
        return ctrl;
    }
    return nullptr;
}

UObject* WorldSync::LocalConversationData() {
    UObject* ctrl = LocalFullConversation();
    return ctrl ? Field<UObject*>(ctrl, ConvController_ConvData) : nullptr;
}

static int32_t ConversationResRef(UObject* ctrl) {
    UObject* conv = ctrl ? Field<UObject*>(ctrl, ConvController_ConvData) : nullptr;
    return conv ? Field<int32_t>(conv, Conversation_ResRefID) : 0;
}

// v0.21.274 (N5; ME1's v0.21.414): our copy goes the host's way line by line, so each new line of ours is looked for after the last place it had. A
// line the host hasn't played (yet) leaves the place open, and nothing waits for a copy whose place isn't known
bool WorldSync::TalkCopyRuns() {
    UObject* ctrl = NetManager::Get().IsClient() && m_remoteDialogue.active && !m_hostTrail.empty() ? LocalFullConversation() : nullptr;
    if (!ctrl || ConversationResRef(ctrl) != m_trailResRef) { m_copyCtrl = nullptr; return false; }
    if (ctrl != m_copyCtrl || m_copyAt < m_trailBase - 1) { m_copyCtrl = ctrl; m_copyAt = m_trailBase - 1; m_copyEntry = -1; m_copyFound = false; }
    const int32_t entry = Field<int32_t>(ctrl, ConvController_CurrentEntry);
    if (entry < 0) return true;
    if (entry != m_copyEntry) { m_copyEntry = entry; m_copyFound = false; }
    if (!m_copyFound)
        for (size_t i = static_cast<size_t>(m_copyAt + 1 - m_trailBase); i < m_hostTrail.size(); ++i)
            if (m_hostTrail[i] == entry) { m_copyAt = m_trailBase + static_cast<int64_t>(i); m_copyFound = true; break; }
    return true;
}

// v0.4.5. Stage 3 run 4: the client's copy of a mirrored conversation sat on its reply wheel
// (v0.4.4 derived the host's choice from m_nSelectedReply, which never matched). Now the host
// reports its wheel input as it happens, and the client answers its own wheel with it.
bool WorldSync::OnLocalConversationInput(UObject* handler, bool interrupt, void* parms) {
    NetManager& net = NetManager::Get();
    if (!handler || !parms) return true;
    UObject* ctrl = LocalFullConversation();
    const int32_t resRef = ConversationResRef(ctrl);
    const int32_t entry = ctrl ? Field<int32_t>(ctrl, ConvController_CurrentEntry) : -1;
    if (m_convWatch) {
        char line[200];
        if (interrupt) {
            snprintf(line, sizeof(line), "WorldSync: wheel input: %s interrupt (conversation %d entry %d)",
                     static_cast<const Parms::SelectInterrupt*>(parms)->bParagon ? "paragon" : "renegade", resRef, entry);
        } else {
            const int32_t slot = static_cast<const Parms::SelectEntry*>(parms)->nEntry;
            const int32_t reply = (slot >= 0 && slot < ConvHandler_SlotCount)
                ? Field<int32_t>(handler, ConvHandler_SlotsUsed + static_cast<size_t>(slot) * sizeof(int32_t)) : -99;
            snprintf(line, sizeof(line), "WorldSync: wheel input: slot %d -> reply %d (conversation %d entry %d)",
                     slot, reply, resRef, entry);
        }
        Log(line);
    }
    if (!net.IsActive() || !ctrl) return true;

    if (net.IsHost()) {
        // v0.4.6: the host's choice is detected from the conversation itself (PollHostReplies);
        // stage 3 run 5 showed this wheel event is not how PC input reaches the conversation.
        if (!m_loggedHostWheelInput) {
            m_loggedHostWheelInput = true;
            Log(std::string("WorldSync: host wheel input seen (") + (interrupt ? "interrupt" : "SelectEntry") + ")");
        }
        return true;
    }

    // Client: in a conversation the host is also in, the host picks.
    if (!GameState::Get().Settings().dialogueMirror.load() || !m_remoteDialogue.active ||
        m_remoteDialogue.conversationResRef != resRef)
        return true;
    const double now = EngineBridge::NowMs();
    if (now - m_lastBlockedNoticeMs > 3000.0) {
        m_lastBlockedNoticeMs = now;
        GameState::Get().SetStatus("The host picks the replies in shared conversations.");
        Log(std::string("WorldSync: ignored our own ") + (interrupt ? "interrupt" : "wheel pick") +
            " in conversation " + std::to_string(resRef) + " (the host picks)");
    }
    return false;
}

// v0.6.0 (roadmap stage 1 item 5): the client sees the conversation, subtitles and camera, but not a
// wheel it can't use. Native code fills the wheel through the UpdateConversationOptions event (which
// ends in AS_SetConversationOptions); right after it we call the movie's own HideWheel. The
// conversation itself is untouched, so ApplyDialogueChoices (QueueReply / SkipNode) still drives it.
void WorldSync::OnConversationOptionsUpdated(UObject* handler) {
    NetManager& net = NetManager::Get();
    m_convHandler = handler;                           // v0.21.19: the host's vote list follows what its wheel shows
    UObject* ctrl = LocalFullConversation();
    const int32_t resRef = ConversationResRef(ctrl);
    m_convHandlerResRef = resRef;                      // the wheel's slots belong to this conversation entry
    m_convHandlerEntry = ctrl ? Field<int32_t>(ctrl, ConvController_CurrentEntry) : -1;
    // v0.18.6 (WORKLIST_2026-10-21 T8.1, Z9: "the reply wheel showed up when an earlier conversation started in the middle
    // for the client"): in a mission every conversation on a client is the host's, whether or not its state has arrived
    // yet; the wheel stays hidden (the vote box takes 1-6). Hubs keep the old rule (a player's own talks there are its own).
    const bool inMission = EngineBridge::Get().InMission();
    // v0.21.2 (WORKLIST_2026-11-10 S7, 9 Nov 21:14: a Citadel conversation the host's op started here 368 ms after the host reached
    // its wheel first, before the host's dialogue state named it): a conversation started by the host's conversation op is the host's
    if (net.IsClient() && resRef != 0 && m_hostConvResRef == 0 && m_hostConvStartMs > 0 && EngineBridge::NowMs() - m_hostConvStartMs < 30000.0) {
        m_hostConvResRef = resRef;
        Log("WorldSync: conversation " + std::to_string(resRef) + " started here by the host's conversation op: the host picks its replies");
    }
    const bool hostStarted = resRef != 0 && resRef == m_hostConvResRef;
    const bool hostPicks = net.IsClient() && GameState::Get().Settings().hideClientWheel.load() &&
                           GameState::Get().Settings().dialogueMirror.load() &&
                           (inMission || hostStarted || (m_remoteDialogue.active && m_remoteDialogue.conversationResRef == resRef));
    const bool probe = m_probeHideWheel && !net.IsActive();
    // v0.21.57 (me3-qa, row E.1/S7 from the nightlies): a client's wheel we leave shown is logged once per conversation; if the
    // host's dialogue state then names that conversation, the wheel was the host's after all (ClientWheelCheck)
    if (!hostPicks && !probe && net.IsClient() && resRef != 0 && m_shownWheelLoggedFor != resRef) {
        m_shownWheelLoggedFor = resRef;
        m_shownWheelResRef = resRef;
        Log("WorldSync: our reply wheel shows in conversation " + std::to_string(resRef) + " (our own talk; the host's dialogue state names " +
            (m_remoteDialogue.active ? "conversation " + std::to_string(m_remoteDialogue.conversationResRef) : std::string("none")) + ")");
    }
    if (!hostPicks && !probe) return;
    Parms::NoParms p{};
    const bool ok = EngineBridge::Get().Call(handler, "AS_HideWheel", "BioSFHandler_Conversation", &p);
    if (m_hiddenWheelLoggedFor != resRef) {
        m_hiddenWheelLoggedFor = resRef;
        Log(std::string("WorldSync: hid our reply wheel in conversation ") + std::to_string(resRef) +
            (probe ? " (probe)" : " (the host picks)") + (ok ? "" : " - AS_HideWheel call FAILED"));
    }
}

// Reply list of an entry node (FBioDialogEntryNode.ReplyListNew); null if out of range.
static TArray<uint8_t>* EntryReplies(UObject* ctrl, int32_t entry) {
    UObject* conv = ctrl ? Field<UObject*>(ctrl, ConvController_ConvData) : nullptr;
    if (!conv || entry < 0) return nullptr;
    auto& entries = Field<TArray<uint8_t>>(conv, Conversation_EntryList);
    if (!entries.Data || entry >= entries.Count) return nullptr;
    uint8_t* node = entries.Data + static_cast<size_t>(entry) * EntryNode_Stride;
    return &Field<TArray<uint8_t>>(node, EntryNode_ReplyListNew);
}

static int32_t ReplyNodeOf(TArray<uint8_t>* list, int32_t i) {
    if (!list || !list->Data || i < 0 || i >= list->Count) return -1;
    return Field<int32_t>(list->Data + static_cast<size_t>(i) * ReplyDetails_Stride, ReplyDetails_nIndex);
}

int32_t WorldSync::LocalConversationResRef() {
    UObject* ctrl = LocalFullConversation();
    return ctrl ? ConversationResRef(ctrl) : 0;
}

// v0.18.17 (WORKLIST_2026-10-25b M2, 000290: a QueueReply at an NPC line, `replies [-1]`, crashed the game 1 s later at
// MassEffect3.exe+0xa27915): a reply can be queued only while a wheel is up: the controller's available list holds at least
// one reply index (>= 0) and no reply is selected yet (m_nSelectedReply -1; it holds the pick while that reply plays).
// `real` counts the indices >= 0. Every QueueReply of ours (convreply, the vote, the clients' host choices) checks this.
static bool WheelOpen(UObject* ctrl, int* real = nullptr) {
    if (real) *real = 0;
    if (!ctrl) return false;
    auto& avail = Field<TArray<int32_t>>(ctrl, ConvController_CurrentReplyIndices);
    int n = 0;
    for (int k = 0; avail.Data && k < avail.Count && k < 16; ++k) if (avail.Data[k] >= 0) ++n;
    if (real) *real = n;
    return n > 0 && Field<int32_t>(ctrl, ConvController_SelectedReply) == -1;
}

// v0.4.6. Stage 3 run 5: the host's wheel picks never came through BioSFHandler_Conversation.SelectEntry,
// so nothing was sent. Whatever the input path, a chosen reply starts playing: m_nCurrentReply
// becomes that reply's node index. The host sends (entry that showed the wheel, reply node).
void WorldSync::PollHostReplies() {
    UObject* ctrl = LocalFullConversation();
    if (!ctrl) { m_hostWheelEntry = m_hostAnsweredEntry = -1; m_hostLastReply = -1; m_hostPollCtrl = nullptr; m_hostInterruptShown = m_hostInterruptTaken = false; return; }
    if (ctrl != m_hostPollCtrl) {
        m_hostPollCtrl = ctrl;
        m_hostWheelEntry = m_hostAnsweredEntry = -1;
        m_hostLastReply = Field<int32_t>(ctrl, ConvController_CurrentReply);
        m_loggedHostWheelInput = false;
    }
    const int32_t resRef = ConversationResRef(ctrl);
    const int32_t entry = Field<int32_t>(ctrl, ConvController_CurrentEntry);
    const int32_t reply = Field<int32_t>(ctrl, ConvController_CurrentReply);
    auto& avail = Field<TArray<int32_t>>(ctrl, ConvController_CurrentReplyIndices);
    // Remember the latest entry that offered a real choice (2+ replies on the wheel; if the
    // controller's available list is empty, the entry's own reply list).
    TArray<uint8_t>* replies = EntryReplies(ctrl, entry);
    const int wheel = (avail.Data && avail.Count > 0) ? avail.Count : (replies ? replies->Count : 0);
    // v0.18.17 (WORKLIST_2026-10-25b M4, 000296: "host chose reply node 12 after entry 11 (#2)" 9 s after the voted pick, with
    // nobody choosing): the controller keeps the wheel's entry and list while the picked reply plays, so the watch armed the
    // same wheel again and took the next line's own continuation for a choice. A wheel arms once, while it is really open
    // (nothing selected), and not again until the conversation is at another entry.
    if (m_hostAnsweredEntry >= 0 && entry != m_hostAnsweredEntry) m_hostAnsweredEntry = -1;
    if (entry >= 0 && wheel >= 2 && entry != m_hostWheelEntry && entry != m_hostAnsweredEntry && WheelOpen(ctrl)) {
        m_hostWheelEntry = entry;
        std::string list;
        for (int i = 0; avail.Data && i < avail.Count && i < 8; ++i)
            list += (i ? " " : "") + std::to_string(avail.Data[i]) + ":" + std::to_string(ReplyNodeOf(replies, avail.Data[i]));
        if (list.empty()) list = std::to_string(wheel) + " in the entry's list";
        Log("WorldSync: host conversation " + std::to_string(resRef) + " entry " + std::to_string(entry) +
            " offers replies [" + list + "] (current reply " + std::to_string(reply) + ")");
    }
    // v0.8.0 item 23: mid-line Paragon/Renegade interrupts (no wheel). The wheel GUI's SelectInterrupt
    // never reaches ProcessEvent, so poll m_tInterruptInfo: the prompt showing (bEnabled), then taken
    // (bActivated), and send it as a kind-1 choice; the client takes it with SelectInterruption.
    const uint32_t iflags = Field<uint32_t>(ctrl, ConvController_InterruptInfo + InterruptInfo_Flags);
    const uint8_t itype = Field<uint8_t>(ctrl, ConvController_InterruptInfo + InterruptInfo_Type);
    const bool iShown = (iflags & InterruptInfo_bEnabled) != 0, iTaken = (iflags & InterruptInfo_bActivated) != 0;
    if (iShown && !m_hostInterruptShown)
        Log("WorldSync: host " + std::string(itype == 1 ? "paragon" : "renegade") + " interrupt prompt at entry " + std::to_string(entry) +
            " in conversation " + std::to_string(resRef));
    m_hostInterruptShown = iShown;
    if (iTaken && !m_hostInterruptTaken && GameState::Get().Settings().mirrorInterrupts.load()) {
        DialogueChoicePacket ip{};
        ip.kind = 1;
        ip.conversationResRef = resRef;
        ip.entry = entry;
        ip.reply = itype == 1 ? 1 : 0;
        ip.seq = ++m_choiceSeq;
        NetManager::Get().Broadcast(CH_WORLD, ip, true);
        Log("WorldSync: host took the " + std::string(itype == 1 ? "paragon" : "renegade") + " interrupt at entry " + std::to_string(entry) +
            " in conversation " + std::to_string(resRef) + " (#" + std::to_string(ip.seq) + "): sent");
    }
    m_hostInterruptTaken = iTaken;

    // v0.21.148 (003786, 003787, 003791, conversation 6242): picking reply node 0 on a talk's first wheel sent nothing, because the
    // current reply already was 0, and the next line's own reply (node 2) went out as this wheel's pick; the client hung in the talk.
    // A reply selected on the armed wheel that is the current one is a pick even when the number didn't change.
    bool sameNodePicked = false;
    if (reply >= 0 && reply == m_hostLastReply && m_hostWheelEntry >= 0 && entry == m_hostWheelEntry) {
        const int32_t sel = Field<int32_t>(ctrl, ConvController_SelectedReply);
        const bool haveList = avail.Data && avail.Count > 0;   // the selection is the position in the wheel's list
        sameNodePicked = sel >= 0 && (!haveList || sel < avail.Count) && ReplyNodeOf(replies, haveList ? avail.Data[sel] : sel) == reply;
        if (sameNodePicked) Log("WorldSync: the host picked reply node " + std::to_string(reply) + ", which was the current one already");
    }
    if (reply == m_hostLastReply && !sameNodePicked) return;
    m_hostLastReply = reply;
    if (reply < 0 || m_hostWheelEntry < 0) return;
    DialogueChoicePacket p{};
    p.kind = 2;                                  // reply node (protocol 405)
    p.conversationResRef = resRef;
    p.entry = m_hostWheelEntry;
    p.reply = reply;
    p.seq = ++m_choiceSeq;
    NetManager::Get().Broadcast(CH_WORLD, p, true);
    char line[200];
    snprintf(line, sizeof(line), "WorldSync: host chose reply node %d after entry %d in conversation %d (#%u): sent",
             reply, m_hostWheelEntry, resRef, p.seq);
    Log(line);
    m_hostAnsweredEntry = m_hostWheelEntry;      // v0.18.17 (M4): this wheel is answered
    m_hostWheelEntry = -1;                       // a new wheel must appear before the next choice
}

void WorldSync::ApplyDialogueChoices(double now) {
    if (m_choices.empty()) return;
    // Choices the client never reaches (it skipped ahead, or was never in that conversation).
    while (!m_choices.empty() && now - m_choices.front().recvMs > 120000.0) {
        const DialogueChoicePacket& p = m_choices.front().pkt;
        Log("WorldSync: dropped host choice #" + std::to_string(p.seq) + " (conversation " +
            std::to_string(p.conversationResRef) + " entry " + std::to_string(p.entry) + "): never reached here");
        m_choices.pop_front();
    }
    if (!GameState::Get().Settings().dialogueMirror.load()) return;
    UObject* ctrl = LocalFullConversation();
    if (!ctrl) return;
    const int32_t resRef = ConversationResRef(ctrl);
    const int32_t entry = Field<int32_t>(ctrl, ConvController_CurrentEntry);
    EngineBridge& eb = EngineBridge::Get();

    // Oldest choice for the conversation we are in; choices for other conversations wait (or expire).
    for (auto it = m_choices.begin(); it != m_choices.end(); ++it) {
        DialogueChoicePacket& p = it->pkt;
        if (p.conversationResRef != resRef) continue;
        char line[260];
        if (p.kind == 2) {
            // v0.18.82 (QA 000854: our copy of Aria's talk branched to entry 21 where the host's reached 27, maybe a condition that
            // differs here, and every host pick waited for an entry we'd never reach): the same conversation data has the same reply
            // nodes, so a pick whose node our open wheel offers is taken on our entry too
            bool crossEntry = false;
            if (p.entry != entry && WheelOpen(ctrl)) {
                TArray<uint8_t>* ours = EntryReplies(ctrl, entry);
                auto& av = Field<TArray<int32_t>>(ctrl, ConvController_CurrentReplyIndices);
                for (int k = 0; ours && av.Data && k < av.Count && k < 16 && !crossEntry; ++k) crossEntry = ReplyNodeOf(ours, av.Data[k]) == p.reply;
                if (crossEntry) {
                    snprintf(line, sizeof(line), "WorldSync: host choice #%u is for entry %d, we are at entry %d (our talk branched); its reply node %d is on our wheel: taken here",
                             p.seq, p.entry, entry, p.reply);
                    Log(line);
                }
            }
            if (p.entry != entry && !crossEntry) {
                // A later choice for the same entry we are at means this one is stale (skipped
                // or already followed); drop it so it can't fire on a later visit.
                bool newerHere = false;
                for (auto jt = std::next(it); jt != m_choices.end(); ++jt)
                    if (jt->pkt.conversationResRef == resRef && jt->pkt.entry == entry) { newerHere = true; break; }
                if (newerHere) {
                    snprintf(line, sizeof(line), "WorldSync: dropped host choice #%u (entry %d; we are at entry %d)", p.seq, p.entry, entry);
                    Log(line);
                    m_choices.erase(it);
                }
                return;
            }
            if (ctrl == m_appliedCtrl && resRef == m_appliedResRef && entry == m_appliedEntry && now - m_appliedMs < 1500.0)
                return;
            if (now < it->nextTryMs) return;
            // Our wheel: find the available reply whose node is the host's reply node.
            TArray<uint8_t>* list = EntryReplies(ctrl, entry);
            auto& avail = Field<TArray<int32_t>>(ctrl, ConvController_CurrentReplyIndices);
            int32_t pick = -1;
            std::string seen;
            for (int k = 0; avail.Data && k < avail.Count && k < 16; ++k) {
                const int32_t v = avail.Data[k];
                seen += (k ? " " : "") + std::to_string(v) + ":" + std::to_string(ReplyNodeOf(list, v));
                if (pick < 0 && (ReplyNodeOf(list, v) == p.reply)) pick = k;
            }
            if (pick < 0)
                for (int k = 0; avail.Data && k < avail.Count && k < 16; ++k) if (avail.Data[k] == p.reply) { pick = k; break; }
            if (pick < 0 && (!avail.Data || avail.Count == 0) && list)
                for (int j = 0; j < list->Count; ++j) if (ReplyNodeOf(list, j) == p.reply) { pick = j; break; }
            if (pick < 0) {
                // Not on our wheel (yet). Interrupt replies are taken with SelectInterruption.
                Parms::BoolReturn r{ 0 };
                eb.Call(ctrl, "SelectInterruption", "BioConversationController", &r);
                ++it->tries;
                // v0.21.148 (003791): dropping it left our wheel open for good (hidden, no clicks), and us in the talk after the host's
                // had ended. The host's game decides what the talk changes, so after 10 s our copy goes on with its first reply.
                if (!r.ReturnValue && it->tries >= 40 && WheelOpen(ctrl)) {
                    int first = 0;
                    while (first < avail.Count && avail.Data[first] < 0) ++first;
                    Parms::QueueReply fq{ first, 0 };
                    eb.Call(ctrl, "QueueReply", "BioConversationController", &fq);
                    Parms::BoolReturn fs{ 0 };
                    if (fq.ReturnValue) eb.Call(ctrl, "SkipNode", "BioConversationController", &fs);
                    snprintf(line, sizeof(line), "WorldSync: host choice #%u (conversation %d entry %d, reply node %d): not on our wheel [%s]; going on with our reply %d: %s",
                             p.seq, resRef, entry, p.reply, seen.c_str(), first, fq.ReturnValue ? "queued here" : "refused here");
                    Log(line);
                    m_appliedCtrl = ctrl; m_appliedResRef = resRef; m_appliedEntry = entry; m_appliedMs = now;
                    m_choices.erase(it);
                    return;
                }
                if (r.ReturnValue || it->tries >= 40) {
                    snprintf(line, sizeof(line), "WorldSync: host choice #%u (conversation %d entry %d, reply node %d): %s; wheel [%s]",
                             p.seq, resRef, entry, p.reply, r.ReturnValue ? "taken as an interrupt here" : "not on our wheel, dropped",
                             seen.c_str());
                    Log(line);
                    m_choices.erase(it);
                } else {
                    it->nextTryMs = now + 250.0;
                }
                return;
            }
            if (!WheelOpen(ctrl)) {                      // v0.18.17 (M2): no QueueReply without a wheel up
                if (!it->waitLogged) {
                    it->waitLogged = true;
                    snprintf(line, sizeof(line), "WorldSync: host choice #%u (conversation %d entry %d): waiting for our wheel to open (selected %d, wheel [%s])",
                             p.seq, resRef, entry, Field<int32_t>(ctrl, ConvController_SelectedReply), seen.c_str());
                    Log(line);
                }
                it->nextTryMs = now + 250.0;
                return;
            }
            Parms::QueueReply q{ pick, 0 };
            eb.Call(ctrl, "QueueReply", "BioConversationController", &q);
            Parms::BoolReturn sk{ 0 };
            if (q.ReturnValue) eb.Call(ctrl, "SkipNode", "BioConversationController", &sk);
            snprintf(line, sizeof(line), "WorldSync: host choice #%u (conversation %d entry %d, reply node %d = our reply %d): %s; wheel [%s]",
                     p.seq, resRef, entry, p.reply, pick,
                     !q.ReturnValue ? "refused here" : sk.ReturnValue ? "queued here" : "queued here (skip refused)", seen.c_str());
            Log(line);
            m_appliedCtrl = ctrl; m_appliedResRef = resRef; m_appliedEntry = entry; m_appliedMs = now;
            m_reskipCtrl = nullptr;
            if (q.ReturnValue && !sk.ReturnValue) {      // v0.21.255 (E205-1): the line has only just begun; again in RetryAnswerSkip
                m_reskipCtrl = ctrl;
                m_reskipEntry = entry;
                m_reskipMatinee = Field<void*>(ctrl, ConvController_LineMatinee);
                m_reskipReply = Field<int32_t>(ctrl, ConvController_CurrentReply);
                m_reskipTimer = Field<float>(ctrl, ConvController_NodePlayTimer);
                m_reskipSinceMs = now;
                m_reskipNextMs = now + 100.0;
                m_reskipTries = 0;
            }
            m_choices.erase(it);
            return;
        }
        if (p.kind == 1) {
            if (now < it->nextTryMs) return;
            // v0.8.0 item 23: wait for our own prompt of the same kind (our line may lag the host's),
            // up to 15 s; calling SelectInterruption with no prompt showing just fails.
            const uint32_t iflags = Field<uint32_t>(ctrl, ConvController_InterruptInfo + InterruptInfo_Flags);
            const uint8_t itype = Field<uint8_t>(ctrl, ConvController_InterruptInfo + InterruptInfo_Type);
            const bool ready = (iflags & InterruptInfo_bEnabled) && !(iflags & InterruptInfo_bActivated) && (itype == 1) == (p.reply != 0);
            if (!ready) {
                if (now - it->recvMs > 15000.0) {
                    snprintf(line, sizeof(line), "WorldSync: dropped host choice #%u (conversation %d %s interrupt): no such prompt here within 15 s",
                             p.seq, resRef, p.reply ? "paragon" : "renegade");
                    Log(line);
                    m_choices.erase(it);
                }
                return;
            }
            Parms::BoolReturn r{ 0 };
            eb.Call(ctrl, "SelectInterruption", "BioConversationController", &r);
            if (r.ReturnValue) {
                snprintf(line, sizeof(line), "WorldSync: host choice #%u (conversation %d, %s interrupt): taken here",
                         p.seq, resRef, p.reply ? "paragon" : "renegade");
                Log(line);
                m_choices.erase(it);
            } else if (++it->tries >= 40) {
                snprintf(line, sizeof(line), "WorldSync: dropped host choice #%u (conversation %d interrupt): refused here 40 times",
                         p.seq, resRef);
                Log(line);
                m_choices.erase(it);
            } else {
                it->nextTryMs = now + 250.0;
            }
            return;
        }
        if (p.entry != entry) return;               // our conversation hasn't reached that wheel yet
        if (ctrl == m_appliedCtrl && resRef == m_appliedResRef && entry == m_appliedEntry && now - m_appliedMs < 1500.0)
            return;                                 // same wheel answered just now; let SkipNode move on
        int real = 0;
        if (!WheelOpen(ctrl, &real) || p.reply < 0 || p.reply >= real) return;   // v0.18.17 (M2): our wheel isn't up (yet)
        Parms::QueueReply q{ p.reply, 0 };
        eb.Call(ctrl, "QueueReply", "BioConversationController", &q);
        Parms::BoolReturn sk{ 0 };
        if (q.ReturnValue) eb.Call(ctrl, "SkipNode", "BioConversationController", &sk);
        snprintf(line, sizeof(line), "WorldSync: host choice #%u (conversation %d entry %d, reply %d): %s", p.seq, resRef,
                 entry, p.reply, !q.ReturnValue ? "refused here" : sk.ReturnValue ? "queued here" : "queued here (skip refused)");
        Log(line);
        m_appliedCtrl = ctrl; m_appliedResRef = resRef; m_appliedEntry = entry; m_appliedMs = now;
        m_choices.erase(it);
        return;
    }
}

// v0.21.227: the shortest way in lines from one entry to another through the conversation's own lists (entry -> replies -> entries); 0 when there
// is none, when there is one back as well (a loop says nothing about who is first), or when any node doesn't read as one
int WorldSync::LinesAhead(UObject* ctrl, int32_t from, int32_t to) {
    UObject* conv = ctrl ? Field<UObject*>(ctrl, ConvController_ConvData) : nullptr;
    if (!conv || from < 0 || to < 0 || from == to) return 0;
    if (conv == m_aheadConv && from == m_aheadFrom && to == m_aheadTo) return m_aheadLines;
    m_aheadConv = conv; m_aheadFrom = from; m_aheadTo = to; m_aheadLines = 0;
    auto& entries = Field<TArray<uint8_t>>(conv, Conversation_EntryList);
    auto& replies = Field<TArray<uint8_t>>(conv, Conversation_ReplyList);
    if (!entries.Data || !replies.Data || entries.Count <= 0 || entries.Count > 4000 || replies.Count <= 0 || replies.Count > 4000 ||
        from >= entries.Count || to >= entries.Count) return 0;
    if (!IsValidReadPtr(replies.Data, static_cast<size_t>(replies.Count) * ReplyNode_StrideAligned)) return 0;
    std::vector<std::vector<int32_t>> next(static_cast<size_t>(entries.Count));
    std::vector<std::vector<int32_t>> leads(static_cast<size_t>(replies.Count));
    for (int i = 0; i < replies.Count; ++i) {
        auto& to2 = Field<TArray<int32_t>>(replies.Data + static_cast<size_t>(i) * ReplyNode_StrideAligned, ReplyNode_EntryList);
        if (to2.Count < 0 || to2.Count > 256 || (to2.Count > 0 && !IsValidReadPtr(to2.Data, static_cast<size_t>(to2.Count) * 4))) return 0;
        for (int k = 0; k < to2.Count; ++k) {
            if (to2.Data[k] < -1 || to2.Data[k] >= entries.Count) return 0;
            if (to2.Data[k] >= 0) leads[static_cast<size_t>(i)].push_back(to2.Data[k]);
        }
    }
    for (int i = 0; i < entries.Count; ++i) {
        TArray<uint8_t>* list = EntryReplies(ctrl, i);
        if (!list || list->Count < 0 || list->Count > 256 || (list->Count > 0 && !IsValidReadPtr(list->Data, static_cast<size_t>(list->Count) * ReplyDetails_Stride))) return 0;
        for (int k = 0; k < list->Count; ++k) {
            const int32_t r = Field<int32_t>(list->Data + static_cast<size_t>(k) * ReplyDetails_Stride, ReplyDetails_nIndex);
            if (r < -1 || r >= replies.Count) return 0;
            if (r >= 0) next[static_cast<size_t>(i)].insert(next[static_cast<size_t>(i)].end(), leads[static_cast<size_t>(r)].begin(), leads[static_cast<size_t>(r)].end());
        }
    }
    auto way = [&](int32_t a, int32_t b) {
        std::vector<int> dist(next.size(), -1);
        std::vector<int32_t> queue{ a };
        dist[static_cast<size_t>(a)] = 0;
        for (size_t q = 0; q < queue.size(); ++q)
            for (int32_t y : next[static_cast<size_t>(queue[q])])
                if (dist[static_cast<size_t>(y)] < 0) { dist[static_cast<size_t>(y)] = dist[static_cast<size_t>(queue[q])] + 1; queue.push_back(y); }
        return dist[static_cast<size_t>(b)];
    };
    const int there = way(from, to);
    if (there > 0 && way(to, from) < 0) m_aheadLines = there;
    return m_aheadLines;
}

// v0.18.8 (WORKLIST_2026-10-22b R2, T8.1 "conversations start mid-way"): a client whose copy of the host's conversation
// started late plays from its first line while the host is further on. BioConversationController.SkipNode is what
// Space calls; while our entry is two or more of the host's lines behind (on the host's own path), skip one line every
// 300 ms. Wheels aren't skipped: the host's queued choice answers them (ApplyDialogueChoices), and the subtitles are
// our own playback again once we are within a line.
// v0.21.255 (E205-1, me3-qa 000205: James's talk, a wheel that opens with its line): the host's choice came 0.3 s into our copy of the line and
// SkipNode refused (the game protects a line's first moments); we played its 6.8 s to the end, 6 s behind the host, and the catch-up then cut
// Shepard's reply. The skip is asked again while that same line plays; anything that says another line began ends it, so a reply is never skipped.
void WorldSync::RetryAnswerSkip(UObject* ctrl, double now) {
    if (!m_reskipCtrl) return;
    const float timer = ctrl == m_reskipCtrl ? Field<float>(ctrl, ConvController_NodePlayTimer) : 0.0f;
    const char* over = ctrl != m_reskipCtrl ? "another conversation"
        : Field<int32_t>(ctrl, ConvController_CurrentEntry) != m_reskipEntry ? "another entry"
        : Field<void*>(ctrl, ConvController_LineMatinee) != m_reskipMatinee || Field<int32_t>(ctrl, ConvController_CurrentReply) != m_reskipReply ||
          timer < m_reskipTimer - 0.01f ? "the line is over"
        : now - m_reskipSinceMs > 4000.0 ? "4 s" : nullptr;
    char line[200];
    if (over) {
        snprintf(line, sizeof(line), "WorldSync: the skip of our line %d wasn't taken before its end (%s), %d tries", m_reskipEntry, over, m_reskipTries);
        Log(line);
        m_reskipCtrl = nullptr;
        return;
    }
    m_reskipTimer = timer;
    if (now < m_reskipNextMs) return;
    m_reskipNextMs = now + 100.0;
    ++m_reskipTries;
    Parms::BoolReturn sk{ 0 };
    EngineBridge::Get().Call(ctrl, "SkipNode", "BioConversationController", &sk);
    if (!sk.ReturnValue) return;
    snprintf(line, sizeof(line), "WorldSync: our line %d skipped after the host's choice, %.1f s after the first refusal (try %d, line timer %.1f)",
             m_reskipEntry, (now - m_reskipSinceMs) / 1000.0, m_reskipTries, timer);
    Log(line);
    m_reskipCtrl = nullptr;
}

void WorldSync::CatchUpConversation(double now) {
    if (!NetManager::Get().IsClient() || !GameState::Get().Settings().dialogueMirror.load()) return;
    UObject* ctrl = LocalFullConversation();
    if (!ctrl) { m_reskipCtrl = nullptr; return; }
    RetryAnswerSkip(ctrl, now);                  // v0.21.255
    // v0.21.112 (me3-qa 003331: our line 0 "lasted 5.3 s" though it played 18.5 s): our entry's clock started only once the
    // host's trail had two entries; it starts with the conversation now
    if (ctrl != m_catchCtrl) { m_catchCtrl = ctrl; m_catchSkips = 0; m_catchNextMs = 0; m_catchLongLogged = false; m_catchLastHow.clear(); m_lagEntry = -1; m_lagSkipped = -1; m_lagLogs = 0; m_lagLineEndMs = -1.0; m_lagLineSkipped = false; m_lagLineText.clear(); }
    const bool sameConv = !m_hostTrail.empty() && ConversationResRef(ctrl) == m_trailResRef;
    const int32_t ours = Field<int32_t>(ctrl, ConvController_CurrentEntry);
    const std::string ourSub = EngineBridge::FStringToUtf8(Field<FStringRaw>(ctrl, ConvController_SubTitle));
    if (ours != m_lagEntry) {
        // v0.21.111 (me3-qa 003324: the line-lag skip still never fired): say how long each of our lines lasted and what we
        // know of the host's time on it (diagnostic, 80 lines per conversation)
        if (m_lagEntry >= 0 && m_lagLogs < 80 && sameConv) {
            ++m_lagLogs;
            int at = -1;
            for (int i = static_cast<int>(m_hostTrail.size()) - 1; i >= 0; --i) if (m_hostTrail[i] == m_lagEntry) { at = i; break; }
            auto& av = Field<TArray<int32_t>>(ctrl, ConvController_CurrentReplyIndices);
            char line[260];
            if (at < 0) snprintf(line, sizeof(line), "WorldSync: our line %d lasted %.1f s; not on the host's trail (%d entries, last %d); %d replies now",
                                 m_lagEntry, (now - m_lagEntryMs) / 1000.0, static_cast<int>(m_hostTrail.size()), m_hostTrail.empty() ? -1 : m_hostTrail.back(), av.Data ? av.Count : 0);
            else {
                const double hostLine = (static_cast<size_t>(at) < m_hostTrailLineEndMs.size() && m_hostTrailLineEndMs[at] >= 0)
                                            ? (m_hostTrailLineEndMs[at] - m_hostTrailMs[at]) / 1000.0 : -1.0;
                snprintf(line, sizeof(line), "WorldSync: our line %d lasted %.1f s (its own line %.1f s); the host's %s (its own line %.1f s) (trail %d of %d); now at %d, %d replies",
                         m_lagEntry, (now - m_lagEntryMs) / 1000.0, ((m_lagLineEndMs >= 0 ? m_lagLineEndMs : now) - m_lagEntryMs) / 1000.0,
                         (static_cast<size_t>(at) < m_hostTrailLeftMs.size() && m_hostTrailLeftMs[at] >= 0)
                             ? (std::to_string((m_hostTrailLeftMs[at] - m_hostTrailMs[at]) / 1000.0).substr(0, 4) + " s").c_str() : "is still on it",
                         hostLine, at, static_cast<int>(m_hostTrail.size()), ours, av.Data ? av.Count : 0);
            }
            Log(line);
        }
        m_lagEntry = ours; m_lagEntryMs = now;
        m_lagLineText = ourSub; m_lagLineEndMs = -1.0; m_lagLineSkipped = false;
    } else if (now - m_lagEntryMs < kLineTextSettleMs) m_lagLineText = ourSub;
    else if (m_lagLineEndMs < 0 && ourSub != m_lagLineText) m_lagLineEndMs = now;
    if (!sameConv) return;
    if (now < m_catchNextMs || m_catchSkips >= 60) return;
    if (ours < 0) return;
    int at = -1;
    for (int i = static_cast<int>(m_hostTrail.size()) - 1; i >= 0; --i) if (m_hostTrail[i] == ours) { at = i; break; }
    // v0.21.227: a line the trail lacks: the host was past it before we heard of its talk, or we are ahead; the conversation's lists tell
    const int behind = at < 0 ? LinesAhead(ctrl, ours, m_hostTrail.back()) : static_cast<int>(m_hostTrail.size()) - 1 - at;
    auto& avail = Field<TArray<int32_t>>(ctrl, ConvController_CurrentReplyIndices);
    // a wheel: the host's choice answers it. v0.21.111: a line whose wheel isn't open yet can still be a line the host skipped
    const bool wheelish = avail.Data && avail.Count >= 2;
    if (wheelish && WheelOpen(ctrl)) return;
    // v0.21.109 (me3-qa 003316, kro002_mordin_goodbye_m_d): the host skipped its first line 2 s in; ours played it in full and
    // stayed one line (~6.9 s) behind to the end, and the host's next conversation cut our last line. One or two lines behind
    // still plays on (H7), but a line we have played 1.5 s longer than the host did is one the host skipped: skip it once.
    // v0.21.110 (me3-qa 003320: it never fired): the host's time on the line ends when it left the entry (m_hostTrailLeftMs),
    // also while it plays Shepard's reply after it (entry -1, so 0 lines behind)
    // v0.21.112 (me3-qa 003331: the host skipped Mordin's first line 4 s in; an entry's time also holds Shepard's reply, so ours
    // was never "too long" by the entry): while our entry's own line still plays, one the host's own line ended 1 s sooner skips
    // v0.21.254 (E198-1, me3-qa 000198): the host's choice already queued on this entry: Shepard's reply plays now, not the entry's own line
    const bool answered = m_appliedCtrl == ctrl && m_appliedEntry == ours && m_appliedMs >= m_lagEntryMs - 1000.0;
    bool lineSkip = false;
    if (behind < kCatchUpLines && at >= 0 && !m_lagLineSkipped && m_lagLineEndMs < 0 && !answered &&
        static_cast<size_t>(at) < m_hostTrailLineEndMs.size() && m_hostTrailLineEndMs[at] >= 0) {
        const double hostLine = m_hostTrailLineEndMs[at] - m_hostTrailMs[at];
        if (hostLine >= 0.0 && now - m_lagEntryMs > hostLine + kOwnLineSlackMs) {
            lineSkip = true;
            m_lagLineSkipped = true;
            char line[200];
            snprintf(line, sizeof(line), "WorldSync: the host's own line on entry %d ended after %.1f s and ours is %.1f s in (%d of its lines behind): skipping it here",
                     ours, hostLine / 1000.0, (now - m_lagEntryMs) / 1000.0, behind);
            Log(line);
        }
    }
    bool lagSkip = false;
    if (!lineSkip && behind < kCatchUpLines && at >= 0 && static_cast<size_t>(at) < m_hostTrailLeftMs.size() && m_hostTrailLeftMs[at] >= 0 &&
        m_lagSkipped != ours && !answered) {     // v0.21.255 (E205-1): Shepard's reply plays; he keeps it, a line behind
        const double hostOn = m_hostTrailLeftMs[at] - m_hostTrailMs[at];
        lagSkip = hostOn >= 0.0 && now - m_lagEntryMs > hostOn + kLineLagSlackMs;
        if (lagSkip) {
            m_lagSkipped = ours;
            char line[200];
            snprintf(line, sizeof(line), "WorldSync: the host left its line %d after %.1f s and we are %.1f s into ours (%d of its lines behind): skipping it here",
                     ours, hostOn / 1000.0, (now - m_lagEntryMs) / 1000.0, behind);
            Log(line);
        }
    }
    // v0.18.34 (WORKLIST_2026-10-31 H7, 30 Oct: after a rejoin both clients stayed exactly 2 of the host's lines behind and
    // skipped 11 lines in 4 s, so the talk never played for them): two lines behind plays on; only three or more skip
    if (!lagSkip && !lineSkip && ((at >= 0 && m_hostTrail.size() < 2) || behind < kCatchUpLines || wheelish)) return;
    m_catchNextMs = now + 300.0;
    EngineBridge& eb = EngineBridge::Get();
    Parms::BoolReturn sk{ 0 };
    eb.Call(ctrl, "SkipNode", "BioConversationController", &sk);
    // v0.18.22 (WORKLIST_2026-10-27 S7: the Hackett talk stayed 2-3 lines behind, "SkipNode refused" 66 times): a line that
    // refuses the skip and has one continuation is answered with that continuation (QueueReply 0, then SkipNode again), as a
    // wheel's pick is
    const char* how = sk.ReturnValue ? "SkipNode ok" : "SkipNode refused";
    int realReplies = 0;
    if (!sk.ReturnValue && avail.Data && avail.Count == 1 && avail.Data[0] >= 0 && WheelOpen(ctrl, &realReplies)) {   // M2: never without a wheel up
        Parms::QueueReply q{ 0, 0 };
        eb.Call(ctrl, "QueueReply", "BioConversationController", &q);
        Parms::BoolReturn sk2{ 0 };
        if (q.ReturnValue) eb.Call(ctrl, "SkipNode", "BioConversationController", &sk2);
        how = !q.ReturnValue ? "SkipNode refused, QueueReply(0) refused" : sk2.ReturnValue ? "SkipNode refused; QueueReply(0) + SkipNode ok" : "SkipNode refused; QueueReply(0) ok, SkipNode refused again";
    }
    // one line at the first try, one when the result changes, and once after 3 s behind (not every 0.3 s)
    const bool first = m_catchSkips++ == 0;
    if (first) m_catchSinceMs = now;
    if (first || how != m_catchLastHow || (!m_catchLongLogged && now - m_catchSinceMs > 3000.0)) {
        if (!first && now - m_catchSinceMs > 3000.0) m_catchLongLogged = true;
        m_catchLastHow = how;
        auto& node = Field<uint32_t>(ctrl, ConvController_NodeStateFlags);
        char extra[96];
        snprintf(extra, sizeof(extra), " (node flags 0x%X, %d replies)", node, avail.Data ? avail.Count : 0);
        Log("WorldSync: catching up the host's conversation " + std::to_string(m_trailResRef) + ": we are at entry " + std::to_string(ours) +
            ", " + std::to_string(behind) + " of the host's lines behind (host at " + std::to_string(m_hostTrail.back()) + "); " + how + extra +
            (m_catchSkips > 1 ? "; try " + std::to_string(m_catchSkips) : ""));
    }
}

// v0.21.223 (me3-qa's Earth plan: the times of a new game's wheels aren't fixed): "on [seconds 8] [position 0]" | "off". Each wheel with two or
// more replies gets the reply at the position after the delay, through convreply. Nothing while a vote is in and undecided (it decides).
// The same line met again in one conversation gets the next position, so Investigate can't keep us on one wheel.
void WorldSync::ProbeConvAuto(const std::string& args) {
    char what[8] = {};
    float secs = 8.0f;
    int pos = 0;
    sscanf(args.c_str(), "%7s %f %d", what, &secs, &pos);
    const std::string w = what;
    if (w == "off") { m_convAutoMs = -1; Log("WorldSync: convauto is off"); return; }
    if (w != "on" || secs < 0 || pos < 0) { Log("WorldSync: convauto on [seconds] [position] | off expected"); return; }
    if (NetManager::Get().IsClient()) { Log("WorldSync: convauto refused (on a client: the host picks)"); return; }
    m_convAutoMs = secs * 1000.0;
    m_convAutoPos = pos;
    m_convAutoEntry = -1;
    m_convAutoSeen.clear();
    char line[120];
    snprintf(line, sizeof(line), "WorldSync: convauto is on: each reply wheel is answered after %.1f s, position %d", secs, pos);
    Log(line);
}

void WorldSync::ConvAutoTick(double now) {
    NetManager& net = NetManager::Get();
    if (net.IsClient()) return;
    UObject* ctrl = LocalFullConversation();
    int real = 0;
    if (!ctrl || !WheelOpen(ctrl, &real) || real < 2) { m_convAutoEntry = -1; return; }
    const int32_t conv = ConversationResRef(ctrl), entry = Field<int32_t>(ctrl, ConvController_CurrentEntry);
    if (conv != m_convAutoConv) { m_convAutoConv = conv; m_convAutoSeen.clear(); m_convAutoEntry = -1; }
    if (entry != m_convAutoEntry) {
        m_convAutoEntry = entry;
        m_convAutoOpenMs = now;
        Log("WorldSync: convauto: a wheel with " + std::to_string(real) + " replies (conversation " + std::to_string(conv) + " entry " + std::to_string(entry) + ")");
        return;
    }
    if (now - m_convAutoOpenMs < m_convAutoMs) return;
    if (net.IsHost() && net.ConnectedClientCount() > 0 && m_voteEntry == entry && !m_voteDone)
        for (int v : m_votes) if (v >= 0) return;
    const int nth = (m_convAutoPos + m_convAutoSeen[entry]) % real;
    auto& avail = Field<TArray<int32_t>>(ctrl, ConvController_CurrentReplyIndices);
    int at = -1;
    for (int k = 0, n = 0; k < avail.Count && k < 16; ++k)
        if (avail.Data[k] >= 0 && n++ == nth) { at = k; break; }
    if (at < 0) return;
    ++m_convAutoSeen[entry];
    m_convAutoOpenMs = now;   // a refused pick: again after the delay
    Log("WorldSync: convauto: nobody picked; answering with position " + std::to_string(at));
    ProbeReply(at);
}

// v0.18.17 (M1): on the host in a session too (BodyProbe refuses it on clients only); the pick goes out through
// PollHostReplies like a click on the wheel. `reply` is the wheel's position in the available list, as QueueReply takes it.
void WorldSync::ProbeReply(int reply) {
    UObject* ctrl = LocalFullConversation();
    if (!ctrl) { Log("WorldSync: convreply: no conversation"); return; }
    int real = 0;
    if (!WheelOpen(ctrl, &real)) {   // M2
        auto& avail = Field<TArray<int32_t>>(ctrl, ConvController_CurrentReplyIndices);
        std::string list;
        for (int k = 0; avail.Data && k < avail.Count && k < 8; ++k) list += (k ? " " : "") + std::to_string(avail.Data[k]);
        Log("WorldSync: convreply: no reply wheel open (conversation " + std::to_string(ConversationResRef(ctrl)) + " entry " +
            std::to_string(Field<int32_t>(ctrl, ConvController_CurrentEntry)) + ", selected " + std::to_string(Field<int32_t>(ctrl, ConvController_SelectedReply)) +
            ", replies [" + list + "]); nothing queued");
        return;
    }
    auto& avail = Field<TArray<int32_t>>(ctrl, ConvController_CurrentReplyIndices);
    if (reply < 0 || reply >= avail.Count || avail.Data[reply] < 0) {
        Log("WorldSync: convreply " + std::to_string(reply) + ": the wheel has positions 0-" + std::to_string(avail.Count - 1) + "; nothing queued");
        return;
    }
    Parms::QueueReply q{ reply, 0 };
    EngineBridge::Get().Call(ctrl, "QueueReply", "BioConversationController", &q);
    Parms::BoolReturn sk{ 0 };
    if (q.ReturnValue) EngineBridge::Get().Call(ctrl, "SkipNode", "BioConversationController", &sk);
    Log("WorldSync: convreply " + std::to_string(reply) + " in conversation " + std::to_string(ConversationResRef(ctrl)) +
        " entry " + std::to_string(Field<int32_t>(ctrl, ConvController_CurrentEntry)) + ": QueueReply " +
        (q.ReturnValue ? "ok" : "refused") + ", SkipNode " + (sk.ReturnValue ? "ok" : "refused/not called"));
}

// Probe (convwatch): log the full conversation's controller state whenever it changes, to learn
// which fields the wheel changes.
void WorldSync::LogConversationState() {
    UObject* ctrl = LocalFullConversation();
    std::string st;
    if (ctrl) {
        char buf[256];
        snprintf(buf, sizeof(buf), "conv %d entry %d selected %d current %d delayed %d nodeflags 0x%X flags 0x%X replies [",
                 ConversationResRef(ctrl), Field<int32_t>(ctrl, ConvController_CurrentEntry),
                 Field<int32_t>(ctrl, ConvController_SelectedReply), Field<int32_t>(ctrl, ConvController_CurrentReply),
                 Field<int32_t>(ctrl, ConvController_DelayedReplyChoice), Field<uint32_t>(ctrl, ConvController_NodeStateFlags),
                 Field<uint32_t>(ctrl, ConvController_Flags358));
        st = buf;
        auto& idx = Field<TArray<int32_t>>(ctrl, ConvController_CurrentReplyIndices);
        for (int i = 0; idx.Data && i < idx.Count && i < 12; ++i) st += (i ? " " : "") + std::to_string(idx.Data[i]);
        st += "]";
    } else {
        st = "no full conversation";
    }
    if (st == m_lastConvState) return;
    m_lastConvState = st;
    Log("WorldSync: convwatch: " + st);
}

void WorldSync::LogPauseState() {
    EngineBridge& eb = EngineBridge::Get();
    UObject* wi = eb.WorldInfo();
    if (!wi) { Log("WorldSync: pausestate: no world"); return; }
    UObject* gri = Field<UObject*>(wi, WorldInfo_GRI);
    const uint32_t wf = Field<uint32_t>(wi, WorldInfo_Flags7C0);
    char line[260];
    snprintf(line, sizeof(line),
             "WorldSync: pausestate: GRI %s bPauseForCommand %d, bPlayersOnly %d pending %d, Pauser %s, keep-running %s",
             gri ? eb.Name(eb.ClassOf(gri)) : "none",
             gri ? ((Field<uint32_t>(gri, SFXGRI_Flags378) & SFXGRI_bPauseForCommand) ? 1 : 0) : -1,
             (wf & WorldInfo_bPlayersOnly) ? 1 : 0, (wf & WorldInfo_bPlayersOnlyPending) ? 1 : 0,
             Field<UObject*>(wi, WorldInfo_Pauser) ? "set" : "none", m_pauseFlagGri ? "on" : "off");
    Log(line);
}

// v0.4.5. Stage 3 run 4: the host's enemies froze whenever the host paused or switched windows.
// Every single-player pause (pause menu, power/weapon wheels, journal, codex, map, and
// BioWorldInfo.Tick on focus loss) goes through BioWorldInfo.PauseGame, which only sets
// bPlayersOnly while SFXGRI.bPauseForCommand is set. ME3 multiplayer has it clear; so do we while
// players are connected.
void WorldSync::KeepWorldRunning(bool want) {
    EngineBridge& eb = EngineBridge::Get();
    UObject* wi = eb.WorldInfo();
    UObject* gri = wi ? Field<UObject*>(wi, WorldInfo_GRI) : nullptr;
    if (!want) {
        if (m_pauseFlagGri) {
            // Only restore on the GRI we changed: after a map change the old one is gone and the
            // new world's GRI starts with the flag set.
            if (gri == m_pauseFlagGri) Field<uint32_t>(gri, SFXGRI_Flags378) |= SFXGRI_bPauseForCommand;
            m_pauseFlagGri = nullptr;
            Log("WorldSync: single-player pauses back on");
        }
        return;
    }
    if (!gri || !eb.IsA(gri, "SFXGRI")) return;
    uint32_t& flags = Field<uint32_t>(gri, SFXGRI_Flags378);
    if (gri != m_pauseFlagGri) {
        const bool wasPaused = (Field<uint32_t>(wi, WorldInfo_Flags7C0) & WorldInfo_bPlayersOnly) != 0;
        flags &= ~SFXGRI_bPauseForCommand;
        // The matching PauseGame(FALSE) is now a no-op, so release a pause already in progress.
        Field<uint32_t>(wi, WorldInfo_Flags7C0) &= ~(WorldInfo_bPlayersOnly | WorldInfo_bPlayersOnlyPending);
        m_pauseFlagGri = gri;
        m_loggedPauser = false;
        Log(std::string("WorldSync: co-op session: single-player pauses off (menus, wheels, focus loss)") +
            (wasPaused ? "; released a pause in progress" : ""));
    } else if (flags & SFXGRI_bPauseForCommand) {
        flags &= ~SFXGRI_bPauseForCommand;
        LogDebug("WorldSync: bPauseForCommand was set again; cleared");
    }
    // GameInfo pauses (SetPause: e.g. the Steam overlay) set WorldInfo.Pauser.
    if (Field<UObject*>(wi, WorldInfo_Pauser)) {
        Field<UObject*>(wi, WorldInfo_Pauser) = nullptr;
        if (!m_loggedPauser) { m_loggedPauser = true; Log("WorldSync: cleared a GameInfo pause (WorldInfo.Pauser)"); }
    }
}

void WorldSync::InputWatchdog(double now) {
    EngineBridge& eb = EngineBridge::Get();
    UObject* pc = eb.PC();
    if (!pc || !eb.InGame()) { m_inputStuckSinceMs = 0; return; }
    const bool ignoring = Field<uint8_t>(pc, PC_bIgnoreMoveInput) > 0 || Field<uint8_t>(pc, PC_bIgnoreLookInput) > 0;
    const bool cinematic = (Field<uint32_t>(pc, PC_Flags77C) & PC_bCinematicMode) != 0;
    // v0.18.4 (WORKLIST_2026-10-20d S2.1): our own boundary hold is expected too (this reset fired 40+ times per client)
    // v0.18.8b (WORKLIST_2026-10-22c M1: a mantle sets the game's own move block and this reset cut each climb short):
    // the pawn we control running a custom action (mantle, climb, cover move, melee, power) or flying/interpolating too
    APawn* ctl = SquadManager::Get().PossessedPawn() ? SquadManager::Get().PossessedPawn() : eb.PlayerPawn();
    const int action = ctl && eb.IsLiveObject(ctl) && eb.IsA(ctl, "BioPawn") ? Field<int32_t>(ctl, BioPawn_CurrentCustomAction) : 0;
    const uint8_t phys = ctl && eb.IsLiveObject(ctl) ? Field<uint8_t>(ctl, Actor_Physics) : 0;
    const bool moving = action != 0 || phys == PHYS_Flying || phys == PHYS_Interpolating;
    const bool expected = m_remoteCinematic || m_remoteDialogue.active || cinematic || LocalFullConversation() != nullptr ||
                          eb.InputLockedByUs() || SquadManager::Get().ShouldLockInput() || !m_holdLevel.empty() || moving;
    // v0.4.7: the power/weapon wheels and menus ignore input on purpose (now that they no longer
    // pause, they stay open while you hold them); only reset in normal play (game mode 0).
    const int mode = eb.CurrentGameMode();
    if (!ignoring || expected || mode > 0) { m_inputStuckSinceMs = 0; return; }
    if (m_inputStuckSinceMs == 0) { m_inputStuckSinceMs = now; return; }
    if (now - m_inputStuckSinceMs < 2000.0) return;
    m_inputStuckSinceMs = 0;
    char line[160];
    snprintf(line, sizeof(line), "WorldSync: input still ignored with no cutscene (move %u, look %u; custom action %d, physics %u): resetting",
             Field<uint8_t>(pc, PC_bIgnoreMoveInput), Field<uint8_t>(pc, PC_bIgnoreLookInput), action, static_cast<unsigned>(phys));
    Log(line);
    Field<uint8_t>(pc, PC_bIgnoreMoveInput) = 0;               // = PlayerController.ResetPlayerMovementInput
    Field<uint8_t>(pc, PC_bIgnoreLookInput) = 0;
    Field<uint32_t>(pc, PC_Flags77C) &= ~(PC_bCinemaDisableInputMove | PC_bCinemaDisableInputLook);
}

// v0.18.8b (WORKLIST_2026-10-22c S2, the Liara intro black on clients for ~20 s): while the host's scene plays, what our
// camera looks through (view target, the matinee's camera actor), whether that actor's level is visible here, and the
// camera fade; a line when it changes, at most once a second.
void WorldSync::SceneCameraLog(double now) {
    if (now - m_sceneCamLogMs < 1000.0 || m_sceneCamLogs >= 120) return;
    m_sceneCamLogMs = now;
    EngineBridge& eb = EngineBridge::Get();
    UObject* pc = eb.PC();
    UObject* cam = pc ? Field<UObject*>(pc, PC_PlayerCamera) : nullptr;
    if (!cam || !eb.IsLiveObject(cam)) return;
    UObject* target = Field<UObject*>(cam, Camera_ViewTargetActor);
    UObject* anim = Field<UObject*>(cam, Camera_AnimCameraActor);
    auto levelOf = [&](UObject* a) -> std::string {
        if (!a || !eb.IsLiveObject(a)) return "None";
        UObject* level = Field<UObject*>(a, Object_Outer);
        std::string where = "the persistent level";
        auto& levels = Field<TArray<UObject*>>(eb.WorldInfo(), WorldInfo_StreamingLevels);
        for (int i = 0; levels.Data && i < std::min(levels.Count, 256); ++i) {
            UObject* l = levels.Data[i];
            if (!l || Field<UObject*>(l, LevelStreaming_LoadedLevel) != level) continue;
            const uint32_t f = Field<uint32_t>(l, LevelStreaming_Flags);
            where = eb.FNameToString(Field<FNameRaw>(l, LevelStreaming_PackageName)) + ((f & LevelStreaming_bIsVisible) ? " (visible)" : " (NOT visible)");
            break;
        }
        return eb.NameWithNumber(a) + " in " + where;
    };
    char fade[48];
    snprintf(fade, sizeof(fade), "fade %.2f", Field<float>(cam, Camera_FadeAmount));
    const std::string line = "view target " + levelOf(target) + (anim && eb.IsLiveObject(anim) ? "; anim camera " + levelOf(anim) : std::string()) + "; " + fade;
    if (line == m_sceneCamLast) return;
    m_sceneCamLast = line;
    ++m_sceneCamLogs;
    Log("WorldSync: host scene, our camera: " + line);
}

UObject* WorldSync::BlackScreen() {
    EngineBridge& eb = EngineBridge::Get();
    if (m_blackScreen && eb.IsLiveObject(m_blackScreen) && !eb.IsPendingKill(m_blackScreen) &&
        eb.IsA(m_blackScreen, "BioSFHandler_BlackScreen")) return m_blackScreen;   // v0.21.276: not another object at its address
    m_blackScreen = nullptr;
    const double now = EngineBridge::NowMs();
    if (now - m_blackScanMs < 2000.0) return nullptr;   // a GObjects scan at most every 2 s
    m_blackScanMs = now;
    UClass* cls = eb.FindClass("BioSFHandler_BlackScreen");
    TArray<UObject*>* objs = eb.GObjects();
    ClassScan is(cls);
    for (int32_t i = 0; cls && objs && objs->Data && i < objs->Count; ++i) {
        UObject* o = objs->Data[i];
        if (o && is.Is(o) && !eb.IsPendingKill(o) && strncmp(eb.Name(o), "Default__", 9) != 0) { m_blackScreen = o; break; }
    }
    return m_blackScreen;
}

bool WorldSync::BlackScreenUp(float* alpha, int* mode) {
    UObject* bs = BlackScreen();
    const float a = bs ? Field<float>(bs, BlackScreen_CurrentAlpha) : 0.0f;
    const int m = bs ? Field<uint8_t>(bs, BlackScreen_DisplayMode) : -1;
    if (alpha) *alpha = a;
    if (mode) *mode = m;
    return bs && a > 0.5f && (m == 1 || m == 3);   // turned or fading to black, and not clear (alpha runs 0..100; 001999)
}

// v0.18.18 (WORKLIST_2026-10-25c N3): while the host's scene plays and its black screen is down, ours being up for 1.5 s is a
// black screen the scene would have lifted here too (its fade key ran before our late start, or the host's earlier
// conversation end turned it on and the intro's own track turned it off on the host only). Lifted with a fade.
// The first 5 s of the scene are logged every 0.5 s: our camera's spot against the host's, the fade, both black screens.
bool WorldSync::LiftBlackScreen(bool* lifted) {
    if (lifted) *lifted = false;
    if (!BlackScreenUp()) return false;
    Parms::BlackScreenHide h{ 1u, 1.0f };
    const bool ok = EngineBridge::Get().Call(m_blackScreen, "Hide", "BioSFHandler_BlackScreen", &h);
    if (lifted) *lifted = ok;
    return true;
}

void WorldSync::BlackScreenTick(double now) {
    EngineBridge& eb = EngineBridge::Get();
    float alpha = 0.0f;
    int mode = -1;
    const bool up = BlackScreenUp(&alpha, &mode);
    if (m_cineSinceMs > 0 && now - m_cineSinceMs <= 5000.0 && now - m_sceneStartLogMs >= 500.0) {
        m_sceneStartLogMs = now;
        UObject* pc = eb.PC();
        UObject* cam = pc ? Field<UObject*>(pc, PC_PlayerCamera) : nullptr;
        if (cam && eb.IsLiveObject(cam)) {
            const FVector at = Field<FVector>(cam, Camera_CameraCachePOV);
            char line[300];
            snprintf(line, sizeof(line), "WorldSync: host scene %.1f s in: our camera at (%.0f, %.0f, %.0f), %.0f units from the host's; fade %.2f; our black screen %s (mode %d, alpha %.2f), the host's %s",
                     (now - m_cineSinceMs) / 1000.0, at.X, at.Y, at.Z, (at - m_camLoc).Size(), Field<float>(cam, Camera_FadeAmount),
                     up ? "UP" : "down", mode, alpha, m_hostBlack ? "UP" : "down");
            Log(line);
        }
    }
    if (!up || m_hostBlack) { m_blackSinceMs = 0; return; }
    if (m_blackSinceMs <= 0) { m_blackSinceMs = now; return; }
    if (now - m_blackSinceMs < 1500.0) return;
    m_blackSinceMs = 0;
    Parms::BlackScreenHide h{ 1u, 1.0f };
    const bool ok = eb.Call(m_blackScreen, "Hide", "BioSFHandler_BlackScreen", &h);
    if (m_blackLifts++ < 20) {
        char line[200];
        snprintf(line, sizeof(line), "WorldSync: our black screen was up (mode %d, alpha %.2f) for 1.5 s of the host's scene while the host's wasn't: %s",
                 mode, alpha, ok ? "lifted (Hide with a fade)" : "Hide FAILED");
        Log(line);
    }
}

// v0.18.32 (E1): "fade 1.00 (fading on, 1.00 -> 1.00 over 0.25 s, 0.00 s left)"
std::string WorldSync::FadeFields(UObject* cam) {
    char out[128];
    const float* alpha = &Field<float>(cam, Camera_FadeAlpha);
    snprintf(out, sizeof(out), "fade %.2f (fading %s, %.2f -> %.2f over %.2f s, %.2f s left)", Field<float>(cam, Camera_FadeAmount),
             (Field<uint32_t>(cam, Camera_Flags504) & Camera_bEnableFading) ? "on" : "off", alpha[0], alpha[1],
             Field<float>(cam, Camera_FadeTime), Field<float>(cam, Camera_FadeTimeRemaining));
    return out;
}

std::string WorldSync::CameraState() {
    EngineBridge& eb = EngineBridge::Get();
    UObject* pc = eb.PC();
    if (!pc || !eb.IsLiveObject(pc)) return "no player controller";
    UObject* cam = Field<UObject*>(pc, PC_PlayerCamera);
    APawn* me = eb.PlayerPawn();
    UObject* vt = Field<UObject*>(pc, PC_ViewTarget);
    auto name = [&](UObject* o) -> std::string {
        if (!o) return "None";
        if (!eb.IsLiveObject(o)) return "a dead object";
        return eb.NameWithNumber(o) + " (" + eb.Name(eb.ClassOf(o)) + ")";
    };
    std::string out = "view target " + name(vt) + (vt == me ? ", our pawn" : vt == pc ? ", the controller" : "");
    if (cam && eb.IsLiveObject(cam)) {
        UObject* camVt = Field<UObject*>(cam, Camera_ViewTargetActor);
        if (camVt != vt) out += "; the camera's view target " + name(camVt);
        UObject* mode = eb.IsA(cam, "SFXCamera") ? Field<UObject*>(cam, SFXCamera_CurrentCameraMode) : nullptr;
        out += "; camera mode " + (mode && eb.IsLiveObject(mode) ? std::string(eb.Name(eb.ClassOf(mode))) : std::string("None")) + "; " + FadeFields(cam);
    } else {
        out += "; no camera";
    }
    float alpha = 0.0f;
    int mode = -1;
    const bool black = BlackScreenUp(&alpha, &mode);
    const uint32_t f = Field<uint32_t>(pc, PC_Flags77C);
    char tail[300];
    snprintf(tail, sizeof(tail), "; our black screen %s (mode %d, alpha %.2f); cinematic mode %s%s%s; input: move %u, look %u; game mode %d; the host's scene %s%s",
             black ? "UP" : "down", mode, alpha, (f & PC_bCinematicMode) ? "ON" : "off", (f & PC_bCinemaDisableInputMove) ? " (no move)" : "",
             (f & PC_bCinemaDisableInputLook) ? " (no look)" : "", Field<uint8_t>(pc, PC_bIgnoreMoveInput), Field<uint8_t>(pc, PC_bIgnoreLookInput),
             eb.CurrentGameMode(), m_remoteCinematic ? "playing" : "none", m_remoteCinematic && m_hostBlack ? " (its black screen up)" : "");
    out += tail;
    std::string first;
    const int playing = CutsceneWatch::Get().PlayingCount(&first);
    out += "; matinees playing here " + std::to_string(playing) + (playing ? " (" + first + ")" : std::string());
    if (LocalConversationRunning()) out += "; our conversation runs";
    return out;
}

void WorldSync::ProbeCamState() { Log("WorldSync: camstate: " + CameraState()); }

// v0.18.31 (WORKLIST_2026-10-28 D2: relay timing never landed a join 1-3 s into the host's door scene, so A1's fix never ran):
// the leftovers of 000394 made by hand, then the after-scene check armed as at the end of a host scene.
void WorldSync::ProbeCamBreak(UObject* cam, bool black, bool fade, bool hold) {
    EngineBridge& eb = EngineBridge::Get();
    UObject* pc = eb.PC();
    if (!pc || !eb.IsLiveObject(pc)) { Log("WorldSync: camstate break: no player controller"); return; }
    std::string done;
    if (cam) {
        eb.SetViewTarget(static_cast<AActor*>(cam));
        done += "view target " + eb.NameWithNumber(cam) + (Field<UObject*>(pc, PC_ViewTarget) == cam ? "" : " (REFUSED)");
    }
    if (black) {
        UClass* cls = eb.FindClass("SFXGUIInteraction");
        TArray<UObject*>* objs = eb.GObjects();
        UObject* gi = nullptr;
        for (int32_t i = 0; cls && objs && objs->Data && i < objs->Count && !gi; ++i) {
            UObject* o = objs->Data[i];
            if (o && eb.IsA(o, cls) && !eb.IsPendingKill(o) && strncmp(eb.Name(o), "Default__", 9) != 0) gi = o;
        }
        Parms::ShowBlackScreen s{ pc, 0u, 0.0f };
        const bool ok = gi && eb.Call(gi, "ShowBlackScreen", "SFXGUIInteraction", &s);
        done += std::string(done.empty() ? "" : ", ") + (ok ? "the black screen shown" : gi ? "ShowBlackScreen FAILED" : "no SFXGUIInteraction");
    }
    if (fade) {
        // v0.18.32 (WORKLIST_2026-10-28b E1, 000439: "fade 0.00" right after): Camera.UpdateCamera moves FadeAmount only
        // while FadeTimeRemaining > 0 and FadeTime > 0, and v0.18.31 passed a fade time of 0. Now 0.25 s from black to
        // black, and FadeAmount set at once so the reading below shows it.
        UObject* cam = Field<UObject*>(pc, PC_PlayerCamera);
        const std::string was = cam && eb.IsLiveObject(cam) ? FadeFields(cam) : std::string("no camera");
        Parms::ClientSetCameraFade cf{};
        cf.bEnableFading = 1;
        cf.FadeColor[3] = 255;                  // FColor B, G, R, A: black
        cf.FadeAlpha[0] = cf.FadeAlpha[1] = 1.0f;
        cf.FadeTime = 0.25f;
        const bool ok = eb.Call(pc, "ClientSetCameraFade", "PlayerController", &cf);
        if (ok && cam && eb.IsLiveObject(cam)) Field<float>(cam, Camera_FadeAmount) = 1.0f;
        done += std::string(done.empty() ? "" : ", ") + (ok ? "the camera faded out (it was: " + was + ")" : std::string("ClientSetCameraFade FAILED"));
    }
    // v0.21.37 (me3-qa 001998): `hold` leaves it up (no after-scene check), so StuckWatch's orphan-fade can be seen (V2136-1)
    if (hold) {
        Log("WorldSync: camstate break: " + (done.empty() ? std::string("nothing changed") : done) +
            "; held: no after-scene check (a load or a scene's own fade clears it); now: " + CameraState());
        return;
    }
    const double now = EngineBridge::NowMs();
    m_sceneEndMs = now;
    m_sceneEndNextMs = now + 1500.0;
    m_sceneEndViewFixed = m_sceneEndBlackFixed = m_sceneEndFadeFixed = false;
    Log("WorldSync: camstate break: " + (done.empty() ? std::string("nothing changed") : done) + "; the after-scene check runs from 1.5 s to 12 s" +
        (NetManager::Get().IsClient() ? "" : " (on clients only: we aren't one, so nothing will put it back)") + "; now: " + CameraState());
}

// v0.21.162 (E3934-1, me3-qa 003940): the host's Shepard, moved on by the end of Cit004's car scene, touched a stream trigger on
// our screen, and our own game unloaded 280CarScene 0.4 s after the host's scene ended, before our later copy of it had. Its last
// ops (BioSeqAct_SetActive_2: the squad active again; BlackScreen_0 -> BioToggleCinematicMode_0: off) never ran, so Liara and EDI
// stayed hidden here and Liara neither walked nor shot.
// v0.21.163 (003945: the same line came after the scene had ended the normal way, whose last step moves the player into the trigger;
// and 003917: the host still had the level, so ours was put back, freshly loaded, with its scene not running): the steps are checked
// in both cases, and only what is still undone is done.
void WorldSync::NoteLevelUnloaded(const std::string& level, const char* who, bool gone) {
    EngineBridge& eb = EngineBridge::Get();
    if (!NetManager::Get().IsClient() || !eb.InMission()) return;
    const double now = EngineBridge::NowMs();
    bool squadOff = false;
    std::string state;
    if (!CutsceneWatch::Get().SceneCutByUnload(level, now, gone, squadOff, state)) return;
    m_sceneCutSquad = squadOff || (m_sceneCutSquad && m_sceneCutMs > 0 && now - m_sceneCutMs < kSceneCutMaxMs);
    m_sceneCutMs = now;
    m_sceneCutLevel = level;
    Log("WorldSync: " + level + " was unloaded (" + who + ") during its cutscene here or right after it (its matinee: " + state + ")" +
        (squadOff ? "; it had switched actors off" : "") + "; once the host's scene is over we check that its last steps ran");
}

int WorldSync::ShowSquadAfterCut() {
    EngineBridge& eb = EngineBridge::Get();
    int n = 0;
    for (int id = 0; id < 256; ++id) {
        if (!GetSquadmateInfo(static_cast<SquadmateID>(id))) continue;
        APawn* p = SquadManager::Get().FindCompanion(static_cast<SquadmateID>(id));
        if (!p || !eb.IsLiveObject(p) || eb.IsPendingKill(p) || !SquadManager::Get().IsPartyPawn(p)) continue;
        const uint32_t f1 = Field<uint32_t>(p, Actor_Flags25C), f2 = Field<uint32_t>(p, Actor_Flags260);
        if (!(f1 & Actor_bHidden)) continue;
        Parms::SetActive a{ 1u };
        const bool ok = eb.Call(p, "SetActive", "Actor", &a);
        const bool still = (Field<uint32_t>(p, Actor_Flags25C) & Actor_bHidden) != 0;
        if (still) {
            Parms::SetHidden sh{ 0 };
            eb.Call(p, "SetHidden", "Actor", &sh);
        }
        char line[220];
        snprintf(line, sizeof(line), "WorldSync: %s was still switched off by the cut scene of %s; SetActive(true) %s%s; flags %08X/%08X -> %08X/%08X",
                 eb.NameWithNumber(p).c_str(), m_sceneCutLevel.c_str(), ok ? "called" : "FAILED", still ? ", still hidden: shown" : "",
                 f1, f2, Field<uint32_t>(p, Actor_Flags25C), Field<uint32_t>(p, Actor_Flags260));
        Log(line);
        ++n;
    }
    return n;
}

void WorldSync::SceneEndTick(double now) {
    EngineBridge& eb = EngineBridge::Get();
    if (now < m_sceneEndNextMs) return;
    const bool cut = m_sceneCutMs > 0 && now - m_sceneCutMs < kSceneCutMaxMs && now - std::max(m_sceneCutMs, m_sceneEndMs) < kSceneCutKeepMs;   // v0.21.163
    m_sceneEndNextMs = now + (cut ? 250.0 : 1000.0);
    const double since = now - m_sceneEndMs;
    UObject* cpc = eb.PC();
    const bool cine = eb.InMission() && cpc && eb.IsLiveObject(cpc) && eb.IsA(cpc, "BioPlayerController") && eb.CurrentGameMode() == 8 &&
                      (Field<uint32_t>(cpc, PC_Flags77C) & PC_bCinematicMode) != 0;
    if (since > (cine ? 40000.0 : 12000.0) || !NetManager::Get().IsClient() || !eb.WorldSettled()) { m_sceneEndMs = 0; m_leftCineMs = 0; return; }
    // v0.21.161 (E3934-1): the host's scene is over, but our own chain never switched its cinematic mode off (its level went, or its
    // last ops didn't run): no combat HUD, the scene's view, the squadmate back only after 80 s. With no scene or conversation left
    // on either screen for 3 s it is ended the game's own way (as BioSeqAct_BioToggleCinematicMode's "Disable" does).
    if ((cine || cut) && !m_remoteDialogue.active && !LocalConversationRunning() && !CutsceneWatch::Get().SceneOfLevelRuns("", now) &&
        !MissionIntro::Get().ClientIntroBusy()) {
        if (m_leftCineMs <= 0) m_leftCineMs = now;
        else if (now - m_leftCineMs >= (cut ? 500.0 : 3000.0)) {
            if (cine) {
            Parms::SetCinematicMode p{};
            p.bInCinematicMode = 0; p.bAffectsHUD = 1; p.bAffectsMovement = 1; p.bAffectsTurning = 1; p.bAffectsButtons = 1;
            const bool ok = eb.Call(cpc, "SetCinematicMode", "BioPlayerController", &p);
            // v0.21.162: the "off" of a scene's own op also draws the squad's weapons (SFXGame, BioPlayerController.SetCinematicMode)
            Parms::NoParms np{};
            eb.Call(cpc, "SquadDrawWeapons", "BioPlayerController", &np);
            char line[200];
            snprintf(line, sizeof(line), "WorldSync: the host's scene ended %.1f s ago and no scene runs here, but our cinematic mode was still on; ended it: %s, game mode now %d",
                     since / 1000.0, ok ? "called" : "FAILED", eb.CurrentGameMode());
            Log(line);
            }
            if (cut) {
                const int shown = m_sceneCutSquad ? ShowSquadAfterCut() : 0;   // v0.21.162
                if (!cine && !shown) Log("WorldSync: the scene of " + m_sceneCutLevel + " left nothing undone (cinematic mode off, no squad member hidden)");
            }
            m_sceneCutMs = 0;
            m_sceneCutSquad = false;
            m_leftCineMs = 0;
            m_sceneEndMs = now;              // the camera, black screen and fade checks below get their full window now
        }
    } else m_leftCineMs = 0;
    // our own scene, the host's conversation or anything else that owns the camera here: not now (the window runs on)
    SquadManager& sm = SquadManager::Get();
    if (m_remoteDialogue.active || LocalConversationRunning() || eb.CurrentGameMode() != 0 || sm.ClientLent() ||
        !sm.HostSpecialSection().empty() || CutsceneWatch::Get().HubWatching() || MissionIntro::Get().ClientIntroBusy())
        return;
    UObject* pc = eb.PC();
    APawn* me = eb.PlayerPawn();
    if (!pc || !me || !eb.IsLiveObject(pc) || !eb.IsLiveObject(me)) return;
    UObject* cam = Field<UObject*>(pc, PC_PlayerCamera);
    UObject* vt = Field<UObject*>(pc, PC_ViewTarget);
    const std::string before = CameraState();
    std::string fixes;
    if (vt != me && vt != pc && !WalkBodies::Get().Active()) {
        const bool again = m_sceneEndViewFixed;
        eb.SetViewTarget(me);
        m_sceneEndViewFixed = true;
        fixes += std::string(again ? "the view target was taken again; " : "") + "view target back on our " + eb.NameWithNumber(me) +
                 (Field<UObject*>(pc, PC_ViewTarget) == me ? "" : " (REFUSED)");
    }
    float alpha = 0.0f;
    int mode = -1;
    if (!m_sceneEndBlackFixed && BlackScreenUp(&alpha, &mode) && since >= 2500.0) {
        Parms::BlackScreenHide h{ 1u, 1.0f };
        const bool ok = eb.Call(m_blackScreen, "Hide", "BioSFHandler_BlackScreen", &h);
        m_sceneEndBlackFixed = true;
        fixes += std::string(fixes.empty() ? "" : ", ") + (ok ? "our black screen lifted" : "our black screen: Hide FAILED");
    }
    if (!m_sceneEndFadeFixed && cam && eb.IsLiveObject(cam) && Field<float>(cam, Camera_FadeAmount) > 0.5f && since >= 2500.0) {
        Parms::ClientSetCameraFade cf{};
        cf.bEnableFading = 0;
        const bool ok = eb.Call(pc, "ClientSetCameraFade", "PlayerController", &cf);
        // v0.18.32 (WORKLIST_2026-10-28b E1): turning fading off leaves FadeAmount where it was, and the game's HUD draws
        // at 1 - FadeAmount whether fading is on or not
        Field<float>(cam, Camera_FadeAmount) = 0.0f;
        m_sceneEndFadeFixed = true;
        fixes += std::string(fixes.empty() ? "" : ", ") + (ok ? "the camera fade turned off (" + FadeFields(cam) + ")" : std::string("the camera fade: FAILED"));
    }
    if (fixes.empty()) {
        if (since < 2500.0 && m_sceneEndLogs < 60) { ++m_sceneEndLogs; Log("WorldSync: the host's scene ended; our camera: " + before); }
        return;
    }
    if (m_sceneEndFixes++ < 40) {
        char head[96];
        snprintf(head, sizeof(head), "WorldSync: the host's scene ended %.1f s ago; ", since / 1000.0);
        Log(head + fixes + "; it was: " + before);
    }
}

// v0.21.256: the host turns streaming states on or off itself; the clients follow through the host's state list
bool WorldSync::HostSetStreamStates(const std::vector<std::string>& names, bool on, std::string& how) {
    EngineBridge& eb = EngineBridge::Get();
    UObject* wi = eb.WorldInfo();
    if (!NetManager::Get().IsHost() || !wi || !eb.IsA(wi, "BioWorldInfo")) { how = "no world"; return false; }
    bool any = false;
    for (const std::string& name : names) {
        FNameRaw fn{};
        std::string from;
        if (!eb.FindName(name.c_str(), fn) && !StateNameFromTriggers(name, fn, from)) { how += " " + name + "(no such name here)"; continue; }
        Parms::SetStreamingState s{ fn, on ? 1u : 0u };
        const bool ok = eb.Call(wi, "SetStreamingState", "BioWorldInfo", &s);
        any = any || ok;
        how += " " + name + (!ok ? "(FAILED)" : on ? "(on)" : "(off)");
    }
    const std::string retouch = any ? RetouchStreamTriggers() : std::string();
    if (any) how += retouch.empty() ? "; triggers retouched" : "; no retouch: " + retouch;
    return any && retouch.empty();
}

// v0.21.259 (E591-1): takes levels out of the "only load" list of a state in our world's stream triggers. A trigger touched with that state hides a
// level on the list that another trigger shows. The list only gets shorter (the last entry takes the place); a reload brings the trigger back whole.
int WorldSync::DropFromLoadOnly(const char* state, const std::vector<std::string>& levels) {
    EngineBridge& eb = EngineBridge::Get();
    UClass* cls = eb.FindClass("BioTriggerStream");
    TArray<UObject*>* objs = eb.GObjects();
    if (!cls || !objs || !objs->Data || !eb.WorldInfo()) return 0;
    int dropped = 0;
    ClassScan is(cls);
    for (int32_t i = 0; i < objs->Count; ++i) {
        UObject* o = objs->Data[i];
        if (!o || !is.Is(o) || eb.IsPendingKill(o)) continue;
        if (Field<UObject*>(o, Actor_WorldInfo) != eb.WorldInfo() || strncmp(eb.Name(o), "Default__", 9) == 0) continue;
        auto& st = Field<TArray<uint8_t>>(o, BioTriggerStream_StreamingStates);
        if (!st.Data || st.Count <= 0 || st.Count > 64) continue;
        for (int s = 0; s < st.Count; ++s) {
            uint8_t* e = st.Data + static_cast<size_t>(s) * BioStreamingState_Size;
            if (_stricmp(eb.FNameToString(*reinterpret_cast<const FNameRaw*>(e + BioStreamingState_StateName)).c_str(), state) != 0) continue;
            auto& load = *reinterpret_cast<TArray<FNameRaw>*>(e + BioStreamingState_LoadChunkNames);
            if (!load.Data || load.Count <= 0 || load.Count > 256) continue;
            for (int k = load.Count - 1; k >= 0; --k) {
                const std::string name = eb.FNameToString(load.Data[k]);
                bool ours = false;
                for (const std::string& l : levels) ours = ours || _stricmp(l.c_str(), name.c_str()) == 0;
                if (!ours) continue;
                load.Data[k] = load.Data[load.Count - 1];
                --load.Count;
                ++dropped;
                Log("WorldSync: " + eb.FullPath(o, 3) + " no longer only loads " + name + " in its state " + state);
            }
        }
    }
    return dropped;
}

bool WorldSync::StreamStateOn(const char* name) const {
    EngineBridge& eb = EngineBridge::Get();
    UObject* wi = eb.WorldInfo();
    if (!wi || !eb.IsA(wi, "BioWorldInfo")) return false;
    auto& states = Field<TArray<uint8_t>>(wi, BioWorldInfo_WorldStreamingStates);
    for (int i = 0; states.Data && i < std::min(states.Count, 256); ++i) {
        const uint8_t* e = states.Data + static_cast<size_t>(i) * WorldStreamingState_Size;
        if ((*reinterpret_cast<const uint32_t*>(e + WorldStreamingState_Flags) & 1u) &&
            _stricmp(eb.FNameToString(*reinterpret_cast<const FNameRaw*>(e + WorldStreamingState_Name)).c_str(), name) == 0) return true;
    }
    return false;
}

// v0.21.240 (E4544-1, me3-qa 004558: James missing from a shot of the clone's epilogue): the names are on here now, or the host has had
// them on in this world (it may be past them already).
bool WorldSync::HostHadStates(const std::vector<std::string>& names) const {
    EngineBridge& eb = EngineBridge::Get();
    UObject* wi = eb.WorldInfo();
    if (!wi || !eb.IsA(wi, "BioWorldInfo")) return true;
    auto& states = Field<TArray<uint8_t>>(wi, BioWorldInfo_WorldStreamingStates);
    for (const std::string& want : names) {
        bool had = false;
        if (m_hostNamedEpoch == eb.WorldEpoch())
            for (const std::string& h : m_hostNamedStates) if (_stricmp(h.c_str(), want.c_str()) == 0) { had = true; break; }
        for (int i = 0; !had && states.Data && i < std::min(states.Count, 256); ++i) {
            const uint8_t* e = states.Data + static_cast<size_t>(i) * WorldStreamingState_Size;
            had = (*reinterpret_cast<const uint32_t*>(e + WorldStreamingState_Flags) & 1u) &&
                  _stricmp(eb.FNameToString(*reinterpret_cast<const FNameRaw*>(e + WorldStreamingState_Name)).c_str(), want.c_str()) == 0;
        }
        if (!had) return false;
    }
    return true;
}

bool WorldSync::HoldStreamStateOp(UObject* op) {
    EngineBridge& eb = EngineBridge::Get();
    if (!op || !NetManager::Get().IsHandshaken()) return false;
    const int32_t off = eb.PropertyOffset(eb.ClassOf(op), "StatesToSet");   // TArray<FName>
    if (off <= 0) return false;
    auto& set = Field<TArray<FNameRaw>>(op, static_cast<size_t>(off));
    StreamHold h{ op, eb.FullPath(op, 12), {}, EngineBridge::NowMs(), eb.WorldEpoch(), {} };
    for (int i = 0; set.Data && i < std::min(set.Count, 32); ++i) {
        const std::string name = eb.FNameToString(set.Data[i]);
        if (!name.empty() && name != "None") h.names.push_back(name);
    }
    if (h.names.empty() || HostHadStates(h.names) || m_streamStateHolds.size() >= 16) return false;
    for (const StreamHold& o : m_streamStateHolds) if (o.op == op) return true;   // waits already
    static int s_logs = 0;
    if (s_logs++ < 40) {
        std::string list;
        for (const std::string& n : h.names) list += " " + n;
        Log("WorldSync: " + h.path + " turns on" + list + ", which the host hasn't had on yet: its next ops wait for it (1.5 s at most)");
    }
    m_streamStateHolds.push_back(std::move(h));
    return true;
}

bool WorldSync::StreamHoldIn(const std::string& opPath) const {
    const std::string level = opPath.substr(0, opPath.find('.'));
    for (const StreamHold& h : m_streamStateHolds)
        if (h.epoch == EngineBridge::Get().WorldEpoch() && _stricmp(h.path.substr(0, h.path.find('.')).c_str(), level.c_str()) == 0) return true;
    return false;
}

void WorldSync::ReleaseStreamStateHolds(double now) {
    if (m_streamStateHolds.empty()) return;
    EngineBridge& eb = EngineBridge::Get();
    std::vector<StreamHold> due, keep;
    for (StreamHold& h : m_streamStateHolds) {
        if (h.epoch != eb.WorldEpoch() || !eb.IsLiveObject(h.op) || eb.IsPendingKill(h.op) || !eb.IsA(h.op, "BioSeqAct_SetStreamingState")) continue;
        if (eb.FullPath(h.op, 12) != h.path) continue;   // v0.21.244 (E4567-2): another op at its address
        bool go = now - h.sinceMs >= 1500.0 || HostHadStates(h.names);
        // v0.21.241 (E4562-1): the host is past this step already and had its states on too briefly to send them
        if (!go) {
            if (UObject* beyond = CutsceneWatch::Get().HostStartBeyond(h.op, now, 600.0, h.seen)) {
                go = true;
                Log("WorldSync: " + h.path + ": the host has already started " + eb.NameWithNumber(beyond) + " behind it; no more waiting");
            }
        }
        (go ? due : keep).push_back(std::move(h));
    }
    m_streamStateHolds.swap(keep);                       // before the starts: they may hold the next op
    for (const StreamHold& h : due) {
        int started = 0;
        auto& outs = Field<TArray<uint8_t>>(h.op, SeqOp_OutputLinks);
        if (outs.Data && outs.Count > 0) {
            struct Next { UObject* op; int32_t input; };
            std::vector<Next> next;
            auto& links = Field<TArray<uint8_t>>(outs.Data, SeqOutputLink_Links);
            for (int i = 0; links.Data && i < std::min(links.Count, 16); ++i) {
                const uint8_t* l = links.Data + static_cast<size_t>(i) * SeqOutputInputLink_Stride;
                next.push_back({ *reinterpret_cast<UObject* const*>(l + SeqOutputInputLink_LinkedOp), *reinterpret_cast<const int32_t*>(l + SeqOutputInputLink_InputLinkIdx) });
            }
            for (const Next& n : next) {
                if (!n.op || !eb.IsLiveObject(n.op) || eb.IsPendingKill(n.op)) continue;
                Parms::ForceActivateInput f{ n.input };
                if (!eb.Call(n.op, "ForceActivateInput", "SequenceOp", &f)) continue;
                CutsceneWatch::Get().NoteStartedHere(n.op, now);
                ++started;
            }
        }
        static int s_logs = 0;
        if (s_logs++ < 40)
            Log("WorldSync: " + h.path + ": " + (HostHadStates(h.names) ? "the host has its states on" : "the host's states didn't come") + " after " +
                std::to_string(static_cast<int>(now - h.sinceMs)) + " ms; started its " + std::to_string(started) + " next op(s)");
    }
}

void WorldSync::ClientTick(double now) {
    ReleaseStreamStateHolds(now);                        // v0.21.240
    EngineBridge& eb = EngineBridge::Get();
    DifficultyTick();
    if (eb.InGame()) ApplyDialogueChoices(now);
    if (eb.InGame()) CatchUpConversation(now);
    if (eb.InMission()) InputWatchdog(now);
    if (eb.InMission()) StandLevelTick(now);   // v0.18.21b (S5)
    if (eb.InMission()) VehicleWatchTick(now); // v0.18.79
    if (eb.InGame()) StreamingSanityTick(now); // v0.18.22b (S2)
    if (eb.InGame() && m_remoteCinematic) { SceneCameraLog(now); BlackScreenTick(now); }
    else if (eb.InGame() && m_sceneEndMs > 0) SceneEndTick(now);   // v0.18.28 (A1)
    if (!m_pendingTransition.empty()) {
        if (SameMap(eb.MapName(), m_pendingTransition)) {
            m_pendingTransition.clear();
        } else if (eb.InGame() && now - m_lastTransitionMs > 20000.0) {
            m_lastTransitionMs = now;
            GameState::Get().SetStatus("Following host to " + m_pendingTransition + "...");
            std::string m = m_pendingTransition;
            SaveSync::Get().ExpectWorldChange("following the host to " + m);
            eb.ExecuteConsoleCommand(L"open " + std::wstring(m.begin(), m.end()));
        }
    }
    if (now - m_lastLocalStreamScanMs > 250.0) { m_lastLocalStreamScanMs = now; LogLocalStreamingChanges(); }   // v0.17.0: was 1 s
    BoundaryHoldTick(now);
    // Re-apply the latest host world state once our map matches and our load has settled.
    if (!m_pendingStreaming.empty() && now >= m_pendingRetryMs) {
        m_pendingRetryMs = now + 250.0;
        std::vector<uint8_t> copy;
        copy.swap(m_pendingStreaming);
        ApplyStreaming(copy.data(), copy.size());
    }
}

void WorldSync::BoundaryHoldTick(double now) {
    EngineBridge& eb = EngineBridge::Get();
    const bool eligible = SquadManager::Get().IsPossessing() && eb.InMission() && eb.WorldSettled() && eb.PC() &&
                          GameState::Get().Settings().streamingSync.load() && !WalkBodies::Get().Active();
    const std::string pending = eligible ? eb.StreamingPendingLevel() : std::string();
    if (m_holdLevel.empty()) {
        if (pending.empty()) return;
        // v0.18.8b (WORKLIST_2026-10-22c M1: Player 2's game streamed BioA_ProMar_230Trans in and out on its own 14 times in
        // 20 s, each a 80-130 ms hold): no hold for a level the host doesn't have loaded (our game's own streaming), and
        // no second hold for the same level within 5 s
        auto host = m_hostLevelState.find(pending);
        const bool hostHasIt = host != m_hostLevelState.end() && (host->second & 1);
        auto ended = m_holdEndedMs.find(pending);
        const bool recent = ended != m_holdEndedMs.end() && now - ended->second < 5000.0;
        if (!hostHasIt || recent) {
            if (!m_holdSkipLogged[pending + (hostHasIt ? "+r" : "+h")]) {
                m_holdSkipLogged[pending + (hostHasIt ? "+r" : "+h")] = true;
                Log("WorldSync: no hold for " + pending + " (" + (hostHasIt ? "held for it less than 5 s ago" : "the host doesn't have it loaded: our own streaming") + ")");
            }
            return;
        }
        m_holdLevel = pending;
        m_holdSinceMs = now;
        m_holdPc = eb.PC();
        Parms::BoolParm b{ 1u };
        eb.Call(m_holdPc, "IgnoreMoveInput", "PlayerController", &b);
        Log("WorldSync: holding our squadmate at the edge of " + m_holdLevel + " while it loads here (5 s at most)");
    }
    if (!eligible || eb.PC() != m_holdPc) { ReleaseBoundaryHold(!eligible ? "no longer controlling a squadmate in a mission" : "new controller"); return; }
    // v0.18.4 (WORKLIST_2026-10-20d S2.1, "input stickiness around doors and transitions": each client was held ~40
    // times, mostly the full 20 s, waiting for the host to arrive): hold only while the level is still loading here,
    // never to wait for the host, and at most 5 s. The hold only ignores movement input; it never moves the pawn.
    const std::string status = "Hold on: " + (pending.empty() ? m_holdLevel : pending) + " is still loading.";
    if (pending.empty()) { ReleaseBoundaryHold("loaded"); return; }
    if (now - m_holdSinceMs > 5000.0) { ReleaseBoundaryHold("5 s passed"); return; }
    if (status != m_holdStatus) { m_holdStatus = status; GameState::Get().SetStatus(status); }
}

void WorldSync::ReleaseBoundaryHold(const char* why) {
    if (m_holdLevel.empty()) return;
    EngineBridge& eb = EngineBridge::Get();
    if (m_holdPc && eb.PC() == m_holdPc && !eb.IsPendingKill(m_holdPc)) {
        Parms::BoolParm b{ 0u };
        eb.Call(m_holdPc, "IgnoreMoveInput", "PlayerController", &b);
    }
    m_holdEndedMs[m_holdLevel] = EngineBridge::NowMs();
    Log("WorldSync: released the hold at " + m_holdLevel + " (" + why + ", after " +
        std::to_string(static_cast<int>(EngineBridge::NowMs() - m_holdSinceMs)) + " ms)");
    if (!m_holdStatus.empty()) GameState::Get().SetStatus("Go ahead.");
    m_holdLevel.clear();
    m_holdPc = nullptr;
    m_holdStatus.clear();
}

void WorldSync::HostFractureHit(UObject* actor, const FVector& hit, const FVector& momentum) {
    NetManager& net = NetManager::Get();
    if (!net.IsHost() || net.ConnectedClientCount() == 0 || m_applyingFracture) return;
    const double now = EngineBridge::NowMs();
    double& last = m_fractureSentMs[actor];
    if (now - last < 80.0) return;                     // a burst of pellets: one hit per frame or so is enough
    last = now;
    EngineBridge& eb = EngineBridge::Get();
    FractureHitPacket p{};
    const std::string path = eb.FullPath(actor, 12);
    CopyToField(p.path, path);
    p.pathHash = Fnv1a32(p.path);
    p.hitX = hit.X; p.hitY = hit.Y; p.hitZ = hit.Z;
    p.momX = momentum.X; p.momY = momentum.Y; p.momZ = momentum.Z;
    net.Broadcast(CH_WORLD, p, true);
    if (m_fractureLogs++ < 20) Log("WorldSync: " + path + " (fractured mesh) was hit; told the clients");
}

// ===========================================================================
// v0.18.90 (6 Nov session report 11, the Grunt mission ~23:20: "destroying webbing and spore pods isn't synced in either
// direction"). The webs are SFXPlaceable_Generic (80 armour; the visible, colliding mesh is the placeable itself), the
// pods are SFXPlaceable_RachniEgg. A placeable dies inside its own TakeDamage (script to script, never ProcessEvent), so
// bIsDestroyed is watched on every screen. The host's web kills already fired SFXSeqEvt_PlaceableDestroyed on the client
// (KismetSync), which shows the burnt copy, but the client's own placeable stayed whole, collision included.
// ===========================================================================
bool WorldSync::PlaceableDestroyedNow(const UObject* pl) const {
    return (Field<uint32_t>(pl, PlaceableBase_Flags314) & PlaceableBase_bIsDestroyed) != 0;
}

WorldSync::PlaceRef* WorldSync::PlaceRefOf(UObject* pl) {
    for (auto& r : m_placeables) if (r.pl == pl) return &r;
    return nullptr;
}

void WorldSync::ScanPlaceables() {
    EngineBridge& eb = EngineBridge::Get();
    m_placeScanMs = EngineBridge::NowMs();
    UClass* cls = eb.FindClass("SFXPlaceableBase");
    TArray<UObject*>* objs = eb.GObjects();
    if (!cls || !objs || !objs->Data) return;
    std::vector<PlaceRef> previous;
    previous.swap(m_placeables);
    ClassScan is(cls);
    for (int32_t i = 0; i < objs->Count; ++i) {
        UObject* o = objs->Data[i];
        if (!o || !is.Is(o) || eb.IsPendingKill(o)) continue;
        if (Field<UObject*>(o, Actor_WorldInfo) != eb.WorldInfo()) continue;   // archetypes / other worlds
        if (strncmp(eb.Name(o), "Default__", 9) == 0) continue;
        PlaceRef r{ o, i, PlaceableDestroyedNow(o), false };   // a new one: its state now is the baseline (nothing sent)
        for (const auto& p : previous)
            if (p.pl == o && p.index == i) { r.destroyed = p.destroyed; r.applied = p.applied; break; }
        m_placeables.push_back(r);
    }
}

void WorldSync::PlaceableTick(double now) {
    EngineBridge& eb = EngineBridge::Get();
    NetManager& net = NetManager::Get();
    if (!eb.InMission() || !eb.WorldSettled() || now - m_placeTickMs < 250.0) return;
    if (!m_placeHudPath.empty() && now >= m_placeHudAtMs) {   // v0.21.67 (V2165-1): the second look, 1.5 s on
        const std::string path = m_placeHudPath;
        m_placeHudPath.clear();
        UObject* pl = eb.FindObjectByPath(path, "SFXPlaceableBase");
        if (pl && !eb.IsPendingKill(pl)) CombatSync::Get().DropHudTargetOf(pl, "1.5 s after the placeable was destroyed on another's word");
    }
    const bool host = net.IsHost();
    if (host ? net.ConnectedClientCount() == 0 : !(net.IsClient() && net.IsHandshaken())) return;
    // a client's own kill counts only on the host's map (our world is the host's)
    if (!host && _stricmp(HostMap().c_str(), eb.MapName().c_str()) != 0) return;
    m_placeTickMs = now;
    if (now - m_placeScanMs > 10000.0) ScanPlaceables();
    UClass* cls = eb.FindClass("SFXPlaceableBase");
    if (!cls) return;
    for (auto& r : m_placeables) {
        if (!r.pl) continue;
        if (!eb.IsLiveAt(r.pl, r.index) || eb.IsPendingKill(r.pl) || !eb.IsA(r.pl, cls)) { r.pl = nullptr; continue; }
        const bool d = PlaceableDestroyedNow(r.pl);
        if (d == r.destroyed) continue;
        r.destroyed = d;
        if (!d) continue;                                   // ResetPlaceable (a checkpoint): nothing to send
        if (r.applied) { r.applied = false; continue; }     // we destroyed it for the network
        FractureHitPacket p{};
        p.flags = kFractureHitPlaceable;
        const std::string path = eb.FullPath(r.pl, 12);
        CopyToField(p.path, path);
        p.pathHash = Fnv1a32(p.path);
        const FVector at = eb.Location(static_cast<AActor*>(r.pl));
        p.hitX = at.X; p.hitY = at.Y; p.hitZ = at.Z;
        if (host) net.Broadcast(CH_WORLD, p, true);
        else net.SendToHost(CH_WORLD, p, true);
        if (m_placeLogs++ < 60)
            Log("WorldSync: " + std::string(eb.Name(eb.ClassOf(r.pl))) + " " + path + " was destroyed here; " +
                (host ? "told the clients" : "asked the host to destroy it too"));
    }
}

bool WorldSync::DestroyPlaceableHere(UObject* pl, bool authority) {
    EngineBridge& eb = EngineBridge::Get();
    // as a simulated proxy (Role 1) PlaceableDestroyed plays its effects and fires its Kismet event but skips the egg's area
    // damage and swarmer (ROLE_Authority only); SetDestroyed (not simulated, skipped as a proxy) runs after, with our Role back
    // v0.21.65 (R2518-1, me3-qa 002518: the host's 'Webbing / Armor' target bar stayed up after the client burnt the web): the game's
    // own kill comes from TakeDamage at health 0 (BioD_KroGru_500Grunt.txt #650); PlaceableDestroyed alone leaves the health full, and
    // the HUD hides a target's bar only at ~0 health (SFXGame.txt #45040 UpdateTargetStatusVisibility). ResetPlaceable refills it.
    const bool zeroed = eb.SetHealth(reinterpret_cast<APawn*>(pl), 0.0f);
    if (!zeroed && m_placeLogs < 60) Log("WorldSync: placeable " + eb.NameWithNumber(pl) + ": its health could not be set to 0 (no damage module)");
    const uint8_t oldRole = Field<uint8_t>(pl, Actor_Role);
    if (!authority) Field<uint8_t>(pl, Actor_Role) = kRoleSimulatedProxy;
    bool ok = eb.Call(pl, "PlaceableDestroyed", "SFXPlaceableBase", nullptr);
    Field<uint8_t>(pl, Actor_Role) = oldRole;
    if (!authority) ok = eb.Call(pl, "SetDestroyed", "SFXPlaceableBase", nullptr) && ok;
    return ok && PlaceableDestroyedNow(pl);
}

void WorldSync::HandlePlaceable(const FractureHitPacket& p, uint8_t fromSlot) {
    EngineBridge& eb = EngineBridge::Get();
    if (!eb.WorldSettled() || !eb.InMission()) return;
    const std::string who = fromSlot ? "Player " + std::to_string(fromSlot + 1) + "'s" : std::string("the host's");
    const std::string path = SafeString(p.path);
    UObject* pl = eb.FindObjectByPath(path, "SFXPlaceableBase");
    if (!pl || eb.IsPendingKill(pl)) { if (m_placeLogs++ < 60) Log("WorldSync: " + who + " destroyed placeable " + path + " isn't here"); return; }
    if (PlaceableDestroyedNow(pl)) { if (m_placeLogs++ < 60) Log("WorldSync: " + who + " destroyed placeable " + path + ": already destroyed here"); return; }
    if (!fromSlot) {   // client: our watch must not send it back
        if (PlaceRef* r = PlaceRefOf(pl)) r->applied = true;
        else {
            ScanPlaceables();
            if (PlaceRef* r2 = PlaceRefOf(pl)) { r2->applied = true; r2->destroyed = false; }
        }
    }
    // host: the game's own way (the egg's blast damage and swarmer happen here, the truth); PlaceableTick sends it to everyone
    const bool ok = DestroyPlaceableHere(pl, fromSlot != 0);
    // v0.21.67 (V2165-1, 002538: the host's bar stayed up, full, after the client burnt the web; health 0 alone didn't hide
    // it): a target the game picked before the kill may stay selected (the bar hides only with no target, or no name and ~0
    // health, SFXGame.txt #45040). Drop it now and look again 1.5 s on; the log says which target the HUD held.
    CombatSync::Get().DropHudTargetOf(pl, "placeable destroyed on another's word");
    m_placeHudPath = path;
    m_placeHudAtMs = EngineBridge::NowMs() + 1500.0;
    if (m_placeLogs++ < 60)
        Log("WorldSync: destroyed " + std::string(eb.Name(eb.ClassOf(pl))) + " " + eb.NameWithNumber(pl) + " as " + who + " was" +
            (fromSlot ? " (with authority: its own damage and spawns)" : " (as a proxy: effects only)") + ": " + (ok ? "OK" : "FAILED"));
}

void WorldSync::ProbePlaceable(const std::string& args) {
    EngineBridge& eb = EngineBridge::Get();
    std::string verb = args, filter;
    const size_t sp = args.find(' ');
    if (sp != std::string::npos) { verb = args.substr(0, sp); filter = args.substr(sp + 1); }
    if (verb != "list" && verb != "kill" && verb != "apply") {
        Log("WorldSync: placeable: list [filter] | kill <filter> (the game's way, with authority) | apply <filter> (as a client applies the host's)");
        return;
    }
    ScanPlaceables();
    std::string want = filter;
    for (char& c : want) c = static_cast<char>(tolower(static_cast<unsigned char>(c)));
    int shown = 0;
    for (auto& r : m_placeables) {
        const std::string path = eb.FullPath(r.pl, 12);
        std::string low = path;
        for (char& c : low) c = static_cast<char>(tolower(static_cast<unsigned char>(c)));
        if (!want.empty() && low.find(want) == std::string::npos) continue;
        if (verb == "list") {
            if (shown++ < 80) {
                const FVector at = eb.Location(static_cast<AActor*>(r.pl));
                char b[120];
                snprintf(b, sizeof(b), " at %.0f,%.0f,%.0f, role %u, %s", at.X, at.Y, at.Z, Field<uint8_t>(r.pl, Actor_Role),
                         PlaceableDestroyedNow(r.pl) ? "DESTROYED" : "whole");
                Log("WorldSync: placeable " + std::string(eb.Name(eb.ClassOf(r.pl))) + " " + path + b);
            }
            continue;
        }
        if (PlaceableDestroyedNow(r.pl)) continue;
        if (verb == "apply") r.applied = true;
        const bool ok = DestroyPlaceableHere(r.pl, verb == "kill");
        Log("WorldSync: placeable " + verb + " " + path + ": " + (ok ? "destroyed" : "FAILED") +
            (verb == "kill" ? " (the watch sends it in a session)" : " (not sent)"));
        return;
    }
    Log("WorldSync: placeable " + verb + ": " + std::to_string(shown) + " shown of " + std::to_string(m_placeables.size()) +
        (verb == "list" ? "" : " (no whole one matched)"));
}

void WorldSync::HandleFractureHit(const FractureHitPacket& p, uint8_t fromSlot) {
    EngineBridge& eb = EngineBridge::Get();
    if (!std::isfinite(p.hitX) || !std::isfinite(p.hitY) || !std::isfinite(p.hitZ) || !eb.WorldSettled()) return;
    if (!std::isfinite(p.momX) || !std::isfinite(p.momY) || !std::isfinite(p.momZ)) return;
    const std::string who = fromSlot ? "Player " + std::to_string(fromSlot + 1) + "'s" : std::string("the host's");
    UObject*& actor = m_fractureCache[p.pathHash];
    if (!actor || eb.IsPendingKill(actor)) actor = eb.FindObjectByPath(SafeString(p.path), "FracturedStaticMeshActor");
    if (!actor) { if (m_fractureLogs++ < 20) Log("WorldSync: " + who + " fractured mesh " + SafeString(p.path) + " isn't here"); return; }
    const float strength = std::min(FVector(p.momX, p.momY, p.momZ).Size(), 2000.0f);
    Parms::BreakOffPartsInRadius b{ { p.hitX, p.hitY, p.hitZ }, 48.0f, strength, 1u };
    m_applyingFracture = true;
    const bool ok = eb.Call(actor, "BreakOffPartsInRadius", "FracturedStaticMeshActor", &b);
    m_applyingFracture = false;
    if (fromSlot) NetManager::Get().Broadcast(CH_WORLD, p, true, fromSlot);   // the other clients break it too
    if (m_fractureLogs++ < 20) Log("WorldSync: broke " + eb.NameWithNumber(actor) + " where " + who + " broke: " + (ok ? "OK" : "FAILED") +
                                   (fromSlot ? "; told the other clients" : ""));
}

// v0.18.73 (QA review O3, ARCHITECTURE §5w "not built": glass a client shot never broke on the host): our own shot (its
// instigator is our PlayerController) broke a fractured mesh in our world; the host breaks it where we did.
void WorldSync::ClientFractureHit(UObject* actor, const FVector& hit, const FVector& momentum, UObject* instigator) {
    NetManager& net = NetManager::Get();
    EngineBridge& eb = EngineBridge::Get();
    if (!net.IsClient() || !net.IsHandshaken() || !instigator || instigator != eb.PC() || !eb.WorldSettled()) return;
    const double now = EngineBridge::NowMs();
    double& last = m_fractureSentMs[actor];
    if (now - last < 80.0) return;
    last = now;
    FractureHitPacket p{};
    const std::string path = eb.FullPath(actor, 12);
    CopyToField(p.path, path);
    p.pathHash = Fnv1a32(p.path);
    p.hitX = hit.X; p.hitY = hit.Y; p.hitZ = hit.Z;
    p.momX = momentum.X; p.momY = momentum.Y; p.momZ = momentum.Z;
    net.SendToHost(CH_WORLD, p, true);
    if (m_fractureLogs++ < 20) Log("WorldSync: our shot hit " + path + " (fractured mesh); told the host");
}

// Diagnostic: what the client's OWN game streams in or out (Kismet, triggers, menus), as opposed
// to what we applied from the host. Stage 2 needs this to see what starts a local scripted flow.
void WorldSync::LogLocalStreamingChanges() {
    std::vector<SubLevelEntry> now;
    CollectStreaming(now);
    std::string names;
    int changed = 0;
    for (const SubLevelEntry& e : now) {
        const std::string name = SafeString(e.packageName);
        const uint8_t st = StreamState(e.shouldBeLoaded != 0, e.shouldBeVisible != 0);
        auto it = m_localStreaming.find(name);
        if (it != m_localStreaming.end() && it->second == st) continue;
        const bool first = it == m_localStreaming.end();
        m_localStreaming[name] = st;
        if (first && !m_localStreamingBaselined) continue;
        names += " " + name + (e.shouldBeVisible ? "(+vis)" : e.shouldBeLoaded ? "(+load)" : "(-)");
        if (e.shouldBeLoaded || e.shouldBeVisible) m_ownStreamLoadMs[name] = EngineBridge::NowMs();   // v0.11.0: our game wants it
        // v0.18.4 (WORKLIST_2026-10-20d S1.2): in a mission our game never takes away a level the host has (loaded, or
        // visible): it goes back at once, and doesn't count as our own change (which deferred the host's state).
        auto host = m_hostLevelState.find(name);
        const bool reduces = host != m_hostLevelState.end() &&
                             ((!e.shouldBeLoaded && (host->second & 1)) || (!e.shouldBeVisible && (host->second & 2)));
        // v0.21.262 (E233-2, me3-qa RUNT2 000233: stars instead of the cabin after the dream): in a hub too while we watch the host's scene
        const bool hubScene = !EngineBridge::Get().InMission() && NetManager::Get().IsClient() && CutsceneWatch::Get().HubWatching();
        if (!hubScene) m_hubPutBack.erase(name);   // our own game decides about it again
        if (reduces && (hubScene || EngineBridge::Get().InMission()) && GameState::Get().Settings().streamingSync.load() && RestoreHostLevel(name, host->second)) {
            if (hubScene && (host->second & 2)) m_hubPutBack.insert(name);
            names += "[put back: the host has it]";
            if (!first && !e.shouldBeLoaded) NoteLevelUnloaded(name, "our own game; put back", false);   // v0.21.163
            m_localStreaming[name] = host->second;
            ++changed;
            continue;
        }
        m_localChangeMs[name] = EngineBridge::NowMs();   // v0.17.0: our game owns this level for kOwnChangeHoldMs
        if (!first && !e.shouldBeLoaded) NoteLevelUnloaded(name, "our own game");   // v0.21.162
        ++changed;
    }
    if (!m_localStreamingBaselined) {
        m_localStreamingBaselined = true;
        Log("WorldSync: local streaming at start of " + EngineBridge::Get().MapName() + ": " + std::to_string(now.size()) + " levels");
        return;
    }
    if (changed && m_localStreamLogsThisWorld < 40) {
        ++m_localStreamLogsThisWorld;
        Log("WorldSync: local game changed " + std::to_string(changed) + " streaming levels" +
            (EngineBridge::Get().WorldSettled() ? ":" : " (still loading):") + names);
    }
}

// v0.18.4 (S1.2): a level the host has, back to the host's state here (LevelStreamingStatusChanged, as ApplyStreaming does).
bool WorldSync::RestoreHostLevel(const std::string& name, uint8_t hostState) {
    EngineBridge& eb = EngineBridge::Get();
    if (!eb.WorldInfo() || !eb.PC()) return false;
    auto& levels = Field<TArray<UObject*>>(eb.WorldInfo(), WorldInfo_StreamingLevels);
    for (int j = 0; levels.Data && j < levels.Count && j < 512; ++j) {
        UObject* lvl = levels.Data[j];
        if (!lvl || !SameMap(eb.FNameToString(Field<FNameRaw>(lvl, LevelStreaming_PackageName)), name)) continue;
        Parms::LevelStreamingStatusChanged p{ lvl, (hostState & 1) ? 1u : 0u, (hostState & 2) ? 1u : 0u, 0u };
        return eb.Call(eb.PC(), "LevelStreamingStatusChanged", "PlayerController", &p);
    }
    return false;
}

int WorldSync::StreamInLevel(const std::string& package, const char* why) {
    EngineBridge& eb = EngineBridge::Get();
    if (!eb.WorldInfo() || !eb.PC() || package.empty()) return -1;
    auto& levels = Field<TArray<UObject*>>(eb.WorldInfo(), WorldInfo_StreamingLevels);
    for (int j = 0; levels.Data && j < levels.Count && j < 512; ++j) {
        UObject* lvl = levels.Data[j];
        if (!lvl || !SameMap(eb.FNameToString(Field<FNameRaw>(lvl, LevelStreaming_PackageName)), package)) continue;
        const uint32_t f = Field<uint32_t>(lvl, LevelStreaming_Flags);
        if ((f & LevelStreaming_bShouldBeLoaded) && (f & LevelStreaming_bShouldBeVisible)) return 0;
        Parms::LevelStreamingStatusChanged p{ lvl, 1u, 1u, 0u };
        const bool ok = eb.Call(eb.PC(), "LevelStreamingStatusChanged", "PlayerController", &p);
        m_localStreaming[eb.FNameToString(Field<FNameRaw>(lvl, LevelStreaming_PackageName))] = StreamState(true, true);
        Log("WorldSync: streamed in " + package + " for " + why + ": " + (ok ? "asked" : "FAILED"));
        return 1;
    }
    return -1;
}

int WorldSync::ShowHostVisibleLevels(const char* why) {
    EngineBridge& eb = EngineBridge::Get();
    std::string left;
    if (!eb.WorldInfo() || !eb.PC() || !eb.WorldSettled()) return 0;
    auto& levels = Field<TArray<UObject*>>(eb.WorldInfo(), WorldInfo_StreamingLevels);
    int n = 0;
    std::string names;
    for (int j = 0; levels.Data && j < levels.Count && j < 512; ++j) {
        UObject* lvl = levels.Data[j];
        if (!lvl) continue;
        const std::string name = eb.FNameToString(Field<FNameRaw>(lvl, LevelStreaming_PackageName));
        auto host = m_hostLevelState.find(name);
        if (host == m_hostLevelState.end() || !(host->second & 2)) continue;     // the host doesn't show it
        const uint32_t f = Field<uint32_t>(lvl, LevelStreaming_Flags);
        if ((f & LevelStreaming_bShouldBeLoaded) && (f & LevelStreaming_bShouldBeVisible)) continue;
        // v0.21.286 (E466-1, RUNT2 000466): our game is taking it away; asked back meanwhile, the engine adds a level it no longer has (the Eva
        // chase crash, exe+0x8bddd1). The host's list brings it once that is over
        if (!(f & LevelStreaming_bShouldBeLoaded)) {
            const auto lc = m_localChangeMs.find(name);
            const double ago = lc == m_localChangeMs.end() ? -1.0 : EngineBridge::NowMs() - lc->second;
            const bool still = Field<UObject*>(lvl, LevelStreaming_LoadedLevel) != nullptr, pending = (f & LevelStreaming_bHasLoadRequestPending) != 0;
            if (still || pending || (ago >= 0 && ago < kOwnChangeHoldMs)) {
                left += " " + name + " (" + (ago >= 0 ? "changed by our game " + std::to_string(static_cast<int>(ago)) + " ms ago" : std::string("not changed by our game")) +
                        (still ? ", still here" : "") + (pending ? ", loading or unloading" : "") + ")";
                continue;
            }
        }
        Parms::LevelStreamingStatusChanged p{ lvl, 1u, 1u, 0u };
        eb.Call(eb.PC(), "LevelStreamingStatusChanged", "PlayerController", &p);
        m_localStreaming[name] = StreamState(true, true);
        names += " " + name;
        ++n;
    }
    if (n) Log(std::string("WorldSync: ") + why + ": showed the host's visible levels we didn't show:" + names);
    if (!left.empty()) Log(std::string("WorldSync: ") + why + ": not asked back while our game takes them away:" + left);
    return n;
}

std::vector<std::string> WorldSync::VisibleLevelList() const {
    EngineBridge& eb = EngineBridge::Get();
    std::vector<std::string> out;
    if (!eb.WorldInfo()) return out;
    auto& levels = Field<TArray<UObject*>>(eb.WorldInfo(), WorldInfo_StreamingLevels);
    for (int j = 0; levels.Data && j < levels.Count && j < 512; ++j)
        if (UObject* lvl = levels.Data[j])
            if (Field<uint32_t>(lvl, LevelStreaming_Flags) & LevelStreaming_bIsVisible)
                out.push_back(eb.FNameToString(Field<FNameRaw>(lvl, LevelStreaming_PackageName)));
    return out;
}

std::string WorldSync::VisibleLevelsHere() const {
    std::string out;
    for (const std::string& n : VisibleLevelList()) {
        if (out.size() >= 600) break;
        out += (out.empty() ? "" : " ") + n;
    }
    return out;
}

void WorldSync::ApplyStreaming(const uint8_t* data, size_t size) {
    EngineBridge& eb = EngineBridge::Get();
    if (!GameState::Get().Settings().streamingSync.load() || !eb.WorldInfo() || !eb.PC()) return;
    SubLevelStreamingHeader h;
    memcpy(&h, data, sizeof(h));
    // v0.18.15 (L6.3, the Normandy summit never started on clients: its level never came in): the host's level states are
    // kept in hubs too, where its streaming isn't applied, so a host scene can bring in what it needs
    if (SameMap(SafeString(h.mapName), eb.MapName())) {
        auto* all = reinterpret_cast<const SubLevelEntry*>(data + sizeof(SubLevelStreamingHeader));
        for (uint8_t i = 0; i < h.count && sizeof(SubLevelStreamingHeader) + (i + 1) * sizeof(SubLevelEntry) <= size; ++i)
            m_hostLevelState[SafeString(all[i].packageName)] = StreamState(all[i].shouldBeLoaded != 0, all[i].shouldBeVisible != 0);
        for (auto it = m_hubPutBack.begin(); it != m_hubPutBack.end();) {   // v0.21.262: the host let it go, so do we
            const auto hs = m_hostLevelState.find(*it);
            if (hs != m_hostLevelState.end() && (hs->second & 2)) { ++it; continue; }
            const uint8_t st = hs == m_hostLevelState.end() ? static_cast<uint8_t>(0) : hs->second;
            const bool ok = RestoreHostLevel(*it, st);
            m_localStreaming[*it] = st;
            Log("WorldSync: " + *it + ", put back for the host's scene, " + ((st & 1) ? "is hidden" : "goes") + " again as on the host: " + (ok ? "OK" : "FAILED"));
            it = m_hubPutBack.erase(it);
        }
    }
    if (WalkBodies::Get().Active() && !WalkBodies::Get().MissionWalk()) return;   // v0.21.251: London's levels are the host's
    if (!eb.WorldSettled()) {                           // never during our own load
        m_pendingStreaming.assign(data, data + size);
        return;
    }
    const std::string hostMap = SafeString(h.mapName);
    if (!SameMap(hostMap, eb.MapName())) {
        m_pendingStreaming.assign(data, data + size);   // try again when we are on the same map
        return;
    }
    // v0.18.6 (WORKLIST_2026-10-21 T1.2, Player 2 froze at 17:31:20 applying "BioA_ProMar(-) BioD_ProMar(-) BioP_Global(-)
    // BioSnd_ProMar(-)", sent while the host's own load of Save_0004 was still settling): while the host changes worlds
    // its streaming is dropped here; it re-sends every 3 s once both worlds are the same again.
    if (SaveSync::Get().HostWorldChanging()) {
        m_pendingStreaming.clear();
        if (m_streamDropLogEpoch != eb.WorldEpoch()) { m_streamDropLogEpoch = eb.WorldEpoch(); Log("WorldSync: the host is changing worlds (a save load): its streaming is ignored until we follow"); }
        return;
    }
    auto* entries = reinterpret_cast<const SubLevelEntry*>(data + sizeof(SubLevelStreamingHeader));
    for (uint8_t i = 0; i < h.count; ++i)               // v0.17.0 (P1.2): what the host has, for the boundary hold
        m_hostLevelState[SafeString(entries[i].packageName)] = StreamState(entries[i].shouldBeLoaded != 0, entries[i].shouldBeVisible != 0);
    auto& levels = Field<TArray<UObject*>>(eb.WorldInfo(), WorldInfo_StreamingLevels);
    if (!levels.Data || levels.Count <= 0) return;
    // v0.17.0 (P1.1): see what our own game changed since the last scan before touching anything (one owner per level),
    // and wait while any level here is still loading or unloading (the 22:09 crash came while our game streamed
    // 125Elevator/205ALiaraIntro in and out and we applied the host's 210/220/230). After kMaxWholeDeferMs only the
    // pending levels themselves wait.
    LogLocalStreamingChanges();
    const double nowMs = EngineBridge::NowMs();
    std::string pendingNames;
    for (int j = 0; j < levels.Count && j < 512; ++j)
        if (UObject* lvl = levels.Data[j])
            if (Field<uint32_t>(lvl, LevelStreaming_Flags) & LevelStreaming_bHasLoadRequestPending)
                pendingNames += " " + eb.FNameToString(Field<FNameRaw>(lvl, LevelStreaming_PackageName));
    if (!pendingNames.empty()) {
        if (m_deferSinceMs <= 0) {
            m_deferSinceMs = nowMs;
            Log("WorldSync: host streaming waits: our game is still loading/unloading" + pendingNames);
        }
        if (nowMs - m_deferSinceMs < kMaxWholeDeferMs) { m_pendingStreaming.assign(data, data + size); return; }
    } else if (m_deferSinceMs > 0) {
        Log("WorldSync: our streaming settled after " + std::to_string(static_cast<int>(nowMs - m_deferSinceMs)) + " ms; applying the host's");
        m_deferSinceMs = 0;
    }
    bool deferred = false;
    int changed = 0;
    std::string names;
    for (uint8_t i = 0; i < h.count; ++i) {
        const std::string want = SafeString(entries[i].packageName);
        bool found = false;
        for (int j = 0; j < levels.Count && j < 512; ++j) {
            UObject* lvl = levels.Data[j];
            if (!lvl || !SameMap(eb.FNameToString(Field<FNameRaw>(lvl, LevelStreaming_PackageName)), want)) continue;
            found = true;
            const uint32_t f = Field<uint32_t>(lvl, LevelStreaming_Flags);
            const bool loaded = (f & LevelStreaming_bShouldBeLoaded) != 0;
            const bool visible = (f & LevelStreaming_bShouldBeVisible) != 0;
            // v0.18.26 (WORKLIST_0540 R1: an injected `state=hide` logged nothing): a one-entry list (an `inject stream`)
            // that changes nothing says so
            if (h.count == 1 && loaded == (entries[i].shouldBeLoaded != 0) && visible == (entries[i].shouldBeVisible != 0))
                Log("WorldSync: host streaming for " + want + " is already as here (" + (loaded ? visible ? "loaded, visible" : "loaded, hidden" : "unloaded") + ")");
            if (loaded != (entries[i].shouldBeLoaded != 0) || visible != (entries[i].shouldBeVisible != 0)) {
                // v0.17.0 (P1.1): a level mid-load, or one our own game changed moments ago, is not touched this time.
                std::string wait;
                if (f & LevelStreaming_bHasLoadRequestPending) wait = "still loading/unloading here";
                else {
                    auto lc = m_localChangeMs.find(want);
                    if (lc != m_localChangeMs.end() && nowMs - lc->second < kOwnChangeHoldMs) wait = "our game changed it just now";
                }
                if (!wait.empty()) {
                    deferred = true;
                    if (m_deferWhy[want] != wait) { m_deferWhy[want] = wait; Log("WorldSync: host change to " + want + " deferred: " + wait); }
                    break;
                }
                if (m_deferWhy.erase(want)) Log("WorldSync: deferred host change to " + want + " applied");
                // v0.11.0 (two-PC crashes 20:32 and 20:48: the client walked ahead, its game streamed the next
                // area in, and the host's state kept unloading it): loads and shows always follow the host;
                // an unload or hide waits while our character stands in that level, while it is still loading,
                // or for 20 s after our own game loaded it. The host re-sends its state every 3 s.
                const bool reduces = (loaded && !entries[i].shouldBeLoaded) || (visible && !entries[i].shouldBeVisible);
                if (reduces) {
                    std::string why;
                    // v0.18.6 (T1.2): the map's own base levels (BioP_Global, Bio?_<map>) and always-loaded levels are
                    // never unloaded or hidden from here.
                    UObject* loadedLevel = Field<UObject*>(lvl, LevelStreaming_LoadedLevel);
                    APawn* mine = SquadManager::Get().PossessedPawn() ? SquadManager::Get().PossessedPawn() : eb.PlayerPawn();
                    auto own = m_ownStreamLoadMs.find(want);
                    if (IsBaseLevel(want, eb.MapName()) || eb.IsA(lvl, "LevelStreamingAlwaysLoaded")) why = "a base level of the map (never unloaded from the host)";
                    else if (f & LevelStreaming_bHasLoadRequestPending) why = "it is still loading here";
                    // v0.18.125 (GalaxyHelm): we fly our own galaxy map; its levels stay while it is open
                    else if (m_keepGalaxyLevels && (want.find("GalaxyMap") != std::string::npos || want.find("galaxymap") != std::string::npos)) why = "we fly our own galaxy map";
                    else if (mine && loadedLevel && Field<UObject*>(mine, Object_Outer) == loadedLevel) why = "our character is in it";
                    else if (loadedLevel && StoodIn(loadedLevel, nowMs)) why = "our character stands in it (or did less than 15 s ago)";   // v0.18.21b (S5)
                    // v0.18.8b (WORKLIST_2026-10-22c S2: the Liara intro was black on clients for ~20 s while this grace kept
                    // their own levels): the grace is for walking ahead, not for the host's scenes
                    else if (own != m_ownStreamLoadMs.end() && EngineBridge::NowMs() - own->second < 20000.0 && !m_remoteCinematic && !m_remoteDialogue.active)
                        why = "our game loaded it less than 20 s ago";
                    // v0.21.70 (the user's two-PC run, 12 Dec, and me3-qa 002676: the client's Liara walked into the cave ahead of the host's
                    // Shepard, who stayed at the camp; the host's streaming unloaded BioA_KroGru_250Cave / biod_krogru_250cave as soon as
                    // the 20 s above ran out, and she fell through where its floor had been): the host's game streams for the host's spot.
                    // A level our own game loaded stays, up to 2 minutes after our game last asked for it, while our character is over
                    // 2500 units from the host's Shepard (outside the host's scenes and conversations, as above).
                    else if (own != m_ownStreamLoadMs.end() && EngineBridge::NowMs() - own->second < 120000.0 && !m_remoteCinematic && !m_remoteDialogue.active &&
                             mine && FarFromHostShepard(mine, 2500.0f))
                        why = "our game loaded it and our character is far from the host's Shepard (the host streams for its own spot)";
                    // v0.21.161 (E3934-1, me3-qa 003926-003934: the client stayed in cinematic mode after Cit004's car scene): our copy of a
                    // host cutscene runs up to 1.5 s behind; the host's unload took its level before the ops after the matinee ran
                    // (BlackScreen_0 -> BioToggleCinematicMode_0, off)
                    if (!entries[i].shouldBeLoaded) CutsceneWatch::Get().StopLateSceneOf(want);   // v0.21.229 (E4499-1)
                    if (why.empty() && CutsceneWatch::Get().SceneOfLevelRuns(want, nowMs)) {
                        SceneHold& sh = m_sceneHolds[want];
                        if (sh.sinceMs <= 0 || nowMs - sh.lastMs > 5000.0) sh.sinceMs = nowMs;
                        sh.lastMs = nowMs;
                        if (nowMs - sh.sinceMs < kSceneLevelHoldMs) why = "its cutscene still runs here";   // the host re-sends its list every 3 s
                    }
                    if (!why.empty()) {
                        if (m_streamHoldWhy[want] != why) {
                            m_streamHoldWhy[want] = why;
                            Log("WorldSync: kept " + want + (entries[i].shouldBeLoaded ? " visible" : " loaded") + " although the host " +
                                (entries[i].shouldBeLoaded ? "hid" : "unloaded") + " it: " + why);
                        }
                        break;
                    }
                    if (m_streamHoldWhy.erase(want)) Log("WorldSync: " + want + " follows the host again");
                }
                Parms::LevelStreamingStatusChanged p{ lvl, entries[i].shouldBeLoaded ? 1u : 0u,
                                                      entries[i].shouldBeVisible ? 1u : 0u, 0u };
                eb.Call(eb.PC(), "LevelStreamingStatusChanged", "PlayerController", &p);
                m_localStreaming[want] = StreamState(entries[i].shouldBeLoaded != 0, entries[i].shouldBeVisible != 0);
                if (!entries[i].shouldBeLoaded) NoteLevelUnloaded(want, "the host's list");   // v0.21.162
                names +=" " + want + (entries[i].shouldBeVisible ? "(+vis)" : entries[i].shouldBeLoaded ? "(+load)" : "(-)");
                ++changed;
            }
            break;
        }
        // v0.18.26: a host level with no entry here (a misspelt inject, or a level only the host's map has), once per world
        if (!found && m_streamUnknownLogged.insert(want).second)
            Log("WorldSync: the host's streaming names " + want + ", which isn't in this world's StreamingLevels (ignored)");
    }
    if (deferred) m_pendingStreaming.assign(data, data + size);   // v0.17.0: retried at 4 Hz (ClientTick)
    if (changed) {
        // Info level for the first few per world, so a test run shows what host streaming did here.
        const std::string msg = "WorldSync: applied " + std::to_string(changed) + " streaming changes from host:" + names;
        if (m_streamingLogsThisWorld < 20) { ++m_streamingLogsThisWorld; Log(msg); } else LogDebug(msg);
    }
}

// v0.18.21b (WORKLIST_2026-10-27 S5, 21:14: both clients were ahead of the host and its streaming hid
// BioD_ProMar_240ExteriorWalk under them for a second): four times a second, the level of the floor our character stands
// on (Actor.Base, an actor of that level) is remembered for 15 s.
void WorldSync::StandLevelTick(double now) {
    if (now - m_standCheckMs < 250.0) return;
    m_standCheckMs = now;
    EngineBridge& eb = EngineBridge::Get();
    APawn* mine = SquadManager::Get().PossessedPawn() ? SquadManager::Get().PossessedPawn() : eb.PlayerPawn();
    if (!mine || !eb.IsLiveObject(mine)) return;
    UObject* base = Field<UObject*>(mine, Actor_Base);
    if (!base || !eb.IsLiveObject(base) || eb.IsA(base, "Pawn")) return;
    UObject* level = Field<UObject*>(base, Object_Outer);
    if (!level || !eb.IsLiveObject(level) || !eb.IsA(level, "Level")) return;
    m_standLevels[level] = now;
    for (auto it = m_standLevels.begin(); it != m_standLevels.end();) it = now - it->second > 15000.0 ? m_standLevels.erase(it) : std::next(it);
    // v0.18.73 (QA review 6 Nov O1; 3 Nov session B1: 710Chase was unloaded under a far-behind client at 18:35:21, when the host's
    // shuttle-crash scene set new streaming states): S5's check sits in ApplyStreaming (the host's level requests) only, but since
    // v0.18.34 our own stream triggers pick the host's streaming states and change levels natively, past it. A client puts back
    // the level it stands in (or did less than 15 s ago) whatever asked to hide or unload it.
    if (!NetManager::Get().IsClient() || !eb.PC() || !eb.WorldSettled()) return;
    auto& levels = Field<TArray<UObject*>>(eb.WorldInfo(), WorldInfo_StreamingLevels);
    for (int j = 0; levels.Data && j < std::min(levels.Count, 512); ++j) {
        UObject* lvl = levels.Data[j];
        if (!lvl || !eb.IsLiveObject(lvl)) continue;
        UObject* loaded = Field<UObject*>(lvl, LevelStreaming_LoadedLevel);
        if (!loaded || !StoodIn(loaded, now)) continue;
        const uint32_t f = Field<uint32_t>(lvl, LevelStreaming_Flags);
        if ((f & LevelStreaming_bShouldBeLoaded) && (f & LevelStreaming_bShouldBeVisible)) continue;
        Parms::LevelStreamingStatusChanged p{ lvl, 1u, 1u, 0u };
        eb.Call(eb.PC(), "LevelStreamingStatusChanged", "PlayerController", &p);
        if (m_standKeepLogs < 30) {
            ++m_standKeepLogs;
            Log("WorldSync: " + eb.FNameToString(Field<FNameRaw>(lvl, LevelStreaming_PackageName)) + " was to be " +
                ((f & LevelStreaming_bShouldBeLoaded) ? "hidden" : "unloaded") +
                " while our character stands in it (or did less than 15 s ago); kept loaded and shown (our streaming, not the host's request)");
        }
    }
}

// v0.21.265 (E643-1, me3-qa RUNT 004643/004644: the client took Tuchanka's gun, the host on it or off it; its shots counted, but the host never
// saw it there, and both could sit on it): the gun has no prompt on a client; whoever got on it all the same is taken off, the game's own way.
void WorldSync::HostsGunTick(WatchedVehicle& w, double now) {
    EngineBridge& eb = EngineBridge::Get();
    if (!eb.IsA(w.v, "SFXVehicle_MountedGun")) return;
    const bool hosts = SquadManager::Get().GunIsHostsOnly();
    if (!hosts && !w.promptOff) return;
    auto& modules = Field<TArray<UObject*>>(w.v, Actor_Modules);
    UObject* sel = nullptr;
    for (int i = 0; modules.Data && i < std::min(modules.Count, 64) && !sel; ++i)
        if (modules.Data[i] && eb.IsA(modules.Data[i], "SFXSelectionModule")) sel = modules.Data[i];
    if (sel) {
        const bool on = (Field<uint32_t>(sel, SelectionModule_Flags) & SelectionModule_bTargetable) != 0;
        if (hosts && on) {                           // the level's script can switch it on again
            Parms::SetTargetable t{ 0u, 0u };
            const bool ok = eb.Call(sel, "SetTargetable", "SFXSelectionModule", &t);
            if (!w.promptOff) Log("WorldSync: " + eb.NameWithNumber(w.v) + " is the host's gun: no prompt for us" + (ok ? "" : " (SetTargetable FAILED)"));
            w.promptOff = true;
        } else if (!hosts) {
            Parms::SetTargetable t{ 1u, 0u };
            eb.Call(sel, "SetTargetable", "SFXSelectionModule", &t);
            w.promptOff = false;
            Log("WorldSync: " + eb.NameWithNumber(w.v) + " is ours to use again");
        }
    }
    UObject* d = Field<UObject*>(w.v, Vehicle_Driver);
    if (!hosts || !d || d != SquadManager::Get().PossessedPawn() || now < w.nextOffMs) return;
    w.nextOffMs = now + 2000.0;
    Parms::VehicleDriverLeave p{ 1u, 0u };
    const bool ok = eb.Call(w.v, "DriverLeave", "Vehicle", &p);
    GameState::Get().SetStatus("The mounted gun is the host's.");
    Log("WorldSync: we got on the host's gun " + eb.NameWithNumber(w.v) + "; taken off: " + (!ok ? "FAILED" : p.ReturnValue ? "OK" : "refused"));
}

void WorldSync::VehicleWatchTick(double now) {
    if (now - m_vehicleTickMs < 1000.0) return;
    m_vehicleTickMs = now;
    EngineBridge& eb = EngineBridge::Get();
    if (static_cast<uint64_t>(eb.WorldEpoch()) != m_vehicleEpoch) {
        m_vehicleEpoch = static_cast<uint64_t>(eb.WorldEpoch());
        m_vehicles.clear();
        m_vehicleScanMs = 0;
        m_vehicleLogs = 0;
    }
    if (now - m_vehicleScanMs > 10000.0) {   // vehicles a level or a factory adds (an Atlas spawned for a scene)
        m_vehicleScanMs = now;
        UClass* cls = eb.FindClass("Vehicle");
        TArray<UObject*>* objs = eb.GObjects();
        ClassScan is(cls);
        for (int32_t i = 0; cls && objs && objs->Data && i < objs->Count; ++i) {
            UObject* o = objs->Data[i];
            if (!o || !is.Is(o) || eb.IsPendingKill(o) || strncmp(eb.Name(o), "Default__", 9) == 0) continue;
            if (Field<UObject*>(o, Actor_WorldInfo) != eb.WorldInfo()) continue;
            bool known = false;
            for (const auto& w : m_vehicles) if (w.v == o) { known = true; break; }
            if (known) continue;
            m_vehicles.push_back(WatchedVehicle{ o, nullptr, 0 });
            if (m_vehicleLogs < 200) {
                ++m_vehicleLogs;
                const FVector at = eb.Location(static_cast<AActor*>(o));
                char line[160];
                snprintf(line, sizeof(line), " at (%.0f, %.0f, %.0f)", at.X, at.Y, at.Z);
                Log("WorldSync: vehicle " + eb.FullPath(o, 12) + " (" + eb.Name(eb.ClassOf(o)) + ")" + line + "; watching who drives it");
            }
        }
    }
    APawn* ourPawn = eb.PlayerPawn();
    APawn* ourSquad = SquadManager::Get().PossessedPawn();
    for (auto it = m_vehicles.begin(); it != m_vehicles.end();) {
        WatchedVehicle& w = *it;
        if (!eb.IsLiveObject(w.v) || eb.IsPendingKill(w.v)) { it = m_vehicles.erase(it); continue; }
        HostsGunTick(w, now);                    // v0.21.265
        UObject* d = Field<UObject*>(w.v, Vehicle_Driver);
        if (d && !eb.IsLiveObject(d)) d = nullptr;
        if (d != w.driver) {
            auto who = [&](UObject* p) -> std::string {
                if (!p) return "nobody";
                std::string s = eb.NameWithNumber(p) + " [" + eb.FNameToString(eb.TagOf(static_cast<AActor*>(p))) + "]";
                if (p == ourSquad) s += " (the squadmate we play)";
                else if (p == ourPawn) s += " (our Shepard)";
                return s;
            };
            if (m_vehicleLogs < 200) {
                ++m_vehicleLogs;
                Log("WorldSync: vehicle " + eb.NameWithNumber(w.v) + " driver: " + who(w.driver) + " -> " + who(d) +
                    (NetManager::Get().IsClient() ? " (here, on a client)" : " (here, on the host)"));
            }
            w.driver = d;
            w.nextSpotMs = now;
        }
        if (w.driver && now >= w.nextSpotMs && m_vehicleLogs < 200) {
            ++m_vehicleLogs;
            w.nextSpotMs = now + 5000.0;
            const FVector at = eb.Location(static_cast<AActor*>(w.v));
            const FRotator r = eb.Rotation(static_cast<AActor*>(w.v));
            char line[200];
            snprintf(line, sizeof(line), " driven: at (%.0f, %.0f, %.0f), yaw %d pitch %d", at.X, at.Y, at.Z, r.Yaw & 0xFFFF, r.Pitch & 0xFFFF);
            Log("WorldSync: vehicle " + eb.NameWithNumber(w.v) + line);
        }
        ++it;
    }
}

void WorldSync::StreamingSanityTick(double now) {
    if (now - m_sanityMs < 250.0) return;
    m_sanityMs = now;
    EngineBridge& eb = EngineBridge::Get();
    if (!eb.WorldInfo() || !eb.PC() || !eb.WorldSettled()) { m_noLevelSince.clear(); return; }
    auto& levels = Field<TArray<UObject*>>(eb.WorldInfo(), WorldInfo_StreamingLevels);
    std::unordered_map<UObject*, double> keep;
    for (int j = 0; levels.Data && j < std::min(levels.Count, 512); ++j) {
        UObject* lvl = levels.Data[j];
        if (!lvl || !eb.IsLiveObject(lvl)) continue;
        const uint32_t f = Field<uint32_t>(lvl, LevelStreaming_Flags);
        if (!(f & LevelStreaming_bShouldBeVisible) || (f & LevelStreaming_bIsVisible) || Field<UObject*>(lvl, LevelStreaming_LoadedLevel)) continue;
        if (f & LevelStreaming_bHasLoadRequestPending) continue;          // on its way
        auto it = m_noLevelSince.find(lvl);
        const double since = it != m_noLevelSince.end() ? it->second : now;
        if (since >= 0 && now - since < 2000.0) { keep.emplace(lvl, since); continue; }   // the engine starts a load within frames
        const std::string name = eb.FNameToString(Field<FNameRaw>(lvl, LevelStreaming_PackageName));
        // asked to be shown but not to be loaded, and no load came in 2 s: a forced visibility pass would add a null level
        if (!(f & LevelStreaming_bShouldBeLoaded) && NetManager::Get().IsClient()) {   // the host's game is the truth: it only logs
            Parms::LevelStreamingStatusChanged p{ lvl, 0u, 0u, 0u };
            eb.Call(eb.PC(), "LevelStreamingStatusChanged", "PlayerController", &p);
            if (m_sanityLogs++ < 30) Log("WorldSync: " + name + " was to be visible but not loaded (no level, no load coming); its visibility taken back (the Eva chase crash's state)");
            continue;
        }
        // to be loaded and shown, no level yet and no load request: logged once after 2 s (data for the crash)
        if (since >= 0) {
            if (m_sanityLogs++ < 30) Log("WorldSync: " + name + " is to be loaded and visible, but has no level and no load request after 2 s");
            keep.emplace(lvl, -1.0);                                     // logged; not again
            continue;
        }
        keep.emplace(lvl, -1.0);
    }
    m_noLevelSince.swap(keep);
}

// v0.21.70: our character is more than <units> from our copy of the host's Shepard (none known: not far)
bool WorldSync::FarFromHostShepard(APawn* mine, float units) const {
    EngineBridge& eb = EngineBridge::Get();
    APawn* shep = SquadManager::Get().HostShepardPuppet();
    if (!mine || !shep || shep == mine || !eb.IsLiveObject(shep) || eb.IsPendingKill(shep)) return false;
    return (eb.Location(shep) - eb.Location(mine)).Size() > units;
}

bool WorldSync::StoodIn(UObject* level, double now) const {
    auto it = m_standLevels.find(level);
    return it != m_standLevels.end() && now - it->second <= 15000.0;
}

void WorldSync::ApplyDoors(const uint8_t* data, size_t size) {
    if (!GameState::Get().Settings().doorSync.load() || (WalkBodies::Get().Active() && !WalkBodies::Get().MissionWalk())) return;   // v0.7.0: local on the Normandy
    EngineBridge& eb = EngineBridge::Get();
    if (!eb.WorldSettled()) return;                     // the host re-sends every door every 5 s
    const double now = EngineBridge::NowMs();
    if (DropDeadDoors() || m_doors.empty() || now - m_lastDoorScanMs > 10000.0) ScanDoors();
    DoorStateHeader h;
    memcpy(&h, data, sizeof(h));
    auto* entries = reinterpret_cast<const DoorStateEntry*>(data + sizeof(DoorStateHeader));
    int applied = 0, missing = 0;
    for (uint8_t i = 0; i < h.count; ++i) {
        auto it = std::find_if(m_doors.begin(), m_doors.end(), [&](const DoorRef& d) { return d.id == entries[i].doorNetID; });
        if (it == m_doors.end()) { ++missing; continue; }
        if (entries[i].state > EDS_DelayedActive) continue;
        if (Field<uint8_t>(it->door, Door_CurrentDoorState) == entries[i].state) continue;
        Parms::SetDoorState p{};
        p.ToState = entries[i].state;
        eb.Call(it->door, "SetDoorState", "SFXDoor", &p);
        ++applied;
    }
    // Doors we cannot match yet (sub-level still streaming in) are picked up by the host's
    // full door refresh every 5 s plus our periodic rescan.
    if (missing) LogDebug("WorldSync: " + std::to_string(missing) + " host doors not present locally yet");
    if (applied) LogDebug("WorldSync: applied " + std::to_string(applied) + " door states");
}

// ===========================================================================
// Difficulty (v0.6.0, roadmap stage 1 item 3): clients play on the host's difficulty, so damage
// reports measured on the client match the host's numbers. Runtime only; each world re-reads the
// profile, so this re-applies per world, and the client's own setting is never written.
// ===========================================================================
void WorldSync::SetHostDifficulty(uint8_t level) {
    const int v = level <= 4 ? level : -1;
    if (v != m_hostDifficulty && v >= 0) Log(std::string("WorldSync: host difficulty is ") + EngineBridge::DifficultyName(v));
    m_hostDifficulty = v;
}

void WorldSync::DifficultyTick() {
    EngineBridge& eb = EngineBridge::Get();
    if (!eb.WorldSettled()) return;
    const int cur = eb.GetDifficulty();
    if (cur < 0) return;
    if (eb.WorldEpoch() != m_diffEpoch) { m_diffEpoch = eb.WorldEpoch(); m_ownDifficulty = cur; }
    const bool want = GameState::Get().Settings().useHostDifficulty.load() && m_hostDifficulty >= 0;
    const int target = want ? m_hostDifficulty : m_ownDifficulty;
    if (target < 0 || cur == target) return;
    if (eb.SetDifficulty(target))
        Log(std::string("WorldSync: difficulty set to ") + EngineBridge::DifficultyName(target) + (want ? " (host)" : " (own)"));
}

void WorldSync::OnSessionEnded() {
    ReleaseBoundaryHold("session ended");   // v0.17.0 (P1.2)
    // v0.6.0: put the client's own difficulty back (the next world reads its profile anyway).
    EngineBridge& eb = EngineBridge::Get();
    if (m_ownDifficulty >= 0 && m_diffEpoch == eb.WorldEpoch() && eb.GetDifficulty() != m_ownDifficulty &&
        eb.SetDifficulty(m_ownDifficulty))
        Log(std::string("WorldSync: difficulty back to ") + EngineBridge::DifficultyName(m_ownDifficulty) + " (own)");
    m_hostDifficulty = -1;
    m_ownDifficulty = -1;
    m_diffEpoch = 0;
    MirrorCosmeticsRestore(true, "session ended");   // v0.21.15
    // A host cutscene in progress would otherwise leave input locked forever.
    if (m_remoteCinematic) EngineBridge::Get().SetInputLocked(false);
    m_remoteCinematic = false;
    m_sceneEndMs = 0;                           // v0.18.28 (A1)
    m_remoteDialogue = DialogueStatePacket{};
    m_trailResRef = 0;
    m_trailBase += static_cast<int64_t>(m_hostTrail.size());   // v0.21.274
    m_hostTrail.clear();
    m_hostTrailMs.clear();
    m_hostTrailLeftMs.clear();
    m_hostTrailLineEndMs.clear();
    m_choices.clear();
    m_appliedCtrl = nullptr;
    KeepWorldRunning(false);
    m_hostMap.clear();
    m_pendingTransition.clear();
    m_pendingStreaming.clear();
    m_lastAnnouncedMap.clear();
    m_awaitingMissionSave.clear();
}

// v0.21.15 (A1 hardening; coordinator 18 Nov, after the user's A1 note "combinations of this happen in a lot of cutscenes"): in a
// mission, a host scene this client does not run itself is only its camera here (CutsceneStateSync -> SetCameraPOV), and that
// camera then shows our own combat Shepard (a helmet, the wrong pose) and our combat HUD (17 Nov A1). After 1.5 s of that mirror
// with no scene or conversation of our own, both are hidden: the game's own switches, cosmetic only (BioWorldInfo.bKismetShowHUD,
// what Kismet's HUD toggle clears; HUD.bShowHUD; our PlayerController's pawn when it is a Shepard, SetHidden). Each is given back
// when the mirror ends, only if we changed it; our Shepard only once no scene of our own runs (a local scene may hide him itself).
void WorldSync::MirrorCosmeticsTick() {
    EngineBridge& eb = EngineBridge::Get();
    if (m_mirrorEpoch != eb.WorldEpoch()) {      // a new world: what we changed is gone with the old one
        m_mirrorEpoch = eb.WorldEpoch();
        m_mirrorWI = m_mirrorHud = m_mirrorPawn = nullptr;
        m_mirrorOnlySinceMs = 0;
        m_mirrorLogged = false;
    }
    const bool local = CutsceneWatch::LocalSceneRunning() || LocalConversationRunning();
    const bool mirror = NetManager::Get().IsClient() && m_remoteCinematic && eb.WorldSettled() && eb.InMission() && !local;
    if (!mirror) {
        m_mirrorOnlySinceMs = 0;
        // v0.21.32 (me3-qa 001941, V2120-3: during the container-fall lend our PlayerController possesses the host's Shepard copy;
        // it was hidden as "our Shepard" 0.6 s before our own copy of the scene started, and only the HUD came back, so the
        // host's Shepard was missing from the client's scene, his Tech Armor shell standing empty): our own scene runs the
        // host's Kismet, which shows him; the pawn comes back with the HUD (only if we hid it)
        if (m_mirrorWI || m_mirrorHud || m_mirrorPawn)
            MirrorCosmeticsRestore(true, local ? "a scene of our own runs now" : "the host's scene is over here");
        return;
    }
    const double now = EngineBridge::NowMs();
    if (m_mirrorOnlySinceMs == 0) { m_mirrorOnlySinceMs = now; return; }
    if (now - m_mirrorOnlySinceMs < 1500.0) return;   // our own copy of the scene usually starts within a second
    std::string did;
    UObject* wi = eb.WorldInfo();
    if (wi && eb.IsLiveObject(wi) && eb.IsA(wi, "BioWorldInfo")) {
        uint32_t& f = Field<uint32_t>(wi, BioWorldInfo_Flags9C8);
        if (f & BioWorldInfo_bKismetShowHUD) { f &= ~BioWorldInfo_bKismetShowHUD; m_mirrorWI = wi; did += " the HUD (Kismet switch)"; }
    }
    UObject* pc = eb.PC();
    UObject* hud = pc && eb.IsLiveObject(pc) ? Field<UObject*>(pc, PC_myHUD) : nullptr;
    if (hud && eb.IsLiveObject(hud) && eb.IsA(hud, "HUD")) {
        uint32_t& f = Field<uint32_t>(hud, HUD_Flags5A4);
        if (f & HUD_bShowHUD) { f &= ~HUD_bShowHUD; m_mirrorHud = hud; did += " the HUD (bShowHUD)"; }
    }
    UObject* me = reinterpret_cast<UObject*>(eb.PlayerPawn());
    if (me && eb.IsLiveObject(me) && !eb.IsPendingKill(me) && eb.IsA(me, "SFXPawn_Player") &&
        !(Field<uint32_t>(me, Actor_Flags25C) & Actor_bHidden)) {
        Parms::SetHidden h{ 1 };
        if (eb.Call(me, "SetHidden", "Actor", &h)) { m_mirrorPawn = me; did += " our Shepard " + eb.NameWithNumber(me); }
    }
    if (!did.empty() && !m_mirrorLogged) {
        m_mirrorLogged = true;
        Log("WorldSync: the host's scene isn't running here (only its camera, " +
            std::to_string(static_cast<int>((now - m_mirrorOnlySinceMs) / 1000.0)) + " s): hid" + did);
    }
}

void WorldSync::MirrorCosmeticsRestore(bool pawnToo, const char* why) {
    EngineBridge& eb = EngineBridge::Get();
    std::string did;
    if (m_mirrorWI && eb.IsLiveObject(m_mirrorWI) && eb.IsA(m_mirrorWI, "BioWorldInfo")) {
        Field<uint32_t>(m_mirrorWI, BioWorldInfo_Flags9C8) |= BioWorldInfo_bKismetShowHUD;
        did += " the HUD (Kismet switch)";
    }
    m_mirrorWI = nullptr;
    if (m_mirrorHud && eb.IsLiveObject(m_mirrorHud) && eb.IsA(m_mirrorHud, "HUD")) {
        Field<uint32_t>(m_mirrorHud, HUD_Flags5A4) |= HUD_bShowHUD;
        did += " the HUD (bShowHUD)";
    }
    m_mirrorHud = nullptr;
    if (pawnToo && m_mirrorPawn) {
        UObject* p = m_mirrorPawn;
        m_mirrorPawn = nullptr;
        if (eb.IsLiveObject(p) && !eb.IsPendingKill(p) && (Field<uint32_t>(p, Actor_Flags25C) & Actor_bHidden)) {
            Parms::SetHidden h{ 0 };
            if (eb.Call(p, "SetHidden", "Actor", &h)) did += " our Shepard";
            // v0.21.46 (automation item 5): the v0.21.32 fix holds: the pawn we hid for the host's scene shows again
            COOP_EXPECT_MSG(!(Field<uint32_t>(p, Actor_Flags25C) & Actor_bHidden), "V2132-1", eb.NameWithNumber(p) + " still hidden after " + why);
        }
    }
    m_mirrorLogged = false;
    if (!did.empty()) Log(std::string("WorldSync: ") + why + ": showed" + did + " again");
}

void WorldSync::OnCameraUpdated() {
    EngineBridge& eb = EngineBridge::Get();
    if (!m_remoteCinematic || !NetManager::Get().IsClient() || !eb.WorldSettled()) { m_ownSceneCamMs = 0; return; }
    // v0.21.158 (E3910-1, me3-qa 003910/003917/003921: the end of the clone's shot in Cit004's car scene showed Shepard's copy from
    // behind): that scene cuts between movies and live shots. While a movie plays, the host's camera is its gameplay view, and our
    // copy of the scene runs 1-2 s behind, so its live shot ended on that view. Our own scene's camera stays meanwhile, 5 s at most.
    UObject* pc = eb.PC();
    UObject* cam = pc && eb.IsLiveObject(pc) ? Field<UObject*>(pc, PC_PlayerCamera) : nullptr;
    UObject* vt = cam && eb.IsLiveObject(cam) ? Field<UObject*>(cam, Camera_ViewTargetActor) : nullptr;
    if (CutsceneWatch::Get().LateSceneCamera(vt)) { m_ownSceneCamMs = 0; return; }   // v0.21.160 (E3932-1)
    if (m_hostNoSceneCam) {
        if (vt && eb.IsLiveObject(vt) && !eb.IsPendingKill(vt) && eb.IsA(vt, "CameraActor")) {
            const double now = EngineBridge::NowMs();
            if (m_ownSceneCamMs == 0) {
                m_ownSceneCamMs = now;
                if (m_ownSceneCamLogs++ < 30) Log("WorldSync: the host's scene has no camera of its own now; ours stays on our scene's " + eb.NameWithNumber(vt));
            }
            if (now - m_ownSceneCamMs < 5000.0) return;
        } else m_ownSceneCamMs = 0;
    } else m_ownSceneCamMs = 0;
    eb.SetCameraPOV(m_camLoc, m_camRot, m_camFov);
}

} // namespace ME3Coop

namespace ME3Coop {

// ===========================================================================
// v0.10.0 (stage 6): dialogue voting. Clients vote with Ctrl+1..6 while the host's wheel is up; the
// host sees the votes and can pick at any time. After the setting's seconds a strict majority is
// picked on the host's wheel (QueueReply + SkipNode, as the clients' copies answer theirs); a tie or no
// votes leaves it to the host. Off by default (setting dialogueVoting).
// ===========================================================================

// v0.11.0 (two-PC: the host opened 4 votes, the client never saw one; its own setting was off): the
// host's setting decides; clients learn it from the dialogue state (protocol 424).
bool WorldSync::VotingOn() const {
    if (NetManager::Get().IsClient()) return m_remoteDialogue.voteSeconds > 0;
    return GameState::Get().Settings().dialogueVoting.load();
}

// v0.18.2 (P7, user request 2026-10-19): plain 1-6 vote while our own game is in conversation mode (the mirrored
// conversation runs here): SFXGameModeConversation binds no number keys (BioInput.xml; One-Six are PC_HotKey1-6 only
// in sfxgamemodedefault). Elsewhere plain digits would fire the hotbar powers, so Ctrl+1..6 stays, as it does for a
// digit one of our own [Keys] uses.
unsigned WorldSync::PlainVoteDigits() const {
    if (EngineBridge::Get().CurrentGameMode() != kGameModeConversation) return 0;
    return 0x3Fu & ~Config::PlainDigitClashes();
}
// v0.18.17 (M3): the replies on the host's wheel in its order (the available list is in ascending reply index order, and
// voteMask has a bit per index on it); returns how many.
int WorldSync::VoteOrder(const DialogueStatePacket& d, int* order) {
    int n = 0;
    for (int i = 0; i < d.numReplies && i < kMaxDialogueReplies; ++i)
        if (d.voteMask & (1u << i)) order[n++] = i;
    return n;
}

// v0.21.19 (DECISIONS 4f541bed): host: what its wheel shows now (UpdateConversationOptions filled it for this entry): `mask` has
// a bit per reply-list index on it, `investigateWheelPos` the wheel position of the Investigate entry (-1 none, or the
// sub-menu is open). False when the wheel's slots aren't this entry's (then the vote lists every available reply, as before).
// v0.21.56: a vote (or a sub-menu round) ends: its list must have matched the wheel's slots at some point
void WorldSync::VoteListSlotsCheck() {
    if (!m_voteListFellBack) return;
    m_voteListFellBack = false;
    COOP_EXPECT_MSG(false, "V2119-2", "the vote list stayed on every available reply: the host wheel's slots never matched entry " +
        std::to_string(m_voteEntry) + " while its vote was open");
}

bool WorldSync::HostWheelSlots(UObject* ctrl, uint16_t& mask, int& investigateWheelPos, int* returnWheelPos) const {
    mask = 0;
    investigateWheelPos = -1;
    if (returnWheelPos) *returnWheelPos = -1;
    EngineBridge& eb = EngineBridge::Get();
    UObject* h = m_convHandler;
    if (!ctrl || !h || !eb.IsLiveObject(h) || !eb.IsA(h, "BioSFHandler_Conversation")) return false;
    if (m_convHandlerResRef != ConversationResRef(ctrl) || m_convHandlerEntry != Field<int32_t>(ctrl, ConvController_CurrentEntry)) return false;
    auto& avail = Field<TArray<int32_t>>(ctrl, ConvController_CurrentReplyIndices);
    int shown = 0;
    for (int s = 0; s < ConvHandler_SlotCount; ++s) {
        const int32_t v = Field<int32_t>(h, ConvHandler_SlotsUsed + static_cast<size_t>(s) * sizeof(int32_t));
        if (v >= 0) {
            if (!avail.Data || v >= avail.Count) return false;          // not this wheel's slots
            const int32_t r = avail.Data[v];
            if (r >= 0 && r < kMaxDialogueReplies) { mask |= static_cast<uint16_t>(1u << r); ++shown; }
        } else if (v == ConvSlot_Investigate) {
            investigateWheelPos = s;
            ++shown;
        } else if (v == ConvSlot_Return) {          // v0.21.53: the sub-menu's Return (SelectConversationEntry: -2 closes the sub-menu)
            if (returnWheelPos) *returnWheelPos = s;
            ++shown;
        }
    }
    return shown > 0;
}

void WorldSync::HandleVote(uint8_t slot, const DialogueVotePacket& p) {
    if (!NetManager::Get().IsHost() || slot == 0 || slot >= kMaxPlayers || !VotingOn()) return;
    if (p.conversationResRef != m_voteResRef || p.entry != m_voteEntry || m_voteDone) {
        Log("WorldSync: Player " + std::to_string(slot + 1) + "'s vote came for another wheel; ignored");
        return;
    }
    if (p.reply >= m_lastDialogue.numReplies || p.reply >= kMaxDialogueReplies) return;
    if (!(m_lastDialogue.voteMask & (1u << p.reply))) {   // v0.21.220: sent before the wheel's change of level reached that player
        Log("WorldSync: Player " + std::to_string(slot + 1) + "'s vote for line " + std::to_string(p.reply + 1) + " isn't on the host's wheel now; ignored");
        return;
    }
    m_votes[slot] = p.reply;
    Log("WorldSync: Player " + std::to_string(slot + 1) + " votes for reply " + std::to_string(p.reply + 1) + " (" +
        SafeString(m_lastDialogue.replies[p.reply]) + ")");
}

// v0.18.37 (QA 000506: a client waiting at the main menu logged `the host's vote is open ...: our vote box shows 2 replies`):
// the host's wheel is only ours to vote on in a game world of our own, not at the main menu or while nothing is loaded
static bool ClientCanVote() {
    EngineBridge& eb = EngineBridge::Get();
    return eb.InGame() && _stricmp(eb.MapName().c_str(), "EntryMenu") != 0;
}

// In our scene: lent to it or a position in the last 10 s, and in a hub scene only its watchers.
bool WorldSync::VoterHere(uint8_t slot) const {
    const uint8_t hub = CutsceneWatch::Get().HubSceneMask();
    return NetManager::Get().IsSlotReady(slot) && (SquadManager::Get().LentToStory(slot) || SquadManager::Get().RemoteAgeMs(slot) < 10000.0) &&
           (!hub || (hub & (1u << slot)));
}

void WorldSync::VoteTick(double now) {
    NetManager& net = NetManager::Get();
    auto& c = GameState::Get().Settings();
    if (!VotingOn()) { m_voteEntry = -1; m_myVote = -1; return; }
    if (net.IsClient()) {
        const DialogueStatePacket& d = m_remoteDialogue;
        if (!d.active || d.numReplies < 2 || !d.voteOpen) { m_voteKeysDown = 0; return; }   // v0.15.0: only the host's open vote
        if (!ClientCanVote()) { m_voteKeysDown = 0; return; }                                 // v0.18.37: not at the main menu
        // v0.18.2: a hub scene we don't watch. v0.18.53 (3 Nov session, 18:40: "we keep walking (banner)" for the host's Liara
        // scene, then our own game played the same conversation and hid our wheel, and no vote box came): unless our game runs it
        m_voteLocalConv = LocalFullConversation() != nullptr;
        if (d.conversationResRef != m_myVoteResRef || d.currentEntry != m_myVoteEntry) {
            m_myVote = -1;
            m_myVoteResRef = d.conversationResRef;
            m_myVoteEntry = d.currentEntry;
            m_myVoteSeenMs = now;
            m_myVoteLoggedCount = -1;
            m_myVoteNoBoxLogged = false;
        }
        // v0.21.218: Investigate and Return keep the entry, and the host starts a new round: our old vote's line isn't there any more
        if (m_myVote >= 0 && (!(d.voteMask & (1u << m_myVote)) || SafeString(d.replies[m_myVote]) != m_myVoteText)) {
            Log("WorldSync: the host's wheel changed; our vote for " + m_myVoteText + " is cleared");
            m_myVote = -1;
        }
        const std::string voteWhere = "the host's vote is open on conversation " + std::to_string(d.conversationResRef) + " entry " + std::to_string(d.currentEntry);
        if (CutsceneWatch::Get().HubSceneNotWatching() && !m_voteLocalConv) {
            if (!m_myVoteNoBoxLogged) {
                m_myVoteNoBoxLogged = true;
                Log("WorldSync: " + voteWhere + ": no vote box here (we don't watch the host's scene)");
            }
            m_voteKeysDown = 0;
            return;
        }
        {
            // v0.18.18 (WORKLIST_2026-10-25c N4: no screenshot caught the box): say when the box goes up here. v0.21.49 (002130: "our vote
            // box shows 5 replies", then 20 ms later "we keep walking (banner)", so no box came): the line waits 250 ms for the host's
            // scene start and our watch decision, and logs again when the host's list changes
            int order[kMaxDialogueReplies];
            const int shownCount = VoteOrder(d, order);
            if (now - m_myVoteSeenMs >= 250.0 && shownCount != m_myVoteLoggedCount) {
                Log("WorldSync: " + voteWhere + ": our vote box " + (m_myVoteLoggedCount < 0 ? "shows " : "now shows ") + std::to_string(shownCount) +
                    " replies (" + std::to_string(d.voteSecondsLeft) + " s left" +
                    (SquadManager::Get().ClientLent() ? "; our squadmate is lent (the story banner shows when no scene does)" : "") + ")");
                m_myVoteLoggedCount = shownCount;
            }
        }
        if (d.conversationResRef != m_voteDeadResRef || d.currentEntry != m_voteDeadEntry) {
            m_voteDeadResRef = d.conversationResRef; m_voteDeadEntry = d.currentEntry; m_voteDeadLogged = 0;
        }
        // v0.18.17 (WORKLIST_2026-10-25b M3, 000296: on the wheel [1:26 2:28] the player pressed 1 twice and nothing was sent,
        // since key 1 was reply index 0): key n is the n-th reply on the host's wheel, in the order of its available list
        // (ascending reply indices: voteMask's set bits), and sends that reply's index.
        int order[kMaxDialogueReplies];
        const int count = VoteOrder(d, order);
        uint32_t down = 0, dead = 0;
        const unsigned plain = PlainVoteDigits();   // v0.18.2 (P7): plain 1-6 while our game is in the conversation too
        for (int k = 0; k < kMaxVoteKeys; ++k) {   // v0.18.70: digit keys 1-9 (16 replies fit the packet now)
            const uint32_t digit = static_cast<uint32_t>('1' + k);
            const bool pad = k < 6 && PadCombo::Down(PadCombo::kVote[k]);   // v0.18.77 (user decision 6 Nov: gamepad)
            if (pad || Gamepad::KeyDown(digit | kKeyCtrl) || ((plain & (1u << k)) && Gamepad::KeyDown(digit))) (k < count ? down : dead) |= 1u << k;
        }
        const uint32_t deadPressed = dead & ~m_voteDeadKeysDown;
        m_voteDeadKeysDown = dead;
        for (int k = 0; k < kMaxVoteKeys; ++k)
            if ((deadPressed & (1u << k)) && !(m_voteDeadLogged & (1u << k))) {
                m_voteDeadLogged |= 1u << k;
                Log("WorldSync: vote key " + std::to_string(k + 1) + ": no reply there (the host's wheel has " + std::to_string(count) + ")");
            }
        const uint32_t pressed = down & ~m_voteKeysDown;
        m_voteKeysDown = down;
        for (int k = 0; k < count; ++k) {
            if (!(pressed & (1u << k))) continue;
            const int i = order[k];
            DialogueVotePacket v{};
            v.reply = static_cast<uint8_t>(i);
            v.conversationResRef = d.conversationResRef;
            v.entry = d.currentEntry;
            net.SendToHost(CH_WORLD, v, true);
            m_myVote = i;
            m_myVoteText = SafeString(d.replies[i]);
            Log("WorldSync: we vote for reply " + std::to_string(i + 1) + " (" + SafeString(d.replies[i]) + ") with key " + std::to_string(k + 1));
            break;
        }
        return;
    }
    if (!net.IsHost() || net.ConnectedClientCount() == 0) return;
    UObject* ctrl = LocalFullConversation();
    auto* avail = ctrl ? &Field<TArray<int32_t>>(ctrl, ConvController_CurrentReplyIndices) : nullptr;
    const bool wheel = ctrl && avail->Data && avail->Count >= 2;
    if (!wheel) { VoteListSlotsCheck(); m_voteEntry = -1; return; }
    const int32_t resRef = ConversationResRef(ctrl);
    const int32_t entry = Field<int32_t>(ctrl, ConvController_CurrentEntry);
    if (resRef != m_voteResRef || entry != m_voteEntry) {
        VoteListSlotsCheck();
        m_voteResRef = resRef;
        m_voteEntry = entry;
        m_voteStartMs = now;
        m_voteGraceMs = -1;
        m_voteLevel = -1;
        m_voteDone = false;
        for (int& v : m_votes) v = -1;
        Log("WorldSync: vote open on conversation " + std::to_string(resRef) + " entry " + std::to_string(entry) +
            " (" + std::to_string(c.voteSeconds.load()) + " s; the host can pick any time)");
        return;
    }
    if (!m_voteDone && entry == m_hostAnsweredEntry) {   // v0.21.219 (E26-1): a reply of this wheel plays: no more votes, the boxes close
        m_voteDone = true;
        VoteListSlotsCheck();
        Log("WorldSync: vote closed: a reply was picked on the host's wheel");
        return;
    }
    // v0.21.220: the host clicked Investigate or Return itself (SelectConversationEntry refills the wheel's slots at once): a new round
    if (entry != m_hostAnsweredEntry && WheelOpen(ctrl)) {
        uint16_t shown = 0;
        int invPos = -1, retPos = -1;
        if (HostWheelSlots(ctrl, shown, invPos, &retPos)) {
            const int level = retPos >= 0 ? 1 : 0;
            const bool changed = m_voteLevel >= 0 && level != m_voteLevel;
            m_voteLevel = level;
            if (changed) {
                m_voteDone = false;
                m_voteStartMs = now;
                m_voteGraceMs = -1;
                m_lastDialogueMs = 0;   // the new list goes out in this tick
                for (int& v : m_votes) v = -1;
                Log(std::string("WorldSync: the host ") + (level ? "opened the wheel's sub-menu" : "went back to the wheel's top menu") + " itself: a new vote on it");
                return;
            }
        }
    }
    const double overMs = now - m_voteStartMs - c.voteSeconds.load() * 1000.0;
    if (m_voteDone || overMs < 0) return;
    // v0.21.218 (user decisions 27 Dec 2026): the time is up. Nobody has voted: the box stays open without a clock; once someone has, the others
    // in our scene (VoterHere) get kVoteGraceMs more; then the votes in decide (the rule: VoteTally.hpp).
    Voter who[kMaxPlayers] = {};
    for (uint8_t s = 1; s < kMaxPlayers; ++s)
        if (net.IsSlotReady(s)) who[s] = VoterHere(s) ? Voter::Here : Voter::Away;
    VoteTally tally = TallyVotes(m_votes, who, kMaxPlayers, kMaxDialogueReplies, false);
    if (tally.voters == 0) m_voteGraceMs = -1;
    else if (m_voteGraceMs < 0) m_voteGraceMs = now;
    if (m_voteGraceMs >= 0 && now - m_voteGraceMs >= kVoteGraceMs) tally = TallyVotes(m_votes, who, kMaxPlayers, kMaxDialogueReplies, true);
    if (tally.next == VoteTally::Next::StayOpen) {
        if (m_voteLateStartMs != m_voteStartMs) {
            m_voteLateStartMs = m_voteStartMs;
            Log("WorldSync: the vote's time is up with " + std::to_string(tally.voters) + " vote(s); it stays open for " + std::to_string(tally.missing) +
                " player(s) who can still vote (once a vote is in, 10 s more; the host can pick any time)");
        }
        return;
    }
    m_voteDone = true;
    VoteListSlotsCheck();
    if (overMs > 500.0) Log("WorldSync: the open vote is decided " + std::to_string(static_cast<int>(overMs / 1000.0)) + " s after its time was up");
    const int best = tally.best, bestCount = tally.bestCount, voters = tally.voters;
    if (tally.next != VoteTally::Next::Pick) { Log("WorldSync: vote closed: " + std::string(voters ? "tie" : "no votes") + "; the host decides"); return; }
    EngineBridge& eb = EngineBridge::Get();
    if ((best == m_voteInvestigate || best == m_voteReturn) && !WheelOpen(ctrl)) {   // v0.21.219: as for a plain reply below
        Log("WorldSync: vote closed: Investigate or Return, but a reply was already picked on the wheel; the sub-menu stays as it is");
        return;
    }
    if (best == m_voteInvestigate) {
        // v0.21.19 (DECISIONS 4f541bed): Investigate won: the host's wheel opens its sub-menu (the game's own wheel click), and a
        // new round votes on the sub-menu's replies (the dialogue state now lists them)
        uint16_t shown = 0;
        int pos = -1;
        if (!HostWheelSlots(ctrl, shown, pos) || pos < 0) { Log("WorldSync: vote closed: Investigate, but it isn't on the wheel any more; the host decides"); return; }
        Parms::SelectConversationEntry sel{};
        sel.nWheelLocation = static_cast<uint8_t>(pos);
        const bool called = eb.Call(m_convHandler, "SelectConversationEntry", "BioSFHandler_Conversation", &sel);
        const bool open = called && (Field<uint32_t>(m_convHandler, ConvHandler_Flags3E8) & ConvHandler_bDisplayInvestigateSubMenu);
        Log("WorldSync: vote closed: Investigate (" + std::to_string(bestCount) + " of " + std::to_string(voters) + " votes): the wheel's sub-menu " +
            (open ? "is open; a new vote on its replies" : "did NOT open (" + std::string(called ? "the wheel refused" : "call FAILED") + "); the host decides"));
        if (!open) return;
        m_voteLevel = -1;
        m_lastDialogueMs = 0;
        m_voteDone = false;
        m_voteStartMs = now;
        m_voteGraceMs = -1;
        for (int& v : m_votes) v = -1;
        return;
    }
    if (best == m_voteReturn) {
        // v0.21.53 (DECISIONS 088492eb): Return won: the host's wheel leaves the sub-menu (the game's own wheel click), and a new
        // round votes on the top wheel again (Investigate included)
        uint16_t shown = 0;
        int pos = -1, retPos = -1;
        if (!HostWheelSlots(ctrl, shown, pos, &retPos) || retPos < 0) { Log("WorldSync: vote closed: Return, but it isn't on the wheel any more; the host decides"); return; }
        Parms::SelectConversationEntry sel{};
        sel.nWheelLocation = static_cast<uint8_t>(retPos);
        const bool called = eb.Call(m_convHandler, "SelectConversationEntry", "BioSFHandler_Conversation", &sel);
        const bool back = called && !(Field<uint32_t>(m_convHandler, ConvHandler_Flags3E8) & ConvHandler_bDisplayInvestigateSubMenu);
        Log("WorldSync: vote closed: Return (" + std::to_string(bestCount) + " of " + std::to_string(voters) + " votes): the wheel " +
            (back ? "is back on its top menu; a new vote on it" : "did NOT leave its sub-menu (" + std::string(called ? "the wheel refused" : "call FAILED") + "); the host decides"));
        if (!back) return;
        m_voteLevel = -1;
        m_lastDialogueMs = 0;
        m_voteDone = false;
        m_voteStartMs = now;
        m_voteGraceMs = -1;
        for (int& v : m_votes) v = -1;
        return;
    }
    int pick = -1;                                // the vote is a ReplyListNew index; the wheel wants its avail slot
    for (int k = 0; k < avail->Count && k < 16; ++k) if (avail->Data[k] == best) { pick = k; break; }
    if (pick < 0) { Log("WorldSync: vote for reply " + std::to_string(best + 1) + " isn't on the wheel; the host decides"); return; }
    if (!WheelOpen(ctrl)) { Log("WorldSync: vote closed: reply " + std::to_string(best + 1) + ", but a reply was already picked on the wheel; not queued"); return; }   // M2
    // v0.21.19: as the wheel's own click does (SelectConversationEntry), the next wheel starts at the top, not in the sub-menu
    if (m_convHandler && eb.IsLiveObject(m_convHandler) && eb.IsA(m_convHandler, "BioSFHandler_Conversation"))
        Field<uint32_t>(m_convHandler, ConvHandler_Flags3E8) &= ~ConvHandler_bDisplayInvestigateSubMenu;
    Parms::QueueReply q{ pick, 0 };
    eb.Call(ctrl, "QueueReply", "BioConversationController", &q);
    Parms::BoolReturn sk{ 0 };
    if (q.ReturnValue) eb.Call(ctrl, "SkipNode", "BioConversationController", &sk);
    Log("WorldSync: vote closed: reply " + std::to_string(best + 1) + " (" + SafeString(m_lastDialogue.replies[best]) + ", " +
        std::to_string(bestCount) + " of " + std::to_string(voters) + " votes) " + (q.ReturnValue ? "picked" : "REFUSED by the wheel"));
}

// v0.21.220 (me3-qa): the host's own click on its dialogue wheel, as BioSFHandler_Conversation.SelectEntry does it: SelectConversationEntry
// with the wheel position, then SkipNode when it says a reply was chosen. <n> is the n-th line of the vote list (Investigate and Return too).
void WorldSync::ProbeConvClick(const std::string& what) {
    if (NetManager::Get().IsClient()) { Log("BodyProbe: convclick refused (on a client: the host picks)"); return; }
    UObject* ctrl = LocalFullConversation();
    uint16_t shown = 0;
    int invPos = -1, retPos = -1, pos = -1;
    if (!ctrl || !WheelOpen(ctrl)) { Log("BodyProbe: convclick " + what + ": no reply wheel open; nothing clicked"); return; }
    if (!HostWheelSlots(ctrl, shown, invPos, &retPos)) { Log("BodyProbe: convclick " + what + ": the wheel's slots don't match this entry yet; nothing clicked"); return; }
    if (what == "investigate") pos = invPos;
    else if (what == "return") pos = retPos;
    else {
        int order[kMaxDialogueReplies];
        const int count = m_lastDialogue.voteOpen ? VoteOrder(m_lastDialogue, order) : 0;
        const int line = std::atoi(what.c_str());
        if (line < 1 || line > count) {
            Log("BodyProbe: convclick '" + what + "': investigate|return|<n> expected; the vote list has " + std::to_string(count) + " lines now; nothing clicked");
            return;
        }
        const int want = order[line - 1];
        auto& avail = Field<TArray<int32_t>>(ctrl, ConvController_CurrentReplyIndices);
        if (want == m_voteInvestigate) pos = invPos;
        else if (want == m_voteReturn) pos = retPos;
        else for (int s = 0; s < ConvHandler_SlotCount && pos < 0; ++s) {
            const int32_t v = Field<int32_t>(m_convHandler, ConvHandler_SlotsUsed + static_cast<size_t>(s) * sizeof(int32_t));
            if (v >= 0 && avail.Data && v < avail.Count && avail.Data[v] == want) pos = s;
        }
    }
    if (pos < 0) { Log("BodyProbe: convclick " + what + ": not on the wheel now; nothing clicked"); return; }
    Parms::SelectConversationEntry sel{};
    sel.nWheelLocation = static_cast<uint8_t>(pos);
    const bool called = EngineBridge::Get().Call(m_convHandler, "SelectConversationEntry", "BioSFHandler_Conversation", &sel);
    Parms::BoolReturn sk{ 0 };
    if (called && sel.ReturnValue) EngineBridge::Get().Call(ctrl, "SkipNode", "BioConversationController", &sk);
    const bool sub = (Field<uint32_t>(m_convHandler, ConvHandler_Flags3E8) & ConvHandler_bDisplayInvestigateSubMenu) != 0;
    Log("BodyProbe: convclick " + what + ": wheel position " + std::to_string(pos) + ", " +
        (called ? "returned " + std::to_string(sel.ReturnValue ? 1 : 0) : std::string("call FAILED")) +
        (sel.ReturnValue ? std::string(", SkipNode ") + (sk.ReturnValue ? "ok" : "refused") : std::string()) + ", the sub-menu is " + (sub ? "open" : "closed"));
}

// v0.21.220 (me3-qa): a vote sent without any check here, as one that was on its way when the host's wheel changed. <reply> is the number
// in 'we vote for reply <n>', not the box's line.
void WorldSync::ProbeVoteRaw(const std::string& args) {
    if (!NetManager::Get().IsClient()) { Log("BodyProbe: voteraw refused (clients only)"); return; }
    int reply = 0, conv = m_remoteDialogue.conversationResRef, entry = m_remoteDialogue.currentEntry;
    sscanf(args.c_str(), "%d %d %d", &reply, &conv, &entry);
    if (reply < 1 || reply > kMaxDialogueReplies) { Log("BodyProbe: voteraw <reply 1-" + std::to_string(kMaxDialogueReplies) + "> [<conversation> <entry>]"); return; }
    DialogueVotePacket v{};
    v.reply = static_cast<uint8_t>(reply - 1);
    v.conversationResRef = conv;
    v.entry = entry;
    NetManager::Get().SendToHost(CH_WORLD, v, true);
    Log("BodyProbe: voteraw: sent reply " + std::to_string(reply) + " for conversation " + std::to_string(conv) + " entry " + std::to_string(entry) + ", unchecked");
}

// v0.21.51 (me3-qa, V2150-1: the relay watcher can't press Ctrl+<n>): probe "vote <n>" casts the same vote as Ctrl+n, the n-th
// line of our vote box, under the same rules (the host's open vote, a game world here, a hub scene we watch or our own conversation)
void WorldSync::ProbeVote(int line) {
    NetManager& net = NetManager::Get();
    const DialogueStatePacket& d = m_remoteDialogue;
    std::string why;
    if (!net.IsClient()) why = "we aren't a client";
    else if (!VotingOn()) why = "voting is off";
    else if (!d.active || d.numReplies < 2 || !d.voteOpen) why = "the host has no open vote";
    else if (!ClientCanVote()) why = "no game world here";
    else if (CutsceneWatch::Get().HubSceneNotWatching() && !m_voteLocalConv) why = "we don't watch the host's scene (no vote box)";
    if (!why.empty()) { Log("BodyProbe: vote: no open vote here (" + why + ")"); return; }
    int order[kMaxDialogueReplies];
    const int count = VoteOrder(d, order);
    if (line < 1 || line > count) {
        Log("BodyProbe: vote: line " + std::to_string(line) + ": no reply there (the box has " + std::to_string(count) + " lines)");
        return;
    }
    const int i = order[line - 1];
    DialogueVotePacket v{};
    v.reply = static_cast<uint8_t>(i);
    v.conversationResRef = d.conversationResRef;
    v.entry = d.currentEntry;
    net.SendToHost(CH_WORLD, v, true);
    m_myVote = i;
    m_myVoteText = SafeString(d.replies[i]);
    Log("BodyProbe: vote: line " + std::to_string(line) + " (" + SafeString(d.replies[i]) + ") sent for conversation " +
        std::to_string(d.conversationResRef) + " entry " + std::to_string(d.currentEntry));
}

void WorldSync::FillVote(GameSnapshot& s) const {
    s.voteLines.clear();
    s.voteSecondsLeft = -1.0f;
    s.myVote = -1;
    if (!VotingOn()) return;
    NetManager& net = NetManager::Get();
    if (net.IsClient()) {
        const DialogueStatePacket& d = m_remoteDialogue;
        if (!d.active || d.numReplies < 2 || !d.voteOpen) return;   // v0.15.0: the host's wheel, while its vote is open
        if (!ClientCanVote()) return;                                 // v0.18.37: no box at the main menu
        if (CutsceneWatch::Get().HubSceneNotWatching() && !m_voteLocalConv) return;     // v0.18.2 (P6.4); v0.18.53
        const unsigned plain = PlainVoteDigits();
        int order[kMaxDialogueReplies];
        const int count = VoteOrder(d, order);       // v0.18.17 (M3): the key is the reply's place on the host's wheel
        for (int k = 0; k < count; ++k) {
            const int i = order[k];
            if (i == m_myVote) s.myVote = static_cast<int>(s.voteLines.size());   // the highlighted line
            const std::string padName = k < 6 && Gamepad::Get().Connected() ? std::string(" / ") + PadCombo::kVoteName[k] : std::string();   // v0.18.77
            s.voteLines.push_back(std::string((plain & (1u << k)) ? "" : "Ctrl+") + std::to_string(k + 1) + padName + "   " + SafeString(d.replies[i]));
        }
        // v0.15.1 (Cowork: the "9 s" stood still after an injected open): count down locally from the host's last
        // value instead of showing it until the next resend.
        if (d.voteSecondsLeft > 0)   // v0.21.218: 0 = open without a clock: no time in the box
            s.voteSecondsLeft = static_cast<float>(std::max(0.0, d.voteSecondsLeft - (EngineBridge::NowMs() - m_remoteDialogueMs) / 1000.0));
        return;
    }
    if (m_voteEntry < 0) return;
    for (uint8_t p = 1; p < kMaxPlayers; ++p)
        if (m_votes[p] >= 0 && m_votes[p] < m_lastDialogue.numReplies)
            s.voteLines.push_back(SquadManager::Get().PlayerName(p) + ": " + SafeString(m_lastDialogue.replies[m_votes[p]]));
    if (m_voteDone) return;
    if (s.voteLines.empty() && m_lastDialogue.active && m_lastDialogue.voteOpen) {   // v0.21.221 (user decision 27 Dec): nobody has voted yet
        std::vector<std::string> names;
        for (uint8_t p = 1; p < kMaxPlayers; ++p) if (VoterHere(p)) names.push_back(SquadManager::Get().PlayerName(p));
        const std::string line = VoteWaitingLine(names);
        if (!line.empty()) s.voteLines.push_back(line);
    }
    const double t = EngineBridge::NowMs();
    const double left = m_voteGraceMs >= 0 ? (kVoteGraceMs - (t - m_voteGraceMs)) / 1000.0
                                           : GameState::Get().Settings().voteSeconds.load() - (t - m_voteStartMs) / 1000.0;
    if (left > 0.0) s.voteSecondsLeft = static_cast<float>(left);
}

} // namespace ME3Coop
