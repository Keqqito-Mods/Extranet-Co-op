#include "RecipeSteps.hpp"

#include <algorithm>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <sstream>
#include <unordered_map>
#include <unordered_set>
#include <vector>

#include "Core/Log.hpp"
#include "Network/NetManager.hpp"
#include "SdkLayout.hpp"
#include "StateNet.hpp"
#include "CombatSync.hpp"
#include "CutsceneWatch.hpp"
#include "HotbarSync.hpp"
#include "SquadManager.hpp"
#include "WorldSync.hpp"

namespace ME3Coop {
using namespace Sdk;

namespace {
constexpr double kPathEveryMs = 400.0;
constexpr double kBlockedMs = 4000.0;
constexpr float kBlockedUnits = 40.0f;
constexpr float kWaypointReached = 60.0f;

std::string Secs(double ms) { char b[32]; snprintf(b, sizeof(b), "%.1f", ms / 1000.0); return b; }
std::string Lower(std::string s) { for (char& c : s) c = static_cast<char>(tolower(static_cast<unsigned char>(c))); return s; }
std::string Vec(const FVector& v) { char b[64]; snprintf(b, sizeof(b), "(%.0f,%.0f,%.0f)", v.X, v.Y, v.Z); return b; }

int32_t YawTo(const FVector& from, const FVector& to) {
    const FVector d = to - from;
    return static_cast<int32_t>(std::atan2(d.Y, d.X) * (32768.0 / 3.141592653589793)) & 0xFFFF;
}

bool FieldByName(const std::string& name, StateNet::Field& out) {
    for (int f = 1; f <= 14; ++f)
        if (Lower(name) == StateNet::FieldName(static_cast<StateNet::Field>(f))) { out = static_cast<StateNet::Field>(f); return true; }
    return false;
}
} // namespace

RecipeSteps& RecipeSteps::Get() { static RecipeSteps s; return s; }

UObject* RecipeSteps::NearestHostEnemy() {   // as `face nearest` picks it (v0.18.111/112)
    EngineBridge& eb = EngineBridge::Get();
    APawn* me = SquadManager::Get().PossessedPawn() ? SquadManager::Get().PossessedPawn() : eb.PlayerPawn();
    UObject* target = nullptr;
    float best = 1e30f;
    for (auto& [id, pawn] : CombatSync::Get().BuildLocalIndex()) {
        if (!me || !pawn || !eb.IsLiveObject(pawn) || eb.IsDownOrDead(pawn) || eb.IsA(pawn, "SFXPawn_PlayerParty")) continue;
        if (CombatSync::Get().IsOnlyOurs(pawn)) continue;   // v0.21.179 (004126: Trooper_5, hidden and without collision, was "the nearest")
        const float d = (eb.Location(pawn) - eb.Location(me)).Size();
        if (d < best) { best = d; target = pawn; }
    }
    return target;
}

int RecipeSteps::SightHeight(const FVector& from, UObject* target, bool actors, std::string* blockedBy) {
    EngineBridge& eb = EngineBridge::Get();
    UObject* pc = eb.PC();
    if (!pc || !target) return -1;
    static const float ups[] = { 0.0f, 40.0f, 70.0f };
    for (int i = 0; i < 3; ++i) {
        const FVector to = eb.Location(static_cast<AActor*>(target)) + FVector(0.0f, 0.0f, ups[i]);
        Parms::ActorTrace tr{};
        tr.TraceStart = { from.X, from.Y, from.Z };
        tr.TraceEnd = { to.X, to.Y, to.Z };
        tr.bTraceActors = actors ? 1u : 0u;
        if (!eb.Call(pc, "Trace", "Actor", &tr)) return -1;
        UObject* hit = static_cast<UObject*>(tr.ReturnValue);
        if (!hit || hit == target || (FVector(tr.HitLocation.X, tr.HitLocation.Y, tr.HitLocation.Z) - to).Size() < 80.0f) return i;
        if (blockedBy && i == 0) *blockedBy = eb.NameWithNumber(hit);
    }
    return -1;
}

UObject* RecipeSteps::ClearHostEnemy(int* tried) {
    EngineBridge& eb = EngineBridge::Get();
    APawn* me = SquadManager::Get().PossessedPawn() ? SquadManager::Get().PossessedPawn() : eb.PlayerPawn();
    FVector camLoc; FRotator camRot; float fov = 70.0f;
    if (tried) *tried = 0;
    if (!me || !eb.GetCameraPOV(camLoc, camRot, fov)) return nullptr;
    std::vector<std::pair<float, APawn*>> list;
    for (auto& [id, pawn] : CombatSync::Get().BuildLocalIndex()) {
        if (!pawn || !eb.IsLiveObject(pawn) || eb.IsDownOrDead(pawn) || eb.IsA(pawn, "SFXPawn_PlayerParty")) continue;
        if (CombatSync::Get().IsOnlyOurs(pawn)) continue;   // v0.21.179
        list.push_back({ (eb.Location(pawn) - eb.Location(me)).Size(), pawn });
    }
    std::sort(list.begin(), list.end(), [](const auto& a, const auto& b) { return a.first < b.first; });
    int n = 0;
    for (auto& [d, pawn] : list) {
        if (++n > 16) break;
        const FVector to = eb.Location(pawn) - camLoc;
        const float dist = to.Size();
        if (dist < 1.0f) continue;
        const float skip = std::min((eb.Location(me) - camLoc).Size() + 60.0f, dist * 0.5f);
        if (SightHeight(camLoc + to * (skip / dist), pawn, true) >= 0) { if (tried) *tried = n; return pawn; }
    }
    if (tried) *tried = n > 16 ? 16 : n;
    return nullptr;
}

// ---- waitstate ---------------------------------------------------------------------------------------------------------
bool RecipeSteps::CheckConds(const std::string& conds, std::string& failed) {
    EngineBridge& eb = EngineBridge::Get();
    NetManager& net = NetManager::Get();
    std::istringstream in(conds);
    std::string c;
    failed.clear();
    auto fail = [&](const std::string& cond, const std::string& have) { if (!failed.empty()) failed += ", "; failed += cond + " (now " + have + ")"; };
    while (in >> c) {
        const size_t eq = c.find('=');
        const std::string key = Lower(eq == std::string::npos ? c : c.substr(0, eq)), val = eq == std::string::npos ? "" : Lower(c.substr(eq + 1));
        const bool conv = WorldSync::Get().LocalConversationRunning();
        const bool cine = WorldSync::Get().LocalCinematic();
        const bool scene = CutsceneWatch::LocalSceneRunning() || cine;
        if (key == "map") { const std::string m = Lower(eb.MapName()); if (m.find(val) == std::string::npos) fail(c, m); }
        else if (key == "mission") { if (eb.InMission() != (val == "1")) fail(c, eb.InMission() ? "1" : "0"); }
        else if (key == "settled") { if (!eb.WorldSettled() || !eb.InGame()) fail(c, "not settled"); }
        else if (key == "conv") { if (conv != (val == "open")) fail(c, conv ? "open" : "none"); }
        else if (key == "scene") { if (scene != (val == "any")) fail(c, scene ? "any" : "none"); }
        else if (key == "cinematic") { if (cine != (val == "1")) fail(c, cine ? "1" : "0"); }
        else if (key == "mode") { const int m = eb.CurrentGameMode(); if (std::to_string(m) != val) fail(c, std::to_string(m)); }
        else if (key == "possessed") { const bool p = SquadManager::Get().PossessedPawn() != nullptr; if (p != (val == "1")) fail(c, p ? "1" : "0"); }
        else if (key == "control") {
            const bool ours = eb.InGame() && eb.PlayerPawn() && !conv && !scene && !SquadManager::Get().ShouldLockInput() &&
                              !eb.InputLockedByUs() && eb.CurrentGameMode() == 0;
            if (!ours) fail(c, std::string("no:") + (conv ? " conversation" : "") + (scene ? " scene" : "") +
                               (SquadManager::Get().ShouldLockInput() ? " locked" : "") + " mode " + std::to_string(eb.CurrentGameMode()));
        }
        else if (key == "level") {
            const size_t colon = val.find(':');
            const std::string pkg = val.substr(0, colon), want = colon == std::string::npos ? "visible" : val.substr(colon + 1);
            const int st = eb.StreamingLevelState(pkg);
            const char* have = st == 2 ? "visible" : st == 1 ? "loaded" : st == 0 ? "unloaded" : "not a streaming level here";
            const bool ok = want == "visible" ? st == 2 : want == "loaded" ? st >= 1 : want == "unloaded" ? st == 0 : false;
            if (!ok) fail(c, have);
        }
        else if (key == "peers") {
            const int n = static_cast<int>(net.ConnectedClientCount());
            if (!net.IsHost() || std::to_string(n) != val) fail(c, net.IsHost() ? std::to_string(n) : "not hosting");
        }
        else if (key == "joined") { if (!net.IsHandshaken()) fail(c, "not joined"); }
        else fail(c, "unknown condition");
    }
    return failed.empty();
}

void RecipeSteps::WaitState(const std::string& args) {
    const size_t sp = args.find_last_of(' ');
    const std::string conds = sp == std::string::npos ? "" : args.substr(0, sp);
    const double secs = sp == std::string::npos ? 0 : atof(args.c_str() + sp + 1);
    if (conds.empty() || secs <= 0 || secs > 600) { Log("RecipeSteps: waitstate: usage `waitstate <cond> [<cond>...] <seconds 1-600>`; not run: " + args); return; }
    std::string failed;
    if (m_waiting) Log("RecipeSteps: waitstate: replaces the wait for " + m_waitConds);
    m_waiting = true;
    m_waitConds = conds;
    m_waitStartMs = EngineBridge::NowMs();
    m_waitUntilMs = m_waitStartMs + secs * 1000.0;
    Log("RecipeSteps: waitstate " + conds + " (" + std::to_string(static_cast<int>(secs)) + " s)");
    TickWait(m_waitStartMs);
}

void RecipeSteps::TickWait(double now) {
    if (!m_waiting) return;
    std::string failed;
    if (CheckConds(m_waitConds, failed)) {
        m_waiting = false;
        Log("STATE OK " + m_waitConds + " after " + Secs(now - m_waitStartMs) + " s");
    } else if (now >= m_waitUntilMs) {
        m_waiting = false;
        Log("STATE TIMEOUT " + m_waitConds + " after " + Secs(now - m_waitStartMs) + " s: " + failed);
    }
}

// ---- goto --------------------------------------------------------------------------------------------------------------
void RecipeSteps::ReleaseInput() {
    EngineBridge& eb = EngineBridge::Get();
    UObject* pc = eb.PC();
    if (!pc || !eb.IsLiveObject(pc)) return;
    UObject* input = Field<UObject*>(pc, PC_PlayerInput);
    if (input && eb.IsLiveObject(input)) Field<float>(input, PlayerInput_aBaseY) = 0.0f;
}

void RecipeSteps::StartLeg(double now) {
    EngineBridge& eb = EngineBridge::Get();
    const GoLeg& leg = m_goLegs[m_goLeg];
    m_goTarget = leg.target;
    m_goPoint = leg.point;
    m_goLabel = leg.label;
    m_goNextPathMs = 0;
    m_goProgressMs = now;
    m_goProgressAt = eb.PlayerPawn() ? eb.Location(eb.PlayerPawn()) : FVector();
    m_goWaypoint = m_goTarget ? eb.Location(static_cast<AActor*>(m_goTarget)) : m_goPoint;
    m_goHasPath = false;
    m_goVia = nullptr;
    m_goRoute.clear();
    m_goNoPath = 0;
    m_goViaTried = false;
    const FVector goal = m_goWaypoint;
    char line[240];
    snprintf(line, sizeof(line), "RecipeSteps: goto %s%s %s: %.0f units away, radius %.0f", m_goLabel.c_str(),
             m_goLegs.size() > 1 ? (" (leg " + std::to_string(m_goLeg + 1) + " of " + std::to_string(m_goLegs.size()) + ")").c_str() : "",
             Vec(goal).c_str(), (goal - m_goProgressAt).Size(), m_goRadius);
    Log(line);
}

void RecipeSteps::Goto(const std::vector<GoLeg>& legs, float radius, double seconds) {
    EngineBridge& eb = EngineBridge::Get();
    if (m_going) StopGoto("replaced by a new goto");
    std::string all;
    for (const GoLeg& l : legs) all += (all.empty() ? "" : ";") + l.label;
    if (legs.empty()) { Log("GOTO FAILED: no target"); return; }
    if (!eb.PlayerPawn() || !eb.PC()) { Log("GOTO FAILED " + all + ": no pawn or controller"); return; }
    m_going = true;
    m_goFollow = false;
    m_goLegs = legs;
    m_goLeg = 0;
    m_goAll = all;
    m_goRadius = radius > 10.0f ? radius : 150.0f;
    m_goStartMs = EngineBridge::NowMs();
    m_goUntilMs = m_goStartMs + (seconds > 0 ? seconds : 120.0) * 1000.0;
    m_goEpoch = eb.WorldEpoch();
    StartLeg(m_goStartMs);
}

void RecipeSteps::StopGoto(const char* why) {
    if (!m_going) return;
    m_going = false;
    ReleaseInput();
    Log("GOTO STOPPED " + m_goAll + " after " + Secs(EngineBridge::NowMs() - m_goStartMs) + " s (" + why + ")");
}

// ---- goto follow (v0.21.223, me3-qa's Earth plan: the walk behind Anderson, a stunt actor the scenes move) ------------------------
void RecipeSteps::Follow(UObject* target, const std::string& label, float distance, double seconds, Finder find) {
    GoLeg leg;
    leg.target = target;
    leg.label = label;
    Goto({leg}, distance >= 60.0f ? distance : 250.0f, seconds > 0 ? seconds : 600.0);
    if (!m_going) return;
    m_goFollow = true;
    m_goViaTried = true;   // the search for a reachable node only once we are stuck
    m_folNear = m_folHeld = m_folLost = false;
    m_folFind = find;
    m_folFindMs = 0;
    m_folLogs = 0;
}

bool RecipeSteps::FollowTick(double now, APawn* me) {
    EngineBridge& eb = EngineBridge::Get();
    auto note = [&](const std::string& s) { if (++m_folLogs <= 60) Log(s); };
    if (now >= m_goUntilMs) {
        m_going = false;
        ReleaseInput();
        Log("GOTO TIMEOUT follow " + m_goLabel + " after " + Secs(now - m_goStartMs) + " s at " + Vec(eb.Location(me)));
        return false;
    }
    if (!m_goTarget || !eb.IsLiveObject(m_goTarget) || eb.IsPendingKill(m_goTarget)) {
        m_goTarget = nullptr;
        m_goVia = nullptr;
        m_goRoute.clear();
        if (!m_folLost) { m_folLost = true; ReleaseInput(); note("RecipeSteps: follow " + m_goLabel + ": the target is gone; looking for it again"); }
        m_goProgressMs = now;
        if (now < m_folFindMs) return false;
        m_folFindMs = now + 2000.0;
        m_goTarget = m_folFind ? m_folFind(m_goLabel, nullptr) : nullptr;
        if (!m_goTarget) return false;
        m_folLost = m_folNear = false;
        m_goNextPathMs = 0;
        note("RecipeSteps: follow " + m_goLabel + ": found again: " + eb.FullPath(m_goTarget));
    }
    if (WorldSync::Get().LocalCinematic()) {   // a scene has us: no steering, no progress asked
        if (!m_folHeld) { m_folHeld = true; ReleaseInput(); note("RecipeSteps: follow " + m_goLabel + ": holding (cinematic mode)"); }
        m_goProgressMs = now;
        return false;
    }
    if (m_folHeld) { m_folHeld = false; m_goNextPathMs = 0; note("RecipeSteps: follow " + m_goLabel + ": walking again"); }
    const FVector at = eb.Location(me), goal = eb.Location(static_cast<AActor*>(m_goTarget));
    const float left = (goal - at).Size2D();
    if (left <= (m_folNear ? m_goRadius * 1.4f : m_goRadius) && std::fabs(goal.Z - at.Z) < 300.0f) {
        if (!m_folNear) {
            m_folNear = true;
            m_goVia = nullptr;
            m_goRoute.clear();
            ReleaseInput();
            char line[200];
            snprintf(line, sizeof(line), "FOLLOW NEAR %s after %s s: %.0f units from it at %s", m_goLabel.c_str(), Secs(now - m_goStartMs).c_str(), left, Vec(at).c_str());
            note(line);
        }
        m_goProgressMs = now;
        return false;
    }
    if (m_folNear) { m_folNear = false; m_goNextPathMs = 0; m_goProgressAt = at; m_goProgressMs = now; }
    if ((at - m_goProgressAt).Size() < kBlockedUnits && now - m_goProgressMs > kBlockedMs) {
        char line[240];
        snprintf(line, sizeof(line), "FOLLOW STUCK %s after %s s: no progress for %.0f s at %s, %.0f units left; trying on", m_goLabel.c_str(),
                 Secs(now - m_goStartMs).c_str(), kBlockedMs / 1000.0, Vec(at).c_str(), left);
        note(line);
        m_goProgressMs = now;
        m_goVia = nullptr;
        m_goRoute.clear();
        m_goViaTried = false;
        m_goNextPathMs = 0;
    }
    return true;
}

// ---- newgame, charcreate (v0.21.223) -----------------------------------------------------------------------------------
// What SFXGUI_MainMenu_RTT.StartNewGameInternal does (SFXGame.txt #30716). The menu asks CheckCareersMaxedOut and CheckLogin before; we don't.
void RecipeSteps::NewGame(const std::string& args) {
    EngineBridge& eb = EngineBridge::Get();
    UObject* wi = eb.WorldInfo();
    UObject* engine = eb.SfxEngine();
    if (NetManager::Get().IsClient()) { Log("NEWGAME FAILED: on a client"); return; }
    if (Lower(eb.MapName()) != "entrymenu" || eb.AtTitleScreen()) { Log("NEWGAME FAILED: not at the main menu (map " + eb.MapName() + (eb.AtTitleScreen() ? ", title screen" : "") + ")"); return; }
    if (!wi || !engine || !eb.IsA(wi, "BioWorldInfo")) { Log("NEWGAME FAILED: no world or engine"); return; }
    Field<uint32_t>(engine, SFXEngine_FlagsDEC) &= ~SFXEngine_bNewPlayer;
    Parms::RequestStartNewGame p{};
    p.bFemale = Lower(args).rfind("f", 0) == 0 ? 1 : 0;
    const bool female = p.bFemale != 0;
    const bool ok = eb.Call(wi, "RequestStartNewGame", "BioWorldInfo", &p);
    Log(ok ? std::string("NEWGAME ASKED (") + (female ? "female" : "male") + "); character creation (BioP_Char) should load now" : std::string("NEWGAME FAILED: RequestStartNewGame didn't run"));
}

void RecipeSteps::CharCreate(const std::string& args) {
    std::istringstream in(args);
    std::string kind, cls;
    int type = 1, bonus = 0;
    in >> kind >> cls >> type >> bonus;
    if (Lower(kind) != "iconic") { Log("CHARCREATE FAILED: 'charcreate iconic [class] [gametype 0-2] [bonus]' expected"); return; }
    if (NetManager::Get().IsClient()) { Log("CHARCREATE FAILED: on a client"); return; }
    if (args.find_last_not_of(" ") != std::string::npos && in.fail() && !in.eof()) { Log("CHARCREATE FAILED: numbers expected after the class"); return; }
    if (type < 0 || type > 2 || bonus < 0) { Log("CHARCREATE FAILED: gametype 0-2 and a bonus index from 0 expected"); return; }
    m_ccClass = Lower(cls);
    m_ccGameType = type;
    m_ccBonus = bonus;
    m_ccHandler = nullptr;
    m_ccSeenMs = m_ccLookMs = 0;
    m_ccUntilMs = EngineBridge::NowMs() + 90000.0;
    Log("RecipeSteps: charcreate: waiting for the character screen (90 s at most)");
}

void RecipeSteps::TickCharCreate(double now) {
    if (m_ccUntilMs <= 0) return;
    EngineBridge& eb = EngineBridge::Get();
    if (now >= m_ccUntilMs) { m_ccUntilMs = 0; Log("CHARCREATE FAILED: no character screen ready after 90 s (map " + eb.MapName() + ")"); return; }
    if (now < m_ccLookMs) return;
    m_ccLookMs = now + 1000.0;
    UObject* found = nullptr;
    UClass* cls = eb.FindClass("BioSFHandler_NewCharacter");
    TArray<UObject*>* objs = eb.GObjects();
    for (int32_t i = 0; cls && objs && i < objs->Count; ++i) {
        UObject* o = objs->Data[i];
        if (o && eb.IsA(o, cls) && !eb.IsPendingKill(o) && strncmp(eb.Name(o), "Default__", 9) != 0) found = o;
    }
    if (found != m_ccHandler) {
        m_ccHandler = found;
        m_ccSeenMs = now;
        if (found) Log("RecipeSteps: charcreate: the screen is " + eb.NameWithNumber(found) + " (map " + eb.MapName() + ")");
    }
    if (!found || now - m_ccSeenMs < 5000.0) return;
    const bool frontEnd = Field<UObject*>(found, NewCharacter_BioMorphFrontEnd) != nullptr;
    if (!frontEnd && now - m_ccSeenMs < 25000.0) return;   // its face editor still loads
    m_ccUntilMs = 0;
    auto& classes = Field<TArray<UObject*>>(found, NewCharacter_lstSpawnableClasses);
    const int32_t before = Field<int32_t>(found, NewCharacter_nDefaultClass);
    int32_t pick = m_ccClass.empty() ? before : -1;
    std::string list;
    for (int32_t i = 0; classes.Data && i < classes.Count && i < 16; ++i) {
        UObject* c = classes.Data[i];
        const std::string name = c && eb.IsLiveObject(c) ? eb.Name(c) : "none";
        list += (i ? " " : "") + std::to_string(i) + ":" + name;
        if (pick < 0 && name != "none" && Lower(name).find(m_ccClass) != std::string::npos) pick = i;
    }
    if (pick < 0 || pick >= classes.Count || !classes.Data || !classes.Data[pick]) { Log("CHARCREATE FAILED: no class '" + m_ccClass + "' in [" + list + "]"); return; }
    const int32_t talents = Field<TArrayRaw>(found, NewCharacter_UnlockedBonusTalents).Count;
    Log("RecipeSteps: charcreate: classes [" + list + "], picking " + std::to_string(pick) + "; " + std::to_string(talents) + " bonus powers unlocked, asking for " +
        std::to_string(m_ccBonus) + "; game type " + std::to_string(m_ccGameType) + (frontEnd ? "" : "; no face editor object"));
    // lstArguments as the screen sends them: [1] the bonus power's index, [2] the game type. The strings outlive the call.
    static wchar_t s_text[3][12];
    static FStringRaw s_args[3];
    const int values[3] = { 0, m_ccBonus, m_ccGameType };
    for (int i = 0; i < 3; ++i) {
        swprintf(s_text[i], 12, L"%d", values[i]);
        const int32_t len = static_cast<int32_t>(wcslen(s_text[i])) + 1;
        s_args[i] = { s_text[i], len, len };
    }
    Field<int32_t>(found, NewCharacter_nDefaultClass) = pick;
    Parms::NewCharacterHandleEvent p{};
    p.nCommand = 3;
    p.lstArguments = { s_args, 3, 3 };
    const bool ok = eb.Call(found, "HandleEvent", "BioSFHandler_NewCharacter", &p);
    if (eb.IsLiveObject(found) && eb.IsA(found, "BioSFHandler_NewCharacter")) Field<int32_t>(found, NewCharacter_nDefaultClass) = before;
    if (!ok) { Log("CHARCREATE FAILED: HandleEvent didn't run"); return; }
    UObject* engine = eb.SfxEngine();
    UObject* made = engine ? Field<UObject*>(engine, SFXEngine_ProgressPlayer + PlayerInfoEx_CharacterClass) : nullptr;
    Log("CHARCREATE DONE: the new player's class is " + std::string(made && eb.IsLiveObject(made) ? eb.Name(made) : "none") +
        "; a new career was asked for (its folder comes with the first save); next the game asks about the comic: No goes straight to Biop_ProEar, Yes to BioP_DHME2");
}

// v0.21.25 (me3-qa 001886: no path from the KroGru landing to the camp's factory, its level loaded but not visible, so the walk went
// straight and hit a wall): the navigation point nearest the goal, closer to it than we are, that the path network reaches from here.
// v0.21.26 (001902: trying FindPathToward on the 12 nodes nearest the goal found none, all of them past the gap): a breadth-first walk of
// the path network itself (NavigationPoint.PathList reach specs, End) from the nodes around us; the reached node nearest the goal.
UObject* RecipeSteps::NearestReachableNode(const FVector& goal, const FVector& from) {
    EngineBridge& eb = EngineBridge::Get();
    UObject* wi = eb.WorldInfo();
    if (!wi) return nullptr;
    const float ourDist = (goal - from).Size();
    // v0.21.30 (me3-qa 001930: from the KroGru landing the walk reached 47 of 51 nodes; the camp's level was loaded but not visible,
    // so its nodes weren't in WorldInfo's list, and PathNode_75's cross-level spec to the camp had no End actor yet): every loaded
    // NavigationPoint from GObjects, and a spec's End found by its GUID (NavigationPoint.NavGuid) when the pointer is empty.
    std::vector<UObject*> all;
    struct GuidKey { uint32_t a, b, c, d; bool operator==(const GuidKey& o) const { return a == o.a && b == o.b && c == o.c && d == o.d; } };
    struct GuidHash { size_t operator()(const GuidKey& g) const { return g.a ^ (g.b * 31u) ^ (g.c * 131u) ^ (g.d * 1031u); } };
    std::unordered_map<GuidKey, UObject*, GuidHash> byGuid;
    if (UClass* navCls = eb.FindClass("NavigationPoint")) {
        TArray<UObject*>* objs = eb.GObjects();
        for (int32_t i = 0; objs && i < objs->Count && all.size() < 30000; ++i) {
            UObject* o = objs->Data[i];
            if (!o || !eb.IsA(o, navCls) || eb.IsPendingKill(o) || strncmp(eb.Name(o), "Default__", 9) == 0) continue;
            all.push_back(o);
            const GuidKey g = Field<GuidKey>(o, NavPoint_NavGuid);
            if (g.a | g.b | g.c | g.d) byGuid.emplace(g, o);
        }
    }
    if (all.empty())
        for (UObject* n = Field<UObject*>(wi, WorldInfo_NavigationPointList); n && all.size() < 30000; n = Field<UObject*>(n, NavPoint_nextNavigationPoint)) {
            if (!eb.IsLiveObject(n)) break;
            all.push_back(n);
        }
    // seeds: the nodes within 500 units of us, else the 3 nearest
    std::vector<std::pair<float, UObject*>> byUs;
    for (UObject* n : all) byUs.emplace_back((eb.Location(static_cast<AActor*>(n)) - from).Size(), n);
    std::sort(byUs.begin(), byUs.end(), [](const auto& a, const auto& b) { return a.first < b.first; });
    std::unordered_set<UObject*> seen;
    std::vector<UObject*> queue;
    std::unordered_map<UObject*, UObject*> parent;   // v0.21.28: the route the walk found
    for (size_t i = 0; i < byUs.size() && (byUs[i].first < 500.0f || i < 3); ++i) { seen.insert(byUs[i].second); queue.push_back(byUs[i].second); }
    UObject* best = nullptr;
    float bestD = ourDist - 200.0f;
    for (size_t q = 0; q < queue.size() && q < 30000; ++q) {
        UObject* n = queue[q];
        const float d = (eb.Location(static_cast<AActor*>(n)) - goal).Size();
        if (d < bestD) { bestD = d; best = n; }
        auto& specs = Field<TArray<UObject*>>(n, NavPoint_PathList);
        for (int i = 0; specs.Data && i < specs.Count && i < 64; ++i) {
            UObject* spec = specs.Data[i];
            if (!spec || !eb.IsLiveObject(spec)) continue;
            UObject* end = Field<UObject*>(spec, ReachSpec_EndActor);
            if (!end) {   // v0.21.30: a cross-level End not fixed up yet
                const GuidKey g = Field<GuidKey>(spec, ReachSpec_EndGuid);
                auto it = (g.a | g.b | g.c | g.d) ? byGuid.find(g) : byGuid.end();
                if (it != byGuid.end()) end = it->second;
            }
            if (!end || !eb.IsLiveObject(end) || !seen.insert(end).second) continue;
            parent[end] = n;
            queue.push_back(end);
        }
    }
    char line[220];
    snprintf(line, sizeof(line), "RecipeSteps: goto: the path network reaches %zu of %zu nodes from here; nearest to the goal %.0f units from it%s",
             queue.size(), all.size(), best ? bestD : -1.0f, best ? "" : " (none nearer than we are)");
    Log(line);
    // v0.21.28 (me3-qa 001922: "heading for the nearest reachable node PathNode_12", then BLOCKED against a container: the walk went
    // straight at it): we follow the route this walk found, node by node, not the engine's path search
    m_goRoute.clear();
    for (UObject* n = best; n && m_goRoute.size() < 512; ) {
        m_goRoute.push_back(n);
        auto it = parent.find(n);
        n = it == parent.end() ? nullptr : it->second;
    }
    std::reverse(m_goRoute.begin(), m_goRoute.end());
    return best;
}

void RecipeSteps::TickGoto(double now) {
    if (!m_going) return;
    EngineBridge& eb = EngineBridge::Get();
    APawn* me = eb.PlayerPawn();
    UObject* pc = eb.PC();
    if (eb.WorldEpoch() != m_goEpoch) { m_going = false; Log("GOTO STOPPED " + m_goAll + " (a new world)"); return; }
    if (!me || !pc) { m_going = false; Log("GOTO STOPPED " + m_goAll + " (no pawn or controller)"); return; }
    if (m_goFollow && !FollowTick(now, me)) return;   // v0.21.223
    if (m_goTarget && !eb.IsLiveObject(m_goTarget)) { m_going = false; ReleaseInput(); Log("GOTO STOPPED " + m_goAll + " (the target " + m_goLabel + " is gone)"); return; }
    if (m_goVia && !eb.IsLiveObject(m_goVia)) m_goVia = nullptr;
    const FVector at = eb.Location(me);
    const FVector goal = m_goTarget ? eb.Location(static_cast<AActor*>(m_goTarget)) : m_goPoint;
    const float left = (goal - at).Size2D();
    if (left <= m_goRadius && std::fabs(goal.Z - at.Z) < 300.0f) {
        if (m_goLeg + 1 < m_goLegs.size()) {
            Log("GOTO LEG " + m_goLabel + " reached after " + Secs(now - m_goStartMs) + " s");
            ++m_goLeg;
            StartLeg(now);
            return;
        }
        m_going = false;
        ReleaseInput();
        char line[240];
        snprintf(line, sizeof(line), "GOTO ARRIVED %s after %s s: %.0f units from it at %s", m_goAll.c_str(), Secs(now - m_goStartMs).c_str(), left, Vec(at).c_str());
        Log(line);
        return;
    }
    if (now >= m_goUntilMs) {
        m_going = false;
        ReleaseInput();
        char line[260];
        snprintf(line, sizeof(line), "GOTO TIMEOUT %s after %s s: %.0f units left to %s at %s", m_goAll.c_str(), Secs(now - m_goStartMs).c_str(), left,
                 m_goLabel.c_str(), Vec(at).c_str());
        Log(line);
        return;
    }
    if ((at - m_goProgressAt).Size() >= kBlockedUnits) { m_goProgressAt = at; m_goProgressMs = now; }
    else if (now - m_goProgressMs > kBlockedMs) {
        m_going = false;
        ReleaseInput();
        char line[300];
        snprintf(line, sizeof(line), "GOTO BLOCKED %s after %s s: no progress for %.0f s at %s, %.0f units left to %s (heading for %s, %s)",
                 m_goAll.c_str(), Secs(now - m_goStartMs).c_str(), kBlockedMs / 1000.0, Vec(at).c_str(), left, m_goLabel.c_str(), Vec(m_goWaypoint).c_str(),
                 m_goVia ? "a reachable node near it" : m_goHasPath ? "a path node" : "straight, no path");
        Log(line);
        return;
    }
    // the next waypoint along the path network (toward the goal, or toward the reachable node near it)
    if (m_goVia && (eb.Location(static_cast<AActor*>(m_goVia)) - at).Size2D() < kWaypointReached * 2) {
        Log("RecipeSteps: goto " + m_goLabel + ": reached the node near it; asking for a path to it again");
        m_goVia = nullptr;
        m_goRoute.clear();
        m_goViaTried = false;
        m_goNoPath = 0;
        m_goNextPathMs = 0;
    }
    bool onRoute = false;   // v0.21.28: the node phase follows its own route
    if (m_goVia) {
        while (!m_goRoute.empty() && (!eb.IsLiveObject(m_goRoute.front()) ||
               ((eb.Location(static_cast<AActor*>(m_goRoute.front())) - at).Size2D() < kWaypointReached * 1.5f &&
                std::fabs(eb.Location(static_cast<AActor*>(m_goRoute.front())).Z - at.Z) < 250.0f)))
            m_goRoute.erase(m_goRoute.begin());
        if (!m_goRoute.empty()) {
            m_goWaypoint = eb.Location(static_cast<AActor*>(m_goRoute.front()));
            m_goHasPath = true;
            onRoute = true;
        }
    }
    if (!onRoute && (now >= m_goNextPathMs || (m_goWaypoint - at).Size2D() < kWaypointReached)) {
        m_goNextPathMs = now + kPathEveryMs;
        void* next = nullptr;
        if (m_goVia || m_goTarget) {
            Parms::ControllerFindPathToward p{};
            p.anActor = m_goVia ? m_goVia : m_goTarget;
            p.bReturnPartial = 1;
            if (eb.Call(pc, "FindPathToward", "Controller", &p)) next = p.ReturnValue;
        } else {
            Parms::ControllerFindPathTo p{};
            p.aPoint = { m_goPoint.X, m_goPoint.Y, m_goPoint.Z };
            p.bReturnPartial = 1;
            if (eb.Call(pc, "FindPathTo", "Controller", &p)) next = p.ReturnValue;
        }
        const bool wasPath = m_goHasPath;
        if (next && eb.IsLiveObject(static_cast<UObject*>(next)) && next != m_goTarget) {
            m_goWaypoint = eb.Location(static_cast<AActor*>(next));
            m_goHasPath = true;
            m_goNoPath = 0;
        } else {
            m_goWaypoint = m_goVia ? eb.Location(static_cast<AActor*>(m_goVia)) : goal;
            m_goHasPath = false;
            if (!m_goVia && ++m_goNoPath >= 2 && !m_goViaTried) {
                m_goViaTried = true;
                m_goVia = NearestReachableNode(goal, at);
                if (m_goVia) {
                    char line[240];
                    snprintf(line, sizeof(line), "RecipeSteps: goto %s: no path to it; heading for the nearest reachable node %s, %.0f units from it, along %zu nodes",
                             m_goLabel.c_str(), eb.NameWithNumber(m_goVia).c_str(), (eb.Location(static_cast<AActor*>(m_goVia)) - goal).Size(), m_goRoute.size());
                    Log(line);
                    m_goNextPathMs = 0;
                } else Log("RecipeSteps: goto " + m_goLabel + ": no path to it and no reachable node nearer to it; straight on");
            }
        }
        if (wasPath != m_goHasPath && !m_goVia) Log(std::string("RecipeSteps: goto ") + m_goLabel + (m_goHasPath ? ": following the path network" : ": no path node ahead; straight on"));
    }
    // steer: our pawn and the view face the waypoint; the forward axis held as by the W key
    const int32_t yaw = YawTo(at, m_goWaypoint);
    Field<FRotator>(me, Actor_Rotation) = FRotator(0, yaw, 0);
    FRotator view = Field<FRotator>(pc, Actor_Rotation);
    view.Yaw = yaw;
    Field<FRotator>(pc, Actor_Rotation) = view;
    UObject* input = Field<UObject*>(pc, PC_PlayerInput);
    if (input && eb.IsLiveObject(input)) Field<float>(input, PlayerInput_aBaseY) = 1.0f;
}

// ---- shoot -------------------------------------------------------------------------------------------------------------
void RecipeSteps::Shoot(UObject* target, const std::string& label, double ms) {
    EngineBridge& eb = EngineBridge::Get();
    UObject* pc = eb.PC();
    if (!target || !pc || !eb.PlayerPawn()) { Log("SHOOT FAILED " + label + ": no target, pawn or controller"); return; }
    if (WorldSync::Get().LocalCinematic()) { Log("SHOOT FAILED " + label + ": in cinematic mode (the game ignores StartFire)"); return; }
    if (m_shooting) { Parms::PCFire f{0}; eb.Call(pc, "StopFire", "PlayerController", &f); }
    m_shooting = true;
    m_shootTarget = target;
    m_shootLabel = label;
    m_shootStartMs = EngineBridge::NowMs();
    m_shootUntilMs = m_shootStartMs + (ms >= 100 && ms <= 30000 ? ms : 1500.0);
    const bool pawnTarget = eb.IsA(target, "Pawn");
    m_shootHealth0 = pawnTarget ? eb.GetHealth(static_cast<APawn*>(target)) : -1.0f;
    m_shootShields0 = pawnTarget ? eb.GetShields(static_cast<APawn*>(target)) : -1.0f;
    m_shootPresses = 1;
    m_shootPressMs = m_shootStartMs;
    m_shootHitLogged = false;
    m_shootRayLogs = 0;
    // v0.21.123 (003496: 7 rounds at a host enemy's copy, its health 646 -> 646, no damage report): the target's damage gate,
    // and its LastHitBy cleared so SHOOT DONE can tell "no round reached it" from "hit, no damage"
    if (pawnTarget && eb.IsA(target, "BioPawn")) {
        APawn* t = static_cast<APawn*>(target);
        UObject* ctrl = Field<UObject*>(t, Pawn_Controller);
        if (ctrl && !(eb.IsLiveObject(ctrl) && eb.IsA(ctrl, "Controller"))) ctrl = nullptr;
        UObject* vol = Field<UObject*>(t, Actor_PhysicsVolume);
        if (vol && !(eb.IsLiveObject(vol) && eb.IsA(vol, "PhysicsVolume"))) vol = nullptr;
        const uint32_t af = Field<uint32_t>(t, Actor_Flags260);
        Log(std::string("RecipeSteps: shoot ") + label + ": target " + eb.NameWithNumber(t) + " " +
            std::to_string(static_cast<int>((eb.Location(t) - eb.Location(eb.PlayerPawn())).Size())) + " units away; can be damaged " +
            ((af & Actor_bCanBeDamaged) ? "yes" : "NO") + ", collide actors " + ((af & Actor_bCollideActors) ? "yes" : "NO") +
            ", plot protected " + ((Field<uint32_t>(t, BioPawn_FlagsE1C) & BioPawn_bPlotProtected) ? "YES" : "no") +
            ", god mode " + (ctrl && (Field<uint32_t>(ctrl, Controller_Flags47C) & Controller_bGodMode) ? "ON" : "off") +
            ", neutral zone " + (vol && (Field<uint32_t>(vol, PhysicsVolume_Flags300) & PhysicsVolume_bNeutralZone) ? "YES" : "no"));
        Field<UObject*>(t, Pawn_LastHitBy) = nullptr;
    }
    // v0.21.124 (003501: the host's own shoot put a bullet hole in the wall in front of it): what lies between the camera and
    // the target's middle, from just past our own body (Actor.Trace on the PC, actors too)
    // v0.21.125 (003503: a crate hid all but the trooper's head): the middle, then 40 and 70 units up (chest, head); the first
    // height in sight is where we aim; none in sight: the middle, logged as blocked
    m_shootAimZ = 0.0f;
    for (float up : { 0.0f, 40.0f, 70.0f }) {
        FVector camLoc; FRotator camRot; float fov = 70.0f;
        APawn* self = eb.PlayerPawn();
        if (eb.GetCameraPOV(camLoc, camRot, fov) && self) {
            const FVector mid = eb.Location(static_cast<AActor*>(target)) + FVector(0.0f, 0.0f, up);
            const FVector to = mid - camLoc;
            const float dist = to.Size();
            if (dist > 1.0f) {
                const float skip = std::min((eb.Location(self) - camLoc).Size() + 60.0f, dist * 0.5f);
                const FVector from = camLoc + to * (skip / dist);
                Parms::ActorTrace tr{};
                tr.TraceStart = { from.X, from.Y, from.Z };
                tr.TraceEnd = { mid.X, mid.Y, mid.Z };
                tr.bTraceActors = 1;
                std::string what;
                bool clear = false;
                if (!eb.Call(pc, "Trace", "Actor", &tr)) what = "trace failed";
                else if (!tr.ReturnValue) { what = "clear (nothing hit)"; clear = true; }
                else {
                    UObject* hit = static_cast<UObject*>(tr.ReturnValue);
                    const float at = (FVector(tr.HitLocation.X, tr.HitLocation.Y, tr.HitLocation.Z) - camLoc).Size();
                    clear = hit == target;
                    what = clear ? "clear (the trace hits the target)"
                                 : "BLOCKED by " + eb.NameWithNumber(hit) + " at " + std::to_string(static_cast<int>(at)) + " units";
                }
                Log("RecipeSteps: shoot " + label + ": line of sight from the camera to the target" +
                    (up > 0.0f ? " +" + std::to_string(static_cast<int>(up)) : std::string()) + " (" + std::to_string(static_cast<int>(dist)) +
                    " units): " + what);
                if (clear) { m_shootAimZ = up; break; }
            }
        }
    }
    TickShoot(m_shootStartMs);   // aim first
    Parms::PCFire f{0};
    const bool ok = eb.Call(pc, "StartFire", "PlayerController", &f);
    Log("RecipeSteps: shoot " + label + ": StartFire " + (ok ? "called" : "FAILED") + ", until it dies or " + Secs(m_shootUntilMs - m_shootStartMs) + " s");
    if (!ok) m_shooting = false;
}

void RecipeSteps::TickShoot(double now) {
    if (!m_shooting) return;
    EngineBridge& eb = EngineBridge::Get();
    APawn* me = eb.PlayerPawn();
    UObject* pc = eb.PC();
    const bool live = m_shootTarget && eb.IsLiveObject(m_shootTarget) && !eb.IsPendingKill(m_shootTarget);
    const bool dead = !live || (eb.IsA(m_shootTarget, "Pawn") && eb.IsDownOrDead(static_cast<APawn*>(m_shootTarget)));
    if (dead || now >= m_shootUntilMs || !me || !pc) {
        m_shooting = false;
        if (pc) { Parms::PCFire f{0}; eb.Call(pc, "StopFire", "PlayerController", &f); }
        // v0.21.122 (003490): how many presses, and the target's health and shields here before and after (a client's copy is
        // snapped to the host's numbers each snapshot, so "after" may already be the host's)
        std::string hp;
        if (live && m_shootHealth0 >= 0 && eb.IsA(m_shootTarget, "Pawn")) {
            APawn* t = static_cast<APawn*>(m_shootTarget);
            char buf[120];
            snprintf(buf, sizeof(buf), "; target here %.0f/%.0f -> %.0f/%.0f", m_shootHealth0, m_shootShields0, eb.GetHealth(t), eb.GetShields(t));
            hp = buf;
            UObject* by = Field<UObject*>(t, Pawn_LastHitBy);
            hp += std::string("; hit by us: ") + (m_shootHitLogged ? "yes" : (by ? "no (by " + eb.NameWithNumber(by) + ")" : "no"));
        }
        Log("SHOOT DONE " + m_shootLabel + " after " + Secs(now - m_shootStartMs) + " s (" + (dead ? (live ? "dead" : "gone") : "time") + "; " +
            std::to_string(m_shootPresses) + " fire presses" + hp + ")");
        return;
    }
    if (!m_shootHitLogged && live && eb.IsA(m_shootTarget, "Pawn") && Field<UObject*>(m_shootTarget, Pawn_LastHitBy) == pc) {
        m_shootHitLogged = true;
        char buf[160];
        snprintf(buf, sizeof(buf), "RecipeSteps: shoot %s: a round hit %s after %.2f s (health/shields here %.0f/%.0f)", m_shootLabel.c_str(),
                 eb.NameWithNumber(m_shootTarget).c_str(), (now - m_shootStartMs) / 1000.0, eb.GetHealth(static_cast<APawn*>(m_shootTarget)),
                 eb.GetShields(static_cast<APawn*>(m_shootTarget)));
        Log(buf);
    }
    // v0.21.122 (003490: Garrus's rifle fired 1 round in 2.5 s): press again every 0.35 s, as a player taps a semi-automatic gun
    if (now - m_shootPressMs >= 350.0) {
        Parms::PCFire f{0};
        eb.Call(pc, "StopFire", "PlayerController", &f);
        Parms::PCFire g{0};
        eb.Call(pc, "StartFire", "PlayerController", &g);
        m_shootPressMs = now;
        ++m_shootPresses;
    }
    // aim: the view at the target's middle (a pawn) or its origin
    // v0.21.126 (003507: the crosshair sat beside a Centurion 278 units away): rounds leave along the camera's ray, and the
    // over-the-shoulder camera sits off to the side of the body, so the view now points from the camera's own location (last
    // frame's; it converges within a few ticks); no camera: from the body as before
    const FVector to = eb.Location(static_cast<AActor*>(m_shootTarget)) + FVector(0.0f, 0.0f, m_shootAimZ);
    FVector camLoc; FRotator camRot; float fov = 70.0f;
    const bool cam = eb.GetCameraPOV(camLoc, camRot, fov);
    const FVector at = cam ? camLoc : eb.Location(me);
    const FVector d = to - at;
    const int32_t yaw = YawTo(at, to);
    const float up = cam ? d.Z : d.Z - 60.0f + (eb.IsA(m_shootTarget, "Pawn") ? 0.0f : 30.0f);
    const int32_t pitch = static_cast<int32_t>(std::atan2(up, d.Size2D()) * (32768.0 / 3.141592653589793)) & 0xFFFF;
    Field<FRotator>(me, Actor_Rotation) = FRotator(0, YawTo(eb.Location(me), to), 0);
    Field<FRotator>(pc, Actor_Rotation) = FRotator(pitch, yaw, 0);
    // the camera's actual view ray at the 2nd and 5th press: what it hits first, and how far the target point is off it
    if (cam && m_shootRayLogs < 2 && m_shootPresses == (m_shootRayLogs == 0 ? 2 : 5)) {
        ++m_shootRayLogs;
        const double k = 6.283185307179586 / 65536.0;
        const double P = camRot.Pitch * k, Y = camRot.Yaw * k;
        const FVector dir(static_cast<float>(std::cos(P) * std::cos(Y)), static_cast<float>(std::cos(P) * std::sin(Y)), static_cast<float>(std::sin(P)));
        const float dist = d.Size();
        const float along = d.X * dir.X + d.Y * dir.Y + d.Z * dir.Z;
        const FVector closest = camLoc + dir * along;
        const float miss = (to - closest).Size();
        const float skip = std::min((eb.Location(me) - camLoc).Size() + 60.0f, dist * 0.5f);
        const FVector from = camLoc + dir * skip, end = camLoc + dir * (dist + 300.0f);
        Parms::ActorTrace tr{};
        tr.TraceStart = { from.X, from.Y, from.Z };
        tr.TraceEnd = { end.X, end.Y, end.Z };
        tr.bTraceActors = 1;
        std::string what;
        if (!eb.Call(pc, "Trace", "Actor", &tr)) what = "trace failed";
        else if (!tr.ReturnValue) what = "nothing";
        else {
            UObject* hit = static_cast<UObject*>(tr.ReturnValue);
            what = (hit == m_shootTarget ? std::string("THE TARGET") : eb.NameWithNumber(hit)) + " at " +
                   std::to_string(static_cast<int>((FVector(tr.HitLocation.X, tr.HitLocation.Y, tr.HitLocation.Z) - camLoc).Size())) + " units";
        }
        char buf[200];
        snprintf(buf, sizeof(buf), "RecipeSteps: shoot %s: press %d: the view ray hits %s; the aim point is %.0f units off the ray (%.0f away)",
                 m_shootLabel.c_str(), m_shootPresses, what.c_str(), miss, dist);
        Log(buf);
    }
}

// ---- expect ------------------------------------------------------------------------------------------------------------
void RecipeSteps::Expect(const std::string& args) {
    std::istringstream in(args);
    std::string row, name, fieldName;
    in >> row;
    bool peer = false;
    in >> name;
    if (name == "peer") { peer = true; in >> name; }
    in >> fieldName;
    std::vector<long> want;
    long v;
    while (in >> v) want.push_back(v);
    StateNet::Field f;
    if (row.empty() || name.empty() || !FieldByName(fieldName, f) || want.empty() || want.size() > 3) {
        Log("RecipeSteps: expect: usage `expect <row> [peer] <name> <field> <a> [<b> [<c>]]`; not run: " + args);
        return;
    }
    int32_t have[3] = {0, 0, 0};
    const int peerIdx = NetManager::Get().IsHost() ? 1 : static_cast<int>(kSlotHost);
    const bool got = peer ? StateNet::PeerValue(peerIdx, name, f, have) : StateNet::OwnValue(name, f, have);
    std::string what = (peer ? "peer " : "") + name + " " + fieldName;
    std::string haveText = got ? std::string() : std::string("missing");   // v0.21.25 (me3-qa 001886): as many values as asked for
    for (size_t i = 0; got && i < want.size(); ++i) haveText += (i ? "," : "") + std::to_string(have[i]);
    std::string wantText;
    for (size_t i = 0; i < want.size(); ++i) wantText += (i ? "," : "") + std::to_string(want[i]);
    bool ok = got;
    if (got) {
        if (f == StateNet::Field::Location && want.size() == 3) {
            const double dx = double(have[0]) - want[0], dy = double(have[1]) - want[1], dz = double(have[2]) - want[2];
            ok = dx * dx + dy * dy + dz * dz <= double(StateNet::kLocationTolerance) * StateNet::kLocationTolerance;
        } else if (f == StateNet::Field::Health) {
            ok = std::labs(have[0] - want[0]) <= StateNet::kHealthTolerance;
        } else {
            for (size_t i = 0; i < want.size(); ++i) if (have[i] != want[i]) ok = false;
        }
    } else if (f == StateNet::Field::Present && want[0] == 0) ok = true;   // "not present" is what we wanted
    Log(std::string(ok ? "EXPECT OK " : "EXPECT FAIL ") + row + " " + what + " want=" + wantText + " have=" + haveText);
}

// ---- wheel (v0.21.25) --------------------------------------------------------------------------------------------------
namespace {
constexpr uint8_t kModeCommand = 5;   // EGameModes 5 Command: the PC power wheel (SFXGame.txt SFXGameModeBase.EnterCommandMenu)
UObject* GameMode(EngineBridge& eb, int index) {
    UObject* pc = eb.PC();
    if (!pc || !eb.IsA(pc, "BioPlayerController")) return nullptr;
    UObject* mgr = Field<UObject*>(pc, BioPC_GameModeManager2);
    if (!mgr || !eb.IsLiveObject(mgr)) return nullptr;
    auto& modes = Field<TArray<UObject*>>(mgr, GameModeManager_GameModes);
    if (index < 0 || !modes.Data || index >= modes.Count) return nullptr;
    UObject* m = modes.Data[index];
    return m && eb.IsLiveObject(m) ? m : nullptr;
}
} // namespace

void RecipeSteps::Wheel(const std::string& power) {
    EngineBridge& eb = EngineBridge::Get();
    if (power.empty()) { Log("RecipeSteps: wheel: usage `wheel <power name part|slot 1-8>`"); return; }
    if (m_wheelStep) { Log("WHEEL FAILED " + power + ": the wheel step for " + m_wheelPower + " is still running"); return; }
    const int mode = eb.CurrentGameMode();
    UObject* current = GameMode(eb, mode);
    if (!eb.PlayerPawn() || !current) { Log("WHEEL FAILED " + power + ": no pawn or game mode (mode " + std::to_string(mode) + ")"); return; }
    m_wheelPower = power;
    m_wheelPicked.clear();
    m_wheelStartMs = m_wheelStepMs = EngineBridge::NowMs();
    m_wheelStep = 1;
    const bool ok = eb.Call(current, "EnterCommandMenu", "SFXGameModeBase", nullptr);   // the wheel key's exec (PC_EnterCommandMenu)
    Log("RecipeSteps: wheel " + power + ": EnterCommandMenu on " + eb.Name(eb.ClassOf(current)) + (ok ? " called" : " FAILED") + " (game mode " + std::to_string(mode) + ")");
    if (!ok) { m_wheelStep = 0; Log("WHEEL FAILED " + power + ": EnterCommandMenu didn't run"); }
}

void RecipeSteps::TickWheel(double now) {
    if (!m_wheelStep) return;
    EngineBridge& eb = EngineBridge::Get();
    const int mode = eb.CurrentGameMode();
    auto fail = [&](const std::string& why) {
        if (mode == kModeCommand) if (UObject* cmd = GameMode(eb, kModeCommand)) eb.Call(cmd, "ExitCommandMenu", "SFXGameModeCommand", nullptr);
        m_wheelStep = 0;
        Log("WHEEL FAILED " + m_wheelPower + ": " + why);
    };
    if (m_wheelStep == 1) {   // opening: the game mode turns to Command, the wheel's icons come up
        if (mode != kModeCommand) {
            if (now - m_wheelStepMs > 2000.0) fail("the wheel didn't open (game mode " + std::to_string(mode) + "; combat off, a transition or no wheel here)");
            return;
        }
        if (now - m_wheelStepMs < 400.0) return;   // let the wheel set up its icons
        UObject* wheel = HotbarSync::Get().FindPowerWheel();
        APawn* me = eb.PlayerPawn();
        if (!wheel || !me) { fail("no PC power wheel"); return; }
        auto& icons = Field<TArray<UObject*>>(wheel, PowerWheel_PowerIcons);
        const int slot = atoi(m_wheelPower.c_str());
        const std::string want = Lower(m_wheelPower);
        int pick = -1, ours = 0;
        std::string listed;
        for (int i = 0; icons.Data && i < std::min(icons.Count, 64); ++i) {
            UObject* icon = icons.Data[i];
            if (!icon || !eb.IsLiveObject(icon) || Field<UObject*>(icon, PowerIcon_Pawn) != me) continue;
            const std::string name = eb.FNameToString(Field<FNameRaw>(icon, PowerIcon_PowerName));
            if (name.empty() || name == "None") continue;
            ++ours;
            listed += (listed.empty() ? "" : ", ") + name;
            if (pick < 0 && ((slot > 0 && ours == slot) || (slot <= 0 && Lower(name).find(want) != std::string::npos))) { pick = i; m_wheelPicked = name; }
        }
        if (pick < 0) { fail("no power '" + m_wheelPower + "' on our pawn's wheel (" + (listed.empty() ? std::string("none") : listed) + ")"); return; }
        Parms::PowerWheelHover h{};
        h.nIconIndex = pick;
        h.bSkipTransition = 1;
        const bool hovered = eb.Call(wheel, "HoverPowerIcon", "SFXSFHandler_PowerWheel", &h);
        const bool selected = eb.Call(wheel, "SelectCurrentPower", "SFXSFHandler_PowerWheel", nullptr);
        Log("RecipeSteps: wheel " + m_wheelPower + ": icon " + std::to_string(pick) + " (" + m_wheelPicked + ") hover " + (hovered ? "ok" : "FAILED") +
            ", SelectCurrentPower " + (selected ? "called" : "FAILED"));
        if (!hovered || !selected) { fail("the wheel refused the selection"); return; }
        m_wheelStep = 2;
        m_wheelStepMs = now;
        return;
    }
    if (m_wheelStep == 2 && now - m_wheelStepMs >= 300.0) {   // the key comes up: the wheel closes, the order goes
        UObject* cmd = GameMode(eb, kModeCommand);
        const bool ok = mode == kModeCommand && cmd && eb.Call(cmd, "ExitCommandMenu", "SFXGameModeCommand", nullptr);
        m_wheelStep = 0;
        if (!ok) { Log("WHEEL FAILED " + m_wheelPower + ": the wheel closed before the selection was released (game mode " + std::to_string(mode) + ")"); return; }
        Log("WHEEL DONE " + m_wheelPicked + " after " + Secs(now - m_wheelStartMs) + " s (ExitCommandMenu; the cast follows if the game allows it)");
    }
}

// ---- cover (v0.21.38) --------------------------------------------------------------------------------------------------
// The action key's path (E:\ME LE 3 DUMP\SFXGame.txt): SFXGameModeDefault.TapAction/HoldAction -> TryAcquireCover (#28429:
// FindCover around the pawn, then PlayerController.AcquireCover); leaving: TryExitCover (#28433: BioPawn.LeaveCover once
// bNoLeaveCover is set by the CanLeaveCover timer, 0.65 s after taking cover). BioPawn.IsInCover (native) says where we are.
namespace {
constexpr double kCoverSettleMs = 300.0;     // after the walk: PlayerInput's MoveStickMag must drop (TryAcquireCover refuses > 0.1)
constexpr double kCoverWaitMs = 3000.0;
constexpr float kCoverSearch = 3000.0f;
constexpr float kCoverArrive = 120.0f;
UObject* CurrentDefaultMode(EngineBridge& eb, std::string& why) {
    const int mode = eb.CurrentGameMode();
    UObject* m = GameMode(eb, mode);
    if (!m) { why = "no game mode (mode " + std::to_string(mode) + ")"; return nullptr; }
    if (!eb.IsA(m, "SFXGameModeDefault")) { why = std::string("the current game mode is ") + eb.Name(eb.ClassOf(m)) + ", not SFXGameModeDefault"; return nullptr; }
    return m;
}
} // namespace

bool RecipeSteps::InCover() {
    EngineBridge& eb = EngineBridge::Get();
    APawn* me = eb.PlayerPawn();
    if (!me || !eb.IsA(me, "BioPawn")) return false;
    Parms::BioPawnIsInCover p{};
    return eb.Call(me, "IsInCover", "BioPawn", &p) && p.ReturnValue != 0;
}

bool RecipeSteps::TryAcquire(std::string& why) {
    EngineBridge& eb = EngineBridge::Get();
    UObject* mode = CurrentDefaultMode(eb, why);
    if (!mode) return false;
    Parms::GameModeTryAcquireCover p{};
    p.bWideCheck = 1;
    if (!eb.Call(mode, "TryAcquireCover", "SFXGameModeDefault", &p)) { why = "TryAcquireCover didn't run"; return false; }
    if (!p.ReturnValue) { why = "TryAcquireCover found no cover within reach (or a transition, the move stick, or CanPerformEnterCover refused)"; return false; }
    return true;
}

void RecipeSteps::Cover(const std::string& args) {
    EngineBridge& eb = EngineBridge::Get();
    std::istringstream in(args);
    std::string how;
    double secs = 60;
    in >> how >> secs;
    how = Lower(how);
    if (how == "aim") {   // v0.21.211 (me3-qa): hold the aim key's own input
        UObject* in2 = eb.PC() ? Field<UObject*>(eb.PC(), PC_PlayerInput) : nullptr;
        if (!in2 || !eb.IsA(in2, "BioPlayerInput")) { Log("RecipeSteps: cover aim: FAILED, no BioPlayerInput"); return; }
        double hold = 2.0;
        std::istringstream again(args);
        std::string word;
        again >> word >> hold;
        if (!(hold > 0.0 && hold <= 60.0)) hold = 2.0;
        m_aimUntilMs = EngineBridge::NowMs() + hold * 1000.0;
        m_aimZoomed = false;
        m_aimAction = 0;
        Log("RecipeSteps: cover aim: held for " + std::to_string(static_cast<int>(hold * 1000.0)) + " ms");
        return;
    }
    // v0.21.208 (me3-qa 004370, 004376: 'cover nearest' gave a standing slot both times): 'cover low' / 'cover standing' = the nearest of that type
    const uint8_t slotType = how == "low" ? CoverType_MidLevel : how == "standing" ? CoverType_Standing : 0;
    if (slotType) how = "nearest";
    if (how != "here" && how != "nearest" && how != "exit") { Log("RecipeSteps: cover: usage `cover here|nearest|low|standing|exit [seconds 60]`; not run: " + args); return; }
    if (m_coverStep) Log("RecipeSteps: cover: replaces the cover step " + m_coverHow);
    m_coverStep = 0;
    m_coverHow = how;
    m_coverStartMs = m_coverStepMs = EngineBridge::NowMs();
    m_coverUntilMs = m_coverStartMs + (secs > 0 && secs <= 600 ? secs : 60.0) * 1000.0;
    APawn* me = eb.PlayerPawn();
    if (!me || !eb.PC()) { Log("COVER FAILED " + how + ": no pawn or controller"); return; }
    const bool in0 = InCover();
    if (how == "exit") {
        if (!in0) { Log("COVER OUT after 0.0 s (not in cover)"); return; }
        m_coverStep = 4;
        m_coverRetryMs = 0;
        Log("RecipeSteps: cover exit: TryExitCover until we're out (up to " + Secs(kCoverWaitMs) + " s)");
        TickCover(m_coverStartMs);
        return;
    }
    if (in0) { Log("COVER IN " + how + " after 0.0 s: already in cover at " + Vec(eb.Location(me))); return; }
    if (how == "here") {
        std::string why;
        if (!TryAcquire(why)) { Log("COVER FAILED here: " + why + " at " + Vec(eb.Location(me))); return; }
        m_coverStep = 3;
        Log("RecipeSteps: cover here: TryAcquireCover took it; waiting for IsInCover");
        return;
    }
    // nearest: the nearest CoverLink slot within reach, then walk there
    const FVector at = eb.Location(me);
    UClass* linkCls = eb.FindClass("CoverLink");
    TArray<UObject*>* objs = eb.GObjects();
    float best = kCoverSearch;
    bool found = false;
    std::string bestName;
    int links = 0, slotsSeen = 0, callsFailed = 0, emptyLinks = 0, slotsTaken = 0;
    // v0.21.212 (me3-qa 004408: 'cover low' walked to CoverLink_97 slot 0, and the game gave the standing CoverLink_96 slot 0, 9 units
    // away): with a type asked, a slot that has one of another type within 60 units is left out
    std::vector<FVector> otherType;
    for (int32_t i = 0; slotType && linkCls && objs && i < objs->Count; ++i) {
        UObject* o = objs->Data[i];
        if (!o || !eb.IsA(o, linkCls) || eb.IsPendingKill(o) || strncmp(eb.Name(o), "Default__", 9) == 0) continue;
        if ((eb.Location(static_cast<AActor*>(o)) - at).Size() > kCoverSearch + 1000.0f) continue;
        auto& slots = Field<TArray<uint8_t>>(o, CoverLink_Slots);
        for (int s = 0; slots.Data && s < std::min(slots.Count, 32); ++s) {
            if (slots.Data[static_cast<size_t>(s) * CoverSlot_Stride + CoverSlot_CoverType] == slotType) continue;
            Parms::CoverLinkGetSlotLocation g{};
            g.SlotIdx = s;
            if (!eb.Call(o, "GetSlotLocation", "CoverLink", &g)) break;
            otherType.emplace_back(g.ReturnValue.X, g.ReturnValue.Y, g.ReturnValue.Z);
        }
    }
    // v0.21.40 (me3-qa 002011: the client picked the slot the host's Shepard stood in, and TryAcquireCover took it without
    // putting the pawn in cover): skip a slot another live pawn stands at. Puppets don't claim slots on the other screen, so
    // this goes by position, not by the slot's owner.
    std::vector<FVector> others;
    for (APawn* p : eb.CollectPawns())
        if (p && p != me && eb.IsLiveObject(p) && !eb.IsDownOrDead(p)) others.push_back(eb.Location(p));
    constexpr float kSlotHeld = 90.0f;
    float anyBest = 1e30f, anyDz = 0.0f;   // v0.21.39 (me3-qa 002004): the nearest slot at any height, for the failure line
    std::string anyName;
    for (int32_t i = 0; linkCls && objs && i < objs->Count; ++i) {
        UObject* o = objs->Data[i];
        if (!o || !eb.IsA(o, linkCls) || eb.IsPendingKill(o) || strncmp(eb.Name(o), "Default__", 9) == 0) continue;
        const FVector l = eb.Location(static_cast<AActor*>(o));
        if ((l - at).Size() > kCoverSearch + 1000.0f) continue;   // slots sit near their link
        ++links;
        auto& slots = Field<TArray<uint8_t>>(o, CoverLink_Slots);
        if (slots.Count <= 0) ++emptyLinks;
        for (int s = 0; s < std::min(slots.Count, 32); ++s) {
            Parms::CoverLinkGetSlotLocation g{};
            g.SlotIdx = s;
            if (!eb.Call(o, "GetSlotLocation", "CoverLink", &g)) { ++callsFailed; break; }
            ++slotsSeen;
            if (slotType && slots.Data && slots.Data[static_cast<size_t>(s) * CoverSlot_Stride + CoverSlot_CoverType] != slotType) continue;
            const FVector v(g.ReturnValue.X, g.ReturnValue.Y, g.ReturnValue.Z);
            if (std::any_of(otherType.begin(), otherType.end(), [&](const FVector& q) { return (q - v).Size() < 60.0f; })) continue;
            const float d = (v - at).Size();
            if (d < anyBest) { anyBest = d; anyDz = v.Z - at.Z; anyName = eb.NameWithNumber(o) + " slot " + std::to_string(s) + " at " + Vec(v); }
            bool held = false;
            for (const FVector& q : others)
                if ((q - v).Size2D() < kSlotHeld && std::fabs(q.Z - v.Z) < 150.0f) { held = true; break; }
            if (held) { ++slotsTaken; continue; }
            if (d < best && std::fabs(v.Z - at.Z) < 300.0f) { best = d; m_coverPoint = v; found = true; bestName = eb.NameWithNumber(o) + " slot " + std::to_string(s); }
        }
    }
    if (!found) {   // v0.21.39 (me3-qa 002004): say why: too far, too high/low, no slots, or the call failed
        char why[512];
        snprintf(why, sizeof(why), "COVER FAILED nearest: no cover slot within %d units and 300 in height at %s (%d cover links near, %d with no slots, "
                 "%d slots read, %d taken by another pawn, %d GetSlotLocation calls failed; nearest slot at any height: %s)", static_cast<int>(kCoverSearch), Vec(at).c_str(),
                 links, emptyLinks, slotsSeen, slotsTaken, callsFailed,
                 anyName.empty() ? "none" : (anyName + ", " + std::to_string(static_cast<int>(anyBest)) + " units, height " + std::to_string(static_cast<int>(anyDz))).c_str());
        Log(why);
        return;
    }
    char line[320];
    snprintf(line, sizeof(line), "RecipeSteps: cover nearest: %s at %s, %.0f units away (%d slot(s) skipped: another pawn there); walking there",
             bestName.c_str(), Vec(m_coverPoint).c_str(), best, slotsTaken);
    Log(line);
    if (slotType) Log(std::string("RecipeSteps: cover nearest: only ") + (slotType == CoverType_MidLevel ? "low" : "standing") + " slots were looked at");
    if (best <= kCoverArrive) { m_coverStep = 2; return; }
    GoLeg leg;
    leg.point = m_coverPoint;
    leg.label = bestName;
    Goto({leg}, kCoverArrive * 0.5f, (m_coverUntilMs - m_coverStartMs) / 1000.0);
    m_coverStep = m_going ? 1 : 0;
    if (!m_going) Log("COVER FAILED nearest: the walk didn't start");
}

void RecipeSteps::TickAim(double now) {   // v0.21.211
    if (m_aimUntilMs <= 0) return;
    EngineBridge& eb = EngineBridge::Get();
    APawn* me = eb.PlayerPawn();
    UObject* in = eb.PC() ? Field<UObject*>(eb.PC(), PC_PlayerInput) : nullptr;
    const bool ok = me && in && eb.IsLiveObject(in) && eb.IsA(in, "BioPlayerInput");
    const bool end = !ok || now >= m_aimUntilMs;
    if (ok) {
        Field<uint8_t>(in, BioPlayerInput_bWantsToZoom) = end ? 0 : 1;
        UObject* w = Field<UObject*>(me, Pawn_Weapon);
        if (w && eb.IsA(w, "SFXWeapon_NativeBase") && (Field<uint32_t>(w, SFXWeapon_Flags3BC) & SFXWeapon_bIsZoomed)) m_aimZoomed = true;
        if (eb.IsA(me, "BioPawn")) if (const int a = Field<uint8_t>(me, BioPawn_CoverAction)) m_aimAction = a;
    }
    if (!end) return;
    m_aimUntilMs = 0;
    Log("COVER AIM DONE" + std::string(ok ? "" : " (no pawn or input)") + ": aimed " + (m_aimZoomed ? "1" : "0") + ", last cover action " + std::to_string(m_aimAction));
}

void RecipeSteps::TickCover(double now) {
    TickAim(now);
    if (!m_coverStep) return;
    EngineBridge& eb = EngineBridge::Get();
    APawn* me = eb.PlayerPawn();
    auto fail = [&](const std::string& why) { m_coverStep = 0; Log("COVER FAILED " + m_coverHow + ": " + why); };
    if (!me) { if (m_going) StopGoto("cover: no pawn"); fail("no pawn"); return; }
    if (now >= m_coverUntilMs && m_coverStep != 1) { fail("out of time at " + Vec(eb.Location(me))); return; }
    if (m_coverStep == 1) {   // walking: the goto ends by itself (ARRIVED, BLOCKED, TIMEOUT, STOPPED)
        if (m_going) return;
        const float left = (m_coverPoint - eb.Location(me)).Size2D();
        if (left > kCoverArrive) { char b[120]; snprintf(b, sizeof(b), "the walk ended %.0f units from the slot", left); fail(b); return; }
        m_coverStep = 2;
        m_coverStepMs = now;
        return;
    }
    if (m_coverStep == 2) {   // settle (the move stick drops), then take cover as the action key would
        if (now - m_coverStepMs < kCoverSettleMs) return;
        std::string why;
        if (!TryAcquire(why)) { fail(why + " at " + Vec(eb.Location(me))); return; }
        m_coverStep = 3;
        m_coverStepMs = now;
        return;
    }
    if (m_coverStep == 3) {   // taken: wait for the pawn to be in it
        if (InCover()) {
            m_coverStep = 0;
            Log("COVER IN " + m_coverHow + " after " + Secs(now - m_coverStartMs) + " s at " + Vec(eb.Location(me)));
            // v0.21.46 (automation item 5, me3-qa: the v0.21.40 fix holds): 'cover nearest' never seats us where another live
            // pawn stands (the slot the host holds: puppets don't claim slots on the other screen)
            if (m_coverHow == "nearest") {
                std::string held;
                const FVector at = eb.Location(me);
                for (APawn* p : eb.CollectPawns())
                    if (p && p != me && eb.IsLiveObject(p) && !eb.IsDownOrDead(p) && (eb.Location(p) - at).Size2D() < 90.0f && std::fabs(eb.Location(p).Z - at.Z) < 150.0f)
                        held += " " + eb.NameWithNumber(p) + " at " + Vec(eb.Location(p));
                COOP_EXPECT_MSG(held.empty(), "V2138-3", "in cover at " + Vec(at) + " with another pawn within 90 units:" + held);
            }
        } else if (now - m_coverStepMs > kCoverWaitMs) fail("TryAcquireCover took it but the pawn isn't in cover after " + Secs(kCoverWaitMs) + " s");
        return;
    }
    if (m_coverStep == 4) {   // leaving: TryExitCover until out
        if (!InCover()) { m_coverStep = 0; Log("COVER OUT after " + Secs(now - m_coverStartMs) + " s at " + Vec(eb.Location(me))); return; }
        if (now - m_coverStartMs > kCoverWaitMs) { fail("still in cover after " + Secs(kCoverWaitMs) + " s of TryExitCover"); return; }
        if (now < m_coverRetryMs) return;
        m_coverRetryMs = now + 500.0;
        std::string why;
        UObject* mode = CurrentDefaultMode(eb, why);
        if (!mode) { fail(why); return; }
        Parms::GameModeTryExitCover p{};
        if (!eb.Call(mode, "TryExitCover", "SFXGameModeDefault", &p)) { fail("TryExitCover didn't run"); return; }
    }
}

void RecipeSteps::Tick() {
    if (!m_waiting && !m_going && !m_shooting && !m_wheelStep && !m_coverStep && m_aimUntilMs <= 0 && m_ccUntilMs <= 0) return;   // v0.21.212: aim (004408)
    const double now = EngineBridge::NowMs();
    TickWait(now);
    TickGoto(now);
    TickShoot(now);
    TickWheel(now);
    TickCover(now);
    TickCharCreate(now);
}

} // namespace ME3Coop
