// HubUses (v0.18.2, P6; WORKLIST_2026-10-19 "P6. Hub interactions for co-op players", user decisions 2026-10-19
// 17:45/17:51): a co-op player's uses on the Normandy and the Citadel hubs, part of KismetSync (its event list,
// Activate and ForceOutputs).
//
// v0.9.0's rule (5.5) kept every client use in a hub off except elevators, doors, lifts, ladders, stairs and stores.
// Now each Used event is sorted by what its Kismet chain can change (the chain is walked like the personal-screen
// check, into sequence references and remote events; a conversation it starts is read node by node):
//   group 1, local: nothing lasting (conversations with no plot transition, script or lasting node Kismet; sounds,
//            camera, matinees, UI, personal screens). It runs in the client's own game; a plot snapshot taken just
//            before is compared when it ends, anything the host didn't change is set back, and that use counts as
//            group 2 for the rest of the session.
//   group 2, story: plot transitions, items, credits, war assets, objectives, squad changes, saves, and any op class
//            not on the lists (unknown counts as story).
//   group 3, mission or travel: area transitions, the galaxy map, squad selection, map changes.
// Groups 2 and 3 are off in the client's game; a Use press on one is sent to the host (KismetUseRequest with
// kUseFlagHub). The host sorts it with its own data, needs its Shepard within ~15 m of the thing used, and asks the
// host player first (F7 accept, F8 decline, 30 s since v0.18.15); on accept it fires the use with its own Shepard, and the scene
// reaches nearby players (CutsceneWatch, P6.4). The client hears back through HubUseResult. A client never uses the
// stunt actor of the squadmate it plays (no self-talk). Setting hubUseMode: sorted (0, default), all off (1, the
// old rule), off (2). Game thread only.

#include "KismetSync.hpp"

#include <algorithm>
#include <cstdlib>
#include <cctype>
#include <cstdio>
#include <cstring>
#include <functional>
#include <unordered_map>

#include "Core/Log.hpp"
#include "Network/NetManager.hpp"
#include "Util/KeyNames.hpp"
#include "Util/Validation.hpp"
#include "CutsceneWatch.hpp"
#include "GalaxyHelm.hpp"
#include "GameState.hpp"
#include "Gamepad.hpp"
#include "PadCombos.hpp"
#include "LootSync.hpp"
#include "PlotSync.hpp"
#include "SoloMode.hpp"
#include "SquadManager.hpp"
#include "WalkBodies.hpp"
#include "WorldSync.hpp"

