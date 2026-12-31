#include "CutsceneWatch.hpp"

#include <windows.h>

#include <algorithm>
#include <cctype>
#include <cmath>
#include <cstdio>
#include <cstring>

#include "Core/Log.hpp"
#include "Network/NetManager.hpp"
#include "Network/Channels.hpp"
#include "Network/PacketDefs.hpp"
#include "Util/Validation.hpp"
#include "ClassScan.hpp"
#include "NameScan.hpp"
#include "SquadManager.hpp"
#include "GameState.hpp"
#include "Gamepad.hpp"
#include "PadCombos.hpp"
#include "KismetSync.hpp"
#include "GalaxyHelm.hpp"
#include "OpNet.hpp"
#include "LootSync.hpp"
#include "WalkBodies.hpp"
#include "WorldSync.hpp"
#include "WorldOrder.hpp"

namespace ME3Coop {

using namespace Sdk;

namespace {
constexpr int kScanSlice = 30000;          // GObjects entries per frame
constexpr double kPollMs = 200.0;
constexpr int kMaxLogsPerMap = 300;
constexpr double kHostUseTalkMs = 5000.0;  // v0.18.31 (D1): a talk that starts this soon after our Shepard's use is that use's

// v0.18.31 (D1): "nor_comm_a_D" of "nor_comm_a_D.Node_Data_Sequence.SeqAct_Interp_11" (a conversation's line), "" otherwise
std::string TalkRoot(const std::string& path) {
    if (path.find(".Node_Data_Sequence.") == std::string::npos) return {};
    return path.substr(0, path.find('.'));
}

// Actions that put things in a scene. Matched on the class name (SFX/Bio subclasses included).
const char* kSceneOps[] = { "SeqAct_ActorFactory", "SeqAct_AttachToActor", "SeqAct_ToggleHidden", "SeqAct_Toggle",
                            "SeqAct_Destroy", "SetStreamingState", "SeqAct_SpawnEmitter", "SeqAct_ParticleEventGenerator",
                            "SFXSeqAct_DummyWeaponFire",     // v0.18.6 (T9): scripted shots (the Mars turret)
                            "SFXSeqAct_AttachWeaponFlashlight" };   // v0.18.8b (22c M4): on/off follows the host's
}

CutsceneWatch& CutsceneWatch::Get() {
    static CutsceneWatch instance;
    return instance;
}

void CutsceneWatch::SetForced(bool on) {
    m_forced = on;
    Log(std::string("CutsceneWatch: ") + (on ? "on without a session (matinees and scene actions are logged)" : "back to sessions only"));
}

bool CutsceneWatch::Alive(const Op& o) const {
    EngineBridge& eb = EngineBridge::Get();
    TArray<UObject*>* objs = eb.GObjects();
    return objs && o.gobjIndex >= 0 && o.gobjIndex < objs->Count && objs->Data[o.gobjIndex] == o.op && !eb.IsPendingKill(o.op);
}

void CutsceneWatch::ScanSlice() {
    EngineBridge& eb = EngineBridge::Get();
    TArray<UObject*>* objs = eb.GObjects();
    UClass* seqOp = eb.FindClass("SequenceOp");
    UClass* interp = eb.FindClass("SeqAct_Interp");
    if (!objs || !objs->Data || !seqOp) return;
    if (m_scanCursor >= objs->Count) {
        m_scanCursor = 0;
        std::vector<Op> keep;
        for (auto& o : m_ops) if (Alive(o)) keep.push_back(o);
        m_ops.swap(keep);
        m_byPtr.clear();
        for (size_t i = 0; i < m_ops.size(); ++i) m_byPtr[m_ops[i].op] = i;
    }
    if (m_scanCursor == 0) m_slots.BeginPass(objs->Count);
    const int end = std::min(objs->Count, m_scanCursor + kScanSlice);
    // v0.21.186 (after ME2 v0.21.253, whose scan took 5 to 6 ms of every frame): what the class alone decides, once per class
    enum : uint8_t { kWatched = 1, kInterp = 2, kConv = 4, kObjective = 8 };
    ClassScan scan;
    auto kindsOf = [&](const UObject* x) -> uint8_t {
        if (!eb.IsA(x, seqOp)) return 0;
        const char* cls = eb.Name(eb.ClassOf(x));
        // v0.18.4 (WORKLIST_2026-10-20d S2.2): input belongs to each PC (SeqAct_ToggleInput and the BioSeqAct_*Input* family
        // turned clients' input off on the cable cars): not watched or mirrored
        if (strstr(cls, "Input")) return 0;
        uint8_t k = 0;
        if (interp && eb.IsA(x, interp)) k |= kWatched | kInterp;
        for (const char* s : kSceneOps) if (strstr(cls, s)) k |= kWatched;
        if (strstr(cls, "StartConversation")) k |= kWatched | kConv;   // v0.17.0 (SFX/BioSeqAct_StartConversation; not ambient)
        if (strstr(cls, "SeqAct_SetObjective") || strstr(cls, "SeqAct_EndObjective")) k |= kWatched | kObjective;   // v0.18.0 (P5.2)
        return k;
    };
    for (int i = m_scanCursor; i < end; ++i) {
        UObject* o = objs->Data[i];
        if (!m_slots.Look(i, o) || !o) continue;   // v0.21.189
        const uint8_t kinds = scan.Of(o, kindsOf);
        if (!kinds) continue;
        // v0.21.190 (C189-1, me1-code): the address of an op freed since the last clean-up, now in another slot: a new op, taken at the next pass
        const auto known = m_byPtr.find(o);
        if (known != m_byPtr.end()) {
            if (known->second >= m_ops.size() || m_ops[known->second].gobjIndex != i) m_slots.Forget(i);
            continue;
        }
        if (strncmp(eb.Name(o), "Default__", 9) == 0) continue;
        const char* cls = eb.Name(eb.ClassOf(o));
        const bool isInterp = (kinds & kInterp) != 0, isConv = (kinds & kConv) != 0, isObjective = (kinds & kObjective) != 0;
        // v0.18.4 (S2.3): the UI world (BIOG_UIWorld: menus, the character screen) is each PC's own: not watched or mirrored
        if (eb.FullPath(o, 12).rfind("BIOG_UIWorld", 0) == 0) continue;
        Op op;
        op.op = o;
        op.gobjIndex = i;
        op.lastCount = Field<int32_t>(o, SeqOp_ActivateCount);   // baseline: only new runs count
        op.seenMs = EngineBridge::NowMs();
        op.interp = isInterp;
        op.conv = isConv;
        op.attach = strstr(cls, "SeqAct_AttachToActor") != nullptr;
        // v0.18.1 (run 000058: SFXSeqAct_TogglePlayerSaves matched "SeqAct_Toggle"): by class, not by name.
        op.toggle = eb.IsA(o, "SeqAct_Toggle") || eb.IsA(o, "SeqAct_ToggleHidden") || eb.IsA(o, "SeqAct_ActorFactory") || isObjective;   // v0.18.0
        // v0.18.8b (WORKLIST_2026-10-22c M4): the cafeteria's flashlight handler turns the light on or off from a bool only
        // the host's chain sets (RE_UPDATE_FLASHLIGHT -> SeqCond_CompareBool_2), so a client's own run always said off:
        // a toggle like the others (the host sends its input; ours is put back to it)
        op.flashlight = eb.IsA(o, "SFXSeqAct_AttachWeaponFlashlight");
        if (op.flashlight) op.toggle = true;
        op.dummyFire = eb.IsA(o, "SFXSeqAct_DummyWeaponFire");   // v0.18.6 (T9)
        m_byPtr[o] = m_ops.size();
        m_ops.push_back(op);
    }
    m_scanCursor = end;
}

// v0.18.57 (user decision 4 Nov, X1: "if it is a mission start/briefing it should pull the player in regardless of location";
// 3 Nov 20:00:00 Joker's Tuchanka briefing, biod_nor_204kro002_intro, left a client 4867 units away on a banner): the Normandy's
// briefing levels (dump names BioD_Nor_<n><mission>_Intro / _Debrief, 600Cat4Intro, the war room's 204b<caller> calls and
// 204Call<name>) start scenes every player watches, wherever they stand.
static bool IsBriefingLevel(const std::string& fullPath) {
    std::string lvl = fullPath.substr(0, fullPath.find('.'));
    for (char& c : lvl) c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
    if (lvl.rfind("biod_nor_", 0) != 0) return false;
    return lvl.find("intro") != std::string::npos || lvl.find("debrief") != std::string::npos ||
           lvl.rfind("biod_nor_204b", 0) == 0 || lvl.rfind("biod_nor_204call", 0) == 0;
}

// C3 (WORKLIST_2026-10-22b, the Mars Liara intro): a group whose tracks find their actor by name (BioEvtSysTrackProp's
// m_nmFindActor: the Mattock props) or only play sound (InterpTrackWwise*) has no group actor by design; it isn't MISSING.
static bool GroupFindsByName(UObject* group) {
    EngineBridge& eb = EngineBridge::Get();
    if (!group || !IsValidReadPtr(group, InterpGroup_InterpTracks + sizeof(TArrayRaw))) return false;
    auto& tracks = Field<TArray<UObject*>>(group, InterpGroup_InterpTracks);
    if (!tracks.Data || tracks.Count <= 0) return false;
    for (int i = 0; i < std::min(tracks.Count, 32); ++i) {
        UObject* t = tracks.Data[i];
        if (!t) continue;
        const std::string cls = eb.Name(eb.ClassOf(t));
        if (cls != "BioEvtSysTrackProp" && cls.rfind("InterpTrackWwise", 0) != 0 && cls != "InterpTrackSound") return false;
    }
    return true;
}

// "group Garrus: SFXPawn_Garrus_0, group Datapad: MISSING, ..." (director groups skipped).
std::string CutsceneWatch::DescribeInterp(UObject* interp) const {
    EngineBridge& eb = EngineBridge::Get();
    const uint32_t f = Field<uint32_t>(interp, Interp_Flags);
    char head[96];
    snprintf(head, sizeof(head), "%s%s%s, at %.1f s", (f & Interp_bIsPlaying) ? "playing" : "not playing",
             (f & Interp_bPaused) ? ", paused" : "", (f & Interp_bLooping) ? ", looping" : "", Field<float>(interp, Interp_Position));
    std::string out = head;
    auto& groups = Field<TArray<UObject*>>(interp, Interp_GroupInst);
    int missing = 0;
    std::string list;
    for (int i = 0; groups.Data && i < std::min(groups.Count, 48); ++i) {
        UObject* gi = groups.Data[i];
        if (!gi || !IsValidReadPtr(gi, InterpGroupInst_GroupActor + 8)) continue;
        UObject* g = Field<UObject*>(gi, InterpGroupInst_Group);
        if (g && eb.IsA(g, "InterpGroupDirector")) continue;
        const std::string name = g ? eb.FNameToString(Field<FNameRaw>(g, InterpGroup_GroupName)) : std::string("?");
        UObject* a = Field<UObject*>(gi, InterpGroupInst_GroupActor);
        const bool gone = !a || eb.IsPendingKill(a);
        if (gone && GroupFindsByName(g)) { list += (list.empty() ? "" : ", ") + name + "=(by name)"; continue; }
        // v0.18.10 (WORKLIST_2026-10-23 B7.3): a radio / ambient line's "Conversation" group has no speaker actor by design
        // (promar_enemy_radio1_b_d, the tram fight's _D sequences: six MISSING lines in 15 s on 000218)
        if (gone && name == "Conversation") { list += (list.empty() ? "" : ", ") + name + "=(no speaker: radio/ambient)"; continue; }
        if (gone) ++missing;
        const bool hidden = !gone && eb.IsA(a, "Actor") && (Field<uint32_t>(a, Actor_Flags25C) & Actor_bHidden);
        list += (list.empty() ? "" : ", ") + name + "=" + (gone ? std::string("MISSING") : eb.NameWithNumber(a) + (hidden ? " (hidden)" : ""));
    }
    // Groups in the matinee data that got no instance at all.
    if (UObject* data = InterpDataOf(interp)) {
        auto& all = Field<TArray<UObject*>>(data, InterpData_InterpGroups);
        const int insts = groups.Data ? groups.Count : 0;
        int nonDirector = 0;
        for (int i = 0; all.Data && i < std::min(all.Count, 64); ++i) if (all.Data[i] && !eb.IsA(all.Data[i], "InterpGroupDirector")) ++nonDirector;
        if (insts == 0 && nonDirector > 0) list += (list.empty() ? "" : ", ") + std::to_string(nonDirector) + " groups not set up yet";
    }
    out += "; " + (list.empty() ? std::string("no groups") : list);
    if (missing) out += "; " + std::to_string(missing) + " MISSING";
    const std::string targets = DescribeTargets(interp);
    if (!targets.empty()) out += "; " + targets;
    return out;
}

// Empty object links ("link 'Prop' empty") and, for scene actions, what they target.
std::string CutsceneWatch::DescribeTargets(UObject* op) const {
    EngineBridge& eb = EngineBridge::Get();
    UClass* objVar = eb.FindClass("SeqVar_Object");
    auto& links = Field<TArray<uint8_t>>(op, SeqOp_VariableLinks);
    std::string out;
    for (int l = 0; links.Data && l < std::min(links.Count, 24); ++l) {
        uint8_t* link = links.Data + static_cast<size_t>(l) * SeqVarLink_Stride;
        auto& vars = Field<TArray<UObject*>>(link, SeqVarLink_LinkedVariables);
        if (!vars.Data || vars.Count <= 0) continue;
        const std::string desc = EngineBridge::FStringToUtf8(Field<FStringRaw>(link, SeqVarLink_LinkDesc));
        std::string vals;
        int empty = 0, objects = 0;
        for (int v = 0; v < std::min(vars.Count, 8); ++v) {
            UObject* var = vars.Data[v];
            if (!var || !objVar || !eb.IsA(var, objVar)) continue;
            ++objects;
            if (eb.IsA(var, "SeqVar_Player")) { if (vals.size() < 120) vals += (vals.empty() ? "" : "/") + std::string("(player)"); continue; }
            UObject* val = Field<UObject*>(var, SeqVarObject_ObjValue);
            if (!val || eb.IsPendingKill(val)) { ++empty; continue; }
            if (vals.size() < 120) vals += (vals.empty() ? "" : "/") + eb.NameWithNumber(val);
        }
        if (!objects) continue;
        // C3: a matinee's Props and Audio links are empty in the game's own data (props are found by name)
        const bool byDesign = desc == "Props" || desc == "Prop" || desc == "Audio";
        if (empty && vals.empty() && byDesign) continue;
        if (empty && vals.empty()) out += (out.empty() ? "" : ", ") + std::string("link '") + desc + "' EMPTY";
        else if (!vals.empty() && desc != "Data") out += (out.empty() ? "" : ", ") + desc + "=" + vals + (empty ? " (+" + std::to_string(empty) + " empty)" : "");
    }
    return out;
}

void CutsceneWatch::Report(Op& o, bool inScene) {
    EngineBridge& eb = EngineBridge::Get();
    const int32_t c = Field<int32_t>(o.op, SeqOp_ActivateCount);
    if (c == o.lastCount) return;
    const int ran = c - o.lastCount;
    o.lastCount = c;
    const double now = EngineBridge::NowMs();
    if (ran > 0 && o.interp && NetManager::Get().IsClient() && eb.InMission() && IsCinematic(o)) {   // v0.21.168
        SceneRuns& r = m_sceneRuns[Fnv1a32(eb.FullPath(o.op, 12).c_str())];
        r.here += ran;
        r.lastHereMs = now;
    }
    o.lastRunMs = now;                                                                                                    // v0.18.0
    NetManager& net = NetManager::Get();
    if (net.IsHost() && net.ConnectedClientCount() > 0) {
        // v0.17.0 path, now the fallback: the Activated hook (v0.18.0) already sent it with its input.
        auto sent = m_lastSentMs.find(o.op);
        const bool recent = sent != m_lastSentMs.end() && now - sent->second < 1500.0;
        if (!recent && (o.conv || (o.interp && (IsCinematic(o) || HubTalkMatinee(o.op))))) HostSendStart(o);
        if (o.interp && (Field<uint32_t>(o.op, Interp_Flags) & Interp_bIsPlaying)) {
            HostSendBindings(o.op);                                                                                       // v0.18.0 (P2.1)
            if (m_rebinds.size() < 16) m_rebinds.push_back(Rebind{ o.op, now + 1000.0, 2 });                            // v0.18.24 (O1)
        }
    }
    if (net.IsClient() && o.interp && eb.InMission() && IsCinematic(o)) NoteLateScene(o, now);                             // v0.21.160
    if (net.IsClient() && o.interp && eb.InMission() && IsCinematic(o)) NoteAheadScene(o, now);                            // v0.21.169
    if (net.IsClient() && (o.interp || o.attach)) GuardPossessed(o);                                                      // v0.17.0

    if (net.IsClient() && o.toggle && !m_hostOpInput.empty()) RevertOwnToggle(o, now);                                    // v0.18.6 (T8.3)
    if (net.IsClient() && o.flashlight) m_lightCheckAtMs = now + 300.0;                                                    // v0.18.8b (22c M4)
    // v0.18.4 (S3.3, the 9:32 "wrong cutscene, his screen turns black": Cablecar1_Cross_GetJammed played again on Player 2
    // while the host was at the second cable car, started by its own chain): a cinematic running a second time here
    // v0.18.34 (WORKLIST_2026-10-31 H5, Purgatory's bar: each client's own local hub use played Drinking.SeqAct_Interp_0 twice
    // and this stopped it mid-way, a softlock until a reload): missions only; in hubs each game runs its own uses
    if (net.IsClient() && o.interp && c >= 2 && IsCinematic(o) && eb.InMission() && m_replayChecks.size() < 32)
        m_replayChecks.push_back(ReplayCheck{ o.op, Fnv1a32(eb.FullPath(o.op, 12).c_str()), now, c });
    if (o.conv && !inScene) return;
    if (!o.interp && !inScene) return;    // scene actions only matter inside a scene
    if (m_logs >= kMaxLogsPerMap) {
        if (!m_quietLogged) { m_quietLogged = true; Log("CutsceneWatch: " + std::to_string(kMaxLogsPerMap) + " lines on this map; quiet now"); }
        return;
    }
    ++m_logs;
    const std::string what = o.interp ? DescribeInterp(o.op) : DescribeTargets(o.op);
    Log(std::string("CutsceneWatch: ") + (inScene ? "[scene] " : "") + eb.Name(eb.ClassOf(o.op)) + " " + eb.FullPath(o.op, 12) +
        " ran (x" + std::to_string(c) + ")" + (what.empty() ? "" : ": " + what));
}

void CutsceneWatch::Tick() {
    EngineBridge& eb = EngineBridge::Get();
    if (!m_laggedOps.empty() && EngineBridge::NowMs() >= m_laggedDueMs) {   // v0.18.73 (probe oplag): the held packets, now
        std::vector<std::vector<uint8_t>> held;
        held.swap(m_laggedOps);
        Log("CutsceneWatch: oplag: applying " + std::to_string(held.size()) + " held host Kismet packets");
        m_lagReleasing = true;
        for (const auto& b : held) {
            const PacketType t = static_cast<PacketType>(b[0]);
            if (t == PacketType::KismetEventFired && b.size() >= sizeof(KismetEventPacket)) {
                KismetEventPacket p; memcpy(&p, b.data(), sizeof(p)); p.path[kMaxKismetPath - 1] = 0; KismetSync::Get().HandleEvent(p);
            } else if (t == PacketType::KismetOpStart && b.size() >= sizeof(KismetOpStartPacket)) {
                KismetOpStartPacket p; memcpy(&p, b.data(), sizeof(p)); p.path[kMaxKismetPath - 1] = 0; HandleOpStart(p);
            } else if (t == PacketType::KismetOpBind && b.size() >= sizeof(KismetOpBindPacket)) {
                KismetOpBindPacket p; memcpy(&p, b.data(), sizeof(p)); HandleOpBind(p);
            }
        }
        m_lagReleasing = false;
    }
    MissionFailTick();                               // v0.21.82: before the early returns (a new world ends the host's failure)
    MovieModeTick(EngineBridge::NowMs());            // v0.21.83
    if (!m_putBackMutes.empty()) PutBackMuteTick(EngineBridge::NowMs());   // v0.21.91: every tick, before the early returns
    if (!m_lateStartPart.empty()) LateStartTick(EngineBridge::NowMs());    // v0.21.286: only after the probe latestart
    if (eb.WorldEpoch() != m_epoch) {
        m_epoch = eb.WorldEpoch();
        m_ops.clear();
        m_byPtr.clear();
        m_slots.Clear();
        m_attachFights.clear();                      // S1
        if (!m_laggedOps.empty()) Log("CutsceneWatch: oplag: " + std::to_string(m_laggedOps.size()) + " held host Kismet packets dropped (a new world)");
        m_laggedOps.clear();                         // v0.18.73
        m_blockedAttach.clear();
        m_scanCursor = 0;
        m_logs = 0;
        m_quietLogged = false;
        m_starts.clear();
        m_hostStartMs.clear();                     // v0.18.4 (S3.3)
        m_late = LateScene{};                      // v0.21.160
        m_catchUps.clear();                        // v0.21.275
        m_sceneRuns.clear();                       // v0.21.168
        m_ahead = AheadScene{};                    // v0.21.169
        m_aheadBodyUntilMs.clear();                // v0.21.170
        m_sceneLevelMs.clear();                    // v0.21.161
        m_levelGoneMs.clear(); m_setActiveMs.clear();   // v0.21.162
        m_loops.clear();                           // v0.18.4 (S3.4)
        m_hostOpInput.clear();                     // v0.18.6 (T8.3)
        m_opStates.clear();                        // v0.18.15 (L9, L11)
        m_lastConvOp = nullptr;                    // v0.18.38
        m_fbConv = nullptr; m_fbDone = false;      // v0.21.12 (A1)
        m_rideChecks.clear();                      // v0.18.15 (L10)
        m_revertLogs = 0;
        m_ourStartMs.clear();
        m_hostTalkStartMs.clear();   // v0.21.103
        m_putBacks.clear();   // v0.18.101
        m_replayChecks.clear();
        m_guardLogs = 0;
        m_binds.clear();           // v0.18.0
        m_failLogs = 0;
        m_lastMode = -1;
        for (auto& r : m_recent) r = Recent{};
        m_activated.clear();
        m_lastSentMs.clear();
        m_lastSentInput.clear();
        m_hostHub = HostHub{};                     // v0.18.2: a new world ends any hub scene
        m_talkDecided.clear();                     // v0.18.31 (D1)
        m_talkLogs = 0;
        m_hostUseMs = 0;
        m_hubScene = ClientHub{};
        m_savedValid = m_restorePending = false;
    }
    NetManager& net = NetManager::Get();
    const bool active = m_forced || (net.IsActive() && (net.IsClient() || net.ConnectedClientCount() > 0));
    const bool hub = InHub();                       // v0.18.2 (P6.4): hub maps too (conversations and cutscenes only)
    if (!m_catchUps.empty() && (!active || !net.IsClient())) CatchUpsStop();   // v0.21.275
    if (!active || !eb.InGame() || !(eb.InMission() || hub) || !eb.WorldSettled()) return;
    // v0.21.200 (me3-qa 004283: one client tick of 92 ms, 88.6 of them here, nothing in the log beside it): the slow line names the step
    double lapMs = EngineBridge::NowMs();
    auto lap = [&](const char* step) { const double t = EngineBridge::NowMs(); eb.Trace().Part(step, t - lapMs); lapMs = t; };
    ScanSlice();
    lap("CutsceneWatch: the op scan");
    const double now = EngineBridge::NowMs();
    if (net.IsClient()) {                            // v0.21.229 (E4494-1)
        const bool hostBusy = WorldSync::Get().HostInCinematic() || WorldSync::Get().RemoteDialogue().active;
        if (m_loadSceneEpoch != eb.WorldEpoch()) { m_loadSceneEpoch = eb.WorldEpoch(); m_loadedIntoScene = hostBusy; m_hostSceneSeenMs = now; }
        if (hostBusy) m_hostSceneSeenMs = now;
        else if (m_loadedIntoScene && now - m_hostSceneSeenMs > 2000.0) m_loadedIntoScene = false;   // a gap between two of its shots isn't the end
    }
    if (net.IsHost() && hub) HostUseKeyTick(now);   // v0.18.31 (D1): every frame (a press is shorter than the poll)
    ScenePosTick();                                 // v0.21.197 (S1, log only)
    if (!m_catchUps.empty()) CatchUpTick(now);      // v0.21.275 (F1-19)
    lap("CutsceneWatch: scene positions");
    if (now < m_nextPollMs) return;
    m_nextPollMs = now + kPollMs;
    LateSceneOver();                                // v0.21.167
    WorldSync& ws = WorldSync::Get();
    const bool inScene = ws.LocalCinematic() || (net.IsClient() && (ws.HostInCinematic() || ws.RemoteDialogue().active));
    lap("CutsceneWatch: the late scene");
    if (!hub) GameOverWatch(now);   // v0.18.0 (P5.1); v0.18.21 (S2): clients too (their own game over is taken down)
    lap("CutsceneWatch: the game-over watch");
    if (net.IsHost() && hub) HostHubSceneTick(now);
    if (net.IsClient()) ClientHubTick(now);
    if (net.IsClient()) ClientPullTick(now);         // v0.21.2
    lap("CutsceneWatch: hub scenes");
    RebindTick(now);                                // v0.18.24 (O1)
    lap("CutsceneWatch: rebinding");
    if (net.IsHost() && !m_activated.empty()) {      // v0.18.0 (P2.2): before Report, so it doesn't send these again
        std::vector<std::pair<UObject*, uint8_t>> acts;
        acts.swap(m_activated);
        for (auto& [op, input] : acts) {
            Op* o = FindOp(op);
            if (!o || !Alive(*o)) continue;
            if (hub) {                                // v0.18.2: in hubs each game keeps its own world; cutscenes only
                if (o->interp && (IsCinematic(*o) || HubTalkMatinee(op))) HostSendOp(op, static_cast<uint8_t>(KismetOpKind::Matinee), input, now);
                // v0.18.15 (WORKLIST_2026-10-25 L12.1, Traynor's talk at 01:00:05: accepted and fired, but nobody else heard
                // it): the conversation (or matinee) an accepted hub use starts is a watched hub scene too
                else if (m_pendingWatchers && now - m_pendingWatchersMs < 10000.0 && (o->conv || o->interp))
                    HostSendOp(op, static_cast<uint8_t>(o->conv ? KismetOpKind::Conversation : KismetOpKind::Matinee), input, now);
                continue;
            }
            // v0.18.6 (WORKLIST_2026-10-21 T9, d16: the GStation turret's fire never showed for clients; shotwatch saw no
            // weapon shots): its shots are SFXSeqAct_DummyWeaponFire runs, sent like any world op but never loop-gated.
            if (o->dummyFire) HostSendOp(op, static_cast<uint8_t>(KismetOpKind::Op), input, now);
            else if (o->toggle) { if (LoopGate(op, input, now)) HostSendOp(op, static_cast<uint8_t>(KismetOpKind::Op), input, now); }
            // v0.18.6 (WORKLIST_2026-10-21 T8.1, d3/Z9: clients heard the host's lines ~1.6 s late, from the middle, or not at
            // all): a conversation op goes out the moment it runs, not with the 200 ms poll after its count rose.
            else if (o->conv) HostSendOp(op, static_cast<uint8_t>(KismetOpKind::Conversation), input, now);
            else if (o->interp && IsCinematic(*o)) HostSendOp(op, static_cast<uint8_t>(KismetOpKind::Matinee), input, now);
            else if (o->interp && MovesWorldActors(op)) HostSendOp(op, static_cast<uint8_t>(KismetOpKind::Op), input, now);
        }
    }
    if (net.IsHost() && !hub) HostConvFallbackTick(now);   // v0.21.12 (A1): after the sends above
    lap("CutsceneWatch: the host's sends");
    for (auto& o : m_ops) if (Alive(o)) Report(o, inScene);
    lap("CutsceneWatch: new runs");
    if (net.IsHost()) for (auto& o : m_ops) {        // v0.21.229 (E4496-2)
        if (!o.interp || !Alive(o)) continue;
        const uint32_t f = Field<uint32_t>(o.op, Interp_Flags);
        if ((f & Interp_bIsPlaying) && !(f & (Interp_bPaused | Interp_bLooping)) && IsCinematic(o)) { m_hostMatineeMs = now; break; }
    }
    if (net.IsClient() && !hub) for (auto& o : m_ops) if (o.interp && Alive(o)) NoteScenePlaying(o, now);   // v0.21.161
    // v0.21.257 (E210-1): a client's own runs of scripted shots are effects only too; SetupSpawnedDummyWeapon hands the flag to the weapon
    if (net.IsClient()) for (auto& o : m_ops) if (o.dummyFire && Alive(o)) Field<uint32_t>(o.op, DummyFire_Flags184) |= DummyFire_bSuppressDamage;
    if (net.IsClient() && SquadManager::Get().PossessedPawn()) UnbindRides(SquadManager::Get().PossessedPawn());   // v0.18.6 (T4.4)
    if (!m_rideChecks.empty()) RideCheckTick(now);  // v0.18.15 (L10)
    lap("CutsceneWatch: scenes playing, rides");
    if (net.IsClient()) ClientApplyOpStarts(now);   // v0.17.0
    if (net.IsClient() && !m_seeks.empty()) SeekTick(now);   // v0.21.225
    if (net.IsClient() && !m_sceneAges.empty()) SceneAgeTick(now);   // v0.21.228
    if (net.IsClient() && !m_enemyLoops.empty()) EnemyLoopTick(now);   // v0.21.234
    lap("CutsceneWatch: the host's starts");
    if (net.IsClient() && !m_replayChecks.empty()) ReplayTick(now);   // v0.18.4 (S3.3)
    if (m_lightCheckAtMs > 0 && now >= m_lightCheckAtMs) LightCheckTick(now);   // v0.18.8b (22c M4)
    if (net.IsHost() && !m_loops.empty()) LoopTick(now);              // v0.18.4 (S3.4)
    lap("CutsceneWatch: replays, lights, loops");
}

// v0.21.197 (S1, measuring only; docs/COORDINATOR/LESSONS_other_mod_2026-12-26.md): where each cutscene that plays here is, at every whole
// second of the PC's clock, so that two copies on one PC look at the same moment; and its end. The lines read as ME1's and ME2's.
void CutsceneWatch::ScenePosTick() {
    EngineBridge& eb = EngineBridge::Get();
    if (m_scenePosEpoch != eb.WorldEpoch()) { m_scenePosEpoch = eb.WorldEpoch(); m_scenePos.clear(); m_scenePosLogs = 0; }
    for (size_t i = 0; i < m_scenePos.size();) {   // every frame: the end's time
        ScenePos& s = m_scenePos[i];
        const bool gone = !eb.IsLiveAt(s.op, s.index) || eb.IsPendingKill(s.op);
        if (!gone && (Field<uint32_t>(s.op, Interp_Flags) & Interp_bIsPlaying)) { s.pos = Field<float>(s.op, Interp_Position); ++i; continue; }
        char b[96];
        snprintf(b, sizeof(b), " (run %d) ended at %.3f s%s", s.run, gone ? s.pos : Field<float>(s.op, Interp_Position), gone ? " (its level went)" : "");
        Log("CutsceneWatch: scene position: " + s.path + b);
        m_scenePos.erase(m_scenePos.begin() + static_cast<std::ptrdiff_t>(i));
    }
    FILETIME ft;
    GetSystemTimeAsFileTime(&ft);
    const uint64_t second = ((static_cast<uint64_t>(ft.dwHighDateTime) << 32) | ft.dwLowDateTime) / 10000000u;
    if (second == m_scenePosSecond || m_scenePosLogs >= 2000) return;
    m_scenePosSecond = second;
    for (auto& o : m_ops) {
        if (!o.interp || !Alive(o)) continue;
        if ((Field<uint32_t>(o.op, Interp_Flags) & (Interp_bIsPlaying | Interp_bLooping)) != Interp_bIsPlaying || !IsCinematic(o)) continue;
        ScenePos* s = nullptr;
        for (ScenePos& k : m_scenePos) if (k.op == o.op) s = &k;
        if (!s) {
            if (m_scenePos.size() >= 16) continue;
            m_scenePos.push_back({ o.op, o.gobjIndex, 0, eb.FullPath(o.op, 12), 0.0f });
            s = &m_scenePos.back();
        }
        s->run = Field<int32_t>(o.op, SeqOp_ActivateCount);
        s->pos = Field<float>(o.op, Interp_Position);
        UObject* data = InterpDataOf(o.op);
        char b[128];
        snprintf(b, sizeof(b), " (run %d) at %.3f of %.1f s, rate %.2f%s", s->run, s->pos,
                 data && eb.IsLiveObject(data) ? Field<float>(data, InterpData_InterpLength) : 0.0f, Field<float>(o.op, Interp_PlayRate),
                 (Field<uint32_t>(o.op, Interp_Flags) & Interp_bPaused) ? ", paused" : "");
        Log("CutsceneWatch: scene position: " + s->path + b);
        if (++m_scenePosLogs >= 2000) return;
    }
}

bool CutsceneWatch::LoopGate(UObject* op, uint8_t input, double now) {
    Loop& l = m_loops[op];
    l.times.push_back(now);
    while (!l.times.empty() && now - l.times.front() > 8000.0) l.times.erase(l.times.begin());
    l.lastInput = input;
    l.lastMs = now;
    if (!l.looping && l.times.size() >= 4) {
        l.looping = true;
        Log("CutsceneWatch: " + EngineBridge::Get().FullPath(op, 12) + " runs in a loop here (" + std::to_string(l.times.size()) +
            " times in 8 s): its final state goes to the clients when it stops");
    }
    return !l.looping;
}

// v0.18.6 (WORKLIST_2026-10-21 T8.3): when a loop stops, every op of the same sequence that ran in the last 30 s sends its
// last state too (the decontamination sweep's steam toggles stopped one by one; only the looping one was re-sent).
void CutsceneWatch::LoopTick(double now) {
    EngineBridge& eb = EngineBridge::Get();
    std::vector<UObject*> endedSeqs;
    for (auto& [op, l] : m_loops)
        if (l.looping && now - l.lastMs >= 3000.0 && eb.IsLiveObject(op)) endedSeqs.push_back(Field<UObject*>(op, SeqObj_ParentSequence));
    for (auto it = m_loops.begin(); it != m_loops.end();) {
        Loop& l = it->second;
        const bool live = eb.IsLiveObject(it->first);
        const bool ended = l.looping && now - l.lastMs >= 3000.0;
        const bool sibling = !l.looping && live && now - l.lastMs < 30000.0 &&
                             std::find(endedSeqs.begin(), endedSeqs.end(), Field<UObject*>(it->first, SeqObj_ParentSequence)) != endedSeqs.end();
        if ((ended || sibling) && live) {
            m_lastSentMs.erase(it->first);
            HostSendOp(it->first, static_cast<uint8_t>(KismetOpKind::Op), l.lastInput, now);
            Log("CutsceneWatch: " + std::string(ended ? "the loop of " : "with its sequence's loop, ") + eb.FullPath(it->first, 12) +
                (ended ? " stopped" : " ends") + "; sent its last state (input " + std::to_string(l.lastInput) + ")");
        }
        if (ended || sibling || !live || (!l.looping && now - l.lastMs >= 30000.0)) it = m_loops.erase(it);
        else ++it;
    }
}

// Client: our own Kismet ran a world op the host sends (a Turn On / Turn Off the host last gave it): back to the host's.
// v0.18.8b (WORKLIST_2026-10-22c M4): after a flashlight op ran here, whether the squadmate we play has the light now
void CutsceneWatch::LightCheckTick(double) {
    m_lightCheckAtMs = 0;
    EngineBridge& eb = EngineBridge::Get();
    APawn* mine = SquadManager::Get().PossessedPawn();
    if (!mine || !eb.IsLiveObject(mine)) { Log("CutsceneWatch: flashlight: we control no squadmate now"); return; }
    UObject* inv = Field<UObject*>(mine, Pawn_InvManager);
    const bool on = inv && eb.IsA(inv, "SFXInventoryManager") && (Field<uint32_t>(inv, InvManager_Flags3A4) & InvManager_bFlashlightAttached);
    UObject* light = on ? Field<UObject*>(inv, InvManager_AttachedFlashlight) : nullptr;
    if (m_lightLogs++ < 30)
        Log("CutsceneWatch: flashlight: our " + eb.NameWithNumber(mine) + "'s weapon light is now " + (on ? "on (" + eb.NameWithNumber(light) + ")" : std::string("off")));
}

void CutsceneWatch::RevertOwnToggle(Op& o, double now) {
    EngineBridge& eb = EngineBridge::Get();
    auto us = m_ourStartMs.find(o.op);
    if (us != m_ourStartMs.end() && now - us->second < 1000.0) return;        // the host's own start, applied by us
    const uint32_t hash = Fnv1a32(eb.FullPath(o.op, 12).c_str());
    auto h = m_hostOpInput.find(hash);
    if (h == m_hostOpInput.end() || now - h->second.ms > 120000.0 || h->second.input > 1) return;   // Toggle (2) can't be put back
    auto& ins = Field<TArray<uint8_t>>(o.op, SeqOp_InputLinks);
    if (!ins.Data || h->second.input >= ins.Count) return;
    // v0.21.100 (me3-qa 003229/003237, Tuchanka's Objectives: the host's SetObjective_0/EndObjective_0 starts came, then the host's
    // RemoteEvent_21 ran their chain here; each put-back of those ops inside REF_Objective_Manager ran more of the manager again,
    // PMExecuteTransition_0 3 here vs 1 on the host): the host's start of this op came just now and our run doesn't pass the host's
    // count, so ours is the host's own run reaching us through its chain: it is in the host's state already, nothing to put back
    const int32_t ourCount = Field<int32_t>(o.op, SeqOp_ActivateCount);
    if (now - h->second.ms < 5000.0 && h->second.hostCount > 0 && ourCount <= h->second.hostCount) {
        if (m_sameRunLogs < 30) {
            ++m_sameRunLogs;
            Log("CutsceneWatch: our own Kismet ran " + eb.FullPath(o.op, 12) + " as the host's own run of it (here " + std::to_string(ourCount) +
                ", host " + std::to_string(h->second.hostCount) + ", the host's start came " + std::to_string(static_cast<int>(now - h->second.ms)) +
                " ms ago); not put back");
        }
        return;
    }
    Parms::ForceActivateInput f{ h->second.input };
    OpNet::ModRun(o.op);                      // v0.18.98: our put-back is not a second run of the game's (op net)
    ++m_putBacks[o.op];                       // v0.18.101: nor for the host's late starts here
    // v0.21.91 (me3-qa 003167/003173, Tuchanka's CineCrash: the chain's tail ran 6 times here, one more per op of the chain): a
    // put-back is a ForceActivateInput, so the op fired its outputs again and ran everything after it once more; each later op
    // of the chain was put back too. Its enabled output links are off for the put-back's run (as KismetSync's RandomSwitch
    // pick) and back on once its ActivateCount shows that run (PutBackMuteTick), their impulses cleared.
    PutBackMute mute;
    mute.op = o.op;
    mute.count = Field<int32_t>(o.op, SeqOp_ActivateCount);
    mute.epoch = eb.WorldEpoch();
    mute.untilMs = now + 2000.0;
    {
        auto& outs = Field<TArray<uint8_t>>(o.op, SeqOp_OutputLinks);
        for (int i = 0; outs.Data && i < std::min(outs.Count, 32); ++i) {
            uint32_t& fl = Field<uint32_t>(outs.Data + static_cast<size_t>(i) * SeqOutputLink_Stride, SeqOutputLink_Flags);
            if (!(fl & SeqOutputLink_bDisabled)) { fl |= SeqOutputLink_bDisabled; mute.links.push_back(i); }
        }
    }
    const bool ok = eb.Call(o.op, "ForceActivateInput", "SequenceOp", &f);
    if (!mute.links.empty()) {
        if (!ok) mute.untilMs = now;          // it won't run: links back on at the next tick
        m_putBackMutes.push_back(mute);
    }
    m_ourStartMs[o.op] = now;
    if (m_revertLogs++ < 30)
        Log("CutsceneWatch: our own Kismet ran " + eb.FullPath(o.op, 12) + "; put back to the host's last state (input " +
            std::to_string(h->second.input) + "): " + (ok ? "OK" : "FAILED"));
}

void CutsceneWatch::PutBackMuteTick(double now) {
    EngineBridge& eb = EngineBridge::Get();
    std::vector<PutBackMute> keep;
    for (const PutBackMute& m : m_putBackMutes) {
        if (m.epoch != eb.WorldEpoch() || !eb.IsLiveObject(m.op) || eb.IsPendingKill(m.op)) continue;   // went with its world
        const bool ran = Field<int32_t>(m.op, SeqOp_ActivateCount) > m.count;
        if (!ran && now < m.untilMs) { keep.push_back(m); continue; }
        auto& outs = Field<TArray<uint8_t>>(m.op, SeqOp_OutputLinks);
        for (int i : m.links) {
            if (!outs.Data || i >= outs.Count) continue;
            Field<uint32_t>(outs.Data + static_cast<size_t>(i) * SeqOutputLink_Stride, SeqOutputLink_Flags) &= ~(SeqOutputLink_bDisabled | SeqOutputLink_bHasImpulse);
        }
        if (m_muteLogs < 30) {
            ++m_muteLogs;
            Log("CutsceneWatch: the put-back of " + eb.NameWithNumber(m.op) + (ran ? " ran without its outputs" : " didn't run in 2 s") + "; its " +
                std::to_string(m.links.size()) + " output links are on again");
        }
    }
    m_putBackMutes.swap(keep);
}

// v0.18.4 (S3.3): 3 s after a cinematic played again here: if neither the host's start (it replays it too) nor our own
// mirroring started it around then, our own chain re-ran it: stop it (its "Stop" input) and say so.
void CutsceneWatch::ReplayTick(double now) {
    EngineBridge& eb = EngineBridge::Get();
    std::vector<ReplayCheck> keep;
    for (const ReplayCheck& r : m_replayChecks) {
        if (now - r.atMs < 3000.0) { keep.push_back(r); continue; }
        if (!eb.IsLiveObject(r.op) || eb.IsPendingKill(r.op) || !eb.InMission()) continue;   // v0.18.34 (H5)
        auto h = m_hostStartMs.find(r.hash);
        auto us = m_ourStartMs.find(r.op);
        const bool host = h != m_hostStartMs.end() && h->second > r.atMs - 8000.0;
        const bool ours = us != m_ourStartMs.end() && us->second > r.atMs - 8000.0;
        if (host || ours) continue;
        if (!(Field<uint32_t>(r.op, Interp_Flags) & Interp_bIsPlaying)) continue;
        const int stop = InputByName(r.op, "Stop");
        bool called = false;
        if (stop >= 0) { Parms::ForceActivateInput f{ stop }; called = eb.Call(r.op, "ForceActivateInput", "SequenceOp", &f); }
        Log("CutsceneWatch: " + eb.FullPath(r.op, 12) + " played here again (x" + std::to_string(r.count) + ") without the host playing it: our own chain re-ran it; " +
            (stop < 0 ? std::string("no Stop input, left running") : called ? std::string("stopped") : std::string("Stop FAILED")));
    }
    m_replayChecks.swap(keep);
}

UObject* CutsceneWatch::InterpDataOf(UObject* interp) {
    if (!interp) return nullptr;
    if (UObject* d = Field<UObject*>(interp, Interp_InterpData)) return d;
    EngineBridge& eb = EngineBridge::Get();
    auto& links = Field<TArray<uint8_t>>(interp, SeqOp_VariableLinks);
    for (int l = 0; links.Data && l < std::min(links.Count, 24); ++l) {
        auto& vars = Field<TArray<UObject*>>(links.Data + static_cast<size_t>(l) * SeqVarLink_Stride, SeqVarLink_LinkedVariables);
        for (int v = 0; vars.Data && v < std::min(vars.Count, 4); ++v)
            if (vars.Data[v] && eb.IsA(vars.Data[v], "InterpData")) return vars.Data[v];
    }
    return nullptr;
}

// ---- v0.17.0 (protocol 430): host cutscenes and conversations start on clients too ---------------------------------
bool CutsceneWatch::IsCinematic(Op& o) {
    if (o.cinematic >= 0) return o.cinematic == 1;
    EngineBridge& eb = EngineBridge::Get();
    UObject* data = InterpDataOf(o.op);
    if (!data) return false;                         // v0.18.1: not known yet; ask again later (was cached as "no")
    o.cinematic = 0;
    auto& all = Field<TArray<UObject*>>(data, InterpData_InterpGroups);
    for (int i = 0; all.Data && i < std::min(all.Count, 64); ++i)
        if (all.Data[i] && eb.IsA(all.Data[i], "InterpGroupDirector")) { o.cinematic = 1; break; }
    return o.cinematic == 1;
}

void CutsceneWatch::HostSendStart(Op& o) {
    EngineBridge& eb = EngineBridge::Get();
    KismetOpStartPacket p{};
    p.kind = o.conv ? KismetOpKind::Conversation : KismetOpKind::Matinee;
    p.hostActivateCount = Field<int32_t>(o.op, SeqOp_ActivateCount);
    const std::string path = eb.FullPath(o.op, 12);
    CopyToField(p.path, path);
    p.pathHash = Fnv1a32(p.path);
    // v0.18.61: in hubs an ambient op (the Citadel's news screens, every 3-10 s) goes to nobody; it was logged as sent anyway
    if (!SendOpPacket(p, o.op)) return;
    Log(std::string("CutsceneWatch: told clients the host started ") + (o.conv ? "conversation op " : "cutscene ") + path);
}

std::string CutsceneWatch::SetOpLag(double seconds) {
    if (!NetManager::Get().IsClient()) return "a client only";
    if (!(seconds > 0.0 && seconds <= 120.0)) return "seconds 0.1-120";
    m_opLagMs = seconds * 1000.0;
    return "armed: the host's next conversation op is held " + std::to_string(static_cast<int>(seconds * 1000.0)) + " ms";
}

bool CutsceneWatch::LagHold(const uint8_t* data, size_t size) {
    if (m_lagReleasing || !data || size == 0) return false;
    if (m_laggedOps.empty()) {
        // armed: the hold starts with the host's next conversation op (v0.18.73), or with a host event of the same talk
        // that comes first (000797: BioSeqEvt_Conversation started the talk here before the op arrived)
        if (m_opLagMs <= 0.0) return false;
        const PacketType t = static_cast<PacketType>(data[0]);
        bool start = false;
        std::string what;
        if (t == PacketType::KismetOpStart && size >= sizeof(KismetOpStartPacket)) {
            const auto* p = reinterpret_cast<const KismetOpStartPacket*>(data);
            start = p->kind == KismetOpKind::Conversation;
            what = "conversation op " + SafeString(p->path);
        } else if (t == PacketType::KismetEventFired && size >= sizeof(KismetEventPacket)) {
            const auto* p = reinterpret_cast<const KismetEventPacket*>(data);
            const std::string path = SafeString(p->path);
            start = path.find("Conversation") != std::string::npos;
            what = "event " + path;
        }
        if (!start) return false;
        m_laggedDueMs = EngineBridge::NowMs() + m_opLagMs;
        m_opLagMs = 0.0;
        Log("CutsceneWatch: oplag: holding the host's Kismet from its " + what + " for " +
            std::to_string(static_cast<int>(m_laggedDueMs - EngineBridge::NowMs())) + " ms");
    }
    m_laggedOps.emplace_back(data, data + size);
    return true;
}

// v0.21.2 (moved here in v0.21.77): a host op in an airlock or decontamination arms the far-player pull. v0.21.77 (me3-qa 002839,
// E.3: Citadel II's BioD_Cat003_215Airlock door sends SFXSeqEvt_SFXDoorInteraction events and no op start): a host door-use or
// Used event there arms it too; other events (touches, level loads) in such a level don't
void CutsceneWatch::ArmPull(const std::string& path, double now, bool fromEvent) {
    std::string low = path;
    for (char& c : low) c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
    if (low.find("airlock") == std::string::npos && low.find("decon") == std::string::npos) return;
    if (fromEvent && low.find("doorinteraction") == std::string::npos && low.find("seqevent_used") == std::string::npos) return;
    if (GalaxyHelm::Get().WePilot()) return;        // v0.21.16: not a pilot
    if (m_pullArmMs <= 0) Log("CutsceneWatch: the host uses an airlock or decontamination (" + path + (fromEvent ? ", a door or use event" : "") +
                              "); a far-away player is pulled through after it");
    m_pullArmMs = now;
    m_pullPath = path;
}

void CutsceneWatch::NoteHostEvent(const char* path) {
    if (!path || !NetManager::Get().IsClient()) return;
    ArmPull(std::string(path), EngineBridge::NowMs(), true);
}

void CutsceneWatch::HandleOpStart(const KismetOpStartPacket& p) {
    if (p.kind == KismetOpKind::EnemyLoop) {         // v0.21.234 (E4519-1)
        if (m_enemyLoops.size() < 32) m_enemyLoops.push_back({ p.pathHash, SafeString(p.path), EngineBridge::NowMs(), EngineBridge::Get().WorldEpoch() });
        return;
    }
    if (p.kind == KismetOpKind::SceneAge) {          // v0.21.228: no start, only since when the host's runs
        const double t = EngineBridge::NowMs();
        if (m_sceneAges.size() < 16) m_sceneAges.push_back({ p.pathHash, t - p.reserved * 500.0, t });
        return;
    }
    PendingStart ps;
    ps.path = SafeString(p.path);
    ps.hash = p.pathHash;
    ps.kind = static_cast<uint8_t>(p.kind);
    ps.input = p.inputIndex;                        // v0.18.0 (protocol 431)
    ps.hostCount = p.hostActivateCount;             // v0.18.101
    if (p.kind == KismetOpKind::Matinee) ps.latePos = p.reserved * 0.5f;   // v0.21.225
    ps.arrivedMs = EngineBridge::NowMs();
    if (ps.kind == static_cast<uint8_t>(KismetOpKind::Op) && ps.input != kOpInputUnknown)   // v0.18.6 (T8.3)
        m_hostOpInput[ps.hash] = HostOpState{ ps.input, ps.arrivedMs, ps.hostCount };
    m_hostStartMs[ps.hash] = ps.arrivedMs;          // v0.18.4 (S3.3)
    if (ps.kind == static_cast<uint8_t>(KismetOpKind::Conversation)) {   // v0.21.231
        m_hostTalkMs = ps.arrivedMs;
        if (m_late.op && m_late.levelGone) StopLateScene();
    }
    if (ps.kind == static_cast<uint8_t>(KismetOpKind::Matinee)) ++m_sceneRuns[ps.hash].host;   // v0.21.168
    // v0.21.169: the host started it right after us: no lead worth a camera of its own
    if (m_ahead.op && ps.hash == m_ahead.hash && ps.arrivedMs - m_ahead.startMs < kLateSceneMs) m_ahead = AheadScene{};
    if (m_late.op && ps.kind == static_cast<uint8_t>(KismetOpKind::Matinee) && ps.hash != m_late.hash && m_late.otherSinceMs <= 0)
        m_late.otherSinceMs = ps.arrivedMs;          // v0.21.160: the host is at another cutscene
    ArmPull(ps.path, ps.arrivedMs, false);           // v0.21.2: the host went through an airlock or decontamination
    ps.order = WorldOrder::Get().Arrived(WorldOrder::Start, ps.path);   // v0.21.205 (S3, log only)
    m_starts.push_back(ps);
    if (m_starts.size() > 64) m_starts.erase(m_starts.begin());
}

// v0.21.69 (the user's two-PC run on v0.21.68, 12 Dec, Grunt intro on the client): the client reached Tuchanka before the host,
// so its own Kismet ran the shuttle-in talk (krogru_shuttle_in_v_dlg). The host's ended when its Grunt talk began; ours went round
// again, and the host's StartConversation_6 (krogru_kroganteam_grunt_m_dlg) was skipped here as "a conversation is already
// running here": camera-only for 80 s. One full conversation runs at a time, so when the host starts another conversation than
// ours and its dialogue state doesn't name ours, ours is over on the host: it ends here (BioConversationManager.RemoveConversation,
// as KismetSync::LocalTalkGuard) and the host's starts. The same conversation, or one the host still runs, stays.
bool CutsceneWatch::HostTalkStartWaits() const {
    for (const PendingStart& ps : m_starts)
        if (ps.kind == static_cast<uint8_t>(KismetOpKind::Conversation)) return true;
    return false;
}

bool CutsceneWatch::EndOurOtherTalkFor(const PendingStart& ps) {
    EngineBridge& eb = EngineBridge::Get();
    WorldSync& ws = WorldSync::Get();
    if (!ps.op || !eb.IsA(ps.op, "SFXSeqAct_StartAmbientConv")) return false;
    UObject* want = Field<UObject*>(ps.op, StartAmbientConv_Conv);
    UObject* ctrl = ws.LocalTalk();
    UObject* ours = ctrl ? Field<UObject*>(ctrl, ConvController_ConvData) : nullptr;
    if (!want || !ours || want == ours || !eb.IsLiveObject(ours)) return false;
    const int32_t ourRes = Field<int32_t>(ours, Conversation_ResRefID);
    const int32_t wantRes = eb.IsLiveObject(want) ? Field<int32_t>(want, Conversation_ResRefID) : 0;
    const DialogueStatePacket& host = ws.RemoteDialogue();
    if (host.active && host.conversationResRef == ourRes) return false;   // the host is still in ours
    UObject* wi = eb.WorldInfo();
    UObject* mgr = wi ? Field<UObject*>(wi, BioWorldInfo_ConversationManager) : nullptr;
    Parms::RemoveConversation rc{ ctrl, {} };
    const bool ended = mgr && eb.Call(mgr, "RemoveConversation", "BioConversationManager", &rc);
    const bool clear = ended && !ws.LocalConversationRunning();
    Log("CutsceneWatch: the host's conversation op " + ps.path + " (conversation " + std::to_string(wantRes) + ") meets our own conversation " +
        std::to_string(ourRes) + " (" + eb.NameWithNumber(ours) + "), which the host isn't in (host: " +
        (host.active ? "conversation " + std::to_string(host.conversationResRef) : std::string("none")) + "): " +
        (!ended ? "RemoveConversation FAILED" : clear ? "ours ended here; the host's starts" : "ours ended, but a conversation still runs here"));
    return clear;
}

// v0.21.90 (me3-qa 003167, v0.21.89, Tuchanka's CineCrash): the host's matinee ended and its chain ran Toggle_0 -> ToggleHidden_2
// -> ToggleHidden_0 -> Toggle_2 -> Toggle_4 -> Toggle_3 -> ... -> PMExecuteTransition_1, ToggleSave_4, SetStreamingState_0/1/4,
// SaveGame_2, FinishSequence_0. Six of them came as host starts in one batch and each was started here in the same pass, so the
// chain's tail ran six times here (the plot transition too). A due start that an op we started in the last second leads to
// waits for that chain instead (the ActivateCount check drops it once the chain has run it); a chain that doesn't reach it in
// kChainWaitMs (a latent op between) starts it as before.
// v0.21.95 (me3-qa 003191, v0.21.94): the scene's first batch (Toggle_0, ToggleHidden_1, SetStreamingState_2, Gate_0) still ran
// twice here: we started the host's Toggle_0 1581 ms after its start came, and 57 ms later KismetSync's last resort for the
// host's SeqEvent_Used_0 (refused 3 times here: our Shepard was far from the point of interest) started SetTargetable_0, whose
// chain ran Toggle_0 again. A host event KismetSync still waits to run counts as a start here too: its chain will run the op.
UObject* CutsceneWatch::StartedOpLeadingTo(UObject* op, double now, bool* fromEvent) {
    EngineBridge& eb = EngineBridge::Get();
    if (fromEvent) *fromEvent = false;
    for (const auto& st : m_ourStartMs) {
        UObject* root = st.first;
        if (!root || root == op || now - st.second > 1000.0 || !eb.IsLiveObject(root) || eb.IsPendingKill(root)) continue;
        if (ChainReaches(root, op)) return root;
    }
    for (UObject* evt : KismetSync::Get().WaitingHostEvents()) {
        if (!evt || evt == op || !eb.IsLiveObject(evt) || eb.IsPendingKill(evt)) continue;
        if (ChainReaches(evt, op)) { if (fromEvent) *fromEvent = true; return evt; }
    }
    return nullptr;
}

void CutsceneWatch::ChainWontRun(UObject* evt, double now) {
    EngineBridge& eb = EngineBridge::Get();
    m_ourStartMs.erase(evt);   // it started nothing here
    for (PendingStart& ps : m_starts) {
        if (!evt || !ps.op || !eb.IsLiveObject(ps.op) || eb.IsPendingKill(ps.op)) continue;
        // v0.21.199 (S1, me3-qa 004277, Grunt's mission: the fall started here 1.8 s after the host's): a start that still gives our own
        // chain its first 1.5 s waits for nothing when this event's chain was the one to run it
        const bool fresh = ps.chainWaitUntilMs <= 0 && !ps.chainDead && now - ps.arrivedMs < kOpStartDelayMs && ChainReaches(evt, ps.op);
        if (!fresh && (ps.chainFrom != evt || now >= ps.chainWaitUntilMs)) continue;
        UObject* other = nullptr;
        for (const auto& st : m_ourStartMs) {
            UObject* root = st.first;
            if (!root || root == ps.op || now - st.second > kChainWaitMs || !eb.IsLiveObject(root) || eb.IsPendingKill(root)) continue;
            if (ChainReaches(root, ps.op)) { other = root; break; }
        }
        if (!other)
            for (UObject* w : KismetSync::Get().WaitingHostEvents())
                if (w && w != evt && w != ps.op && eb.IsLiveObject(w) && !eb.IsPendingKill(w) && ChainReaches(w, ps.op)) { other = w; break; }
        if (m_chainWaitLogs < 40) {
            ++m_chainWaitLogs;
            Log("CutsceneWatch: the host's start of " + ps.path + ": " + eb.NameWithNumber(evt) + "'s chain won't run here; " +
                (other ? "still waiting, " + eb.NameWithNumber(other) + " leads to it too"
                       : "no longer waiting for it (" +
                             std::to_string(static_cast<int>((fresh ? ps.arrivedMs + kOpStartDelayMs : ps.chainWaitUntilMs) - now)) + " ms saved)"));
        }
        if (other) continue;
        if (fresh) ps.chainDead = true; else ps.chainWaitUntilMs = now;
    }
}

bool CutsceneWatch::HostSceneBehind(UObject* root) {
    EngineBridge& eb = EngineBridge::Get();
    for (const PendingStart& ps : m_starts)
        if (root && ps.kind == static_cast<uint8_t>(KismetOpKind::Matinee) && ps.op && eb.IsLiveObject(ps.op) && !eb.IsPendingKill(ps.op) &&
            ChainReaches(root, ps.op)) return true;
    return false;
}

std::vector<std::pair<UObject*, int32_t>> CutsceneWatch::RestOfChain(UObject* root, UObject* ran, double now) {
    EngineBridge& eb = EngineBridge::Get();
    std::vector<std::pair<UObject*, int32_t>> rest;
    struct Step { UObject* op; int from; int out; };
    std::vector<Step> seen{ { root, -1, -1 } };
    auto targetsOf = [&](UObject* op, int out) -> TArray<uint8_t>* {
        auto& outs = Field<TArray<uint8_t>>(op, SeqOp_OutputLinks);
        return outs.Data && out < std::min(outs.Count, 16) ? &Field<TArray<uint8_t>>(outs.Data + static_cast<size_t>(out) * SeqOutputLink_Stride, SeqOutputLink_Links) : nullptr;
    };
    int at = -1;
    for (size_t i = 0; root && ran && at < 0 && i < seen.size() && seen.size() < 160; ++i) {
        UObject* const from = seen[i].op;
        for (int l = 0; at < 0; ++l) {
            TArray<uint8_t>* targets = targetsOf(from, l);
            if (!targets) break;
            for (int k = 0; targets->Data && k < std::min(targets->Count, 16); ++k) {
                UObject* to = Field<UObject*>(targets->Data + static_cast<size_t>(k) * SeqOutputInputLink_Stride, SeqOutputInputLink_LinkedOp);
                if (!to || !eb.IsLiveObject(to) || std::any_of(seen.begin(), seen.end(), [&](const Step& s) { return s.op == to; })) continue;
                seen.push_back({ to, static_cast<int>(i), l });
                if (to == ran) { at = static_cast<int>(seen.size()) - 1; break; }
            }
        }
    }
    for (; at > 0; at = seen[static_cast<size_t>(at)].from) {
        const Step& s = seen[static_cast<size_t>(at)];
        TArray<uint8_t>* targets = targetsOf(seen[static_cast<size_t>(s.from)].op, s.out);
        for (int k = 0; targets && targets->Data && k < std::min(targets->Count, 16); ++k) {
            uint8_t* link = targets->Data + static_cast<size_t>(k) * SeqOutputInputLink_Stride;
            UObject* to = Field<UObject*>(link, SeqOutputInputLink_LinkedOp);
            if (!to || to == s.op || to == ran || !eb.IsLiveObject(to) || eb.IsPendingKill(to) || ChainReaches(to, ran)) continue;
            const auto ours = m_ourStartMs.find(to);
            if ((ours != m_ourStartMs.end() && now - ours->second < 5000.0) || StartedHereFrom(to, now, 5000.0)) continue;
            const Op* o = FindOp(to);
            if (o && o->lastRunMs > 0 && now - o->lastRunMs < 5000.0) continue;
            rest.emplace_back(to, Field<int32_t>(link, SeqOutputInputLink_InputLinkIdx));
        }
    }
    return rest;
}

UObject* CutsceneWatch::StartedHereFrom(UObject* root, double now, double withinMs) {
    EngineBridge& eb = EngineBridge::Get();
    if (!root) return nullptr;
    for (const auto& st : m_ourStartMs) {
        UObject* op = st.first;
        if (!op || op == root || now - st.second > withinMs || !eb.IsLiveObject(op) || eb.IsPendingKill(op)) continue;
        if (ChainReaches(root, op)) return op;
    }
    return nullptr;
}

// v0.21.103 (me3-qa 003258, 003263 with the client's window focused: Tuchanka's wormsign radio stopped after its first node here
// in every run): on the host WormsignBanter's chain runs PMExecuteTransition_2 -> InterruptAmbientConversation_3 ->
// StartConversation_8 in one frame, so the interrupt meets no conversation. Here StartConversation_8 came as the host's start
// (started 400 ms after it arrived; its trigger is a player-only touch) and our own chain reached InterruptAmbientConversation_3
// ~0.4 s later (the touch's 400 ms fired check), which ended the radio we had just started: its next node never ran here
// (BioSeqEvt_ConvNode_57 -> Interp_57). EngineBridge skips our own interrupt whose chain starts a conversation op the host's
// start already began here.
UObject* CutsceneWatch::HostTalkStartedFrom(UObject* root, double now, double withinMs) {
    EngineBridge& eb = EngineBridge::Get();
    if (!root) return nullptr;
    for (const auto& st : m_hostTalkStartMs) {
        UObject* op = st.first;
        if (!op || op == root || now - st.second > withinMs || !eb.IsLiveObject(op) || eb.IsPendingKill(op)) continue;
        if (ChainReaches(root, op)) return op;
    }
    return nullptr;
}

UObject* CutsceneWatch::PlayingMatineeLeadingTo(UObject* op) {
    EngineBridge& eb = EngineBridge::Get();
    for (const Op& o : m_ops) {
        if (!o.interp || o.op == op || !Alive(o) || eb.IsPendingKill(o.op)) continue;
        const uint32_t fl = Field<uint32_t>(o.op, Interp_Flags);
        if (!(fl & Interp_bIsPlaying) || (fl & (Interp_bLooping | Interp_bPaused))) continue;
        if (ChainReaches(o.op, op)) return o.op;
    }
    return nullptr;
}

UObject* CutsceneWatch::HostStartBeyond(UObject* root, double now, double minAgeMs, std::vector<UObject*>& seen) {
    EngineBridge& eb = EngineBridge::Get();
    auto leads = [&](UObject* op, double atMs) {
        if (!op || op == root || now - atMs < minAgeMs || now - atMs > 5000.0 || std::find(seen.begin(), seen.end(), op) != seen.end()) return false;
        seen.push_back(op);                                 // one walk of the chain per op
        return eb.IsLiveObject(op) && !eb.IsPendingKill(op) && ChainReaches(root, op, true);
    };
    for (const PendingStart& ps : m_starts) if (leads(ps.op, ps.arrivedMs)) return ps.op;
    for (const auto& st : m_ourStartMs) if (leads(st.first, st.second)) return st.first;
    return nullptr;
}

bool CutsceneWatch::ChainReaches(UObject* root, UObject* op, bool throughRefs) {
    EngineBridge& eb = EngineBridge::Get();
    {
        std::vector<UObject*> frontier{ root }, seen{ root };
        for (int depth = 0; depth < 24 && !frontier.empty() && seen.size() < 160; ++depth) {
            std::vector<UObject*> next;
            for (UObject* from : frontier) {
                auto& outs = Field<TArray<uint8_t>>(from, SeqOp_OutputLinks);
                for (int l = 0; outs.Data && l < std::min(outs.Count, 16); ++l) {
                    auto& targets = Field<TArray<uint8_t>>(outs.Data + static_cast<size_t>(l) * SeqOutputLink_Stride, SeqOutputLink_Links);
                    for (int k = 0; targets.Data && k < std::min(targets.Count, 16); ++k) {
                        UObject* to = Field<UObject*>(targets.Data + static_cast<size_t>(k) * SeqOutputInputLink_Stride, SeqOutputInputLink_LinkedOp);
                        if (!to) continue;
                        if (to == op) return true;
                        if (std::find(seen.begin(), seen.end(), to) != seen.end() || !eb.IsLiveObject(to)) continue;
                        seen.push_back(to);
                        next.push_back(to);
                        // v0.21.93 (me3-qa 003180): a sub-sequence's FinishSequence fires its Sequence's outputs in the parent
                        // (ANIMCUTSCENE_Kro002_Convoy_pt1's Toggle_0 -> ... -> FinishSequence -> CineCrash's ToggleHidden_2)
                        if (eb.IsA(to, "SeqAct_FinishSequence")) {
                            UObject* seq = Field<UObject*>(to, Object_Outer);
                            if (seq && eb.IsLiveObject(seq) && eb.IsA(seq, "Sequence") && std::find(seen.begin(), seen.end(), seq) == seen.end()) {
                                seen.push_back(seq);
                                next.push_back(seq);
                                // v0.21.242 (E4562-1): a referenced sequence's outputs are linked on the SequenceReference around it
                                UObject* ref = throughRefs ? Field<UObject*>(seq, Object_Outer) : nullptr;
                                if (ref && eb.IsLiveObject(ref) && eb.IsA(ref, "SequenceReference") && std::find(seen.begin(), seen.end(), ref) == seen.end()) {
                                    seen.push_back(ref);
                                    next.push_back(ref);
                                }
                            }
                        }
                    }
                }
            }
            frontier.swap(next);
        }
    }
    return false;
}

// v0.21.183 (004179, 003828: London's far AA gun fired about twice as often here): BioD_End001_200AAGun's Firing_Cycle starts at
// LevelIsLive and leads back to itself every 16 s. Ours runs a few seconds beside the host's, so the 1.5 s wait ended and the host's
// turn was started here between two of our own. Only when our own Kismet, not our start, ran it last; if our loop stops, the host's
// starts count again after kOwnLoopMs.
bool CutsceneWatch::RunsInOwnLoop(UObject* op, double now) {
    const Op* o = FindOp(op);
    if (!o || o->lastRunMs <= 0 || now - o->lastRunMs > kOwnLoopMs) return false;
    auto ours = m_ourStartMs.find(op);
    if (ours != m_ourStartMs.end() && o->lastRunMs < ours->second + 1000.0) return false;   // Report sees a run up to 200 ms late
    return ChainReaches(op, op);
}

// v0.21.202 (E4307-1, me3-qa 004307: the arena's client at 2.5 frames a second for a minute): each start without an op made the path of
// every watched op anew in every tick (6 to 7 ms a start; about 55 starts whose ops aren't watched here waited 25 s each). The same
// lookup, for all of them at once and with kept hashes; a match counts only if the op's path has that hash now.
void CutsceneWatch::FindWaitingStarts(double now) {
    std::unordered_map<uint32_t, UObject*> want;
    for (const PendingStart& ps : m_starts) if (!ps.op) want.emplace(ps.hash, nullptr);
    if (want.empty()) return;
    EngineBridge& eb = EngineBridge::Get();
    size_t left = want.size();
    for (Op& o : m_ops) {
        bool fresh = false;
        if (o.pathHashMs <= 0 || now - o.pathHashMs > kPathHashMs) {
            if (!Alive(o)) continue;
            o.pathHash = Fnv1a32(eb.FullPath(o.op, 12).c_str());
            o.pathHashMs = now;
            fresh = true;
        }
        const auto it = want.find(o.pathHash);
        if (it == want.end() || it->second || !Alive(o)) continue;
        if (!fresh && Fnv1a32(eb.FullPath(o.op, 12).c_str()) != o.pathHash) { o.pathHashMs = 0; continue; }
        it->second = o.op;                              // the first one in m_ops, as before
        if (--left == 0) break;
    }
    for (PendingStart& ps : m_starts) if (!ps.op) ps.op = want[ps.hash];
}

void CutsceneWatch::ClientApplyOpStarts(double now) {
    const double hubFight = SquadManager::Get().HubFightSinceMs();   // v0.21.178 (E4117-1): see KismetSync::ClientApplyPending
    if (hubFight > 0 && hubFight != m_hubFightDropped && EngineBridge::Get().InMission()) {
        m_hubFightDropped = hubFight;
        if (!m_starts.empty()) Log("CutsceneWatch: " + std::to_string(m_starts.size()) + " host op starts from before we joined the fight here dropped");
        m_starts.clear();
    }
    if (m_starts.empty()) return;
    EngineBridge& eb = EngineBridge::Get();
    WorldSync& ws = WorldSync::Get();
    std::vector<PendingStart> keep;
    std::vector<bool> isNew;                            // v0.21.202: had no op before this tick
    for (const PendingStart& ps : m_starts) isNew.push_back(!ps.op);
    FindWaitingStarts(now);
    size_t at = 0;
    for (PendingStart& ps : m_starts) {
        const char* kind = ps.kind == 2 ? "conversation op" : ps.kind == 3 ? "op" : "cutscene";
        // v0.21.244 (E4567-2): its level went and another object sits at the op's address now
        if (!isNew[at] && ps.op && eb.IsLiveObject(ps.op) && !eb.IsPendingKill(ps.op)) {
            const std::string path = eb.FullPath(ps.op, 12);
            if (Fnv1a32(path.c_str()) != ps.opPathHash) {
                Log(std::string("CutsceneWatch: the host's ") + kind + " " + ps.path + " is gone here, " + path + " is at its address now; looking it up again");
                ps.op = nullptr;
                ps.byPathTried = false;
                keep.push_back(ps);
                ++at;
                continue;
            }
        }
        if (isNew[at++]) {                              // found among the ops we watch (same path on both machines), or not yet
            if (ps.op && (!eb.IsLiveObject(ps.op) || eb.IsPendingKill(ps.op))) ps.op = nullptr;   // gone since, by a start before it
            // v0.18.15 (L9): an op we don't watch (the level's flashlight handler) is found by its path
            if (!ps.op && !ps.byPathTried && ps.kind == static_cast<uint8_t>(KismetOpKind::Op) && now - ps.arrivedMs > 200.0) {
                ps.byPathTried = true;                      // a whole GObjects walk: once per start
                // v0.21.202: a path that fills the packet's field was cut there (the host's hash is the cut path's too): it names no
                // object, so no walk for it
                const bool cut = ps.path.size() + 1 >= kMaxKismetPath;
                UObject* byPath = cut ? nullptr : eb.FindObjectByPath(ps.path, "SequenceOp");
                if (byPath && !eb.IsPendingKill(byPath)) ps.op = byPath;
            }
            if (!ps.op) {
                // v0.18.15 (WORKLIST_2026-10-25 L6.3, the Normandy summit: "was not found here; not started" 30 times): the op's
                // level isn't loaded here (in hubs clients don't follow the host's streaming); stream it in and wait for it
                if (ps.streamAskedMs <= 0 && now - ps.arrivedMs > 500.0) AskLevelFor(ps, kind, now);
                const double ttl = ps.streamAskedMs > 0 ? ps.streamAskedMs + kStreamStartTtlMs : ps.arrivedMs + kOpStartTtlMs;
                if (now > ttl) Log(std::string("CutsceneWatch: the host's ") + kind + " " + ps.path + " was not found here; not started" +
                                   (ps.streamAskedMs > 0 ? " (its level was asked for " + std::to_string(static_cast<int>((now - ps.streamAskedMs) / 1000)) + " s ago)" : ""));
                else keep.push_back(ps);
                continue;
            }
            ps.opPathHash = Fnv1a32(eb.FullPath(ps.op, 12).c_str());   // v0.21.244
            ps.countAtArrival = Field<int32_t>(ps.op, SeqOp_ActivateCount);
            // v0.18.0: our own Kismet ran it just before the host's start arrived (a mirrored event, a touch).
            if (Op* o = FindOp(ps.op)) ps.ranJustBefore = o->lastRunMs > 0 && ps.arrivedMs - o->lastRunMs < 3000.0;
            // v0.18.101 (QA 000945/000950/000994's op net: the power tutorial's SetObjective_1, SetInt_0 and Gate_6 ran twice here):
            // our own chain had run the op ~6 s before the host's start came (we were ahead), past the 3 s above, and the start
            // ran it again. ActivateCount counts the run at Activated on both screens (the host sends its count with the start);
            // ours, less our own put-backs, at or above the host's means we already ran it as often.
            {
                auto pb = m_putBacks.find(ps.op);
                const int32_t ours = ps.countAtArrival - (pb == m_putBacks.end() ? 0 : pb->second);
                ps.ranAsOften = ps.hostCount > 0 && ours >= ps.hostCount;
                if (ps.ranAsOften && m_asOftenLogs < 30) {
                    ++m_asOftenLogs;
                    Log(std::string("CutsceneWatch: the host's op ") + ps.path + ": our own Kismet already ran it as often (here " + std::to_string(ours) +
                        ", host " + std::to_string(ps.hostCount) + "); not started again");
                }
                // v0.21.168 (E3969-1, me3-qa 003969: the client, 18 s ahead, had played the shuttle's last four shots; its level was
                // dropped and put back, the new ops had ActivateCount 0, and each host start played its shot again over Grunt's scene)
                auto sr = m_sceneRuns.find(ps.hash);
                if (!ps.ranAsOften && ps.countAtArrival == 0 && sr != m_sceneRuns.end() && ps.kind == static_cast<uint8_t>(KismetOpKind::Matinee) &&
                    sr->second.here > 0 && sr->second.here >= sr->second.host && ps.arrivedMs - sr->second.lastHereMs < kSceneRunsMs) {
                    ps.ranAsOften = true;
                    if (m_asOftenLogs < 30) {
                        ++m_asOftenLogs;
                        Log("CutsceneWatch: the host's cutscene " + ps.path + ": it ran here " + std::to_string(static_cast<int>((ps.arrivedMs - sr->second.lastHereMs) / 1000)) +
                            " s ago, before its level reloaded (runs here " + std::to_string(sr->second.here) + ", host's starts " +
                            std::to_string(sr->second.host) + "); not started again");
                    }
                }
            }
        }
        if (eb.IsPendingKill(ps.op)) {
            // v0.18.15 (L6.2, the computer room: black for 7 s while 625ScenePrep came back): its level comes back in; we wait
            if (ps.streamAskedMs <= 0) {
                Log(std::string("CutsceneWatch: the host's ") + kind + " " + ps.path + " was unloaded here; asking for its level back");
                ps.op = nullptr;
                AskLevelFor(ps, kind, now);
                keep.push_back(ps);
            } else {
                Log(std::string("CutsceneWatch: the host's ") + kind + " " + ps.path + " was unloaded here");
            }
            continue;
        }
        // Our own Kismet (or the mirrored event) ran it: nothing to do. v0.18.8b (22c M4): but a flashlight our own run put
        // in the other state goes to the host's
        if (Field<int32_t>(ps.op, SeqOp_ActivateCount) > ps.countAtArrival || ps.ranJustBefore || ps.ranAsOften) {
            if (ps.talkWaited && m_chainWaitLogs < 40) {   // v0.21.105
                ++m_chainWaitLogs;
                Log(std::string("CutsceneWatch: our own conversation ran the host's line ") + ps.path + " here (" +
                    std::to_string(static_cast<int>(now - ps.arrivedMs)) + " ms after the host's start came)");
            }
            if (ps.input <= 1 && eb.IsA(ps.op, "SFXSeqAct_AttachWeaponFlashlight")) {
                Parms::ForceActivateInput f{ ps.input };
                const bool ok = eb.Call(ps.op, "ForceActivateInput", "SequenceOp", &f);
                m_ourStartMs[ps.op] = now;
                m_lightCheckAtMs = now + 300.0;
                Log("CutsceneWatch: our own flashlight handler ran " + ps.path + "; put to the host's " + (ps.input == 0 ? "on" : "off") + ": " + (ok ? "OK" : "FAILED"));
            }
            continue;
        }
        // v0.21.262 (E233-1, me3-qa RUNT2 000233: the dream after Tuchanka ended without the boy here): the dream's stages go by our own Shepard's
        // distance to the boy and ran late, inside the final scene. On the host Gate_0 leads to that scene: it ends the stages' waits first. Ours runs
        // now and its chain starts the scene; if it doesn't, the scene is started below after the usual wait.
        if (!ps.gateTried && ps.kind != 2) {
            static const std::string kEnd = ".dream02.seqact_interp_2";
            std::string low = ps.path;
            for (char& c : low) if (c >= 'A' && c <= 'Z') c = static_cast<char>(c + 32);
            if (low.size() > kEnd.size() && low.compare(low.size() - kEnd.size(), kEnd.size(), kEnd) == 0) {
                ps.gateTried = true;
                const std::string gatePath = ps.path.substr(0, ps.path.size() - std::string("SeqAct_Interp_2").size()) + "SeqAct_Gate_0";
                UObject* gate = eb.FindObjectByPath(gatePath, "SeqAct_Gate");
                Parms::ForceActivateInput g{ 0 };
                const bool ok = gate && eb.IsLiveObject(gate) && !eb.IsPendingKill(gate) && eb.Call(gate, "ForceActivateInput", "SequenceOp", &g);
                Log("CutsceneWatch: the dream's final scene: " + std::string(ok ? "our own gate runs first (the boy's stages stop, its chain starts the scene)"
                                                                                : gate ? "our own gate's start FAILED" : "our own gate wasn't found"));
                if (ok && m_showWatch.size() < 16) m_showWatch.push_back(ShowWatch{ ps.op, ps.hash, now + 8000.0 });   // the boy shown as on the host
            }
        }
        // v0.21.240 (E4544-1): our own chain in this level waits for the host's streaming states (WorldSync::HoldStreamStateOp): it runs this
        // op with the steps before it, in up to 1.5 s after the wait
        if (WorldSync::Get().StreamHoldIn(ps.path)) {
            if (ps.streamHeldMs <= 0 && m_chainWaitLogs < 40) {
                ++m_chainWaitLogs;
                Log(std::string("CutsceneWatch: the host's ") + kind + " " + ps.path + ": not started here yet, our own chain waits for the host's streaming states");
            }
            ps.streamHeldMs = now;
        }
        if (ps.streamHeldMs > 0 && now - ps.streamHeldMs < kOpStartDelayMs) { keep.push_back(ps); continue; }
        // v0.18.6 (T8.1): a conversation starts almost at once (its player-only triggers fire only on the host now, so
        // ours won't start it); other ops still give our own chain 1.5 s.
        const bool prompt = ps.kind == 2 || eb.IsA(ps.op, "SFXSeqAct_DummyWeaponFire");   // conversations and scripted shots
        if (!ps.chainDead && now - ps.arrivedMs < (prompt ? kConvStartDelayMs : kOpStartDelayMs)) { keep.push_back(ps); continue; }
        const bool isInterp = eb.IsA(ps.op, "SeqAct_Interp");
        // v0.18.6 (T9): the host's scripted shots play here as effects only (the host's shots did the damage)
        if (eb.IsA(ps.op, "SFXSeqAct_DummyWeaponFire")) Field<uint32_t>(ps.op, DummyFire_Flags184) |= DummyFire_bSuppressDamage;
        int input = ps.input;
        if (input == kOpInputUnknown) input = isInterp ? 0 : std::max(0, InputByName(ps.op, "Toggle"));   // v0.18.0: unknown = Play / Toggle
        auto& ins = Field<TArray<uint8_t>>(ps.op, SeqOp_InputLinks);
        if (!ins.Data || input >= ins.Count) { Log(std::string("CutsceneWatch: the host's ") + kind + " " + ps.path + ": input " + std::to_string(input) + " doesn't exist here"); continue; }
        std::string skip;
        if (ps.kind != 2 && isInterp && input == 0 && (Field<uint32_t>(ps.op, Interp_Flags) & Interp_bIsPlaying)) skip = "it is already playing here";
        else if (ps.kind == 2 && ws.LocalConversationRunning() && !EndOurOtherTalkFor(ps)) skip = "a conversation is already running here";
        // v0.18.22 (WORKLIST_2026-10-27 S7: 21:48:45 "the host's hub scene with Liara T'Soni: we keep walking (banner)", then the
        // conversation started here anyway and stayed 2-3 lines behind): a player told to keep walking doesn't play it
        else if (ps.kind == 2 && InHub() && HubSceneNotWatching()) skip = "we were told to keep walking (the host's hub scene isn't ours to watch)";
        // v0.21.16 (ME3 people session 26 Nov, crash 1 at 22:23:03: the host's war room guard scene and its airlock SecurityScan
        // started here while we flew the galaxy map; the scan took our Shepard, the CIC and galaxy map levels streamed under
        // the open map, and the game crashed at MassEffect3.exe+0xa093a5): a pilot's map is never left for a host hub scene
        else if (InHub() && GalaxyHelm::Get().WePilot()) skip = "we fly the galaxy map (a host hub scene doesn't take a pilot)";
        // v0.18.4 (WORKLIST_2026-10-20d S3.2, Garrus's "busy calibrating" line played twice): a short line the host has
        // already finished isn't started here after it
        // v0.18.6 (T8.1): only a start that waited (our world was still settling) and whose conversation the host has ended
        // since; a fresh one plays even before the host's dialogue state arrives (barks never send one).
        else if (ps.kind == 2 && now - ps.arrivedMs > 3000.0 && !ws.RemoteDialogue().active) skip = "the host's conversation is already over";
        if (skip.empty() && ps.latePos > 0 && isInterp) {   // v0.21.225
            UObject* data = InterpDataOf(ps.op);
            const float len = data && eb.IsLiveObject(data) ? Field<float>(data, InterpData_InterpLength) : 0.0f;
            if (ps.latePos + static_cast<float>((now - ps.arrivedMs) / 1000.0) > len - kLateSceneLeftS) skip = "the host's is nearly over";
        }
        if (skip.empty() && ps.kind != 2 && isInterp && input == 0 && eb.InMission()) {   // v0.21.183
            Op* own = FindOp(ps.op);
            if (own && !IsCinematic(*own) && RunsInOwnLoop(ps.op, now)) {
                if (m_ownLoopLogs++ < 40)
                    Log(std::string("CutsceneWatch: the host's ") + kind + " " + ps.path + ": not started here, our own Kismet runs it in a loop (last " +
                        std::to_string(static_cast<int>((now - own->lastRunMs) / 1000)) + " s ago)");
                continue;
            }
        }
        if (!skip.empty()) { Log(std::string("CutsceneWatch: the host's ") + kind + " " + ps.path + ": not started here, " + skip); continue; }
        // v0.21.105 (me3-qa 003285, also 003239/003249/003269: kro002_arrive_at_shroud_m_D Interp_34 ran twice here): a line
        // of a conversation that runs here is started by that conversation's own node (BioSeqEvt_ConvNode -> Interp). Ours ran
        // ~1.6 s behind the host's, so the 1.5 s wait started the host's line early and our node played it again; such a
        // start now waits for our conversation's node (kTalkLineWaitMs at most from its arrival), then starts as before.
        if (ps.kind != 2 && isInterp && input == 0 && now - ps.arrivedMs < kTalkLineWaitMs) {
            const std::string line = TalkRoot(ps.path);
            if (!line.empty() && TalkRunsLine(ps.op, line)) {
                if (!ps.talkWaited && m_chainWaitLogs < 40) {
                    ++m_chainWaitLogs;
                    Log(std::string("CutsceneWatch: the host's ") + kind + " " + ps.path + ": not started here yet, its conversation runs here " +
                        "and its own node starts it; waiting for it (" + std::to_string(static_cast<int>(kTalkLineWaitMs / 1000)) + " s at most)");
                }
                ps.talkWaited = true;
                keep.push_back(ps);
                continue;
            }
        }
        // v0.21.98 (003207): a matinee still playing here leads to it: its Completed chain will run it here
        if (ps.kind != 2 && ps.chainWaitUntilMs <= 0 && now - ps.arrivedMs < kMatineeWaitMs) {
            if (UObject* mat = PlayingMatineeLeadingTo(ps.op)) {
                if (!ps.matineeWaited && m_chainWaitLogs < 40) {
                    ++m_chainWaitLogs;
                    Log(std::string("CutsceneWatch: the host's ") + kind + " " + ps.path + ": not started here yet, " + eb.NameWithNumber(mat) +
                        " is still playing here and leads to it; waiting for it (" + std::to_string(static_cast<int>(kMatineeWaitMs / 1000)) + " s at most)");
                }
                ps.matineeWaited = true;
                keep.push_back(ps);
                continue;
            }
            if (ps.matineeWaited) ps.chainWaitUntilMs = now + kChainWaitMs;   // it stopped: its chain gets the usual wait
        }
        // v0.21.90 (003167): an op we just started leads to this one: its chain runs it (see StartedOpLeadingTo)
        if (ps.chainWaitUntilMs <= 0) {
            bool fromEvent = false;
            if (UObject* from = StartedOpLeadingTo(ps.op, now, &fromEvent)) {
                // v0.21.199 (S1, 004277 and 004257: Grunt's scene 4.4 s behind the host's, 3 s of it this wait, in every run): a
                // conversation the host found running (HostConvFallbackTick, count 0) comes a second after it began there; a chain of
                // ours that works has started it by then
                const double wait = ps.kind == 2 && ps.hostCount == 0 ? kFoundTalkWaitMs : kChainWaitMs;
                ps.chainWaitUntilMs = now + wait;
                ps.chainFrom = from;
                if (m_chainWaitLogs < 40) {
                    ++m_chainWaitLogs;
                    Log(std::string("CutsceneWatch: the host's ") + kind + " " + ps.path + ": not started here yet, " + eb.NameWithNumber(from) +
                        (fromEvent ? " (a host event still waiting to run here)" : " (started here just now)") + " leads to it; its chain gets " +
                        (wait < 1000.0 ? std::to_string(static_cast<int>(wait)) + " ms (the host found it running)"
                                       : std::to_string(static_cast<int>(wait / 1000)) + " s"));
                }
                keep.push_back(ps);
                continue;
            }
        } else if (now < ps.chainWaitUntilMs) { keep.push_back(ps); continue; }
        else if (m_chainWaitLogs < 40) {
            ++m_chainWaitLogs;
            Log(std::string("CutsceneWatch: the host's ") + kind + " " + ps.path + ": the chain that leads to it didn't run it here; started now");
        }
        // v0.18.15 (L6.1, the Liara intro black on both clients for a minute): before a host scene starts here, every level the
        // host shows is shown here too (its cameras and actors are in them); the levels here are logged
        if (ps.kind != 3) {
            const int shown = ws.ShowHostVisibleLevels(("the host's " + std::string(kind) + " " + eb.NameWithNumber(ps.op)).c_str());
            if (m_sceneLevelLogs++ < 20)
                Log(std::string("CutsceneWatch: levels shown here at the host's ") + kind + " " + eb.NameWithNumber(ps.op) + " (" + std::to_string(shown) +
                    " just asked for): " + ws.VisibleLevelsHere());
        }
        std::string bound;
        auto bit = m_binds.find(ps.hash);
        if (bit != m_binds.end() && isInterp) {     // v0.18.0 (P2.1): the groups our trigger chain didn't fill
            const int n = ApplyBindings(ps.op, bit->second);
            if (n) bound = "; " + std::to_string(n) + " groups bound to the host's actors";
        }
        // v0.21.46 (automation item 5): the v0.21.16 fix (crash 1) holds: no host hub scene starts here under our open galaxy map
        // (game modes 11 Galaxy, 12 Orbital, 13 MultiLand)
        if (InHub()) {
            const int gm = eb.CurrentGameMode();
            COOP_EXPECT_MSG(gm < 11 || gm > 13, "V2116-1", std::string("the host's ") + kind + " " + ps.path + " starts here in galaxy map game mode " + std::to_string(gm));
        }
        Parms::ForceActivateInput f{ input };
        WorldOrder::Get().Applied(ps.order);        // v0.21.205
        if (m_lateStartOp && m_lateStartOp == ps.op) LateStartRelease("the host's start is carried out now");   // v0.21.286 (probe)
        const bool called = eb.Call(ps.op, "ForceActivateInput", "SequenceOp", &f);
        m_ourStartMs[ps.op] = now;                  // v0.18.4 (S3.3)
        if (called && isInterp && ps.latePos > 0 && m_seeks.size() < 16)   // v0.21.225
            m_seeks.push_back({ ps.op, eb.WorldEpoch(), ps.path, now, ps.latePos + static_cast<float>((now - ps.arrivedMs) / 1000.0) });
        if (called && ps.kind == static_cast<uint8_t>(KismetOpKind::Conversation)) ws.NoteHostConversationStarted();   // v0.21.2 (S7)
        if (called && ps.kind == static_cast<uint8_t>(KismetOpKind::Conversation)) {   // v0.21.103
            m_hostTalkStartMs[ps.op] = now;
            if (m_hostTalkStartMs.size() > 32) m_hostTalkStartMs.clear();
        }
        if (called && bit != m_binds.end() && isInterp) {   // v0.18.22 (S6)
            std::string shown;
            if (ShowHostShownGroups(ps.op, bit->second, shown)) bound += "; shown as on the host:" + shown;
        }
        if (called && isInterp && m_showWatch.size() < 16) m_showWatch.push_back(ShowWatch{ ps.op, ps.hash, now + 8000.0 });   // v0.18.24 (O1)
        const std::string inName = EngineBridge::FStringToUtf8(Field<FStringRaw>(ins.Data + static_cast<size_t>(input) * SeqInputLink_Stride, 0));
        Log(std::string("CutsceneWatch: started the host's ") + kind + " " + ps.path + " here on input " + std::to_string(input) +
            (inName.empty() ? "" : " (" + inName + ")") + " (its trigger didn't run here " +
            std::to_string(static_cast<int>(now - ps.arrivedMs)) + " ms after the host's start): " + (called ? "OK" : "FAILED") + bound);
    }
    m_starts.swap(keep);
    std::vector<uint32_t> waiting;                  // v0.21.205
    for (const PendingStart& ps : m_starts) waiting.push_back(ps.order);
    WorldOrder::Get().Settle(WorldOrder::Start, waiting);
}

// v0.17.0 (P2.5): a matinee or attach of our own Kismet that takes the squadmate we control. A lend (the host's story
// needs it) is handled by SquadStoryBorrow; outside one, the matinee is stopped (input "Stop", checked by name) and an
// attach is undone (SetBase(None), walking again).
void CutsceneWatch::GuardPossessed(Op& o) {
    EngineBridge& eb = EngineBridge::Get();
    APawn* mine = SquadManager::Get().PossessedPawn();
    if (!mine || eb.IsPendingKill(mine)) return;
    std::string what;
    if (o.interp) {
        bool ours = false;
        auto& groups = Field<TArray<UObject*>>(o.op, Interp_GroupInst);
        for (int i = 0; groups.Data && i < std::min(groups.Count, 48) && !ours; ++i) {
            UObject* gi = groups.Data[i];
            if (gi && IsValidReadPtr(gi, InterpGroupInst_GroupActor + 8) && Field<UObject*>(gi, InterpGroupInst_GroupActor) == mine) ours = true;
        }
        if (!ours || !(Field<uint32_t>(o.op, Interp_Flags) & Interp_bIsPlaying)) return;
        // v0.18.0 (P2.3, 20:59:04: stopping promar_level09_b_d's director matinee stopped the turret and its camera too): a
        // director cutscene plays (the host's story lends the squadmate); a one-shot plays too. Only looping routes stop.
        if (IsCinematic(o) || !(Field<uint32_t>(o.op, Interp_Flags) & Interp_bLooping)) {
            if (m_guardLogs++ < 40)
                Log(std::string("CutsceneWatch: our ") + (IsCinematic(o) ? "cutscene " : "one-shot matinee ") + eb.FullPath(o.op, 12) +
                    " takes the squadmate we control (" + eb.NameWithNumber(mine) + "); it plays");
            return;
        }
        // Stop: the input whose description is "Stop" (UE3's order is Play, Reverse, Stop, Pause, Change Dir)
        auto& ins = Field<TArray<uint8_t>>(o.op, SeqOp_InputLinks);
        int stopIdx = -1;
        for (int i = 0; ins.Data && i < std::min(ins.Count, 8) && stopIdx < 0; ++i)
            if (EngineBridge::FStringToUtf8(Field<FStringRaw>(ins.Data + static_cast<size_t>(i) * SeqInputLink_Stride, 0)) == "Stop") stopIdx = i;
        if (stopIdx < 0) { what = "it has no Stop input; left running"; }
        else {
            Parms::ForceActivateInput f{ stopIdx };
            what = std::string("stopped it: ") + (eb.Call(o.op, "ForceActivateInput", "SequenceOp", &f) ? "OK" : "FAILED");
            SquadManager::Get().ScheduleAnimCheck(mine, "after our guard stopped " + eb.NameWithNumber(o.op));   // v0.18.6 (T3)
        }
    } else {
        // v0.18.15 (WORKLIST_2026-10-25 L1; docs/research/ME3_DUMP_FINDINGS_2026-10-25.md §1): the power tutorial's
        // SeqAct_AttachToActor_0 moves the objective marker (Attachment) onto a trooper in cover (Target) every 0.5 s and
        // never touches the squadmate; this guard took Liara's floor (BlockingVolume_248) for an attach base and detached her
        // at every run, with her in cover, until the game crashed. The Attachment is what gets based on the Target (the
        // turret's attach puts its aim point on the player's chest). So: act only when our pawn is one of the op's
        // Attachment objects, never when it is a Target, and only when our base is one of its Targets; floors never count.
        std::vector<UObject*> attach, targets;
        bool attachPlayer = false, targetPlayer = false;
        LinkObjects(o.op, "Attachment", attach, attachPlayer);
        LinkObjects(o.op, "Target", targets, targetPlayer);
        AController* ctl = eb.ControllerOf(mine);
        auto has = [&](const std::vector<UObject*>& v) {
            return std::find(v.begin(), v.end(), static_cast<UObject*>(mine)) != v.end() || (ctl && std::find(v.begin(), v.end(), static_cast<UObject*>(ctl)) != v.end());
        };
        if (!(attachPlayer || has(attach)) || targetPlayer || has(targets)) return;
        UObject* base = Field<UObject*>(mine, Actor_Base);
        if (!base || eb.IsA(base, "Pawn") || eb.IsA(base, "InterpActor") || eb.IsA(base, "Vehicle")) return;   // floors/movers are fine
        if (eb.IsA(base, "WorldInfo") || eb.IsA(base, "Volume") || eb.IsA(base, "StaticMeshActorBase") || eb.IsA(base, "Terrain") ||
            eb.IsA(base, "StaticMeshCollectionActor"))
            return;                                   // a floor is never "taken"
        if (!targets.empty() && std::find(targets.begin(), targets.end(), base) == targets.end()) return;
        // v0.18.15 (WORKLIST_2026-10-25 L1: Player 3's crash in the power tutorial came while Liara was in cover and being
        // detached every 0.5 s): never detach a squadmate in cover; it leaves cover first
        if (eb.IsA(mine, "BioPawn") && Field<UObject*>(mine, BioPawn_CurrentLink)) eb.Call(mine, "LeaveCover", "BioPawn", nullptr);
        Parms::SetBase b{};
        eb.Call(mine, "SetBase", "Actor", &b);
        Parms::SetPhysics ph{ PHYS_Falling, {} };
        eb.Call(mine, "SetPhysics", "Actor", &ph);
        what = "detached it from " + eb.NameWithNumber(base);
        // v0.18.8b (WORKLIST_2026-10-22c S1: the power tutorial's SeqAct_AttachToActor_0 re-attached Liara every 0.4 s, 30
        // detaches in 12 s while she went in and out of cover, then Player 3's game crashed in its own script): a second
        // detach for the same op within 10 s blocks that op here from then on.
        const double now = EngineBridge::NowMs();
        auto& times = m_attachFights[o.op];
        times.push_back(now);
        while (!times.empty() && now - times.front() > 10000.0) times.erase(times.begin());
        if (times.size() >= 2 && m_blockedAttach.insert(o.op).second) {
            what += "; it took it again within 10 s, so this attach is skipped in our game from now on (the host's runs as usual)";
            // v0.18.15 (L1: the skip didn't hold, 40 attaches in 20 s): SeqAct_AttachToActor attaches in native code, which
            // skipping the script event doesn't stop; a disabled input link is never activated by the sequence
            what += "; its inputs disabled here: " + std::to_string(DisableInputs(o.op));
            Log(std::string("CutsceneWatch: our ") + eb.Name(eb.ClassOf(o.op)) + " " + eb.FullPath(o.op, 12) + " keeps taking the squadmate we control (" +
                eb.NameWithNumber(mine) + "); " + what);
            return;
        }
    }
    if (m_guardLogs++ < 40)
        Log(std::string("CutsceneWatch: our ") + eb.Name(eb.ClassOf(o.op)) + " " + eb.FullPath(o.op, 12) + " took the squadmate we control (" +
            eb.NameWithNumber(mine) + "); " + what);
}

// ---- v0.18.0 (protocol 431): every op that changes the world, with its input, and the actors of matinee groups -------
CutsceneWatch::Op* CutsceneWatch::FindOp(UObject* op) {
    auto it = m_byPtr.find(op);
    return (it != m_byPtr.end() && it->second < m_ops.size() && m_ops[it->second].op == op) ? &m_ops[it->second] : nullptr;
}

// v0.18.15 (L6.2/L6.3): the level a host op lives in (the first part of its path, e.g. biod_nor_204kro001_intro), streamed
// in here; a scene whose path names no level of ours brings in every level the host shows instead.
void CutsceneWatch::AskLevelFor(PendingStart& ps, const char* kind, double now) {
    ps.streamAskedMs = now;
    WorldSync& ws = WorldSync::Get();
    const std::string pkg = ps.path.substr(0, ps.path.find('.'));
    const int r = ws.StreamInLevel(pkg, (std::string("the host's ") + kind).c_str());
    int shown = 0;
    if (r < 0 && ps.kind != 3) shown = ws.ShowHostVisibleLevels((std::string("the host's ") + kind + " " + ps.path).c_str());
    Log(std::string("CutsceneWatch: the host's ") + kind + " " + ps.path + " isn't here yet: " +
        (r > 0 ? "its level " + pkg + " is streaming in" : r == 0 ? "its level " + pkg + " is loaded already" :
         shown ? std::to_string(shown) + " of the host's levels asked for" : pkg + " isn't one of our levels") +
        "; waiting up to " + std::to_string(static_cast<int>(kStreamStartTtlMs / 1000)) + " s");
}

std::string CutsceneWatch::SceneLoadLine() const {
    const double now = EngineBridge::NowMs();
    for (const PendingStart& ps : m_starts)
        if (ps.kind != 3 && ps.streamAskedMs > 0 && now - ps.streamAskedMs < kStreamStartTtlMs) return "Loading the host's scene...";
    return std::string();
}

// v0.18.15 (L1): the objects an op's variable link (by its description) holds: object variables and object lists; a
// SeqVar_Player (the local player's pawn, on a client the squadmate it plays) sets `player`. Named variables resolve at run
// time and aren't followed (an attach through one never counts as ours).
void CutsceneWatch::LinkObjects(UObject* op, const char* desc, std::vector<UObject*>& out, bool& player) {
    EngineBridge& eb = EngineBridge::Get();
    auto& links = Field<TArray<uint8_t>>(op, SeqOp_VariableLinks);
    for (int l = 0; links.Data && l < std::min(links.Count, 24); ++l) {
        const uint8_t* link = links.Data + static_cast<size_t>(l) * SeqVarLink_Stride;
        if (EngineBridge::FStringToUtf8(Field<FStringRaw>(link, SeqVarLink_LinkDesc)) != desc) continue;
        auto& vars = Field<TArray<UObject*>>(link, SeqVarLink_LinkedVariables);
        for (int v = 0; vars.Data && v < std::min(vars.Count, 8); ++v) {
            UObject* var = vars.Data[v];
            if (!var || !eb.IsLiveObject(var)) continue;
            if (eb.IsA(var, "SeqVar_Player")) { player = true; continue; }
            if (eb.IsA(var, "SeqVar_ObjectList")) {
                auto& list = Field<TArray<UObject*>>(var, SeqVarObjectList_ObjList);
                for (int k = 0; list.Data && k < std::min(list.Count, 32); ++k) if (list.Data[k]) out.push_back(list.Data[k]);
                continue;
            }
            if (eb.IsA(var, "SeqVar_Object"))
                if (UObject* obj = Field<UObject*>(var, SeqVarObject_ObjValue)) out.push_back(obj);
        }
    }
}

// v0.21.160 (E3932-1, me3-qa 003932: the first 8 s of Cit004's end scene showed empty scenery on the client): our copy of a host
// cutscene starts 0.6-1.5 s after the host's, while the picture came from the host's live camera, so after each cut the camera was
// at the next shot and the actors still at the last one. A copy that started late plays with its own camera until it ends.
void CutsceneWatch::NoteLateScene(Op& o, double now) {
    EngineBridge& eb = EngineBridge::Get();
    if (!(Field<uint32_t>(o.op, Interp_Flags) & Interp_bIsPlaying)) return;
    const std::string path = eb.FullPath(o.op, 12);
    const uint32_t hash = Fnv1a32(path.c_str());
    auto h = m_hostStartMs.find(hash);
    double lag = h == m_hostStartMs.end() ? 0.0 : now - h->second;
    // v0.21.277 (E689-1): the probe holds this one at its start, if it is long enough to catch up in
    double hold = 0;
    if (m_lateProbeMs > 0 && path.find("Node_Data_Sequence") == std::string::npos && lag < kLateSceneMs) {
        UObject* data = InterpDataOf(o.op);
        const float len = data && eb.IsLiveObject(data) ? Field<float>(data, InterpData_InterpLength) : 0.0f, rate = Field<float>(o.op, Interp_PlayRate);
        bool taken = m_catchUps.size() >= 8;
        for (const Seek& s : m_seeks) taken = taken || s.op == o.op;
        for (const CatchUp& c : m_catchUps) taken = taken || c.op == o.op;
        if (!taken && rate > 0.01f && rate < 10.0f && (len - Field<float>(o.op, Interp_Position)) / rate > m_lateProbeMs / 1000.0 * 4.5 + 2.0) {
            hold = m_lateProbeMs;
            lag = hold;
            m_lateProbeMs = 0;
            Log("CutsceneWatch: latescene: our " + path + " is held for " + std::to_string(static_cast<int>(hold)) + " ms");
        }
    }
    if (hold <= 0 && h == m_hostStartMs.end()) return;   // the host's start hasn't come: we are not behind
    if (hold <= 0 && (lag < kLateSceneMs || lag > kLateSceneMaxMs)) return;
    if (m_late.op) EndLateScene("another scene of ours started late");
    m_late = LateScene{};
    m_late.op = o.op; m_late.hash = hash; m_late.epoch = eb.WorldEpoch(); m_late.lagMs = lag;
    m_late.talk = path.find("Node_Data_Sequence") != std::string::npos;
    if (LateLog(m_late.talk)) Log("CutsceneWatch: our " + path + " started " + std::to_string(static_cast<int>(lag)) + " ms after the host's; it plays with its own camera here");
    // v0.21.275 (F1-19): not a talk's line (WorldSync catches those up) and not a copy that is put to the host's position anyway
    if (m_late.talk || m_catchUps.size() >= 8) return;
    for (const Seek& s : m_seeks) if (s.op == o.op) return;
    for (const CatchUp& c : m_catchUps) if (c.op == o.op) return;
    CatchUp c;
    c.op = o.op; c.epoch = m_late.epoch; c.path = path; c.lateS = static_cast<float>(lag / 1000.0); c.startMs = now;
    if (hold > 0) {
        c.rateWas = Field<float>(o.op, Interp_PlayRate);
        c.rateSet = c.rateWas * 0.001f;
        c.holdUntilMs = now + hold;
        Field<float>(o.op, Interp_PlayRate) = c.rateSet;
    }
    m_catchUps.push_back(c);
}

// v0.21.275 (F1-19; the user, 30 Dec; ME1's and ME2's PortScenes::CatchUpTick): kCatchUpRate times its own speed until the delay is made up, then its
// own speed again (also when it ends first)
void CutsceneWatch::CatchUpTick(double now) {
    constexpr float kCatchUpRate = 1.3f;
    EngineBridge& eb = EngineBridge::Get();
    for (size_t i = 0; i < m_catchUps.size();) {
        CatchUp& c = m_catchUps[i];
        bool done = c.epoch != eb.WorldEpoch() || !eb.IsLiveObject(c.op) || eb.IsPendingKill(c.op) || !eb.IsA(c.op, "SeqAct_Interp");
        if (!done) {
            const bool playing = (Field<uint32_t>(c.op, Interp_Flags) & Interp_bIsPlaying) != 0;
            float& rate = Field<float>(c.op, Interp_PlayRate);
            char b[140];
            if (c.holdUntilMs > 0) {                 // v0.21.277: the probe's hold
                if (playing && rate == c.rateSet && now < c.holdUntilMs) { ++i; continue; }
                if (rate == c.rateSet) rate = c.rateWas;
                c.rateSet = 0;
                c.holdUntilMs = 0;
            }
            if (c.rateSet <= 0) {
                UObject* data = InterpDataOf(c.op);
                const float len = data && eb.IsLiveObject(data) ? Field<float>(data, InterpData_InterpLength) : 0.0f;
                const float left = len - Field<float>(c.op, Interp_Position), need = c.lateS / (kCatchUpRate - 1.0f);
                if (!playing || !(rate > 0.01f && rate < 10.0f) || left / rate < need * kCatchUpRate + 1.0f) {
                    done = true;                     // over, or too short to catch up in
                    if (playing) { snprintf(b, sizeof(b), " is %.1f s late with %.1f s left: too short to catch up in", c.lateS, left); Log("CutsceneWatch: our " + c.path + b); }
                } else {
                    c.rateWas = rate;
                    c.rateSet = rate * kCatchUpRate;
                    c.movedMs = now;
                    c.lastPos = Field<float>(c.op, Interp_Position);
                    rate = c.rateSet;
                    snprintf(b, sizeof(b), " started here %.1f s after the host's: at %.1fx for %.1f s", c.lateS, kCatchUpRate, need);
                    Log("CutsceneWatch: our " + c.path + b);
                }
            } else {
                const bool ours = rate == c.rateSet;   // else the level set another speed itself: that one stays
                // v0.21.276 (E684-1): by how far it moved, not by the clock: a scene that is held at 0 isn't catching up
                const float pos = Field<float>(c.op, Interp_Position);
                if (pos > c.lastPos + 0.0001f) {
                    c.lateS -= (pos - c.lastPos) / c.rateSet * (kCatchUpRate - 1.0f);
                    c.movedMs = now;
                }
                c.lastPos = pos;
                const bool still = now - c.movedMs > 1000.0;
                if (!playing || !ours || still || c.lateS <= 0) {
                    if (ours) rate = c.rateWas;
                    snprintf(b, sizeof(b), "%s, at %.1f s", !playing ? " ended while it caught up" : !ours ? " got another speed from its level" : still ? " stands still: its own speed again" : " is level with the host's: its own speed again",
                             Field<float>(c.op, Interp_Position));
                    Log("CutsceneWatch: our " + c.path + b);
                    done = true;
                }
            }
        }
        if (done) { m_catchUps.erase(m_catchUps.begin() + static_cast<std::ptrdiff_t>(i)); continue; }
        ++i;
    }
}

void CutsceneWatch::ProbeLateScene(const std::string& arg) {
    const double ms = std::atof(arg.c_str());
    m_lateProbeMs = ms >= 400.0 && ms <= 5000.0 ? ms : 0.0;
    Log(m_lateProbeMs > 0 ? "CutsceneWatch: latescene: the next cutscene here longer than " + std::to_string(static_cast<int>(ms / 1000.0 * 4.5 + 2.0)) + " s starts " +
                            std::to_string(static_cast<int>(ms)) + " ms late" : std::string("CutsceneWatch: latescene off (400 to 5000 ms)"));
}

// v0.21.286 (E466-1, asked for by me3-qa): our own start of one cutscene doesn't come (its inputs are off), so the host's start is carried out
// late, after its usual waits, as in RUNT2 000466
void CutsceneWatch::ProbeLateStart(const std::string& arg) {
    if (m_lateStartOp) LateStartRelease("the probe was called again");
    m_lateStartPart.clear();
    const size_t sp = arg.find(' ');
    const std::string part = arg.substr(0, sp);
    if (part.empty() || part == "off") { Log("CutsceneWatch: latestart off"); return; }
    if (!NetManager::Get().IsClient()) { Log("CutsceneWatch: latestart: only on a client"); return; }
    const double ms = sp == std::string::npos ? 0.0 : std::atof(arg.c_str() + sp + 1);
    m_lateStartMaxMs = ms >= 500.0 && ms <= 900000.0 ? ms : 300000.0;
    m_lateStartPart = part;
    m_lateStartLookMs = 0;
    Log("CutsceneWatch: latestart: our own start of the next cutscene with '" + part + "' in its path will be held back (at most " +
        std::to_string(static_cast<int>(m_lateStartMaxMs / 1000.0)) + " s once it is found)");
}

void CutsceneWatch::LateStartTick(double now) {
    EngineBridge& eb = EngineBridge::Get();
    if (m_lateStartOp) {
        if (m_lateStartEpoch != eb.WorldEpoch() || !eb.IsLiveObject(m_lateStartOp) || eb.IsPendingKill(m_lateStartOp)) {
            m_lateStartOp = nullptr;                // gone with its level: looked for again
            m_lateStartLinks.clear();
        } else if (now - m_lateStartMs > m_lateStartMaxMs) LateStartRelease("its time is up");
        return;
    }
    if (now - m_lateStartLookMs < 250.0) return;
    m_lateStartLookMs = now;
    for (const Op& o : m_ops) {
        if (!o.interp || !Alive(o) || eb.IsPendingKill(o.op)) continue;
        const std::string path = eb.FullPath(o.op, 12);
        if (path.find(m_lateStartPart) == std::string::npos) continue;
        auto& ins = Field<TArray<uint8_t>>(o.op, SeqOp_InputLinks);
        for (int i = 0; ins.Data && i < std::min(ins.Count, 16); ++i) {
            uint32_t& fl = Field<uint32_t>(ins.Data + static_cast<size_t>(i) * SeqInputLink_Stride, SeqInputLink_Flags);
            if (!(fl & SeqInputLink_bDisabled)) { fl |= SeqInputLink_bDisabled; m_lateStartLinks.push_back(i); }
        }
        m_lateStartOp = o.op;
        m_lateStartEpoch = eb.WorldEpoch();
        m_lateStartMs = now;
        Log("CutsceneWatch: latestart: found " + path + "; its " + std::to_string(m_lateStartLinks.size()) + " input(s) are off, our own start is held back");
        return;
    }
}

void CutsceneWatch::LateStartRelease(const char* why) {
    EngineBridge& eb = EngineBridge::Get();
    if (m_lateStartOp && m_lateStartEpoch == eb.WorldEpoch() && eb.IsLiveObject(m_lateStartOp) && !eb.IsPendingKill(m_lateStartOp)) {
        auto& ins = Field<TArray<uint8_t>>(m_lateStartOp, SeqOp_InputLinks);
        for (const int i : m_lateStartLinks)
            if (ins.Data && i < ins.Count) Field<uint32_t>(ins.Data + static_cast<size_t>(i) * SeqInputLink_Stride, SeqInputLink_Flags) &= ~SeqInputLink_bDisabled;
        Log("CutsceneWatch: latestart: " + eb.NameWithNumber(m_lateStartOp) + "'s inputs are on again after " +
            std::to_string(static_cast<int>(EngineBridge::NowMs() - m_lateStartMs)) + " ms: " + why);
    }
    m_lateStartOp = nullptr;
    m_lateStartLinks.clear();
    m_lateStartPart.clear();
}

void CutsceneWatch::CatchUpsStop() {
    EngineBridge& eb = EngineBridge::Get();
    for (CatchUp& c : m_catchUps)
        if (c.rateSet > 0 && c.epoch == eb.WorldEpoch() && eb.IsLiveObject(c.op) && !eb.IsPendingKill(c.op) && eb.IsA(c.op, "SeqAct_Interp") && Field<float>(c.op, Interp_PlayRate) == c.rateSet)
            Field<float>(c.op, Interp_PlayRate) = c.rateWas;
    m_catchUps.clear();
}

void CutsceneWatch::EndLateScene(const char* why) {
    if (m_late.op && LateLog(m_late.talk))
        Log(std::string("CutsceneWatch: our late scene's own camera is over (") + why + (m_late.used ? ")" : "; it was never used)"));
    m_late = LateScene{};
}

static std::string LowerLevel(std::string s) {
    s = s.substr(0, s.find('.'));
    for (char& c : s) c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
    return s;
}

void CutsceneWatch::NoteScenePlaying(Op& o, double now) {
    const uint32_t f = Field<uint32_t>(o.op, Interp_Flags);
    if (!(f & Interp_bIsPlaying) || (f & (Interp_bPaused | Interp_bLooping)) || !IsCinematic(o)) return;
    const std::string level = LowerLevel(EngineBridge::Get().FullPath(o.op, 12));
    auto gone = m_levelGoneMs.find(level);
    if (gone != m_levelGoneMs.end() && now - gone->second < 5000.0) return;   // v0.21.162
    m_sceneLevelMs[level] = now;
}

void CutsceneWatch::NoteSetActive(UObject* op) {
    m_setActiveMs[LowerLevel(EngineBridge::Get().FullPath(op, 12))] = EngineBridge::NowMs();
}

bool CutsceneWatch::SceneCutByUnload(const std::string& name, double now, bool gone, bool& squadOff, std::string& state) {
    const std::string level = LowerLevel(name);
    auto it = m_sceneLevelMs.find(level);
    if (it == m_sceneLevelMs.end()) return false;
    const bool cut = now - it->second < 700.0;       // Tick polls every 200 ms, the level scan every 250 ms
    if (gone) m_sceneLevelMs.erase(it);
    if (!cut) return false;
    if (gone) m_levelGoneMs[level] = now;
    int playing = 0, ended = 0;
    for (auto& o : m_ops) {
        if (!o.interp || !Alive(o) || LowerLevel(EngineBridge::Get().FullPath(o.op, 12)) != level || !IsCinematic(o)) continue;
        const uint32_t f = Field<uint32_t>(o.op, Interp_Flags);
        if (f & Interp_bLooping) continue;
        ++(f & Interp_bIsPlaying ? playing : ended);
    }
    state = playing ? "still marked as playing" : ended ? "not playing any more" : "gone already";
    auto a = m_setActiveMs.find(level);
    squadOff = a != m_setActiveMs.end() && now - a->second < 600000.0;
    return true;
}

bool CutsceneWatch::SceneOfLevelRuns(const std::string& level, double now) const {
    if (!level.empty()) {
        auto it = m_sceneLevelMs.find(LowerLevel(level));
        return it != m_sceneLevelMs.end() && now - it->second < 1500.0;
    }
    for (const auto& kv : m_sceneLevelMs) if (now - kv.second < 1500.0) return true;
    return false;
}

// v0.21.167 (me3-qa 003964: no "own camera is over" line; the camera check stops asking once the host's scene is over): Tick asks too
bool CutsceneWatch::LateSceneOver() {
    if (!m_late.op) return true;
    EngineBridge& eb = EngineBridge::Get();
    if (m_late.epoch != eb.WorldEpoch() || !eb.IsLiveObject(m_late.op) || !eb.IsA(m_late.op, "SeqAct_Interp")) { EndLateScene("its level is gone"); return true; }
    if (!(Field<uint32_t>(m_late.op, Interp_Flags) & Interp_bIsPlaying)) { EndLateScene("it ended"); return true; }
    // the host has been at another cutscene for longer than we are behind: ours should have ended
    if (m_late.otherSinceMs > 0 && EngineBridge::NowMs() - m_late.otherSinceMs > m_late.lagMs + 2000.0) { EndLateScene("the host is at another cutscene"); return true; }
    return false;
}

bool CutsceneWatch::SceneHasActor(UObject* interp, UObject* actor) {
    auto& groups = Field<TArray<UObject*>>(interp, Interp_GroupInst);
    for (int i = 0; groups.Data && i < std::min(groups.Count, 64); ++i) {
        UObject* gi = groups.Data[i];
        if (gi && IsValidReadPtr(gi, InterpGroupInst_GroupActor + 8) && Field<UObject*>(gi, InterpGroupInst_GroupActor) == actor) return true;
    }
    return false;
}

// v0.21.228 (E4492-1): our copy of a scene the host told the age of runs already (we started it by our own Kismet, or from a host event that had
// waited for our world): how far behind it is. One we started by the host's start is put at the host's position instead (SeekTick).
void CutsceneWatch::SceneAgeTick(double now) {
    EngineBridge& eb = EngineBridge::Get();
    std::vector<SceneAge> keep;
    for (const SceneAge& a : m_sceneAges) {
        Op* own = nullptr;
        for (auto& o : m_ops) {
            if (!o.interp || !Alive(o) || !(Field<uint32_t>(o.op, Interp_Flags) & Interp_bIsPlaying) || !IsCinematic(o)) continue;
            if (Fnv1a32(eb.FullPath(o.op, 12).c_str()) == a.hash) { own = &o; break; }
        }
        if (!own) { if (now - a.arrivedMs < 3000.0) keep.push_back(a); continue; }
        auto ours = m_ourStartMs.find(own->op);
        if (ours != m_ourStartMs.end() && ours->second >= a.arrivedMs) continue;
        const double began = own->lastRunMs > 0 ? own->lastRunMs : own->seenMs, lag = began - a.hostStartMs;
        const std::string path = eb.FullPath(own->op, 12);
        char b[96];
        snprintf(b, sizeof(b), " runs %.1f s behind the host's", lag / 1000.0);
        if (began <= 0 || lag < kLateSceneMs || lag > kSceneAgeMaxMs) { Log("CutsceneWatch: our " + path + b + ": left as it is"); continue; }
        if (m_late.op && m_late.op != own->op) EndLateScene("another scene of ours runs late");
        if (!m_late.op) {
            m_late = LateScene{};
            m_late.op = own->op; m_late.hash = a.hash; m_late.epoch = eb.WorldEpoch();
            m_late.talk = path.find("Node_Data_Sequence") != std::string::npos;
        }
        m_late.lagMs = lag;
        m_late.hold = lag >= kLateHoldMs;
        Log("CutsceneWatch: our " + path + b + "; it plays with its own camera" + (m_late.hold ? " and places its bodies itself" : "") + " here");
    }
    m_sceneAges.swap(keep);
}

// v0.21.229 (E4499-1): the host unloads the level of the scene we play late: it is over there. Stopped here it lets go of its bodies; cut off by
// the unload it doesn't, and the next talk starts on them.
void CutsceneWatch::StopLateSceneOf(const std::string& level) {
    if (!m_late.op || LateSceneOver()) return;
    if (LowerLevel(EngineBridge::Get().FullPath(m_late.op, 12)) != LowerLevel(level)) return;
    m_late.levelGone = true;
    // v0.21.231 (004510): less than 2 s late it may play on, until a talk of the host's wants its bodies (HandleOpStart)
    if (m_late.hold || (m_hostTalkMs > 0 && EngineBridge::NowMs() - m_hostTalkMs < 5000.0)) StopLateScene();
}

void CutsceneWatch::StopLateScene() {
    if (!m_late.op || LateSceneOver()) return;
    EngineBridge& eb = EngineBridge::Get();
    const std::string path = eb.FullPath(m_late.op, 12);
    const bool ok = eb.Call(m_late.op, "Stop", "SeqAct_Interp", nullptr);
    Log("CutsceneWatch: our late " + path + " stopped, the host's is over and its level goes: " + (!ok ? "Stop FAILED" :
        (Field<uint32_t>(m_late.op, Interp_Flags) & Interp_bIsPlaying) ? "still playing" : "its bodies are free"));
    EndLateScene("stopped");
}

// A body our late scene plays: the host's places for it are seconds ahead, in other shots
bool CutsceneWatch::LateSceneHolds(UObject* pawn) {
    if (!pawn || !m_late.op || !m_late.hold || !NetManager::Get().IsClient() || LateSceneOver() || !SceneHasActor(m_late.op, pawn)) return false;
    if (m_lateHoldLogs < 20 && !m_aheadBodyUntilMs.count(pawn)) {
        ++m_lateHoldLogs;
        Log("CutsceneWatch: " + EngineBridge::Get().NameWithNumber(static_cast<APawn*>(pawn)) + " stays where our late scene puts it");
    }
    m_aheadBodyUntilMs[pawn] = EngineBridge::NowMs() + kAheadHoldMs;
    return true;
}

// v0.21.170 (E3978-1, me3-qa 003978: Shepard missing from the client's shots of Grunt's scene): that scene ran 18 s ahead of the host,
// and our copy of the host's Shepard was moved to the host's place in the middle of it. A body our scene ahead of the host's plays is
// that scene's to place (and the lent squadmate's), with the same short hold between two shots. Only while the host is in a scene.
bool CutsceneWatch::AheadSceneHolds(UObject* pawn, double now) {
    if (LateSceneHolds(pawn)) return true;           // v0.21.228
    if (!pawn || (!m_ahead.op && m_aheadBodyUntilMs.empty())) return false;
    EngineBridge& eb = EngineBridge::Get();
    if (!NetManager::Get().IsClient() || !WorldSync::Get().HostInCinematic()) { m_aheadBodyUntilMs.clear(); return false; }
    if (m_ahead.op && m_ahead.epoch == eb.WorldEpoch() && now - m_ahead.startMs < kAheadMaxMs && eb.IsLiveObject(m_ahead.op) &&
        eb.IsA(m_ahead.op, "SeqAct_Interp") && (Field<uint32_t>(m_ahead.op, Interp_Flags) & Interp_bIsPlaying) && SceneHasActor(m_ahead.op, pawn)) {
        if (!m_aheadBodyUntilMs.count(pawn) && m_aheadBodyLogs++ < 20)
            Log("CutsceneWatch: " + eb.NameWithNumber(static_cast<APawn*>(pawn)) + " stays where our scene ahead of the host's puts it");
        m_aheadBodyUntilMs[pawn] = now + kAheadHoldMs;
        return true;
    }
    auto it = m_aheadBodyUntilMs.find(pawn);
    if (it == m_aheadBodyUntilMs.end()) return false;
    if (now < it->second) return true;
    m_aheadBodyUntilMs.erase(it);
    if (m_aheadBodyLogs++ < 20) Log("CutsceneWatch: " + eb.NameWithNumber(static_cast<APawn*>(pawn)) + " follows the host again (our scene ahead of its is over)");
    return false;
}

// v0.21.169 (E3969-1, me3-qa 003974, 003964, 003971: Grunt's scene on the client under the inside of the shuttle): while the host is
// in a scene, its camera is put on our view (WorldSync::OnCameraUpdated). A client that loaded faster was one scene ahead, so it saw
// Grunt's scene through the host's camera, still in the shuttle. Our copy of a scene the host hasn't started yet keeps its own camera,
// to its end; a short hold covers the cut to the next shot. A second run here, or a scene the host has started before, never counts.
void CutsceneWatch::NoteAheadScene(Op& o, double now) {
    EngineBridge& eb = EngineBridge::Get();
    if (!(Field<uint32_t>(o.op, Interp_Flags) & Interp_bIsPlaying)) return;
    const std::string path = eb.FullPath(o.op, 12);
    const uint32_t hash = Fnv1a32(path.c_str());
    auto r = m_sceneRuns.find(hash);
    if (r == m_sceneRuns.end() || r->second.host != 0 || r->second.here != 1) return;
    m_ahead = AheadScene{};
    m_ahead.op = o.op; m_ahead.hash = hash; m_ahead.epoch = eb.WorldEpoch(); m_ahead.startMs = now;
}

void CutsceneWatch::EndAheadScene(const char* why, double now) {
    if (m_ahead.used && m_aheadLogs++ < 150) Log(std::string("CutsceneWatch: the camera of our scene ahead of the host's is over (") + why + ")");
    const double hold = m_ahead.used ? now + kAheadHoldMs : 0;
    m_ahead = AheadScene{};
    m_ahead.holdUntilMs = hold;
}

bool CutsceneWatch::AheadSceneCamera(UObject* vt) {
    if (!m_ahead.op && m_ahead.holdUntilMs <= 0) return false;
    EngineBridge& eb = EngineBridge::Get();
    const double now = EngineBridge::NowMs();
    if (m_ahead.op) {
        if (m_ahead.epoch != eb.WorldEpoch()) { m_ahead = AheadScene{}; return false; }
        if (!eb.IsLiveObject(m_ahead.op) || !eb.IsA(m_ahead.op, "SeqAct_Interp")) EndAheadScene("its level is gone", now);
        else if (!(Field<uint32_t>(m_ahead.op, Interp_Flags) & Interp_bIsPlaying)) EndAheadScene("it ended", now);
        else if (now - m_ahead.startMs > kAheadMaxMs) { EndAheadScene("60 s", now); m_ahead.holdUntilMs = 0; }
    }
    if (!vt || !eb.IsLiveObject(vt) || eb.IsPendingKill(vt) || !eb.IsA(vt, "CameraActor")) return false;
    if (!m_ahead.op) {
        if (now < m_ahead.holdUntilMs) return true;
        m_ahead.holdUntilMs = 0;
        return false;
    }
    if (!SceneHasActor(m_ahead.op, vt)) return false;
    if (!m_ahead.used) {
        m_ahead.used = true;
        if (m_aheadLogs++ < 150)
            Log("CutsceneWatch: our " + eb.FullPath(m_ahead.op, 12) + " runs ahead of the host, which hasn't started it; it plays with its own camera here (" + eb.NameWithNumber(vt) + ")");
    }
    return true;
}

bool CutsceneWatch::LateSceneCamera(UObject* vt) {
    if (AheadSceneCamera(vt)) return true;           // v0.21.169
    if (LateSceneOver()) return false;
    EngineBridge& eb = EngineBridge::Get();
    if (!vt || !eb.IsLiveObject(vt) || eb.IsPendingKill(vt) || !eb.IsA(vt, "CameraActor")) return false;   // a movie, or not cut to its camera yet
    auto& groups = Field<TArray<UObject*>>(m_late.op, Interp_GroupInst);
    for (int i = 0; groups.Data && i < std::min(groups.Count, 64); ++i) {
        UObject* gi = groups.Data[i];
        if (!gi || !IsValidReadPtr(gi, InterpGroupInst_GroupActor + 8) || Field<UObject*>(gi, InterpGroupInst_GroupActor) != vt) continue;
        if (!m_late.used) {
            m_late.used = true;
            if (LateLog(m_late.talk)) Log("CutsceneWatch: our late scene's camera now: " + eb.NameWithNumber(vt));
        }
        return true;
    }
    return false;
}

// v0.21.159 (E3910-2, me3-qa 003926: Shepard's part in Cit004's end scene went to the client's squadmate): SeqAct_SetObject copies
// the local player (Value = SeqVar_Player) into the variable a matinee binds Shepard to ("MaleShepard_"). On a client that is the
// squadmate it plays until the lend, which comes after the chain. The native write comes after the op's script event (003926), so:
// the target variable gets our copy of the host's Shepard now, and the Value link reads that same variable for this run; the write then
// copies Shepard onto himself. SettleSceneShepard puts the link back. Only variables a SeqAct_Interp of the same sequence uses:
// turrets and other gameplay steps mean our own pawn.
void CutsceneWatch::GiveSceneShepard(UObject* op) {
    EngineBridge& eb = EngineBridge::Get();
    APawn* mine = SquadManager::Get().PossessedPawn();
    if (!mine) return;                             // lent already: the player is the host's Shepard's copy
    std::vector<UObject*> objs;
    bool player = false;
    LinkObjects(op, "Value", objs, player);
    UObject* seq = Field<UObject*>(op, SeqObj_ParentSequence);
    if (!player || !seq || !eb.IsLiveObject(seq) || !eb.IsA(seq, "Sequence")) return;
    APawn* shep = SquadManager::Get().HostShepardPuppet();
    const bool shepOk = shep && shep != mine && eb.IsLiveObject(shep) && !eb.IsPendingKill(shep) && eb.IsA(shep, "SFXPawn_Player");
    auto usedByMatinee = [&](UObject* var) {
        auto& all = Field<TArray<UObject*>>(seq, Sequence_SequenceObjects);
        for (int i = 0; all.Data && i < std::min(all.Count, 4096); ++i) {
            UObject* o = all.Data[i];
            if (!o || !eb.IsLiveObject(o) || !eb.IsA(o, "SeqAct_Interp")) continue;
            auto& links = Field<TArray<uint8_t>>(o, SeqOp_VariableLinks);
            for (int l = 0; links.Data && l < std::min(links.Count, 64); ++l) {
                auto& vars = Field<TArray<UObject*>>(links.Data + static_cast<size_t>(l) * SeqVarLink_Stride, SeqVarLink_LinkedVariables);
                for (int v = 0; vars.Data && v < std::min(vars.Count, 8); ++v) if (vars.Data[v] == var) return true;
            }
        }
        return false;
    };
    UObject* target = nullptr; UObject* playerVar = nullptr;
    int targets = 0, values = 0, link = 0;
    auto& links = Field<TArray<uint8_t>>(op, SeqOp_VariableLinks);
    for (int l = 0; links.Data && l < std::min(links.Count, 8); ++l) {
        uint8_t* lk = links.Data + static_cast<size_t>(l) * SeqVarLink_Stride;
        const std::string desc = EngineBridge::FStringToUtf8(Field<FStringRaw>(lk, SeqVarLink_LinkDesc));
        auto& vars = Field<TArray<UObject*>>(lk, SeqVarLink_LinkedVariables);
        if (!vars.Data || vars.Count <= 0) continue;
        if (desc == "Target") { targets = vars.Count; target = vars.Data[0]; }
        else if (desc == "Value") { values = vars.Count; playerVar = vars.Data[0]; link = l; }
    }
    if (targets != 1 || values != 1 || !target || !playerVar || !eb.IsLiveObject(target) || !eb.IsA(target, "SeqVar_Object") || eb.IsA(target, "SeqVar_Player") ||
        eb.IsA(target, "SeqVar_ObjectList") || !eb.IsA(playerVar, "SeqVar_Player") || !usedByMatinee(target)) return;
    if (!shepOk) {
        if (m_sceneShepardLogs++ < 30) Log("CutsceneWatch: " + eb.FullPath(op, 12) + " puts the player into a scene's " + eb.NameWithNumber(target) + "; no copy of the host's Shepard here, left as it is");
        return;
    }
    UObject* prop = Field<UObject*>(op, SeqActSetObject_Value);
    Field<UObject*>(target, SeqVarObject_ObjValue) = shep;
    Field<UObject*>(op, SeqActSetObject_Value) = shep;
    Field<TArray<UObject*>>(links.Data + static_cast<size_t>(link) * SeqVarLink_Stride, SeqVarLink_LinkedVariables).Data[0] = target;
    SceneShepard s;
    s.op = op; s.var = target; s.playerVar = playerVar; s.mine = mine; s.shep = shep; s.link = link; s.epoch = eb.WorldEpoch();
    m_sceneShepards.push_back(s);
    if (m_sceneShepardLogs++ < 30)
        Log("CutsceneWatch: " + eb.FullPath(op, 12) + " puts the player into a scene's " + eb.NameWithNumber(target) + ": the host's Shepard " + eb.NameWithNumber(shep) +
            " instead of our " + eb.NameWithNumber(mine) + " (its Value held " + (prop == mine ? "our squadmate" : prop == shep ? "Shepard" : prop ? "something else" : "nothing") + ")");
}

void CutsceneWatch::SettleSceneShepard() {
    if (m_sceneShepards.empty()) return;
    EngineBridge& eb = EngineBridge::Get();
    std::vector<SceneShepard> list;
    list.swap(m_sceneShepards);
    for (const SceneShepard& s : list) {
        if (s.epoch != eb.WorldEpoch() || !eb.IsLiveObject(s.op) || !eb.IsLiveObject(s.playerVar) || !eb.IsA(s.op, "SeqAct_SetObject")) continue;   // went with its level
        auto& links = Field<TArray<uint8_t>>(s.op, SeqOp_VariableLinks);
        if (links.Data && s.link < links.Count) {
            auto& vars = Field<TArray<UObject*>>(links.Data + static_cast<size_t>(s.link) * SeqVarLink_Stride, SeqVarLink_LinkedVariables);
            if (vars.Data && vars.Count == 1 && vars.Data[0] == s.var) vars.Data[0] = s.playerVar;
        }
        if (!eb.IsLiveObject(s.var) || !eb.IsA(s.var, "SeqVar_Object")) continue;
        UObject* held = Field<UObject*>(s.var, SeqVarObject_ObjValue);
        const bool late = held != s.shep && eb.IsLiveObject(s.shep) && !eb.IsPendingKill(s.shep);
        if (late) Field<UObject*>(s.var, SeqVarObject_ObjValue) = s.shep;
        if (m_sceneShepardLogs++ < 60)
            Log("CutsceneWatch: " + eb.NameWithNumber(s.op) + " has run: " + eb.NameWithNumber(s.var) + " holds " +
                (held == s.shep ? "the host's Shepard" : held == s.mine ? "our squadmate" : held ? "another object" : "nothing") + (late ? "; set to the host's Shepard now" : ""));
    }
}

int CutsceneWatch::DisableInputs(UObject* op) {
    auto& ins = Field<TArray<uint8_t>>(op, SeqOp_InputLinks);
    int n = 0;
    for (int i = 0; ins.Data && i < std::min(ins.Count, 8); ++i, ++n) {
        uint8_t* link = ins.Data + static_cast<size_t>(i) * SeqInputLink_Stride;
        uint32_t& flags = Field<uint32_t>(link, SeqInputLink_Flags);
        flags = (flags | SeqInputLink_bDisabled) & ~SeqInputLink_bHasImpulse;
        Field<int32_t>(link, SeqInputLink_QueuedActivations) = 0;
    }
    return n;
}

int CutsceneWatch::InputByName(UObject* op, const char* name) {
    auto& ins = Field<TArray<uint8_t>>(op, SeqOp_InputLinks);
    for (int i = 0; ins.Data && i < std::min(ins.Count, 8); ++i)
        if (EngineBridge::FStringToUtf8(Field<FStringRaw>(ins.Data + static_cast<size_t>(i) * SeqInputLink_Stride, 0)) == name) return i;
    return -1;
}

// Called from the ProcessEvent detour before SequenceOp.Activated runs: the input that fired still has its impulse.
void CutsceneWatch::OnOpActivated(UObject* op) {
    NetManager& net = NetManager::Get();
    if (!net.IsHost()) return;
    if (net.IsActive()) {                       // v0.18.0 (P5.1): every op, for the game-over line
        if (!m_sawAnyActivated) {
            m_sawAnyActivated = true;
            Log("CutsceneWatch: SequenceOp.Activated reaches the hook (first op: " + std::string(EngineBridge::Get().Name(EngineBridge::Get().ClassOf(op))) + " " +
                EngineBridge::Get().FullPath(op, 12) + ")");
        }
        m_recent[m_recentHead] = Recent{ op, EngineBridge::NowMs() };
        m_recentHead = (m_recentHead + 1) % 64;
        EngineBridge& eb = EngineBridge::Get();
        std::string cls = eb.Name(eb.ClassOf(op));
        for (auto& ch : cls) ch = static_cast<char>(std::tolower(static_cast<unsigned char>(ch)));
        if ((cls.find("fail") != std::string::npos || cls.find("gameover") != std::string::npos || cls.find("endgame") != std::string::npos) && m_failLogs < 20) {
            ++m_failLogs;
            Log(std::string("CutsceneWatch: host Kismet ran ") + eb.Name(eb.ClassOf(op)) + " " + eb.FullPath(op, 12) + " (a fail / game-over action)");
        }
        // v0.18.15 (WORKLIST_2026-10-25, the user: "clients probably should just watch in this room"): an op of a sequence named
        // for the decontamination room keeps the co-op players watching (SquadManager lends every claimed squadmate)
        if (UObject* parent = Field<UObject*>(op, SeqObj_ParentSequence)) {
            const char* seq = eb.Name(parent);
            if (seq && (strstr(seq, "Decontamination") || strstr(seq, "decontamination")))
                SquadManager::Get().NoteWatchedSection("the decontamination room", op);
        }
    }
    // v0.18.40 (ME3 QA 000534, W38-3: the airlock talk started while no client was connected, so HostSendOp never ran and a
    // player joining during it got no op): the last mission conversation op is remembered with or without clients
    if (net.ConnectedClientCount() == 0) {
        // the op index isn't built without clients (Tick is idle), so the class decides, as the scan's isConv does
        EngineBridge& ceb = EngineBridge::Get();
        const char* ccls = ceb.Name(ceb.ClassOf(op));
        if (ceb.InMission() && !InHub() && ccls && strstr(ccls, "StartConversation") && ceb.IsA(op, "SFXSeqAct_StartAmbientConv")) {
            {
                uint8_t in = kOpInputUnknown;
                auto& cins = Field<TArray<uint8_t>>(op, SeqOp_InputLinks);
                for (int i = 0; cins.Data && i < std::min(cins.Count, 16); ++i)
                    if (Field<uint32_t>(cins.Data + static_cast<size_t>(i) * SeqInputLink_Stride, SeqInputLink_Flags) & SeqInputLink_bHasImpulse) { in = static_cast<uint8_t>(i); break; }
                m_lastConvOp = op; m_lastConvInput = in; m_lastConvMs = EngineBridge::NowMs();
                Log("CutsceneWatch: no client connected; remembered the host's conversation op " + EngineBridge::Get().FullPath(op, 12) +
                    " (input " + (in == kOpInputUnknown ? std::string("?") : std::to_string(in)) + ") for a player who joins during it");
            }
        }
        return;
    }
    if (m_activated.size() >= 128) return;
    Op* o = FindOp(op);
    if (!o || !(o->toggle || o->interp || o->conv || o->dummyFire)) return;   // v0.18.6 (T8.1, T9): conversations, scripted shots too
    if (!m_sawActivated)   // v0.18.0 (X5): the question the one-PC run answers
        Log("CutsceneWatch: SequenceOp.Activated reaches the hook (first watched op: " + std::string(EngineBridge::Get().Name(EngineBridge::Get().ClassOf(op))) + ")");
    m_sawActivated = true;
    uint8_t input = kOpInputUnknown;
    auto& ins = Field<TArray<uint8_t>>(op, SeqOp_InputLinks);
    for (int i = 0; ins.Data && i < std::min(ins.Count, 16); ++i)
        if (Field<uint32_t>(ins.Data + static_cast<size_t>(i) * SeqInputLink_Stride, SeqInputLink_Flags) & SeqInputLink_bHasImpulse) { input = static_cast<uint8_t>(i); break; }
    m_activated.emplace_back(op, input);
}

// A plain matinee worth mirroring moves or shows a world actor (lift, truck, tram, door, glass, laser); one that only
// animates pawns is an AI route and stays local.
bool CutsceneWatch::MovesWorldActors(UObject* interp) const {
    EngineBridge& eb = EngineBridge::Get();
    auto& groups = Field<TArray<UObject*>>(interp, Interp_GroupInst);
    for (int i = 0; groups.Data && i < std::min(groups.Count, 48); ++i) {
        UObject* gi = groups.Data[i];
        if (!gi || !IsValidReadPtr(gi, InterpGroupInst_GroupActor + 8)) continue;
        UObject* a = Field<UObject*>(gi, InterpGroupInst_GroupActor);
        if (a && !eb.IsPendingKill(a) && eb.IsA(a, "Actor") && !eb.IsA(a, "Pawn") && !eb.IsA(a, "Controller")) return true;
    }
    // Not set up yet: look at what its variable links hold.
    UClass* objVar = eb.FindClass("SeqVar_Object");
    auto& links = Field<TArray<uint8_t>>(interp, SeqOp_VariableLinks);
    for (int l = 0; links.Data && l < std::min(links.Count, 24); ++l) {
        auto& vars = Field<TArray<UObject*>>(links.Data + static_cast<size_t>(l) * SeqVarLink_Stride, SeqVarLink_LinkedVariables);
        for (int v = 0; vars.Data && v < std::min(vars.Count, 8); ++v) {
            UObject* var = vars.Data[v];
            if (!var || !objVar || !eb.IsA(var, objVar) || eb.IsA(var, "SeqVar_Player")) continue;
            UObject* a = Field<UObject*>(var, SeqVarObject_ObjValue);
            if (a && !eb.IsPendingKill(a) && eb.IsA(a, "Actor") && !eb.IsA(a, "Pawn") && !eb.IsA(a, "Controller")) return true;
        }
    }
    return false;
}

// v0.21.12 (A1): see the header. The first pick is an op whose conversation it is and that has run (ActivateCount > 0)
void CutsceneWatch::HostConvFallbackTick(double now) {
    EngineBridge& eb = EngineBridge::Get();
    WorldSync& ws = WorldSync::Get();
    UObject* running = ws.LocalConversationRunning() ? ws.LocalConversationData() : nullptr;
    if (running != m_fbConv) { m_fbConv = running; m_fbSinceMs = now; m_fbDone = false; }
    if (!running || m_fbDone || now - m_fbSinceMs < 1000.0) return;
    m_fbDone = true;
    const bool sentIt = m_lastConvOp && eb.IsLiveObject(m_lastConvOp) && !eb.IsPendingKill(m_lastConvOp) &&
                        eb.IsA(m_lastConvOp, "SFXSeqAct_StartAmbientConv") && Field<UObject*>(m_lastConvOp, StartAmbientConv_Conv) == running &&
                        now - m_lastConvMs < 60000.0;
    if (sentIt) return;
    UObject* pick = nullptr;
    int matches = 0;
    for (auto& o : m_ops) {
        if (!o.conv || !Alive(o) || !eb.IsA(o.op, "SFXSeqAct_StartAmbientConv") || Field<UObject*>(o.op, StartAmbientConv_Conv) != running) continue;
        ++matches;
        if (!pick || (Field<int32_t>(o.op, SeqOp_ActivateCount) > 0 && Field<int32_t>(pick, SeqOp_ActivateCount) == 0)) pick = o.op;
    }
    const int32_t resref = Field<int32_t>(running, Conversation_ResRefID);
    if (!pick) {
        if (m_fbLogs++ < 20) Log("CutsceneWatch: the host's conversation " + std::to_string(resref) + " runs and no conversation op of ours was sent for it; none found by the conversation either");
        return;
    }
    m_lastSentMs.erase(pick);
    HostSendOp(pick, static_cast<uint8_t>(KismetOpKind::Conversation), 0, now, true);
    if (m_fbLogs++ < 20)
        Log("CutsceneWatch: the host's conversation " + std::to_string(resref) + " started without its op's Activated (an input into an op already active?): found " +
            eb.FullPath(pick, 12) + " by the conversation (count " + std::to_string(Field<int32_t>(pick, SeqOp_ActivateCount)) + ", " +
            std::to_string(matches) + " match) and sent it (input 0, count unknown)");
}

void CutsceneWatch::HostSendOp(UObject* op, uint8_t kind, uint8_t input, double now, bool countUnknown) {
    EngineBridge& eb = EngineBridge::Get();
    auto last = m_lastSentMs.find(op);
    // v0.18.25 (e16, the 25 Oct session: a late joiner got only the turret's "Stop Firing", never a "Start Firing"): one
    // start per activation and input; a Stop and the next Start of a burst come within 300 ms and both go out
    auto lastIn = m_lastSentInput.find(op);
    const bool sameInput = lastIn != m_lastSentInput.end() && lastIn->second == input;
    if (last != m_lastSentMs.end() && now - last->second < 300.0 && sameInput) return;
    m_lastSentMs[op] = now;
    m_lastSentInput[op] = input;
    KismetOpStartPacket p{};
    p.kind = static_cast<KismetOpKind>(kind);
    p.inputIndex = input;
    p.hostActivateCount = countUnknown ? 0 : Field<int32_t>(op, SeqOp_ActivateCount);   // v0.21.12 (A1): 0 = unknown (no "ran as often")
    const std::string path = eb.FullPath(op, 12);
    CopyToField(p.path, path);
    p.pathHash = Fnv1a32(p.path);
    // v0.21.235 (E4533-1): a cut name matches nothing on a client, which waited 25 s for each
    const bool sent = path.size() < static_cast<size_t>(kMaxKismetPath) && SendOpPacket(p, op);
    if (sent) WorldOrder::Get().Sent(WorldOrder::Start, path, now);   // v0.21.205; the line above: v0.18.107 (QA 001040): false when no client gets it (a hub op nobody watches)
    // v0.18.15 (L9, L11): the last state of the ops a player who loads in later must get (a turret firing, the flashlight)
    if (eb.IsA(op, "SFXSeqAct_DummyWeaponFire") || eb.IsA(op, "SFXSeqAct_AttachWeaponFlashlight"))
        m_opStates[op] = OpState{ kind, input, now };
    if (kind == static_cast<uint8_t>(KismetOpKind::Conversation)) { m_lastConvOp = op; m_lastConvInput = input; m_lastConvMs = now; }   // v0.18.38
    if (m_logs < kMaxLogsPerMap) {
        ++m_logs;
        Log(std::string(sent ? "CutsceneWatch: told clients the host started " : "CutsceneWatch: no client gets the host's start of ") +
            eb.Name(eb.ClassOf(op)) + " " + path + " (input " + (input == kOpInputUnknown ? std::string("?") : std::to_string(input)) + ")");
    }
}

// v0.18.15 (WORKLIST_2026-10-25 L9: the host's flashlight runs from touch events never reached the clients, whose own touch
// copies do nothing; the op wasn't among the watched ones there): the host sends every run of the level's flashlight op itself
void CutsceneWatch::HostSendFlashlight(UObject* op, bool on) {
    NetManager& net = NetManager::Get();
    EngineBridge& eb = EngineBridge::Get();
    if (!net.IsHost() || net.ConnectedClientCount() == 0 || !op || !eb.InMission()) return;
    HostSendOp(op, static_cast<uint8_t>(KismetOpKind::Op), on ? 0 : 1, EngineBridge::NowMs());
}

// v0.18.15 (L11: Player 2, who joined at 00:06:31, got only the turret's "Stop Firing", never a "Start Firing"): a client whose
// world just loaded (its plot resync request) gets the current state of the host's state ops: a turret still firing, the
// level's flashlight
// v0.21.225 (E4477-1, me3-qa 004477: Earth's walk2trial_part1 began 1.6 s before the client's save came; the client showed the empty city for 30 s)
void CutsceneWatch::SendRunningScenes(uint8_t slot) {
    EngineBridge& eb = EngineBridge::Get();
    if (InHub() || !eb.InMission() || WorldSync::Get().LocalConversationRunning()) return;
    for (auto& o : m_ops) {
        if (!o.interp || !Alive(o) || !IsCinematic(o)) continue;
        if ((Field<uint32_t>(o.op, Interp_Flags) & (Interp_bIsPlaying | Interp_bPaused | Interp_bLooping)) != Interp_bIsPlaying) continue;
        UObject* data = InterpDataOf(o.op);
        const float len = data && eb.IsLiveObject(data) ? Field<float>(data, InterpData_InterpLength) : 0.0f;
        const float pos = Field<float>(o.op, Interp_Position);
        const std::string path = eb.FullPath(o.op, 12);
        char b[96];
        snprintf(b, sizeof(b), " at %.1f of %.1f s", pos, len);
        const std::string head = "CutsceneWatch: Player " + std::to_string(slot + 1) + "'s world loaded during the host's cutscene " + path + b;
        if (!(pos >= 0.0f) || pos > 127.0f || len - pos < kLateSceneLeftS) { Log(head + "; not sent"); continue; }
        KismetOpStartPacket p{};
        p.kind = KismetOpKind::Matinee;
        p.inputIndex = 0;                             // Play
        p.reserved = static_cast<uint8_t>(std::max(1, static_cast<int>(pos * 2.0f + 0.5f)));
        p.hostActivateCount = Field<int32_t>(o.op, SeqOp_ActivateCount);
        CopyToField(p.path, path);
        p.pathHash = Fnv1a32(p.path);
        NetManager::Get().SendToSlot(slot, CH_WORLD, p, true);
        std::string age;
        if (o.lastRunMs > 0 && EngineBridge::NowMs() - o.lastRunMs < 127000.0) {   // v0.21.228
            const double ms = EngineBridge::NowMs() - o.lastRunMs;
            p.kind = KismetOpKind::SceneAge;
            p.inputIndex = kOpInputUnknown;
            p.reserved = static_cast<uint8_t>(ms / 500.0 + 0.5);
            NetManager::Get().SendToSlot(slot, CH_WORLD, p, true);
            snprintf(b, sizeof(b), " and its age, %.1f s", ms / 1000.0);
            age = b;
        }
        HostSendBindings(o.op);
        Log(head + ": sent its start with that position" + age);
    }
}

// v0.21.234: the enemy a matinee plays on (its groups, or what its variable links hold), if it stands
APawn* CutsceneWatch::EnemyOf(UObject* interp) {
    EngineBridge& eb = EngineBridge::Get();
    auto enemy = [&](UObject* a) {
        return a && eb.IsLiveObject(a) && !eb.IsPendingKill(a) && eb.IsA(a, "BioPawn") && !SquadManager::Get().IsPartyPawn(static_cast<APawn*>(a)) &&
               !eb.IsDownOrDead(static_cast<APawn*>(a));
    };
    auto& groups = Field<TArray<UObject*>>(interp, Interp_GroupInst);
    for (int i = 0; groups.Data && i < std::min(groups.Count, 48); ++i) {
        UObject* gi = groups.Data[i];
        if (!gi || !IsValidReadPtr(gi, InterpGroupInst_GroupActor + 8)) continue;
        UObject* a = Field<UObject*>(gi, InterpGroupInst_GroupActor);
        if (enemy(a)) return static_cast<APawn*>(a);
    }
    UClass* objVar = eb.FindClass("SeqVar_Object");
    auto& links = Field<TArray<uint8_t>>(interp, SeqOp_VariableLinks);
    for (int l = 0; links.Data && l < std::min(links.Count, 24); ++l) {
        auto& vars = Field<TArray<UObject*>>(links.Data + static_cast<size_t>(l) * SeqVarLink_Stride, SeqVarLink_LinkedVariables);
        for (int v = 0; vars.Data && v < std::min(vars.Count, 8); ++v) {
            UObject* var = vars.Data[v];
            if (!var || !objVar || !eb.IsA(var, objVar) || eb.IsA(var, "SeqVar_Player")) continue;
            UObject* a = Field<UObject*>(var, SeqVarObject_ObjValue);
            if (enemy(a)) return static_cast<APawn*>(a);
        }
    }
    return nullptr;
}

void CutsceneWatch::SendEnemyLoops(uint8_t slot) {
    EngineBridge& eb = EngineBridge::Get();
    if (InHub() || !eb.InMission()) return;
    int sent = 0;
    for (auto& o : m_ops) {
        if (!o.interp || !Alive(o) || sent >= 24) continue;
        if ((Field<uint32_t>(o.op, Interp_Flags) & (Interp_bIsPlaying | Interp_bPaused | Interp_bLooping)) != (Interp_bIsPlaying | Interp_bLooping)) continue;
        if (IsCinematic(o)) continue;
        APawn* p = EnemyOf(o.op);
        if (!p) continue;
        KismetOpStartPacket k{};
        k.kind = KismetOpKind::EnemyLoop;
        k.inputIndex = 0;                             // Play
        k.hostActivateCount = Field<int32_t>(o.op, SeqOp_ActivateCount);
        CopyToField(k.path, eb.FullPath(o.op, 12));
        k.pathHash = Fnv1a32(k.path);
        NetManager::Get().SendToSlot(slot, CH_WORLD, k, true);
        ++sent;
        Log("CutsceneWatch: told Player " + std::to_string(slot + 1) + " that " + std::string(k.path) + " loops on our " + eb.NameWithNumber(p));
    }
}

void CutsceneWatch::EnemyLoopTick(double now) {
    if (now < m_enemyLoopNextMs) return;
    m_enemyLoopNextMs = now + 1000.0;
    EngineBridge& eb = EngineBridge::Get();
    std::vector<EnemyLoop> keep;
    for (const EnemyLoop& w : m_enemyLoops) {
        const std::string head = "CutsceneWatch: the host's enemy loop " + w.path + ": ";
        if (w.epoch != eb.WorldEpoch()) { Log(head + "from before this world; dropped"); continue; }
        Op* own = nullptr;
        for (auto& o : m_ops) {
            if (!o.interp || !Alive(o) || !(Field<uint32_t>(o.op, Interp_Flags) & Interp_bLooping)) continue;
            if (Fnv1a32(eb.FullPath(o.op, 12).c_str()) == w.hash) { own = &o; break; }
        }
        if (own && Field<int32_t>(own->op, SeqOp_ActivateCount) > 0) { Log(head + "our own Kismet ran it; left alone"); continue; }
        APawn* p = own ? EnemyOf(own->op) : nullptr;
        // its enemy has to be here and put in its place by the host first
        if (!p || !eb.WorldSettled() || now - w.arrivedMs < 1500.0) {
            if (now - w.arrivedMs < 20000.0) keep.push_back(w);
            else Log(head + (own ? "no enemy for it here in 20 s" : "not here in 20 s"));
            continue;
        }
        Parms::ForceActivateInput f{ 0 };
        const bool ok = eb.Call(own->op, "ForceActivateInput", "SequenceOp", &f);
        Log(head + (ok ? "started here on " : "start FAILED on ") + eb.NameWithNumber(p));
    }
    m_enemyLoops.swap(keep);
}

// Our copy plays from its beginning; once it plays it is put where the host's is (a jump: no events or sounds on the way)
void CutsceneWatch::SeekTick(double now) {
    EngineBridge& eb = EngineBridge::Get();
    std::vector<Seek> keep;
    for (Seek& s : m_seeks) {
        if (s.epoch != eb.WorldEpoch() || !eb.IsLiveObject(s.op) || eb.IsPendingKill(s.op)) continue;
        const bool playing = (Field<uint32_t>(s.op, Interp_Flags) & Interp_bIsPlaying) != 0;
        if (!playing && now - s.startMs < 3000.0) { keep.push_back(s); continue; }
        const float pos = Field<float>(s.op, Interp_Position), want = s.want + static_cast<float>((now - s.startMs) / 1000.0);
        char b[160];
        if (!playing) snprintf(b, sizeof(b), " doesn't play 3 s after its start (at %.1f s)", pos);
        else if (pos + 1.0f >= want) snprintf(b, sizeof(b), " plays at %.1f s, the host's at about %.1f s", pos, want);
        else {
            Parms::InterpSetPosition sp{ want, 1u };
            const bool ok = eb.Call(s.op, "SetPosition", "SeqAct_Interp", &sp);
            snprintf(b, sizeof(b), " played at %.1f s; put to the host's %.1f s: %s, now %.1f s", pos, want, ok ? "called" : "FAILED", Field<float>(s.op, Interp_Position));
        }
        Log("CutsceneWatch: our late copy of " + s.path + b);
    }
    m_seeks.swap(keep);
}

void CutsceneWatch::SendOpCatchUp(uint8_t slot) {
    SendRunningScenes(slot);   // v0.21.225
    SendEnemyLoops(slot);      // v0.21.234
    EngineBridge& eb = EngineBridge::Get();
    const double now = EngineBridge::NowMs();
    std::string names;
    int n = 0;
    for (const auto& [op, st] : m_opStates) {
        if (!eb.IsLiveObject(op) || eb.IsPendingKill(op) || now - st.ms > 600000.0) continue;
        if (eb.IsA(op, "SFXSeqAct_DummyWeaponFire") && st.input != 0) continue;   // stopped: nothing to catch up
        KismetOpStartPacket p{};
        p.kind = static_cast<KismetOpKind>(st.kind);
        p.inputIndex = st.input;
        p.hostActivateCount = Field<int32_t>(op, SeqOp_ActivateCount);
        const std::string path = eb.FullPath(op, 12);
        CopyToField(p.path, path);
        p.pathHash = Fnv1a32(p.path);
        NetManager::Get().SendToSlot(slot, CH_WORLD, p, true);
        names += " " + eb.NameWithNumber(op) + "(" + std::to_string(st.input) + ")";
        ++n;
    }
    if (n) Log("CutsceneWatch: Player " + std::to_string(slot + 1) + "'s world loaded: sent the current state of " + std::to_string(n) + " op(s):" + names);
    // v0.18.38 (ME3 QA 000516: a client that joined during the airlock talk got the talk's matinees but never its conversation,
    // so its lines and wheel never ran and the host's picks were "never reached here"): the conversation op the host's running
    // conversation came from is sent again to a player whose world just loaded; its game starts the talk from the beginning
    // and the catch-up (CatchUpConversation) skips it to the host's line. Missions only (hub talks have their own watchers).
    UObject* conv = nullptr;
    std::string why;
    // v0.18.107 (WORKLIST_2026-11-10 S3, KroGru 9 Nov 21:30:22: both clients loaded into the host's arrival conversation
    // krogru_shuttle_in, which the map started while the host's world was still loading, so no op was remembered; the clients
    // played in combat through 13 of its matinees): the op is found by the conversation that runs now (an
    // SFXSeqAct_StartAmbientConv whose Conv it is), and sent as below.
    if (!m_lastConvOp && !InHub() && WorldSync::Get().LocalConversationRunning()) {
        UObject* running = WorldSync::Get().LocalConversationData();
        UClass* convCls = eb.FindClass("SFXSeqAct_StartAmbientConv");
        TArray<UObject*>* objs = eb.GObjects();
        for (int32_t i = 0; running && convCls && objs && objs->Data && i < objs->Count; ++i) {
            UObject* op = objs->Data[i];
            if (!op || !eb.IsA(op, convCls) || eb.IsPendingKill(op) || Field<UObject*>(op, StartAmbientConv_Conv) != running) continue;
            m_lastConvOp = op;
            m_lastConvInput = 0;
            m_lastConvMs = now;
            Log("CutsceneWatch: Player " + std::to_string(slot + 1) + "'s world loaded during a host conversation no op was seen for; found its op " +
                eb.FullPath(op, 12) + " by the conversation that runs (input 0)");
            break;
        }
    }
    if (!m_lastConvOp) {   // v0.18.40 (000534): was silent
        if (WorldSync::Get().LocalConversationRunning())
            Log("CutsceneWatch: Player " + std::to_string(slot + 1) + "'s world loaded during a host conversation, but no conversation op was seen on this map");
        return;
    }
    if (InHub()) why = "a hub";
    else if (!eb.IsLiveObject(m_lastConvOp) || eb.IsPendingKill(m_lastConvOp) || !eb.IsA(m_lastConvOp, "SFXSeqAct_StartAmbientConv")) why = "its op is gone";
    else if (!(conv = Field<UObject*>(m_lastConvOp, StartAmbientConv_Conv))) why = "its op has no conversation";
    else if (WorldSync::Get().LocalConversationData() != conv) why = WorldSync::Get().LocalConversationRunning() ? "another conversation runs now" : "no conversation runs now";
    const std::string path = eb.FullPath(m_lastConvOp, 12);
    if (!why.empty()) {
        Log("CutsceneWatch: Player " + std::to_string(slot + 1) + "'s world loaded; the host's last conversation op " + path + " not sent again (" + why + ")");
        return;
    }
    KismetOpStartPacket p{};
    p.kind = KismetOpKind::Conversation;
    p.inputIndex = m_lastConvInput;
    p.hostActivateCount = Field<int32_t>(m_lastConvOp, SeqOp_ActivateCount);
    CopyToField(p.path, path);
    p.pathHash = Fnv1a32(p.path);
    NetManager::Get().SendToSlot(slot, CH_WORLD, p, true);
    Log("CutsceneWatch: Player " + std::to_string(slot + 1) + "'s world loaded during the host's conversation " +
        std::to_string(Field<int32_t>(conv, Conversation_ResRefID)) + ": sent its op " + path + " again (input " + std::to_string(m_lastConvInput) +
        ", started " + std::to_string(static_cast<int>((now - m_lastConvMs) / 1000.0)) + " s ago)");
}

void CutsceneWatch::HostSendBindings(UObject* interp) {
    EngineBridge& eb = EngineBridge::Get();
    const std::string opPath = eb.FullPath(interp, 12);
    char pathField[kMaxKismetPath] = {0};
    CopyToField(pathField, opPath);
    const uint32_t hash = Fnv1a32(pathField);
    auto& groups = Field<TArray<UObject*>>(interp, Interp_GroupInst);
    int sent = 0;
    for (int i = 0; groups.Data && i < std::min(groups.Count, 48) && sent < 24; ++i) {
        UObject* gi = groups.Data[i];
        if (!gi || !IsValidReadPtr(gi, InterpGroupInst_GroupActor + 8)) continue;
        UObject* g = Field<UObject*>(gi, InterpGroupInst_Group);
        UObject* a = Field<UObject*>(gi, InterpGroupInst_GroupActor);
        if (!g || !a || eb.IsPendingKill(a) || eb.IsA(g, "InterpGroupDirector")) continue;
        KismetOpBindPacket b{};
        b.opPathHash = hash;
        CopyToField(b.groupName, eb.FNameToString(Field<FNameRaw>(g, InterpGroup_GroupName)));
        CopyToField(b.actorClass, std::string(eb.Name(eb.ClassOf(a))));
        CopyToField(b.actorPath, eb.FullPath(a, 12));
        if (eb.IsA(a, "Actor")) { const FVector at = eb.Location(static_cast<AActor*>(a)); b.posX = at.X; b.posY = at.Y; b.posZ = at.Z; }
        if (eb.IsA(a, "Actor") && !(Field<uint32_t>(a, Actor_Flags25C) & Actor_bHidden)) b.flags |= kOpBindHostShown;   // v0.18.22 (S6)
        if (InHub()) {                              // v0.18.2 (P6.4): the hub scene's watchers only
            for (uint8_t s = 1; s < kMaxPlayers; ++s)
                if (m_hostHub.active && (m_hostHub.watchers & (1u << s))) NetManager::Get().SendToSlot(s, CH_WORLD, b, true);
        } else {
            NetManager::Get().Broadcast(CH_WORLD, b, true);
        }
        ++sent;
    }
}

void CutsceneWatch::HandleOpBind(const KismetOpBindPacket& p) {
    std::vector<Bind>& list = m_binds[p.opPathHash];
    const std::string group = SafeString(p.groupName);
    // v0.18.15 (L10): one entry per actor of a group (a group can move several), the same actor updated; a new run's binds
    // (every entry applied already) start the list over
    bool allApplied = !list.empty();
    for (const Bind& b : list) allApplied = allApplied && b.applied;
    if (allApplied) list.clear();
    for (Bind& b : list) if (b.group == group && b.actorPath == SafeString(p.actorPath)) { b.actorClass = SafeString(p.actorClass); b.pos = FVector(p.posX, p.posY, p.posZ); b.applied = false; b.hostShown = (p.flags & kOpBindHostShown) != 0; return; }
    if (list.size() >= 32) return;
    Bind b;
    b.group = group;
    b.actorPath = SafeString(p.actorPath);
    b.actorClass = SafeString(p.actorClass);
    b.pos = FVector(p.posX, p.posY, p.posZ);
    b.hostShown = (p.flags & kOpBindHostShown) != 0;
    list.push_back(b);
    if (m_binds.size() > 256) m_binds.clear();     // a long session: the newest matter
}

// v0.18.22 (WORKLIST_2026-10-27 S6: in ANIMCUTSCENE_promar_liara_intro.SeqAct_Interp_2 the groups HMM_Grd01_/HMM_Grd02_
// were shown on the host and "(hidden)" on both clients, so the guards chasing Liara didn't show): a group actor the host
// showed when its matinee started is shown here once ours has started.
void CutsceneWatch::RebindTick(double now) {
    EngineBridge& eb = EngineBridge::Get();
    NetManager& net = NetManager::Get();
    if (net.IsHost()) {
        std::vector<Rebind> keep;
        for (Rebind& r : m_rebinds) {
            if (now < r.atMs) { keep.push_back(r); continue; }
            if (!r.op || !eb.IsLiveObject(r.op) || !(Field<uint32_t>(r.op, Interp_Flags) & Interp_bIsPlaying) || net.ConnectedClientCount() == 0) continue;
            HostSendBindings(r.op);
            if (--r.left > 0) { r.atMs = now + 2000.0; keep.push_back(r); }
        }
        m_rebinds.swap(keep);
        return;
    }
    m_rebinds.clear();
    std::vector<ShowWatch> keep;
    for (ShowWatch& w : m_showWatch) {
        if (now > w.untilMs || !w.op || !eb.IsLiveObject(w.op) || !(Field<uint32_t>(w.op, Interp_Flags) & Interp_bIsPlaying)) continue;
        keep.push_back(w);
        auto bit = m_binds.find(w.hash);
        if (bit == m_binds.end()) continue;
        std::string shown;
        if (ShowHostShownGroups(w.op, bit->second, shown) && m_showLogs++ < 20)
            Log("CutsceneWatch: " + eb.NameWithNumber(w.op) + ": shown as on the host:" + shown);
    }
    m_showWatch.swap(keep);
}

int CutsceneWatch::ShowHostShownGroups(UObject* interp, const std::vector<Bind>& binds, std::string& names) {
    EngineBridge& eb = EngineBridge::Get();
    auto& groups = Field<TArray<UObject*>>(interp, Interp_GroupInst);
    int n = 0;
    for (int i = 0; groups.Data && i < std::min(groups.Count, 48); ++i) {
        UObject* gi = groups.Data[i];
        if (!gi || !IsValidReadPtr(gi, InterpGroupInst_GroupActor + 8)) continue;
        UObject* g = Field<UObject*>(gi, InterpGroupInst_Group);
        UObject* a = Field<UObject*>(gi, InterpGroupInst_GroupActor);
        if (!g || !a || eb.IsPendingKill(a) || !eb.IsA(a, "Actor") || eb.IsA(g, "InterpGroupDirector")) continue;
        if (!(Field<uint32_t>(a, Actor_Flags25C) & Actor_bHidden)) continue;
        if (a == SquadManager::Get().PossessedPawn() || a == eb.PlayerPawn()) continue;   // our own pawns stay as the game has them
        const std::string name = eb.FNameToString(Field<FNameRaw>(g, InterpGroup_GroupName));
        bool shown = false;
        for (const Bind& b : binds) if (b.group == name && b.hostShown) { shown = true; break; }
        if (!shown) continue;
        Parms::SetHidden sh{ 0 };
        eb.Call(a, "SetHidden", "Actor", &sh);
        names += " " + name + "=" + eb.NameWithNumber(a);
        ++n;
    }
    return n;
}

// The host's actor here: the same object path, else the nearest actor of the same class within 1500 units.
UObject* CutsceneWatch::ResolveActor(const Bind& b) const {
    EngineBridge& eb = EngineBridge::Get();
    TArray<UObject*>* objs = eb.GObjects();
    if (!objs || !objs->Data) return nullptr;
    UClass* cls = b.actorClass.empty() ? nullptr : eb.FindClass(b.actorClass.c_str());
    UClass* wanted = cls ? cls : eb.FindClass("Actor");
    // v0.21.196 (me3-qa 004257: 90 ms for each group bound at a scene's start): the pawns first, then one pass by class and name
    for (APawn* p : eb.CollectPawns())
        if (p && !eb.IsPendingKill(p) && eb.IsA(p, wanted) && Field<UObject*>(p, Actor_WorldInfo) == eb.WorldInfo() && eb.FullPath(p, 12) == b.actorPath) return p;
    ClassScan is(wanted);
    NameScan named(NameScan::LeafOf(b.actorPath));
    UObject* nearest = nullptr;
    float best = 1500.0f;
    for (int i = 0; i < objs->Count; ++i) {
        UObject* o = objs->Data[i];
        if (!o || !is.Is(o) || eb.IsPendingKill(o)) continue;
        if (Field<UObject*>(o, Actor_WorldInfo) != eb.WorldInfo()) continue;
        if (named.Is(o) && eb.FullPath(o, 12) == b.actorPath) return o;
        if (!cls) continue;
        const float d = (eb.Location(static_cast<AActor*>(o)) - b.pos).Size();
        if (d < best) { best = d; nearest = o; }
    }
    return nearest;
}

// Fills the matinee's empty object variables of each group the host bound (variable link name = group name).
int CutsceneWatch::ApplyBindings(UObject* op, std::vector<Bind>& binds) {
    EngineBridge& eb = EngineBridge::Get();
    UClass* objVar = eb.FindClass("SeqVar_Object");
    auto& links = Field<TArray<uint8_t>>(op, SeqOp_VariableLinks);
    if (!objVar || !links.Data) return 0;
    int filled = 0;
    std::string done, missing;
    // v0.18.15 (WORKLIST_2026-10-25 L10; docs/research/ME3_DUMP_FINDINGS_2026-10-25.md §3): a group can move several actors
    // (the cable car's "Cablecar" group is an object list of four: InterpActor_67-70, _67 the floor the riders stand on); the
    // host sends one bind per actor, and all of them are bound here: into the object list when it has room, else the one
    // our squadmate stands on (else the first)
    std::vector<std::string> groups;
    for (Bind& b : binds) if (!b.applied && std::find(groups.begin(), groups.end(), b.group) == groups.end()) groups.push_back(b.group);
    APawn* mine = SquadManager::Get().PossessedPawn();
    UObject* myBase = mine ? Field<UObject*>(mine, Actor_Base) : nullptr;
    for (const std::string& group : groups) {
        std::vector<UObject*> actors;
        for (Bind& b : binds) {
            if (b.applied || b.group != group) continue;
            b.applied = true;
            if (UObject* a = ResolveActor(b)) actors.push_back(a);
        }
        if (actors.empty()) { missing += (missing.empty() ? "" : ", ") + group; continue; }
        for (int l = 0; l < std::min(links.Count, 24); ++l) {
            uint8_t* link = links.Data + static_cast<size_t>(l) * SeqVarLink_Stride;
            if (EngineBridge::FStringToUtf8(Field<FStringRaw>(link, SeqVarLink_LinkDesc)) != group) continue;
            auto& vars = Field<TArray<UObject*>>(link, SeqVarLink_LinkedVariables);
            for (int v = 0; vars.Data && v < std::min(vars.Count, 8); ++v) {
                UObject* var = vars.Data[v];
                if (!var || !eb.IsA(var, objVar) || eb.IsA(var, "SeqVar_Player")) continue;
                if (eb.IsA(var, "SeqVar_ObjectList")) {
                    auto& list = Field<TArray<UObject*>>(var, SeqVarObjectList_ObjList);
                    bool live = false;
                    for (int k = 0; list.Data && k < list.Count; ++k) live = live || (list.Data[k] && !eb.IsPendingKill(list.Data[k]));
                    if (live) continue;                   // ours is set: keep it
                    if (list.Data && list.Max >= static_cast<int32_t>(actors.size())) {
                        for (size_t k = 0; k < actors.size(); ++k) list.Data[k] = actors[k];
                        list.Count = static_cast<int32_t>(actors.size());
                        filled += static_cast<int>(actors.size());
                        if (done.size() < 200) done += (done.empty() ? "" : ", ") + group + "=" + std::to_string(actors.size()) + " actors";
                        continue;
                    }
                }
                UObject*& val = Field<UObject*>(var, SeqVarObject_ObjValue);
                if (val && !eb.IsPendingKill(val)) continue;   // ours is set: keep it
                UObject* a = actors.front();
                for (UObject* c : actors) if (c == myBase) a = c;
                val = a;
                ++filled;
                if (done.size() < 200) done += (done.empty() ? "" : ", ") + group + "=" + eb.NameWithNumber(a) +
                                         (actors.size() > 1 ? " (1 of the host's " + std::to_string(actors.size()) + ")" : "");
            }
        }
    }
    if (filled || !missing.empty())
        Log("CutsceneWatch: " + eb.FullPath(op, 12) + ": bound " + std::to_string(filled) + " empty groups to the host's actors" +
            (done.empty() ? "" : " (" + done + ")") + (missing.empty() ? "" : "; not found here: " + missing));
    return filled;
}

// SFXGame.SignalEndGame enables game mode 9 and opens the game-over screen (script calls the hook can't see): when the
// host's mode becomes 9, say so with the Kismet ops of the last 30 s.
void CutsceneWatch::GameOverWatch(double now) {
    EngineBridge& eb = EngineBridge::Get();
    const int mode = eb.CurrentGameMode();
    // v0.18.21 (S2): on a client the game-over screen can follow mode 9 later (SFXGame.SignalEndGame's timer,
    // BioWorldInfo.m_fGameOverPauseTime): look again every poll for 15 s
    // v0.21.82 (me3-qa 003009, Menae's bridge turret: a scripted BioSeqAct_EndGame on the host was checked once at 0 -> 9, before
    // its screen opened, and logged as 'a screen, not a game over'): the host looks again for 15 s too
    const bool clientRecheck = mode == 9 && m_lastMode == 9 && m_mode9SinceMs > 0 &&
                               now - m_mode9SinceMs < 15000.0 && !m_clientGameOverDone;
    if (mode == m_lastMode && !clientRecheck) return;
    const int was = clientRecheck ? m_mode9Was : m_lastMode;
    if (!clientRecheck) {
        m_lastMode = mode;
        if (mode == 9) { m_mode9SinceMs = now; m_mode9Was = was; m_clientGameOverDone = false; }
    }
    if (mode != 9 || was < 0) return;
    // v0.18.4 (WORKLIST_2026-10-20d S8, "the host went down at 21:33:29 and GAME OVER came 10 s later"): mode 9 is any
    // screen on the UI world (squad selection, the squad record, the mission computer...): 21:33:39 went 0 -> 9 -> 0 -> 9
    // while Shepard was down, and he died only at 21:34:11 (everyone down). It is a game over when the game-over screen
    // (BioSFHandler_GameOver, SFXGUIInteraction.ShowGameOverGui) is up; otherwise the open screens are named.
    bool gameOver = false;
    std::string screens;
    UClass* goCls = eb.FindClass("BioSFHandler_GameOver");
    UClass* movieCls = eb.FindClass("SFXGUIMovie");
    TArray<UObject*>* objs = eb.GObjects();
    // v0.21.193 (me3-qa 004251: 47 to 160 ms again and again for 15 s after a client opened a datapad): the class first, once per class;
    // a recheck wants the game-over screen only. The scripts run after the pass (ClassScan's rule).
    std::vector<UObject*> movies;
    ClassScan scan;
    auto wanted = [&](const UObject* x) -> uint8_t {
        return (goCls && eb.IsA(x, goCls)) || (!clientRecheck && movieCls && eb.IsA(x, movieCls)) ? 1 : 0;
    };
    for (int32_t i = 0; objs && objs->Data && i < objs->Count; ++i)
        if (objs->Data[i] && scan.Of(objs->Data[i], wanted)) movies.push_back(objs->Data[i]);
    for (UObject* o : movies) {
        if (!eb.IsLiveObject(o) || eb.IsPendingKill(o) || strncmp(eb.Name(o), "Default__", 9) == 0) continue;
        // v0.21.13 (ME3 QA 001503: "our game wanted a game over" 3 s after a mission load, where the mission's UI had only loaded the
        // handler): a game over is a game-over screen that is open (BioSFHandler_GameOver is an SFXGUIMovie), not one that exists
        if (goCls && eb.IsA(o, goCls)) {
            Parms::BoolReturn up{ 0 };
            if (eb.Call(o, "IsOpen", "SFXGUIMovie", &up) && up.ReturnValue) gameOver = true;
            continue;
        }
        if (!movieCls || !eb.IsA(o, movieCls) || screens.size() > 200) continue;
        Parms::BoolReturn open{ 0 };
        if (eb.Call(o, "IsOpen", "SFXGUIMovie", &open) && open.ReturnValue) screens += std::string(screens.empty() ? "" : ", ") + eb.Name(eb.ClassOf(o));
    }
    if (clientRecheck && !gameOver) return;     // v0.21.82: a recheck logs only the game over itself
    std::string ops;
    int n = 0;
    for (int k = 1; k <= 64 && n < 30; ++k) {
        const Recent& r = m_recent[(m_recentHead - k + 64) % 64];
        if (!r.op || now - r.ms > 30000.0) break;
        if (!eb.IsLiveObject(r.op)) continue;
        char ago[24];
        snprintf(ago, sizeof(ago), "\n    -%.1f s ", (now - r.ms) / 1000.0);
        ops += ago + std::string(eb.Name(eb.ClassOf(r.op))) + " " + eb.FullPath(r.op, 12);
        ++n;
    }
    const bool downed = NetManager::Get().IsHost() && SquadManager::Get().HostDowned();
    // v0.18.21 (WORKLIST_2026-10-27 S2: the clients saw a mission-fail screen in the Eva chase and the mod logged nothing):
    // a client's own game never ends a mission; the host decides. Its game-over screen is taken down at once.
    if (NetManager::Get().IsClient()) {
        if (!gameOver) {
            if (!clientRecheck && m_screenLogs++ < 20) Log("CutsceneWatch: game mode 9 on our game (a screen: " + (screens.empty() ? std::string("none open") : screens) + ") on " + eb.MapName());
            return;
        }
        UClass* gi = eb.FindClass("SFXGUIInteraction");
        UObject* gui = nullptr;
        for (int32_t i = 0; gi && objs && objs->Data && i < objs->Count && !gui; ++i) {
            UObject* o = objs->Data[i];
            if (o && eb.ClassOf(o) == gi && !eb.IsPendingKill(o) && strncmp(eb.Name(o), "Default__", 9) != 0) gui = o;
        }
        Parms::ObjectParm pc{ eb.PC() };
        const bool hidden = gui && pc.Object && eb.Call(gui, "HideGameOverGui", "SFXGUIInteraction", &pc);
        m_clientGameOverDone = true;
        Log("CutsceneWatch: our game wanted a game over on " + eb.MapName() + " (game mode " + std::to_string(was) + " -> 9); the host's game goes on: " +
            (hidden ? "its screen is taken down" : "its screen could NOT be taken down") + "; its last " + std::to_string(n) + " Kismet ops (newest first):" +
            (ops.empty() ? std::string(" none seen") : ops));
        return;
    }
    if (gameOver) {
        m_clientGameOverDone = true;            // (both sides) no more rechecks for this mode 9
        if (!m_mfHostFailed) {                  // v0.21.82: tell the clients (MissionFailTick resends and ends it)
            m_mfHostFailed = true;
            m_mfHostEpoch = eb.WorldEpoch();
            ++m_mfSerial;
            m_mfResendMs = 0;
        }
    }
    Log(std::string("CutsceneWatch: ") + (gameOver ? "GAME OVER" : "game mode 9 (a screen, not a game over: " + (screens.empty() ? std::string("none open") : screens) + ")") +
        (gameOver && clientRecheck ? " (its screen opened " + std::to_string(static_cast<int>((now - m_mode9SinceMs) / 1000.0)) + " s after mode 9)" : std::string()) +
        (gameOver ? "; told " + std::to_string(NetManager::Get().ConnectedClientCount()) + " client(s) the host's mission failed" : std::string()) +
        " on the host (game mode " + std::to_string(was) + " -> 9) on " + eb.MapName() + (downed ? " while Shepard is down (co-op revive running)" : "") +
        "; its last " + std::to_string(n) + " Kismet ops (newest first):" + (ops.empty() ? std::string(" none seen") : ops));
}

// v0.21.82 (me3-qa 003009: the host sat on CRITICAL MISSION FAILURE after Menae's scripted EndGame while the client, whose own
// EndGame is skipped, played on for 3 min with nothing shown): ME2's HostMissionFailed (PortGameLE2 MissionFailTick) for ME3.
// Host: failed = 1 when GameOverWatch sees the game-over screen open, again every 5 s; failed = 0 when our world changes
// (Resume or Load). Client: a waiting status until the host's word ends or our world changes (we followed the host's load).
void CutsceneWatch::MissionFailSend(bool failed) {
    HostMissionFailedPacket p{};
    p.failed = failed ? 1 : 0;
    p.serial = m_mfSerial;
    NetManager::Get().Broadcast(CH_WORLD, p, true);
}

// v0.21.83 (15 Dec people session, report SESSION_REPORT_2026-12-15 ME3 #1): on Sur'Kesh both clients stayed in game mode 10
// (GameMode_Movie, no movement bindings) from the landing to the host's next load, 8 minutes; the host left it. Mode 10 comes on in
// BioSeqAct_MovieBink.Activated and goes off only in that op's Deactivated: BioA_Kro001_000LevelTrans holds the arrival movies
// (BioSeqAct_MovieBink_0/_1), and on the clients that level left with the host's streaming (20:10:07) while its op was theirs, so
// Deactivated never ran (the give-up list at 20:11:06 held no movie op). A client checks each second: mode 10 active, no live
// BioSeqAct_MovieBink running, no loading movie playing (SFXLoadMovieManager.IsLoadingMoviePlaying): after 5 s of that it calls
// DisableMode(10), as the op's Deactivated would. Three tries per world.
void CutsceneWatch::MovieModeTick(double now) {
    EngineBridge& eb = EngineBridge::Get();
    if (eb.WorldEpoch() != m_mmEpoch) { m_mmEpoch = eb.WorldEpoch(); m_mmOrphanSinceMs = 0; m_mmFixes = 0; }
    if (now < m_mmNextMs) return;
    m_mmNextMs = now + 1000.0;
    if (!NetManager::Get().IsClient() || !eb.WorldSettled() || m_mmFixes >= 3 || eb.CurrentGameMode() != kGameModeMovie) {
        m_mmOrphanSinceMs = 0;
        return;
    }
    UObject* pc = eb.PC();
    UObject* mgr = pc ? Field<UObject*>(pc, BioPC_GameModeManager2) : nullptr;
    if (!mgr || !eb.IsLiveObject(mgr)) { m_mmOrphanSinceMs = 0; return; }
    auto& modes = Field<TArray<UObject*>>(mgr, GameModeManager_GameModes);
    UObject* movie = (modes.Data && modes.Count > kGameModeMovie) ? modes.Data[kGameModeMovie] : nullptr;
    if (!movie || !eb.IsLiveObject(movie) || !eb.IsA(movie, "SFXGameModeMovie")) { m_mmOrphanSinceMs = 0; return; }
    if (!(Field<uint32_t>(movie, GameModeBase_Flags) & GameModeBase_bIsActive)) { m_mmOrphanSinceMs = 0; return; }
    // v0.21.224 (E4469-2, Earth's intro: three times "stuck in movie mode; fixed" while it played, mode 8 underneath): with a cinematic or a
    // conversation active too, leaving mode 10 gives no control back; we look again once they are over.
    for (int k : { kGameModeConversation, kGameModeCinematic }) {
        UObject* m = modes.Count > k ? modes.Data[k] : nullptr;
        if (m && eb.IsLiveObject(m) && eb.IsA(m, "SFXGameModeBase") && (Field<uint32_t>(m, GameModeBase_Flags) & GameModeBase_bIsActive)) { m_mmOrphanSinceMs = 0; m_mmSceneMs = now; return; }
    }
    // v0.21.109 (me3-qa 003316, Tuchanka's 910Maw CineAnim ANIMCUTSCENE_Kro002_Fight_pt2.SeqAct_Interp_8): that matinee holds mode
    // 10 for ~26 s on the host and here, with no Bink op; 5 s in we called DisableMode(10) and the cutscene's view went back
    // to the player's. A matinee of ours that plays (not a looping ambient one) owns the mode: no fix while one does.
    for (const auto& o : m_ops) {
        if (!o.interp || !Alive(o)) continue;
        const uint32_t f = Field<uint32_t>(o.op, Interp_Flags);
        if ((f & Interp_bIsPlaying) && !(f & Interp_bLooping)) { m_mmOrphanSinceMs = 0; m_mmSceneMs = now; return; }
    }
    UObject* lmm = nullptr;
    if (UObject* engine = eb.SfxEngine()) lmm = Field<UObject*>(engine, SFXEngine_LoadMovieManager);
    if (lmm && eb.IsLiveObject(lmm) && eb.IsA(lmm, "SFXLoadMovieManager")) {
        Parms::BoolReturn playing{ 0 };
        if (eb.Call(lmm, "IsLoadingMoviePlaying", "SFXLoadMovieManager", &playing) && playing.ReturnValue) { m_mmOrphanSinceMs = 0; return; }
    }
    UClass* binkCls = eb.FindClass("BioSeqAct_MovieBink");
    TArray<UObject*>* objs = eb.GObjects();
    if (!binkCls || !objs || !objs->Data) { m_mmOrphanSinceMs = 0; return; }
    for (int32_t i = 0; i < objs->Count; ++i) {
        UObject* o = objs->Data[i];
        if (!o || !eb.IsA(o, binkCls) || eb.IsPendingKill(o) || strncmp(eb.Name(o), "Default__", 9) == 0) continue;
        if (Field<uint32_t>(o, SeqOp_Flags) & SeqOp_bActive) { m_mmOrphanSinceMs = 0; return; }   // a movie op still runs: its own
    }
    if (m_mmOrphanSinceMs == 0) {
        // v0.21.253 (E4576-1, me3-qa 004576: Garrus stood still 5 s into the fight after London's ride): left over from a scene that
        // has just ended, with no movie running: 1 s is enough
        m_mmOrphanSinceMs = now;
        m_mmWaitMs = m_mmSceneMs > 0 && now - m_mmSceneMs < 2500.0 ? 900.0 : 5000.0;
        if (m_mmWaitMs < 5000.0) m_mmNextMs = now + 500.0;
        return;
    }
    if (m_mmWaitMs < 5000.0) m_mmNextMs = now + 500.0;
    if (now - m_mmOrphanSinceMs < m_mmWaitMs) return;
    const bool loading = (Field<uint32_t>(movie, GameModeMovie_Flags) & GameModeMovie_bLoadingMovie) != 0;
    Parms::GameModeDisable p{};
    p.mode = static_cast<uint8_t>(kGameModeMovie);
    const bool called = eb.Call(mgr, "DisableMode", "SFXGameModeManager", &p);
    ++m_mmFixes;
    const double secs = (now - m_mmOrphanSinceMs) / 1000.0;
    m_mmOrphanSinceMs = 0;
    const int after = eb.CurrentGameMode();
    Log("CutsceneWatch: our game was in movie mode (10) for " + std::to_string(static_cast<int>(secs)) +
        " s with no movie playing (no BioSeqAct_MovieBink running, no loading movie" + std::string(loading ? "; its loading-movie flag still set" : "") +
        "); " + (called ? "DisableMode(10) called" : "DisableMode(10) FAILED") + ", game mode now " + std::to_string(after) +
        " (try " + std::to_string(m_mmFixes) + " of 3 in this world)");
    // v0.21.255 (me3-qa 000202): not for the short wait after a scene, which nobody notices
    if (after != kGameModeMovie && m_mmWaitMs >= 5000.0) GameState::Get().SetStatus("Your game was stuck in movie mode; fixed. You can move again.");
}

void CutsceneWatch::MissionFailTick() {
    EngineBridge& eb = EngineBridge::Get();
    NetManager& net = NetManager::Get();
    if (!m_mfRegistered) {
        m_mfRegistered = true;
        net.RegisterHandler(PacketType::HostMissionFailed, [this](uint8_t, const uint8_t* d, size_t) {
            if (!NetManager::Get().IsClient()) return;
            HostMissionFailedPacket p; memcpy(&p, d, sizeof(p));
            if (!p.failed) {
                if (!m_mfClientShown) return;
                m_mfClientShown = false;
                if (!SquadManager::Get().HostShepardDead()) GameState::Get().SetStatus("The host left the mission-failed screen.");   // ends our wait
                Log("CutsceneWatch: the host left its mission-failed screen (game over " + std::to_string(p.serial) + ")");
                return;
            }
            if (m_mfClientShown && p.serial == m_mfClientSerial) return;   // the host's resend
            m_mfClientShown = true;
            m_mfClientSerial = p.serial;
            m_mfClientEpoch = EngineBridge::Get().WorldEpoch();
            // the host's Shepard's death has its own line already (SquadManager, v0.21.61)
            const bool died = SquadManager::Get().HostShepardDead();
            if (!died) GameState::Get().SetStatus("The host's mission failed. Waiting for the host to load a save...");
            Log("CutsceneWatch: the host's game shows its mission-failed screen (game over " + std::to_string(p.serial) + ")" +
                (died ? " (its Shepard died; that notice is up)" : ": notice shown") + "; our game goes on until we follow the host's Resume or Load");
        });
    }
    if (net.IsHost()) {
        if (!m_mfHostFailed) return;
        if (eb.WorldEpoch() != m_mfHostEpoch || net.ConnectedClientCount() == 0) {
            m_mfHostFailed = false;
            MissionFailSend(false);
            Log(std::string("CutsceneWatch: ") + (eb.WorldEpoch() != m_mfHostEpoch ? "our world changed after the mission-failed screen: told the clients it's over"
                                                                                    : "no clients left; the mission-failed word ends"));
            return;
        }
        const double now = EngineBridge::NowMs();
        if (now >= m_mfResendMs) {   // the first send, then every 5 s (a client that missed it)
            m_mfResendMs = now + 5000.0;
            MissionFailSend(true);
        }
        return;
    }
    m_mfHostFailed = false;
    if (!m_mfClientShown) return;
    if (!net.IsClient()) { m_mfClientShown = false; return; }
    if (eb.WorldEpoch() != m_mfClientEpoch) {
        m_mfClientShown = false;
        GameState::Get().SetStatus("The host loaded a save.");   // ends our wait
        Log("CutsceneWatch: the host's mission-failed notice ends: our world changed (we followed the host's load)");
    }
}

int CutsceneWatch::PlayingCount(std::string* first) const {
    int n = 0;
    for (const auto& o : m_ops) {
        if (!o.interp || !Alive(o) || !(Field<uint32_t>(o.op, Interp_Flags) & Interp_bIsPlaying)) continue;
        if (n++ == 0 && first) *first = EngineBridge::Get().NameWithNumber(o.op);
    }
    return n;
}

UObject* CutsceneWatch::PlayingHolding(UObject* actor) const {
    if (!actor) return nullptr;
    for (const auto& o : m_ops) {
        if (!o.interp || !Alive(o) || !(Field<uint32_t>(o.op, Interp_Flags) & Interp_bIsPlaying)) continue;
        auto& groups = Field<TArray<UObject*>>(o.op, Interp_GroupInst);
        for (int i = 0; groups.Data && i < std::min(groups.Count, 48); ++i) {
            UObject* gi = groups.Data[i];
            if (gi && IsValidReadPtr(gi, InterpGroupInst_GroupActor + 8) && Field<UObject*>(gi, InterpGroupInst_GroupActor) == actor) return o.op;
        }
    }
    return nullptr;
}

float CutsceneWatch::GroupMoveEnd(UObject* group) {
    EngineBridge& eb = EngineBridge::Get();
    float end = -1.0f;
    if (!group) return end;
    auto& tracks = Field<TArray<UObject*>>(group, InterpGroup_InterpTracks);
    for (int t = 0; tracks.Data && t < std::min(tracks.Count, 32); ++t) {
        UObject* tr = tracks.Data[t];
        if (!tr || !eb.IsA(tr, "InterpTrackMove")) continue;
        auto& pts = Field<TArray<uint8_t>>(tr, InterpTrackMove_PosTrackPoints);
        if (pts.Data && pts.Count > 0 && pts.Count < 4096)
            end = std::max(end, *reinterpret_cast<const float*>(pts.Data + static_cast<size_t>(pts.Count - 1) * InterpCurvePointVector_Stride));
    }
    return end;
}

double CutsceneWatch::LendRemainingMs(APawn* pawn, std::string* which) const {
    EngineBridge& eb = EngineBridge::Get();
    double best = -1.0;
    for (const auto& o : m_ops) {
        if (!o.interp || !Alive(o)) continue;
        const uint32_t f = Field<uint32_t>(o.op, Interp_Flags);
        if (!(f & Interp_bIsPlaying) || (f & (Interp_bPaused | Interp_bLooping))) continue;
        UObject* group = nullptr;
        bool cinematic = false;
        auto& groups = Field<TArray<UObject*>>(o.op, Interp_GroupInst);
        for (int i = 0; groups.Data && i < std::min(groups.Count, 48); ++i) {
            UObject* gi = groups.Data[i];
            if (!gi || !IsValidReadPtr(gi, InterpGroupInst_GroupActor + 8)) continue;
            UObject* g = Field<UObject*>(gi, InterpGroupInst_Group);
            if (g && eb.IsA(g, "InterpGroupDirector")) cinematic = true;
            if (Field<UObject*>(gi, InterpGroupInst_GroupActor) == pawn) group = g;
        }
        if (!group) continue;
        UObject* data = Field<UObject*>(o.op, Interp_InterpData);
        if (!data) continue;
        const float pos = Field<float>(o.op, Interp_Position);
        float rate = Field<float>(o.op, Interp_PlayRate);
        if (!(rate > 0.01f)) rate = 1.0f;
        float end = Field<float>(data, InterpData_InterpLength);
        const float moveEnd = cinematic ? -1.0f : GroupMoveEnd(group);
        if (moveEnd >= 0.0f && moveEnd < end) end = moveEnd;
        const double ms = std::max(0.0, (end - pos) / rate * 1000.0);
        if (ms > best) {
            best = ms;
            if (which) {   // v0.18.8b (22c S2): with its position, to see a matinee whose time doesn't move
                char at[48];
                snprintf(at, sizeof(at), ", at %.1f of %.1f s", pos, end);
                *which = eb.NameWithNumber(o.op) + " (" + (cinematic ? "a cutscene" : moveEnd >= 0.0f && moveEnd <= end ? "its walk" : "a scene") + at + ")";
            }
        }
    }
    return best;
}

int CutsceneWatch::ReleasePawn(APawn* pawn, std::string* names) {
    EngineBridge& eb = EngineBridge::Get();
    if (!pawn || !eb.IsLiveObject(pawn)) return 0;
    int n = 0;
    for (auto& o : m_ops) {
        if (!o.interp || !Alive(o) || !(Field<uint32_t>(o.op, Interp_Flags) & Interp_bIsPlaying)) continue;
        auto& groups = Field<TArray<UObject*>>(o.op, Interp_GroupInst);
        for (int i = 0; groups.Data && i < std::min(groups.Count, 48); ++i) {
            UObject* gi = groups.Data[i];
            if (!gi || !IsValidReadPtr(gi, InterpGroupInst_GroupActor + 8) || Field<UObject*>(gi, InterpGroupInst_GroupActor) != pawn) continue;
            Field<UObject*>(gi, InterpGroupInst_GroupActor) = nullptr;   // the rest of the scene plays on
            ++n;
            if (names && names->size() < 160) *names += (names->empty() ? "" : ", ") + eb.NameWithNumber(o.op);
        }
    }
    if (n) {
        Parms::FinishAnimControl fin{ nullptr };                          // its own anim sets back (the T3 reset)
        if (eb.IsA(pawn, "BioPawn")) eb.Call(pawn, "FinishAnimControl", "BioPawn", &fin);
    }
    return n;
}

// v0.18.28 (WORKLIST_2026-10-27 A2): the playing, looping matinees with no cinematic camera that hold this pawn (route loops
// such as the cover tutorial's Liara_Right_Route) let go of it; the rest of each loop plays on. How many.
int CutsceneWatch::ReleaseFromLoops(APawn* pawn, std::string* names) {
    EngineBridge& eb = EngineBridge::Get();
    if (!pawn || !eb.IsLiveObject(pawn)) return 0;
    int n = 0;
    for (auto& o : m_ops) {
        if (!o.interp || !Alive(o)) continue;
        const uint32_t f = Field<uint32_t>(o.op, Interp_Flags);
        if (!(f & Interp_bIsPlaying) || !(f & Interp_bLooping) || IsCinematic(o)) continue;
        auto& groups = Field<TArray<UObject*>>(o.op, Interp_GroupInst);
        for (int i = 0; groups.Data && i < std::min(groups.Count, 48); ++i) {
            UObject* gi = groups.Data[i];
            if (!gi || !IsValidReadPtr(gi, InterpGroupInst_GroupActor + 8) || Field<UObject*>(gi, InterpGroupInst_GroupActor) != pawn) continue;
            Field<UObject*>(gi, InterpGroupInst_GroupActor) = nullptr;
            ++n;
            if (names && names->size() < 200) *names += (names->empty() ? "" : ", ") + eb.FullPath(o.op, 4);
        }
    }
    if (n) {
        Parms::FinishAnimControl fin{ nullptr };
        if (eb.IsA(pawn, "BioPawn")) eb.Call(pawn, "FinishAnimControl", "BioPawn", &fin);
    }
    return n;
}

int CutsceneWatch::UnbindRides(APawn* pawn) {
    EngineBridge& eb = EngineBridge::Get();
    if (!pawn || !eb.IsLiveObject(pawn)) return 0;
    int n = 0;
    for (auto& o : m_ops) {
        if (!o.interp || !Alive(o) || !(Field<uint32_t>(o.op, Interp_Flags) & Interp_bIsPlaying) || IsCinematic(o)) continue;
        auto& groups = Field<TArray<UObject*>>(o.op, Interp_GroupInst);
        UObject* mine = nullptr;
        // v0.18.15 (WORKLIST_2026-10-25 L10, the cable car left without the clients: they rode the car they stood on,
        // InterpActor_67, while their matinee's Cablecar group was bound to the host's InterpActor_70): the vehicle is the
        // InterpActor this screen's matinee really moves (a group with a movement track) nearest the pawn; the pawn's base
        // only if the matinee moves none nearby
        UObject* moved = nullptr;
        float movedD = 1500.0f;
        for (int i = 0; groups.Data && i < std::min(groups.Count, 48); ++i) {
            UObject* gi = groups.Data[i];
            if (!gi || !IsValidReadPtr(gi, InterpGroupInst_GroupActor + 8)) continue;
            UObject* a = Field<UObject*>(gi, InterpGroupInst_GroupActor);
            if (a == pawn) { mine = gi; continue; }
            UObject* g = Field<UObject*>(gi, InterpGroupInst_Group);
            if (!a || !g || !eb.IsLiveObject(a) || !eb.IsA(a, "InterpActor") || GroupMoveEnd(g) < 0.0f) continue;
            const float d = (eb.Location(static_cast<AActor*>(a)) - eb.Location(pawn)).Size();
            if (d < movedD) { movedD = d; moved = a; }
        }
        UObject* base = Field<UObject*>(pawn, Actor_Base);
        if (base && (!eb.IsLiveObject(base) || !eb.IsA(base, "InterpActor"))) base = nullptr;
        UObject* car = moved ? moved : base;
        if (!mine || !car) continue;
        Field<UObject*>(mine, InterpGroupInst_GroupActor) = nullptr;   // the matinee no longer moves it (UpdateTrack skips a None actor)
        ++n;
        Parms::FinishAnimControl fin{ nullptr };                       // and won't end its anim control: give its own anim sets back now
        if (eb.IsA(pawn, "BioPawn")) eb.Call(pawn, "FinishAnimControl", "BioPawn", &fin);
        std::string rebased;
        if (car != base) {
            Parms::SetBase b{ car, { 0.0f, 0.0f, 1.0f }, nullptr, {} };
            eb.Call(pawn, "SetBase", "Actor", &b);
            rebased = " (based on it here; it stood on " + (base ? eb.NameWithNumber(base) : std::string("no mover")) + ")";
        }
        m_rideChecks.push_back(RideCheck{ pawn, car, eb.Location(static_cast<AActor*>(car)), eb.Location(pawn), EngineBridge::NowMs() + 1000.0, false });
        if (m_guardLogs++ < 40)
            Log("CutsceneWatch: " + eb.FullPath(o.op, 12) + " carried " + eb.NameWithNumber(pawn) + " with " + eb.NameWithNumber(car) +
                "; it rides " + eb.NameWithNumber(car) + " under its player's control instead" + rebased);
    }
    return n;
}

// v0.18.15 (L10): a second after a ride began, the car has moved and the squadmate with it; if not, it is based on the car
// again (once) and the result logged
void CutsceneWatch::RideCheckTick(double now) {
    EngineBridge& eb = EngineBridge::Get();
    for (size_t i = 0; i < m_rideChecks.size();) {
        RideCheck& c = m_rideChecks[i];
        if (now < c.atMs) { ++i; continue; }
        if (!eb.IsLiveObject(c.pawn) || !eb.IsLiveObject(c.car) || eb.IsPendingKill(c.pawn) || eb.IsPendingKill(c.car)) { m_rideChecks.erase(m_rideChecks.begin() + i); continue; }
        const float carMoved = (eb.Location(static_cast<AActor*>(c.car)) - c.carAt).Size();
        const float pawnMoved = (eb.Location(c.pawn) - c.pawnAt).Size();
        const bool with = carMoved < 30.0f || pawnMoved > carMoved * 0.5f;
        char line[220];
        snprintf(line, sizeof(line), "CutsceneWatch: ride check: %s moved %.0f units in 1 s, %s %.0f: %s", eb.NameWithNumber(c.car).c_str(), carMoved,
                 eb.NameWithNumber(c.pawn).c_str(), pawnMoved, with ? "together" : c.retried ? "still left behind" : "left behind; based on it again");
        if (m_guardLogs++ < 60) Log(line);
        if (!with && !c.retried) {
            Parms::SetBase b{ c.car, { 0.0f, 0.0f, 1.0f }, nullptr, {} };
            eb.Call(c.pawn, "SetBase", "Actor", &b);
            c.retried = true;
            c.carAt = eb.Location(static_cast<AActor*>(c.car));
            c.pawnAt = eb.Location(c.pawn);
            c.atMs = now + 1000.0;
            ++i;
            continue;
        }
        m_rideChecks.erase(m_rideChecks.begin() + i);
    }
}

int CutsceneWatch::StopAllPlaying(bool direct) {
    EngineBridge& eb = EngineBridge::Get();
    int n = 0;
    for (const auto& o : m_ops) {
        if (!o.interp || !Alive(o) || !(Field<uint32_t>(o.op, Interp_Flags) & Interp_bIsPlaying)) continue;
        // v0.18.105 (WORKLIST_2026-11-10 S1, both clients hung at 20:56 on 9 Nov): a Stop input only acts when the op's
        // sequence ticks, and a level loaded but not visible doesn't tick its Kismet. BioA_ProMar_200Facility's looping
        // red-light SeqAct_Interp_1 (LevelIsLive -> Play, bLooping; E:/ME LE 3 DUMP/BioA_ProMar_200Facility.txt #1198) started
        // when the level showed for 0.25 s and stayed "playing" through four Stop inputs, then the trip to the main menu hung.
        // A matinee still playing after its Stop input gets the native SeqAct_Interp.Stop() (Engine_classes.h), which ends it now.
        if (direct) {
            Parms::NoParms np{};
            const bool called = eb.Call(o.op, "Stop", "SeqAct_Interp", &np);
            const bool stopped = !(Field<uint32_t>(o.op, Interp_Flags) & Interp_bIsPlaying);
            Log("CutsceneWatch: stopped " + eb.FullPath(o.op, 12) + " by its native Stop() (its Stop input didn't act: " +
                (called ? (stopped ? "now stopped" : "STILL playing") : "the call FAILED") + ")");
            if (called) ++n;
            continue;
        }
        const int stop = InputByName(o.op, "Stop");
        Parms::ForceActivateInput f{ stop };
        const bool ok = stop >= 0 && eb.Call(o.op, "ForceActivateInput", "SequenceOp", &f);
        Log("CutsceneWatch: stopped " + eb.FullPath(o.op, 12) + (ok ? "" : stop < 0 ? " (no Stop input)" : " (Stop FAILED)"));
        if (ok) ++n;
    }
    return n;
}

void CutsceneWatch::ProbeList() {
    EngineBridge& eb = EngineBridge::Get();
    int n = 0;
    for (auto& o : m_ops) {
        if (!o.interp || !Alive(o)) continue;
        if (!(Field<uint32_t>(o.op, Interp_Flags) & Interp_bIsPlaying)) continue;
        Log("CutsceneWatch:   " + eb.FullPath(o.op, 12) + ": " + DescribeInterp(o.op));
        ++n;
    }
    Log("CutsceneWatch: " + std::to_string(n) + " matinees playing (" + std::to_string(m_ops.size()) + " ops watched" +
        (m_forced ? "" : "; `matineewatch on` watches without a session") + ")");
}

// ---- v0.18.2 (P6.4, protocol 433): the host's conversations and cutscenes in hubs -----------------------------------
bool CutsceneWatch::InHub() {
    return !EngineBridge::Get().InMission() && WalkBodies::Get().Active();
}

bool CutsceneWatch::HubTalkMatinee(UObject* op) {
    if (!NetManager::Get().IsHost() || !InHub()) return false;
    if (WorldSync::Get().LocalConversationRunning()) return true;     // v0.18.30: a full conversation
    EngineBridge& eb = EngineBridge::Get();
    const std::string path = eb.FullPath(op, 12);
    const std::string root = TalkRoot(path);
    if (root.empty()) return false;                                   // not a conversation's line
    const int32_t count = Field<int32_t>(op, SeqOp_ActivateCount);
    auto known = m_talkDecided.find(op);
    if (known != m_talkDecided.end() && known->second.first == count) return known->second.second;
    const double now = EngineBridge::NowMs();
    const TalkInfo t = AmbientTalkInputs(op, root);
    const double useAgo = m_hostUseMs > 0 ? now - m_hostUseMs : -1.0;
    const bool useNear = useAgo >= 0.0 && useAgo <= kHostUseTalkMs;
    bool yes = false;
    std::string why;
    if (m_hostHub.active && m_hostHub.talkRoot == root) { yes = true; why = "a later line of the scene's own conversation"; }
    else if (m_pendingWatchers && now - m_pendingWatchersMs < 10000.0) { yes = true; why = "a co-op player's use we accepted"; }
    // v0.21.78 (me3-qa 002844: after the elevator ride to the Embassies the news screen, 1304 units from where Shepard comes out,
    // put "The host is talking to cit_news_announcer." on the client): an ambient line names the player as its listener by
    // default, so that alone counts only right after a use of ours (WORKLIST_2026-10-31 H6: clients never watch the news)
    else if (t.ours && !t.spoke && t.heardAmbient && !useNear)
        why = "our Shepard is only the ambient line's default listener (" + std::to_string(static_cast<int>(t.ownerUnits)) + " units from its owner) and made no use just before";
    else if (t.ours) { yes = true; why = "our Shepard speaks or listens in it"; }
    // v0.18.32 (WORKLIST_2026-10-28b, 000438: both Traynor talks passed on the speaker/listener test): the use window only
    // for a line no running conversation holds (a crew bark right after a use of ours has its own conversation, without us)
    else if (useNear && t.matched)
        why = "our Shepard's use was " + std::to_string(static_cast<int>(useAgo)) + " ms before, but the conversation that runs it doesn't have our Shepard";
    else if (useNear) { yes = true; why = "our Shepard's use " + std::to_string(static_cast<int>(useAgo)) + " ms before, " + m_hostUseWhat; }
    else why = useAgo < 0 ? std::string("no use of ours on this map, and our Shepard isn't in it") :
                            "our last use was " + std::to_string(static_cast<int>(useAgo / 1000.0)) + " s before, and our Shepard isn't in it";
    if (m_talkDecided.size() > 256) m_talkDecided.clear();
    m_talkDecided[op] = { count, yes };
    if (m_talkLogs < 40) {
        ++m_talkLogs;
        Log("CutsceneWatch: hub talk check, " + path + ": game mode " + std::to_string(eb.CurrentGameMode()) + "; no full conversation; " +
            t.text + " -> " + (yes ? "a hub scene (" : "not a hub scene (") + why + ")");
    }
    return yes;
}

bool CutsceneWatch::TalkRunsLine(UObject* op, const std::string& root) {
    EngineBridge& eb = EngineBridge::Get();
    if (!op) return false;
    UObject* wi = eb.WorldInfo();
    UObject* mgr = (wi && eb.IsA(wi, "BioWorldInfo")) ? Field<UObject*>(wi, BioWorldInfo_ConversationManager) : nullptr;
    if (!mgr) return false;
    UObject* seq = Field<UObject*>(op, SeqObj_ParentSequence);
    auto& active = Field<TArray<UObject*>>(mgr, ConvManager_ActiveConversations);
    for (int i = 0; active.Data && i < active.Count && i < 16; ++i) {
        UObject* ctrl = active.Data[i];
        if (!ctrl || !eb.IsLiveObject(ctrl)) continue;
        if (Field<uint32_t>(ctrl, ConvController_Flags358) & ConvController_bConversationEnded) continue;
        if (seq && Field<UObject*>(ctrl, ConvController_EvtSysSeq) == seq) return true;
        UObject* conv = Field<UObject*>(ctrl, ConvController_ConvData);
        if (!conv || !eb.IsLiveObject(conv)) continue;
        const std::string cp = eb.FullPath(conv, 12);
        const std::string top = cp.substr(0, cp.find('.'));
        if (top.size() == root.size() &&
            std::equal(top.begin(), top.end(), root.begin(), [](char a, char b) { return std::tolower(static_cast<unsigned char>(a)) == std::tolower(static_cast<unsigned char>(b)); }))
            return true;
    }
    return false;
}

// The conversations the game runs now (ambient ones too) and which of them this line belongs to: its sequence is the
// conversation's Node_Data_Sequence, or the conversation's package is the line's.
CutsceneWatch::TalkInfo CutsceneWatch::AmbientTalkInputs(UObject* op, const std::string& root) {
    EngineBridge& eb = EngineBridge::Get();
    TalkInfo t;
    UObject* wi = eb.WorldInfo();
    UObject* mgr = (wi && eb.IsA(wi, "BioWorldInfo")) ? Field<UObject*>(wi, BioWorldInfo_ConversationManager) : nullptr;
    if (!mgr) { t.text = "no conversation manager"; return t; }
    APawn* me = eb.PlayerPawn();
    UObject* seq = Field<UObject*>(op, SeqObj_ParentSequence);
    auto who = [&](UObject* a) -> std::string {
        if (!a) return "None";
        if (!eb.IsLiveObject(a)) return "a dead object";
        if (a == me) return "our Shepard";
        const std::string tag = eb.IsA(a, "Actor") ? eb.FNameToString(eb.TagOf(static_cast<AActor*>(a))) : std::string();
        return eb.NameWithNumber(a) + (tag.empty() || tag == "None" ? "" : " (" + tag + ")");
    };
    auto& active = Field<TArray<UObject*>>(mgr, ConvManager_ActiveConversations);
    std::string list;
    int n = 0;
    for (int i = 0; active.Data && i < active.Count && i < 16; ++i) {
        UObject* ctrl = active.Data[i];
        if (!ctrl || !eb.IsLiveObject(ctrl)) continue;
        ++n;
        const uint32_t f = Field<uint32_t>(ctrl, ConvController_Flags358);
        UObject* conv = Field<UObject*>(ctrl, ConvController_ConvData);
        const std::string convPath = conv && eb.IsLiveObject(conv) ? eb.FullPath(conv, 12) : std::string("?");
        const bool bySeq = seq && Field<UObject*>(ctrl, ConvController_EvtSysSeq) == seq;
        const bool byName = !root.empty() && convPath.substr(0, convPath.find('.')) == root;
        UObject* owner = Field<UObject*>(ctrl, ConvController_Owner);
        UObject* speaker = Field<UObject*>(ctrl, ConvController_Speaker);
        UObject* listener = Field<UObject*>(ctrl, ConvController_Listener);
        UObject* prev = Field<UObject*>(ctrl, ConvController_PrevSpeaker);
        UObject* player = Field<UObject*>(ctrl, ConvController_Player);
        const bool ownerOk = owner && eb.IsLiveObject(owner) && eb.IsA(owner, "Actor");
        const float units = (me && ownerOk) ? (eb.Location(static_cast<AActor*>(owner)) - eb.Location(me)).Size() : -1.0f;
        const bool mine = bySeq || byName;
        if (mine) {
            t.matched = true;
            // v0.18.34 (WORKLIST_2026-10-31 H6: the Citadel news announcer, 5908 units away, made a host hub scene): an ambient
            // line's listener is the player by default, so being its listener counts only near the line's owner
            const bool spoke = me && (speaker == me || prev == me);
            const bool heard = me && listener == me && units >= 0.0f && units <= kAmbientListenerUnits;
            if (spoke || heard) t.ours = true;
            if (spoke) t.spoke = true;
            else if (heard && (f & ConvController_bCurrentlyAmbient)) t.heardAmbient = true;
            t.ownerUnits = units;
            if (ownerOk) {
                const std::string tag = eb.FNameToString(eb.TagOf(static_cast<AActor*>(owner)));
                t.owner = tag.empty() || tag == "None" ? eb.NameWithNumber(owner) : tag;
            }
        }
        const std::string dist = units < 0 ? std::string() : " (" + std::to_string(static_cast<int>(units)) + " units)";
        if (list.size() < 900)
            list += (list.empty() ? "" : "; ") + convPath + ((f & ConvController_bCurrentlyAmbient) ? " ambient" : " full") +
                    ((f & ConvController_bConversationEnded) ? ", ended" : "") + ((f & ConvController_bKismetInitiated) ? ", by Kismet" : ", not by Kismet") +
                    (mine ? (bySeq ? ", runs this line" : ", this line's package") : "") + ", owner " + who(owner) + dist + ", speaker " + who(speaker) +
                    ", listener " + who(listener) + ", previous " + who(prev) + ", player " + who(player);
    }
    t.text = std::to_string(n) + " conversation(s) running" + (list.empty() ? std::string() : ": " + list);
    if (n && !t.matched) t.text += "; none runs this line";
    return t;
}

// The game's own use goes through the exec input (never ProcessEvent): the Use key's press is polled, and the game's
// selection is what it uses.
void CutsceneWatch::HostUseKeyTick(double) {
    const CoopSettings& c = GameState::Get().Settings();
    const bool down = Gamepad::KeyDown(LootSync::UseKey()) || PadCombo::Single(c.padUse.load());
    const bool pressed = down && !m_hostUseWasDown;
    m_hostUseWasDown = down;
    if (!pressed) return;
    EngineBridge& eb = EngineBridge::Get();
    UObject* pc = eb.PC();
    UObject* sel = (pc && eb.IsA(pc, "BioPlayerController")) ? Field<UObject*>(pc, BioPC_PlayerSelection) : nullptr;
    UObject* target = sel ? Field<UObject*>(sel, PlayerSelection_CurrentTarget) : nullptr;
    if (target && !eb.IsPendingKill(target)) NoteHostUse(target);
}

void CutsceneWatch::NoteHostUse(UObject* target) {
    if (!NetManager::Get().IsHost() || !target) return;
    EngineBridge& eb = EngineBridge::Get();
    m_hostUseMs = EngineBridge::NowMs();
    const std::string tag = eb.IsA(target, "Actor") ? eb.FNameToString(eb.TagOf(static_cast<AActor*>(target))) : std::string();
    m_hostUseWhat = eb.NameWithNumber(target) + (tag.empty() || tag == "None" ? "" : " (" + tag + ")");
    if (m_talkLogs < 40 && InHub()) { ++m_talkLogs; Log("CutsceneWatch: our Shepard used " + m_hostUseWhat + " (kept 5 s for the hub talk check)"); }
}

bool CutsceneWatch::LocalSceneRunning() {
    EngineBridge& eb = EngineBridge::Get();
    if (WorldSync::Get().LocalConversationRunning()) return true;
    UObject* pc = eb.PC();
    if (!pc) return false;
    if (Field<uint32_t>(pc, PC_Flags77C) & PC_bCinematicMode) return true;
    UObject* vt = Field<UObject*>(pc, PC_ViewTarget);
    if (!vt || vt == pc || vt == eb.PlayerPawn()) return false;
    // v0.18.108 (WORKLIST_2026-11-10 S4, 9 Nov 21:16:05-21:17:03 in the Docks holding area: the host and Player 2 hid each
    // other's bodies for 58 s with no scene running): after BioD_CitHub_001ProCit's SFXSeqAct_ToggleCombatPawn swapped
    // Shepard's pawn, the view target was still a Shepard pawn other than ours. A Shepard pawn as the view target is no
    // scene; a cutscene's camera is a camera actor (or the scene's other actors).
    if (eb.IsA(vt, "SFXPawn_Player")) {
        static UObject* s_last = nullptr;
        static int s_logs = 0;
        if (vt != s_last && s_logs < 10) {
            s_last = vt; ++s_logs;
            Log("CutsceneWatch: the view target is " + eb.NameWithNumber(vt) + ", a Shepard pawn that isn't ours (a pawn swap): no scene");
        }
        return false;
    }
    return true;
}

bool CutsceneWatch::SendOpPacket(const KismetOpStartPacket& p, UObject* op) {
    NetManager& net = NetManager::Get();
    if (!InHub()) { net.Broadcast(CH_WORLD, p, true); return true; }
    const uint8_t to = HubRecipients(op);
    for (uint8_t s = 1; s < kMaxPlayers; ++s)
        if (to & (1u << s)) net.SendToSlot(s, CH_WORLD, p, true);
    return to != 0;
}

// The client slots that watch the host's hub scene: near the host's Shepard when it starts, or playing a squadmate the
// scene uses (its real stunt actor plays the scene, so that player's copy hides everywhere). The first op of a scene
// starts it and tells every client; later ops of the same scene go to the same players (and to anyone whose squadmate
// they add).
uint8_t CutsceneWatch::HubRecipients(UObject* op) {
    EngineBridge& eb = EngineBridge::Get();
    NetManager& net = NetManager::Get();
    SquadManager& sm = SquadManager::Get();
    // v0.18.4 (WORKLIST_2026-10-20d S4.1, the Citadel's news announcer every 11 s hid every body for 4 s): an ambient
    // conversation (an "Amb..." sequence, an ambient op class) is never a hub scene; each game plays its own.
    {
        std::string path = eb.FullPath(op, 12), cls = eb.Name(eb.ClassOf(op));
        for (auto& c : path) c = static_cast<char>(tolower(static_cast<unsigned char>(c)));
        for (auto& c : cls) c = static_cast<char>(tolower(static_cast<unsigned char>(c)));
        if (path.find(".amb") != std::string::npos || path.find("_amb") != std::string::npos || cls.find("ambient") != std::string::npos) {
            static int s_logs = 0;
            if (s_logs++ < 10) Log("CutsceneWatch: " + eb.FullPath(op, 12) + " is ambient: not a hub scene, not sent");
            return 0;
        }
        // v0.18.106 (WORKLIST_2026-11-10 S5, 9 Nov 21:19:34-21:19:56: the host's drink at the Flux bar pulled both clients
        // into watching it, twice): the bar's Drinking and the dance floor's Dancing sequences (BioD_CitHub_WardsFlux
        // Main_Sequence.Drinking / .Dancing) are each player's own (user decision X2, 4 Nov: never routed through the host);
        // the host's drink or dance is its own scene, not one its clients watch.
        if (path.find("wardsflux") != std::string::npos &&
            (path.find("main_sequence.drinking.") != std::string::npos || path.find("main_sequence.dancing.") != std::string::npos)) {
            static int s_fluxLogs = 0;
            if (s_fluxLogs++ < 10) Log("CutsceneWatch: " + eb.FullPath(op, 12) + " is the host's own Flux drink or dance: not a hub scene, not sent");
            return 0;
        }
    }
    // The actors the op names: object variables, and a matinee's group actors.
    std::vector<UObject*> actors;
    UClass* objVar = eb.FindClass("SeqVar_Object");
    auto& links = Field<TArray<uint8_t>>(op, SeqOp_VariableLinks);
    for (int l = 0; objVar && links.Data && l < std::min(links.Count, 24); ++l) {
        auto& vars = Field<TArray<UObject*>>(links.Data + static_cast<size_t>(l) * SeqVarLink_Stride, SeqVarLink_LinkedVariables);
        for (int v = 0; vars.Data && v < std::min(vars.Count, 8); ++v) {
            UObject* var = vars.Data[v];
            if (!var || !eb.IsA(var, objVar) || eb.IsA(var, "SeqVar_Player")) continue;
            UObject* a = Field<UObject*>(var, SeqVarObject_ObjValue);
            if (a && !eb.IsPendingKill(a) && eb.IsA(a, "Actor")) actors.push_back(a);
        }
    }
    if (eb.IsA(op, "SeqAct_Interp")) {
        auto& groups = Field<TArray<UObject*>>(op, Interp_GroupInst);
        for (int i = 0; groups.Data && i < std::min(groups.Count, 48); ++i) {
            UObject* gi = groups.Data[i];
            if (!gi || !IsValidReadPtr(gi, InterpGroupInst_GroupActor + 8)) continue;
            UObject* a = Field<UObject*>(gi, InterpGroupInst_GroupActor);
            if (a && !eb.IsPendingKill(a) && eb.IsA(a, "Actor")) actors.push_back(a);
        }
    }
    uint8_t involved = 0;
    std::string speaker;
    for (UObject* a : actors) {
        if (a == eb.PlayerPawn()) continue;
        const std::string tag = eb.FNameToString(eb.TagOf(static_cast<AActor*>(a)));
        const SquadmateID id = SquadmateFromActorTag(tag);
        if (id != SquadmateID::None) {
            for (uint8_t s = 1; s < kMaxPlayers; ++s) if (net.IsSlotReady(s) && sm.ClaimOf(s) == id) involved |= static_cast<uint8_t>(1u << s);
            if (speaker.empty() && GetSquadmateInfo(id)) speaker = GetSquadmateInfo(id)->name;
        } else if (speaker.empty() && (eb.IsA(a, "Pawn") || eb.IsA(a, "SFXStuntActor"))) {
            speaker = tag.empty() || tag == "None" ? eb.NameWithNumber(a) : tag;
            // v0.21.44 (002036: the banner read "The host is talking to global_joker."): the Normandy crew's global_<name> tags
            if (speaker.size() > 7 && speaker.compare(0, 7, "global_") == 0) {
                speaker = speaker.substr(7);
                speaker[0] = static_cast<char>(std::toupper(static_cast<unsigned char>(speaker[0])));
            }
        }
    }
    const std::string talkRoot = eb.IsA(op, "SeqAct_Interp") ? TalkRoot(eb.FullPath(op, 12)) : std::string();   // v0.18.31 (D1)
    // v0.21.44 (me3-qa 002036: after the client's Tuchanka landing the host played Joker's radio, then the war-room talk with
    // Victus, and the client stayed on a banner by the galaxy map): a conversation's matinee is named by its conversation package
    // (norkro_mission2_trouble_m_d...), not the briefing level, and the war room's own matinees are BioA_Nor_204WarRoom. Within
    // 3 min of a landing the host ran, a scene is the mission's start (user decision X1, 4 Nov: every player watches); and a
    // briefing op joining a running scene pulls in whoever only had its banner.
    const double landedMs = GalaxyHelm::Get().LandedMs();
    const bool briefing = IsBriefingLevel(eb.FullPath(op, 12)) || (landedMs > 0 && EngineBridge::NowMs() - landedMs < 180000.0);
    uint8_t readyMask = 0;
    for (uint8_t s = 1; s < kMaxPlayers; ++s) if (net.IsSlotReady(s)) readyMask |= static_cast<uint8_t>(1u << s);
    if (briefing) involved |= readyMask;
    auto noteTalk = [&]() {
        if (talkRoot.empty()) return;
        if (m_hostHub.talkRoot.empty()) m_hostHub.talkRoot = talkRoot;
        if (m_hostHub.talkOps.size() < 16 && std::find(m_hostHub.talkOps.begin(), m_hostHub.talkOps.end(), op) == m_hostHub.talkOps.end())
            m_hostHub.talkOps.push_back(op);
    };
    if (m_hostHub.active) {                         // the same scene: add players whose squadmate this op brings in
        noteTalk();
        const uint8_t added = static_cast<uint8_t>(involved & ~m_hostHub.watchers);
        if (added) {
            m_hostHub.watchers |= added;
            m_hostHub.involved |= added;
            m_hostHub.mask |= added;
            for (uint8_t s = 1; s < kMaxPlayers; ++s) {
                if (!net.IsSlotReady(s)) continue;
                HubScenePacket h{};
                h.active = 1;
                h.watching = (m_hostHub.watchers & (1u << s)) ? 1 : 0;
                h.watcherMask = m_hostHub.mask;
                CopyToField(h.speaker, m_hostHub.speaker);
                net.SendToSlot(s, CH_WORLD, h, true);
            }
            Log(briefing ? "CutsceneWatch: the host's hub scene is a mission start or briefing now (X1); every player watches"
                         : "CutsceneWatch: the host's hub scene now also uses a squadmate a player plays; that player watches too");
        }
        return m_hostHub.watchers;
    }
    // A new scene: who is near the host's Shepard?
    uint8_t nearMask = 0;
    std::string who;
    APawn* me = eb.PlayerPawn();
    for (uint8_t s = 1; s < kMaxPlayers; ++s) {
        if (!net.IsSlotReady(s)) continue;
        TransformSample t;
        float d = -1.0f;
        if (me && sm.RemoteSample(s, t)) d = (FVector(t.pos[0], t.pos[1], t.pos[2]) - eb.Location(me)).Size();
        const bool isNear = briefing || (d >= 0.0f && d <= kHubWatchUnits);
        if (isNear) nearMask |= static_cast<uint8_t>(1u << s);
        char part[96];
        snprintf(part, sizeof(part), "%s %s (%s)", sm.PlayerName(s).c_str(),
                 briefing ? "watches: a mission start or briefing" : (involved & (1u << s)) ? "watches: its squadmate is in it" : isNear ? "watches" : "banner",
                 d < 0 ? "no position" : (std::to_string(static_cast<int>(d)) + " units").c_str());
        who += (who.empty() ? "" : ", ") + std::string(part);
    }
    // The player whose hub use the host just accepted watches what it starts.
    const uint8_t pending = EngineBridge::NowMs() - m_pendingWatchersMs < 8000.0 ? m_pendingWatchers : 0;
    m_pendingWatchers = 0;
    m_hostHub = HostHub{};
    m_hostHub.active = true;
    m_hostHub.watchers = static_cast<uint8_t>(nearMask | involved | pending);
    m_hostHub.mask = static_cast<uint8_t>(m_hostHub.watchers | 1u);   // the host is in it too
    // v0.18.34 (WORKLIST_2026-10-31 H6, 30 Oct: "co-op players disappeared for the duration of the talk, even though it was not a
    // cutscene for the host"): a talk's line with no full conversation and no cinematic is an ambient exchange; watchers still
    // play it, but only the bodies whose squadmate is in it hide (theirs is the real actor on stage); nobody else's
    m_hostHub.involved = involved;
    m_hostHub.ambient = !talkRoot.empty() && !LocalSceneRunning();
    if (m_hostHub.ambient) m_hostHub.mask = involved;
    // v0.18.31 (D1): an ambient talk's line names no speaker actor; the conversation's owner does (Traynor = nor_comm)
    if (speaker.empty() && !talkRoot.empty()) speaker = AmbientTalkInputs(op, talkRoot).owner;
    m_hostHub.speaker = speaker;
    m_hostHub.startMs = EngineBridge::NowMs();
    noteTalk();
    for (uint8_t s = 1; s < kMaxPlayers; ++s) {
        if (!net.IsSlotReady(s)) continue;
        HubScenePacket h{};
        h.active = 1;
        h.watching = (m_hostHub.watchers & (1u << s)) ? 1 : 0;
        h.watcherMask = m_hostHub.mask;
        CopyToField(h.speaker, speaker);
        net.SendToSlot(s, CH_WORLD, h, true);
    }
    Log("CutsceneWatch: host hub scene started (" + std::string(eb.Name(eb.ClassOf(op))) + " " + eb.FullPath(op, 12) + "; speaker " +
        (speaker.empty() ? std::string("?") : speaker) + (m_hostHub.ambient ? "; ambient: bodies stay shown" : "") + "): " +
        (who.empty() ? std::string("no clients") : who));
    return m_hostHub.watchers;
}

// The scene is over once our game has been out of its conversation and cutscene for 4 s (v0.18.22b; 1.5 s before) (and it ran at least 4 s,
// as a conversation op takes a moment to start).
void CutsceneWatch::HostHubSceneTick(double now) {
    if (!m_hostHub.active) return;
    if (LocalSceneRunning() && m_hostHub.ambient) {   // v0.18.34 (H6): it became a real conversation or cutscene: bodies hide now
        m_hostHub.ambient = false;
        m_hostHub.mask = static_cast<uint8_t>(m_hostHub.watchers | 1u);
        NetManager& n = NetManager::Get();
        for (uint8_t s = 1; s < kMaxPlayers; ++s) {
            if (!n.IsSlotReady(s)) continue;
            HubScenePacket h{};
            h.active = 1;
            h.watching = (m_hostHub.watchers & (1u << s)) ? 1 : 0;
            h.watcherMask = m_hostHub.mask;
            CopyToField(h.speaker, m_hostHub.speaker);
            n.SendToSlot(s, CH_WORLD, h, true);
        }
        Log("CutsceneWatch: the host's ambient hub talk became a conversation or cutscene; the watchers' bodies hide now");
    }
    if (LocalSceneRunning()) { m_hostHub.quietSinceMs = 0; return; }
    for (UObject* t : m_hostHub.talkOps)            // v0.18.31 (D1): an ambient talk's line still playing keeps it going
        if (t && EngineBridge::Get().IsLiveObject(t) && (Field<uint32_t>(t, Interp_Flags) & Interp_bIsPlaying)) { m_hostHub.quietSinceMs = 0; return; }
    if (m_hostHub.quietSinceMs <= 0) { m_hostHub.quietSinceMs = now; return; }
    // v0.18.22b (WORKLIST_2026-10-27 S9.2: the host's talk with Traynor counted as a hub scene only for its first matinee,
    // nor_comm_relationship1 ... SeqAct_Interp_551, 4 s; a talk's next matinee or its conversation can follow a gap):
    // 4 s quiet (was 1.5 s) before the scene is over
    if (now - m_hostHub.startMs < 4000.0 || now - m_hostHub.quietSinceMs < 4000.0) return;
    NetManager& net = NetManager::Get();
    HubScenePacket h{};
    h.active = 0;
    h.watcherMask = m_hostHub.mask;
    CopyToField(h.speaker, m_hostHub.speaker);
    for (uint8_t s = 1; s < kMaxPlayers; ++s) if (net.IsSlotReady(s)) { h.watching = (m_hostHub.watchers & (1u << s)) ? 1 : 0; net.SendToSlot(s, CH_WORLD, h, true); }
    Log("CutsceneWatch: host hub scene ended after " + std::to_string(static_cast<int>((now - m_hostHub.startMs) / 1000.0)) + " s; told the clients");
    m_hostHub = HostHub{};
}

void CutsceneWatch::HandleHubScene(const HubScenePacket& p) {
    EngineBridge& eb = EngineBridge::Get();
    const std::string speaker = SafeString(p.speaker);
    if (p.active) {
        const bool fresh = !m_hubScene.active;
        m_hubScene.active = true;
        m_hubScene.watching = p.watching != 0 && !GalaxyHelm::Get().WePilot();   // v0.21.16 (crash 1): a pilot keeps flying
        m_hubScene.mask = p.watcherMask;
        m_hubScene.speaker = speaker;
        // A watching client's conversation moves its Shepard to the stage: where it stood goes back after the scene.
        if (m_hubScene.watching && !m_savedValid && !m_restorePending) {
            if (APawn* me = eb.PlayerPawn()) { m_savedLoc = eb.Location(me); m_savedRot = eb.Rotation(me); m_savedValid = true; m_savedEpoch = eb.WorldEpoch(); m_savedIntoScene = m_loadedIntoScene; }
        }
        if (fresh || m_hubScene.watching)
            Log(std::string("CutsceneWatch: the host's hub scene") + (speaker.empty() ? "" : " with " + speaker) + ": " +
                (m_hubScene.watching ? "we watch it (our position is kept for after)" : "we keep walking (banner)"));
        return;
    }
    if (m_hubScene.watching && m_savedValid) { m_restorePending = true; m_restoreDeadlineMs = EngineBridge::NowMs() + 15000.0; }
    if (m_hubScene.active) Log("CutsceneWatch: the host's hub scene ended");
    m_hubScene = ClientHub{};
}

// Back where we stood once our own copy of the scene is over (or 15 s after the host's ended).
void CutsceneWatch::FaceSpeakerTick(double now) {
    EngineBridge& eb = EngineBridge::Get();
    const bool live = m_faceActor && m_faceEpoch == eb.WorldEpoch() && eb.IsLiveObject(m_faceActor) && !eb.IsPendingKill(m_faceActor);
    const bool want = m_hubScene.watching && !m_hubScene.speaker.empty() && !WorldSync::Get().LocalConversationRunning();
    if (!want) {
        if (m_faceTurned && live) {
            Parms::SetRotation r{ { 0, m_faceSavedYaw, 0 }, 0 };
            eb.Call(m_faceActor, "SetRotation", "Actor", &r);
            Log("CutsceneWatch: " + m_faceSpeaker + " faces its own way again after the host's hub scene");
        }
        m_faceActor = nullptr; m_faceTurned = false; m_faceSpeaker.clear(); m_faceLookupMs = 0;
        return;
    }
    if (!live) {
        if (m_faceTurned) { m_faceTurned = false; m_faceActor = nullptr; }
        if (now < m_faceLookupMs) return;
        m_faceLookupMs = now + 2000.0;               // a GObjects scan: at most every 2 s, until found
        auto lower = [](std::string t) { for (char& c : t) c = static_cast<char>(tolower(static_cast<unsigned char>(c))); return t; };
        const std::string want = lower(m_hubScene.speaker);
        TArray<UObject*>* objs = eb.GObjects();
        UClass* stunt = eb.FindClass("SFXStuntActor");
        m_faceActor = nullptr;
        for (int32_t i = 0; stunt && objs && objs->Data && i < objs->Count; ++i) {
            UObject* o = objs->Data[i];
            if (!o || eb.IsPendingKill(o) || !eb.IsA(o, stunt)) continue;
            if (Field<UObject*>(o, Actor_WorldInfo) != eb.WorldInfo()) continue;
            if (lower(eb.FNameToString(eb.TagOf(static_cast<AActor*>(o)))) != want) continue;
            m_faceActor = o;
            break;
        }
        if (!m_faceActor) return;                    // the speaker is no stunt actor here (a name, not a tag, or not loaded)
        m_faceEpoch = eb.WorldEpoch();
        m_faceSpeaker = m_hubScene.speaker;
    }
    if (LocalSceneRunning()) return;                 // a matinee here moves it: not while that plays
    FVector host;
    if (AActor* body = WalkBodies::Get().BodyActor(0); body && eb.IsLiveObject(body)) host = eb.Location(body);
    else {
        TransformSample hs;
        if (!SquadManager::Get().RemoteSample(0, hs)) return;
        host = FVector(hs.pos[0], hs.pos[1], hs.pos[2]);
    }
    const FVector& at = Field<FVector>(m_faceActor, Actor_Location);
    const float dx = host.X - at.X, dy = host.Y - at.Y;
    if (dx * dx + dy * dy < 25.0f * 25.0f || dx * dx + dy * dy > 1500.0f * 1500.0f) return;   // on top of it, or not in the talk
    const int32_t yaw = static_cast<int32_t>(std::lround(std::atan2(dy, dx) * (65536.0 / 6.283185307179586))) & 0xFFFF;
    const int32_t cur = Field<FRotator>(m_faceActor, Actor_Rotation).Yaw;
    int32_t diff = (yaw - cur) & 0xFFFF;
    if (diff > 32768) diff = 65536 - diff;
    if (diff < 182) return;                          // within 1 degree
    if (!m_faceTurned) { m_faceSavedYaw = cur; m_faceTurned = true; }
    Parms::SetRotation r{ { 0, yaw, 0 }, 0 };
    eb.Call(m_faceActor, "SetRotation", "Actor", &r);
    char line[220];
    snprintf(line, sizeof(line), "CutsceneWatch: %s turned to face the host's Shepard (yaw %d -> %d, %.0f deg; the host's conversation turns it there)",
             m_faceSpeaker.c_str(), cur, yaw, yaw * 360.0 / 65536.0);
    if (diff > 1820) Log(line);                      // the first turn and big changes; not every small follow
}

void CutsceneWatch::ClientHubTick(double now) {
    FaceSpeakerTick(now);
    if (!m_restorePending) return;
    if (LocalSceneRunning() && now < m_restoreDeadlineMs) return;
    m_restorePending = false;
    if (!m_savedValid) return;
    m_savedValid = false;
    EngineBridge& eb = EngineBridge::Get();
    APawn* me = eb.PlayerPawn();
    if (!me) return;
    // v0.18.15 (WORKLIST_2026-10-25 L7: after the Citadel arrival's Liara scene Player 2 was put back 170824 units away, in the
    // docked Normandy's part of the hub, where it had stood after the travel): a spot from another world, or far from the
    // host, isn't "where we stood"; then the client goes next to the host's Shepard
    FVector to = m_savedLoc;
    int32_t yaw = m_savedRot.Yaw;
    const char* where = "back where we stood before the host's hub scene";
    bool beside = false;                             // v0.21.230 (E4507-1)
    TransformSample hs;
    if (SquadManager::Get().RemoteSample(0, hs)) {
        const FVector host(hs.pos[0], hs.pos[1], hs.pos[2]);
        if (m_savedIntoScene || m_savedEpoch != eb.WorldEpoch() || (m_savedLoc - host).Size() > kBackMaxFromHostUnits) {
            to = host;
            beside = true;
            yaw = hs.yaw;
            where = m_savedIntoScene ? "next to the host's Shepard after its hub scene (we had loaded in during it)"
                                     : "next to the host's Shepard after its hub scene (where we stood was another area or far from the host)";
        }
    }
    const FVector was = eb.Location(me);
    std::string how;
    if (beside) SquadManager::PutBeside(me, to, yaw, how);
    else {
        Parms::SetLocation loc{ { to.X, to.Y, to.Z }, 0, 0 };
        eb.Call(me, "SetLocation", "Actor", &loc);
        how = loc.ReturnValue ? "OK" : "SetLocation refused";
    }
    Parms::SetRotation r{ { 0, yaw, 0 }, 0 };
    eb.Call(me, "SetRotation", "Actor", &r);
    const float moved = (eb.Location(me) - was).Size();
    char line[400];
    snprintf(line, sizeof(line), "CutsceneWatch: %s (moved %.0f units): %s", where, moved, how.c_str());
    Log(line);
}

// v0.21.2 (DECISIONS 2683d765, "the host's airlock/decontamination-door use pulls every far-away player through with the host,
// like mission starts and briefings"; 9 Nov 20:56, L3: clients far from the host were locked out): once the host's airlock or
// decontamination ops have stopped coming for 3 s and no scene runs here, a client farther than kPullUnits from the host's
// Shepard is put next to it (where the host came out). One pull per 20 s; the arm lapses after 60 s.
// v0.21.3 (QA 001331: the airlock's talk ran into more scenes and the arm lapsed silently): the 60 s count only while no scene
// runs here (the check comes 3 s after the last scene), at most 10 min in all, and a lapse is logged.
void CutsceneWatch::ClientPullTick(double now) {
    if (m_pullArmMs <= 0) return;
    const bool scene = LocalSceneRunning();
    if (scene) m_pullSceneMs = now;
    const double quietSince = std::max(m_pullArmMs, m_pullSceneMs);
    if ((!scene && now - quietSince > 60000.0) || now - m_pullArmMs > 600000.0) {
        Log(std::string("CutsceneWatch: airlock pull: the arm lapsed with no pull (") + (scene ? "a scene ran for 10 min" : "60 s with no scene") + "; " + m_pullPath + ")");
        m_pullArmMs = 0;
        return;
    }
    if (scene || now - quietSince < 3000.0 || now - m_pullDoneMs < 20000.0) return;
    m_pullArmMs = 0;
    EngineBridge& eb = EngineBridge::Get();
    APawn* me = eb.PlayerPawn();
    TransformSample hs;
    if (!me || !SquadManager::Get().RemoteSample(0, hs)) { Log("CutsceneWatch: airlock pull: no body or no host position here"); return; }
    const FVector host(hs.pos[0], hs.pos[1], hs.pos[2]);
    const float d = (eb.Location(me) - host).Size();
    if (d <= kPullUnits) {
        Log("CutsceneWatch: airlock pull: we are " + std::to_string(static_cast<int>(d)) + " units from the host; we stay (" + m_pullPath + ")");
        return;
    }
    std::string how;
    const bool put = SquadManager::PutBeside(me, host, hs.yaw, how);   // v0.21.230 (E4507-1): was right behind it
    Parms::SetRotation r{ { 0, hs.yaw, 0 }, 0 };
    eb.Call(me, "SetRotation", "Actor", &r);
    m_pullDoneMs = now;
    char line[400];
    snprintf(line, sizeof(line), "CutsceneWatch: airlock pull: we were %.0f units from the host; put next to the host's Shepard: %s", d, how.c_str());
    Log(std::string(line) + " (" + m_pullPath + ")");
    if (put) GameState::Get().SetStatus("The host went through; you are pulled through with it.");
}

std::string CutsceneWatch::HubSceneBanner() const {
    if (!m_hubScene.active || m_hubScene.watching || !NetManager::Get().IsClient()) return std::string();
    return m_hubScene.speaker.empty() ? std::string("The host is in a conversation or cutscene.")
                                      : "The host is talking to " + m_hubScene.speaker + ".";
}

void CutsceneWatch::AddPendingWatcher(uint8_t slot) {
    if (slot == 0 || slot >= kMaxPlayers) return;
    m_pendingWatchers |= static_cast<uint8_t>(1u << slot);
    m_pendingWatchersMs = EngineBridge::NowMs();
}

bool CutsceneWatch::HubSceneWatchedHere() const {
    if (NetManager::Get().IsHost()) return m_hostHub.active;
    return m_hubScene.active && m_hubScene.watching;
}

uint8_t CutsceneWatch::HubSceneMask() const {
    if (NetManager::Get().IsHost()) return m_hostHub.active ? m_hostHub.mask : 0;
    return m_hubScene.active ? m_hubScene.mask : 0;
}


} // namespace ME3Coop
