// v0.19.12 PortKismet hub uses (ME1/ME2; overnight Track 3 item 3): ME3's HubUses (v0.18.2, WORKLIST_2026-10-19 P6 rules,
// user decisions 2026-10-19 17:45/17:51 and 25 Oct: 30 s, "Waiting for the host...") on the port's Kismet list.
//
// Where no squad follows (EngineBridge::InMission() false: ME2's Normandy, ME1's Normandy), each Used event (SeqEvent_Used
// or an NPC's BioSeqEvt_OnPlayerActivate) is sorted by what its Kismet chain can change, walking output links up to 8 ops
// deep:
//   group 1, local: a personal screen (store, bench, research, locker: the user's alone) or only ops on the local list
//            (flow, conditions, sounds, cameras, matinees, barks, streaming, moving actors). Runs in the client's game.
//   group 3, mission or travel: area transitions, the galaxy map, squad selection, map changes (checked before the
//            personal-screen rule: the galaxy map is a screen that travels).
//   group 2, story: everything else: plot transitions, awards, objectives, squad changes, saves, conversations (the port
//            doesn't read conversation nodes as ME3 does: a conversation counts as story), sequence references and remote
//            events (not followed), and any op class not on the lists.
// Groups 2-3 are switched off in the client's game (SequenceEvent.bEnabled; checked again every second in case its Kismet
// switches one back on). A Use press (the Use key, polled) on the thing such an event belongs to (our selection target =
// the event's originator) goes to the host as KismetUseRequest with kUseFlagHub. The host sorts it with its own data (a
// local one is sent back as group Local: the client switches it on and its next press runs it), needs the event enabled and
// its Shepard within 15 m of the thing used, and asks the host player (F7 accept, F8 decline, 30 s); on accept it fires the
// event with its own Shepard (PortKismet::Activate). The client sees "Waiting for the host..." and then the answer for 5 s
// (HubUseResult). The host's scene reaches the players near it as the ports already do (D1, PortScenes). Setting
// hubUseMode: 0 sorted (default); anything else: every hub use local, as before v0.19.12. Game thread only.
//
// v0.19.15 (Cowork's P7-5 on ME2's Normandy: the elevator, galaxy map, personal terminal and codex panels were all
// story): the chain walk goes into sub-sequences (a Sequence op's input links lead to the SeqEvent_SequenceActivated
// inside) and to remote events (SeqAct_ActivateRemoteEvent -> the SeqEvent_RemoteEvent of that name), and names decide
// first, as ME3's HubUses does: elevators, doors, lifts, ladders and stairs stay ours (the elevator's own chain has a
// choice screen, plot transitions and a save), the galaxy map is the host's (mission/travel), personal terminals, codex
// panels and email are ours.

#include "PortKismet.hpp"
#include "PortPad.hpp"
#include "PortHelm.hpp"

#include <algorithm>
#include <cctype>
#include <cstdio>
#include <cstdlib>
#include <cstring>

#include "Core/GameInfo.hpp"
#include "Core/Log.hpp"
#include "Network/NetManager.hpp"
#include "Util/KeyNames.hpp"
#include "Util/Validation.hpp"
#include "Gamepad.hpp"
#include "GameState.hpp"
#include "PortGame.hpp"
#include "PortTalk.hpp"
#include "PortScenes.hpp"
#include "PortSolo.hpp"
#include "PortSquad.hpp"