namespace ME3Coop {

using namespace Sdk;

namespace {
constexpr double kPromptMs = 30000.0;         // v0.18.15 (the user, 25 Oct): 30 s for the host (was 15)
constexpr double kClientWaitMs = kPromptMs + 5000.0;   // client: a request with no answer by then is over
constexpr double kAnswerShowMs = 5000.0;      // client: the host's answer stays on screen this long
constexpr int kSortPerTick = 24;
constexpr int kMaxSortLogs = 400;
constexpr double kGuardRefreshMs = 2000.0;

std::string LowerHub(std::string s) {
    for (char& c : s) c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
    return s;
}

// Op classes by what they do (class names from the LE3 SDK and lexdump; substrings of the op's class name, checked in
// this order: mission, then story, then local; anything else counts as story).
const char* kMissionOps[] = { "AreaTransition", "GalaxyMap", "PartySelection", "TeamSelect", "SelectHenchmen", "CommitMapChange",
                              "PrepareMapChange", "MultiLand", "OrbitalGame", "HarvesterLand", "SeqAct_EndGame", "MainMenu", "LoadMap",
                              "Travel", "Shuttle", "Docking" };
const char* kStoryOps[] = { "PMExecuteTransition", "AddToParty", "RemoveFromParty", "Award", "GiveWeapon", "GivePlotWeapon",
                            "GiveInventory", "GiveAmmo", "GiveMissionXP", "AutoLevelPlayer", "SetObjective", "EndObjective",
                            "SetTreasure", "SetWasInSquad", "SaveGame", "LinkToSaveBool", "ToggleSave", "KillPawn",
                            "ResurrectHenchman", "ResearchChoiceGUI", "ShowChoiceGUI", "ConsoleCommand", "SkillGame" };
const char* kLocalOps[] = {
    // flow, logic, conditions, reading state (Kismet variables are local; reading plot is fine)
    "SeqCond_", "SeqAct_Log", "Delay", "Gate", "Switch", "FinishSequence", "SeqAct_Timer", "PMCheckState", "PMCheckConditional",
    "IsActiveConversation", "CheckIfInVolume", "GetDistance", "GetLocationAndRotation", "GetProperty", "GetVelocity",
    "GetVectorComponents", "ObjectList", "GetNearestObject", "GetSquad", "GetMembersOfSquad", "GetHenchmenInSquad",
    "LookupHenchmenFromPlotManager", "CompareAliveSquadMembers", "GetTag", "GetMapName", "GetActorHealth", "GetCurrentGoal",
    "CastTo", "ConvertToString", "AddFloat", "AddInt", "SubtractFloat", "SubtractInt", "MultiplyFloat", "MultiplyInt",
    "DivideFloat", "DivideInt", "ScalarMathUnit", "SeqAct_SetBool", "SeqAct_SetFloat", "SeqAct_SetInt", "SeqAct_SetObject",
    "SeqAct_SetString", "SeqAct_SetVector", "SeqAct_SetName", "SetSequenceVariable", "CanAffordTreasure", "IsTreasureUnlocked",
    "GetTreasureImage", "CheckResourceBudget", "SeqAct_Trace", "IsPawnInCover", "IsSplinePilot",
    // voice, faces, barks (conversations are read separately)
    "StartAmbientConv", "FaceOnlyVO", "InterruptAmbientConversation", "EndCurrentConvNode", "FaceFX", "SetLookAtTarget",
    "ToggleGlobalLookAt", "SetGestureMode", "TalkObjSelect", "GenerateVocEvent", "SetPawnVocState", "PositionFSActors", "LookAtPOI",
    // what the scene looks and sounds like
    "SeqAct_Interp", "SeqAct_Toggle", "ToggleHidden", "PlaySound", "Wwise", "PlayMusicTrack", "SetMusicID", "SetSoundMode",
    "ApplySoundNode", "Camera", "SetDOFParams", "SetMotionBlurParams", "BlackScreen", "CinematicMode", "ToggleHUD", "ToggleInput",
    "ForceFeedback", "Particle", "SetMatInst", "SetMaterial", "SetMesh", "VisualEffect", "CrustEffect", "ClientEffect",
    "MovieTexture", "MovieBink", "PrimeMovie", "LoadingMovie", "DrawText", "LightEnv", "LinkLighting", "EnvironmentEffect",
    "StreamInTextures", "TextureStreaming", "ToggleBlinking", "AmbientPerformance", "WeaponVisibility", "ShowHint", "CancelHint",
    "CreateNotification", "DUI", "AutoHints", "TutorialTracking", "GarbageCollection", "FlushAsyncWork",
    // personal screens (their awards are handled by the award path)
    "ShowMessage", "StoreGUI", "CharacterRecordGUI", "WeaponSelection", "ShowOptionsGUI", "WaitForGFxMovieClose",
    "TerminalGUI",                    // Shepard's private terminal (emails, squad): view-mostly; the plot guard covers it
    // moving the crew's stunt actors, local streaming and doors (each game streams around its own player in hubs)
    "Teleport", "SetLocation", "AIMoveToActor", "AIAbortMoveToActor", "MoveToNode", "AttachToActor", "AttachToEvent",
    "ChangeCollision", "SetPhysics", "SetBlockRigidBody", "SetVelocity", "Ragdoll", "BioSeqAct_SetActive", "SeqAct_Destroy",
    "ActorFactory", "SetStreamingState", "LevelStreaming", "LevelVisibility", "WaitForLevelsVisible", "WaitForStreamingComplete",
    "WaitUntilLevelIsLive", "MakeLevelLive", "FreezeLevelStreaming", "WaitForPlayerSpawn", "SetDoorState", "SetDoorType",
    "SetTargetable", "SFXSeqAct_SetTag", "SetStringref", "SetWeapon", "SetAimTarget", "EnableAI", "ChangeBehaviour",
    "ActivateRemoteEvent" };   // followed into the remote events it fires

bool HasAny(const std::string& cls, const char* const* list, size_t n) {
    for (size_t i = 0; i < n; ++i) if (cls.find(list[i]) != std::string::npos) return true;
    return false;
}

// Per world: what each conversation can change (reading every node once is enough).
struct ConvVerdict { int group; std::string why; };
std::unordered_map<UObject*, ConvVerdict> g_convCache;
uint64_t g_convEpoch = 0;
} // namespace

// ---------------------------------------------------------------------------------------------------------------------
// Sorting
// ---------------------------------------------------------------------------------------------------------------------
int KismetSync::OpGroup(UObject* op, std::string& why, int depth) {
    EngineBridge& eb = EngineBridge::Get();
    const std::string cls = eb.Name(eb.ClassOf(op));
    if (cls.find("StartConversation") != std::string::npos) {
        if (depth == 0) m_chainTalks = true;
        UObject* conv = Field<UObject*>(op, StartAmbientConv_Conv);
        if (!conv || eb.IsPendingKill(conv)) { why = "conversation op " + cls + " with no conversation loaded here"; return 2; }
        return ConversationGroup(conv, why, depth);
    }
    if (HasAny(cls, kMissionOps, sizeof(kMissionOps) / sizeof(kMissionOps[0]))) { why = "starts a mission or travel (" + cls + ")"; return 3; }
    if (HasAny(cls, kStoryOps, sizeof(kStoryOps) / sizeof(kStoryOps[0]))) { why = cls; return 2; }
    if (HasAny(cls, kLocalOps, sizeof(kLocalOps) / sizeof(kLocalOps[0]))) return 1;
    if (eb.IsA(op, "SequenceEvent") || eb.IsA(op, "SequenceReference") || eb.IsA(op, "Sequence") || eb.IsA(op, "SequenceVariable"))
        return 1;                                     // structure: the walk goes through it
    why = "unknown op " + cls;
    return 2;
}

// The chain from an event (or a conversation node event): every op it reaches, into sequence references, nested
// sequences and the remote events it activates. The highest group wins; `why` names the first op of that group.
int KismetSync::ChainGroup(UObject* start, std::string& why, int depth) {
    EngineBridge& eb = EngineBridge::Get();
    UClass* seqRef = eb.FindClass("SequenceReference");
    UClass* seqCls = eb.FindClass("Sequence");
    UClass* activated = eb.FindClass("SeqEvent_SequenceActivated");
    UClass* remoteAct = eb.FindClass("SeqAct_ActivateRemoteEvent");
    UClass* remoteEvt = eb.FindClass("SeqEvent_RemoteEvent");
    std::vector<std::pair<UObject*, int>> todo{ { start, 0 } };
    std::vector<UObject*> seen;
    int group = 1;
    while (!todo.empty() && seen.size() < 240) {
        auto [op, d] = todo.back();
        todo.pop_back();
        if (!op || std::find(seen.begin(), seen.end(), op) != seen.end()) continue;
        seen.push_back(op);
        if (op != start) {
            std::string w;
            const int g = OpGroup(op, w, depth);
            if (g > group) { group = g; why = w; }
            if (group == 3) return 3;
        }
        if (d >= 12 || !IsValidReadPtr(op, SeqOp_OutputLinks + sizeof(TArray<uint8_t>))) continue;
        UObject* inner = nullptr;
        if (seqRef && eb.IsA(op, seqRef)) inner = Field<UObject*>(op, SeqRef_oSequenceReference);
        else if (op != start && seqCls && eb.IsA(op, seqCls)) inner = op;
        if (inner && activated && IsValidReadPtr(inner, Sequence_SequenceObjects + sizeof(TArray<UObject*>))) {
            auto& objs = Field<TArray<UObject*>>(inner, Sequence_SequenceObjects);
            for (int i = 0; objs.Data && i < std::min(objs.Count, 256); ++i)
                if (objs.Data[i] && eb.IsA(objs.Data[i], activated)) todo.emplace_back(objs.Data[i], d + 1);
        }
        if (remoteAct && remoteEvt && eb.IsA(op, remoteAct)) {     // the remote events it fires, wherever they are
            const FNameRaw name = Field<FNameRaw>(op, RemoteEventAct_EventName);
            for (const Entry& e : m_events) {
                if (!e.evt || !Alive(e) || !eb.IsA(e.evt, remoteEvt)) continue;
                const FNameRaw n = Field<FNameRaw>(e.evt, RemoteEvent_EventName);
                if (n.Index == name.Index && n.Number == name.Number) todo.emplace_back(e.evt, d + 1);
            }
        }
        auto& outs = Field<TArray<uint8_t>>(op, SeqOp_OutputLinks);
        for (int i = 0; outs.Data && i < std::min(outs.Count, 16); ++i) {
            auto& targets = Field<TArray<uint8_t>>(outs.Data + static_cast<size_t>(i) * SeqOutputLink_Stride, SeqOutputLink_Links);
            for (int k = 0; targets.Data && k < std::min(targets.Count, 16); ++k)
                todo.emplace_back(Field<UObject*>(targets.Data + static_cast<size_t>(k) * SeqOutputInputLink_Stride, SeqOutputInputLink_LinkedOp), d + 1);
        }
    }
    return group;
}

// A conversation is local when none of its nodes runs a plot transition or a script, and the Kismet on its nodes
// (BioSeqEvt_ConvNode events with its resref and the node's nExportID) changes nothing lasting.
int KismetSync::ConversationGroup(UObject* conv, std::string& why, int depth) {
    EngineBridge& eb = EngineBridge::Get();
    if (g_convEpoch != eb.WorldEpoch()) { g_convEpoch = eb.WorldEpoch(); g_convCache.clear(); }
    auto cached = g_convCache.find(conv);
    if (cached != g_convCache.end()) { why = cached->second.why; return cached->second.group; }
    const int32_t resref = Field<int32_t>(conv, Conversation_ResRefID);
    const std::string name = "conversation " + std::to_string(resref);
    auto verdict = [&](int g, const std::string& w) { g_convCache[conv] = { g, w }; why = w; return g; };
    auto& entries = Field<TArray<uint8_t>>(conv, Conversation_EntryList);
    auto& replies = Field<TArray<uint8_t>>(conv, Conversation_ReplyList);
    if (entries.Count < 0 || entries.Count > 4000 || replies.Count < 0 || replies.Count > 4000)
        return verdict(2, name + ": node lists unreadable");
    std::vector<int32_t> exports;
    auto readNode = [&](const uint8_t* node, const char* kind, int i, std::string& w) {
        const int32_t st = *reinterpret_cast<const int32_t*>(node + DialogNode_nStateTransition);
        const int32_t sc = *reinterpret_cast<const int32_t*>(node + DialogNode_nScriptIndex);
        const int32_t ex = *reinterpret_cast<const int32_t*>(node + DialogNode_nExportID);
        if (st < -1 || st > 10000000 || sc < -1 || sc > 100000) { w = name + ": " + kind + " node " + std::to_string(i) + " unreadable"; return 2; }
        if (st >= 0) { w = name + ": plot transition " + std::to_string(st) + " on " + kind + " node " + std::to_string(i); return 2; }
        if (sc >= 0) { w = name + ": script " + std::to_string(sc) + " on " + kind + " node " + std::to_string(i); return 2; }
        if (ex >= 0 && exports.size() < 256) exports.push_back(ex);
        return 1;
    };
    std::string w;
    for (int i = 0; entries.Data && i < entries.Count; ++i)
        if (readNode(entries.Data + static_cast<size_t>(i) * EntryNode_Stride, "entry", i, w) > 1) return verdict(2, w);
    for (int i = 0; replies.Data && i < replies.Count; ++i)
        if (readNode(replies.Data + static_cast<size_t>(i) * ReplyNode_Stride, "reply", i, w) > 1) return verdict(2, w);
    // Kismet on the nodes.
    int nodeEvents = 0;
    UClass* convNode = eb.FindClass("BioSeqEvt_ConvNode");
    if (convNode && !exports.empty() && depth < 3) {
        for (const Entry& e : m_events) {
            if (!e.evt || !Alive(e) || !eb.IsA(e.evt, convNode) || Field<int32_t>(e.evt, ConvNodeEvt_ConvResRefID) != resref) continue;
            const int32_t node = Field<int32_t>(e.evt, ConvNodeEvt_NodeID);
            if (std::find(exports.begin(), exports.end(), node) == exports.end()) continue;
            ++nodeEvents;
            std::string nw;
            if (ChainGroup(e.evt, nw, depth + 1) > 1) return verdict(2, name + ": Kismet on node " + std::to_string(node) + " (" + nw + ")");
        }
    }
    char line[160];
    snprintf(line, sizeof(line), "%s: no plot, script or lasting node Kismet (%d entries, %d replies, %d node events)", name.c_str(),
             entries.Data ? entries.Count : 0, replies.Data ? replies.Count : 0, nodeEvents);
    return verdict(1, line);
}

int KismetSync::HubGroupOf(UObject* evt, std::string& why, std::string& what, UObject* orig) {
    EngineBridge& eb = EngineBridge::Get();
    why.clear();
    m_chainTalks = false;
    const int group = ChainGroup(evt, why, 0);
    // What the use is, for the prompt: "talk to <who>" when the chain starts a conversation, else "use <thing>".
    const bool talks = m_chainTalks;
    // No actor (a template event): the name of its sequence ("Joker", "Comm_Officer").
    UObject* parent = Field<UObject*>(evt, SeqObj_ParentSequence);
    std::string name = parent ? eb.Name(parent) : "something";
    if (!orig) orig = Field<UObject*>(evt, SeqEvent_Originator);
    if (orig && !eb.IsPendingKill(orig)) {
        const std::string tag = eb.IsA(orig, "Actor") ? eb.FNameToString(eb.TagOf(static_cast<AActor*>(orig))) : std::string();
        const SquadmateID id = SquadmateFromActorTag(tag);
        name = id != SquadmateID::None && GetSquadmateInfo(id) ? GetSquadmateInfo(id)->name
             : LowerHub(tag) == "nor_comm" ? "Traynor"                    // the crew tag confirmed on 12 Oct
             : (!tag.empty() && tag != "None") ? tag : eb.NameWithNumber(orig);
    }
    // C1 (WORKLIST_2026-10-22b): a story talk (Traynor's relationship talks, transition 2345) is Shepard's: the request
    // says so instead of looking like a small talk the client's squadmate couldn't have.
    what = (talks ? (group >= 2 ? "have Shepard talk to " : "talk to ") : "use ") + name;
    if (why.empty()) why = group == 1 ? "nothing lasting in its chain" : "?";
    return group;
}

// An event's actor: its Originator, else the actor whose GeneratedEvents hold it. The owner map is built with one
// GObjects pass per world (FindOwnerActor's pass per event would stall with hundreds of hub events).
UObject* KismetSync::HubOriginator(const Entry& e) {
    EngineBridge& eb = EngineBridge::Get();
    UObject* o = Field<UObject*>(e.evt, SeqEvent_Originator);
    if (o && !eb.IsPendingKill(o)) return o;
    if (m_hubOwnersEpoch != eb.WorldEpoch()) { m_hubOwnersEpoch = eb.WorldEpoch(); m_hubOwners.clear(); m_hubOwnersMs = 0; }
    auto it = m_hubOwners.find(e.evt);
    const double now = EngineBridge::NowMs();
    if (it == m_hubOwners.end() && now - m_hubOwnersMs > 5000.0) {   // streamed-in levels bring new actors: at most every 5 s
        m_hubOwnersMs = now;
        m_hubOwners.clear();
        TArray<UObject*>* objs = eb.GObjects();
        UClass* actorClass = eb.FindClass("Actor");
        for (int i = 0; objs && objs->Data && actorClass && i < objs->Count; ++i) {
            UObject* a = objs->Data[i];
            if (!a || !eb.IsA(a, actorClass) || eb.IsPendingKill(a)) continue;
            auto& gen = Field<TArray<UObject*>>(a, Actor_GeneratedEvents);
            if (!gen.Data || gen.Count <= 0 || gen.Count > 256) continue;
            for (int k = 0; k < gen.Count; ++k) if (gen.Data[k]) m_hubOwners.emplace(gen.Data[k], a);
        }
        it = m_hubOwners.find(e.evt);
    }
    return (it != m_hubOwners.end() && !eb.IsPendingKill(it->second)) ? it->second : nullptr;
}

void KismetSync::SortHubUse(Entry& e) {
    EngineBridge& eb = EngineBridge::Get();
    static const char* kMovement[] = { "elev", "door", "lift", "ladder", "stair" };
    UObject* orig = HubOriginator(e);
    const std::string origName = orig ? eb.NameWithNumber(orig) : std::string("?");
    // v0.18.4 (S4.3): the originator's tag too ("poi_elevator_docks" on an SFXPointOfInterest_0)
    const std::string origTag = (orig && eb.IsA(orig, "Actor")) ? eb.FNameToString(eb.TagOf(static_cast<AActor*>(orig))) : std::string();
    std::string text = LowerHub(e.path + " " + origName + " " + origTag);
    e.hubGroup = 0;
    e.selfTalk = false;
    for (const char* k : kMovement) if (text.find(k) != std::string::npos) { e.hubGroup = -1; e.hubWhy = "movement (elevators, doors, lifts, ladders, stairs stay ours)"; }
    if (e.hubGroup == 0 && !ScreenOf(e).empty()) { e.hubGroup = -1; e.hubWhy = "personal screen (" + e.screen + ")"; }
    // The galaxy map stays the host's (user decision); its chain reaches BioSeqAct_ActivateGalaxyMap only deep inside
    // sub-sequences (run 000068 sorted the CIC's GalaxyMap use as local), so its name decides too.
    if (e.hubGroup == 0 && (text.find("galaxymap") != std::string::npos || text.find("galaxy_map") != std::string::npos) &&
        text.find("fake") == std::string::npos) {
        e.hubGroup = 3;
        e.hubWhy = "the galaxy map (the host's)";
        e.galaxyMap = true;              // v0.18.125: a press asks for the helm (GalaxyHelm)
        std::string w;
        HubGroupOf(e.evt, w, e.hubWhat, orig);
    }
    // No self-talk (user decision). v0.18.4 (WORKLIST_2026-10-20d S4.2, Z8: Atlas played Garrus, and the group-1 use
    // Garrus.SeqEvent_Used_0 with no known originator played Garrus's line on Atlas's screen): the squadmate is also known
    // from the use's own sequence ("...Garrus.SeqEvent_Used_0", its name or its tag), and the block holds in any group
    // but movement.
    if (e.hubGroup != -1 || e.hubWhy.rfind("movement", 0) != 0) {
        if (OwnSquadmateUse(e.path, orig)) {
            e.hubGroup = 2;
            e.selfTalk = true;
            e.hubWhy = "the squadmate you play (no self-talk)";
        }
    }
    if (e.hubGroup == 0) {
        auto demoted = m_hubDemoted.find(e.path);
        if (demoted != m_hubDemoted.end()) { e.hubGroup = 2; e.hubWhy = "changed the plot when it ran here before (" + demoted->second + ")"; }
    }
    if (e.hubGroup == 0) e.hubGroup = static_cast<int8_t>(HubGroupOf(e.evt, e.hubWhy, e.hubWhat, orig));
    else if (e.hubWhat.empty()) { std::string w; HubGroupOf(e.evt, w, e.hubWhat, orig); }
    if (m_hubSortLogs < kMaxSortLogs) {
        ++m_hubSortLogs;
        const char* g = e.hubGroup < 0 ? "ours" : e.hubGroup == 1 ? "group 1 (local)" : e.hubGroup == 2 ? "group 2 (story, through the host)"
                                                                                                         : "group 3 (mission, through the host)";
        Log("KismetSync: hub use " + e.path + " [" + origName + "]: " + g + ": " + e.hubWhy + (e.hubWhat.empty() ? "" : "; " + e.hubWhat));
    }
}

void KismetSync::HubGate(bool on) {
    int changed = 0;
    for (auto& e : m_events) {
        if (!e.isUsed || !e.evt || !Alive(e)) continue;
        uint32_t& flags = Field<uint32_t>(e.evt, SeqEvent_Flags);
        if (!on) {
            if (e.hubGated) { flags |= SeqEvent_bEnabled; e.hubGated = false; ++changed; }
            continue;
        }
        // v0.18.79 (QA 000828: after Aria's talk the client's second Use ran her talk in its own game only): a talk's own Kismet can
        // enable its Used event again when it ends; a gated one stays off here (checked every tick).
        // v0.18.80 (QA 000836: no such line, and the talk ran locally again): the host's mirrored firing of that event switches it on
        // to run it here (Activate's last try) and leaves it on when it worked, so any story/mission use found on is turned off,
        // whoever turned it on
        if (e.helmLocal) continue;       // v0.18.125: ours while we hold the galaxy map's helm
        if (e.hubGated) {
            if (flags & SeqEvent_bEnabled) {
                flags &= ~SeqEvent_bEnabled;
                if (m_regateLogs < 20) { ++m_regateLogs; Log("KismetSync: " + e.path + " was on again here (its Kismet or the host's mirrored firing); off again (the host's use)"); }
            }
            continue;
        }
        if (e.hubGroup < 2 || e.benchBlocked || !(flags & SeqEvent_bEnabled)) continue;
        flags &= ~SeqEvent_bEnabled;
        e.hubGated = true;
        ++changed;
    }
    if (on && changed) {
        m_hubGated += changed;
        Log("KismetSync: " + std::to_string(changed) + " more hub uses go through the host for us (" + std::to_string(m_hubGated) +
            " in all; Use near one asks the host)");
    } else if (!on && changed) {
        Log("KismetSync: our " + std::to_string(changed) + " hub uses are ours again");
        m_hubGated = 0;
    }
}

void KismetSync::HubClientTick(double now) {
    int sorted = 0;
    for (auto& e : m_events) {
        if (!e.isUsed || !e.evt || e.hubGroup != 0 || !Alive(e)) continue;
        SortHubUse(e);
        if (++sorted >= kSortPerTick) break;
    }
    HubGate(true);
    HubClientUsePress(now);
    LocalTalkGuard(now);   // v0.18.81
    HubGuardTick(now);
}

void KismetSync::LocalTalkGuard(double now) {
    EngineBridge& eb = EngineBridge::Get();
    const DialogueStatePacket& host = WorldSync::Get().RemoteDialogue();
    if (host.active && host.conversationResRef) { m_hostTalkResRef = host.conversationResRef; m_hostTalkSeenMs = now; }
    UObject* ctrl = WorldSync::Get().LocalTalk();
    if (!ctrl || CutsceneWatch::Get().HubSceneWatchedHere()) { m_localTalkSinceMs = 0; return; }   // none, or the host's own scene here
    // v0.18.82 (QA 000851: the client was in Aria's talk again before it pressed anything, at its first line): our copy of the host's
    // talk kept running, or started over, after the host's had ended. The same conversation, with no host talk now, ends here.
    if (!host.active && m_hostTalkResRef && now - m_hostTalkSeenMs < 60000.0) {
        UObject* conv = Field<UObject*>(ctrl, ConvController_ConvData);
        const int32_t res = conv && eb.IsLiveObject(conv) ? Field<int32_t>(conv, Conversation_ResRefID) : 0;
        if (res == m_hostTalkResRef) {
            UObject* wi = eb.WorldInfo();
            UObject* mgr = wi ? Field<UObject*>(wi, BioWorldInfo_ConversationManager) : nullptr;
            Parms::RemoveConversation rc{ ctrl, {} };
            const bool ended = mgr && eb.Call(mgr, "RemoveConversation", "BioConversationManager", &rc);
            Log("KismetSync: our copy of the host's conversation " + std::to_string(res) + " runs " +
                std::to_string(static_cast<int>((now - m_hostTalkSeenMs) / 1000.0)) + " s after the host's ended: " +
                (ended ? "ended here" : "RemoveConversation FAILED"));
            if (ended) m_talkEndedMs = now;   // v0.21.65
            m_hostTalkResRef = 0;
            m_localTalkSinceMs = 0;
            return;
        }
    }
    if (m_localTalkSinceMs < 0) return;                 // decided for this talk: it stays ours
    if (m_localTalkSinceMs == 0) m_localTalkSinceMs = now;
    if (now - m_localTalkSinceMs < 500.0) return;
    UObject* target = now - m_lastUseMs < 15000.0 && m_lastUseTarget && eb.IsLiveObject(m_lastUseTarget) ? m_lastUseTarget : nullptr;
    const Entry* gated = nullptr;
    for (const auto& e : m_events) {
        if (!target || !e.hubGated || e.hubGroup < 2 || !e.evt || !Alive(e)) continue;
        if (HubOriginator(e) == target) { gated = &e; break; }
    }
    if (!gated) { m_localTalkSinceMs = -1; return; }   // a talk of ours (group 1, or nothing we used): decided, it stays
    UObject* wi = eb.WorldInfo();
    UObject* mgr = wi ? Field<UObject*>(wi, BioWorldInfo_ConversationManager) : nullptr;
    Parms::RemoveConversation rc{ ctrl, {} };
    const bool ended = mgr && eb.Call(mgr, "RemoveConversation", "BioConversationManager", &rc);
    Log("KismetSync: a talk with " + eb.NameWithNumber(target) + " started in our game alone (the game's own use; " + gated->path +
        " goes through the host): " + (ended ? "ended here" : "RemoveConversation FAILED") + "; asking the host instead");
    if (ended) m_talkEndedMs = now;   // v0.21.65
    m_localTalkSinceMs = 0;
    m_lastUseMs = 0;
    m_talkGuardIgnoreMode = true;
    HubClientUsePress(now, target);
    m_talkGuardIgnoreMode = false;
}

// v0.21.65 (the coordinator, 11 Dec, after ME2 v0.21.87: ME2's clean-up of a cut-short talk left the game's HUD off): the
// RemoveConversation above is native, and whether it ends the cinematic mode the talk began (BioPlayerController.SetCinematicMode,
// which also switches myHUD.bShowHUD) isn't known; the path never ran in QA (529 client logs, 11 Dec). 3 s after it the HUD and the
// cinematic flag are logged, and a cinematic mode still on with no conversation or scene left is ended the game's own way,
// SetCinematicMode(false) (HUD, move and look input, the squad's AI). It also shows our pawn: one hidden before stays hidden.
void KismetSync::TalkEndHudCheck(double now) {
    if (m_talkEndedMs == 0 || now - m_talkEndedMs < 3000.0) return;
    m_talkEndedMs = 0;
    EngineBridge& eb = EngineBridge::Get();
    UObject* pc = eb.PC();
    if (!pc || !eb.IsLiveObject(pc) || !eb.IsA(pc, "BioPlayerController")) return;
    auto hudState = [&]() -> const char* {
        UObject* hud = Field<UObject*>(pc, PC_myHUD);
        if (!hud || !eb.IsLiveObject(hud) || !eb.IsA(hud, "HUD")) return "none";
        return (Field<uint32_t>(hud, HUD_Flags5A4) & HUD_bShowHUD) ? "shown" : "HIDDEN";
    };
    auto cineOn = [&]() { return (Field<uint32_t>(pc, PC_Flags77C) & PC_bCinematicMode) != 0; };
    WorldSync& ws = WorldSync::Get();
    const bool busy = ws.LocalConversationRunning() || ws.HostInCinematic() || CutsceneWatch::Get().HubSceneWatchedHere();
    const std::string before = "game mode " + std::to_string(eb.CurrentGameMode()) + ", cinematic mode " + (cineOn() ? "ON" : "off") +
                               ", the game's HUD " + hudState();
    if (!cineOn() || busy) {
        Log("KismetSync: 3 s after ending the talk here: " + before + (cineOn() ? "; a conversation or scene runs: left alone" : "; nothing to do"));
        return;
    }
    UObject* pawn = reinterpret_cast<UObject*>(eb.PlayerPawn());
    const bool hidden = pawn && eb.IsLiveObject(pawn) && (Field<uint32_t>(pawn, Actor_Flags25C) & Actor_bHidden) != 0;
    Parms::SetCinematicMode p{};
    p.bInCinematicMode = 0; p.bAffectsHUD = 1; p.bAffectsMovement = 1; p.bAffectsTurning = 1; p.bAffectsButtons = 1;
    const bool ok = eb.Call(pc, "SetCinematicMode", "BioPlayerController", &p);
    bool rehid = false;
    if (hidden && eb.IsLiveObject(pawn) && !eb.IsPendingKill(pawn) && !(Field<uint32_t>(pawn, Actor_Flags25C) & Actor_bHidden)) {
        Parms::SetHidden h{ 1 };
        rehid = eb.Call(pawn, "SetHidden", "Actor", &h);
    }
    Log("KismetSync: 3 s after ending the talk here: " + before + "; ended it with SetCinematicMode(false): " + (ok ? "called" : "FAILED") +
        "; cinematic mode now " + (cineOn() ? "ON" : "off") + ", the game's HUD now " + hudState() + (rehid ? "; our pawn hidden again (as before)" : ""));
    COOP_EXPECT_MSG(std::string(hudState()) != "HIDDEN", "V2165.hud", "the game's HUD still hidden after SetCinematicMode(false)");
}

// v0.21.264: taken out of the hub sorting above, unchanged
bool KismetSync::OwnSquadmateUse(const std::string& eventPath, UObject* orig) {
    EngineBridge& eb = EngineBridge::Get();
    const SquadmateID mine = SquadManager::Get().ClaimOf(NetManager::Get().MySlot());
    const SquadmateInfo* info = GetSquadmateInfo(mine);
    bool self = mine != SquadmateID::None && orig && eb.IsA(orig, "Actor") &&
                SquadmateFromActorTag(eb.FNameToString(eb.TagOf(static_cast<AActor*>(orig)))) == mine;
    if (!self && info) {
        const std::string path = LowerHub(eventPath);
        std::string first = LowerHub(info->name);
        first = first.substr(0, first.find(' '));
        std::vector<std::string> keys{ first };
        for (const char* t : info->tags) if (t) { std::string k = LowerHub(t); if (k.rfind("hench_", 0) == 0) keys.push_back(k.substr(6)); }
        for (const std::string& k : keys) if (!k.empty() && (path.find("." + k + ".") != std::string::npos || path.find("." + k + "_") != std::string::npos)) self = true;
    }
    return self;
}

// v0.18.28 (WORKLIST_2026-10-27 A4): `forced` = the probe's `use <actor>`, a press on that actor instead of the selection.
// Returns whether a request went out.
bool KismetSync::HubClientUsePress(double now, UObject* forced) {
    EngineBridge& eb = EngineBridge::Get();
    if (!forced) {
        const CoopSettings& c = GameState::Get().Settings();
        const bool down = Gamepad::KeyDown(LootSync::UseKey()) || PadCombo::Single(c.padUse.load());
        const bool pressed = down && !m_hubUseWasDown;
        m_hubUseWasDown = down;
        if (!pressed || now - m_hubPressMs < 400.0) return false;
    }
    // v0.18.79 (QA 000828: `no hub request (see the line above)` came with no line above): every early return says why
    auto why = [&](const std::string& w) {
        if (forced || now - m_hubWhyMs > 2000.0) { m_hubWhyMs = now; Log("KismetSync: Use in a hub: no request to the host: " + w); }
        return false;
    };
    UObject* pc = eb.PC();
    UObject* sel = (pc && eb.IsA(pc, "BioPlayerController")) ? Field<UObject*>(pc, BioPC_PlayerSelection) : nullptr;
    UObject* target = forced ? forced : sel ? Field<UObject*>(sel, PlayerSelection_CurrentTarget) : nullptr;
    if (!target || eb.IsPendingKill(target)) return forced ? why("the target is gone") : false;   // a press at nothing: quiet
    if (!m_talkGuardIgnoreMode) { m_lastUseTarget = target; m_lastUseMs = now; }   // v0.18.81: for the local talk guard
    const int mode = eb.CurrentGameMode();
    if (!m_talkGuardIgnoreMode && (mode == 3 || mode == 4 || mode == 5 || (mode >= 7 && mode <= 11)))   // wheels, conversations, menus
        return why("our game is in mode " + std::to_string(mode) + " (a wheel, conversation or menu)");
    // v0.18.22 (WORKLIST_2026-10-27 S9: Traynor's use biod_nor_203cic ... Comm_Officer.SeqEvent_Used_0 has no originator
    // ("[?]"), so a press on her matched nothing and no request went out): an event with no known originator matches
    // when its own sequence holds the target in an object variable
    auto inSequence = [&](const Entry& e) -> bool {
        UObject* seq = Field<UObject*>(e.evt, Object_Outer);
        if (!seq || !eb.IsLiveObject(seq) || !eb.IsA(seq, "Sequence")) return false;
        auto& objs = Field<TArray<UObject*>>(seq, Sequence_SequenceObjects);
        for (int k = 0; objs.Data && k < std::min(objs.Count, 512); ++k) {
            UObject* v = objs.Data[k];
            if (v && eb.IsA(v, "SeqVar_Object") && Field<UObject*>(v, SeqVarObject_ObjValue) == target) return true;
        }
        return false;
    };
    for (int pass = 0; pass < 2; ++pass)
    for (auto& e : m_events) {
        if (!e.hubGated || !e.evt || !Alive(e)) continue;
        UObject* orig = HubOriginator(e);
        if (pass == 0 ? orig != target : (orig != nullptr || !inSequence(e))) continue;
        if (pass == 1 && m_hubSeqMatchLogs++ < 10)
            Log("KismetSync: " + e.path + " has no originator; matched to " + eb.NameWithNumber(target) + " by its sequence's object variables");
        m_hubPressMs = now;
        if (e.selfTalk) {
            GameState::Get().SetStatus("That's the squadmate you play.");
            Log("KismetSync: we pressed Use on " + eb.NameWithNumber(target) + ", the squadmate we play; nothing sent");
            return false;
        }
        // v0.18.125 (the user, 11 Nov ~18:45: each player flies its own galaxy map, one pilot at a time): the helm, not the prompt
        if (e.galaxyMap) {
            Log("KismetSync: we pressed Use on " + eb.NameWithNumber(target) + ", the galaxy map: asking the host for the helm");
            return GalaxyHelm::Get().ClientRequest(e.hash, eb.FullPath(target, 12));
        }
        // v0.18.4 (WORKLIST_2026-10-20d S4.4, Traynor 21:54:18-21:54:47: every press sent a new request): one open
        // request per use; presses while the host hasn't answered are ignored
        auto open = m_hubAskedMs.find(e.hash);
        if (open != m_hubAskedMs.end() && now - open->second < kClientWaitMs && m_hubAsked.count(e.hash)) {
            GameState::Get().SetStatus("Still waiting for the host's answer...");
            return why("our earlier request for " + e.path + " (" + std::to_string(static_cast<int>((now - open->second) / 1000.0)) +
                       " s ago) has no answer yet");
        }
        m_hubAskedMs[e.hash] = now;
        KismetUseRequestPacket r{};
        r.flags = kUseFlagPress | kUseFlagHub;
        r.triggerCount = Field<int32_t>(e.evt, SeqEvent_TriggerCount);
        r.pathHash = e.hash;
        CopyToField(r.path, e.path);
        CopyToField(r.originator, eb.FullPath(target, 12));
        NetManager::Get().SendToHost(CH_WORLD, r, true);
        m_hubAsked[e.hash] = e.hubWhat;
        if (m_hubAsked.size() > 64) m_hubAsked.clear();
        GameState::Get().SetStatus("Asking the host: " + e.hubWhat + "...");
        m_waitSinceMs = now;                          // v0.18.15: "Waiting for the host..." on screen
        m_waitWhat = e.hubWhat;
        m_answerUntilMs = 0;
        Log("KismetSync: we pressed Use on " + eb.NameWithNumber(target) + " in a hub (group " + std::to_string(e.hubGroup) + ": " + e.hubWhy +
            "); asked the host to " + e.hubWhat);
        return true;                                  // one request per press
    }
    if (forced) Log("KismetSync: use " + eb.NameWithNumber(target) + ": no hub use of ours goes through the host for it");
    return false;
}

// The safety net (P6.2): the plot snapshot is refreshed every 2 s while nothing local runs; when a group-1 use fires
// here, the snapshot stays until its conversation or cutscene is over (or 6 s without one), then our own changes are set
// back and the use counts as story for the rest of the session.
void KismetSync::HubGuardTick(double now) {
    PlotSync& plot = PlotSync::Get();
    if (m_guardPath.empty()) {
        for (auto& e : m_events) {
            if (!e.isUsed || e.hubGroup != 1 || !e.evt || !Alive(e)) continue;
            if (Field<int32_t>(e.evt, SeqEvent_TriggerCount) <= e.lastCount) continue;
            if (!plot.Guarding()) plot.BeginGuard();
            m_guardPath = e.path;
            m_guardStartMs = now;
            m_guardSawScene = false;
            Log("KismetSync: our local hub use " + e.path + " runs here; watching the plot until it is over");
            return;
        }
        if (!plot.Guarding() || now - m_guardStartMs > kGuardRefreshMs) { plot.BeginGuard(); m_guardStartMs = now; }
        return;
    }
    const bool scene = CutsceneWatch::LocalSceneRunning();
    if (scene) { m_guardSawScene = true; m_guardStartMs = now; return; }
    if (now - m_guardStartMs < (m_guardSawScene ? 1000.0 : 6000.0)) return;
    const std::vector<std::string> changed = plot.EndGuard();
    const std::string path = m_guardPath;
    m_guardPath.clear();
    m_guardStartMs = now;
    if (changed.empty()) { Log("KismetSync: local hub use " + path + " is over; the plot is unchanged"); return; }
    std::string list;
    for (size_t i = 0; i < changed.size() && i < 12; ++i) list += (i ? ", " : "") + changed[i];
    Log("KismetSync: local hub use " + path + " changed the plot here (" + list + (changed.size() > 12 ? ", ..." : "") +
        "); set back to the host's values; it goes through the host from now on");
    m_hubDemoted[path] = list.substr(0, 80);
    for (auto& e : m_events) if (e.path == path) { e.hubGroup = 0; }   // sorted again (as story) on the next tick
}

// ---------------------------------------------------------------------------------------------------------------------
// Host
// ---------------------------------------------------------------------------------------------------------------------
void KismetSync::SendHubResult(uint8_t slot, uint8_t result, uint8_t group, uint32_t hash, const std::string& what) {
    HubUseResultPacket r{};
    r.result = result;
    r.group = group;
    r.pathHash = hash;
    CopyToField(r.what, what);
    NetManager::Get().SendToSlot(slot, CH_WORLD, r, true);
}

void KismetSync::HandleHubUse(uint8_t slot, const KismetUseRequestPacket& p) {
    EngineBridge& eb = EngineBridge::Get();
    const std::string who = SquadManager::Get().PlayerName(slot);
    const std::string path = SafeString(p.path);
    if (eb.InMission() || !WalkBodies::Get().Active()) {
        SendHubResult(slot, HubUseResultCode::Refused, HubUseGroup::Story, p.pathHash, "that");
        Log("KismetSync: " + who + " asked for hub use " + path + ", but we aren't walking a hub; refused");
        return;
    }
    ScanSlice();
    Entry* e = FindByHash(p.pathHash, path);
    if (!e) e = FindNormalized(path, SafeString(p.originator), 0x7FFFFFFF);
    if (!e || !e->isUsed) {
        SendHubResult(slot, HubUseResultCode::NotFound, HubUseGroup::Story, p.pathHash, "that");
        Log("KismetSync: " + who + " asked for hub use " + path + ": no such Used event here");
        return;
    }
    UObject* originator = ResolveOriginator(*e, SafeString(p.originator));
    std::string why, what;
    int group = HubGroupOf(e->evt, why, what, originator);
    if (group < 2) { why = "local by our sorting (" + why + "), sent as story by the client"; group = 2; }
    APawn* me = eb.PlayerPawn();
    if (originator && me && eb.IsA(originator, "Actor")) {
        const float d = (eb.Location(static_cast<AActor*>(originator)) - eb.Location(me)).Size();
        if (d > CutsceneWatch::kHubWatchUnits) {
            SendHubResult(slot, HubUseResultCode::TooFar, static_cast<uint8_t>(group), p.pathHash, what);
            Log("KismetSync: " + who + " wants to " + what + " (" + path + "), but our Shepard is " + std::to_string(static_cast<int>(d)) +
                " units away; told them to bring the host");
            return;
        }
    }
    if (m_prompt.open || CutsceneWatch::LocalSceneRunning()) {
        SendHubResult(slot, HubUseResultCode::Busy, static_cast<uint8_t>(group), p.pathHash, what);
        Log("KismetSync: " + who + " wants to " + what + "; busy (" + (m_prompt.open ? "another request is open" : "we are in a scene") + ")");
        return;
    }
    m_prompt = HubPrompt{};
    m_prompt.open = true;
    m_prompt.slot = slot;
    m_prompt.group = static_cast<uint8_t>(group);
    m_prompt.hash = p.pathHash;
    m_prompt.sinceMs = EngineBridge::NowMs();
    m_prompt.path = e->path;
    m_prompt.originator = SafeString(p.originator);
    m_prompt.what = what;
    ApplyPromptHold();
    SendHubResult(slot, HubUseResultCode::Asking, static_cast<uint8_t>(group), p.pathHash, what);
    const CoopSettings& c = GameState::Get().Settings();
    Log("KismetSync: " + who + " asks to " + what + " (" + e->path + ", group " + std::to_string(group) + ": " + why + "); " +
        KeyName(c.keyHubAccept.load()) + " accepts, " + KeyName(c.keyHubDecline.load()) + " declines (" +
        std::to_string(static_cast<int>(m_prompt.lengthMs / 1000.0)) + " s)");
}

void KismetSync::ApplyPromptHold() {
    m_prompt.lengthMs = kPromptMs;
    if (m_promptHoldMs <= 0) return;
    m_prompt.lengthMs = m_promptHoldMs;
    m_promptHoldMs = 0;
    Log("KismetSync: this prompt stays open " + std::to_string(static_cast<int>(m_prompt.lengthMs / 1000.0)) + " s (the probe's hold)");
}

void KismetSync::ProbeHubAnswer(const std::string& args) {
    std::string cmd;
    double secs = 0.0;
    {
        const size_t sp = args.find(' ');
        cmd = args.substr(0, sp);
        if (sp != std::string::npos) secs = std::atof(args.c_str() + sp + 1);
    }
    if (!NetManager::Get().IsHost()) { Log("KismetSync: hubanswer: only the host answers hub prompts"); return; }
    if (cmd == "hold") {
        if (secs < 1.0 || secs > 600.0) { Log("KismetSync: hubanswer hold <seconds, 1-600>"); return; }
        m_promptHoldMs = secs * 1000.0;
        std::string open;
        if (m_prompt.open) {
            m_prompt.lengthMs = std::max(m_prompt.lengthMs, EngineBridge::NowMs() - m_prompt.sinceMs + m_promptHoldMs);
            open = "; the open prompt too";
        }
        Log("KismetSync: hubanswer: the next prompt stays open " + std::to_string(static_cast<int>(secs)) + " s" + open);
        return;
    }
    if (cmd != "accept" && cmd != "decline") { Log("KismetSync: hubanswer accept|decline|hold <s>"); return; }
    if (!m_prompt.open) { Log("KismetSync: hubanswer " + cmd + ": no prompt is open"); return; }
    Log("KismetSync: hubanswer " + cmd + " (as " + std::string(cmd == "accept" ? "F7" : "F8") + "): " +
        SquadManager::Get().PlayerName(m_prompt.slot) + "'s request to " + m_prompt.what + ", open " +
        std::to_string(static_cast<int>((EngineBridge::NowMs() - m_prompt.sinceMs) / 1000.0)) + " s");
    AnswerHubPrompt(cmd == "accept");
}

void KismetSync::AnswerHubPrompt(bool accept) {
    if (!m_prompt.open) return;
    const HubPrompt pr = m_prompt;
    m_prompt = HubPrompt{};
    const std::string who = SquadManager::Get().PlayerName(pr.slot);
    if (pr.onAnswer) {                                // v0.21.2: AskHostPrompt's request (no hub use behind it)
        const bool yes = accept && NetManager::Get().IsSlotReady(pr.slot);
        Log("KismetSync: we " + std::string(yes ? "accepted" : "declined") + " " + who + "'s request to " + pr.what);
        pr.onAnswer(yes);
        return;
    }
    if (!NetManager::Get().IsSlotReady(pr.slot)) { Log("KismetSync: " + who + " left before the answer"); return; }
    if (!accept) {
        SendHubResult(pr.slot, HubUseResultCode::Declined, pr.group, pr.hash, pr.what);
        Log("KismetSync: we declined " + who + "'s request to " + pr.what);
        return;
    }
    Entry* e = FindByHash(pr.hash, pr.path);
    if (!e) e = FindNormalized(pr.path, pr.originator, 0x7FFFFFFF);
    if (!e) { SendHubResult(pr.slot, HubUseResultCode::NotFound, pr.group, pr.hash, pr.what); Log("KismetSync: " + pr.path + " is gone here"); return; }
    if (pr.door) {                                    // v0.18.6 (T4.1): a mission story door, opened the game's way here
        UObject* door = ResolveOriginator(*e, pr.originator);
        const bool ok = door && EngineBridge::Get().IsA(door, "SFXDoor") && OpenDoorForClient(pr.slot, door, who);
        SendHubResult(pr.slot, ok ? HubUseResultCode::Accepted : HubUseResultCode::Refused, pr.group, pr.hash, pr.what);
        Log("KismetSync: we accepted " + who + "'s request to " + pr.what + ": " + (ok ? "opened here" : "the door isn't here"));
        return;
    }
    const int32_t here = Field<int32_t>(e->evt, SeqEvent_TriggerCount);
    // Our Shepard is the instigator (the speaker); the distance checks are lifted for this one activation.
    bool ok = Activate(*e, 0, (who + " hub use (accepted)").c_str(), pr.originator, nullptr);
    if (!ok) {
        ForceOutputs(*e, 1u, here + 1);
        ok = Field<int32_t>(e->evt, SeqEvent_TriggerCount) > here;
    }
    if (ok) CutsceneWatch::Get().AddPendingWatcher(pr.slot);   // the scene this starts is theirs to watch, however far
    SendHubResult(pr.slot, ok ? HubUseResultCode::Accepted : HubUseResultCode::Refused, pr.group, pr.hash, pr.what);
    Log("KismetSync: we accepted " + who + "'s request to " + pr.what + ": " + (ok ? "fired here (nearby players watch)" : "our game refused it"));
}

void KismetSync::HostHubTick(double now) {
    ScanSlice();                                      // requests are found by path in the event list
    if (!m_prompt.open) { m_acceptWasDown = m_declineWasDown = false; return; }
    const CoopSettings& c = GameState::Get().Settings();
    // v0.18.77 (user decision 6 Nov: gamepad): Back + D-pad Up accepts, Back + D-pad Down declines, beside the keys
    const bool acc = Gamepad::KeyDown(c.keyHubAccept.load()) || PadCombo::Down(PadCombo::kUp);
    const bool dec = Gamepad::KeyDown(c.keyHubDecline.load()) || PadCombo::Down(PadCombo::kDown);
    const bool accPressed = acc && !m_acceptWasDown, decPressed = dec && !m_declineWasDown;
    m_acceptWasDown = acc;
    m_declineWasDown = dec;
    if (accPressed) { AnswerHubPrompt(true); return; }
    if (decPressed) { AnswerHubPrompt(false); return; }
    if (SoloMode::Get().On() && now - m_prompt.sinceMs >= 1000.0) {   // v0.21.266
        Log("SoloMode: the request is accepted by itself: " + m_prompt.what);
        AnswerHubPrompt(true);
        return;
    }
    if (now - m_prompt.sinceMs > m_prompt.lengthMs) {
        const HubPrompt pr = m_prompt;
        m_prompt = HubPrompt{};
        if (!pr.onAnswer) SendHubResult(pr.slot, HubUseResultCode::TimedOut, pr.group, pr.hash, pr.what);
        Log("KismetSync: no answer to " + SquadManager::Get().PlayerName(pr.slot) + "'s request to " + pr.what + " in " +
            std::to_string(static_cast<int>(pr.lengthMs / 1000.0)) + " s; declined");
        if (pr.onAnswer) pr.onAnswer(false);
    }
}

bool KismetSync::AskHostPrompt(uint8_t slot, const std::string& what, std::function<void(bool)> onAnswer, uint8_t group) {
    const std::string who = SquadManager::Get().PlayerName(slot);
    if (m_prompt.open || CutsceneWatch::LocalSceneRunning()) {
        Log("KismetSync: " + who + " wants to " + what + "; busy (" + (m_prompt.open ? "another request is open" : "we are in a scene") + ")");
        return false;
    }
    m_prompt = HubPrompt{};
    m_prompt.open = true;
    m_prompt.slot = slot;
    m_prompt.group = group;
    m_prompt.sinceMs = EngineBridge::NowMs();
    m_prompt.what = what;
    m_prompt.onAnswer = std::move(onAnswer);
    ApplyPromptHold();
    const CoopSettings& c = GameState::Get().Settings();
    Log("KismetSync: " + who + " asks to " + what + "; " + KeyName(c.keyHubAccept.load()) + " accepts, " + KeyName(c.keyHubDecline.load()) +
        " declines (" + std::to_string(static_cast<int>(m_prompt.lengthMs / 1000.0)) + " s)");
    return true;
}

std::string KismetSync::HostPromptLine() const {
    if (!m_prompt.open) return std::string();
    const CoopSettings& c = GameState::Get().Settings();
    const int left = std::max(0, static_cast<int>((m_prompt.lengthMs - (EngineBridge::NowMs() - m_prompt.sinceMs)) / 1000.0 + 0.999));
    return SquadManager::Get().PlayerName(m_prompt.slot) + " wants to " + m_prompt.what +
           (m_prompt.door ? std::string() : m_prompt.group == HubUseGroup::Mission ? " (starts a mission)" : " (changes the story)") + ".  " +
           KeyName(c.keyHubAccept.load()) + " (pad Back+Up) accept, " + KeyName(c.keyHubDecline.load()) + " (Back+Down) decline (" + std::to_string(left) + " s)";
}

// v0.18.16 (the game-style prompt): its parts for the HUD box (the line without keys and seconds, the time left, the keys)
std::string KismetSync::HostPromptWhat(float& frac, std::string& accept, std::string& decline) const {
    frac = -1.0f;
    if (!m_prompt.open) return std::string();
    const CoopSettings& c = GameState::Get().Settings();
    frac = static_cast<float>(std::max(0.0, std::min(1.0, 1.0 - (EngineBridge::NowMs() - m_prompt.sinceMs) / m_prompt.lengthMs)));
    accept = KeyName(c.keyHubAccept.load()) + " / Back+Up";       // v0.18.77: the pad's combo on the chip too
    decline = KeyName(c.keyHubDecline.load()) + " / Back+Down";
    return SquadManager::Get().PlayerName(m_prompt.slot) + " wants to " + m_prompt.what +
           (m_prompt.door ? std::string() : m_prompt.group == HubUseGroup::Mission ? " (starts a mission)" : " (changes the story)") + ".";
}

bool KismetSync::ClientRequestOpen() const {
    return m_waitSinceMs > 0 && EngineBridge::NowMs() - m_waitSinceMs < kClientWaitMs;
}

std::string KismetSync::ClientRequestLine() const {
    const double now = EngineBridge::NowMs();
    if (m_waitSinceMs > 0 && now - m_waitSinceMs < kClientWaitMs)
        return "Waiting for the host..." + (m_waitWhat.empty() ? std::string() : " (" + m_waitWhat + ")");
    if (m_answerUntilMs > now) return m_answerLine;
    return std::string();
}

// ---------------------------------------------------------------------------------------------------------------------
// Client: the host's answer
// ---------------------------------------------------------------------------------------------------------------------
void KismetSync::HandleHubUseResult(const HubUseResultPacket& p) {
    std::string what = SafeString(p.what);
    auto asked = m_hubAsked.find(p.pathHash);
    if (what.empty() && asked != m_hubAsked.end()) what = asked->second;
    std::string line;
    switch (p.result) {
    case HubUseResultCode::Asking:   line = "The host is being asked: " + what + "."; break;
    case HubUseResultCode::Accepted: line = "The host accepted: " + what + "."; break;
    case HubUseResultCode::Declined: line = "The host declined: " + what + "."; break;
    case HubUseResultCode::TimedOut: line = "The host didn't answer: " + what + "."; break;
    case HubUseResultCode::TooFar:
        line = p.group == HubUseGroup::Mission ? "Bring the host here: this starts a mission." : "Bring the host here: this changes the story.";
        break;
    case HubUseResultCode::Busy:     line = "The host is busy with another request or a scene. Try again in a moment."; break;
    default:                         line = "The host's game couldn't do that here (" + what + ")."; break;
    }
    if (p.result != HubUseResultCode::Asking) { m_hubAsked.erase(p.pathHash); m_hubAskedMs.erase(p.pathHash); }
    // v0.18.15 (the user, 25 Oct; 01:00:03: a press met "busy" on the host and nothing on the player's screen): the request
    // shows on screen while it is open, and the answer for 5 s
    const double now = EngineBridge::NowMs();
    if (p.result == HubUseResultCode::Asking) {
        if (m_waitSinceMs <= 0) m_waitSinceMs = now;  // a story door's request starts here
        m_waitWhat = what;
    } else {
        m_waitSinceMs = 0;
        m_answerLine = line;
        m_answerUntilMs = now + kAnswerShowMs;
    }
    GameState::Get().SetStatus(line);
    Log("KismetSync: hub use answer: " + line);
}

// ---------------------------------------------------------------------------------------------------------------------
// Session, probes
// ---------------------------------------------------------------------------------------------------------------------
void KismetSync::OnSessionEnded() {
    if (m_hubGated) HubGate(false);
    m_hubDemoted.clear();
    m_hubAsked.clear();
    m_hubAskedMs.clear();
    m_waitSinceMs = m_answerUntilMs = 0;
    m_prompt = HubPrompt{};
    m_guardPath.clear();
}

void KismetSync::ProbeHubSort(const std::string& filter) {
    EngineBridge& eb = EngineBridge::Get();
    for (int i = 0; i < 400 && !m_fullPassDone; ++i) ScanSlice();   // the whole list now
    const std::string f = LowerHub(filter);
    int counts[5] = {};
    const int logsBefore = m_hubSortLogs;
    m_hubSortLogs = 0;
    for (auto& e : m_events) {
        if (!e.isUsed || !e.evt || !Alive(e)) continue;
        if (!f.empty() && LowerHub(e.path).find(f) == std::string::npos) continue;
        SortHubUse(e);
        ++counts[std::max(0, std::min(4, e.hubGroup + 1))];
    }
    m_hubSortLogs = std::max(logsBefore, m_hubSortLogs);
    Log("KismetSync: hubsort on " + eb.MapName() + ": " + std::to_string(counts[0]) + " ours (movement, personal screens), " +
        std::to_string(counts[2]) + " group 1, " + std::to_string(counts[3]) + " group 2, " + std::to_string(counts[4]) + " group 3" +
        (f.empty() ? "" : " (filter '" + filter + "')") + "; " + std::to_string(g_convCache.size()) + " conversations read");
}

void KismetSync::ProbeHubGuard(const std::string& args) {
    PlotSync& plot = PlotSync::Get();
    if (LowerHub(args).rfind("start", 0) == 0) {
        plot.BeginGuard();
        Log("KismetSync: hubguard: plot snapshot taken; change something (plotset bool <n> 1), then `hubguard end`");
        return;
    }
    const std::vector<std::string> changed = plot.EndGuard();
    std::string list;
    for (size_t i = 0; i < changed.size() && i < 12; ++i) list += (i ? ", " : "") + changed[i];
    Log("KismetSync: hubguard end: " + (changed.empty() ? std::string("nothing to set back") : "set back " + list));
}

} // namespace ME3Coop

namespace ME3Coop {

using namespace Sdk;

// v0.18.125 (GalaxyHelm, docs/LE3/DESIGN_galaxy_map_2026-11-12.md step 1)
void KismetSync::SetHelmLocal(bool on) {
    int n = 0;
    for (auto& e : m_events) {
        if (!e.galaxyMap || !e.evt || !Alive(e)) continue;
        uint32_t& flags = Field<uint32_t>(e.evt, SeqEvent_Flags);
        if (on) { e.helmLocal = true; if (e.hubGated) { flags |= SeqEvent_bEnabled; e.hubGated = false; } ++n; }
        else if (e.helmLocal) { e.helmLocal = false; ++n; }   // HubGate turns it off again on its next pass
    }
    Log("KismetSync: " + std::to_string(n) + " galaxy map uses " + (on ? "are ours while we hold the helm" : "go through the host again"));
}

bool KismetSync::FireGalaxyUse(uint32_t hash, const std::string& originatorPath) {
    for (auto& e : m_events) {
        if (e.hash != hash || !e.galaxyMap || !e.evt || !Alive(e)) continue;
        Field<uint32_t>(e.evt, SeqEvent_Flags) |= SeqEvent_bEnabled;
        e.hubGated = false;
        e.helmLocal = true;
        return Activate(e, 0, "our galaxy map (we hold the helm)", originatorPath, nullptr);
    }
    Log("KismetSync: the galaxy map use we pressed is gone (hash " + std::to_string(hash) + ")");
    return false;
}

// host: our own uses of the galaxy map (the same names the clients' sorting takes as the galaxy map) off while a client flies
void KismetSync::GateHostGalaxyUses(bool on) {
    int n = 0;
    for (auto& e : m_events) {
        if (!e.isUsed || !e.evt || !Alive(e)) continue;
        const std::string path = LowerHub(e.path);
        if ((path.find("galaxymap") == std::string::npos && path.find("galaxy_map") == std::string::npos) || path.find("fake") != std::string::npos) continue;
        uint32_t& flags = Field<uint32_t>(e.evt, SeqEvent_Flags);
        if (on && (flags & SeqEvent_bEnabled) && !e.hostGalaxyGated) { flags &= ~SeqEvent_bEnabled; e.hostGalaxyGated = true; ++n; }
        else if (!on && e.hostGalaxyGated) { flags |= SeqEvent_bEnabled; e.hostGalaxyGated = false; ++n; }
    }
    Log("KismetSync: " + std::to_string(n) + " of our galaxy map uses " + (on ? "off while a client holds the helm" : "back on"));
}

} // namespace ME3Coop