namespace ME3Coop {

using namespace Sdk;

namespace {
constexpr double kPromptMs = 30000.0;                  // the user, 25 Oct (ME3 v0.18.15): 30 s for the host
constexpr double kClientWaitMs = kPromptMs + 5000.0;   // client: a request with no answer by then is over
constexpr double kAnswerShowMs = 5000.0;
constexpr double kSortEveryMs = 250.0;
constexpr int kSortPerPass = 24;
constexpr double kGuardEveryMs = 1000.0;
constexpr float kHostReach = 1500.0f;                  // the host's Shepard within 15 m of the thing used
constexpr int kMaxHubLogs = 300;

std::string LowerH(std::string s) {
    for (char& c : s) c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
    return s;
}

// Op classes by what they do: substrings of the op's class name, checked mission, then story, then local (anything else
// is story). From ME3's HubUses lists, with ME1/ME2 class names added (LE1/LE2 SDKs: BioSeqAct_*).
const char* kMissionOps[] = { "AreaTransition", "GalaxyMap", "PartySelection", "TeamSelect", "SelectHenchmen", "CommitMapChange",
                              "PrepareMapChange", "MultiLand", "OrbitalGame", "HarvesterLand", "SeqAct_EndGame", "MainMenu", "LoadMap",
                              "Travel", "Shuttle", "Docking", "MapTransition", "StartMission", "LaunchMission" };
const char* kStoryOps[] = { "PMExecuteTransition", "PMExecute", "AddToParty", "RemoveFromParty", "Award", "GiveWeapon", "GivePlotWeapon",
                            "GiveInventory", "GiveAmmo", "GiveMissionXP", "AutoLevelPlayer", "SetObjective", "EndObjective",
                            "SetTreasure", "SetWasInSquad", "SaveGame", "LinkToSaveBool", "ToggleSave", "KillPawn",
                            "ResurrectHenchman", "ResearchChoiceGUI", "ShowChoiceGUI", "ConsoleCommand", "SkillGame",
                            "StartConversation", "SetHenchman", "Journal", "Codex", "ModifyPropertyPawn", "SetPlot", "PlotManager",
                            "SequenceReference", "ActivateRemoteEvent", "AddXP", "Experience", "Credits", "Resource" };
const char* kLocalOps[] = {
    "SeqCond_", "SeqAct_Log", "Delay", "Gate", "Switch", "FinishSequence", "SeqAct_Timer", "PMCheckState", "PMCheckConditional",
    "IsActiveConversation", "CheckIfInVolume", "GetDistance", "GetLocationAndRotation", "GetProperty", "GetVelocity",
    "GetVectorComponents", "ObjectList", "GetNearestObject", "GetSquad", "GetMembersOfSquad", "GetHenchmenInSquad",
    "LookupHenchmenFromPlotManager", "CompareAliveSquadMembers", "GetTag", "GetMapName", "GetActorHealth", "GetCurrentGoal",
    "CastTo", "ConvertToString", "AddFloat", "AddInt", "SubtractFloat", "SubtractInt", "MultiplyFloat", "MultiplyInt",
    "DivideFloat", "DivideInt", "ScalarMathUnit", "SeqAct_SetBool", "SeqAct_SetFloat", "SeqAct_SetInt", "SeqAct_SetObject",
    "SeqAct_SetString", "SeqAct_SetVector", "SeqAct_SetName", "SetSequenceVariable", "CanAffordTreasure", "IsTreasureUnlocked",
    "GetTreasureImage", "CheckResourceBudget", "SeqAct_Trace", "IsPawnInCover",
    "StartAmbientConv", "FaceOnlyVO", "InterruptAmbientConversation", "EndCurrentConvNode", "FaceFX", "SetLookAtTarget",
    "ToggleGlobalLookAt", "SetGestureMode", "TalkObjSelect", "GenerateVocEvent", "SetPawnVocState", "PositionFSActors", "LookAtPOI",
    "SeqAct_Interp", "SeqAct_Toggle", "ToggleHidden", "PlaySound", "Wwise", "PlayMusicTrack", "SetMusicID", "SetSoundMode",
    "ApplySoundNode", "Camera", "SetDOFParams", "SetMotionBlurParams", "BlackScreen", "CinematicMode", "ToggleHUD", "ToggleInput",
    "ForceFeedback", "Particle", "SetMatInst", "SetMaterial", "SetMesh", "VisualEffect", "CrustEffect", "ClientEffect",
    "MovieTexture", "MovieBink", "PrimeMovie", "LoadingMovie", "DrawText", "LightEnv", "LinkLighting", "EnvironmentEffect",
    "StreamInTextures", "TextureStreaming", "ToggleBlinking", "AmbientPerformance", "WeaponVisibility", "ShowHint", "CancelHint",
    "CreateNotification", "DUI", "AutoHints", "TutorialTracking", "GarbageCollection", "FlushAsyncWork",
    "ShowMessage", "StoreGUI", "CharacterRecordGUI", "WeaponSelection", "ShowOptionsGUI", "WaitForGFxMovieClose", "TerminalGUI",
    "Teleport", "SetLocation", "AIMoveToActor", "AIAbortMoveToActor", "MoveToNode", "AttachToActor", "AttachToEvent",
    "ChangeCollision", "SetPhysics", "SetBlockRigidBody", "SetVelocity", "Ragdoll", "BioSeqAct_SetActive", "SeqAct_Destroy",
    "ActorFactory", "SetStreamingState", "LevelStreaming", "LevelVisibility", "WaitForLevelsVisible", "WaitForStreamingComplete",
    "WaitUntilLevelIsLive", "MakeLevelLive", "FreezeLevelStreaming", "WaitForPlayerSpawn", "SetDoorState", "SetDoorType",
    "SetTargetable", "SFXSeqAct_SetTag", "SetStringref", "SetWeapon", "SetAimTarget", "EnableAI", "ChangeBehaviour",
    "BioSeqAct_Door", "SetSelectable", "SetUsable", "ModifyPropertyArtPlaceable", "SetRadarDisplay", "SetMapIcon",
    "SetTargetTip" };   // v0.19.15: ME2's use prompt text (the Normandy's shutter controls)
// v0.19.15: names that decide before the chain (the event's path, its originator's name and tag; ME3's HubUses rules)
const char* kMovementNames[] = { "elev", "door", "lift", "ladder", "stair" };
const char* kPersonalNames[] = { "terminal", "codex", "email" };

bool HasAnyOf(const std::string& cls, const char* const* list, size_t n) {
    for (size_t i = 0; i < n; ++i) if (cls.find(list[i]) != std::string::npos) return true;
    return false;
}

PortKismet::ShopOpener s_shopOpener = nullptr;   // v0.21.38

const char* ResultText(uint8_t r) {
    switch (r) {
        case HubUseResultCode::Accepted: return "the host accepted";
        case HubUseResultCode::Declined: return "the host declined";
        case HubUseResultCode::TimedOut: return "the host didn't answer";
        case HubUseResultCode::TooFar: return "the host's Shepard is too far from it";
        case HubUseResultCode::Busy: return "the host is busy (a scene or another request)";
        case HubUseResultCode::NotFound: return "the host's game doesn't have it";
        case HubUseResultCode::Refused: return "the host's game refused it";
        case HubUseResultCode::Asking: return "asking the host";
        default: return "?";
    }
}
} // namespace

bool PortKismet::HubActive() const {
    NetManager& net = NetManager::Get();
    const CoopSettings& c = GameState::Get().Settings();
    return net.IsActive() && c.kismetSync.load() && c.hubUseMode.load() == 0;
}

// v0.19.15: the ops an op leads to: its output links' targets; a sub-sequence's own starting events (its input links);
// a remote event's SeqEvent_RemoteEvent(s) of the same name (UE3 looks the name up level-wide; so do we).
void PortKismet::HubChainNext(UObject* op, std::vector<UObject*>& out) {
    EngineBridge& eb = EngineBridge::Get();
    auto& outs = Field<TArray<uint8_t>>(op, SeqOp_OutputLinks);
    for (int i = 0; outs.Data && i < outs.Count && i < 16; ++i) {
        auto& targets = Field<TArray<uint8_t>>(outs.Data + static_cast<size_t>(i) * SeqOutputLink_Stride, SeqOutputLink_Links);
        for (int k = 0; targets.Data && k < targets.Count && k < 16; ++k)
            if (UObject* t = Field<UObject*>(targets.Data + static_cast<size_t>(k) * SeqOutputInputLink_Stride, SeqOutputInputLink_LinkedOp))
                out.push_back(t);
    }
    if (eb.IsA(op, "Sequence")) {
        auto& ins = Field<TArray<uint8_t>>(op, SeqOp_InputLinks);
        for (int i = 0; ins.Data && i < ins.Count && i < 16; ++i)
            if (UObject* t = Field<UObject*>(ins.Data + static_cast<size_t>(i) * SeqInputLink_Stride, SeqInputLink_LinkedOp)) out.push_back(t);
    } else if (eb.IsA(op, "SeqAct_ActivateRemoteEvent")) {
        const uint64_t name = Field<uint64_t>(op, SeqActRemote_EventName);
        for (auto& r : m_events)
            if (r.evt && Alive(r) && eb.IsA(r.evt, "SeqEvent_RemoteEvent") && Field<uint64_t>(r.evt, SeqEvtRemote_EventName) == name) out.push_back(r.evt);
    }
}

int PortKismet::HubGroupOf(Entry& e) {
    if (e.hubGroup) return e.hubGroup;
    EngineBridge& eb = EngineBridge::Get();
    const char* personalName = nullptr;   // v0.19.15: a terminal/codex/email name: ours unless the chain travels
    std::string poiName;                  // v0.19.30 (ME2): a point of interest (a datapad, a note): the reader's own
    {   // v0.19.15: names first (ME3's HubUses rules)
        UObject* orig = Field<UObject*>(e.evt, SeqEvent_Originator);
        std::string text = e.path;
        if (orig && eb.IsLiveObject(orig)) {
            // User decision 1 Nov (docs/COORDINATOR/DECISIONS.md): clue datapads are local to the player who reads them, even
            // if the host then has to read it for the quest to go on. ME2's are SFXPointOfInterest uses whose chain starts a
            // conversation (Omega's BioD_OmgHub_460MwL_Victim: poi_hiddenNote_0, poi_diary_0, poi_statue_0). ME1 has no such class.
            if (eb.IsA(orig, "SFXPointOfInterest"))
                poiName = eb.NameWithNumber(orig) + (eb.IsA(orig, "Actor") ? " (tag " + eb.FNameToString(eb.TagOf(static_cast<AActor*>(orig))) + ")" : "");
            text += " " + eb.NameWithNumber(orig);
            if (eb.IsA(orig, "Actor")) text += " " + eb.FNameToString(eb.TagOf(static_cast<AActor*>(orig)));
        }
        text = LowerH(text);
        const char* hit = nullptr;
        for (const char* k : kMovementNames) if (!hit && text.find(k) != std::string::npos) hit = k;
        if (hit) { e.hubGroup = 1; e.hubWhy = std::string("movement: '") + hit + "' (elevators, doors, lifts, ladders, stairs stay ours)"; return 1; }
        if ((text.find("galaxymap") != std::string::npos || text.find("galaxy_map") != std::string::npos) && text.find("fake") == std::string::npos) {
            // v0.20.119 (the user 11 Nov ~18:45: each player flies their own map; research R2 first): `cooptest hub galaxylocal on`
            // keeps this client's galaxy-map use its own (probe only; off by default)
            if (m_galaxyLocal) { e.hubGroup = 1; e.hubWhy = "the galaxy map (ours: cooptest hub galaxylocal)"; return 1; }
            e.hubGroup = 3; e.hubWhy = "the galaxy map (the host's)"; return 3;
        }
        for (const char* k : kPersonalNames) if (!personalName && text.find(k) != std::string::npos) personalName = k;
    }
    const bool personal = !PersonalOf(e).empty();   // a personal screen is local unless the chain also travels (galaxy map)
    std::vector<UObject*> frontier{ e.evt }, seen;
    int group = 1;
    std::string why = "only local ops";
    for (int depth = 0; depth < 14 && !frontier.empty(); ++depth) {
        std::vector<UObject*> next;
        for (UObject* op : frontier) {
            std::vector<UObject*> succ;
            HubChainNext(op, succ);
            // a remote event nobody listens to here (its level isn't loaded): we can't tell, so the host's
            if (succ.empty() && op != e.evt && eb.IsA(op, "SeqAct_ActivateRemoteEvent") && group < 2) {
                group = 2;
                why = "SeqAct_ActivateRemoteEvent (no remote event of that name here)";
            }
            for (UObject* t : succ) {
                if (!eb.IsLiveObject(t) || std::find(seen.begin(), seen.end(), t) != seen.end()) continue;
                if (seen.size() >= 400) break;
                seen.push_back(t);
                next.push_back(t);
                // plumbing: sub-sequences, their start events, remote events (followed, not sorted)
                if (eb.IsA(t, "Sequence") || eb.IsA(t, "SequenceEvent") || eb.IsA(t, "SeqAct_ActivateRemoteEvent")) continue;
                const std::string cls = eb.Name(eb.ClassOf(t));
                if (m_galaxyLocal && cls.find("GalaxyMap") != std::string::npos) continue;   // v0.20.119 (R2): galaxylocal
                if (HasAnyOf(cls, kMissionOps, sizeof(kMissionOps) / sizeof(kMissionOps[0]))) {
                    e.hubGroup = 3;
                    e.hubWhy = cls;
                    return 3;
                }
                if (HasAnyOf(cls, kStoryOps, sizeof(kStoryOps) / sizeof(kStoryOps[0]))) {
                    if (group < 2) { group = 2; why = cls; }
                } else if (!HasAnyOf(cls, kLocalOps, sizeof(kLocalOps) / sizeof(kLocalOps[0]))) {
                    if (group < 2) { group = 2; why = cls + " (not on the lists)"; }
                }
            }
        }
        frontier.swap(next);
    }
    if (personal) { group = 1; why = "personal screen " + e.personal; }
    else if (!poiName.empty()) { group = 1; why = "a point of interest " + poiName + " (datapads and clues stay the reader's: user decision 1 Nov; was " + why + ")"; }
    else if (personalName) { group = 1; why = std::string("personal: '") + personalName + "' (terminals, codex panels, email stay ours)"; }
    // v0.21.132 (ME1 B2, me1-qa 001801: in a hub, one-liner uses sorted 'story' stay off on clients, so a client's line played only
    // when the host's run reached it, 2 of 3): ME1's One_Liners sequences are ours (each screen plays its own line)
    else if (GameInfo::kGameId == 1 && group == 2 && LowerH(e.path).find(".one_liners.") != std::string::npos) { group = 1; why = "a one-liner (each player's own line; was " + why + ")"; }
    e.hubGroup = static_cast<int8_t>(group);
    e.hubWhy = why;
    return group;
}

// v0.20.2 (ME1 WORKLIST_2026-10-27 item 1, 27b item 2): ME1's crew-deck NPCs are each "BioPawn_3" of their own _DSG level
// (object names are unique only inside a level), so a use names its actor by Tag, and the actor is checked to be a live
// Actor of our world: the event's Originator, else the first actor in the event's own variable links.
// v0.20.3 (ME1 WORKLIST_2026-10-27c item 2): Chakwas's event (000423) kept an originator that failed the check while she stood
// on the deck. Its tag finds her: the live actor of our world with the originator's (or a variable's) tag, nearest to us (a
// GObjects scan, kept 2 s per tag). A rejected originator is described: which check failed, its full path, its level.
// v0.20.4 (ME1 WORKLIST_2026-10-28 items 2-3): 000449's Chakwas (BIOA_NOR10_07_DSG's BioPawn_3) had no WorldInfo and nothing
// else had her tag. The working guess: her level is one of the map's streaming levels, loaded but not shown yet, so she is
// the real NPC, not in play until it shows (and the event's Kismet doesn't run either: P7-8 "fired" with nothing after). The
// rejection and the pawn census name the level's state to confirm it. `allowHidden` (goto, the reach checks, `hub list`)
// accepts an actor whose level is loaded here; without it (names, the client's press match) the actor must be in play.
static std::string PackageOfH(UObject* o) {
    const std::string path = EngineBridge::Get().FullPath(o, 12);
    const size_t dot = path.find('.');
    return dot == std::string::npos ? path : path.substr(0, dot);
}
static const char* LevelStateText(int st) {
    return st == 2 ? "shown" : st == 1 ? "loaded, not shown" : st == 0 ? "not loaded" : "not a streaming level of this map";
}

AActor* PortKismet::HubTarget(const Entry& e, std::string* how, bool allowHidden) const {
    EngineBridge& eb = EngineBridge::Get();
    auto ours = [&](UObject* o) {
        if (!o || !eb.IsLiveObject(o) || eb.IsPendingKill(o) || !eb.IsA(o, "Actor")) return false;
        UObject* wi = Field<UObject*>(o, Actor_WorldInfo);
        if (wi == eb.WorldInfo()) return true;
        return allowHidden && !wi && eb.StreamingLevelState(PackageOfH(o)) >= 1;
    };
    auto hiddenNote = [&](UObject* o) {
        if (Field<UObject*>(o, Actor_WorldInfo) == eb.WorldInfo()) return std::string();
        const std::string pkg = PackageOfH(o);
        return " (its level " + pkg + " is " + LevelStateText(eb.StreamingLevelState(pkg)) + " here)";
    };
    UObject* orig = e.evt ? Field<UObject*>(e.evt, SeqEvent_Originator) : nullptr;
    if (ours(orig)) { if (how) *how = "originator" + hiddenNote(orig); return static_cast<AActor*>(orig); }
    std::vector<std::string> tags;   // of actors that failed the check, for the fallback
    auto noteTag = [&](UObject* o) {
        if (!o || !eb.IsLiveObject(o) || !eb.IsA(o, "Actor")) return;
        const std::string t = eb.FNameToString(eb.TagOf(static_cast<AActor*>(o)));
        if (!t.empty() && t != "None" && std::find(tags.begin(), tags.end(), t) == tags.end()) tags.push_back(t);
    };
    noteTag(orig);
    UClass* objVar = eb.FindClass("SeqVar_Object");
    auto& links = Field<TArray<uint8_t>>(e.evt, SeqOp_VariableLinks);
    for (int l = 0; e.evt && objVar && links.Data && l < std::min(links.Count, 8); ++l) {
        auto& vars = Field<TArray<UObject*>>(links.Data + static_cast<size_t>(l) * SeqVarLink_Stride, SeqVarLink_LinkedVariables);
        for (int v = 0; vars.Data && v < std::min(vars.Count, 8); ++v) {
            UObject* var = vars.Data[v];
            if (!var || !eb.IsLiveObject(var) || !eb.IsA(var, objVar) || eb.IsA(var, "SeqVar_Player")) continue;
            UObject* a = Field<UObject*>(var, SeqVarObject_ObjValue);
            if (ours(a)) { if (how) *how = "variable " + eb.NameWithNumber(var) + hiddenNote(a); return static_cast<AActor*>(a); }
            noteTag(a);
        }
    }
    for (const std::string& t : tags)
        if (AActor* a = HubActorByTag(t, allowHidden)) {
            if (how) *how = "tag " + t + hiddenNote(a) + " (the originator " + (orig && eb.IsLiveObject(orig) ? eb.FullPath(orig, 12) : std::string("(none)")) + " isn't ours)";
            return a;
        }
    if (how) {
        if (!orig) *how = "no originator";
        else if (!eb.IsLiveObject(orig)) *how = "originator gone";
        else {
            UObject* level = Field<UObject*>(orig, Object_Outer);
            UObject* wi = eb.IsA(orig, "Actor") ? Field<UObject*>(orig, Actor_WorldInfo) : nullptr;
            const char* failed = eb.IsPendingKill(orig) ? "pending kill" : !eb.IsA(orig, "Actor") ? "not an Actor"
                               : !wi ? "its WorldInfo is none" : wi != eb.WorldInfo() ? "another WorldInfo" : "?";
            const std::string pkg = PackageOfH(orig);
            *how = "originator " + eb.FullPath(orig, 12) + " (" + eb.Name(eb.ClassOf(orig)) + ", in " +
                   (level && eb.IsLiveObject(level) ? eb.FullPath(level, 6) : std::string("(none)")) + ") isn't an actor of our world: " + failed +
                   "; its level " + pkg + " is " + LevelStateText(eb.StreamingLevelState(pkg)) + " here" +
                   (tags.empty() ? "; no tag to look for" : "; no live actor here tagged " + tags.front());
        }
    }
    return nullptr;
}

AActor* PortKismet::HubActorByTag(const std::string& tag, bool allowHidden) const {
    EngineBridge& eb = EngineBridge::Get();
    const double now = EngineBridge::NowMs();
    const std::string key = allowHidden ? tag + "|loaded" : tag;
    auto inPlay = [&](UObject* o) {
        UObject* wi = Field<UObject*>(o, Actor_WorldInfo);
        return wi == eb.WorldInfo() || (allowHidden && !wi && eb.StreamingLevelState(PackageOfH(o)) >= 1);
    };
    auto it = m_hubTagActors.find(key);
    if (it != m_hubTagActors.end() && now - it->second.second < 2000.0) {
        AActor* a = it->second.first;
        if (!a) return nullptr;
        if (eb.IsLiveObject(a) && !eb.IsPendingKill(a) && inPlay(a)) return a;
    }
    if (m_hubTagActors.size() > 256) m_hubTagActors.clear();
    AActor* best = nullptr;
    UClass* actorClass = eb.FindClass("Actor");
    TArray<UObject*>* objs = eb.GObjects();
    APawn* me = eb.PlayerPawn();
    float bestD = 0;
    for (int32_t i = 0; actorClass && objs && i < objs->Count; ++i) {
        UObject* o = objs->Data[i];
        if (!o || !eb.IsA(o, actorClass) || eb.IsPendingKill(o)) continue;
        if (strncmp(eb.Name(o), "Default__", 9) == 0 || eb.FNameToString(eb.TagOf(static_cast<AActor*>(o))) != tag || !inPlay(o)) continue;
        const float d = me ? (eb.Location(me) - eb.Location(static_cast<AActor*>(o))).Size() : 0.0f;
        if (!best || d < bestD) { best = static_cast<AActor*>(o); bestD = d; }
    }
    m_hubTagActors[key] = { best, now };
    return best;
}

// v0.20.4 (ME1 WORKLIST_2026-10-28 item 2): every live Pawn with its tag, level, the level's state here and whether it is in
// play (WorldInfo ours), once per map at the first `cooptest hub list` and on `cooptest hub pawns [filter]`.
void PortKismet::HubPawnCensus(const std::string& filter) {
    EngineBridge& eb = EngineBridge::Get();
    UClass* pawnClass = eb.FindClass("Pawn");
    TArray<UObject*>* objs = eb.GObjects();
    APawn* me = eb.PlayerPawn();
    int n = 0, shown = 0, inPlay = 0;
    for (int32_t i = 0; pawnClass && objs && i < objs->Count; ++i) {
        UObject* o = objs->Data[i];
        if (!o || !eb.IsA(o, pawnClass) || eb.IsPendingKill(o) || strncmp(eb.Name(o), "Default__", 9) == 0) continue;
        ++n;
        UObject* wi = Field<UObject*>(o, Actor_WorldInfo);
        if (wi == eb.WorldInfo()) ++inPlay;
        const std::string tag = eb.FNameToString(eb.TagOf(static_cast<AActor*>(o)));
        const std::string path = eb.FullPath(o, 12);
        if (!filter.empty() && LowerH(path + " " + tag).find(filter) == std::string::npos) continue;
        if (shown++ >= 80) continue;
        const std::string pkg = PackageOfH(o);
        Log("PortKismet: pawn " + path + " (" + eb.Name(eb.ClassOf(o)) + "), tag " + tag + ", " +
            (wi == eb.WorldInfo() ? std::string("in play") : wi ? std::string("another WorldInfo") : std::string("WorldInfo none")) +
            ", level " + pkg + " " + LevelStateText(eb.StreamingLevelState(pkg)) +
            (me ? ", " + std::to_string(static_cast<int>((eb.Location(me) - eb.Location(static_cast<AActor*>(o))).Size())) + " units from us" : std::string()));
    }
    Log("PortKismet: pawns here: " + std::to_string(n) + " live (" + std::to_string(inPlay) + " in play), " + std::to_string(std::min(shown, 80)) +
        " listed" + (filter.empty() ? "" : " matching '" + filter + "'") + (shown > 80 ? " (first 80)" : "") + " on " + eb.MapName());
}

// v0.20.4 (item 3): a use's Kismet runs only while its level is shown (P7-8's "fired" with no talk: BIOA_NOR10_07_DSG's event).
bool PortKismet::HubEventShown(const Entry& e, std::string* why) const {
    EngineBridge& eb = EngineBridge::Get();
    const std::string pkg = e.evt ? PackageOfH(e.evt) : std::string();
    const int st = pkg.empty() ? -1 : eb.StreamingLevelState(pkg);
    if (st == 0 || st == 1) {
        if (why) *why = "its level " + pkg + " is " + LevelStateText(st) + " here";
        return false;
    }
    return true;
}

std::string PortKismet::HubWhat(Entry& e, bool withTag) const {
    EngineBridge& eb = EngineBridge::Get();
    std::string name = "something";
    if (AActor* t = HubTarget(e)) {
        const std::string tag = eb.FNameToString(eb.TagOf(t));
        name = (tag.empty() || tag == "None") ? eb.NameWithNumber(t) : tag;
        const PortGame::SquadInfo* sq = eb.IsA(t, "Pawn") ? PortGame::Info(PortGame::Identify(static_cast<APawn*>(t))) : nullptr;
        if (sq && sq->name && *sq->name) name = withTag ? std::string(sq->name) + " " + name : std::string(sq->name);
    }
    return (e.isActivate ? "talk to " : "use ") + name;
}

AActor* PortKismet::HubGotoTarget(const std::string& filter, std::string* how) {
    const std::string a = LowerH(filter);
    for (int pass = 0; pass < 2; ++pass)
        for (auto& e : m_events) {
            if (!e.isUsed || !e.evt || !Alive(e)) continue;
            if (!a.empty() && LowerH(pass == 0 ? HubWhat(e, true) : e.path).find(a) == std::string::npos) continue;
            std::string via;
            if (AActor* t = HubTarget(e, &via, true)) {
                if (how) *how = "hub use " + e.path + " -> " + HubWhat(e) + " (" + via + ")";
                return t;
            }
        }
    return nullptr;
}

// v0.20.28: whether the use's chain starts a conversation this game has played as ambient (BioConversation.m_bAmbient is
// transient: known only after a run here)
// v0.20.51 (the 5 Nov people session, A9: after Chakwas's first talk her conversation started at an entry with no wheel, its
// transient m_bAmbient was set, and her use went local for good): a conversation that has shown a reply wheel in this world
// (PortTalk notes it) is a real talk, never ambient, whatever its flag says later; the answer isn't cached while it could flip.
void PortKismet::NoteWheelConversation(UObject* conv) {
    if (!conv) return;
    if (m_wheelConvEpoch != EngineBridge::Get().WorldEpoch()) { m_wheelConvEpoch = EngineBridge::Get().WorldEpoch(); m_wheelConvs.clear(); }
    if (m_wheelConvs.insert(conv).second) Log("PortKismet: " + EngineBridge::Get().NameWithNumber(conv) + " showed a reply wheel: its uses are talks, never ambient");
}

bool PortKismet::HubKnownAmbient(Entry& e) {
    EngineBridge& eb = EngineBridge::Get();
    if (m_wheelConvEpoch != eb.WorldEpoch()) { m_wheelConvEpoch = eb.WorldEpoch(); m_wheelConvs.clear(); }
    std::vector<UObject*> frontier{ e.evt }, seen;
    bool ambient = false;
    for (int depth = 0; depth < 8 && !frontier.empty(); ++depth) {
        std::vector<UObject*> next;
        for (UObject* op : frontier) {
            std::vector<UObject*> succ;
            HubChainNext(op, succ);
            for (UObject* t : succ) {
                if (!eb.IsLiveObject(t) || std::find(seen.begin(), seen.end(), t) != seen.end() || seen.size() >= 200) continue;
                seen.push_back(t);
                next.push_back(t);
                if (eb.IsA(t, "BioSeqAct_StartConversation")) {
                    UObject* conv = Field<UObject*>(t, StartConversation_Conv);   // each game's SdkLayout (LE1/LE2: 0x110)
                    if (conv && m_wheelConvs.count(conv)) { e.ambientKnown = false; return false; }   // a wheeled talk
                }
                // v0.20.29 (000636): the flag alone missed the host's one-liner PortScenes had just kept local; its record counts too
                if (PortGame::ConversationOpAmbient(t) == 1 || PortScenes::Get().KnownAmbientOp(t)) ambient = true;
            }
        }
        frontier.swap(next);
    }
    // v0.21.131 (ME1 B2, the 25 Nov session: clients "need the host's permission for one-liners"; P2 22:31:55: every
    // Conversations.One_Liners use was sorted 'story', so the first one of each world went through the host's prompt): ME1's one-liner
    // sequences are ambient from the start (a reply wheel shown by their talk still makes them talks, above)
    if (!ambient && GameInfo::kGameId == 1) {
        std::string low = e.path;
        for (char& c : low) c = static_cast<char>(tolower(static_cast<unsigned char>(c)));
        if (low.find(".one_liners.") != std::string::npos) ambient = true;
    }
    e.ambientKnown = ambient;
    return ambient;
}

// v0.20.29: the conversation ops in a use's chain and what we know of each (for the host's request line)
std::string PortKismet::HubConvSummary(Entry& e) {
    EngineBridge& eb = EngineBridge::Get();
    std::vector<UObject*> frontier{ e.evt }, seen;
    std::string out;
    int n = 0;
    for (int depth = 0; depth < 8 && !frontier.empty(); ++depth) {
        std::vector<UObject*> next;
        for (UObject* op : frontier) {
            std::vector<UObject*> succ;
            HubChainNext(op, succ);
            for (UObject* t : succ) {
                if (!eb.IsLiveObject(t) || std::find(seen.begin(), seen.end(), t) != seen.end() || seen.size() >= 200) continue;
                seen.push_back(t);
                next.push_back(t);
                const int amb = PortGame::ConversationOpAmbient(t);
                if (amb < 0 && !eb.IsA(t, "BioSeqAct_StartConversation")) continue;
                if (++n <= 4) out += std::string(n > 1 ? "; " : "") + eb.NameWithNumber(t) + " flag " + (amb == 1 ? "ambient" : amb == 0 ? "not (yet)" : "no conversation") +
                                     (PortScenes::Get().KnownAmbientOp(t) ? ", kept local by PortScenes" : "");
            }
        }
        frontier.swap(next);
    }
    return n ? std::to_string(n) + " conversation op(s): " + out : std::string("no conversation op within 8 links");
}

void PortKismet::HubRestore(const char* why) {
    int n = 0;
    for (auto& e : m_events) {
        if (!e.hubBlocked) continue;
        e.hubBlocked = false;
        if (e.evt && Alive(e)) { Field<uint32_t>(e.evt, SeqEvent_Flags) |= SeqEvent_bEnabled; ++n; }
    }
    if (m_hubBlockedCount || n) Log("PortKismet: hub uses: " + std::to_string(n) + " story/mission use(s) back on here (" + why + ")");
    m_hubBlockedCount = 0;
}

void PortKismet::HubTick(double now) {
    NetManager& net = NetManager::Get();
    if (net.IsClient()) HubClientTick(now);
    else if (net.IsHost()) HubHostTick(now);
}

void PortKismet::HubClientTick(double now, bool talksOnly) {
    EngineBridge& eb = EngineBridge::Get();
    APawn* me = eb.PlayerPawn();
    // Sort a few Used events per pass.
    if (now >= m_hubNextSortMs) {
        m_hubNextSortMs = now + kSortEveryMs;
        int done = 0;
        for (auto& e : m_events) {
            if (!e.isUsed || e.hubGroup || e.localOnly || !e.evt || !Alive(e)) continue;
            if (talksOnly && !e.isActivate) continue;   // v0.20.28: a mission sorts only NPC talks
            const int g = HubGroupOf(e);
            if (m_hubLogs < kMaxHubLogs) {
                ++m_hubLogs;
                Log("PortKismet: hub use sorted: " + e.path + " = " + (g == 1 ? "local" : g == 2 ? "story" : "mission/travel") + " (" + e.hubWhy + ")");
            }
            if (++done >= kSortPerPass) break;
        }
    }
    // Story and mission uses stay off here (our own Kismet may switch one back on: off again).
    if (now >= m_hubNextGuardMs) {
        m_hubNextGuardMs = now + kGuardEveryMs;
        int newly = 0;
        for (auto& e : m_events) {
            if (!e.isUsed || !e.evt || !Alive(e)) continue;
            // v0.20.28: in a mission only story talks stay off; anything else we switched off (a hub's, before a squad
            // followed) goes back on, as does a talk this game has played as ambient (one-liners: no wheel, nothing to share)
            if (talksOnly && (!e.isActivate || HubKnownAmbient(e))) {
                if (e.hubBlocked) { e.hubBlocked = false; --m_hubBlockedCount; Field<uint32_t>(e.evt, SeqEvent_Flags) |= SeqEvent_bEnabled; }
                continue;
            }
            if (e.hubGroup < 2) continue;
            UObject* orig = Field<UObject*>(e.evt, SeqEvent_Originator);
            if (orig && orig == static_cast<UObject*>(me)) continue;   // our own body: nobody uses it from here
            uint32_t& flags = Field<uint32_t>(e.evt, SeqEvent_Flags);
            if (!(flags & SeqEvent_bEnabled)) continue;
            flags &= ~SeqEvent_bEnabled;
            if (!e.hubBlocked) { e.hubBlocked = true; ++m_hubBlockedCount; ++newly; }
        }
        if (newly && m_hubLogs < kMaxHubLogs) {
            ++m_hubLogs;
            Log("PortKismet: hub uses: " + std::to_string(newly) + " more story/mission use(s) off here (" + std::to_string(m_hubBlockedCount) +
                " in all); a Use press on one asks the host");
        }
    }
    // The Use press (exec input never reaches ProcessEvent: polled, as PortBorrow / PortRevive do).
    const CoopSettings& c = GameState::Get().Settings();
    uint32_t key = c.keyUse.load();
    if (key == kKeyFollowGame) key = PortGame::DefaultUseKey();
    const bool down = Gamepad::KeyDown(key) || PortPad::Single(c.padUse.load());
#if ME_GAME == 1
    // v0.20.31 (ME1 WORKLIST_2026-11-03 F1): ME1's use key is PC_Action, "OnTap 0.3 TapAction | OnHold 0.3 StormOn": a use is a
    // tap (released within 0.35 s); holding it sprints and must not ask the host.
    if (down && !m_hubUseDown) m_hubUseDownMs = now;
    const bool pressed = !down && m_hubUseDown && now - m_hubUseDownMs <= 350.0;
#else
    const bool pressed = down && !m_hubUseDown;
#endif
    m_hubUseDown = down;
    if (m_hubWaiting && now - m_hubWaitSinceMs > (m_hubWaitMs > 0 ? m_hubWaitMs : kClientWaitMs)) {
        m_hubWaiting = false;
        m_hubWaitLine = "The host didn't answer.";
        m_hubAnswerUntilMs = now + kAnswerShowMs;
    }
    if (!m_hubWaiting && !m_hubWaitLine.empty() && now > m_hubAnswerUntilMs) m_hubWaitLine.clear();
    if (!pressed || !me) return;
    // v0.20.31 (F1 ask 1): a press we see and don't send says why (40 lines per world)
    constexpr int kMaxPressLogs = 40;
    if (m_hubWaiting) { if (m_hubPressLogs++ < kMaxPressLogs) Log("PortKismet: Use pressed while waiting for the host's answer: not sent"); return; }
    {   // v0.21.230 (me1-qa 002720: the action key during our copy of the host's Gianna talk asked the host for the same talk again,
        // "the host is busy"): no hub use is asked for while our copy of the host's conversation plays (ambient lines don't count)
        PortGame::ConvState cs;
        if (PortGame::ReadConversation(cs) && cs.active && !cs.ended && PortTalk::Get().HostTalkIs(cs.resRef)) {
            if (m_hubPressLogs++ < kMaxPressLogs) Log("PortKismet: Use pressed during the host's conversation " + std::to_string(cs.resRef) + " (our copy): not sent");
            return;
        }
    }
    UObject* target = PortGame::SelectionTarget();
    if (target) {
        for (auto& e : m_events) {
            if (!e.hubBlocked || !e.evt || !Alive(e)) continue;
            if (Field<UObject*>(e.evt, SeqEvent_Originator) != target && HubTarget(e) != target) continue;
            HubPress(e, "Use key");
            return;
        }
    }
    // v0.20.31 (F1 ask 2): a talk switched off may leave the game nothing to select (no "Talk" prompt): the nearest off NPC talk
    // within 300 units and 40 degrees of where our Shepard faces (not when the selection is something else: a door, a locker)
    // v0.19.53 (ME2 too: the 3 Nov session's A3, Chakwas as Legion: no request and no line at all)
    if (!target || eb.IsA(target, "Pawn")) {
        Entry* best = nullptr;
        float bestD = 300.0f;
        const FVector at = eb.Location(me);
        const float yaw = static_cast<float>(eb.Rotation(me).Yaw) * (3.14159265f / 32768.0f);
        for (auto& e : m_events) {
            if (!e.hubBlocked || !e.isActivate || !e.evt || !Alive(e)) continue;
            AActor* t = HubTarget(e);
            if (!t) continue;
            const FVector d = eb.Location(t) - at;
            const float dist = d.Size2D();
            if (dist > bestD || dist < 1.0f) continue;
            if ((d.X * std::cos(yaw) + d.Y * std::sin(yaw)) / dist < 0.766f) continue;   // cos 40
            best = &e;
            bestD = dist;
        }
        if (best) {
            if (m_hubPressLogs++ < kMaxPressLogs)
                Log("PortKismet: Use pressed (" + KeyName(key) + "): selection " + (target ? eb.FullPath(target, 12) : std::string("none")) +
                    "; taking the off talk " + std::to_string(static_cast<int>(bestD)) + " units in front of us");
            HubPress(*best, "Use key, nearest talk in front");
            return;
        }
    }
#if ME_GAME == 1
    if (AwayUsePress(target)) return;   // v0.21.385
#endif
    // v0.21.38 (ME1 QA 001484: 228 units from Port Hanshan's lift console the client got no selection target at all: an elevator
    // use switched off here leaves its useable unselectable): the nearest host-run elevator within 300 units and 40 degrees in front
    // gets the same notice as a selected one
    if (!target) {
        const FVector at = eb.Location(me);
        const float yaw = static_cast<float>(eb.Rotation(me).Yaw) * (3.14159265f / 32768.0f);
        for (auto& e : m_events) {
            if (!e.hostOnlyBlocked || !e.isElevator || !e.evt || !Alive(e)) continue;
            UObject* orig = Field<UObject*>(e.evt, SeqEvent_Originator);
            if (!orig || !eb.IsLiveObject(orig) || !eb.IsA(orig, "Actor")) continue;
            const FVector d = eb.Location(static_cast<AActor*>(orig)) - at;
            const float dist = d.Size2D();
            if (dist > 300.0f || dist < 1.0f || (d.X * std::cos(yaw) + d.Y * std::sin(yaw)) / dist < 0.766f) continue;
            GameState::Get().SetStatus("The host runs this elevator: ask the host to use it. You ride along when they do.");
            PortGame::ShowNotice("ELEVATOR", "This elevator is the host's to use: when the host rides it, you ride along.", 6000.0);
            if (m_hubPressLogs++ < kMaxPressLogs)
                Log("PortKismet: Use pressed (" + KeyName(key) + "): no selection target; the host-run elevator " + eb.NameWithNumber(orig) + " " +
                    std::to_string(static_cast<int>(dist)) + " units in front of us: told our player it's the host's");
            return;
        }
    }
    if (!target) { if (m_hubPressLogs++ < kMaxPressLogs) Log("PortKismet: Use pressed (" + KeyName(key) + "): the game gives no selection target here and no off talk is in front of us; not sent"); return; }
    // v0.20.88 (the 8 Nov session's elevator): an elevator here is the host's to run (HostOnlyBlockTick); say so instead of nothing
    for (auto& e : m_events) {
        if (!e.hostOnlyBlocked || !e.isElevator || !e.evt || !Alive(e)) continue;
        UObject* orig = Field<UObject*>(e.evt, SeqEvent_Originator);
        if (orig != target) continue;
        GameState::Get().SetStatus("The host runs this elevator: ask the host to use it. You ride along when they do.");
        // v0.21.32 (the 17 Nov B7: "the elevator never arrived for the client"): an on-screen box too, not only the status line
        PortGame::ShowNotice("ELEVATOR", "This elevator is the host's to use: when the host rides it, you ride along.", 6000.0);
        if (m_hubPressLogs++ < kMaxPressLogs) Log("PortKismet: Use pressed on " + eb.FullPath(target, 12) + ": an elevator, the host's to use (" + e.path + ")");
        return;
    }
    if (m_hubPressLogs++ < kMaxPressLogs) {
        // the off uses nearest the target, to see whether a different object stands for the same NPC
        std::string nearby;
        int listed = 0;
        for (auto& e : m_events) {
            if (!e.hubBlocked || !e.evt || !Alive(e) || listed >= 3) continue;
            AActor* t = HubTarget(e, nullptr, true);
            if (!t || !eb.IsA(target, "Actor")) continue;
            const float d = (eb.Location(t) - eb.Location(static_cast<AActor*>(target))).Size();
            if (d > 300.0f) continue;
            char b[32];
            snprintf(b, sizeof(b), " (%.0f units)", d);
            nearby += std::string(listed++ ? ", " : "") + eb.FullPath(t, 12) + b;
        }
        Log("PortKismet: Use pressed on " + eb.FullPath(target, 12) + " (" + eb.Name(eb.ClassOf(target)) + "): no off use of ours belongs to it, so it runs in our game" +
            (nearby.empty() ? std::string() : "; off uses near it: " + nearby));
    }
}

bool PortKismet::HubPress(Entry& e, const char* how) {
    EngineBridge& eb = EngineBridge::Get();
    NetManager& net = NetManager::Get();
    // v0.19.152 (the galaxy map's helm, the user 11 Nov): a press on the galaxy-map console asks for the helm, not for the host's use;
    // on the grant our own map opens (GalaxyUseOpen). Not with `cooptest hub galaxylocal on` (then it is plainly ours).
    if (!m_galaxyLocal && IsGalaxyUse(e)) return PortHelm::Get().ClientPress(e.hash, e.path);
    APawn* me = eb.PlayerPawn();
    UObject* orig = Field<UObject*>(e.evt, SeqEvent_Originator);
    if (AActor* t = me ? HubTarget(e, nullptr, true) : nullptr) {
        const float reach = e.isActivate ? 600.0f : std::max(Field<float>(e.evt, SeqEventUsed_InteractDistance) * 1.5f, 400.0f);
        const float d = (eb.Location(me) - eb.Location(t)).Size();
        if (d > reach) {
            // v0.20.5 (ME1 WORKLIST_2026-10-29 item 3, E24-4a): the line names the room's state here, as the host's "too far" would
            const std::string pkg = PackageOfH(t);
            const int st = eb.StreamingLevelState(pkg);
            if (m_hubLogs++ < kMaxHubLogs)
                Log("PortKismet: hub use " + e.path + " (" + how + "): " + std::to_string(static_cast<int>(d)) + " units from " + eb.FullPath(t, 12) +
                    (st >= 0 ? " (its level " + pkg + " is " + LevelStateText(st) + " here)" : "") + ", not sent (too far)");
            return false;
        }
    }
    KismetUseRequestPacket p{};
    p.flags = kUseFlagHub | kUseFlagPress;
    p.triggerCount = Field<int32_t>(e.evt, SeqEvent_TriggerCount);
    p.pathHash = e.hash;
    CopyToField(p.path, e.path);
    if (orig && eb.IsLiveObject(orig) && !eb.IsPendingKill(orig)) CopyToField(p.originator, eb.FullPath(orig, 12));
    net.SendToHost(CH_WORLD, p, true);
    const double now = EngineBridge::NowMs();
    m_hubWaiting = true;
    m_hubWaitSinceMs = now;
    m_hubWaitMs = kClientWaitMs;
    m_hubWaitHash = e.hash;
    m_hubWaitLine = "Waiting for the host... (" + HubWhat(e) + ")";
    Log("PortKismet: hub use " + e.path + " (" + how + ", " + (e.hubGroup == 3 ? "mission/travel" : "story") + ": " + e.hubWhy +
        "): asked the host to " + HubWhat(e));
    return true;
}

// v0.19.152 (PortHelm): the galaxy-map uses, by the hub sorting's name rule (both ports: ME2 BioD_Nor_103CIC
// Main_Sequence.GalaxyMap.SeqEvent_Used_0 at SFXPointOfInterest_6, tag placu_galaxyMap; ME1 BIOA_NOR10_03_DSG ...Main_Sequence.GalaxyMap...)
bool PortKismet::IsGalaxyUse(Entry& e) {
    if (e.galaxyKnown) return e.isGalaxy;
    EngineBridge& eb = EngineBridge::Get();
    if (!e.isUsed || !e.evt || !Alive(e)) return false;
    std::string text = e.path;
    UObject* orig = Field<UObject*>(e.evt, SeqEvent_Originator);
    if (orig && eb.IsLiveObject(orig)) {
        text += " " + eb.NameWithNumber(orig);
        if (eb.IsA(orig, "Actor")) text += " " + eb.FNameToString(eb.TagOf(static_cast<AActor*>(orig)));
    }
    text = LowerH(text);
    e.isGalaxy = (text.find("galaxymap") != std::string::npos || text.find("galaxy_map") != std::string::npos) && text.find("fake") == std::string::npos;
    e.galaxyKnown = true;
    if (e.isGalaxy) Log("PortKismet: " + e.path + " is a galaxy-map use (the helm decides who opens it)");
    return e.isGalaxy;
}

int PortKismet::GalaxyUseBlock(bool on) {
    int n = 0;
    for (auto& e : m_events) {
        if (!e.evt || !Alive(e) || !IsGalaxyUse(e)) continue;
        uint32_t& flags = Field<uint32_t>(e.evt, SeqEvent_Flags);
        if (on) {
            if (!e.galaxyBlocked) e.galaxyBlocked = (flags & SeqEvent_bEnabled) != 0;   // put back on only what was on
            flags &= ~SeqEvent_bEnabled;
            ++n;
        } else if (e.galaxyBlocked) {
            flags |= SeqEvent_bEnabled;
            e.galaxyBlocked = false;
            ++n;
        }
    }
    return n;
}

bool PortKismet::GalaxyUseOpen(uint32_t useHash) {
    EngineBridge& eb = EngineBridge::Get();
    APawn* me = eb.PlayerPawn();
    Entry* pick = nullptr;
    float best = 1.0e12f;
    for (auto& e : m_events) {
        if (!e.evt || !Alive(e) || !IsGalaxyUse(e)) continue;
        if (useHash && e.hash == useHash) { pick = &e; break; }
        AActor* t = HubTarget(e, nullptr, true);
        const float d = (t && me) ? (eb.Location(me) - eb.Location(t)).Size() : 1.0e11f;
        if (d < best) { best = d; pick = &e; }
    }
    if (!pick) { Log("PortKismet: galaxy map: no galaxy-map use here to open"); return false; }
    Entry& e = *pick;
    e.galaxyOpened = true;
    e.hubGroup = 1;   // ours while we hold the helm: the hub guard leaves it on
    if (e.hubBlocked) { e.hubBlocked = false; if (m_hubBlockedCount > 0) --m_hubBlockedCount; }
    Field<uint32_t>(e.evt, SeqEvent_Flags) |= SeqEvent_bEnabled;
    bool ok = Activate(e, 0, "", me, "the galaxy map's helm is ours");
    Log("PortKismet: galaxy map: " + e.path + (ok ? " fired with our pawn" : " did NOT fire"));
#if ME_GAME == 2
    // v0.21.24 (the 26 Nov ME2 people session, B1: both clients' presses were granted, then "the galaxy map's helm is ours event
    // BioD_Nor_103CIC...GalaxyMap.SeqEvent_Used_0 (outputs 0x0) -> refused", 13 times; the same press opened the map on Runt,
    // 001399): what the game's CheckActivate saw, then the use's "Used" output started directly. SeqEvent_Used_0 has no
    // variable links (BioD_Nor_103CIC #406), so nothing downstream reads its Instigator; its Gate_6 (#307) still keeps a
    // second selection out until the map closes.
    if (!ok && e.evt && Alive(e)) {
        UObject* wi = eb.WorldInfo();
        const float nowT = (wi && eb.IsLiveObject(wi)) ? Field<float>(wi, WorldInfo_TimeSeconds) : -1.0f;
        AController* ctl = me ? eb.ControllerOf(me) : nullptr;
        char st[256];
        snprintf(st, sizeof(st), "enabled %d, count %d of max %d, retrigger %.2f s, last %.2f, now %.2f; instigator %s (controller %s)",
                 (Field<uint32_t>(e.evt, SeqEvent_Flags) & SeqEvent_bEnabled) ? 1 : 0, Field<int32_t>(e.evt, SeqEvent_TriggerCount),
                 Field<int32_t>(e.evt, SeqEvent_MaxTriggerCount), Field<float>(e.evt, SeqEvent_ReTriggerDelay),
                 Field<float>(e.evt, SeqEvent_ActivationTime), nowT, me ? eb.NameWithNumber(me).c_str() : "none",
                 (ctl && eb.IsLiveObject(ctl)) ? eb.Name(eb.ClassOf(ctl)) : "none");
        Log(std::string("PortKismet: galaxy map: the game refused the use: ") + st);
        auto& outs = Field<TArray<uint8_t>>(e.evt, SeqOp_OutputLinks);
        int started = 0;
        if (outs.Data && outs.Count > 0) {
            auto& targets = Field<TArray<uint8_t>>(outs.Data, SeqOutputLink_Links);   // output 0, "Used"
            for (int k = 0; targets.Data && k < std::min(targets.Count, 16); ++k) {
                uint8_t* link = targets.Data + static_cast<size_t>(k) * SeqOutputInputLink_Stride;
                UObject* op = Field<UObject*>(link, SeqOutputInputLink_LinkedOp);
                if (!op || !eb.IsLiveObject(op) || eb.IsPendingKill(op)) continue;
                Parms::ForceActivateInput f{ Field<int32_t>(link, SeqOutputInputLink_InputLinkIdx) };
                if (eb.Call(op, "ForceActivateInput", "SequenceOp", &f)) ++started;
            }
        }
        if (started) {
            ++Field<int32_t>(e.evt, SeqEvent_TriggerCount);
            e.lastCount = Field<int32_t>(e.evt, SeqEvent_TriggerCount);
            ok = true;
        }
        Log("PortKismet: galaxy map: started the use's " + std::to_string(started) + " next op(s) directly" + (ok ? "" : "; the map stays shut"));
    }
    // v0.21.54 (automation round 9 Dec): the 26 Nov B1 fix checked in every run: a granted helm press opens the map (fired or started)
    COOP_EXPECT_MSG(ok, "B1.helm", "the helm press was granted but " + e.path + " neither fired nor started its next ops");
#endif
    return ok;
}

void PortKismet::GalaxyUseRestore() {
    for (auto& e : m_events) {
        if (!e.galaxyOpened) continue;
        e.galaxyOpened = false;
        e.hubGroup = 3;   // the host's again: the guard switches it off within a second
        e.hubWhy = "the galaxy map (the host's; the helm decides)";
    }
}

void PortKismet::HubHandleResult(const HubUseResultPacket& p) {
    const double now = EngineBridge::NowMs();
    const std::string what = p.what;
    if (p.result == HubUseResultCode::Asking) {
        m_hubWaiting = true;
        m_hubWaitSinceMs = now;
        m_hubWaitLine = "Waiting for the host..." + (what.empty() ? std::string() : " (" + what + ")");
        Log("PortKismet: hub use: the host is being asked (" + what + ")");
        return;
    }
    m_hubWaiting = false;
    if (p.result == HubUseResultCode::OpenShop) {   // v0.21.38 (ME1): the shop of the talk we asked for, on our screen
        const bool ok = s_shopOpener && s_shopOpener(what);
        Log("PortKismet: hub use: the host's run of our talk opened the shop " + what + ": " + (ok ? "opened here" : s_shopOpener ? "it didn't open here" : "no shop hook in this game"));
        return;
    }
    m_hubAnswerUntilMs = now + kAnswerShowMs;
    if (p.group == HubUseGroup::Local) {
        // The host sorts it as local: ours to run. Switch it on; the next press runs it here.
        for (auto& e : m_events) {
            if (e.hash != p.pathHash || !e.evt || !Alive(e)) continue;
            e.hubGroup = 1;
            e.hubWhy = "the host sorts it as local";
            if (e.hubBlocked) { e.hubBlocked = false; --m_hubBlockedCount; Field<uint32_t>(e.evt, SeqEvent_Flags) |= SeqEvent_bEnabled; }
        }
        m_hubWaitLine = "Yours to use: press Use again.";
        Log("PortKismet: hub use: the host says " + what + " runs in our own game; switched it on here");
        return;
    }
    m_hubWaitLine = std::string(ResultText(p.result)) + (what.empty() ? "" : ": " + what);
    if (!m_hubWaitLine.empty()) m_hubWaitLine[0] = static_cast<char>(std::toupper(static_cast<unsigned char>(m_hubWaitLine[0])));
    Log("PortKismet: hub use answered: " + std::string(ResultText(p.result)) + " (" + what + ")");
}

void PortKismet::RegisterShopOpener(ShopOpener fn) { s_shopOpener = fn; }

void PortKismet::HubSendResult(uint8_t slot, uint8_t result, uint8_t group, uint32_t hash, const std::string& what) {
    HubUseResultPacket r{};
    r.result = result;
    r.group = group;
    r.pathHash = hash;
    CopyToField(r.what, what);
    NetManager::Get().SendToSlot(slot, CH_WORLD, r, true);
}

void PortKismet::HubHostRequest(uint8_t slot, const KismetUseRequestPacket& p) {
    EngineBridge& eb = EngineBridge::Get();
    const std::string who = "Player " + std::to_string(slot + 1);
    const std::string path = p.path;
    bool missionTalk = false;
#if ME_GAME == 1
    // v0.20.28 (ME1 QA's 000632): in an ME1 mission a client's NPC talk comes this way too (Port Hanshan, the Citadel)
    if (HubActive() && eb.InMission()) {
        Entry* t = Find(p.pathHash, path);
        missionTalk = t && t->isUsed && t->isActivate && t->evt && Alive(*t);
    }
#endif
    if (!missionTalk && (!HubActive() || eb.InMission())) {
        // v0.19.20 (ME2 WORKLIST_2026-10-29 item 1, 000455): after a squad confirm with no mission load (a probe), the squad
        // really follows Shepard on the Normandy, so this world counts as a mission until the next one; say which it is
        Log("PortKismet: " + who + "'s hub use " + path + ": " +
            (eb.InMission() ? std::string("this world counts as a mission (a squad follows Shepard here; a squad confirm without a "
                                          "mission load does that until the next world)")
                            : std::string("hub uses are all local (no session or setting hubUseMode)")) + ": refused");
        HubSendResult(slot, HubUseResultCode::Refused, HubUseGroup::Story, p.pathHash, "");
        return;
    }
    Entry* e = FindOrDup(p.pathHash, path, std::string(p.originator));   // v0.21.27
    if (!e || !e->isUsed || !e->evt || !Alive(*e)) {
        Log("PortKismet: " + who + "'s hub use " + path + ": no such Used event here");
        HubSendResult(slot, HubUseResultCode::NotFound, HubUseGroup::Story, p.pathHash, "");
        return;
    }
    const int g = HubGroupOf(*e);
    const std::string what = HubWhat(*e);
    if (g == 1) {
        Log("PortKismet: " + who + "'s hub use " + path + ": local here (" + e->hubWhy + "): theirs to run");
        HubSendResult(slot, HubUseResultCode::Refused, HubUseGroup::Local, p.pathHash, what);
        return;
    }
#if ME_GAME == 1
    if (e->isActivate && HubKnownAmbient(*e)) {   // v0.20.28: a one-liner (no wheel) played here as ambient
        Log("PortKismet: " + who + "'s hub use " + path + ": an ambient talk here (no wheel): theirs to run");
        HubSendResult(slot, HubUseResultCode::Refused, HubUseGroup::Local, p.pathHash, what);
        return;
    }
    if (e->isActivate) Log("PortKismet: " + who + "'s hub use " + path + ": not known as ambient here (" + HubConvSummary(*e) + ")");
#endif
    if (!(Field<uint32_t>(e->evt, SeqEvent_Flags) & SeqEvent_bEnabled)) {
        Log("PortKismet: " + who + "'s hub use " + path + ": switched off in our game now: refused");
        HubSendResult(slot, HubUseResultCode::Refused, static_cast<uint8_t>(g), p.pathHash, what);
        return;
    }
    const int mode = eb.CurrentGameMode();
    if (m_hubPrompt.open || PortGame::IsConversationMode(mode) || PortGame::IsCinematicMode(mode)) {
        Log("PortKismet: " + who + "'s hub use " + path + ": busy (" + (m_hubPrompt.open ? "another request" : "a scene") + ")");
        HubSendResult(slot, HubUseResultCode::Busy, static_cast<uint8_t>(g), p.pathHash, what);
        return;
    }
    std::string hidden;
    if (!HubEventShown(*e, &hidden)) {   // v0.20.4: its Kismet wouldn't run (P7-8): the host's Shepard has to go there first
        Log("PortKismet: " + who + "'s hub use " + path + ": " + hidden + " (the host's Shepard isn't near it): too far");
        HubSendResult(slot, HubUseResultCode::TooFar, static_cast<uint8_t>(g), p.pathHash, what);
        return;
    }
    APawn* shep = eb.PlayerPawn();
    if (AActor* t = shep ? HubTarget(*e, nullptr, true) : nullptr) {
        const float d = (eb.Location(shep) - eb.Location(t)).Size();
        if (d > kHostReach) {
            Log("PortKismet: " + who + "'s hub use " + path + ": our Shepard is " + std::to_string(static_cast<int>(d)) + " units from it: too far");
            HubSendResult(slot, HubUseResultCode::TooFar, static_cast<uint8_t>(g), p.pathHash, what);
            return;
        }
    }
    m_hubPrompt.open = true;
    m_hubPrompt.slot = slot;
    m_hubPrompt.hash = e->hash;
    m_hubPrompt.path = e->path;
    m_hubPrompt.originator = p.originator;
    m_hubPrompt.what = what;
    m_hubPrompt.startMs = EngineBridge::NowMs();
    m_hubPrompt.holdMs = m_hubPromptHoldMs > 0 ? m_hubPromptHoldMs : kPromptMs;   // v0.20.3: `cooptest hub prompt <s>`
    m_hubAcceptDown = m_hubDeclineDown = true;   // a key already held doesn't answer
    Log("PortKismet: " + who + " wants to " + what + " (" + (g == 3 ? "mission/travel" : "story") + ": " + e->hubWhy + "): asking the host player");
    HubSendResult(slot, HubUseResultCode::Asking, static_cast<uint8_t>(g), p.pathHash, what);
}

bool PortKismet::AskHostPlayer(uint8_t slot, const std::string& what, std::function<void(bool, const char*)> answer) {
    const int mode = EngineBridge::Get().CurrentGameMode();
    if (m_hubPrompt.open || PortGame::IsConversationMode(mode) || PortGame::IsCinematicMode(mode) || !answer) return false;
    m_hubPrompt = HubPromptState{};
    m_hubPrompt.open = true;
    m_hubPrompt.slot = slot;
    m_hubPrompt.what = what;
    m_hubPrompt.startMs = EngineBridge::NowMs();
    m_hubPrompt.holdMs = m_hubPromptHoldMs > 0 ? m_hubPromptHoldMs : kPromptMs;
    m_hubPrompt.custom = std::move(answer);
    m_hubAcceptDown = m_hubDeclineDown = true;   // a key already held doesn't answer
    Log("PortKismet: Player " + std::to_string(slot + 1) + " wants to " + what + ": asking the host player");
    return true;
}

void PortKismet::HubAnswer(bool accept, const char* how) {
    if (!m_hubPrompt.open) return;
    const HubPromptState pr = m_hubPrompt;
    m_hubPrompt = HubPromptState{};
    const std::string who = "Player " + std::to_string(pr.slot + 1);
    if (pr.custom) {   // v0.20.125: AskHostPlayer
        Log("PortKismet: " + who + "'s request to " + pr.what + ": " + (accept ? "accepted" : "declined") + " (" + how + ")");
        pr.custom(accept, how);
        return;
    }
    Entry* e = Find(pr.hash, pr.path);
    const uint8_t g = (e && e->hubGroup) ? static_cast<uint8_t>(e->hubGroup) : HubUseGroup::Story;
    if (!accept) {
        Log("PortKismet: " + who + "'s request to " + pr.what + ": declined (" + how + ")");
        HubSendResult(pr.slot, HubUseResultCode::Declined, g, pr.hash, pr.what);
        return;
    }
    if (!e || !e->evt || !Alive(*e)) {
        Log("PortKismet: " + who + "'s request to " + pr.what + ": accepted, but the event is gone here");
        HubSendResult(pr.slot, HubUseResultCode::NotFound, g, pr.hash, pr.what);
        return;
    }
    std::string hidden;
    if (!HubEventShown(*e, &hidden)) {   // v0.20.4: shown when asked, not now
        Log("PortKismet: " + who + "'s request to " + pr.what + ": accepted (" + how + "), but " + hidden + ": not fired (too far)");
        HubSendResult(pr.slot, HubUseResultCode::TooFar, g, pr.hash, pr.what);
        return;
    }
    const bool ok = Activate(*e, 0, pr.originator, EngineBridge::Get().PlayerPawn(), (who + " hub use (accepted)").c_str());
    Log("PortKismet: " + who + "'s request to " + pr.what + ": accepted (" + how + "), " + (ok ? "fired with our Shepard" : "our game refused it"));
    if (ok) {
        m_hubFiredMs = m_hubAcceptedMs = EngineBridge::NowMs();
        m_hubFiredWhat = who + "'s " + pr.what;
        m_hubFiredMode = EngineBridge::Get().CurrentGameMode();
        m_hubAcceptedSlot = pr.slot;
    }
    HubSendResult(pr.slot, ok ? HubUseResultCode::Accepted : HubUseResultCode::Refused, g, pr.hash, pr.what);
}

uint8_t PortKismet::HubAcceptedFor(double withinMs) const {
    return (m_hubAcceptedMs > 0 && EngineBridge::NowMs() - m_hubAcceptedMs <= withinMs) ? m_hubAcceptedSlot : 0;
}

void PortKismet::HubHostTick(double now) {
    // v0.20.4 (ME1 WORKLIST_2026-10-28 item 3): an accepted use says whether its talk (or scene) started within 8 s
    if (m_hubFiredMs > 0) {
        const int mode = EngineBridge::Get().CurrentGameMode();
        const bool scene = PortGame::IsConversationMode(mode) || PortGame::IsCinematicMode(mode);
        if (scene || now - m_hubFiredMs > 8000.0) {
            Log("PortKismet: " + m_hubFiredWhat + ": " + (scene ? "a conversation or scene started " + std::to_string(static_cast<int>(now - m_hubFiredMs)) +
                " ms after it fired (game mode " + std::to_string(mode) + ")" : "no conversation or scene in 8 s (game mode " + std::to_string(mode) +
                ", was " + std::to_string(m_hubFiredMode) + ")"));
            m_hubFiredMs = 0;
        }
    }
    if (!m_hubPrompt.open) { m_hubAcceptDown = m_hubDeclineDown = false; return; }
    const CoopSettings& c = GameState::Get().Settings();
    // v0.20.66 (D1): Back + D-pad Up accepts, Back + D-pad Down declines, beside the keys
    const bool acc = Gamepad::KeyDown(c.keyHubAccept.load()) || PortPad::Down(PortPad::kUp);
    const bool dec = Gamepad::KeyDown(c.keyHubDecline.load()) || PortPad::Down(PortPad::kDown);
    const bool accPressed = acc && !m_hubAcceptDown, decPressed = dec && !m_hubDeclineDown;
    m_hubAcceptDown = acc;
    m_hubDeclineDown = dec;
    if (!NetManager::Get().IsSlotReady(m_hubPrompt.slot) && !NetManager::Get().IsSimulated()) { HubAnswer(false, "the player left"); return; }
    if (accPressed) { HubAnswer(true, KeyName(c.keyHubAccept.load()).c_str()); return; }
    if (decPressed) { HubAnswer(false, KeyName(c.keyHubDecline.load()).c_str()); return; }
    if (PortSolo::Get().On() && now - m_hubPrompt.startMs >= 1000.0) { HubAnswer(true, "solo test mode: the request is accepted by itself"); return; }
    if (now - m_hubPrompt.startMs > m_hubPrompt.holdMs) {
        const HubPromptState pr = m_hubPrompt;
        m_hubPrompt = HubPromptState{};
        Log("PortKismet: Player " + std::to_string(pr.slot + 1) + "'s request to " + pr.what + ": no answer in " +
            std::to_string(static_cast<int>(pr.holdMs / 1000.0 + 0.5)) + " s");
        if (pr.custom) { pr.custom(false, "no answer"); return; }   // v0.20.125: AskHostPlayer
        HubSendResult(pr.slot, HubUseResultCode::TimedOut, HubUseGroup::Story, pr.hash, pr.what);
    }
}

void PortKismet::FillSnapshot(GameSnapshot& s) const {
    s.hubPrompt.clear();
    s.hubPromptWhat.clear();
    s.hubPromptFrac = -1.0f;
    if (m_hubPrompt.open) {
        const CoopSettings& c = GameState::Get().Settings();
        const double left = std::max(0.0, m_hubPrompt.holdMs - (EngineBridge::NowMs() - m_hubPrompt.startMs));
        s.hubPromptAccept = KeyName(c.keyHubAccept.load()) + " / Back+Up";        // v0.20.66 (D1): the pad's combo on the chip too
        s.hubPromptDecline = KeyName(c.keyHubDecline.load()) + " / Back+Down";
        s.hubPromptWhat = "Player " + std::to_string(m_hubPrompt.slot + 1) + " wants to " + m_hubPrompt.what;
        char tail[96];
        snprintf(tail, sizeof(tail), ": %s accept, %s decline (%d s)", s.hubPromptAccept.c_str(), s.hubPromptDecline.c_str(), static_cast<int>(left / 1000.0 + 0.5));
        s.hubPrompt = s.hubPromptWhat + tail;
        s.hubPromptFrac = static_cast<float>(left / std::max(1.0, m_hubPrompt.holdMs));
    }
    s.hubWaitLine = m_hubWaitLine;
    s.hubWaiting = m_hubWaiting;
}

void PortKismet::ProbeHub(const std::string& args) {
    char cmd[32] = {0}, arg[200] = {0};
    sscanf(args.c_str(), "%31s %199[^\n]", cmd, arg);
    const std::string c = cmd;
    std::string a = LowerH(arg);
    if (c == "galaxylocal") {   // v0.20.119 (R2): "on|off": galaxy-map uses are ours on this client (re-sorted now)
        m_galaxyLocal = a.rfind("on", 0) == 0;
        EngineBridge& eb = EngineBridge::Get();
        int resorted = 0;
        for (auto& e : m_events) {
            if (!e.isUsed || !e.evt || !Alive(e)) continue;
            const std::string why = LowerH(e.hubWhy);
            if (why.find("the galaxy map") == std::string::npos && why.find("galaxymap") == std::string::npos) continue;
            e.hubGroup = 0; e.hubWhy.clear();
            if (e.hubBlocked) { e.hubBlocked = false; --m_hubBlockedCount; Field<uint32_t>(e.evt, SeqEvent_Flags) |= SeqEvent_bEnabled; }
            ++resorted;
            Log("PortKismet: hub galaxylocal: " + e.path + " re-sorted (" + std::to_string(HubGroupOf(e)) + ", " + e.hubWhy + ")");
        }
        (void)eb;
        Log(std::string("PortKismet: hub galaxylocal ") + (m_galaxyLocal ? "on" : "off") + ": " + std::to_string(resorted) + " galaxy-map use(s) re-sorted");
        return;
    }
    // v0.19.15 (P7-5/P7-6: the relay's steps take 10-25 s each, so a 30 s prompt was over before its screenshot and its
    // key): `hold <s>` keeps this request's prompt (req) or wait line (press) up that long, 5-600 s
    double holdMs = 0;
    {
        const size_t h = a.rfind(" hold ");
        const size_t at = (a.rfind("hold ", 0) == 0) ? 0 : (h == std::string::npos ? std::string::npos : h + 1);
        if (at != std::string::npos) {
            holdMs = std::min(600.0, std::max(5.0, atof(a.c_str() + at + 5))) * 1000.0;
            a.erase(at == 0 ? 0 : at - 1);
        }
    }
    EngineBridge& eb = EngineBridge::Get();
    NetManager& net = NetManager::Get();
    if (c == "pawns") { HubPawnCensus(a); return; }
    if (c.empty() || c == "list") {
        if (m_hubCensusMap != eb.MapName()) { m_hubCensusMap = eb.MapName(); HubPawnCensus(""); }
        int shown = 0, groups[4] = {0, 0, 0, 0};
        for (auto& e : m_events) {
            if (!e.isUsed || !e.evt || !Alive(e)) continue;
            const int g = HubGroupOf(e);
            ++groups[g & 3];
            if (!a.empty() && LowerH(e.path).find(a) == std::string::npos) continue;
            if (shown++ >= 40) continue;
            const bool on = (Field<uint32_t>(e.evt, SeqEvent_Flags) & SeqEvent_bEnabled) != 0;
            std::string via, where;
            AActor* t = HubTarget(e, &via, true);
            APawn* me = eb.PlayerPawn();
            if (t) where = " [" + eb.FullPath(t, 12) + ", tag " + eb.FNameToString(eb.TagOf(t)) + ", " +
                           (me ? std::to_string(static_cast<int>((eb.Location(me) - eb.Location(t)).Size())) + " units from us" : std::string("no player pawn")) +
                           (via == "originator" ? "" : ", by " + via) + "]";
            else where = " [" + via + "]";
            Log("PortKismet: hub " + std::string(g == 1 ? "local " : g == 2 ? "story " : "mission ") + e.path + " -> " + HubWhat(e) + " (" + e.hubWhy + ")" +
                (on ? "" : ", off here") + (e.hubBlocked ? ", off by us" : "") + where);
        }
        Log("PortKismet: hub uses here: " + std::to_string(groups[1]) + " local, " + std::to_string(groups[2]) + " story, " + std::to_string(groups[3]) +
            " mission/travel; " + std::to_string(m_hubBlockedCount) + " off by us; " + (eb.InMission() ? (ME_GAME == 1 ? "a mission (only NPC talks sorted in play)" : "a mission (not sorted in play)") : "a hub") +
            (HubActive() ? "" : "; hub sorting is off (no session or setting hubUseMode)"));
        return;
    }
    // v0.20.3 (ME1 WORKLIST_2026-10-27c item 3): a client's `press ... hold <s>` lengthens only its own wait line; the host's
    // prompt for real requests lasts 30 s unless the host runs `cooptest hub prompt <s>` (5-600 s; `off` = 30 s again)
    if (c == "prompt") {
        m_hubPromptHoldMs = (a.empty() || a == "off") ? 0.0 : std::min(600.0, std::max(5.0, atof(a.c_str()))) * 1000.0;
        Log("PortKismet: cooptest hub prompt: the host's prompt for players' requests stays up " +
            std::to_string(static_cast<int>((m_hubPromptHoldMs > 0 ? m_hubPromptHoldMs : kPromptMs) / 1000)) + " s" +
            (net.IsHost() ? "" : " (this game isn't the host: it applies when it hosts)"));
        return;
    }
    if (c == "answer") {
        if (!m_hubPrompt.open) { Log("PortKismet: cooptest hub answer: no request open"); return; }
        HubAnswer(a == "yes" || a == "y" || a == "accept", "cooptest");
        return;
    }
    // v0.19.15 (P7-5: `press jacob` took Dialog_Leading.BioSeqEvt_OnPlayerActivate_3 with no originator, in BioD_Nor_141Jacob,
    // rather than the one on SFXPawn_Jacob_01_0): a match on what it uses wins over a match on its path
    // v0.19.19 (ME2 WORKLIST_2026-10-28 item 2, 000451: after the host's load neither Jacob event resolved its target on the
    // client, so the path match took OnPlayerActivate_3, which has no originator and the host's game refused): every match is
    // ranked: 3 what it uses matches, 2 the path matches and its target is live here, 1 the path matches and it has an
    // originator (the host's game needs one), 0 the path only. The best wins; several matches are logged.
    Entry* found = nullptr;
    int bestScore = -1, matches = 0;
    std::string candidates;
    for (auto& e : m_events) {
        if (!e.isUsed || !e.evt || !Alive(e) || e.localOnly || HubGroupOf(e) < 2) continue;
        const std::string what = HubWhat(e, true);
        int score = -1;
        if (a.empty() || LowerH(what).find(a) != std::string::npos) score = 3;
        else if (LowerH(e.path).find(a) != std::string::npos)
            score = HubTarget(e) ? 2 : Field<UObject*>(e.evt, SeqEvent_Originator) ? 1 : 0;
        if (score < 0) continue;
        ++matches;
        if (candidates.size() < 900) candidates += (candidates.empty() ? " " : "; ") + std::to_string(score) + " " + e.path + " -> " + what;
        if (score > bestScore) { bestScore = score; found = &e; }
    }
    if (matches > 1) Log("PortKismet: cooptest hub " + c + " '" + a + "': " + std::to_string(matches) + " matches (score, use), taking " +
                         (found ? found->path : std::string("none")) + ";" + candidates);
    if (!found) { Log("PortKismet: cooptest hub " + c + ": no story/mission use matching '" + a + "' (see `cooptest hub list`)"); return; }
    if (c == "press") {   // client: our Use press on it
        if (!net.IsClient()) { Log("PortKismet: cooptest hub press: client only (sim client 1)"); return; }
        if (HubPress(*found, "cooptest") && holdMs > 0) {
            m_hubWaitMs = holdMs;
            Log("PortKismet: cooptest hub press: the wait line stays up to " + std::to_string(static_cast<int>(holdMs / 1000)) +
                " s (here only: the host's prompt lasts 30 s unless the host ran `cooptest hub prompt <s>`)");
        }
    } else if (c == "req") {   // host: Player 2's request
        if (!net.IsHost()) { Log("PortKismet: cooptest hub req: host only (sim host 1)"); return; }
        KismetUseRequestPacket p{};
        p.flags = kUseFlagHub | kUseFlagPress;
        p.pathHash = found->hash;
        CopyToField(p.path, found->path);
        if (UObject* o = Field<UObject*>(found->evt, SeqEvent_Originator)) if (eb.IsLiveObject(o)) CopyToField(p.originator, eb.FullPath(o, 12));
        Log("PortKismet: cooptest hub req: as Player 2's request for " + found->path);
        HubHostRequest(1, p);
        if (m_hubPrompt.open && holdMs > 0) {
            m_hubPrompt.holdMs = holdMs;
            Log("PortKismet: cooptest hub req: the prompt stays up to " + std::to_string(static_cast<int>(holdMs / 1000)) + " s");
        }
    } else {
        Log("PortKismet: cooptest hub [list [filter] | press <filter> [hold <s>] (our wait line only) | req <filter> [hold <s>] | prompt <s>|off (host: "
            "real requests' prompt) | pawns [filter] | answer yes|no]");
    }
}

} // namespace ME3Coop
