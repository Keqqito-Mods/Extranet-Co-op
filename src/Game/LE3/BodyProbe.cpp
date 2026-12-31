#include "BodyProbe.hpp"
#include "HostJoin.hpp"
#include "SoloMode.hpp"

#include <windows.h>

#include <algorithm>
#include <cctype>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <sstream>

#include "Core/CrashDump.hpp"
#include "Core/Log.hpp"
#include "Network/NetManager.hpp"
#include "Network/PacketInject.hpp"
#include "Util/InstallInfo.hpp"
#include "Util/Validation.hpp"
#include "CoopHud.hpp"
#include "LogBundle.hpp"
#include "ClientCamera.hpp"
#include "MissionIntro.hpp"
#include "CombatSync.hpp"
#include "GameState.hpp"
#include "PowerCastFx.hpp"
#include "PowerPets.hpp"
#include "SquadMenu.hpp"
#include "PuppetFx.hpp"
#include "WalkBodies.hpp"
#include "RecipeSteps.hpp"
#include "ShieldLayers.hpp"
#include "Util/KeyNames.hpp"
#include "Gamepad.hpp"
#include "LootSync.hpp"
#include "StoreSync.hpp"
#include "CutsceneWatch.hpp"
#include "EnemyCensus.hpp"
#include "SyncActions.hpp"
#include "ExtraEnemies.hpp"
#include "SquadUpgrade.hpp"
#include "PlotSync.hpp"
#include "GalaxyView.hpp"
#include "UI/LobbyUI.hpp"
#include "CoopRegen.hpp"
#include "KismetSync.hpp"
#include "OpNet.hpp"
#include "StateNet.hpp"
#include "StuckWatch.hpp"
#include "SaveSync.hpp"
#include "SquadManager.hpp"
#include "WorldSync.hpp"
#include "ExtraPowers.hpp"

namespace ME3Coop {

using namespace Sdk;

static std::string Lower(std::string s) {
    for (char& c : s) c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
    return s;
}

static bool InPawnList(APawn* p) {
    for (APawn* x : EngineBridge::Get().CollectPawns()) if (x == p) return true;
    return false;
}

BodyProbe& BodyProbe::Get() {
    static BodyProbe instance;
    return instance;
}

bool BodyProbe::Ready(const char* action, bool clientInSession) {
    EngineBridge& eb = EngineBridge::Get();
    if (eb.WorldEpoch() != m_epoch) {           // new world: every pointer we held is gone
        m_epoch = eb.WorldEpoch();
        m_archetype = nullptr;
        m_body = nullptr;
        m_shepard = nullptr;
        m_follow = false;
        m_bodyAdopted = false;
        m_aiDisabledByUs = false;
        m_streamLevel = nullptr;
        m_streamCheckAtMs = 0;
        m_slots.clear();
        m_seqNodes.clear();
        m_stuntBlend = nullptr;
        m_slotsFor = nullptr;
        m_walkAnimsSet = false;
        m_animState = 0;
        m_mbStage = 0;
    }
    std::string why;
    if (NetManager::Get().IsActive() && !(clientInSession && NetManager::Get().IsClient())) why = "stop the co-op session first (single player only)";
    else if (!eb.InGame() || !eb.WorldSettled()) why = "load a save and wait for the world to settle";
    if (why.empty()) return true;
    m_status = std::string(action) + ": " + why + ".";
    Log("BodyProbe: " + m_status);
    return false;
}

FVector BodyProbe::InFrontOfPlayer(float distance) const {
    EngineBridge& eb = EngineBridge::Get();
    APawn* p = eb.PlayerPawn();
    FVector l = eb.Location(p);
    const double yaw = eb.Rotation(p).Yaw * (6.283185307179586 / 65536.0);
    return FVector(l.X + static_cast<float>(std::cos(yaw) * distance),
                   l.Y + static_cast<float>(std::sin(yaw) * distance), l.Z);
}

std::string BodyProbe::Status() {
    if (EngineBridge::Get().WorldEpoch() != m_epoch && (m_body || m_archetype)) return "World changed; probe reset.";
    return m_status;
}

// ---------------------------------------------------------------------------
void BodyProbe::ScanArchetypes() {
    if (!Ready("Scan")) return;
    EngineBridge& eb = EngineBridge::Get();
    UClass* pawnClass = eb.FindClass("Pawn");
    UClass* hench = eb.FindClass("SFXPawn_Henchman");
    TArray<UObject*>* objs = eb.GObjects();
    if (!pawnClass || !objs) { m_status = "Scan: Pawn class or GObjects unavailable."; Log("BodyProbe: " + m_status); return; }

    int total = 0, henchCount = 0;
    UObject* firstHench = nullptr;
    UObject* firstAny = nullptr;
    Log(std::string("BodyProbe: ---- loaded pawn archetypes on ") + eb.MapName() +
        " (SFXPawn_Henchman class " + (hench ? "loaded" : "NOT loaded") + ") ----");
    for (int32_t i = 0; i < objs->Count; ++i) {
        UObject* o = objs->Data[i];
        if (!o || !eb.IsA(o, pawnClass) || eb.IsPendingKill(o)) continue;
        if (strncmp(eb.Name(o), "Default__", 9) == 0) continue;               // class defaults
        if (Field<UObject*>(o, Actor_WorldInfo) != nullptr) continue;         // placed in a world
        const bool isHench = hench && eb.IsA(o, hench);
        if (isHench) { ++henchCount; if (!firstHench) firstHench = o; }
        if (!firstAny) firstAny = o;
        if (++total <= 60)
            Log(std::string("BodyProbe:   ") + (isHench ? "[hench] " : "        ") + eb.FullPath(o, 16) +
                " | class=" + eb.Name(eb.ClassOf(o)));
    }
    UObject* playerArch = eb.PlayerPawn() ? Field<UObject*>(eb.PlayerPawn(), Object_ObjectArchetype) : nullptr;
    // Run 6: the first non-hench hit was an appearance preset (BIOG_PLR_*_Appr) that spawned an
    // invisible, immovable pawn. Prefer the archetype the real player pawn uses.
    m_archetype = firstHench ? firstHench : (playerArch ? playerArch : firstAny);
    m_status = "Scan: " + std::to_string(total) + " pawn archetypes, " + std::to_string(henchCount) +
               " henchmen. Selected: " + (m_archetype ? eb.FullPath(m_archetype, 16) : std::string("none"));
    Log("BodyProbe: " + m_status);
}

void BodyProbe::LoadArchetype(const std::string& pathAndClass) {
    if (!Ready("Load")) return;
    EngineBridge& eb = EngineBridge::Get();
    // "load <path> [class]": class defaults to Pawn (run 14: AnimSet for female locomotion).
    std::istringstream args(pathAndClass);
    std::string path, wantClass;
    args >> path >> wantClass;
    if (wantClass.empty()) wantClass = "Pawn";
    // A bare name is a package file (e.g. BioH_Garrus_00_NC): ask for an object that doesn't
    // exist so StaticLoadObject loads the whole package, then scan what it brought in. Run 6:
    // squadmate archetypes live in "char_henchmen.*", a forced export inside the BioH_* files,
    // so there is no char_henchmen file to load by path.
    const bool packageOnly = path.find('.') == std::string::npos;
    const std::string request = packageOnly ? path + ".CoopProbePackageLoad" : path;
    std::wstring w(request.begin(), request.end());
    std::vector<wchar_t> buf(w.begin(), w.end());
    buf.push_back(L'\0');
    Parms::DynamicLoadObject p{};
    p.ObjectName = { buf.data(), static_cast<int32_t>(buf.size()), static_cast<int32_t>(buf.size()) };
    p.ObjectClass = eb.FindClass(packageOnly ? "Object" : wantClass.c_str());
    if (packageOnly) {
        const double t0 = EngineBridge::NowMs();
        const bool called = p.ObjectClass && eb.Call(eb.PC(), "DynamicLoadObject", "Object", &p);
        Log("BodyProbe: package load " + path + (called ? " requested" : " call FAILED") + " (" +
            std::to_string(static_cast<int>(EngineBridge::NowMs() - t0)) + " ms); rescanning");
        ScanArchetypes();
        m_status = "Load package " + path + ": " + m_status;
        return;
    }
    p.MayFail = 1;
    const double t0 = EngineBridge::NowMs();
    const bool called = p.ObjectClass && eb.Call(eb.PC(), "DynamicLoadObject", "Object", &p);
    UObject* obj = static_cast<UObject*>(p.ReturnValue);
    const int ms = static_cast<int>(EngineBridge::NowMs() - t0);
    if (obj && wantClass != "Pawn") {
        m_status = "Load: OK " + eb.FullPath(obj, 16) + " (class " + eb.Name(eb.ClassOf(obj)) + ", " + std::to_string(ms) + " ms)";
    } else if (obj) {
        m_archetype = obj;
        m_status = "Load: OK " + eb.FullPath(obj, 16) + " (class " + eb.Name(eb.ClassOf(obj)) + ", " + std::to_string(ms) + " ms)";
    } else {
        m_status = "Load: " + std::string(called ? "not found: " : "call failed: ") + path;
    }
    Log("BodyProbe: " + m_status);
}

void BodyProbe::Adopt(UObject* spawned, const char* how) {
    EngineBridge& eb = EngineBridge::Get();
    m_body = spawned ? static_cast<APawn*>(spawned) : nullptr;
    m_bodyIsPawn = spawned && eb.IsA(spawned, "Pawn");
    if (!m_body) {
        m_status = std::string(how) + ": spawn returned None (blocked location or unspawnable template).";
        Log("BodyProbe: " + m_status);
        return;
    }
    m_status = std::string(how) + ": spawned " + eb.NameWithNumber(m_body);
    Log("BodyProbe: " + m_status);
    DescribeBody();
    m_describeAtMs = EngineBridge::NowMs() + 1000.0;      // did it survive its first second?
}

void BodyProbe::DescribeBody() {
    EngineBridge& eb = EngineBridge::Get();
    if (!m_body) return;
    FVector l = eb.Location(m_body);
    AController* c = m_bodyIsPawn ? eb.ControllerOf(m_body) : nullptr;   // 0x374 is only valid on Pawns
    char pos[96];
    snprintf(pos, sizeof(pos), "(%.0f, %.0f, %.0f)", l.X, l.Y, l.Z);
    const uint32_t f25c = Field<uint32_t>(m_body, Actor_Flags25C);
    const uint32_t f260 = Field<uint32_t>(m_body, Actor_Flags260);
    Log("BodyProbe: body " + eb.FullPath(m_body, 4) + " | class=" + eb.Name(eb.ClassOf(m_body)) +
        " | archetype=" + eb.FullPath(Field<UObject*>(m_body, Object_ObjectArchetype), 16) +
        " | ctrl=" + (c ? eb.Name(eb.ClassOf(c)) : "None") + " | pos=" + pos +
        " | collideActors=" + ((f260 & Actor_bCollideActors) ? "1" : "0") +
        " | pawn=" + (m_bodyIsPawn ? "1" : "0") +
        " | health=" + (m_bodyIsPawn ? std::to_string(static_cast<int>(eb.GetHealth(m_body))) : std::string("n/a")) +
        " | mesh=" + (m_bodyIsPawn ? (Field<UObject*>(m_body, Pawn_Mesh) ? "yes" : "NO") : "n/a") +
        " | static=" + ((f25c & Actor_bStatic) ? "1" : "0") + " noDelete=" + ((f25c & Actor_bNoDelete) ? "1" : "0") +
        " deleteMe=" + ((f25c & Actor_bDeleteMe) ? "1" : "0") + " pendingDelete=" + ((f260 & Actor_bPendingDelete) ? "1" : "0") +
        " hidden=" + ((f25c & Actor_bHidden) ? "1" : "0") + " movable=" + ((f260 & Actor_bMovable) ? "1" : "0") +
        " inPawnList=" + (InPawnList(m_body) ? "1" : "0"));
}

void BodyProbe::SpawnFromArchetype() {
    if (!Ready("Spawn")) return;
    EngineBridge& eb = EngineBridge::Get();
    if (!m_archetype) { m_status = "Spawn: no archetype selected (Scan or Load first)."; Log("BodyProbe: " + m_status); return; }
    if (m_body) { m_status = "Spawn: destroy the current body first."; return; }
    FVector at = InFrontOfPlayer(150.0f);
    FRotator rot = eb.Rotation(eb.PlayerPawn());
    Parms::ActorSpawn p{};
    p.SpawnClass = eb.ClassOf(m_archetype);
    p.SpawnTag = FNameRaw{ 0, 0 };                         // None
    p.SpawnLocation = { at.X, at.Y, at.Z };
    p.SpawnRotation = { rot.Pitch, rot.Yaw, rot.Roll };
    p.ActorTemplate = m_archetype;
    p.bNoCollisionFail = 1;
    Log("BodyProbe: Actor.Spawn(" + std::string(eb.Name(eb.ClassOf(m_archetype))) + ", template " + eb.FullPath(m_archetype, 16) + ")");
    eb.Call(eb.PlayerPawn(), "Spawn", "Actor", &p);
    m_bodyIsFullPlayerPawn = false;
    Adopt(static_cast<UObject*>(p.ReturnValue), "Spawn");
}

void BodyProbe::SpawnShepardCopy() {
    if (!Ready("Spawn Shepard copy")) return;
    EngineBridge& eb = EngineBridge::Get();
    if (m_body) { m_status = "Spawn Shepard copy: destroy the current body first."; return; }
    UObject* game = Field<UObject*>(eb.WorldInfo(), WorldInfo_Game);
    if (!game || !eb.IsA(game, "SFXGame")) { m_status = "Spawn Shepard copy: no SFXGame."; Log("BodyProbe: " + m_status); return; }
    APawn* before = eb.PlayerPawn();
    FVector at = InFrontOfPlayer(150.0f);
    FRotator rot = eb.Rotation(before);
    Parms::SpawnNewPlayerPawn p{};
    p.bCombatPawn = 0;
    p.ForcedCasualID = -1;
    p.PC = nullptr;                                        // don't let it repossess our controller
    p.SpawnLocation = { at.X, at.Y, at.Z };
    p.SpawnRotation = { rot.Pitch, rot.Yaw, rot.Roll };
    eb.Call(game, "SpawnNewPlayerPawn", "SFXGame", &p);
    if (eb.PlayerPawn() != before)
        Log("BodyProbe: WARNING SpawnNewPlayerPawn changed our pawn to " + eb.NameWithNumber(eb.PlayerPawn()));
    m_bodyIsFullPlayerPawn = true;
    Adopt(static_cast<UObject*>(p.ReturnValue), "Spawn Shepard copy");
}

void BodyProbe::PossessBody() {
    if (!Ready("Possess")) return;
    EngineBridge& eb = EngineBridge::Get();
    if (!m_body || eb.IsPendingKill(m_body)) { m_status = "Possess: no body."; m_body = nullptr; return; }
    if (eb.PlayerPawn() == m_body) { m_status = "Possess: already controlling it."; return; }
    if (!m_bodyIsPawn) { m_status = "Possess: the body is not a Pawn."; Log("BodyProbe: " + m_status); return; }
    if (!m_bodyIsFullPlayerPawn) {
        // Run 5: possessing an Actor.Spawn'd player pawn crashed the engine ~2 s later (stale object
        // pointer in native player code: the pawn never got appearance/inventory/squad setup).
        m_status = "Possess: refused for Actor.Spawn bodies (crashed in run 5). Use Follow me, or 3b.";
        Log("BodyProbe: " + m_status);
        return;
    }
    if (m_follow) ToggleFollow();
    APawn* shepard = eb.PlayerPawn();
    if (eb.PossessWithPlayerController(m_body)) {
        m_shepard = shepard;
        eb.SetViewTarget(m_body);
        m_status = "Possess: controlling " + eb.NameWithNumber(m_body) + ". Walk around, then Back to Shepard.";
    } else {
        m_status = "Possess: PlayerController.Possess failed.";
    }
    Log("BodyProbe: " + m_status);
    DescribeBody();
}

void BodyProbe::BackToShepard() {
    if (!Ready("Back to Shepard")) return;
    EngineBridge& eb = EngineBridge::Get();
    if (!m_shepard || eb.IsPendingKill(m_shepard)) { m_status = "Back to Shepard: we don't hold Shepard."; return; }
    DescribeBody();
    if (eb.PossessWithPlayerController(m_shepard)) {
        eb.SetViewTarget(m_shepard);
        m_shepard = nullptr;
        m_status = "Back to Shepard: OK.";
    } else {
        m_status = "Back to Shepard: Possess failed (reload the save).";
    }
    Log("BodyProbe: " + m_status);
}

void BodyProbe::DestroyBody() {
    if (!Ready("Destroy")) return;
    EngineBridge& eb = EngineBridge::Get();
    if (m_follow) ToggleFollow();
    if (m_shepard) BackToShepard();
    if (!m_body || eb.IsPendingKill(m_body)) { m_body = nullptr; m_status = "Destroy: no body."; return; }
    if (eb.PlayerPawn() == m_body) { m_status = "Destroy: still possessed; not destroying."; return; }
    if (m_bodyAdopted) {                                   // placed by its level: hand it back, don't delete
        if (m_aiDisabledByUs && m_bodyIsPawn) eb.SetAIEnabled(m_body, true);
        m_aiDisabledByUs = false;
        m_bodyAdopted = false;
        m_body = nullptr;
        m_status = "Destroy: released the adopted henchman (AI re-enabled; not destroyed).";
        Log("BodyProbe: " + m_status);
        return;
    }
    m_slots.clear();
    m_seqNodes.clear();
    m_stuntBlend = nullptr;
    m_slotsFor = nullptr;
    m_animState = 0;
    Parms::ActorDestroy p{};
    eb.Call(m_body, "Destroy", "Actor", &p);
    m_status = std::string("Destroy: ") + (p.ReturnValue ? "OK" : "refused by the engine");
    m_body = nullptr;
    Log("BodyProbe: " + m_status);
}

// ---------------------------------------------------------------------------
// Follow me: the body is a puppet of our own Shepard, fed through the same interpolation
// buffer and ApplyPuppetTransform as a remote player, offset 2 m behind. This is exactly how a
// walkaround body will be shown on the other machine, without needing a second PC.
// ---------------------------------------------------------------------------
void BodyProbe::ToggleFollow() {
    EngineBridge& eb = EngineBridge::Get();
    if (m_follow) {
        m_follow = false;
        if (m_animState != 0) {
            if (m_walkUsesSeq && m_hasIdle && m_walkSlot < static_cast<int>(m_seqNodes.size()))
                PlayOnSeqNode(m_seqNodes[m_walkSlot], m_idleAnim, 1.0f, true, 0);
            else
                StopAnim();
            m_animState = 0;
        }
        m_status = "Follow: off. " + std::to_string(m_moves) + " moves, " + std::to_string(m_moveFailures) +
                   " refused by SetLocation, max drift " + std::to_string(static_cast<int>(m_maxDrift)) + " units.";
        Log("BodyProbe: " + m_status);
        return;
    }
    if (!Ready("Follow")) return;
    if (!m_body || eb.IsPendingKill(m_body)) { m_status = "Follow: no body (Spawn first)."; return; }
    if (eb.PlayerPawn() == m_body) { m_status = "Follow: you are controlling the body; Back to Shepard first."; return; }
    if (m_bodyAdopted && m_bodyIsPawn && !m_aiDisabledByUs) {   // its own AI would fight our moves
        m_aiDisabledByUs = eb.SetAIEnabled(m_body, false);
        Log(std::string("BodyProbe: EnableAI(0, 64) on adopted body -> ") + (m_aiDisabledByUs ? "OK" : "FAILED/no SFXAI controller"));
    }
    Parms::SetCollision sc{ 0u, 0u, 0u };                  // a puppet never touches triggers or pushes us
    eb.Call(m_body, "SetCollision", "Actor", &sc);
    m_followBuf.Reset();
    m_followSeq = 0;
    m_moves = m_moveFailures = 0;
    m_maxDrift = 0.0f;
    m_lastFollowLogMs = EngineBridge::NowMs();
    m_follow = true;
    m_status = "Follow: on. Walk, sprint, turn and change rooms; then press Follow me again for the summary.";
    Log("BodyProbe: " + m_status);
}

// "" or "player" = Shepard; otherwise the first pawn whose Actor.Tag matches (case-insensitive).
APawn* BodyProbe::FindPawnByTag(const std::string& tag) {
    EngineBridge& eb = EngineBridge::Get();
    m_unityWatchEpoch = eb.WorldEpoch();
    if (tag.empty() || tag == "player") return eb.PlayerPawn();
    for (APawn* p : eb.CollectPawns()) {
        std::string t = eb.FNameToString(eb.TagOf(p));
        if (t.size() != tag.size()) continue;
        bool same = true;
        for (size_t i = 0; i < t.size() && same; ++i) same = tolower(static_cast<unsigned char>(t[i])) == tolower(static_cast<unsigned char>(tag[i]));
        if (same) return p;
    }
    return nullptr;
}

// v0.18.28 (WORKLIST_2026-10-27 A4): an actor named on a probe line, as tpnear takes it: "tag=<tag>", a full path (with a
// '.'), or ActorName_N; in this world only. matches = how many fit (names repeat across streaming levels).
static UObject* FindActorArg(const std::string& arg, int* matches) {
    EngineBridge& eb = EngineBridge::Get();
    if (matches) *matches = 0;
    if (arg.empty()) return nullptr;
    // v0.18.69 (000767): "body<n>" = Player n's walk body here
    if (arg.size() == 5 && arg.rfind("body", 0) == 0 && arg[4] >= '1' && arg[4] <= '4') {
        AActor* b = WalkBodies::Get().BodyActor(static_cast<uint8_t>(arg[4] - '1'));
        if (b && (!eb.IsLiveObject(b) || eb.IsPendingKill(b))) b = nullptr;   // v0.21.64 (R2452-1)
        if (b && matches) *matches = 1;
        return b;
    }
    const bool byTag = arg.rfind("tag=", 0) == 0;
    const bool byPath = !byTag && arg.find('.') != std::string::npos;
    auto lower = [](std::string t) { for (char& c : t) c = static_cast<char>(tolower(static_cast<unsigned char>(c))); return t; };
    const std::string want = lower(byTag ? arg.substr(4) : arg);
    UObject* target = nullptr;
    bool targetDead = false;
    UClass* actorCls = eb.FindClass("Actor");
    TArray<UObject*>* objs = eb.GObjects();
    for (int32_t i = 0; objs && objs->Data && i < objs->Count; ++i) {
        UObject* o = objs->Data[i];
        if (!o || eb.IsPendingKill(o) || target == o) continue;
        if (byTag || byPath) { if (!actorCls || !eb.IsA(o, actorCls)) continue; }
        const bool hit = byTag ? lower(eb.FNameToString(eb.TagOf(static_cast<AActor*>(o)))) == want
                               : byPath ? lower(eb.FullPath(o)) == want : eb.NameWithNumber(o) == arg;
        if (!hit) continue;
        if (Field<UObject*>(o, Actor_WorldInfo) != eb.WorldInfo()) continue;
        if (matches) ++*matches;
        // v0.18.74 (QA 000797: `tag=SFXPawn_Trooper` took a dead, ragdolled trooper): a live pawn wins over a dead one
        const bool dead = eb.IsA(o, "Pawn") && eb.IsDownOrDead(static_cast<APawn*>(o));
        if (!target || (targetDead && !dead)) { target = o; targetDead = dead; }
    }
    return target;
}

// v0.18.60 (QA's 000678: W57-1's briefing needs a galaxy map pick the relay can't make): "opstart <path filter> [list|all|<n>]
// [in=<input index|name>]" starts Kismet ops whose full path holds the filter (case-insensitive), like the game's own link
// would (SequenceOp.ForceActivateInput). No selector: the first match. "opstart check" reads the last started ops'
// ActivateCount. For Joker's Tuchanka briefing: opstart kro002_intro.bioseqact_setstreamingstate all, then
// opstart 204kro002_intro and its StartConversation.
static std::vector<std::pair<UObject*, int32_t>> s_opStarted;
// v0.18.61 (W58-2): 'seqbools <path filter>': Kismet bool variables (SeqVar_Bool) with their names and values; the Flux
// drink's scene shop picks its shot by named bools (Shot1..Shot7), and a pick with none true may play nothing.
static void SeqBoolsProbe(const std::string& arg) {
    EngineBridge& eb = EngineBridge::Get();
    std::string filter = arg;
    for (char& c : filter) c = static_cast<char>(tolower(static_cast<unsigned char>(c)));
    UClass* cls = eb.FindClass("SeqVar_Bool");
    TArray<UObject*>* objs = eb.GObjects();
    int n = 0;
    std::string list;
    for (int32_t i = 0; cls && objs && objs->Data && i < objs->Count; ++i) {
        UObject* o = objs->Data[i];
        if (!o || !eb.IsA(o, cls) || eb.IsPendingKill(o) || strncmp(eb.Name(o), "Default__", 9) == 0) continue;
        std::string path = eb.FullPath(o, 12), low = path;
        for (char& c : low) c = static_cast<char>(tolower(static_cast<unsigned char>(c)));
        if (!filter.empty() && low.find(filter) == std::string::npos) continue;
        if (++n > 32) continue;
        const std::string name = eb.FNameToString(Field<FNameRaw>(o, SeqVar_VarName));
        list += "\n  " + path + (name.empty() || name == "None" ? std::string("") : " '" + name + "'") + " = " +
                (Field<int32_t>(o, SeqVarBool_bValue) ? "true" : "false");
    }
    if (n > 32) list += "\n  ... " + std::to_string(n - 32) + " more";
    Log("BodyProbe: seqbools '" + filter + "': " + std::to_string(n) + " bool(s)" + list);
}

static void OpStartProbe(const std::string& arg) {
    EngineBridge& eb = EngineBridge::Get();
    auto lower = [](std::string t) { for (char& c : t) c = static_cast<char>(tolower(static_cast<unsigned char>(c))); return t; };
    std::istringstream in(arg);
    std::string filter, tok, inputArg;
    in >> filter;
    filter = lower(filter);
    if (filter == "check") {
        if (s_opStarted.empty()) { Log("BodyProbe: opstart check: nothing started"); return; }
        for (auto& [op, before] : s_opStarted) {
            if (!eb.IsLiveObject(op) || !eb.IsA(op, "SequenceOp")) { Log("BodyProbe: opstart check: an op started earlier is gone"); continue; }
            const int32_t now = Field<int32_t>(op, SeqOp_ActivateCount);
            Log("BodyProbe: opstart check: " + eb.FullPath(op, 12) + " ActivateCount " + std::to_string(before) + " -> " +
                std::to_string(now) + (now > before ? " (it ran)" : " (it did NOT run)"));
        }
        return;
    }
    if (filter.empty()) { Log("BodyProbe: opstart: usage 'opstart <path filter> [list|all|<n>] [in=<input index|name>]' or 'opstart check'"); return; }
    std::string sel;
    while (in >> tok) {
        if (lower(tok).rfind("in=", 0) == 0) inputArg = tok.substr(3);
        else sel = lower(tok);
    }
    UClass* cls = eb.FindClass("SequenceOp");
    TArray<UObject*>* objs = eb.GObjects();
    std::vector<UObject*> ops;
    for (int32_t i = 0; cls && objs && objs->Data && i < objs->Count; ++i) {
        UObject* o = objs->Data[i];
        if (!o || !eb.IsA(o, cls) || eb.IsPendingKill(o) || strncmp(eb.Name(o), "Default__", 9) == 0) continue;
        if (lower(eb.FullPath(o, 12)).find(filter) == std::string::npos) continue;
        ops.push_back(o);
    }
    std::string list;
    for (size_t k = 0; k < ops.size() && k < 12; ++k) {
        list += "\n  [" + std::to_string(k) + "] " + eb.FullPath(ops[k], 12) + " (count " + std::to_string(Field<int32_t>(ops[k], SeqOp_ActivateCount));
        // v0.18.61 (W58-2, the Flux drink's Interp_0 completing within ~1 s): a matinee's position and whether it plays
        if (eb.IsA(ops[k], "SeqAct_Interp")) {
            char buf[96];
            snprintf(buf, sizeof(buf), ", at %.2f s, %s", Field<float>(ops[k], Interp_Position),
                     (Field<uint32_t>(ops[k], Interp_Flags) & Interp_bIsPlaying) ? "playing" : "not playing");
            list += buf;
        }
        list += ")";
    }
    if (ops.size() > 12) list += "\n  ... " + std::to_string(ops.size() - 12) + " more";
    Log("BodyProbe: opstart '" + filter + "': " + std::to_string(ops.size()) + " op(s) loaded here" + list);
    if (ops.empty() || sel == "list") return;
    std::vector<UObject*> pick;
    if (sel == "all") pick = ops;
    else {
        const int n = sel.empty() ? 0 : atoi(sel.c_str());
        if (n < 0 || n >= static_cast<int>(ops.size())) { Log("BodyProbe: opstart: no match [" + sel + "]"); return; }
        pick.push_back(ops[static_cast<size_t>(n)]);
    }
    s_opStarted.clear();
    for (UObject* op : pick) {
        int input = 0;
        auto& ins = Field<TArray<uint8_t>>(op, SeqOp_InputLinks);
        if (!inputArg.empty()) {
            if (isdigit(static_cast<unsigned char>(inputArg[0]))) input = atoi(inputArg.c_str());
            else {
                input = -1;
                for (int i = 0; ins.Data && i < std::min(ins.Count, 16); ++i)
                    if (lower(EngineBridge::FStringToUtf8(Field<FStringRaw>(ins.Data + static_cast<size_t>(i) * SeqInputLink_Stride, 0))) == lower(inputArg)) input = i;
            }
        }
        if (input < 0 || input >= std::max(1, ins.Count)) { Log("BodyProbe: opstart: " + eb.FullPath(op, 12) + " has no input '" + inputArg + "'"); continue; }
        std::string inName = ins.Data && input < ins.Count ? EngineBridge::FStringToUtf8(Field<FStringRaw>(ins.Data + static_cast<size_t>(input) * SeqInputLink_Stride, 0)) : std::string("?");
        s_opStarted.emplace_back(op, Field<int32_t>(op, SeqOp_ActivateCount));
        Parms::ForceActivateInput f{ input };
        const bool ok = eb.Call(op, "ForceActivateInput", "SequenceOp", &f);
        Log("BodyProbe: opstart " + eb.FullPath(op, 12) + " on input " + std::to_string(input) + " (" + inName + "): " +
            (ok ? "called; 'opstart check' shows whether it ran" : "FAILED"));
    }
}

// v0.18.58 (X2, user decision 4 Nov: "the clients own squadmate drink on all screens is optimal"): can another body play a
// matinee's Player groups? "matswap <interp filter> <group prefix> <body|tag=<tag>|ActorName_N|full path>" moves every group
// whose name starts with the prefix, in every SeqAct_Interp of this world whose path contains the filter and that plays,
// from its actor to the new one: the old one's FinishAnimControl(group), GroupActor = new, the new one's
// BeginAnimControl(group) (BioPawn and SFXStuntActor both copy the group's anim sets onto their MatineeAnim node; the anim
// and movement tracks then drive GroupActor). "body" = our own walk body (a client's squadmate in hubs). One shot: time it
// with "after <ms> matswap ..." after the use. For the Purgatory bar: matswap drinking.seqact_interp_ player body.
static const char* AnimControlClass(EngineBridge& eb, UObject* a) {
    return eb.IsA(a, "BioPawn") ? "BioPawn" : eb.IsA(a, "SFXStuntActor") ? "SFXStuntActor" : nullptr;
}
static void MatSwapProbe(const std::string& arg) {
    EngineBridge& eb = EngineBridge::Get();
    auto lower = [](std::string t) { for (char& c : t) c = static_cast<char>(tolower(static_cast<unsigned char>(c))); return t; };
    std::istringstream in(arg);
    std::string filter, prefix, who;
    in >> filter >> prefix >> who;
    if (who.empty()) { Log("BodyProbe: matswap: usage 'matswap <interp filter> <group prefix> <body|tag=<tag>|ActorName_N|full path>'"); return; }
    filter = lower(filter); prefix = lower(prefix);
    UObject* to = nullptr;
    if (lower(who) == "body") {
        // v0.18.59 (QA's 000679 recipe): our own scene hides the body and shows Shepard, so take it hidden or not
        to = WalkBodies::Get().OwnSquadBody();
        if (!to) { Log("BodyProbe: matswap: we have no squadmate walk body here (slot " + std::to_string(NetManager::Get().MySlot()) + ")"); return; }
    } else {
        int matches = 0;
        to = FindActorArg(who, &matches);
        if (!to) { Log("BodyProbe: matswap: no actor " + who + " in this world"); return; }
        if (matches > 1) Log("BodyProbe: matswap: " + std::to_string(matches) + " actors match '" + who + "'; using " + eb.FullPath(to));
    }
    const char* toCls = AnimControlClass(eb, to);
    if (!toCls) { Log("BodyProbe: matswap: " + eb.NameWithNumber(to) + " (" + eb.Name(eb.ClassOf(to)) + ") is neither a BioPawn nor an SFXStuntActor"); return; }
    UClass* interpCls = eb.FindClass("SeqAct_Interp");
    TArray<UObject*>* objs = eb.GObjects();
    int interps = 0, moved = 0;
    for (int32_t i = 0; interpCls && objs && objs->Data && i < objs->Count; ++i) {
        UObject* op = objs->Data[i];
        if (!op || eb.IsPendingKill(op) || !eb.IsA(op, interpCls)) continue;
        const std::string path = eb.FullPath(op, 12);
        if (lower(path).find(filter) == std::string::npos) continue;
        const uint32_t f = Field<uint32_t>(op, Interp_Flags);
        if (!(f & Interp_bIsPlaying)) { Log("BodyProbe: matswap: " + path + " is not playing; left alone"); continue; }
        ++interps;
        const int movedBefore = moved;
        auto& groups = Field<TArray<UObject*>>(op, Interp_GroupInst);
        for (int k = 0; groups.Data && k < std::min(groups.Count, 64); ++k) {
            UObject* gi = groups.Data[k];
            if (!gi || !IsValidReadPtr(gi, InterpGroupInst_GroupActor + 8)) continue;
            UObject* g = Field<UObject*>(gi, InterpGroupInst_Group);
            if (!g || eb.IsA(g, "InterpGroupDirector")) continue;
            const std::string name = eb.FNameToString(Field<FNameRaw>(g, InterpGroup_GroupName));
            if (lower(name).rfind(prefix, 0) != 0) continue;
            UObject* from = Field<UObject*>(gi, InterpGroupInst_GroupActor);
            if (from == to) { Log("BodyProbe: matswap: group " + name + " already has " + eb.NameWithNumber(to)); continue; }
            std::string fromTxt = "None";
            if (from && !eb.IsPendingKill(from)) {
                fromTxt = eb.NameWithNumber(from);
                if (const char* fc = AnimControlClass(eb, from)) {
                    Parms::FinishAnimControl fin{ g };
                    fromTxt += eb.Call(from, "FinishAnimControl", fc, &fin) ? " (its anim control ended)" : " (FinishAnimControl not called)";
                }
            }
            Field<UObject*>(gi, InterpGroupInst_GroupActor) = to;
            Parms::BeginAnimControl beg{ g };
            const bool began = eb.Call(to, "BeginAnimControl", toCls, &beg);
            ++moved;
            Log("BodyProbe: matswap: " + path + " group " + name + ": " + fromTxt + " -> " + eb.NameWithNumber(to) +
                (began ? " (BeginAnimControl called)" : " (BeginAnimControl NOT called)"));
        }
        if (moved > movedBefore && to == WalkBodies::Get().OwnSquadBody()) WalkBodies::Get().HoldForScene(op);
    }
    char tail[160];
    snprintf(tail, sizeof(tail), "BodyProbe: matswap: %d playing matinee(s) matched, %d group(s) moved to ", interps, moved);
    Log(tail + eb.NameWithNumber(to) + " (" + eb.Name(eb.ClassOf(to)) + "); 'matineewatch' or a screenshot shows whether it plays");
}

// v0.18.62 (X2, 000728): a stunt actor has no gesture module, and the drink's Player groups are BioEvtSysTrackGesture
// tracks (DP_LeanBar_* by name), so matswap left Javik's body in its MatineeAnim slot's reference pose; and its origin is
// at its feet, where a pawn's is the cylinder's centre, so the move track put it on the counter. The other way round:
// "meshas <body|tag=<tag>|ActorName_N|full path>" dresses our own Shepard (a BioPawn, which plays gestures) in that
// actor's body/head/hair/headgear meshes and materials; "meshas off" puts ours back (also on a new world).
struct MeshAsPart { size_t ourField; size_t theirField; const char* label; };
static const MeshAsPart kMeshAsParts[] = {
    { Pawn_Mesh, StuntActor_BodyMesh, "body" },
    { BioPawn_HeadMesh, StuntActor_HeadMesh, "head" },
    { BioPawn_HairMesh, StuntActor_HairMesh, "hair" },
    { BioPawn_HeadGearMesh, StuntActor_HeadGearMesh, "headgear" },
};
struct MeshAsSaved { UObject* comp = nullptr; UObject* mesh = nullptr; std::vector<UObject*> mats; bool hidden = false; };
static struct { APawn* pawn = nullptr; uint64_t world = 0; MeshAsSaved parts[4]; bool on = false; } s_meshAs;
static void SetCompMaterials(EngineBridge& eb, UObject* comp, const std::vector<UObject*>& mats) {
    for (size_t i = 0; i < mats.size() && i < 16; ++i) {
        if (!mats[i]) continue;
        Parms::SetMaterial m{ static_cast<int>(i), mats[i] };
        eb.Call(comp, "SetMaterial", "MeshComponent", &m);
    }
}
static std::vector<UObject*> CompMaterials(UObject* comp) {
    std::vector<UObject*> out;
    auto& src = Field<TArray<UObject*>>(comp, MeshComp_Materials);
    for (int i = 0; src.Data && i < std::min(src.Count, 16); ++i) out.push_back(src.Data[i]);
    return out;
}
// v0.18.63 (000736: the client crashed in SetCompMaterials under "meshas off"): our Shepard's materials are runtime
// MaterialInstanceConstants his appearance made, and our component held the only reference, so once we set the other
// body's materials the collector freed them. A player Shepard is put back by the game's own SFXPawn_Player.UpdateAppearance
// (it rebuilds the meshes, materials and morph head); kept materials are set back only when still live.
static void MeshAsRestore(const char* why) {
    EngineBridge& eb = EngineBridge::Get();
    if (!s_meshAs.on) return;
    s_meshAs.on = false;
    if (s_meshAs.world != static_cast<uint64_t>(eb.WorldEpoch()) || !s_meshAs.pawn || !eb.IsLiveObject(s_meshAs.pawn) || eb.IsPendingKill(s_meshAs.pawn)) {
        for (auto& p : s_meshAs.parts) p = MeshAsSaved{};
        Log(std::string("BodyProbe: meshas: ") + why + ": the pawn or world is gone; nothing to put back");
        return;
    }
    const bool player = eb.IsA(s_meshAs.pawn, "SFXPawn_Player");
    int n = 0, stale = 0;
    for (auto& p : s_meshAs.parts) {
        if (!p.comp || !eb.IsLiveObject(p.comp)) { p = MeshAsSaved{}; continue; }
        if (p.mesh && eb.IsLiveObject(p.mesh) && Field<UObject*>(p.comp, SkelComp_SkeletalMesh) != p.mesh) {
            Parms::SetSkeletalMesh sm{ p.mesh, 0u, 0u };
            eb.Call(p.comp, "SetSkeletalMesh", "SkeletalMeshComponent", &sm);
        }
        if (!player) {
            std::vector<UObject*> live;
            for (UObject* m : p.mats) { if (m && !eb.IsLiveObject(m)) { ++stale; m = nullptr; } live.push_back(m); }
            SetCompMaterials(eb, p.comp, live);
        }
        Parms::SetHidden h{ p.hidden ? 1u : 0u };
        eb.Call(p.comp, "SetHidden", "PrimitiveComponent", &h);
        ++n;
        p = MeshAsSaved{};
    }
    std::string how = "meshes and materials set back";
    if (player) how = eb.Call(s_meshAs.pawn, "UpdateAppearance", "SFXPawn_Player", nullptr) ? "UpdateAppearance rebuilt them" : "UpdateAppearance FAILED";
    else if (stale) how += " (" + std::to_string(stale) + " stale material(s) skipped)";
    Log(std::string("BodyProbe: meshas: ") + why + ": our Shepard's own " + std::to_string(n) + " part(s) are back; " + how);
}

// v0.18.63 (000736: with meshas the drink plays as Javik, but dark streaks hang from his back, his coat's own bones having
// no keys on Shepard's skeleton). "meshas follow [body|actor]": the other way again, without moving meshes: the stunt body
// stays itself, shown at our Shepard's spot, and its body mesh copies our Shepard's bones by name
// (SkeletalMeshComponent.SetParentAnimComponent; a bone we lack keeps its own pose); our Shepard is hidden but keeps
// animating (bUpdateSkelWhenNotRendered). "meshas off" ends it.
static struct { AActor* body = nullptr; UObject* comp = nullptr; UObject* ourMesh = nullptr; APawn* pawn = nullptr;
                UObject* oldParent = nullptr; bool oldUpdate = false; bool ownBody = false; uint64_t world = 0; bool on = false;
                double lastLogMs = 0; bool ourHidden[4] = { false, false, false, false }; int reHides = 0;
                bool mirror = false; UObject* lastSeq = nullptr; int seqLogs = 0; std::string lastWhy; } s_follow;
static UObject* FollowPart(APawn* me, int i) {
    static const size_t kFields[4] = { Pawn_Mesh, BioPawn_HeadMesh, BioPawn_HairMesh, BioPawn_HeadGearMesh };
    return Field<UObject*>(me, kFields[i]);
}
static void FollowEnd(const char* why) {
    EngineBridge& eb = EngineBridge::Get();
    if (!s_follow.on) return;
    s_follow.on = false;
    const bool sameWorld = s_follow.world == static_cast<uint64_t>(eb.WorldEpoch());
    if (s_follow.mirror && sameWorld) WalkBodies::Get().MirrorOwnEnd();
    if (!s_follow.mirror && sameWorld && s_follow.comp && eb.IsLiveObject(s_follow.comp)) {
        Parms::SetParentAnimComponent pa{ (s_follow.oldParent && eb.IsLiveObject(s_follow.oldParent)) ? s_follow.oldParent : nullptr };
        eb.Call(s_follow.comp, "SetParentAnimComponent", "SkeletalMeshComponent", &pa);
    }
    if (sameWorld && s_follow.ourMesh && eb.IsLiveObject(s_follow.ourMesh) && !s_follow.oldUpdate)
        Field<uint32_t>(s_follow.ourMesh, SkelComp_UpdateFlags) &= ~SkelComp_bUpdateSkelWhenNotRendered;
    if (sameWorld && s_follow.pawn && eb.IsLiveObject(s_follow.pawn)) {
        for (int i = 0; i < 4; ++i) {
            UObject* c = FollowPart(s_follow.pawn, i);
            if (!c || s_follow.ourHidden[i]) continue;
            Parms::SetHidden h{ 0u };
            eb.Call(c, "SetHidden", "PrimitiveComponent", &h);
        }
    }
    if (s_follow.ownBody) WalkBodies::Get().HoldFollow(false);
    else if (sameWorld && s_follow.pawn && eb.IsLiveObject(s_follow.pawn)) {
        Parms::SetHidden h{ 0u };
        eb.Call(s_follow.pawn, "SetHidden", "Actor", &h);
    }
    s_follow = {};
    Log(std::string("BodyProbe: meshas follow: ") + why + ": the body has its own pose again");
}
// v0.18.64 (000744: in the drink our Shepard showed again (the scene shows its actors) and the parented body stood about a
// body length low): our Shepard's four mesh parts are hidden (not the actor) and hidden again each tick when something shows
// them; the body is placed so that its body mesh's world origin and facing equal our mesh's (LocalToWorld), whatever the two
// actors' own origins and mesh offsets are.
static void FollowHideOurs(EngineBridge& eb, APawn* me, bool first) {
    for (int i = 0; i < 4; ++i) {
        UObject* c = FollowPart(me, i);
        if (!c) continue;
        const bool hidden = (Field<uint32_t>(c, PrimComp_HiddenFlags) & PrimComp_bHidden) != 0;
        if (first) s_follow.ourHidden[i] = hidden;
        if (hidden) continue;
        Parms::SetHidden h{ 1u };
        eb.Call(c, "SetHidden", "PrimitiveComponent", &h);
        if (!first && s_follow.reHides++ < 6) Log(std::string("BodyProbe: meshas follow: something showed our Shepard's ") + (i == 0 ? "body" : i == 1 ? "head" : i == 2 ? "hair" : "headgear") + "; hidden again");
    }
}
static bool MeshOriginYaw(UObject* comp, float out[3], double& yaw) {
    if (!comp || !IsValidReadPtr(comp, PrimComp_LocalToWorld + 64)) return false;
    const float* m = reinterpret_cast<const float*>(reinterpret_cast<const uint8_t*>(comp) + PrimComp_LocalToWorld);
    out[0] = m[12]; out[1] = m[13]; out[2] = m[14];
    yaw = std::atan2(static_cast<double>(m[1]), static_cast<double>(m[0]));   // the X axis' heading
    return std::isfinite(out[0]) && std::isfinite(out[1]) && std::isfinite(out[2]);
}
static void FollowTick() {
    EngineBridge& eb = EngineBridge::Get();
    if (!s_follow.on) return;
    if (s_follow.world != static_cast<uint64_t>(eb.WorldEpoch())) { FollowEnd("new world"); return; }
    APawn* me = eb.PlayerPawn();
    if (!me || me != s_follow.pawn || !s_follow.body || !eb.IsLiveObject(s_follow.body) || eb.IsPendingKill(s_follow.body)) { FollowEnd("the pawn or body is gone"); return; }
    FollowHideOurs(eb, me, false);
    if (s_follow.mirror) {   // v0.18.66: placed as the walkaround does, playing our Shepard's heaviest sequence
        const FVectorRaw loc = Field<FVectorRaw>(me, Actor_Location);
        const int yawNow = Field<FRotatorRaw>(me, Actor_Rotation).Yaw;
        const FVector at(loc.X, loc.Y, loc.Z + WalkBodies::Get().StuntZ());
        eb.ApplyPuppetTransform(reinterpret_cast<APawn*>(s_follow.body), at, FRotator(0, yawNow, 0), FVector(0, 0, 0));
        UObject* best = nullptr; float bestW = 0.0f;
        auto& ticks = Field<TArray<uint8_t>>(s_follow.ourMesh, SkelComp_AnimTickArray);
        for (int i = 0; ticks.Data && i < std::min(ticks.Count, 512); ++i) {
            const uint8_t* e = ticks.Data + static_cast<size_t>(i) * AnimTickEntry_Stride;
            UObject* node = *reinterpret_cast<UObject* const*>(e);
            const float w = *reinterpret_cast<const float*>(e + AnimTickEntry_TotalWeight);
            if (!node || w <= bestW || !eb.IsA(node, "AnimNodeSequence") || !Field<UObject*>(node, AnimNodeSequence_AnimSeq)) continue;
            best = node; bestW = w;
        }
        std::string why;
        UObject* seqObj = best ? Field<UObject*>(best, AnimNodeSequence_AnimSeq) : nullptr;
        // v0.18.67 (000754): a sequence's Outer is its BioAnimSetData (BIOG_HMM_DP_A ...), not an AnimSet; the set a mesh plays
        // it from is the BioDynamicAnimSet in our mesh's AnimSets whose Sequences hold it
        UObject* set = nullptr;
        if (seqObj) {
            auto& mine = Field<TArray<UObject*>>(s_follow.ourMesh, SkelComp_AnimSets);
            for (int i = 0; mine.Data && i < std::min(mine.Count, 128) && !set; ++i) {
                UObject* s = mine.Data[i];
                if (!s || !eb.IsA(s, "AnimSet")) continue;
                auto& seqs = Field<TArray<UObject*>>(s, AnimSet_Sequences);
                for (int j = 0; seqs.Data && j < std::min(seqs.Count, 4096) && !set; ++j) if (seqs.Data[j] == seqObj) set = s;
            }
        }
        bool ok = false;
        if (!best) why = "our Shepard plays no sequence";
        else if (!set) why = std::string("no set in our mesh's AnimSets holds it (outer ") + (seqObj && Field<UObject*>(seqObj, Object_Outer) ? eb.Name(Field<UObject*>(seqObj, Object_Outer)) : "none") + ")";
        else ok = WalkBodies::Get().MirrorOwnAnim(set, Field<FNameRaw>(best, AnimNodeSequence_AnimSeqName), Field<float>(best, AnimNodeSequence_CurrentTime), why);
        if (seqObj != s_follow.lastSeq || (!ok && why != s_follow.lastWhy)) {
            s_follow.lastSeq = seqObj; s_follow.lastWhy = ok ? std::string() : why;
            if (s_follow.seqLogs++ < 40) {
                char w[16]; snprintf(w, sizeof(w), "%.2f", bestW);
                Log("BodyProbe: meshas mirror: our Shepard's heaviest sequence " + (best ? eb.FNameToString(Field<FNameRaw>(best, AnimNodeSequence_AnimSeqName)) : std::string("none")) +
                    " (weight " + w + ", set " + (set ? std::string(eb.Name(set)) : std::string("none")) + "): " + (ok ? "our body plays it" : "NOT played: " + why));
            }
        }
        const double now = EngineBridge::NowMs();
        if (now - s_follow.lastLogMs > 2000.0) {
            s_follow.lastLogMs = now;
            char buf[160];
            snprintf(buf, sizeof(buf), "BodyProbe: meshas mirror: body at (%.0f, %.0f, %.0f), yaw %d", at.X, at.Y, at.Z, yawNow);
            Log(buf);
        }
        return;
    }
    float ours[3], theirs[3];
    double ourYaw = 0, theirYaw = 0;
    const FVectorRaw bl = Field<FVectorRaw>(s_follow.body, Actor_Location);
    const FRotatorRaw br = Field<FRotatorRaw>(s_follow.body, Actor_Rotation);
    FVector pos(bl.X, bl.Y, bl.Z);
    int yaw = br.Yaw;
    float dz = 0;
    if (MeshOriginYaw(s_follow.ourMesh, ours, ourYaw) && MeshOriginYaw(s_follow.comp, theirs, theirYaw)) {
        pos = FVector(bl.X + (ours[0] - theirs[0]), bl.Y + (ours[1] - theirs[1]), bl.Z + (ours[2] - theirs[2]));
        dz = ours[2] - theirs[2];
        const double d = ourYaw - theirYaw;
        yaw = br.Yaw + static_cast<int>(std::lround(std::atan2(std::sin(d), std::cos(d)) * 32768.0 / 3.14159265358979));
    } else {
        const FVectorRaw loc = Field<FVectorRaw>(me, Actor_Location);
        pos = FVector(loc.X, loc.Y, loc.Z + WalkBodies::Get().StuntZ());
        yaw = Field<FRotatorRaw>(me, Actor_Rotation).Yaw;
    }
    eb.ApplyPuppetTransform(reinterpret_cast<APawn*>(s_follow.body), pos, FRotator(0, yaw, 0), FVector(0, 0, 0));
    const double now = EngineBridge::NowMs();
    if (now - s_follow.lastLogMs > 2000.0) {
        s_follow.lastLogMs = now;
        const FVectorRaw loc = Field<FVectorRaw>(me, Actor_Location);
        char buf[240];
        snprintf(buf, sizeof(buf), "BodyProbe: meshas follow: body at (%.0f, %.0f, %.0f), yaw %d (our Shepard at z %.0f; mesh origins were %.0f apart in z); parent %s",
                 pos.X, pos.Y, pos.Z, yaw, loc.Z, dz,
                 Field<UObject*>(s_follow.comp, SkelComp_ParentAnimComponent) == s_follow.ourMesh ? "ours" : "NOT ours");
        Log(buf);
    }
}
static void FollowStart(const std::string& who, bool mirror) {
    EngineBridge& eb = EngineBridge::Get();
    APawn* me = eb.PlayerPawn();
    if (!me || !eb.IsA(me, "BioPawn")) { Log("BodyProbe: meshas follow: our pawn is no BioPawn"); return; }
    AActor* body = nullptr;
    if (who.empty() || who == "body") body = WalkBodies::Get().OwnSquadBody();
    else { int matches = 0; body = reinterpret_cast<AActor*>(FindActorArg(who, &matches)); }
    if (!body || !eb.IsA(body, "SFXStuntActor")) { Log("BodyProbe: meshas follow: no SFXStuntActor '" + (who.empty() ? std::string("body") : who) + "' here"); return; }
    if (mirror && body != WalkBodies::Get().OwnSquadBody()) { Log("BodyProbe: meshas mirror: only our own walk body ('meshas mirror' or 'meshas mirror body')"); return; }
    UObject* comp = Field<UObject*>(body, StuntActor_BodyMesh);
    UObject* ourMesh = Field<UObject*>(me, Pawn_Mesh);
    if (!comp || !ourMesh) { Log("BodyProbe: meshas follow: a body mesh is missing"); return; }
    if (s_meshAs.on) MeshAsRestore("before meshas follow");
    if (s_follow.on) FollowEnd("before a new follow");
    s_follow.body = body; s_follow.comp = comp; s_follow.ourMesh = ourMesh; s_follow.pawn = me;
    s_follow.oldParent = Field<UObject*>(comp, SkelComp_ParentAnimComponent);
    s_follow.oldUpdate = (Field<uint32_t>(ourMesh, SkelComp_UpdateFlags) & SkelComp_bUpdateSkelWhenNotRendered) != 0;
    s_follow.ownBody = body == WalkBodies::Get().OwnSquadBody();
    s_follow.world = static_cast<uint64_t>(eb.WorldEpoch()); s_follow.on = true;
    s_follow.mirror = mirror;
    Field<uint32_t>(ourMesh, SkelComp_UpdateFlags) |= SkelComp_bUpdateSkelWhenNotRendered;
    Parms::SetParentAnimComponent pa{ ourMesh };
    const bool ok = mirror ? true : eb.Call(comp, "SetParentAnimComponent", "SkeletalMeshComponent", &pa);
    FollowHideOurs(eb, me, true);
    if (s_follow.ownBody) WalkBodies::Get().HoldFollow(true);
    else {
        Parms::SetHidden h{ 1u };
        eb.Call(me, "SetHidden", "Actor", &h);
        Parms::SetHidden show{ 0u };
        eb.Call(body, "SetHidden", "Actor", &show);
    }
    FollowTick();
    UObject* bodyMesh = Field<UObject*>(comp, SkelComp_SkeletalMesh);
    UObject* myMesh = Field<UObject*>(ourMesh, SkelComp_SkeletalMesh);
    if (mirror) {
        Log("BodyProbe: meshas mirror: " + eb.NameWithNumber(body) + " stands where our Shepard is and plays his heaviest sequence; our Shepard hidden; 'meshas off' ends it");
        return;
    }
    Log("BodyProbe: meshas follow: " + eb.NameWithNumber(body) + "'s body (" + (bodyMesh ? std::string(eb.Name(bodyMesh)) : std::string("none")) +
        ") copies our Shepard's bones (" + (myMesh ? std::string(eb.Name(myMesh)) : std::string("none")) + ")" +
        (ok ? "" : " (SetParentAnimComponent FAILED)") + "; it was parented to " +
        (s_follow.oldParent ? eb.NameWithNumber(s_follow.oldParent) : std::string("nothing")) + "; 'meshas off' ends it");
}
static void MeshAsWorldCheck() {   // called each tick from BodyProbe::Tick
    FollowTick();
    if (s_meshAs.on && s_meshAs.world != static_cast<uint64_t>(EngineBridge::Get().WorldEpoch())) MeshAsRestore("new world");
}
// v0.18.65 (000736's streaks under `meshas body`; 000749: `meshas follow` can't place a parented body): which of our mesh's
// bones sit at the component origin (an unset bone pulls its vertices to the feet, the streaks' look) or are left out of
// RequiredBones. "meshas bones" logs the count, the bones at the origin and the bones not required, by name (up to 40 each).
// "meshas refresh" asks the mesh to rebuild its pose (UpdateAnimations, ForceSkelUpdate).
static void MeshAsBones(const char* what) {
    EngineBridge& eb = EngineBridge::Get();
    APawn* me = eb.PlayerPawn();
    UObject* mesh = me ? Field<UObject*>(me, Pawn_Mesh) : nullptr;
    if (!mesh) { Log("BodyProbe: meshas bones: no mesh"); return; }
    if (std::string(what) == "refresh") {
        const bool a = eb.Call(mesh, "UpdateAnimations", "SkeletalMeshComponent", nullptr);
        const bool b = eb.Call(mesh, "ForceSkelUpdate", "SkeletalMeshComponent", nullptr);
        Log(std::string("BodyProbe: meshas refresh: UpdateAnimations ") + (a ? "called" : "FAILED") + ", ForceSkelUpdate " + (b ? "called" : "FAILED"));
        return;
    }
    UObject* sk = Field<UObject*>(mesh, SkelComp_SkeletalMesh);
    auto& space = Field<TArray<uint8_t>>(mesh, SkelComp_SpaceBases);       // FMatrix elements, 64 bytes each
    auto& req = Field<TArray<uint8_t>>(mesh, SkelComp_RequiredBones);      // bone indices (bytes)
    const int n = std::min(space.Count, 256);
    std::vector<bool> required(static_cast<size_t>(std::max(n, 0)), false);
    for (int i = 0; req.Data && i < std::min(req.Count, 256); ++i) if (req.Data[i] < n) required[req.Data[i]] = true;
    std::string atOrigin, notReq;
    int nOrigin = 0, nNotReq = 0;
    for (int i = 0; space.Data && i < n; ++i) {
        const float* m = reinterpret_cast<const float*>(space.Data + static_cast<size_t>(i) * 64);
        const bool origin = !std::isfinite(m[12]) || (std::fabs(m[12]) < 0.5f && std::fabs(m[13]) < 0.5f && std::fabs(m[14]) < 0.5f);
        if (!origin && required[static_cast<size_t>(i)]) continue;
        Parms::GetBoneName gb{ i, {} };
        std::string name = eb.Call(mesh, "GetBoneName", "SkeletalMeshComponent", &gb) ? eb.FNameToString(gb.ReturnValue) : "#" + std::to_string(i);
        if (origin && i > 0) { if (nOrigin++ < 40) atOrigin += (atOrigin.empty() ? "" : ", ") + name; }
        if (!required[static_cast<size_t>(i)]) { if (nNotReq++ < 40) notReq += (notReq.empty() ? "" : ", ") + name; }
    }
    Log("BodyProbe: meshas bones: " + std::string(sk ? eb.Name(sk) : "no mesh") + ": " + std::to_string(space.Count) + " bones, " +
        std::to_string(req.Count) + " required; " + std::to_string(nOrigin) + " at the origin (not the root)" +
        (atOrigin.empty() ? "" : ": " + atOrigin) + "; " + std::to_string(nNotReq) + " not required" + (notReq.empty() ? "" : ": " + notReq));
}

static void MeshAsProbe(const std::string& arg) {
    EngineBridge& eb = EngineBridge::Get();
    std::string who = arg;
    while (!who.empty() && who.back() == ' ') who.pop_back();
    if (who.empty()) { Log("BodyProbe: meshas: usage 'meshas <body|tag=<tag>|ActorName_N|full path>', 'meshas follow [body|actor]' or 'meshas off'"); return; }
    if (who == "off") {
        if (!s_meshAs.on && !s_follow.on) Log("BodyProbe: meshas: off: nothing to put back");
        if (s_meshAs.on) MeshAsRestore("off");
        if (s_follow.on) FollowEnd("off");
        return;
    }
    if (who == "bones" || who == "refresh") { MeshAsBones(who.c_str()); return; }   // v0.18.65
    if (who == "follow" || who.rfind("follow ", 0) == 0) { FollowStart(who.size() > 7 ? who.substr(7) : std::string(), false); return; }
    if (who == "mirror" || who.rfind("mirror ", 0) == 0) { FollowStart(who.size() > 7 ? who.substr(7) : std::string(), true); return; }   // v0.18.66
    if (s_follow.on) FollowEnd("before meshas");
    APawn* me = eb.PlayerPawn();
    if (!me || !eb.IsA(me, "BioPawn")) { Log("BodyProbe: meshas: our pawn is no BioPawn"); return; }
    UObject* from = nullptr;
    if (who == "body") from = WalkBodies::Get().OwnSquadBody();
    else { int matches = 0; from = FindActorArg(who, &matches); }
    if (!from) { Log("BodyProbe: meshas: no actor '" + who + "' here"); return; }
    const bool stunt = eb.IsA(from, "SFXStuntActor");
    if (!stunt && !eb.IsA(from, "BioPawn")) { Log("BodyProbe: meshas: " + eb.NameWithNumber(from) + " is neither an SFXStuntActor nor a BioPawn"); return; }
    if (s_meshAs.on) MeshAsRestore("before a new meshas");
    s_meshAs.pawn = me; s_meshAs.world = static_cast<uint64_t>(eb.WorldEpoch()); s_meshAs.on = true;
    std::string txt;
    for (int i = 0; i < 4; ++i) {
        const MeshAsPart& part = kMeshAsParts[i];
        UObject* ours = Field<UObject*>(me, part.ourField);
        UObject* theirs = Field<UObject*>(from, stunt ? part.theirField : part.ourField);
        UObject* ourMesh = ours ? Field<UObject*>(ours, SkelComp_SkeletalMesh) : nullptr;
        UObject* theirMesh = theirs ? Field<UObject*>(theirs, SkelComp_SkeletalMesh) : nullptr;
        txt += std::string(txt.empty() ? "" : "; ") + part.label + " " + (ourMesh ? eb.Name(ourMesh) : "none") + " -> ";
        if (!ours) { txt += "(we have no component)"; continue; }
        MeshAsSaved& sv = s_meshAs.parts[i];
        sv.comp = ours; sv.mesh = ourMesh; sv.mats = CompMaterials(ours);
        sv.hidden = (Field<uint32_t>(ours, PrimComp_HiddenFlags) & PrimComp_bHidden) != 0;
        if (!theirMesh) {
            // they have no such part (no hair under a helmet, no headgear): hide ours for the time
            Parms::SetHidden h{ 1u };
            eb.Call(ours, "SetHidden", "PrimitiveComponent", &h);
            txt += "none (ours hidden)";
            continue;
        }
        Parms::SetSkeletalMesh sm{ theirMesh, 0u, 0u };
        const bool ok = eb.Call(ours, "SetSkeletalMesh", "SkeletalMeshComponent", &sm);
        SetCompMaterials(eb, ours, CompMaterials(theirs));
        Parms::SetHidden h{ 0u };
        eb.Call(ours, "SetHidden", "PrimitiveComponent", &h);
        txt += std::string(eb.Name(theirMesh)) + (ok ? "" : " (SetSkeletalMesh FAILED)");
    }
    Log("BodyProbe: meshas: our Shepard " + eb.NameWithNumber(me) + " dressed as " + eb.NameWithNumber(from) + ": " + txt +
        (Field<UObject*>(me, BioPawn_MorphHead) ? " (we have a morph head; it may redraw our face)" : "") + "; 'meshas off' puts ours back");
}

// v0.18.75 (user decision 6 Nov, QA review O7.1: an outfit change should show at once): research probe. A squadmate's outfit is its
// own package (BioH_<Name>_00.._03, picked by the Appearance<Name> plot int when it loads), and ME3 has no restyle for a henchman
// (BioPawn.CopyPawnAppearance is an empty event). "outfitlive <appearanceId>": the appearance's variant level is loaded hidden next
// to the one our squadmate came from; once in, its copy of the squadmate lends its body/head/hair/headgear meshes and materials to
// ours (the level stays loaded, so its package keeps them referenced). "outfitlive status" says where it is.
static struct {
    bool waiting = false; double sinceMs = 0; uint64_t world = 0;
    UObject* level = nullptr; std::string levelName, tag; UObject* target = nullptr; bool targetStunt = false;
} s_outfit;
static UObject* StreamingLevelOf(EngineBridge& eb, UObject* actor) {   // the LevelStreaming whose loaded level holds the actor
    if (!actor) return nullptr;
    UObject* lvl = Field<UObject*>(actor, Object_Outer);
    auto& levels = Field<TArray<UObject*>>(eb.WorldInfo(), WorldInfo_StreamingLevels);
    for (int j = 0; lvl && levels.Data && j < std::min(levels.Count, 512); ++j)
        if (levels.Data[j] && Field<UObject*>(levels.Data[j], LevelStreaming_LoadedLevel) == lvl) return levels.Data[j];
    return nullptr;
}
static UObject* StreamingLevelNamed(EngineBridge& eb, const std::string& name) {
    auto& levels = Field<TArray<UObject*>>(eb.WorldInfo(), WorldInfo_StreamingLevels);
    for (int j = 0; levels.Data && j < std::min(levels.Count, 512); ++j)
        if (levels.Data[j] && _stricmp(eb.FNameToString(Field<FNameRaw>(levels.Data[j], LevelStreaming_PackageName)).c_str(), name.c_str()) == 0) return levels.Data[j];
    return nullptr;
}
static void OutfitCopy(EngineBridge& eb, UObject* from) {
    const bool stuntFrom = eb.IsA(from, "SFXStuntActor");
    std::string txt;
    for (int i = 0; i < 4; ++i) {
        const MeshAsPart& part = kMeshAsParts[i];
        UObject* ours = Field<UObject*>(s_outfit.target, s_outfit.targetStunt ? part.theirField : part.ourField);
        UObject* theirs = Field<UObject*>(from, stuntFrom ? part.theirField : part.ourField);
        UObject* ourMesh = ours ? Field<UObject*>(ours, SkelComp_SkeletalMesh) : nullptr;
        UObject* theirMesh = theirs ? Field<UObject*>(theirs, SkelComp_SkeletalMesh) : nullptr;
        txt += std::string(txt.empty() ? "" : "; ") + part.label + " " + (ourMesh ? eb.Name(ourMesh) : "none") + " -> " + (theirMesh ? eb.Name(theirMesh) : "none");
        if (!ours) { txt += " (we have no component)"; continue; }
        if (!theirMesh) { Parms::SetHidden h{ 1u }; eb.Call(ours, "SetHidden", "PrimitiveComponent", &h); txt += " (ours hidden)"; continue; }
        Parms::SetSkeletalMesh sm{ theirMesh, 0u, 0u };
        const bool ok = eb.Call(ours, "SetSkeletalMesh", "SkeletalMeshComponent", &sm);
        const std::vector<UObject*> mats = CompMaterials(theirs);
        SetCompMaterials(eb, ours, mats);
        Parms::SetHidden h{ 0u };
        eb.Call(ours, "SetHidden", "PrimitiveComponent", &h);
        txt += " (" + std::to_string(mats.size()) + " materials" + (ok ? "" : ", SetSkeletalMesh FAILED") + ")";
    }
    Log("BodyProbe: outfitlive: " + eb.NameWithNumber(s_outfit.target) + " takes " + eb.NameWithNumber(from) + "'s look from " + s_outfit.levelName +
        ": " + txt + "; the level stays loaded (hidden). Screenshot it on every copy.");
}
static void OutfitLiveTick() {
    if (!s_outfit.waiting) return;
    EngineBridge& eb = EngineBridge::Get();
    if (static_cast<uint64_t>(eb.WorldEpoch()) != s_outfit.world) { s_outfit.waiting = false; Log("BodyProbe: outfitlive: a new world; stopped"); return; }
    if (!eb.IsLiveObject(s_outfit.level) || !eb.IsLiveObject(s_outfit.target)) { s_outfit.waiting = false; Log("BodyProbe: outfitlive: the level or the squadmate went away"); return; }
    UObject* loaded = Field<UObject*>(s_outfit.level, LevelStreaming_LoadedLevel);
    if (!loaded) {
        if (EngineBridge::NowMs() - s_outfit.sinceMs > 20000.0) { s_outfit.waiting = false; Log("BodyProbe: outfitlive: " + s_outfit.levelName + " didn't load in 20 s"); }
        return;
    }
    s_outfit.waiting = false;
    Log("BodyProbe: outfitlive: " + s_outfit.levelName + " loaded (hidden) after " + std::to_string(static_cast<int>(EngineBridge::NowMs() - s_outfit.sinceMs)) + " ms");
    UObject* from = nullptr;
    std::string seen;
    TArray<UObject*>* objs = eb.GObjects();
    for (int32_t i = 0; objs && objs->Data && i < objs->Count && !from; ++i) {
        UObject* o = objs->Data[i];
        if (!o || eb.IsPendingKill(o) || Field<UObject*>(o, Object_Outer) != loaded || !eb.IsA(o, "Actor")) continue;
        if (!eb.IsA(o, "BioPawn") && !eb.IsA(o, "SFXStuntActor")) continue;
        const std::string tag = eb.FNameToString(eb.TagOf(static_cast<AActor*>(o)));
        if (seen.size() < 300) seen += " " + eb.NameWithNumber(o) + "[" + tag + "]";
        if (_stricmp(tag.c_str(), s_outfit.tag.c_str()) == 0) from = o;
    }
    if (!from) { Log("BodyProbe: outfitlive: no actor tagged " + s_outfit.tag + " in " + s_outfit.levelName + "; its characters:" + (seen.empty() ? std::string(" none") : seen)); return; }
    OutfitCopy(eb, from);
}
static void OutfitLiveProbe(const std::string& arg) {
    EngineBridge& eb = EngineBridge::Get();
    if (arg == "status") {
        Log("BodyProbe: outfitlive: " + std::string(s_outfit.waiting ? "waiting for " + s_outfit.levelName : "idle") + (s_outfit.target ? ", target " + eb.NameWithNumber(s_outfit.target) : ""));
        return;
    }
    const int id = std::atoi(arg.c_str());
    UObject* cdo = eb.FindDefaultObject(eb.FindClass("SFXGUIData_TeamSelect"));
    if (!cdo || !eb.WorldInfo()) { Log("BodyProbe: outfitlive: no team select data or world"); return; }
    auto& sets = Field<TArrayRaw>(cdo, TeamSelectData_SelectAppearances);
    const uint8_t* a = nullptr;
    for (int i = 0; sets.Data && i < sets.Count && !a; ++i) {
        const uint8_t* s = static_cast<const uint8_t*>(sets.Data) + static_cast<size_t>(i) * AppearanceSet_Stride;
        if (*reinterpret_cast<const int32_t*>(s + AppearanceSet_AppearanceId) == id) a = s;
    }
    if (!a) { Log("BodyProbe: outfitlive: no appearance id " + std::to_string(id) + " ('squadmenu' / the Outfits tab lists them)"); return; }
    const std::string tag = eb.FNameToString(*reinterpret_cast<const FNameRaw*>(a + AppearanceSet_MemberTag));
    const int value = *reinterpret_cast<const int32_t*>(a + AppearanceSet_Value);
    UObject* target = OutfitTargetFor(tag, -1);
    if (!target) { Log("BodyProbe: outfitlive: no " + tag + " here to restyle"); return; }
    std::string why;
    if (!OutfitLiveStart(tag, value, target, why)) Log("BodyProbe: outfitlive " + std::to_string(id) + ": " + why);
}

UObject* OutfitTargetFor(const std::string& tag, int slot) {
    EngineBridge& eb = EngineBridge::Get();
    auto tagged = [&](UObject* o) { return o && _stricmp(eb.FNameToString(eb.TagOf(static_cast<AActor*>(o))).c_str(), tag.c_str()) == 0; };
    UObject* target = SquadManager::Get().PossessedPawn();
    if (!tagged(target)) target = nullptr;
    if (!target) for (APawn* p : eb.CollectPawns()) if (tagged(p)) { target = p; break; }
    if (!target && slot >= 0 && slot < kMaxPlayers) {   // a hub body: a squadmate's stunt copy only, never a Shepard copy
        AActor* body = WalkBodies::Get().BodyActor(static_cast<uint8_t>(slot));
        if (body && eb.IsLiveObject(body) && eb.IsA(body, "SFXStuntActor")) target = body;   // v0.21.64 (R2452-1): liveness first
    }
    if (!target) { AActor* body = WalkBodies::Get().OwnSquadBody(); if (body && eb.IsLiveObject(body) && tagged(body)) target = body; }
    return target;
}

bool OutfitLiveStart(const std::string& tag, int value, UObject* target, std::string& why) {
    EngineBridge& eb = EngineBridge::Get();
    if (!target || !eb.IsLiveObject(target) || !eb.WorldInfo() || !eb.PC()) { why = "no squadmate or world here"; return false; }
    UObject* from = StreamingLevelOf(eb, target);
    const std::string fromName = from ? eb.FNameToString(Field<FNameRaw>(from, LevelStreaming_PackageName)) : std::string();
    // list every BioH level of this squadmate the world knows (data for the real fix)
    std::string list;
    const std::string stem = tag.rfind("hench_", 0) == 0 ? tag.substr(6) : tag;
    auto& levels = Field<TArray<UObject*>>(eb.WorldInfo(), WorldInfo_StreamingLevels);
    for (int j = 0; levels.Data && j < std::min(levels.Count, 512); ++j) {
        if (!levels.Data[j]) continue;
        const std::string n = eb.FNameToString(Field<FNameRaw>(levels.Data[j], LevelStreaming_PackageName));
        std::string low = n; for (char& c : low) c = static_cast<char>(tolower(static_cast<unsigned char>(c)));
        std::string want = "bioh_" + stem; for (char& c : want) c = static_cast<char>(tolower(static_cast<unsigned char>(c)));
        if (low.rfind(want, 0) == 0) list += " " + n + (Field<UObject*>(levels.Data[j], LevelStreaming_LoadedLevel) ? "(loaded)" : "");
    }
    Log("BodyProbe: outfit at once: " + tag + " value " + std::to_string(value) + "; " + eb.NameWithNumber(target) + " came from " +
        (fromName.empty() ? std::string("no streaming level") : fromName) + "; this world's " + stem + " levels:" + (list.empty() ? std::string(" none") : list));
    // the variant level: the digits after "_<stem>_" in ours, replaced with the value's two digits
    std::string want;
    if (!fromName.empty()) {
        std::string low = fromName; for (char& c : low) c = static_cast<char>(tolower(static_cast<unsigned char>(c)));
        std::string key = "_" + stem + "_"; for (char& c : key) c = static_cast<char>(tolower(static_cast<unsigned char>(c)));
        const size_t at = low.find(key);
        if (at != std::string::npos && at + key.size() + 2 <= fromName.size()) {
            char dd[4]; snprintf(dd, sizeof(dd), "%02d", value);
            want = fromName.substr(0, at + key.size()) + dd + fromName.substr(at + key.size() + 2);
        }
    }
    if (want.empty()) { why = "can't name the outfit's level from '" + fromName + "'"; return false; }
    if (_stricmp(want.c_str(), fromName.c_str()) == 0) { why = want + " is the one already shown (that outfit is on)"; return true; }
    UObject* lvl = StreamingLevelNamed(eb, want);
    if (!lvl) { why = "this world has no streaming level " + want + " (the outfit shows from the next area)"; return false; }
    if (s_outfit.waiting) Log("BodyProbe: outfit at once: " + s_outfit.levelName + " for " + s_outfit.tag + " is given up for a new one");
    s_outfit = {};
    s_outfit.waiting = true; s_outfit.sinceMs = EngineBridge::NowMs(); s_outfit.world = static_cast<uint64_t>(eb.WorldEpoch());
    s_outfit.level = lvl; s_outfit.levelName = want; s_outfit.tag = tag; s_outfit.target = target; s_outfit.targetStunt = eb.IsA(target, "SFXStuntActor");
    if (Field<UObject*>(lvl, LevelStreaming_LoadedLevel)) { Log("BodyProbe: outfit at once: " + want + " is loaded already"); OutfitLiveTick(); return true; }
    Parms::LevelStreamingStatusChanged p{ lvl, 1u, 0u, 0u };
    eb.Call(eb.PC(), "LevelStreamingStatusChanged", "PlayerController", &p);
    Log("BodyProbe: outfit at once: asked for " + want + " (loaded, not shown); waiting up to 20 s");
    return true;
}

// v0.18.28 (A4): our pawn and our camera (the controller's rotation) turn to the actor; level, no pitch.
// v0.18.69 (000767/000770: the host's camera looked over the body at the wall): look = also pitch the view at the target's
// chest (60 units above a walk body's origin, its feet; a pawn's origin is its centre already)
static std::string FaceActor(UObject* target, bool look = false) {
    EngineBridge& eb = EngineBridge::Get();
    APawn* me = eb.PlayerPawn();
    UObject* pc = eb.PC();
    if (!me || !pc || !target) return "no pawn or controller";
    const FVector d = eb.Location(static_cast<AActor*>(target)) - eb.Location(me);
    if (d.Size2D() < 1.0f) return "it is where we stand";
    const int32_t yaw = static_cast<int32_t>(std::atan2(d.Y, d.X) * (32768.0 / 3.141592653589793)) & 0xFFFF;
    Field<FRotator>(me, Actor_Rotation) = FRotator(0, yaw, 0);
    int32_t pitch = 0;
    if (look) {
        const float up = (eb.IsA(target, "Pawn") ? 0.0f : 60.0f) + d.Z - 60.0f;   // from our eyes, about 60 units over our centre
        pitch = static_cast<int32_t>(std::atan2(up, d.Size2D()) * (32768.0 / 3.141592653589793)) & 0xFFFF;
    }
    Field<FRotator>(pc, Actor_Rotation) = FRotator(pitch, yaw, 0);
    char line[160];
    snprintf(line, sizeof(line), "%s turned to yaw %d%s, %.0f units away", eb.NameWithNumber(me).c_str(), yaw,
             look ? (", view pitch " + std::to_string(pitch > 32767 ? pitch - 65536 : pitch)).c_str() : "", d.Size());
    return line;
}

// v0.16.8: the loadsave itself (now or after the warm-up), then the 20 s check in Tick.
void BodyProbe::StartLoad() {
    EngineBridge& eb = EngineBridge::Get();
    const bool ok = eb.LoadSaveFile(m_loadCareer, m_loadFile);
    Log(std::string("BodyProbe: loadsave -> ") + (ok ? "called" : "FAILED") + " (map " + eb.MapName() +
        (eb.AtTitleScreen() ? ", title screen" : "") + ")");
    if (ok) { m_loadCheckAtMs = EngineBridge::NowMs() + 20000.0; m_loadCheckEpoch = eb.WorldEpoch(); m_loadCheckFile = m_loadFile; }
}

// v0.21.46 (me3-qa 9 Dec, automation round: rows V2116-c, Kaidan's flicker in the Flux pass-out that a 2 s StateNet sample and
// 1/s screenshots missed, and V2113-b, EDI must stay EDI through two drinks): 'watch hidden <actor>' logs, from the tick it
// sees it, every change of the actor's hidden state (its own bHidden and its body mesh's HiddenGame) and of its body (head)
// mesh, until 'watch off'. <actor> as elsewhere (tag=<tag>, a full path, Name_N, body<n>); a bare word that names nothing is
// tried as a tag. Up to 8 watches; each is found again in a new world. 'mesh <actor>' logs the meshes once.
namespace {
struct HiddenWatch {
    std::string arg, name;
    UObject* actor = nullptr;
    uint64_t epoch = 0;
    double findMs = 0;
    int state = -1;
    UObject* mesh = nullptr;
    UObject* head = nullptr;
    int changes = 0;
    bool goneLogged = false;
};
std::vector<HiddenWatch> s_hiddenWatches;
// v0.21.46 (me3-qa, row V2119-1: both profiles on Runt hide the helmet in cinematics): 'helmetpref hide|show|profile' holds our
// PlayerReplicationInfo's bHideCinematicHelmetPreference for this run (the game copies the profile's option there whenever it
// refreshes its profile cache; the profile itself is never written). A host sends it to clients as its own option.
int s_helmetForce = -1;   // -1 the profile's, 0 helmets shown in cinematics, 1 hidden
int s_helmetLogs = 0;
} // namespace

static UObject* WatchFind(const std::string& arg) {
    int n = 0;
    UObject* a = FindActorArg(arg, &n);
    if (!a && arg.find('=') == std::string::npos && arg.find('.') == std::string::npos && arg.rfind("body", 0) != 0)
        a = FindActorArg("tag=" + arg, &n);
    return a;
}
static UObject* BodyMeshOf(EngineBridge& eb, UObject* a, bool head = false) {
    if (!a || !eb.IsLiveObject(a)) return nullptr;
    UObject* c = nullptr;
    if (eb.IsA(a, "SFXStuntActor")) c = Field<UObject*>(a, head ? StuntActor_HeadMesh : StuntActor_BodyMesh);
    else if (!head && eb.IsA(a, "Pawn")) c = Field<UObject*>(a, Pawn_Mesh);
    return c && eb.IsLiveObject(c) ? c : nullptr;
}
static UObject* SkelMeshOf(EngineBridge& eb, UObject* comp) {
    UObject* m = comp ? Field<UObject*>(comp, SkelComp_SkeletalMesh) : nullptr;
    return m && eb.IsLiveObject(m) ? m : nullptr;
}
std::string WeaponsOnBody(UObject* pawn);   // v0.21.236: EngineBridgeGame.cpp
static std::string MeshLine(EngineBridge& eb, UObject* a) {
    UObject* c = BodyMeshOf(eb, a);
    if (!c) return "no body mesh component";
    UObject* m = SkelMeshOf(eb, c);
    std::string s = "body mesh " + (m ? eb.FullPath(m) : std::string("none"));
    if (UObject* h = BodyMeshOf(eb, a, true)) {
        UObject* hm = SkelMeshOf(eb, h);
        s += ", head mesh " + (hm ? eb.FullPath(hm) : std::string("none"));
    }
    return s;
}
static int HiddenState(EngineBridge& eb, UObject* a) {
    int st = (Field<uint32_t>(a, Actor_Flags25C) & Actor_bHidden) ? 1 : 0;
    if (UObject* c = BodyMeshOf(eb, a)) if (Field<uint32_t>(c, PrimComp_HiddenFlags) & PrimComp_bHidden) st |= 2;
    return st;
}
static void HiddenWatchTick() {
    if (s_hiddenWatches.empty()) return;
    EngineBridge& eb = EngineBridge::Get();
    const double now = EngineBridge::NowMs();
    for (HiddenWatch& w : s_hiddenWatches) {
        if (w.epoch != eb.WorldEpoch()) { w.epoch = eb.WorldEpoch(); w.actor = nullptr; w.findMs = 0; w.state = -1; w.mesh = w.head = nullptr; }
        if (w.actor && (!eb.IsLiveObject(w.actor) || eb.IsPendingKill(w.actor))) {
            w.actor = nullptr;
            if (!w.goneLogged) { w.goneLogged = true; Log("BodyProbe: watch " + w.name + ": gone"); }
        }
        // v0.21.48 (me3-qa 002082: body2 was found again 20 s after a new claim, and never for EDI's): body<n> follows the player's
        // current body every tick (the old body may stay live as its squadmate's own stunt actor)
        if (w.arg.size() == 5 && w.arg.rfind("body", 0) == 0 && w.arg[4] >= '1' && w.arg[4] <= '4') {
            UObject* now_b = WalkBodies::Get().BodyActor(static_cast<uint8_t>(w.arg[4] - '1'));
            if (now_b != w.actor && now_b && eb.IsLiveObject(now_b)) {
                if (w.actor) Log("BodyProbe: watch " + w.arg + ": now " + eb.NameWithNumber(now_b) + " (was " + w.name + ")");
                w.actor = nullptr;
                w.findMs = 0;
            }
        }
        if (!w.actor) {
            if (now - w.findMs < 2000.0 || !eb.InGame()) continue;
            w.findMs = now;
            UObject* a = WatchFind(w.arg);
            if (!a) continue;
            w.actor = a; w.name = eb.NameWithNumber(a); w.state = -1; w.mesh = w.head = nullptr; w.goneLogged = false;
        }
        const int st = HiddenState(eb, w.actor);
        UObject* c = BodyMeshOf(eb, w.actor);
        UObject* m = SkelMeshOf(eb, c);
        UObject* hm = SkelMeshOf(eb, BodyMeshOf(eb, w.actor, true));
        auto say = [&](int s) { return std::string((s & 1) ? "hidden" : "shown") + " (actor bHidden " + std::to_string(s & 1) + ", body mesh HiddenGame " +
                                       std::to_string((s >> 1) & 1) + (c ? "" : ", no body mesh") + ")"; };
        if (w.state < 0) {
            Log("BodyProbe: watch " + w.name + " (" + w.arg + "): " + say(st) + "; " + MeshLine(eb, w.actor) + "; game mode " + std::to_string(eb.CurrentGameMode()));
        } else if (st != w.state) {
            ++w.changes;
            if (w.changes <= 300 || w.changes % 50 == 0)
                Log("BodyProbe: watch " + w.name + ": " + say(w.state) + " -> " + say(st) + "; change " + std::to_string(w.changes) +
                    ", game mode " + std::to_string(eb.CurrentGameMode()));
        }
        if (w.state >= 0 && (m != w.mesh || hm != w.head))
            Log("BodyProbe: watch " + w.name + ": mesh changed: " + MeshLine(eb, w.actor));
        w.state = st; w.mesh = m; w.head = hm;
    }
}
static void WatchProbe(const std::string& arg) {
    std::istringstream in(arg);
    std::string what, who;
    in >> what;
    std::getline(in, who);
    const size_t a = who.find_first_not_of(' ');
    who = a == std::string::npos ? "" : who.substr(a);
    if (what == "off") { Log("BodyProbe: watch: " + std::to_string(s_hiddenWatches.size()) + " watch(es) off"); s_hiddenWatches.clear(); return; }
    if (what == "list" || what.empty()) {
        std::string l;
        for (const HiddenWatch& w : s_hiddenWatches) l += " [" + w.arg + (w.actor ? " = " + w.name : std::string(" (not found yet)")) + ", " + std::to_string(w.changes) + " change(s)]";
        Log("BodyProbe: watch: " + (l.empty() ? std::string(" none") : l) + " (watch hidden <actor> | watch off)");
        return;
    }
    if (what != "hidden" || who.empty()) { Log("BodyProbe: watch hidden <tag|tag=..|path|Name_N|body<n>> | watch list | watch off"); return; }
    if (s_hiddenWatches.size() >= 8) { Log("BodyProbe: watch: 8 watches already (watch off first)"); return; }
    HiddenWatch w;
    w.arg = who;
    w.name = who;
    s_hiddenWatches.push_back(w);
    Log("BodyProbe: watch hidden " + who + ": every hidden/shown and mesh change is logged from now on (found within 2 s, again in each world)");
}
static void HelmetPrefTick() {
    if (s_helmetForce < 0) return;
    EngineBridge& eb = EngineBridge::Get();
    UObject* pc = eb.PC();
    UObject* pri = pc && eb.IsLiveObject(pc) ? Field<UObject*>(pc, Controller_PlayerReplicationInfo) : nullptr;
    if (!pri || !eb.IsLiveObject(pri) || !eb.IsA(pri, "SFXPRI_NativeBase")) return;
    uint32_t& f = Field<uint32_t>(pri, SFXPRI_Flags34C);
    const bool hidden = (f & SFXPRI_bHideCinematicHelmetPreference) != 0;
    if (hidden == (s_helmetForce == 1)) return;
    if (s_helmetForce == 1) f |= SFXPRI_bHideCinematicHelmetPreference; else f &= ~SFXPRI_bHideCinematicHelmetPreference;
    if (s_helmetLogs++ < 10)
        Log(std::string("BodyProbe: helmetpref: our 'hide helmet in cinematics' set to ") + (s_helmetForce == 1 ? "on" : "off") +
            " for this run (it read " + (hidden ? "on" : "off") + "; the profile is not written)");
}
static void HelmetPrefProbe(const std::string& arg) {
    EngineBridge& eb = EngineBridge::Get();
    const std::string a = Lower(arg);
    if (a == "hide") s_helmetForce = 1;
    else if (a == "show") s_helmetForce = 0;
    else if (a == "profile") s_helmetForce = -1;
    else if (!a.empty() && a != "status") { Log("BodyProbe: helmetpref hide|show|profile|status"); return; }
    UObject* pc = eb.PC();
    UObject* pri = pc && eb.IsLiveObject(pc) ? Field<UObject*>(pc, Controller_PlayerReplicationInfo) : nullptr;
    const bool ok = pri && eb.IsLiveObject(pri) && eb.IsA(pri, "SFXPRI_NativeBase");
    HelmetPrefTick();
    Log(std::string("BodyProbe: helmetpref: held ") + (s_helmetForce < 0 ? "no (the profile's)" : s_helmetForce ? "hide" : "show") +
        "; our 'hide helmet in cinematics' reads " + (ok ? ((Field<uint32_t>(pri, SFXPRI_Flags34C) & SFXPRI_bHideCinematicHelmetPreference) ? "on" : "off") : std::string("? (no PRI yet)")));
}

// v0.21.69: see the header (physwatch)
// v0.21.76 (me3-qa 002824, E.3 at Citadel II's Lot 9): the test keeps "testgod", "hostiles" and "savegate"
void BodyProbe::TestKeepTick() {
    if (!m_testGod && !m_testGodSquad && !m_hostiles && !m_saveGateOpen) return;
    if (NetManager::Get().IsClient()) return;    // the host's world is the truth; a client's save block is SaveSync's
    EngineBridge& eb = EngineBridge::Get();
    if (m_saveGateOpen) {
        UObject* pc = eb.PC();
        if (pc && eb.IsLiveObject(pc)) {
            uint32_t& f = Field<uint32_t>(pc, BioPC_Flags_DA0);
            if (f & BioPC_bKismetNoSave) {
                if (!m_saveGateCleared) Log("BodyProbe: savegate: the level's Kismet save block (reason strref " +
                                            std::to_string(Field<int32_t>(pc, BioPC_KismetNoSaveReason)) + ") cleared");
                m_saveGateReason = Field<int32_t>(pc, BioPC_KismetNoSaveReason);
                m_saveGateCleared = true;
                f &= ~BioPC_bKismetNoSave;
            }
        }
    }
    APawn* me = eb.PlayerPawn();
    if (m_testGod && me && eb.IsLiveObject(me) && !eb.IsDead(me)) eb.SetMin1Health(me, true);   // every tick: nothing else may clear it first
    const double now = EngineBridge::NowMs();
    const bool refill = now >= m_testKeepNextMs;
    if (m_testGodSquad) {                        // v0.21.232: a squadmate that is down stays down (downcopy, then a revive)
        for (uint8_t s = 1; s < kMaxPlayers; ++s) {
            APawn* p = SquadManager::Get().PawnForSlot(s);
            if (!p || p == me || !eb.IsLiveObject(p) || !eb.IsA(p, "BioPawn") || eb.IsDownOrDead(p)) continue;
            eb.SetMin1Health(p, true);
            const float maxH = refill ? eb.GetMaxHealth(p) : 0.0f;
            if (maxH > 0.0f && eb.GetHealth(p) < maxH * 0.5f) eb.SetHealth(p, maxH);
        }
    }
    if (!refill) return;
    m_testKeepNextMs = now + 250.0;
    if (m_testGod && me && eb.IsLiveObject(me) && !eb.IsDead(me)) {
        const float maxH = eb.GetMaxHealth(me);
        if (maxH > 0.0f && eb.GetHealth(me) < maxH * 0.5f) eb.SetHealth(me, maxH);
    }
    if (!m_hostiles) return;
    if (eb.WorldEpoch() != m_hostilesEpoch) { m_hostilesEpoch = eb.WorldEpoch(); m_hostilesDone.clear(); }
    for (APawn* p : eb.CollectPawns()) {
        if (!EnemyCensus::IsCombatPawn(p) || eb.IsDownOrDead(p)) continue;
        const bool seen = std::find(m_hostilesDone.begin(), m_hostilesDone.end(), p) != m_hostilesDone.end();
        if (m_hostiles == 2) {
            if (seen) continue;
            if (eb.SetAIEnabled(p, false)) {
                m_hostilesDone.push_back(p);
                ++m_hostilesFrozen;
                Log("BodyProbe: hostiles freeze: " + eb.NameWithNumber(p) + " (" + eb.Name(eb.ClassOf(p)) + ") AI off (" + std::to_string(m_hostilesFrozen) + " so far)");
            }
            continue;
        }
        // kill: again every 250 ms until it is dead (a pawn still spawning can refuse damage)
        const float amount = std::max(100000.0f, (eb.GetHealth(p) + eb.GetShields(p)) * 10.0f);
        const bool ok = eb.ApplyDamage(p, amount, me);
        if (!seen) {
            m_hostilesDone.push_back(p);
            ++m_hostilesKilled;
            Log("BodyProbe: hostiles kill: " + eb.NameWithNumber(p) + " (" + eb.Name(eb.ClassOf(p)) + ") TakeDamage " + (ok ? "called" : "FAILED") +
                " (" + std::to_string(m_hostilesKilled) + " so far)");
        }
    }
}

void BodyProbe::PhysWatchTick() {
    if (m_physUntilMs <= 0) return;
    const double now = EngineBridge::NowMs();
    if (now > m_physUntilMs) { m_physUntilMs = 0; Log("BodyProbe: PHYSWATCH END"); return; }
    if (now < m_physNextMs) return;
    m_physNextMs = now + 500.0;
    EngineBridge& eb = EngineBridge::Get();
    APawn* p = SquadManager::Get().PossessedPawn();
    if (!p) p = eb.PlayerPawn();
    if (!p || !eb.IsLiveObject(p) || eb.IsPendingKill(p)) { Log("BodyProbe: PHYSWATCH no pawn"); return; }
    const FVector at = eb.Location(p), v = eb.Velocity(p), acc = Field<FVector>(p, Actor_Acceleration), fl = Field<FVector>(p, Pawn_Floor);
    UObject* base = Field<UObject*>(p, Actor_Base);
    const bool cw = (Field<uint32_t>(p, Actor_Flags260) & Actor_bCollideWorld) != 0;
    char b[360];
    snprintf(b, sizeof(b), "BodyProbe: PHYSWATCH %s physics %u at %.0f %.0f %.0f vel %.0f %.0f %.0f acc %.0f %.0f %.0f floor %.2f %.2f %.2f collideworld %d gravity %.2f custom action %d base ",
             eb.NameWithNumber(p).c_str(), static_cast<unsigned>(Field<uint8_t>(p, Actor_Physics)), at.X, at.Y, at.Z, v.X, v.Y, v.Z, acc.X, acc.Y, acc.Z,
             fl.X, fl.Y, fl.Z, cw ? 1 : 0, Field<float>(p, Actor_GravityScaling), eb.IsA(p, "BioPawn") ? Field<int32_t>(p, BioPawn_CurrentCustomAction) : -1);
    Log(std::string(b) + (base && eb.IsLiveObject(base) ? eb.NameWithNumber(base) : std::string("none")));
}

void BodyProbe::Tick() {
    EngineBridge& eb = EngineBridge::Get();
    RecipeSteps::Get().Tick();   // v0.21.24 (automation item 3): waitstate, goto, shoot
    if (m_slowLoadMs > 0 && eb.WorldInfo() && (eb.WorldEpoch() != m_slowLoadEpoch || eb.WorldInfo() != m_slowLoadWorld)) {   // v0.21.69
        const int ms = m_slowLoadMs;
        m_slowLoadMs = 0;
        Log("BodyProbe: slowload: the game thread stops for " + std::to_string(ms) + " ms at the new world (map '" + eb.MapName() + "')");
        Sleep(static_cast<DWORD>(ms));
        Log("BodyProbe: slowload: the game thread runs again");
    }
    HiddenWatchTick();    // v0.21.46
    PhysWatchTick();      // v0.21.69
    TestKeepTick();       // v0.21.76
    HelmetPrefTick();     // v0.21.46
    MeshAsWorldCheck();   // v0.18.62
    OutfitLiveTick();     // v0.18.75 (O7.1 probe)
    if (m_streamCheckAtMs > 0 && EngineBridge::NowMs() >= m_streamCheckAtMs) CheckStreamedLevel();
    if (m_loadAtMs > 0 && EngineBridge::NowMs() >= m_loadAtMs) { m_loadAtMs = 0; StartLoad(); }   // v0.16.8
    if (m_loadCheckAtMs > 0 && EngineBridge::NowMs() >= m_loadCheckAtMs) {   // v0.15.1: did the loadsave do anything?
        m_loadCheckAtMs = 0;
        if (eb.WorldEpoch() == m_loadCheckEpoch)
            Log("BodyProbe: loadsave " + m_loadCheckFile + ": no new world 20 s later, the game ignored the load (map " +
                eb.MapName() + (eb.AtTitleScreen() ? ", title screen" : "") + "); load it from Load Game");
        else
            Log("BodyProbe: loadsave " + m_loadCheckFile + ": a new world started (map " + eb.MapName() + ")");
    }
    if (m_mbStage != 0) TickMakeBody();
    if (m_downHold) TickDownHold();
    if (m_unityWatch) {
        if (m_unityWatchEpoch != eb.WorldEpoch()) m_unityWatch = nullptr;
        else SquadManager::Get().ProbeUnityWatch(m_unityWatch);
    }
    if (m_blendCheckAtMs > 0 && EngineBridge::NowMs() >= m_blendCheckAtMs) {
        m_blendCheckAtMs = 0;
        if (m_stuntBlend && eb.WorldEpoch() == m_epoch && m_body && !eb.IsPendingKill(m_body)) {
            UObject* seq = m_seqNodes.empty() ? nullptr : m_seqNodes[0];
            char line[200];
            snprintf(line, sizeof(line), "BodyProbe: 1 s later: stunt blend active child %d, seq #0 %s rate %.2f",
                     Field<int32_t>(m_stuntBlend, AnimBlendList_ActiveChildIndex),
                     seq ? eb.FNameToString(Field<FNameRaw>(seq, AnimNodeSequence_AnimSeqName)).c_str() : "-",
                     seq ? Field<float>(seq, AnimNodeSequence_Rate) : 0.0f);
            Log(line);
        }
    }
    if (m_describeAtMs > 0 && EngineBridge::NowMs() >= m_describeAtMs) {
        m_describeAtMs = 0;
        if (eb.WorldEpoch() == m_epoch && m_body) { Log("BodyProbe: 1 s after spawn:"); DescribeBody(); }
    }
    if (m_orbit) { TickOrbit(EngineBridge::NowMs()); return; }
    if (!m_follow) return;
    if (eb.WorldEpoch() != m_epoch || NetManager::Get().IsActive() || !m_body || eb.IsPendingKill(m_body)) {
        m_follow = false;
        return;
    }
    APawn* me = eb.PlayerPawn();
    if (!me || me == m_body) return;
    const double now = EngineBridge::NowMs();

    TransformSample s;
    s.sequence = ++m_followSeq;
    s.senderTimeMs = static_cast<uint32_t>(static_cast<uint64_t>(now));
    const FVector l = eb.Location(me), v = eb.Velocity(me);
    const FRotator r = eb.Rotation(me);
    const double yaw = r.Yaw * (6.283185307179586 / 65536.0);
    // Beside and slightly behind Shepard (run 11: 2 m straight behind sat in the camera).
    const double fx = std::cos(yaw), fy = std::sin(yaw);      // forward
    const double rx = -fy, ry = fx;                           // right (UE3: +Y is right of +X)
    s.pos[0] = l.X + static_cast<float>(rx * m_offsetRight - fx * m_offsetBack);
    s.pos[1] = l.Y + static_cast<float>(ry * m_offsetRight - fy * m_offsetBack);
    s.pos[2] = l.Z;
    s.vel[0] = v.X; s.vel[1] = v.Y; s.vel[2] = v.Z;
    s.pitch = r.Pitch; s.yaw = r.Yaw; s.roll = r.Roll;
    m_followBuf.Push(s, now);

    TransformSample out;
    if (!m_followBuf.Sample(now, out)) return;
    const FVector target(out.pos[0], out.pos[1], out.pos[2]);
    ++m_moves;
    if (!eb.ApplyPuppetTransform(m_body, target, FRotator(out.pitch, out.yaw, out.roll),
                                 FVector(out.vel[0], out.vel[1], out.vel[2])))
        ++m_moveFailures;
    UpdateFollowAnim(std::sqrt(out.vel[0] * out.vel[0] + out.vel[1] * out.vel[1]));
    const FVector got = eb.Location(m_body);
    const float dx = got.X - target.X, dy = got.Y - target.Y, dz = got.Z - target.Z;
    const float drift = std::sqrt(dx * dx + dy * dy + dz * dz);
    if (drift > m_maxDrift) m_maxDrift = drift;

    if (now - m_lastFollowLogMs > 2000.0) {
        m_lastFollowLogMs = now;
        char line[192];
        snprintf(line, sizeof(line), "BodyProbe: follow: speed %.0f, drift %.0f (max %.0f), SetLocation refused %d/%d",
                 v.Size2D(), drift, m_maxDrift, m_moveFailures, m_moves);
        Log(line);
    }
}

void BodyProbe::TickOrbit(double now) {
    EngineBridge& eb = EngineBridge::Get();
    if (eb.WorldEpoch() != m_epoch || !m_body || eb.IsPendingKill(m_body)) { m_orbit = false; return; }
    // What physics left the body with since our last move (does the engine keep our velocity?).
    const FVector velAfter = eb.Velocity(m_body);
    const uint8_t phys = Field<uint8_t>(m_body, Actor_Physics);
    const double dt = std::min(0.1, (now - m_orbitLastMs) / 1000.0);
    m_orbitLastMs = now;
    m_orbitAngle += dt * m_orbitSpeed / std::max(50.0f, m_orbitRadius);
    const double c = std::cos(m_orbitAngle), sn = std::sin(m_orbitAngle);
    const FVector pos(m_orbitCenter.X + static_cast<float>(c * m_orbitRadius),
                      m_orbitCenter.Y + static_cast<float>(sn * m_orbitRadius), m_orbitCenter.Z);
    const FVector vel(static_cast<float>(-sn * m_orbitSpeed), static_cast<float>(c * m_orbitSpeed), 0.0f);
    const int32_t yaw = static_cast<int32_t>(std::atan2(vel.Y, vel.X) * (65536.0 / 6.283185307179586));
    eb.ApplyPuppetTransform(m_body, pos, FRotator(0, yaw, 0), vel);
    if (now - m_orbitLogMs > 2000.0) {
        m_orbitLogMs = now;
        char line[200];
        snprintf(line, sizeof(line), "BodyProbe: orbit: physics %u, velocity after physics %.0f (set %.0f), fMoveMag %.2f, walking %d",
                 phys, velAfter.Size2D(), vel.Size2D(), Field<float>(m_body, BioPawn_fMoveMag),
                 (Field<uint32_t>(m_body, Pawn_Flags574) & Pawn_bIsWalking) ? 1 : 0);
        Log(line);
    }
}

// ---------------------------------------------------------------------------
// Command file (automation). Commands, one per line; '#' starts a comment:
//   scan | load <path> | spawn | spawncopy | follow | possess | back | destroy
//   levels [filter] | stream <level> | adopt | levelactors <package> | dumppawns | status | quit
//   adopttag <tag> | spawntag <tag> | bring | describe
//   anims [filter] | playanim <slot#> <anim> [rate] [loop] | stopanim | walkanim <walk> <run> [slot#] [idle]
//   followoffset <right> <back> | unstream <level> | hidelevel <level> | animtree | findanims <seq> [set] | useanimset <set>
//   seqplay <seq#> <anim> [rate] [loop] [child#] | makebody <garrus|liara|tali|edi|javik|kaidan|ashley|james>
//   open <map> | host [port] [password] | stophost | join <ip> [port] [password] | leave | netstatus
//   quit [force] | claim <name|none>   (v0.11.1: two-PC watcher commands, tools/coop_watcher)
// ---------------------------------------------------------------------------
// v0.18.36 (000502: FindName missed ChaseStarted, SS_PREPARE_CHASE and SS_DISPLAY_CHASE, names Mars loads late; the
// trigger fallback carried them): probe `namewalk [name]` walks the name pools exactly as EngineBridge::FindName does and
// logs, per pool, how many entries it walked, where and why it stopped and the bytes there; then searches the pool's
// readable memory for the name's characters and decodes the entry header in front of each hit, so the walk's mistake
// (a gap, padding, a wide entry, a different header) can be read off the log. Read-only.
static std::string HexBytes(const uint8_t* p, size_t n) {
    std::string s; char b[4];
    for (size_t i = 0; i < n; ++i) { snprintf(b, sizeof(b), "%02x", p[i]); s += b; if ((i & 3) == 3 && i + 1 < n) s += ' '; }
    return s;
}

static void NameWalkProbe(const std::string& want) {
    static const uintptr_t base = reinterpret_cast<uintptr_t>(GetModuleHandleW(nullptr));
    auto** pools = reinterpret_cast<uint8_t**>(base + RVA_GNames);
    for (uint32_t chunk = 0; chunk < 8; ++chunk) {
        uint8_t* pool = pools[chunk];
        if (!pool) continue;
        MEMORY_BASIC_INFORMATION mbi{};
        if (!VirtualQuery(pool, &mbi, sizeof(mbi)) || mbi.State != MEM_COMMIT) { Log("BodyProbe: namewalk: pool " + std::to_string(chunk) + " not committed"); continue; }
        // the committed run of regions from the pool's start
        uint8_t* end = static_cast<uint8_t*>(mbi.BaseAddress) + mbi.RegionSize;
        for (int r = 0; r < 4096; ++r) {
            MEMORY_BASIC_INFORMATION m2{};
            if (!VirtualQuery(end, &m2, sizeof(m2)) || m2.State != MEM_COMMIT || (m2.Protect & (PAGE_NOACCESS | PAGE_GUARD))) break;
            end = static_cast<uint8_t*>(m2.BaseAddress) + m2.RegionSize;
        }
        uint8_t* e = pool;
        int walked = 0;
        const char* why = "entry limit";
        while (walked < 4000000) {
            if (e + 16 > end) { why = "end of committed memory"; break; }
            const uint32_t packed = *reinterpret_cast<const uint32_t*>(e);
            const uint32_t len = (packed >> 20) & 0x1FF;
            const uint32_t flags = (packed >> 29) & 0x7;
            if (len == 0) { why = "length 0"; break; }
            e += 13 + ((flags & 0x02) ? len * 2 : len);
            ++walked;
        }
        uint8_t* nextNonZero = nullptr;
        for (uint8_t* q = e; q < end && q < e + 0x100000; ++q) if (*q) { nextNonZero = q; break; }
        char hdr[200];
        snprintf(hdr, sizeof(hdr), "BodyProbe: namewalk: pool %u at %p, %llu bytes committed: walked %d entries, stopped at +0x%llx (%s)",
                 chunk, static_cast<void*>(pool), static_cast<unsigned long long>(end - pool), walked,
                 static_cast<unsigned long long>(e - pool), why);
        std::string line = hdr;
        if (e + 32 <= end) line += "; bytes there: " + HexBytes(e, 32);
        if (nextNonZero) {
            snprintf(hdr, sizeof(hdr), "; next non-zero byte at +0x%llx: ", static_cast<unsigned long long>(nextNonZero - pool));
            line += hdr;
            if (nextNonZero + 32 <= end) line += HexBytes(nextNonZero, 32);
        }
        Log(line);
        if (want.empty()) continue;
        int hits = 0;
        const size_t wl = want.size();
        for (uint8_t* q = pool; q + wl + 1 <= end && hits < 6; ++q) {
            if (memcmp(q, want.c_str(), wl + 1) != 0) continue;
            ++hits;
            std::string h;
            snprintf(hdr, sizeof(hdr), "BodyProbe: namewalk: '%s' in pool %u at +0x%llx (%s the walk's stop)", want.c_str(), chunk,
                     static_cast<unsigned long long>(q - pool), q < e ? "before" : "after");
            h = hdr;
            if (q - 16 >= pool) h += "; the 16 bytes before: " + HexBytes(q - 16, 16);
            if (q - 12 >= pool) {
                const uint32_t packed = *reinterpret_cast<const uint32_t*>(q - 12);
                snprintf(hdr, sizeof(hdr), "; as header at -12: length %u flags %u offset-field %u",
                         (packed >> 20) & 0x1FF, (packed >> 29) & 0x7, packed & 0xFFFFF);
                h += hdr;
            }
            Log(h);
        }
        if (hits == 0) Log("BodyProbe: namewalk: '" + want + "' not in pool " + std::to_string(chunk) + "'s committed memory");
    }
    if (!want.empty()) {
        FNameRaw fn{};
        Log(std::string("BodyProbe: namewalk: EngineBridge::FindName('") + want + "') " +
            (EngineBridge::Get().FindName(want.c_str(), fn) ? "finds it" : "misses it"));
    }
}

void BodyProbe::RunCommand(const std::string& line) {
    const size_t sp = line.find(' ');
    const std::string cmd = Lower(line.substr(0, sp));
    std::string arg = sp == std::string::npos ? "" : line.substr(sp + 1);
    const size_t a = arg.find_first_not_of(' ');
    arg = a == std::string::npos ? "" : arg.substr(a);
    Log("BodyProbe: command file: " + line);
    if (cmd == "scan") ScanArchetypes();
    else if (cmd == "load") LoadArchetype(arg);
    else if (cmd == "spawn") SpawnFromArchetype();
    else if (cmd == "spawncopy") SpawnShepardCopy();
    else if (cmd == "follow") ToggleFollow();
    else if (cmd == "possess") PossessBody();
    else if (cmd == "back") BackToShepard();
    else if (cmd == "destroy") DestroyBody();
    else if (cmd == "levels") ListStreamingLevels(arg);
    else if (cmd == "opnet") OpNet::Probe(arg);   // v0.18.94 (census #4): on|off|status|dump <filter>
    else if (cmd == "statenet") StateNet::Probe(arg);   // v0.21.23 (automation item 1): on|off|status|dump <filter>|diverge
    // v0.21.24 (automation item 3, me3-qa 3 Dec): recipe steps that end in one standard line (RecipeSteps.hpp)
    else if (cmd == "waitstate") RecipeSteps::Get().WaitState(arg);
    else if (cmd == "expect") RecipeSteps::Get().Expect(arg);
    else if (cmd == "netsim" || cmd == "fakeclient") NetManager::Get().ProbeNet(cmd, arg);   // v0.21.26 (automation item 6)
    else if (cmd == "stuck") StuckWatch::Probe(arg);   // v0.21.25 (automation item 2): status
    else if (cmd == "wheel") RecipeSteps::Get().Wheel(arg);   // v0.21.25: the game's own power wheel
    else if (cmd == "cover") RecipeSteps::Get().Cover(arg);   // v0.21.38: here|nearest|exit, the action key's own path
    else if (cmd == "goto" || cmd == "shoot") {   // goto <target|x,y,z|stop> [radius] [seconds]; shoot <target> [ms]
        std::istringstream gin(arg);
        std::string who;
        double a = 0, c = 0;
        gin >> who >> a >> c;
        if (cmd == "goto" && who == "stop") { RecipeSteps::Get().StopGoto("goto stop"); return; }
        if (cmd == "goto" && who == "follow") {   // v0.21.223: goto follow <target> [distance] [seconds]
            std::istringstream fin(arg);
            std::string word, whom;
            double dist = 0, secs = 0;
            fin >> word >> whom >> dist >> secs;
            int n = 0;
            UObject* t = FindActorArg(whom, &n);
            if (!t) { Log("GOTO FAILED follow " + whom + ": no such actor in this world (tag=<tag>, a full path, ActorName_N)"); return; }
            Log("BodyProbe: goto follow: " + std::to_string(n) + " match(es) for '" + whom + "'; following " + EngineBridge::Get().FullPath(t));
            RecipeSteps::Get().Follow(t, whom, static_cast<float>(dist), secs, &FindActorArg);
            return;
        }
        if (cmd == "goto") {   // v0.21.25: legs separated by ";", each a target or x,y,z
            std::vector<RecipeSteps::GoLeg> legs;
            for (size_t i = 0, j; i <= who.size(); i = j + 1) {
                j = who.find(';', i);
                if (j == std::string::npos) j = who.size();
                const std::string part = who.substr(i, j - i);
                if (part.empty()) continue;
                RecipeSteps::GoLeg leg;
                leg.label = part;
                float x = 0, y = 0, z = 0;
                if (sscanf(part.c_str(), "%f,%f,%f", &x, &y, &z) == 3) leg.point = FVector(x, y, z);
                else {
                    int legMatches = 0;
                    leg.target = part == "nearest" ? RecipeSteps::NearestHostEnemy() : FindActorArg(part, &legMatches);
                    if (!leg.target) { Log("GOTO FAILED " + part + ": no such actor in this world (tag=<tag>, a full path, ActorName_N, nearest, x,y,z)"); return; }
                    if (legMatches > 1) Log("BodyProbe: goto: " + std::to_string(legMatches) + " actors match '" + part + "'; using " + EngineBridge::Get().FullPath(leg.target));
                }
                legs.push_back(leg);
            }
            RecipeSteps::Get().Goto(legs, static_cast<float>(a), c);
            return;
        }
        int matches = 0;
        UObject* t = nullptr;
        if (who == "clear") {   // v0.21.127 (003514): the nearest host enemy in clear sight of the camera
            int tried = 0;
            t = RecipeSteps::ClearHostEnemy(&tried);
            Log("BodyProbe: " + cmd + " clear: " + (t ? EngineBridge::Get().NameWithNumber(t) + " (the " + std::to_string(tried) + "th nearest host enemy)"
                                               : "no host enemy in clear sight (" + std::to_string(tried) + " tried)"));
        } else t = who == "nearest" ? RecipeSteps::NearestHostEnemy() : FindActorArg(who, &matches);
        if (!t) { Log(std::string(cmd == "goto" ? "GOTO FAILED " : "SHOOT FAILED ") + who + (who == "clear" ? ": no host enemy in clear sight" : ": no such actor in this world (tag=<tag>, a full path, ActorName_N, nearest, clear)")); return; }
        if (matches > 1) Log("BodyProbe: " + cmd + ": " + std::to_string(matches) + " actors match '" + who + "'; using " + EngineBridge::Get().FullPath(t));
        RecipeSteps::Get().Shoot(t, who, a);
    }
    else if (cmd == "stream") StreamLevelIn(arg);
    else if (cmd == "adopt") AdoptHenchmanPawn();
    else if (cmd == "levelactors") ListLevelActors(arg);
    else if (cmd == "adopttag") AdoptActorByTag(arg);
    else if (cmd == "spawntag") SpawnCopyOfTagged(arg);
    else if (cmd == "bring") BringBody();
    else if (cmd == "describe") DescribeBody();
    else if (cmd == "anims") DumpAnims(arg);
    else if (cmd == "playanim") PlayAnim(arg);
    else if (cmd == "stopanim") StopAnim();
    else if (cmd == "walkanim") SetWalkAnims(arg);
    else if (cmd == "followoffset") SetFollowOffset(arg);
    else if (cmd == "unstream") UnstreamLevel(arg);
    else if (cmd == "hidelevel") HideLevel(arg);
    else if (cmd == "animtree") DumpAnimTree();
    else if (cmd == "findanims") FindAnims(arg);
    else if (cmd == "useanimset") UseAnimSet(arg);
    else if (cmd == "seqplay") SeqPlay(arg);
    else if (cmd == "makebody") MakeBody(arg);
    else if (cmd == "dumppawns") EngineBridge::Get().DumpPawnsToLog();
    else if (cmd == "status") Log("BodyProbe: status: " + Status());
    else if (cmd == "open") {                   // stage 3 repro: what a following client does (single player)
        if (NetManager::Get().IsActive() || arg.empty()) { Log("BodyProbe: open refused (session active or no map)"); return; }
        std::wstring w(arg.begin(), arg.end());
        EngineBridge::Get().ExecuteConsoleCommand(L"open " + w);
    }
    else if (cmd == "host") {                   // "[port] [password]" (v0.11.1: password for the two-PC watcher)
        std::istringstream in(arg);
        int port = 7777;
        std::string password;
        if (!(in >> port) || port < 1024 || port > 65535) port = 7777;
        in >> password;
        Log(std::string("BodyProbe: host on UDP ") + std::to_string(port) + " -> " +
            (NetManager::Get().StartHost(static_cast<uint16_t>(port), password) ? "started" : "FAILED"));
    }
    else if (cmd == "join") {                   // v0.11.1 two-PC watcher: "[ip] [port] [password]" (defaults to 127.0.0.1)
        std::istringstream in(arg);
        std::string ip, password;
        int port = 7777;
        in >> ip;
        if (!(in >> port) || port < 1024 || port > 65535) port = 7777;
        in >> password;
        if (ip.empty()) ip = "127.0.0.1";
        if (NetManager::Get().IsActive() && !NetManager::Get().IsSimulated()) {
            Log("BodyProbe: join refused: a session is already active (send leave first)"); return;
        }
        Log("BodyProbe: join " + ip + ":" + std::to_string(port) + " as '" + NetManager::Get().LocalName() + "' -> " +
            (NetManager::Get().Connect(ip, static_cast<uint16_t>(port), password, NetManager::Get().LocalName()) ? "connecting" : "FAILED"));
    }
    else if (cmd == "stophost" || cmd == "leave") { NetManager::Get().Disconnect(); Log("BodyProbe: " + cmd + " done"); }
    else if (cmd == "claim") {                  // v0.11.1 two-PC watcher: "<garrus|liara|james|edi|javik|ashley|kaidan|tali|anderson|any|none>"
        const std::string want = Lower(arg);
        SquadmateID pick = SquadmateID::None;
        bool found = want == "none" || want == "release";
        if (want == "any") {                    // the first unclaimed squadmate whose pawn is in this world
            SquadManager& sm = SquadManager::Get();
            for (int i = 1; i <= kSquadmateCount && !found; ++i) {
                const SquadmateID id = static_cast<SquadmateID>(i);
                bool taken = false;
                for (uint8_t slot = 0; slot < kMaxPlayers; ++slot) taken = taken || sm.ClaimOf(slot) == id;
                if (!taken && sm.FindCompanion(id)) { pick = id; found = true; }
            }
            if (!found) { Log("BodyProbe: claim any: no unclaimed squadmate pawn in this world"); return; }
            const SquadmateInfo* info = GetSquadmateInfo(pick);
            Log(std::string("BodyProbe: claim any -> ") + (info && info->name ? info->name : "?"));
        }
        for (int i = 1; i <= kSquadmateCount && !found; ++i) {
            const SquadmateInfo* info = GetSquadmateInfo(static_cast<SquadmateID>(i));
            if (!info || !info->name) continue;
            std::string first = Lower(info->name);
            first = first.substr(0, first.find(' '));
            if (first == want) { pick = static_cast<SquadmateID>(i); found = true; }
        }
        if (!found) { Log("BodyProbe: claim <first name>|none (e.g. garrus, james)"); return; }
        if (!NetManager::Get().IsClient()) { Log("BodyProbe: claim refused: only a client claims squadmates"); return; }
        SquadManager::Get().RequestClaim(pick);
        Log("BodyProbe: claim " + want + " requested");
        // v0.18.26 (WORKLIST_0540 R1): a sim client has no host to accept, so it plays the host's answer itself:
        // the claim response and a roster with the claim (the same as `inject roster inmission=1 claim<slot>=<name>`).
        NetManager& net = NetManager::Get();
        if (net.IsSimulated()) {
            const unsigned me = net.MySlot();
            const bool inMission = pick != SquadmateID::None && SquadManager::Get().FindCompanion(pick);
            // v0.18.28 (A3): the roster first, so the claim's answer already knows the host is in a mission ("Taking control...")
            const std::string lines[] = {
                "roster inmission=" + std::string(inMission ? "1" : "0") + " name0=Host name" + std::to_string(me) + "=Me claim" +
                    std::to_string(me) + "=" + std::to_string(static_cast<int>(pick)),
                "claimresult slot=" + std::to_string(me) + " ok=1 squad=" + std::to_string(static_cast<int>(pick)),
            };
            for (const std::string& line : lines) {
                InjectSpec spec;
                std::string why;
                if (!BuildInjectPacket(line, spec, why) || !net.InjectPacket(spec.fromSlot, spec.bytes, why))
                    Log("BodyProbe: claim: the simulated host's answer failed (" + line + "): " + why);
            }
            Log(std::string("BodyProbe: claim: sim client, accepted as the host would") +
                (inMission ? " (in a mission: control follows within ~2 s)" : " (no pawn for it here: not in a mission)"));
        }
    }
    else if (cmd == "keybinds") LootSync::Get().ProbeKeyBinds(arg);   // v0.11.1: "[filter|all]" the game's live key bindings
    else if (cmd == "netstatus") {              // v0.11.1: one line the watcher can wait for
        NetManager& net = NetManager::Get();
        const NetRole role = net.Role();
        std::string line = std::string("BodyProbe: netstatus role=") +
            (role == NetRole::Host ? "host" : role == NetRole::Client ? "client" : "none") +
            (net.IsSimulated() ? " (simulated)" : "") +
            " slot=" + std::to_string(net.MySlot()) +
            " handshaken=" + (net.IsHandshaken() ? "1" : "0") +
            " clients=" + std::to_string(net.ConnectedClientCount()) +
            " rtt=" + std::to_string(net.RoundTripMs()) + "ms" +
            " name='" + net.LocalName() + "'" +
            " map='" + EngineBridge::Get().MapName() + "'";
        // v0.12.0: how each peer is connected ("IP" / "Steam, relay 35 ms"), and what the host listens on.
        if (role == NetRole::Client) line += " via='" + net.SlotTransport(kSlotHost) + "'";
        if (role == NetRole::Host) {
            line += std::string(" listen=") + (net.HostingOnIp() ? "ip" : "") + (net.HostingOnIp() && net.HostingOnSteam() ? "+" : "") +
                    (net.HostingOnSteam() ? "steam" : "");
            for (uint8_t s = 1; s < kMaxPlayers; ++s)
                if (net.IsSlotReady(s)) line += " p" + std::to_string(s + 1) + "='" + net.SlotTransport(s) + "'";
        }
        Log(line);
    }
    // v0.6.0 single-PC harness: a simulated session plus synthetic packets (no second PC).
    else if (cmd == "sim") {                    // "host [n]" | "client [slot]" | "off"
        std::istringstream in(arg);
        std::string mode;
        int n = 1;
        in >> mode >> n;
        mode = Lower(mode);
        std::string why;
        if (mode == "off") NetManager::Get().StopSimulation("probe");
        else if (mode == "host" || mode == "client") {
            const NetRole role = mode == "host" ? NetRole::Host : NetRole::Client;
            if (!NetManager::Get().StartSimulation(role, static_cast<uint8_t>(n), why)) Log("BodyProbe: sim refused: " + why);
        } else Log("BodyProbe: sim host [clients] | sim client [slot] | sim off");
    }
    else if (cmd == "chat") CoopHud::Get().SendChat(arg);   // v0.6.0: send as if typed (session or sim)
    else if (cmd == "ping") CoopHud::Get().Ping("probe");   // v0.6.0: ping what we aim at
    else if (cmd == "bundle") LogBundle::Get().Request();   // v0.6.0: write a log bundle zip
    else if (cmd == "shotwatch") PuppetFx::Get().ToggleShotWatch();   // v0.7.0: log our own shots
    else if (cmd == "firefx") PuppetFx::Get().ProbeFire(arg);         // v0.7.0: "<tag> [shots]" replay shots on a pawn
    else if (cmd == "aimpose") PuppetFx::Get().ProbeAimPose(arg);     // v0.7.0: "<tag> <0|1>"
    else if (cmd == "aimoffset") PuppetFx::Get().ProbeAimOffset(arg); // v0.7.0: "<tag> <x> <y>"
    else if (cmd == "aimscale") PuppetFx::Get().ProbeAimScale(arg);   // v0.7.0: "<degrees>"
    else if (cmd == "lookat") PuppetFx::Get().ProbeLookAt(arg);       // v0.10.0 item 6.6: "<tag> [still|restore]"
    else if (cmd == "coverinfo") PuppetFx::Get().ProbeCoverInfo(arg); // v0.10.2: "<tag> [seconds]" cover state + cover anim nodes
    else if (cmd == "reloadfx") PuppetFx::Get().ProbeReload(arg);     // v0.7.0: "<tag>"
    else if (cmd == "copyguard") PuppetFx::Get().ProbeCopyGuard(arg); // v0.21.217: "on|off"
    else if (cmd == "copyjam") PuppetFx::Get().ProbeCopyJam(arg);     // v0.21.215: "<tag> [raw]" (raw hangs the game on purpose)
    else if (cmd == "caminfo") ClientCamera::Get().ProbeInfo();       // v0.7.0: camera mode, hook/arm values, distance
    else if (cmd == "camset") ClientCamera::Get().ProbeSet(arg);      // v0.7.0: "<hookScale> <armScale> [hx hy hz [ax ay az]]", copy, restore
    else if (cmd == "camtrace") ClientCamera::Get().ProbeTrace(arg);  // v0.7.0: "[seconds]" per-frame yaw/dt
    else if (cmd == "perfwatch") ClientCamera::Get().ProbePerf(arg);  // v0.7.0: "[seconds]" frame time + mod tick cost
    else if (cmd == "bodies") WalkBodies::Get().ProbeStatus();        // v0.7.0: walkaround body state per player
    else if (cmd == "bodyfeed") WalkBodies::Get().ProbeFeed(arg);     // v0.7.0: "<slot> [right back]" or off (simulated session)
    else if (cmd == "bodytune") WalkBodies::Get().ProbeTune(arg);     // v0.7.0: deck= far= z= zs=
    else if (cmd == "shepcopy") WalkBodies::Get().ProbeShepardCopy(); // v0.7.0: toggle a Shepard copy in front of us
    else if (cmd == "copywatch") CombatSync::Get().ProbeCopyWatch(arg);   // v0.21.275 (F2-14)
    else if (cmd == "enemyids") CombatSync::Get().ToggleIdLog();      // v0.7.0: log enemy id keys (factory|class|point#n or path)
    else if (cmd == "intro") MissionIntro::Get().ProbeIntro(arg);              // v0.21.79 (B.7): status | startwithout [force]
    else if (cmd == "teamselect") MissionIntro::Get().ProbeTeamSelect(arg);   // v0.7.0 item 22: describe, "pick <squad1> [squad2]", "holdtest"
    else if (cmd == "coopcareer") {             // "<career> <file>": copy a save into Coop_<career> and load it from there (item 14)
        const size_t s2 = arg.find(' ');
        if (s2 == std::string::npos || NetManager::Get().IsActive()) { Log("BodyProbe: coopcareer <career> <file> (single player only)"); return; }
        const std::string career = arg.substr(0, s2), file = arg.substr(s2 + 1), coop = "Coop_" + career;
        if (!IsSafePathComponent(career) || !IsSafePathComponent(coop) || !IsSafeSaveFileName(file)) { Log("BodyProbe: coopcareer: unsafe name"); return; }
        const std::wstring root = SaveSync::SaveRoot();
        const std::wstring src = root + L"\\" + std::wstring(career.begin(), career.end()) + L"\\" + std::wstring(file.begin(), file.end());
        const std::wstring dir = root + L"\\" + std::wstring(coop.begin(), coop.end());
        CreateDirectoryW(dir.c_str(), nullptr);
        const std::wstring dst = dir + L"\\" + std::wstring(file.begin(), file.end());
        if (!CopyFileW(src.c_str(), dst.c_str(), FALSE)) { Log("BodyProbe: coopcareer: copy failed (error " + std::to_string(GetLastError()) + ")"); return; }
        Log("BodyProbe: coopcareer: copied to " + coop + "/" + file + "; loading it from there (then check the Load Game career list)");
        EngineBridge::Get().LoadSaveFile(coop, file);
    }
    else if (cmd == "hidewheel") {              // toggle: hide our own reply wheel (single player check of item 5)
        WorldSync::Get().SetProbeHideWheel(!WorldSync::Get().ProbeHideWheel());
        Log(std::string("BodyProbe: hide reply wheel ") + (WorldSync::Get().ProbeHideWheel() ? "on" : "off") +
            " (talk to someone; the wheel should not appear)");
    }
    else if (cmd == "difficulty") {             // "[0-4]": log the current difficulty, optionally set it (runtime)
        EngineBridge& eb = EngineBridge::Get();
        const int cur = eb.GetDifficulty();
        Log(std::string("BodyProbe: difficulty is ") + EngineBridge::DifficultyName(cur) + " (" + std::to_string(cur) + ")");
        if (!arg.empty()) {
            const int want = std::atoi(arg.c_str());
            const bool ok = eb.SetDifficulty(want);
            Log(std::string("BodyProbe: difficulty -> ") + EngineBridge::DifficultyName(want) + (ok ? "" : " FAILED") +
                ", now " + EngineBridge::DifficultyName(eb.GetDifficulty()));
        }
    }
    else if (cmd == "matineevars") {            // v0.18.1 (Y4): "<path part>": a matinee's groups and what its variable links hold
        EngineBridge& eb = EngineBridge::Get();
        const std::string filter = Lower(arg);
        UClass* cls = eb.FindClass("SeqAct_Interp");
        TArray<UObject*>* objs = eb.GObjects();
        int shown = 0;
        for (int32_t i = 0; cls && objs && objs->Data && i < objs->Count && shown < 6; ++i) {
            UObject* o = objs->Data[i];
            if (!o || !eb.IsA(o, cls) || eb.IsPendingKill(o) || strncmp(eb.Name(o), "Default__", 9) == 0) continue;
            const std::string path = eb.FullPath(o, 12);
            if (!filter.empty() && Lower(path).find(filter) == std::string::npos) continue;
            ++shown;
            std::string groups;
            UObject* data = CutsceneWatch::InterpDataOf(o);
            if (data) {
                auto& gs = Field<TArray<UObject*>>(data, InterpData_InterpGroups);
                for (int g = 0; gs.Data && g < std::min(gs.Count, 32); ++g)
                    if (gs.Data[g]) groups += (groups.empty() ? "" : ", ") + eb.FNameToString(Field<FNameRaw>(gs.Data[g], InterpGroup_GroupName)) +
                                              (eb.IsA(gs.Data[g], "InterpGroupDirector") ? " (director)" : "");
            }
            std::string links;
            auto& ls = Field<TArray<uint8_t>>(o, SeqOp_VariableLinks);
            for (int l = 0; ls.Data && l < std::min(ls.Count, 24); ++l) {
                uint8_t* link = ls.Data + static_cast<size_t>(l) * SeqVarLink_Stride;
                links += "\n    link '" + EngineBridge::FStringToUtf8(Field<FStringRaw>(link, SeqVarLink_LinkDesc)) + "':";
                auto& vars = Field<TArray<UObject*>>(link, SeqVarLink_LinkedVariables);
                if (!vars.Data || vars.Count <= 0) links += " (nothing linked)";
                for (int v = 0; vars.Data && v < std::min(vars.Count, 6); ++v) {
                    UObject* var = vars.Data[v];
                    if (!var) { links += " None"; continue; }
                    links += std::string(" ") + eb.Name(eb.ClassOf(var));
                    if (eb.IsA(var, "SeqVar_Object")) {
                        UObject* val = Field<UObject*>(var, SeqVarObject_ObjValue);
                        links += "=" + (val ? eb.NameWithNumber(val) : std::string("EMPTY"));
                    }
                }
            }
            Log("BodyProbe: matineevars " + path + " (count " + std::to_string(Field<int32_t>(o, SeqOp_ActivateCount)) + ", " +
                (data ? "groups: " + groups : std::string("no InterpData")) + ")" + links);
        }
        if (!shown) Log("BodyProbe: matineevars: no SeqAct_Interp matching '" + filter + "'");
    }
    else if (cmd == "forceop") {                // v0.18.0 (X5): "[toggle|matinee|check]": start a Kismet op here (sim host: is it sent?)
        EngineBridge& eb = EngineBridge::Get();
        static UObject* s_forced = nullptr;
        static int32_t s_forcedCount = 0;
        if (Lower(arg) == "check") {
            if (!s_forced || !eb.IsLiveObject(s_forced)) { Log("BodyProbe: forceop check: nothing forced (or it is gone)"); return; }
            const int32_t now = Field<int32_t>(s_forced, SeqOp_ActivateCount);
            Log("BodyProbe: forceop check: " + eb.FullPath(s_forced, 12) + " ActivateCount " + std::to_string(s_forcedCount) + " -> " +
                std::to_string(now) + (now > s_forcedCount ? " (it ran)" : " (it did NOT run)"));
            return;
        }
        const bool matinee = Lower(arg) == "matinee";
        UClass* cls = eb.FindClass(matinee ? "SeqAct_Interp" : "SeqAct_Toggle");
        UClass* cls2 = matinee ? nullptr : eb.FindClass("SeqAct_ToggleHidden");
        TArray<UObject*>* objs = eb.GObjects();
        UObject* pick = nullptr;
        for (int32_t i = 0; cls && objs && objs->Data && i < objs->Count; ++i) {
            UObject* o = objs->Data[i];
            if (!o || !(eb.IsA(o, cls) || (cls2 && eb.IsA(o, cls2))) || eb.IsPendingKill(o) || strncmp(eb.Name(o), "Default__", 9) == 0) continue;
            if (Lower(eb.FullPath(o, 12)).rfind("biog_uiworld", 0) == 0) continue;   // the UI's own world: its Kismet may not run
            if (matinee) {
                if (Field<uint32_t>(o, Interp_Flags) & Interp_bIsPlaying) continue;
                UObject* data = CutsceneWatch::InterpDataOf(o);
                if (!data) continue;
                auto& groups = Field<TArray<UObject*>>(data, InterpData_InterpGroups);
                bool director = false;
                for (int g = 0; groups.Data && g < std::min(groups.Count, 64) && !director; ++g)
                    director = groups.Data[g] && eb.IsA(groups.Data[g], "InterpGroupDirector");
                if (director) continue;   // never a cutscene
            }
            pick = o;
            if (Field<int32_t>(o, SeqOp_ActivateCount) == 0) break;
        }
        if (!pick) { Log(std::string("BodyProbe: forceop: no ") + (matinee ? "plain matinee" : "SeqAct_Toggle") + " here"); return; }
        int input = 0;
        auto& ins = Field<TArray<uint8_t>>(pick, SeqOp_InputLinks);
        for (int i = 0; !matinee && ins.Data && i < std::min(ins.Count, 8); ++i)
            if (EngineBridge::FStringToUtf8(Field<FStringRaw>(ins.Data + static_cast<size_t>(i) * SeqInputLink_Stride, 0)) == "Toggle") input = i;
        s_forced = pick;
        s_forcedCount = Field<int32_t>(pick, SeqOp_ActivateCount);
        Parms::ForceActivateInput f{ input };
        const bool ok = eb.Call(pick, "ForceActivateInput", "SequenceOp", &f);
        Log("BodyProbe: forceop " + eb.FullPath(pick, 12) + " on input " + std::to_string(input) + " (count " +
            std::to_string(Field<int32_t>(pick, SeqOp_ActivateCount)) + "): " + (ok ? "called" : "FAILED"));
    }
    else if (cmd == "autoinject") {             // v0.17.0: "enemyfire|enemyreact|fracture|opstart": picks a target here, then `inject`s it
        EngineBridge& eb = EngineBridge::Get();
        APawn* me = eb.PlayerPawn();
        if (!me) { Log("BodyProbe: autoinject: no player pawn"); return; }
        const FVector at = eb.Location(me);
        std::string line;
        char num[160];
        if (Lower(arg) == "enemyfire" || Lower(arg) == "enemyreact") {
            const bool react = Lower(arg) == "enemyreact";   // v0.18.6 (U5): the nearest enemy and one of its damage reactions
            APawn* best = nullptr;
            float bd = 1e12f;
            for (APawn* p : eb.CollectPawns()) {
                if (p == me || !eb.IsA(p, "SFXPawn") || eb.IsA(p, "SFXPawn_Player") || eb.IsA(p, "SFXPawn_Henchman") || eb.IsDead(p)) continue;
                if (!react && SquadManager::Get().IsPuppet(p)) continue;
                const float d = (eb.Location(p) - at).Size();
                if (d < bd) { bd = d; best = p; }
            }
            if (!best) { Log("BodyProbe: autoinject " + arg + ": no enemy here"); return; }
            if (react) {
                UClass* base = eb.FindClass("SFXCustomAction_DamageReaction");
                auto& classes = Field<TArray<UClass*>>(best, BioPawn_CustomActionClasses);
                int action = -1;
                for (int i = 1; base && classes.Data && i < std::min(classes.Count, 256) && action < 0; ++i) {
                    const UClass* c = classes.Data[i];
                    for (int depth = 0; eb.IsLiveClass(c) && depth < 64; ++depth, c = Field<UClass*>(c, Field_SuperField))
                        if (c == base) { action = i; break; }
                }
                if (action < 0) { Log("BodyProbe: autoinject enemyreact: " + eb.NameWithNumber(best) + " has no damage reaction"); return; }
                snprintf(num, sizeof(num), "enemyreact id=%u action=%d", CombatSync::Get().NetIdOf(best), action);
                Log("BodyProbe: autoinject: " + eb.NameWithNumber(best) + " reacts with custom action " + std::to_string(action) + " (" +
                    eb.Name(classes.Data[action]) + ")");
            } else {
                snprintf(num, sizeof(num), "enemyfire id=%u shots=6 x=%.0f y=%.0f z=%.0f", CombatSync::Get().NetIdOf(best), at.X, at.Y, at.Z + 60.0f);
                Log("BodyProbe: autoinject: " + eb.NameWithNumber(best) + " (" + std::to_string(static_cast<int>(bd)) + " units away) fires at us");
            }
            line = num;
        } else if (Lower(arg) == "fracture" || Lower(arg) == "opstart") {
            const bool frac = Lower(arg) == "fracture";
            UClass* cls = eb.FindClass(frac ? "FracturedStaticMeshActor" : "SeqAct_Interp");
            TArray<UObject*>* objs = eb.GObjects();
            UObject* best = nullptr;
            float bd = 1e12f;
            for (int32_t i = 0; cls && objs && i < objs->Count; ++i) {
                UObject* o = objs->Data[i];
                if (!o || !eb.IsA(o, cls) || eb.IsPendingKill(o) || strncmp(eb.Name(o), "Default__", 9) == 0) continue;
                if (frac) {
                    if (Field<UObject*>(o, Actor_WorldInfo) != eb.WorldInfo() || eb.IsA(o, "FracturedStaticMeshPart")) continue;   // not a broken-off part
                    const float d = (eb.Location(o) - at).Size();
                    if (d < bd) { bd = d; best = o; }
                } else {
                    if (Field<uint32_t>(o, Interp_Flags) & Interp_bIsPlaying) continue;
                    UObject* data = CutsceneWatch::InterpDataOf(o);
                    if (!data) continue;
                    auto& groups = Field<TArray<UObject*>>(data, InterpData_InterpGroups);
                    bool director = false;
                    for (int g = 0; groups.Data && g < std::min(groups.Count, 64) && !director; ++g)
                        director = groups.Data[g] && eb.IsA(groups.Data[g], "InterpGroupDirector");
                    if (!director) continue;   // a cutscene (played before or not)
                    best = o;
                    if (Field<int32_t>(o, SeqOp_ActivateCount) == 0) break;   // prefer one not played yet
                }
            }
            if (!best) { Log(std::string("BodyProbe: autoinject ") + arg + ": nothing suitable here"); return; }
            if (frac) {
                const FVector l = eb.Location(best);
                snprintf(num, sizeof(num), " x=%.0f y=%.0f z=%.0f mz=500", l.X, l.Y, l.Z);
                line = "fracture path=" + eb.FullPath(best, 12) + num;
            } else {
                line = "opstart kind=1 path=" + eb.FullPath(best, 12);
            }
        } else if (Lower(arg) == "armor") {
            // v0.18.1 (Y1, sim host): the nearest armor node, as a client's pickup request (kind 4).
            UClass* cls = eb.FindClass("SFXArmorNode");
            TArray<UObject*>* objs = eb.GObjects();
            UObject* best = nullptr;
            float bd = 1e12f;
            for (int32_t i = 0; cls && objs && i < objs->Count; ++i) {
                UObject* o = objs->Data[i];
                if (!o || !eb.IsA(o, cls) || eb.IsPendingKill(o) || Field<UObject*>(o, Actor_WorldInfo) != eb.WorldInfo()) continue;
                const float d = (eb.Location(static_cast<AActor*>(o)) - at).Size();
                if (d < bd) { bd = d; best = o; }
            }
            if (!best) { Log("BodyProbe: autoinject armor: no SFXArmorNode here"); return; }
            const FVector l = eb.Location(static_cast<AActor*>(best));
            snprintf(num, sizeof(num), "pickup kind=4 hash=%u x=%.0f y=%.0f z=%.0f", Fnv1a32(eb.FullPath(best).c_str()), l.X, l.Y, l.Z);
            line = num;
            Log("BodyProbe: autoinject: " + eb.NameWithNumber(best) + " (" + std::to_string(static_cast<int>(bd)) + " units away)");
        } else if (Lower(arg).rfind("opbind", 0) == 0) {
            // v0.18.1: "opbind [filter]": with no empty group variable anywhere, a filled one in a cutscene whose path contains
            // the filter is cleared first (as on a client whose trigger chain never filled it) and bound to its old actor.
            const std::string filter = Lower(arg.size() > 7 ? arg.substr(7) : std::string());
            // v0.18.0 (X4b): a cutscene with an empty object variable on a group link; bind it to the nearest pawn, start it.
            UClass* cls = eb.FindClass("SeqAct_Interp");
            UClass* objVar = eb.FindClass("SeqVar_Object");
            TArray<UObject*>* objs = eb.GObjects();
            UObject* op = nullptr;
            std::string group;
            UObject* clearedFrom = nullptr;      // v0.18.1
            for (int pass = 0; pass < 2 && !op; ++pass)
            for (int32_t i = 0; cls && objVar && objs && i < objs->Count && !op; ++i) {
                UObject* o = objs->Data[i];
                if (!o || !eb.IsA(o, cls) || eb.IsPendingKill(o) || strncmp(eb.Name(o), "Default__", 9) == 0) continue;
                if (Field<uint32_t>(o, Interp_Flags) & Interp_bIsPlaying) continue;
                UObject* data = CutsceneWatch::InterpDataOf(o);
                if (!data) continue;
                auto& groups = Field<TArray<UObject*>>(data, InterpData_InterpGroups);
                std::vector<std::string> names;
                bool director = false;
                for (int g = 0; groups.Data && g < std::min(groups.Count, 64); ++g) {
                    if (!groups.Data[g]) continue;
                    if (eb.IsA(groups.Data[g], "InterpGroupDirector")) director = true;
                    else names.push_back(eb.FNameToString(Field<FNameRaw>(groups.Data[g], InterpGroup_GroupName)));
                }
                if (!director) continue;
                if (pass == 1 && filter.empty()) continue;
                if (!filter.empty() && Lower(eb.FullPath(o, 12)).find(filter) == std::string::npos) continue;
                auto& links = Field<TArray<uint8_t>>(o, SeqOp_VariableLinks);
                for (int l = 0; links.Data && l < std::min(links.Count, 24) && !op; ++l) {
                    uint8_t* link = links.Data + static_cast<size_t>(l) * SeqVarLink_Stride;
                    const std::string desc = EngineBridge::FStringToUtf8(Field<FStringRaw>(link, SeqVarLink_LinkDesc));
                    if (std::find(names.begin(), names.end(), desc) == names.end()) continue;
                    auto& vars = Field<TArray<UObject*>>(link, SeqVarLink_LinkedVariables);
                    for (int v = 0; vars.Data && v < std::min(vars.Count, 8); ++v) {
                        UObject* var = vars.Data[v];
                        if (!var || !eb.IsA(var, objVar) || eb.IsA(var, "SeqVar_Player")) continue;
                        UObject*& val = Field<UObject*>(var, SeqVarObject_ObjValue);
                        if (!val || eb.IsPendingKill(val)) { op = o; group = desc; break; }
                        if (pass == 1 && eb.IsA(val, "Actor")) { clearedFrom = val; val = nullptr; op = o; group = desc; break; }
                    }
                }
            }
            AActor* actor = static_cast<AActor*>(clearedFrom);
            float bd = 1e12f;
            for (APawn* p : eb.CollectPawns()) {
                if (actor) break;
                if (p == me) continue;
                const float d = (eb.Location(p) - at).Size();
                if (d < bd) { bd = d; actor = p; }
            }
            if (clearedFrom) Log("BodyProbe: autoinject opbind: cleared group '" + group + "' of " + eb.FullPath(op, 12) + " (was " + eb.NameWithNumber(clearedFrom) + ")");
            if (!op || !actor) { Log(std::string("BodyProbe: autoinject opbind: ") + (!op ? "no cutscene with an empty group variable here" + (filter.empty() ? std::string(" (add a filter to clear one: autoinject opbind <path part>)") : ", and none matching '" + filter + "' with a filled one") : "no other pawn here")); return; }
            const FVector l = eb.Location(actor);
            snprintf(num, sizeof(num), " x=%.0f y=%.0f z=%.0f", l.X, l.Y, l.Z);
            const std::string path = eb.FullPath(op, 12);
            const std::string bind = "opbind op=" + path + " group=" + group + " actor=" + eb.FullPath(actor, 12) + " class=" + eb.Name(eb.ClassOf(actor)) + num;
            Log("BodyProbe: autoinject -> inject " + bind);
            InjectSpec b;
            std::string bwhy;
            if (!BuildInjectPacket(bind, b, bwhy) || !NetManager::Get().InjectPacket(b.fromSlot, b.bytes, bwhy)) { Log("BodyProbe: autoinject refused: " + bwhy); return; }
            line = "opstart kind=1 path=" + path;
        } else { Log("BodyProbe: autoinject enemyfire|fracture|opstart|opbind"); return; }
        Log("BodyProbe: autoinject -> inject " + line);
        InjectSpec spec;
        std::string why;
        if (!BuildInjectPacket(line, spec, why) || !NetManager::Get().InjectPacket(spec.fromSlot, spec.bytes, why)) Log("BodyProbe: autoinject refused: " + why);
    }
    else if (cmd == "inject") {                 // see PacketInject.hpp
        if (arg.empty() || Lower(arg) == "help") { Log(std::string("BodyProbe: inject usage:\n") + InjectHelp()); return; }
        InjectSpec spec;
        for (const DlcInfo& d : InstalledDlc()) spec.selfDlc.emplace_back(d.name, d.tocCrc);
        if (APawn* me = EngineBridge::Get().PlayerPawn()) {
            const FVector l = EngineBridge::Get().Location(me);
            spec.haveSelfPos = true;
            spec.selfPos[0] = l.X; spec.selfPos[1] = l.Y; spec.selfPos[2] = l.Z;
            spec.selfYaw = EngineBridge::Get().Rotation(me).Yaw;
        }
        std::string why;
        if (!BuildInjectPacket(arg, spec, why)) { Log("BodyProbe: inject refused: " + why); return; }
        if (!NetManager::Get().InjectPacket(spec.fromSlot, spec.bytes, why)) Log("BodyProbe: inject refused: " + why);
    }
    // v0.4.4 single-PC checks for save/load automation, Kismet mirroring and weapons.
    else if (cmd == "loot") LootSync::Get().ProbeList();              // v0.8.0 item 26: pickups in this world
    else if (cmd == "ammo") LootSync::Get().ProbeAmmo();              // v0.13.0 (stage 9 §7, J8b)
    else if (cmd == "matineewatch") {                                     // v0.15.0 (problem 3): "[on|off]"
        if (arg == "on") CutsceneWatch::Get().SetForced(true);
        else if (arg == "off") CutsceneWatch::Get().SetForced(false);
        // v0.18.108 (ME3 QA 001045, V105-1): "nativestop": every playing matinee stopped by the native SeqAct_Interp.Stop(),
        // the path SaveSync takes when a Stop input doesn't act (a hidden level); then the list again
        else if (arg == "nativestop") { const int n = CutsceneWatch::Get().StopAllPlaying(true); Log("BodyProbe: matineewatch nativestop: " + std::to_string(n) + " stopped"); CutsceneWatch::Get().ProbeList(); }
        else CutsceneWatch::Get().ProbeList();
    }
    else if (cmd == "enemycensus") EnemyCensus::Get().ProbeCensus();   // v0.15.0 (3-player session fix 2)
    else if (cmd == "enemytrace") EnemyCensus::Get().ProbeTrace(arg); // v0.15.0: "<spawner path>"
    else if (cmd == "pets") PowerPets::Get().ProbeList();              // v0.18.27: every drone/turret/decoy here
    else if (cmd == "petcopy") {                                         // v0.18.27: "<castertag> <class>": a copy for 20 s
        std::istringstream in(arg);
        std::string tag, cls;
        in >> tag >> cls;
        // v0.18.28 (WORKLIST_2026-10-27 A5): "shepard" is Shepard (the host's on a client), as "player" is
        const bool shep = Lower(tag) == "shepard" || tag == "player";
        APawn* caster = tag == "me" && SquadManager::Get().PossessedPawn() ? SquadManager::Get().PossessedPawn()
                      : shep ? SquadManager::Get().PawnForSlot(0) : FindPawnByTag(tag);
        if (!caster && !tag.empty() && !shep) caster = FindPawnByTag("hench_" + tag);
        if (!caster && (tag == "me" || shep)) caster = EngineBridge::Get().PlayerPawn();
        PowerPets::Get().ProbeCopy(caster, cls.empty() ? "SFXPawn_CombatDrone" : cls);
    }
    else if (cmd == "storeinfo") StoreSync::Get().ProbeStores(arg);  // v0.14.0 (stage 9 F1): "[store data path]"
    else if (cmd == "storebuy") StoreSync::Get().ProbeBuy(arg);      // v0.21.116: "[index]" Buy on the open store's item
    else if (cmd == "syncwatch") SyncActions::Get().ProbeSyncWatch(); // v0.8.0 item 27: log party custom action changes
    else if (cmd == "standinsquad") ExtraEnemies::Get().ProbeStandInSquad(arg);   // v0.21.275 (E659-1)
    else if (cmd == "extraenemy") ExtraEnemies::Get().ProbeSpawn(arg);  // v0.8.0 item 30: "[netid]" copy that enemy (default: nearest)
    else if (cmd == "autolevel") SquadUpgrade::Get().ProbeAutoLevel(FindPawnByTag(arg));   // v0.8.0 item 25: "<tag>" (empty = Shepard)
    else if (cmd == "rankup") SquadUpgrade::Get().ProbeRankUp(arg);    // v0.10.0: "<tag> <SFXPower_...> [evo 1|2]"
    else if (cmd == "loadout") SquadUpgrade::Get().ProbeLoadout(arg);  // v0.10.0: "[tag]" save record vs live inventory
    else if (cmd == "voc") {                    // v0.8.0 item 31: "<tag> <vocalization id>" e.g. voc hench_garrus 19
        std::istringstream in(arg);
        std::string tag; int id = -1;
        in >> tag >> id;
        APawn* p = FindPawnByTag(tag);
        const bool ok = p && id >= 0 && id < 256 && EngineBridge::Get().TriggerVocalization(static_cast<uint8_t>(id), p);
        Log("BodyProbe: voc " + tag + " " + std::to_string(id) + (ok ? ": triggered" : ": no pawn, bad id or no SFXGRI"));
    }
    else if (cmd == "latescene") CutsceneWatch::Get().ProbeLateScene(arg);   // v0.21.277 (E689-1): <ms>|off (client)
    else if (cmd == "latestart") CutsceneWatch::Get().ProbeLateStart(arg);   // v0.21.286 (E466-1): <part of a path> [ms]|off (client)
    else if (cmd == "rejoin") HostJoin::Get().Probe(arg);   // v0.21.275 (D34): status|offer|press (client)
    else if (cmd == "solo") SoloMode::Get().Probe(arg);   // v0.21.266: solo on|off|pause|resume|here|down|status (host)
    else if (cmd == "downhost") SquadManager::Get().ProbeDownHost();   // v0.7.1: host goes down (sim host 1, mission)
    else if (cmd == "bleedout") {               // v0.8.1: "<seconds>" bleed-out timer for this session (0 = off)
        const int sec = std::max(0, std::atoi(arg.c_str()));
        GameState::Get().Settings().bleedOutSeconds.store(sec);
        Log("BodyProbe: bleed-out timer " + (sec ? std::to_string(sec) + " s" : std::string("off")) + " (until the setting is changed)");
    }
    else if (cmd == "castunity") SquadManager::Get().ProbeCastUnity(); // v0.7.1: client casts the Unity on its wheel
    else if (cmd == "applywatch") SquadManager::Get().ProbeApplyWatch(); // v0.8.1: why remote transforms move/skip pawns
    else if (cmd == "traversal") SquadManager::Get().ProbeTraversal(arg);  // v0.18.0 (X18): "[goto|try]" mantle/climb nodes
    else if (cmd == "awarduse") KismetSync::Get().ProbeAwardUse();          // v0.18.0 (X16b): sim host: a use that awards items
    else if (cmd == "hubsort") KismetSync::Get().ProbeHubSort(arg);         // v0.18.2 (P6): every Used event here, its group and why
    else if (cmd == "hubguard") KismetSync::Get().ProbeHubGuard(arg);       // v0.18.2 (P6): start | end: the plot safety net by hand
    else if (cmd == "squadwatch") SquadManager::Get().ProbeSquadWatch(arg); // v0.10.3 (D2): "[seconds|off]"
    else if (cmd == "steam") NetManager::Get().ProbeSteam(arg);      // v0.12.0: "status | host | join <id> | friends | invite <id>"
    else if (cmd == "storywatch") SquadManager::Get().ProbeStoryWatch(arg);   // v0.13.0 (stage 9 §1): "[seconds|off]"
    else if (cmd == "animstate") SquadManager::Get().ProbeAnimState(arg);     // v0.18.6 (T3): "<tag|pawn|mine> [reset|walk|interp]" (v0.18.21: walk, interp)
    else if (cmd == "gameover") {                // v0.18.21 (S2, overnight Track 4.3): our own game over, as BioSeqAct_EndGame does it
        EngineBridge& eb = EngineBridge::Get();
        UObject* wi = eb.WorldInfo();
        UObject* game = wi ? Field<UObject*>(wi, WorldInfo_Game) : nullptr;
        struct { int32_t GameOverString; uint8_t pad[4]; } p{ 0, {} };
        const bool ok = game && eb.IsA(game, "SFXGame") && eb.Call(game, "SignalEndGame", "SFXGame", &p);
        Log(std::string("BodyProbe: gameover: SFXGame.SignalEndGame on our game: ") + (ok ? "called (game mode now " + std::to_string(eb.CurrentGameMode()) + ")" : "NOT called (no SFXGame)"));
    }
    else if (cmd == "falldeath") {               // v0.21.171 (E3981-1): "[bounds]": the engine's own event on our Shepard body, client only
        EngineBridge& eb = EngineBridge::Get();
        APawn* shep = SquadManager::Get().HostShepardPuppet();
        if (!shep) shep = SquadManager::Get().OriginalShepard();
        if (!shep) shep = eb.PlayerPawn();
        if (!NetManager::Get().IsClient() || !shep || !eb.IsLiveObject(shep) || !eb.IsA(shep, "SFXPawn_Player")) Log("BodyProbe: falldeath: only on a client with a Shepard body");
        else {
            struct { UObject* dmgType; uint8_t locals[0x38]; } p{ nullptr, {} };
            const bool ok = eb.Call(shep, arg == "bounds" ? "OutsideWorldBounds" : "FellOutOfWorld", "Actor", &p);
            Log("BodyProbe: falldeath: " + std::string(arg == "bounds" ? "OutsideWorldBounds" : "FellOutOfWorld") + " on " + eb.NameWithNumber(shep) +
                (ok ? "" : " NOT called") + "; dead now: " + (eb.IsDead(shep) ? "yes" : "no") + ", game mode " + std::to_string(eb.CurrentGameMode()));
        }
    }
    else if (cmd == "hotkey") {                  // v0.21.172 (me3-qa): "<1..4>": what the window thread does for Alt+1..4, without the key itself
        const int idx = std::atoi(arg.c_str()) - 1;
        const bool client = NetManager::Get().IsClient(), on = GameState::Get().Settings().powerHotkeys.load();
        if (idx < 0 || idx > 3 || !client || !on) Log("HOTKEY FAILED " + arg + ": " + (idx < 0 || idx > 3 ? "1 to 4" : !client ? "only on a client" : "the power hotkeys are off in the settings"));
        else {
            APawn* me = SquadManager::Get().PossessedPawn();
            Log("HOTKEY " + arg + ": sent as Alt+" + arg + " (we play " + (me ? EngineBridge::Get().NameWithNumber(me) : std::string("nobody")) + ")");
            CombatSync::Get().RequestPower(idx);
            Log("HOTKEY " + arg + " result: " + CombatSync::Get().LastPowerResult());
        }
    }
    else if (cmd == "addshield") {               // v0.21.172 (E4009-1): "<target> [points]": one more shield on that pawn; no points = list its shields
        EngineBridge& eb = EngineBridge::Get();
        std::istringstream in(arg);
        std::string who;
        float points = 0.0f;
        in >> who >> points;
        int matches = 0;
        UObject* t = who.empty() ? nullptr : who == "nearest" ? RecipeSteps::NearestHostEnemy() : FindActorArg(who, &matches);
        UObject* inv = t && eb.IsLiveObject(t) && eb.IsA(t, "BioPawn") ? Field<UObject*>(t, Pawn_InvManager) : nullptr;
        if (!inv || !eb.IsLiveObject(inv)) { Log("ADDSHIELD FAILED " + who + ": no such pawn, or it has no inventory (nearest, ActorName_N, tag=<tag>)"); return; }
        APawn* pawn = static_cast<APawn*>(t);
        std::vector<UObject*> layers = ShieldLayers(eb, pawn);
        if (points > 0.0f && points <= 100000.0f) {
            UClass* cls = eb.FindClass("SFXShield_TempEnergy");
            if (!cls) cls = eb.FindClass("SFXShield_Energy");
            if (!cls && !layers.empty()) cls = eb.ClassOf(layers.front());
            UObject* item = nullptr;
            if (cls) {
                Parms::CreateInventory c{ cls, 0u, {}, {} };
                if (eb.Call(inv, "CreateInventory", "InventoryManager", &c)) std::memcpy(&item, c.ReturnValue, sizeof(item));
            }
            if (!item || !eb.IsLiveObject(item) || !eb.IsA(item, "SFXShield_Base")) { Log("ADDSHIELD FAILED " + who + ": " + (cls ? "CreateInventory made nothing" : "no shield class loaded")); return; }
            struct { float NewMaxShields; } im{ points };
            eb.Call(item, "InitializeMaxShields", "SFXShield_Base", &im);
            layers = ShieldLayers(eb, pawn);
        }
        Log("ADDSHIELD OK " + eb.NameWithNumber(pawn) + ": the game's total " + std::to_string(static_cast<int>(eb.GetShields(pawn))) + ", " +
            std::to_string(layers.size()) + " shields:" + ShieldLayersText(eb, layers));
    }
    else if (cmd == "selection") {               // v0.18.24 (S8 data): what the Use prompt is on, its class, tag and Kismet events
        EngineBridge& eb = EngineBridge::Get();
        UObject* pc = eb.PC();
        UObject* sel = (pc && eb.IsA(pc, "BioPlayerController")) ? Field<UObject*>(pc, BioPC_PlayerSelection) : nullptr;
        UObject* target = sel ? Field<UObject*>(sel, PlayerSelection_CurrentTarget) : nullptr;
        if (!target || !eb.IsLiveObject(target)) { Log("BodyProbe: selection: nothing selected"); }
        else {
            std::string events;
            if (eb.IsA(target, "Actor")) {
                auto& gen = Field<TArray<UObject*>>(target, Actor_GeneratedEvents);
                for (int k = 0; gen.Data && k < std::min(gen.Count, 16); ++k)
                    if (UObject* e = gen.Data[k])
                        events += std::string(events.empty() ? "" : ", ") + eb.FullPath(e, 6) + ((Field<uint32_t>(e, SeqEvent_Flags) & SeqEvent_bEnabled) ? " (on)" : " (off)");
            }
            const bool ours = WalkBodies::Get().IsBody(target);
            Log("BodyProbe: selection: " + eb.FullPath(target, 8) + " (" + eb.Name(eb.ClassOf(target)) + ", tag " +
                (eb.IsA(target, "Actor") ? eb.FNameToString(eb.TagOf(static_cast<AActor*>(target))) : std::string("-")) + (ours ? ", one of our walk bodies" : "") +
                (eb.IsA(target, "Actor") && (Field<uint32_t>(target, Actor_Flags25C) & Actor_bHidden) ? ", hidden" : "") + "); events: " + (events.empty() ? "none" : events));
        }
    }
    else if (cmd == "face" || cmd == "use") {    // v0.18.28 (WORKLIST_2026-10-27 A4): "<ActorName_N|tag=<tag>|full path>", host or client
        int matches = 0;
        std::string who = arg;
        const bool look = who.size() > 5 && who.compare(who.size() - 5, 5, " look") == 0;   // v0.18.69: "face <target> look"
        if (look) who.resize(who.size() - 5);
        UObject* target = nullptr;
        if (who == "nearest") {   // v0.18.111 (ME3 QA 001057): the nearest live host enemy here (its puppet on a client)
            EngineBridge& feb = EngineBridge::Get();
            APawn* me = SquadManager::Get().PossessedPawn() ? SquadManager::Get().PossessedPawn() : feb.PlayerPawn();
            float best = 1e30f;
            for (auto& [id, pawn] : CombatSync::Get().BuildLocalIndex()) {
                if (!me || !pawn || !feb.IsLiveObject(pawn) || feb.IsDownOrDead(pawn) || feb.IsA(pawn, "SFXPawn_PlayerParty")) continue;   // v0.18.112: enemies only
                const float d = (feb.Location(pawn) - feb.Location(me)).Size();
                if (d < best) { best = d; target = pawn; }
            }
            matches = target ? 1 : 0;
        } else target = FindActorArg(who, &matches);
        if (!target) { Log("BodyProbe: " + cmd + ": no actor " + (arg.empty() ? std::string("given") : arg + " in this world") + " (tag=<tag>, a full path or ActorName_N)"); return; }
        if (matches > 1) Log("BodyProbe: " + cmd + ": " + std::to_string(matches) + " actors match '" + arg + "'; using " + EngineBridge::Get().FullPath(target));
        Log("BodyProbe: face " + EngineBridge::Get().FullPath(target, 6) + ": " + FaceActor(target, look));
        if (cmd == "use") KismetSync::Get().ProbeUse(target);
    }
    else if (cmd == "seqbools") SeqBoolsProbe(arg);   // v0.18.61 (W58-2): Kismet bools and their names
    else if (cmd == "opstart") OpStartProbe(arg);   // v0.18.60 (W57-1): start Kismet ops by path (the briefing chain)
    else if (cmd == "scenemirror") {                // v0.18.68 (X2): our own hub scene on our walk body (on by default)
        if (arg == "on" || arg == "off") WalkBodies::SetSceneMirror(arg == "on");
        Log(std::string("BodyProbe: scenemirror is ") + (WalkBodies::SceneMirrorOn() ? "on: our own hub scenes play on our walk body" : "off: our own hub scenes play on our Shepard"));
    }
    else if (cmd == "padpress") {               // v0.18.78 (ME3 QA: no controller on Runt): "<Back+A|Back|...> [ms]"
        std::istringstream in(arg);
        std::string combo; long ms = 300;
        in >> combo >> ms;
        uint16_t mask = 0;
        bool ok = !combo.empty();
        size_t pos = 0;
        while (ok && pos <= combo.size()) {
            const size_t plus = combo.find('+', pos);
            uint16_t b = 0;
            ok = ParsePadButton(combo.substr(pos, plus == std::string::npos ? std::string::npos : plus - pos), b) && b != 0;
            mask |= b;
            if (plus == std::string::npos) break;
            pos = plus + 1;
        }
        if (!ok || ms < 50 || ms > 10000) { Log("BodyProbe: padpress <Back+A|Back+DPadUp|Back 800|...> [50-10000 ms]"); return; }
        Gamepad::Get().Simulate(mask, EngineBridge::NowMs() + static_cast<double>(ms));
        Log("BodyProbe: padpress " + combo + ": held " + std::to_string(ms) + " ms (simulated, through the polled pad state)");
    }
    else if (cmd == "outfitlive") OutfitLiveProbe(arg);   // v0.18.75 (O7.1): an outfit's variant level lends its look to our squadmate
    else if (cmd == "meshas") MeshAsProbe(arg);     // v0.18.62 (X2): our Shepard dressed as another body (gestures play)
    else if (cmd == "matswap") MatSwapProbe(arg);   // v0.18.58 (X2): a playing matinee's groups moved to another body
    else if (cmd == "namewalk") NameWalkProbe(arg);   // v0.18.36: where FindName's walk of the name pools stops
    else if (cmd == "crashtest") {               // v0.18.33 (WORKLIST_2026-10-28c F1): checks that our crash handler writes its dump
        if (Lower(arg) != "confirm") { Log("BodyProbe: crashtest: 'crashtest confirm' crashes the game on purpose (our .dmp + .crash.txt)"); return; }
        Log("BodyProbe: crashtest: crashing the game now (a write to address 0x10 on the game thread)");
        static volatile uintptr_t s_badAddress = 0x10;   // read at run time: the compiler keeps a plain write
        *reinterpret_cast<volatile int*>(s_badAddress) = 1;
    }
    else if (cmd == "oplag") {                  // v0.18.73 (QA W34-9): "<seconds>": hold the host's next conversation op here
        Log("BodyProbe: oplag: " + CutsceneWatch::Get().SetOpLag(std::atof(arg.c_str())));
    }
    else if (cmd == "placeable") WorldSync::Get().ProbePlaceable(arg);   // v0.18.90: list|kill|apply [filter] (webs, eggs)
    else if (cmd == "camstate" && arg.empty()) WorldSync::Get().ProbeCamState();   // v0.18.28 (A1): view target, camera mode, fade, black screen, cinematic flags
    else if (cmd == "camstate") {                // v0.18.31 (WORKLIST_2026-10-28 D2): "break [<camera>]|black|fade|all [<camera>]"
        EngineBridge& eb = EngineBridge::Get();
        std::istringstream in(arg);
        std::string what, camArg;
        in >> what >> camArg;
        what = Lower(what);
        // v0.21.37 (me3-qa 001998): `black hold` / `fade hold` leave it up (no after-scene check) for StuckWatch's orphan-fade
        const bool hold = Lower(camArg) == "hold";
        if (hold) camArg.clear();
        if (what != "break" && what != "black" && what != "fade" && what != "all") {
            Log("BodyProbe: camstate: 'camstate' alone, or break [<camera>] | black [hold] | fade [hold] | all [<camera>]");
            return;
        }
        UObject* cam = nullptr;
        if (what == "break" || what == "all") {
            int matches = 0;
            if (!camArg.empty()) cam = FindActorArg(camArg, &matches);
            else {                               // the nearest CameraActor in this world
                APawn* me = eb.PlayerPawn();
                UClass* camCls = eb.FindClass("CameraActor");
                TArray<UObject*>* objs = eb.GObjects();
                float best = 1e30f;
                for (int32_t i = 0; me && camCls && objs && objs->Data && i < objs->Count; ++i) {
                    UObject* o = objs->Data[i];
                    if (!o || !eb.IsA(o, camCls) || eb.IsPendingKill(o) || Field<UObject*>(o, Actor_WorldInfo) != eb.WorldInfo()) continue;
                    const float d = (eb.Location(static_cast<AActor*>(o)) - eb.Location(me)).Size();
                    if (d < best) { best = d; cam = o; }
                }
            }
            if (!cam || !eb.IsA(cam, "Actor")) { Log("BodyProbe: camstate " + what + ": no camera " + (camArg.empty() ? std::string("actor in this world") : "'" + camArg + "'")); return; }
        }
        WorldSync::Get().ProbeCamBreak(cam, what == "black" || what == "all", what == "fade" || what == "all", hold);
    }
    else if (cmd == "hubanswer") KismetSync::Get().ProbeHubAnswer(arg);   // v0.18.30 (C1): "accept|decline|hold <s>" (host)
    else if (cmd == "screens") {                 // v0.18.22b (overnight Track 4.3): the game mode and the open GUI screens
        EngineBridge& eb = EngineBridge::Get();
        std::string screens;
        UClass* movieCls = eb.FindClass("SFXGUIMovie");
        UClass* goCls = eb.FindClass("BioSFHandler_GameOver");
        bool gameOver = false;
        TArray<UObject*>* objs = eb.GObjects();
        for (int32_t i = 0; objs && objs->Data && i < objs->Count && screens.size() < 400; ++i) {
            UObject* o = objs->Data[i];
            if (!o || eb.IsPendingKill(o) || strncmp(eb.Name(o), "Default__", 9) == 0) continue;
            if (goCls && eb.IsA(o, goCls)) gameOver = true;
            if (!movieCls || !eb.IsA(o, movieCls)) continue;
            Parms::BoolReturn open{ 0 };
            if (eb.Call(o, "IsOpen", "SFXGUIMovie", &open) && open.ReturnValue) screens += std::string(screens.empty() ? "" : ", ") + eb.Name(eb.ClassOf(o));
        }
        Log("BodyProbe: screens: game mode " + std::to_string(eb.CurrentGameMode()) + " on " + eb.MapName() + (gameOver ? "; a GAME OVER handler exists" : "") +
            "; open: " + (screens.empty() ? std::string("none") : screens));
    }
    else if (cmd == "regen") CoopRegen::Get().ProbeRegen(arg);                // v0.18.6 (D-b): "[watch <s> | hurt <amount>]"
    else if (cmd == "lend") SquadManager::Get().ProbeLend(arg);      // v0.13.0 (stage 9 §1): "<slot> [seconds] [reason]" | "off" (host)
    else if (cmd == "functrace") {               // v0.13.0 (stage 9 §3/§4): "<seconds> [filter]"
        std::istringstream in(arg);
        double secs = 20.0;
        std::string filter;
        in >> secs >> filter;
        EngineBridge::Get().StartFuncTrace(std::max(1.0, std::min(secs, 300.0)), filter);
    }
    else if (cmd == "armhench") ProbeArmHench(arg);                  // v0.10.3 (D4): "<tag> [level]"
    else if (cmd == "archetypes") ProbeArchetypes(arg);              // v0.10.3 (D5): "<filter>"
    else if (cmd == "pawnsnear") {   // v0.18.4 (D1 probes): live pawns outside the party, nearest first (up to 12)
        EngineBridge& eb = EngineBridge::Get();
        APawn* me = eb.PlayerPawn();
        std::vector<std::pair<float, APawn*>> list;
        for (APawn* p : eb.CollectPawns()) {
            if (!me || p == me || eb.FNameToString(eb.TagOf(p)).rfind("hench_", 0) == 0 || eb.IsDownOrDead(p)) continue;
            list.emplace_back((eb.Location(p) - eb.Location(me)).Size(), p);
        }
        std::sort(list.begin(), list.end(), [](const auto& x, const auto& y) { return x.first < y.first; });
        std::string line = "BodyProbe: pawnsnear on " + eb.MapName() + ": " + std::to_string(list.size()) + " live non-party pawns";
        for (size_t i = 0; i < list.size() && i < 12; ++i)
            line += "; " + eb.NameWithNumber(list[i].second) + " " + std::to_string(static_cast<int>(list[i].first)) + " (" + std::to_string(static_cast<int>(eb.GetHealth(list[i].second))) + " hp)";
        Log(line);
    }
    else if (cmd == "aioff") {   // v0.18.4 (D1 probes): "<tag|all> [on]": AI off (or back on) for a pawn or every pawn but ours
        std::istringstream in(arg);
        std::string who, on;
        in >> who >> on;
        EngineBridge& eb = EngineBridge::Get();
        int n = 0;
        for (APawn* p : eb.CollectPawns()) {
            if (p == eb.PlayerPawn()) continue;
            if (who != "all" && _stricmp(eb.FNameToString(eb.TagOf(p)).c_str(), who.c_str()) != 0 && eb.NameWithNumber(p) != who) continue;
            if (eb.SetAIEnabled(p, on == "on")) ++n;
        }
        Log("BodyProbe: aioff " + who + ": AI " + (on == "on" ? "on" : "off") + " for " + std::to_string(n) + " pawn(s)");
    }
    else if (cmd == "extrapowers" || cmd == "learn" || cmd == "unlearn") ExtraPowers::Get().Probe(cmd, arg);   // v0.18.10 (B4)
    else if (cmd == "hudtarget") CombatSync::Get().ProbeHudTarget(arg);   // v0.18.10 (B2): "[nearest|off]" (client)
    else if (cmd == "hudtrace") CombatSync::Get().ProbeHudTrace(arg);     // v0.18.12 (G2): "[seconds|0]" (host or client)
    else if (cmd == "setting") {                 // v0.18.10: "<name> <value>" for the host settings the W10 rows need
        std::istringstream in(arg);
        std::string name, word;
        in >> name >> word;
        // v0.18.37 (WORKLIST_2026-11-01 L3): on/off/true/false/yes/no too (`setting extraPowers on` read 0)
        const std::string w = Lower(word);
        int value = (w == "on" || w == "true" || w == "yes") ? 1 : atoi(word.c_str());
        CoopSettings& c = GameState::Get().Settings();
        struct B { const char* n; std::atomic<bool>* v; } bools[] = { { "extraPowers", &c.extraPowers }, { "powerCastFx", &c.powerCastFx }, { "powerSync", &c.powerSync },
                                                                     { "dialogueVoting", &c.dialogueVoting } };   // v0.18.17 (M1)
        struct I { const char* n; std::atomic<int>* v; int lo, hi; } ints[] = { { "extraPowerMax", &c.extraPowerMax, 0, 3 },
                                                                               { "voteSeconds", &c.voteSeconds, 1, 60 },   // v0.18.17 (M1)
                                                                               { "squadRegenDelaySec", &c.squadRegenDelaySec, 0, 60 },
                                                                               { "squadRegenRefillSec", &c.squadRegenRefillSec, 0, 60 },
                                                                               { "extraEnemyPct", &c.extraEnemyPct, 0, 100 },   // v0.21.138 (me3-qa): as the overlay's
                                                                               { "extraEnemyMinPlayers", &c.extraEnemyMinPlayers, 2, static_cast<int>(kMaxPlayers) } };
        std::string now;   // v0.18.17 (M9.1): the value it has now, so the line shows what took
        for (auto& b : bools) if (name == b.n) { b.v->store(value != 0); now = b.v->load() ? "on" : "off"; }
        for (auto& i : ints) if (name == i.n) { i.v->store(std::max(i.lo, std::min(value, i.hi))); now = std::to_string(i.v->load()); }
        Log("BodyProbe: setting " + arg + ": " + (!now.empty() ? "set, now " + now : std::string("unknown (dialogueVoting, extraEnemyMinPlayers, extraEnemyPct, extraPowers, extraPowerMax, powerCastFx, powerSync, "
            "squadRegenDelaySec, squadRegenRefillSec, voteSeconds)")));
    }
    else if (cmd == "hurtas") {                  // v0.18.10 (B6): "<tag> <amount> <SFXDamageType_...>": a TakeDamage of that type
        EngineBridge& eb = EngineBridge::Get();
        std::istringstream in(arg);
        std::string tag, type;
        float amount = 0;
        in >> tag >> amount >> type;
        APawn* victim = nullptr;
        for (APawn* p : eb.CollectPawns()) {
            const std::string t = eb.FNameToString(eb.TagOf(p));
            if (t == tag || t == "hench_" + tag || (tag == "shepard" && p == eb.PlayerPawn())) { victim = p; break; }
        }
        const bool typeLoaded = !type.empty() && eb.FindClass(type.c_str()) != nullptr;
        const bool ok = victim && amount > 0 && eb.ApplyDamage(victim, amount, nullptr, type.empty() ? nullptr : type.c_str());
        Log("BodyProbe: hurtas " + arg + ": " + (!victim ? std::string("no such pawn") : ok ? "TakeDamage called" : std::string("FAILED")) +
            (type.empty() || typeLoaded ? std::string() : " (" + type + " isn't loaded here: plain SFXDamageType used)"));
    }
    else if (cmd == "flashlight") {              // v0.18.10 (B3): "on|off [n]": run the level's flashlight op (the n-th one here)
        EngineBridge& eb = EngineBridge::Get();
        std::istringstream in(arg);
        std::string state;
        int want = 0;
        in >> state >> want;
        UClass* cls = eb.FindClass("SFXSeqAct_AttachWeaponFlashlight");
        TArray<UObject*>* objs = eb.GObjects();
        std::vector<UObject*> ops;
        for (int32_t i = 0; cls && objs && i < objs->Count; ++i) {
            UObject* o = objs->Data[i];
            if (o && eb.IsA(o, cls) && !eb.IsPendingKill(o) && strncmp(eb.Name(o), "Default__", 9) != 0) ops.push_back(o);
        }
        if (ops.empty() || (state != "on" && state != "off")) {
            Log("BodyProbe: flashlight " + arg + ": " + (ops.empty() ? std::string("no SFXSeqAct_AttachWeaponFlashlight loaded here") : std::string("say on or off")));
            return;
        }
        std::string list;
        for (size_t k = 0; k < ops.size() && k < 8; ++k) list += " [" + std::to_string(k) + "] " + eb.FullPath(ops[k], 10);
        UObject* op = ops[static_cast<size_t>(std::max(0, std::min(want, static_cast<int>(ops.size()) - 1)))];
        Parms::ForceActivateInput f{ state == "on" ? 0 : 1 };
        const bool ok = eb.Call(op, "ForceActivateInput", "SequenceOp", &f);
        Log("BodyProbe: flashlight " + state + " through " + eb.FullPath(op, 10) + ": " + (ok ? "started" : "FAILED") + "; ops here:" + list);
    }
    else if (cmd == "menuprobe") SquadMenu::Get().Probe(arg);          // v0.18.5 (WORKLIST_2026-10-20c probes)
    else if (cmd == "powerwatch") PowerCastFx::Get().ProbeWatch(arg);   // v0.18.4 (D1 probe 1): "[seconds] [all]"
    else if (cmd == "castsim" || cmd == "impactfx") {   // v0.18.4 (D1 probes 2-4): "<tag> <power> [sim|real] [aim]" / "<tag> <power> <target> [reaction]"
        std::istringstream in(arg);
        std::string tag, power, a, b;
        in >> tag >> power >> a >> b;
        EngineBridge& eb = EngineBridge::Get();
        // a pawn by tag, by name ("SFXPawn_Cerberus_3"), or the nearest live non-party pawn ("nearest")
        auto pawnOf = [&](const std::string& t) -> APawn* {
            if (t.empty()) return nullptr;
            if (t == "shepard") {   // our Shepard (or the host's copy on a client), not the squadmate we possess
                for (APawn* p : eb.CollectPawns()) if (eb.IsA(p, "SFXPawn_Player")) return p;
                return nullptr;
            }
            if (t == "me") return SquadManager::Get().PossessedPawn() ? SquadManager::Get().PossessedPawn() : eb.PlayerPawn();   // v0.18.11 (F5.4)
            if (APawn* p = FindPawnByTag(t)) return p;
            if (APawn* p = FindPawnByTag("hench_" + t)) return p;   // v0.18.11 (WORKLIST_2026-10-23b F5.4): "kaidan" as well as "hench_kaidan"
            APawn* best = nullptr;
            float bestD = 1e12f;
            const FVector me = eb.PlayerPawn() ? eb.Location(eb.PlayerPawn()) : FVector();
            for (APawn* p : eb.CollectPawns()) {
                if (t != "nearest") { if (_stricmp(eb.NameWithNumber(p).c_str(), t.c_str()) == 0) return p; continue; }
                if (p == eb.PlayerPawn() || eb.FNameToString(eb.TagOf(p)).rfind("hench_", 0) == 0 || eb.IsDownOrDead(p)) continue;
                const float d = (eb.Location(p) - me).Size();
                if (d < bestD) { bestD = d; best = p; }
            }
            return best;
        };
        if (cmd == "castsim") {
            const bool named = a == "sim" || a == "real" || a == "proj";
            // v0.18.17 (WORKLIST_2026-10-25b M9.2, 000295: "SFXPawn_PlayerSentinel_0 has no Singularity"): while the story has our
            // squadmate, "me" would be our hidden Shepard
            if (tag == "me" && NetManager::Get().IsClient() && SquadManager::Get().ClientLent() && !SquadManager::Get().PossessedPawn()) {
                Log("BodyProbe: castsim me: lent: try again when you have control");
                return;
            }
            APawn* caster = pawnOf(tag.empty() ? "player" : tag);
            // v0.18.11 (F5.4): a client's real cast of the squadmate it plays goes the co-op way (what Alt+1..4 do: the
            // wheel's SquadOrderUsePower + ApplyTacticalOrders), so the host and the other players see it as in a session
            if (a == "real" && caster && NetManager::Get().IsClient() && caster == SquadManager::Get().PossessedPawn()) {
                UObject* pw = SquadUpgrade::Get().FindPower(caster, power);
                if (!pw) { Log("BodyProbe: castsim: " + eb.NameWithNumber(caster) + " has no " + power); return; }
                CombatSync::Get().CastOwnPower(Field<FNameRaw>(pw, PowerAction_PowerName), eb.FNameToString(Field<FNameRaw>(pw, PowerAction_PowerName)), "castsim (co-op cast)");
                return;
            }
            PowerCastFx::Get().ProbeCast(caster, power, named ? a : "sim", pawnOf(named ? b : a));
        } else {
            PowerCastFx::Get().ProbeImpact(pawnOf(tag), power, pawnOf(a), b.empty() ? 0 : atoi(b.c_str()));
        }
    }
    else if (cmd == "coverfx" || cmd == "castfx") {   // v0.10.0 (rest of item 16): "<tag> <type 0-2|off> [action] [seconds]" / "<tag> <power>"
        std::istringstream in(arg);
        std::string tag, what;
        int action = 0;
        in >> tag >> what >> action;
        EngineBridge& eb = EngineBridge::Get();
        APawn* p = FindPawnByTag(tag);
        if (!p || !eb.IsA(p, "BioPawn")) { Log("BodyProbe: " + cmd + ": no pawn '" + tag + "'"); return; }
        if (cmd == "coverfx") {
            PuppetFx::Get().ProbeCover(arg);   // v0.10.1: held for N seconds, then the old cover state comes back
        } else {
            // Probe first (handoff): does replaying a power on a copy cast it for real (damage, cooldown)?
            UObject* power = SquadUpgrade::Get().FindPower(p, what);   // v0.10.1: short or prefixed name
            if (!power) { Log("BodyProbe: castfx: " + eb.NameWithNumber(p) + " has no " + what); return; }
            const int idx = Field<int32_t>(power, PowerAction_PowerCustomActionID);
            const FVector at = eb.Location(p);
            const double yaw = eb.Rotation(p).Yaw * (6.283185307179586 / 65536.0);
            Parms::StartPowerCustomAction s{ idx, nullptr, { at.X + static_cast<float>(std::cos(yaw) * 800.0), at.Y + static_cast<float>(std::sin(yaw) * 800.0), at.Z }, 1u, 0u };
            eb.Call(p, "StartPowerCustomAction", "BioPawn", &s);
            Log("BodyProbe: castfx " + eb.NameWithNumber(p) + " " + what + " (id " + std::to_string(idx) + "): " + (s.ReturnValue ? "started" : "refused") +
                ", custom action now " + std::to_string(Field<int32_t>(p, BioPawn_CurrentCustomAction)) +
                ". Watch: animation only, or a real cast (projectile, damage, cooldown " + std::to_string(Field<float>(power, PowerAction_CurrentCooldownTime)) + ")?");
        }
    }
    else if (cmd == "gatehold") PlotSync::Get().ProbeGateHold(arg);   // v0.21.151: "[on|off]": a host bool waits for our own run-once gate
    else if (cmd == "plotsync") PlotSync::Get().ProbeStatus();        // v0.9.0 (5.3): table sizes and counters
    else if (cmd == "plotset") PlotSync::Get().ProbeSet(arg);         // v0.9.0 (5.3): "bool|int|float <index> <value>" in our own table
    else if (cmd == "plotwatch") PlotSync::Get().ProbeWatch(arg);     // v0.10.0: "[seconds]" log local plot changes (shop research)
    else if (cmd == "galaxywatch") GalaxyView::Get().ProbeWatch(arg); // v0.18.118: "[seconds]" the galaxy map's state + plotwatch (scan-finds probe)
    else if (cmd == "galaxy") GalaxyView::Get().ProbeCommand(arg);    // v0.18.118: "features|scan|probe|probefeature <n>"
    else if (cmd == "atlasinfo") {              // v0.8.1 (4.8): Atlas mechs here: class, archetype, controller, driver, spot
        EngineBridge& eb = EngineBridge::Get();
        int n = 0;
        for (APawn* p : eb.CollectPawns()) {
            const std::string cls = eb.Name(eb.ClassOf(p));
            if (cls.find("Atlas") == std::string::npos) continue;
            AController* c = eb.ControllerOf(p);
            UObject* arch = Field<UObject*>(p, Object_ObjectArchetype);
            UObject* veh = Field<UObject*>(p, Pawn_DrivenVehicle);
            const FVector l = eb.Location(p);
            char line[320];
            snprintf(line, sizeof(line), "BodyProbe: atlasinfo %s | class %s | archetype %s | controller %s | in vehicle %s | player's pawn %s | at (%.0f, %.0f, %.0f) | hidden %s",
                     eb.NameWithNumber(p).c_str(), cls.c_str(), arch ? eb.FullPath(arch, 16).c_str() : "none", c ? eb.Name(eb.ClassOf(c)) : "none",
                     veh ? eb.NameWithNumber(veh).c_str() : "no", p == eb.PlayerPawn() ? "YES" : "no", l.X, l.Y, l.Z,
                     (Field<uint32_t>(p, Actor_Flags25C) & Actor_bHidden) ? "yes" : "no");
            Log(line);
            ++n;
        }
        Log("BodyProbe: atlasinfo: " + std::to_string(n) + " Atlas pawn(s); game mode " + std::to_string(eb.CurrentGameMode()));
    }
    else if (cmd == "tpsquad") {                // v0.8.1: "<tag> [x y z]": put a squadmate next to Shepard (or at x y z)
        std::istringstream in(arg);
        std::string tag;
        in >> tag;
        float x = 0, y = 0, z = 0;
        const bool at = static_cast<bool>(in >> x >> y >> z);
        EngineBridge& eb = EngineBridge::Get();
        APawn* p = FindPawnByTag(tag);
        APawn* me = eb.PlayerPawn();
        if (!p || !me || p == me) { Log("BodyProbe: tpsquad: no pawn '" + tag + "'"); return; }
        FVector to;
        if (at) to = FVector(x, y, z);
        else {
            const FVector l = eb.Location(me);
            const double yaw = eb.Rotation(me).Yaw * (6.283185307179586 / 65536.0);
            to = FVector(l.X + static_cast<float>(std::cos(yaw) * 150.0), l.Y + static_cast<float>(std::sin(yaw) * 150.0), l.Z);
        }
        // v0.10.4 (Cowork): a squadmate in cover isn't moved; take it out of cover first.
        if (eb.IsA(p, "BioPawn") && Field<UObject*>(p, BioPawn_CurrentLink)) {
            eb.Call(p, "LeaveCover", "BioPawn", nullptr);
            Log("BodyProbe: tpsquad: " + eb.NameWithNumber(p) + " left cover first");
        }
        eb.ApplyPuppetTransform(p, to, eb.Rotation(p), FVector());
        // If a (simulated) player claims it, feed the same spot as that player's transform so the
        // host's copy isn't pulled back to an older one.
        SquadManager& sm = SquadManager::Get();
        int fedSlot = -1;
        for (uint8_t s = 1; s < kMaxPlayers; ++s) {
            if (sm.ClaimOf(s) == SquadmateID::None || sm.FindCompanion(sm.ClaimOf(s)) != p) continue;
            TransformSample t;
            t.sequence = static_cast<uint32_t>(EngineBridge::NowMs());
            t.senderTimeMs = t.sequence;
            t.pos[0] = to.X; t.pos[1] = to.Y; t.pos[2] = to.Z;
            t.yaw = eb.Rotation(p).Yaw;
            sm.InjectRemoteSample(s, t);
            fedSlot = s;
        }
        const FVector got = eb.Location(p);
        char line[220];
        snprintf(line, sizeof(line), "BodyProbe: tpsquad %s -> (%.0f, %.0f, %.0f), now at (%.0f, %.0f, %.0f)%s", eb.NameWithNumber(p).c_str(),
                 to.X, to.Y, to.Z, got.X, got.Y, got.Z, fedSlot > 0 ? (" (fed as Player " + std::to_string(fedSlot + 1) + "'s transform)").c_str() : "");
        Log(line);
    }
    else if (cmd == "sethealth") {              // "<hp> [shields]": our pawn (Cowork: needed to put Shepard down on one PC)
        EngineBridge& eb = EngineBridge::Get();
        APawn* me = eb.PlayerPawn();
        std::istringstream in(arg);
        float hp = -1.0f, sh = -1.0f;
        in >> hp >> sh;
        if (!me || hp < 0.0f) { Log("BodyProbe: sethealth <hp> [shields] (in game)"); return; }
        const bool okH = eb.SetHealth(me, hp);
        const bool okS = sh < 0.0f || eb.SetShields(me, sh);
        Log("BodyProbe: sethealth -> health " + std::to_string(static_cast<int>(eb.GetHealth(me))) + (okH ? "" : " (SetHealth FAILED)") +
            ", shields " + std::to_string(static_cast<int>(eb.GetShields(me))) + (okS ? "" : " (SetShields FAILED)"));
    }
    else if (cmd == "enemyhealth") {            // v0.21.182 (E4194-1): "<actor|nearest> <hp>" on the host: one enemy's health
        EngineBridge& eb = EngineBridge::Get();
        std::istringstream in(arg);
        std::string who;
        float hp = -1.0f;
        in >> who >> hp;
        if (NetManager::Get().IsClient() || who.empty() || !(hp > 0.0f)) { Log("BodyProbe: enemyhealth <actor|nearest> <hp above 0> (host)"); return; }
        int found = 0;
        UObject* t = who == "nearest" ? static_cast<UObject*>(RecipeSteps::NearestHostEnemy()) : FindActorArg(who, &found);
        if (!t || !eb.IsLiveObject(t) || !eb.IsA(t, "BioPawn")) { Log("BodyProbe: enemyhealth FAILED " + who + ": no such pawn here"); return; }
        APawn* p = reinterpret_cast<APawn*>(t);
        if (CombatSync::IsFriendly(p) || eb.IsA(p, "SFXPawn_PlayerParty") || eb.IsDead(p)) { Log("BodyProbe: enemyhealth FAILED " + who + ": a squad member or dead"); return; }
        const float was = eb.GetHealth(p);
        const bool ok = eb.SetHealth(p, hp);
        char line[200];
        snprintf(line, sizeof(line), "BodyProbe: enemyhealth %s: %.2f -> %.2f (shields %.0f)%s", eb.NameWithNumber(p).c_str(), was, eb.GetHealth(p), eb.GetShields(p), ok ? "" : " SetHealth FAILED");
        Log(line);
    }
    else if (cmd == "console") {
        // Allowed in a simulated session (Cowork: needed for the single-PC revive checks); never in a real one.
        if ((NetManager::Get().IsActive() && !NetManager::Get().IsSimulated()) || arg.empty()) { Log("BodyProbe: console refused (real session active or empty)"); return; }
        std::wstring w(arg.begin(), arg.end());
        EngineBridge::Get().ExecuteConsoleCommand(w);
    }
    else if (cmd == "gcnow") {
        // v0.21.17 (QA 001853, V2116-2: crash 2 needs a garbage collection inside a body's scene): UE3's "obj garbage" only,
        // allowed in a real session too (it changes nothing the host owns)
        // v0.21.18 (QA 001861: 'obj garbage' collected nothing): WorldInfo.ForceGarbageCollection, full purge with "gcnow full"
        EngineBridge& eb = EngineBridge::Get();
        UObject* wi = eb.WorldInfo();
        Parms::ForceGarbageCollection g{ arg == "full" ? 1u : 0u };
        const bool ok = wi && eb.Call(wi, "ForceGarbageCollection", "WorldInfo", &g);
        Log(std::string("BodyProbe: gcnow: WorldInfo.ForceGarbageCollection(") + (g.bFullPurge ? "full purge" : "no full purge") + ") " +
            (ok ? "called (the collection runs at the end of this tick)" : "FAILED"));
    }
    else if (cmd == "watch") WatchProbe(arg);             // v0.21.46 (me3-qa: V2116-c, V2113-b)
    else if (cmd == "helmetpref") HelmetPrefProbe(arg);   // v0.21.46 (me3-qa: V2119-1)
    else if (cmd == "mesh") {                             // v0.21.46 (me3-qa: V2113-b)
        EngineBridge& eb = EngineBridge::Get();
        UObject* t = WatchFind(arg);
        if (!t) { Log("BodyProbe: mesh <tag|tag=..|path|Name_N|body<n>>: nothing named " + arg); return; }
        // v0.21.54 (me3-qa 002157: the watching client's Liara out of the host's shot): the actor's place, facing and base too
        const FVector& loc = Field<FVector>(t, Actor_Location);
        const FRotator& rot = Field<FRotator>(t, Actor_Rotation);
        UObject* base = Field<UObject*>(t, Actor_Base);
        char pose[200];
        snprintf(pose, sizeof(pose), "; at (%.0f, %.0f, %.0f) yaw %d (%.0f deg) pitch %d", loc.X, loc.Y, loc.Z, rot.Yaw,
                 static_cast<double>(rot.Yaw & 0xFFFF) * 360.0 / 65536.0, rot.Pitch);
        Log("BodyProbe: mesh " + eb.NameWithNumber(t) + " (" + eb.Name(eb.ClassOf(t)) + "): " + MeshLine(eb, t) + "; " +
            ((HiddenState(eb, t) & 1) ? "hidden" : "shown") + pose +
            "; base " + (base && eb.IsLiveObject(base) ? eb.NameWithNumber(base) : std::string("none")));
    }
    else if (cmd == "cansave") {
        std::string why;
        const bool ok = EngineBridge::Get().CanSave(&why);
        Log(std::string("BodyProbe: CanSave -> ") + (ok ? "yes" : "no") + (why.empty() ? "" : " (" + why + ")"));
    }
    else if (cmd == "quicksave") {
        // v0.18.13 (WORKLIST_2026-10-24 J6.1: right after a main-menu load of Save_0005 the probe's quicksave wrote nothing and
        // said nothing): BioPlayerController.QuickSave saves only if CanSave agrees, so say what CanSave says first
        std::string why;
        const bool can = EngineBridge::Get().CanSave(&why);
        if (!can) Log("BodyProbe: QuickSave not called: the game's CanSave says no" + (why.empty() ? std::string() : " (" + why + ")"));
        else Log(std::string("BodyProbe: QuickSave -> ") + (EngineBridge::Get().QuickSave() ? "called (CanSave yes)" : "FAILED"));
    }
    else if (cmd == "physwatch") {               // v0.21.69: physwatch <seconds 1-120> | physwatch off
        const int s = std::atoi(arg.c_str());
        const double now = EngineBridge::NowMs();
        m_physUntilMs = (arg == "off" || s <= 0) ? 0 : now + std::min(s, 120) * 1000.0;
        m_physNextMs = now;
        Log(m_physUntilMs > 0 ? "BodyProbe: physwatch on for " + std::to_string(std::min(s, 120)) + " s" : std::string("BodyProbe: physwatch off"));
    }
    else if (cmd == "testgod" && arg.rfind("squad", 0) == 0) {   // v0.21.232: testgod squad on|off (host)
        EngineBridge& eb = EngineBridge::Get();
        const bool host = NetManager::Get().IsHost();
        m_testGodSquad = host && arg == "squad on";
        std::string who;
        for (uint8_t s = 1; host && s < kMaxPlayers; ++s) {
            APawn* p = SquadManager::Get().PawnForSlot(s);
            if (!p || !eb.IsLiveObject(p) || !eb.IsA(p, "BioPawn")) continue;
            who += (who.empty() ? "" : ", ") + eb.NameWithNumber(p) + (eb.IsDownOrDead(p) ? " (down)" : "");
            if (!m_testGodSquad) eb.SetMin1Health(p, false);
        }
        Log(std::string("BodyProbe: testgod squad ") + (!host ? "refused: host only, in a session" : m_testGodSquad ?
            "on: the players' squadmates keep at least 1 health and are refilled below half" : "off") + "; now: " + (who.empty() ? "none" : who));
    }
    else if (cmd == "testgod") {                 // v0.21.76: testgod on|off (host or alone)
        m_testGod = (arg == "on");
        if (!m_testGod) { APawn* me = EngineBridge::Get().PlayerPawn(); if (me && EngineBridge::Get().IsLiveObject(me)) EngineBridge::Get().SetMin1Health(me, false); }
        Log(std::string("BodyProbe: testgod ") + (m_testGod ? "on: our pawn keeps at least 1 health and is refilled below half" : "off"));
    }
    else if (cmd == "hostiles") {                // v0.21.76: hostiles kill|freeze|off (host or alone)
        const int mode = arg == "kill" ? 1 : arg == "freeze" ? 2 : 0;
        if (mode == 0 && m_hostiles == 2) {      // put the frozen ones' AI back
            EngineBridge& eb = EngineBridge::Get();
            int n = 0;
            if (eb.WorldEpoch() == m_hostilesEpoch)
                for (APawn* p : eb.CollectPawns())
                    if (std::find(m_hostilesDone.begin(), m_hostilesDone.end(), p) != m_hostilesDone.end() && eb.SetAIEnabled(p, true)) ++n;
            Log("BodyProbe: hostiles off: AI back on for " + std::to_string(n) + " pawn(s)");
        }
        m_hostiles = mode;
        m_hostilesDone.clear();
        m_hostilesKilled = m_hostilesFrozen = 0;
        m_hostilesEpoch = EngineBridge::Get().WorldEpoch();
        m_testKeepNextMs = 0;
        if (mode) Log(std::string("BodyProbe: hostiles ") + arg + ": every combat pawn now and as it spawns" + (NetManager::Get().IsClient() ? " (not on a client: nothing done)" : ""));
        else if (arg != "off") Log("BodyProbe: hostiles kill|freeze|off");
    }
    else if (cmd == "savegate") {                // v0.21.76: savegate open|off (host or alone)
        EngineBridge& eb = EngineBridge::Get();
        if (arg == "open") m_saveGateOpen = true;
        else {
            m_saveGateOpen = false;
            UObject* pc = eb.PC();
            if (m_saveGateCleared && pc && !NetManager::Get().IsClient()) {   // put the level's block back as we found it
                Field<uint32_t>(pc, BioPC_Flags_DA0) |= BioPC_bKismetNoSave;
                Field<int32_t>(pc, BioPC_KismetNoSaveReason) = m_saveGateReason;
            }
            m_saveGateCleared = false;
        }
        std::string why;
        TestKeepTick();
        const bool can = eb.CanSave(&why);
        Log(std::string("BodyProbe: savegate ") + (m_saveGateOpen ? "open: the level's Kismet save block is cleared every tick" : "off") +
            "; CanSave -> " + (can ? "yes" : "no") + (why.empty() ? "" : " (" + why + ")"));
    }
    else if (cmd == "gamemode") {                // v0.21.84 (me3-qa, the v0.21.83 movie-mode watch): gamemode [on|off <0-16>]
        // SFXGameModeManager.EnableMode/DisableMode(mode, optional Name) share one parms layout (SFXGame_f_structs.h)
        EngineBridge& eb = EngineBridge::Get();
        UObject* pc = eb.PC();
        UObject* mgr = pc && eb.IsA(pc, "BioPlayerController") ? Field<UObject*>(pc, BioPC_GameModeManager2) : nullptr;
        std::istringstream in(arg);
        std::string verb; int mode = -1;
        in >> verb >> mode;
        if (!mgr || !eb.IsLiveObject(mgr)) { Log("BodyProbe: gamemode: no game mode manager"); return; }
        if ((verb == "on" || verb == "off") && mode >= 0 && mode <= 16) {
            Parms::GameModeDisable p{};
            p.mode = static_cast<uint8_t>(mode);
            const bool ok = eb.Call(mgr, verb == "on" ? "EnableMode" : "DisableMode", "SFXGameModeManager", &p);
            Log("BodyProbe: gamemode: " + std::string(verb == "on" ? "EnableMode(" : "DisableMode(") + std::to_string(mode) + ") " +
                (ok ? "called" : "FAILED") + "; game mode now " + std::to_string(eb.CurrentGameMode()));
        } else {
            Log("BodyProbe: gamemode: now " + std::to_string(eb.CurrentGameMode()) + " (gamemode on|off <0-16>)");
        }
    }
    else if (cmd == "downcopy") {                // v0.21.86 (me3-qa, n40 note 3 'floating'): downcopy <slot 2-4> (host)
        // A player's squadmate goes down only when the host's copy does (its vitals' 'downed'), and `hurtas` never downed it
        // (003073). This takes the mod's 1-HP floor off that copy, gives it a lethal TakeDamage (the game's path: reactions,
        // Kismet), and if it still stands calls BioPawn.Died, whose player-squad branch sends it to state 'Downed'. Revive
        // as in play (Unity, medi-gel); the bleed-out rules follow.
        EngineBridge& eb = EngineBridge::Get();
        // v0.21.87 (me3-qa 003081: the copy was up again 0.3 s later with no Unity: SFXAICmd_Fallen resurrects a downed henchman
        // as soon as its AI isn't in combat): `downcopy <player> [hold seconds 0-120, 30]` turns the copy's AI m_bCanResurrect off
        // for the hold, so it stays down as in a fight; a copy still down when the hold ends gets the game's end-of-combat
        // Resurrect (SFXAICmd_Resurrect: m_fPercentHealthOnResurrection, here 1.0). hold 0 = the game's own rule at once.
        std::istringstream din(arg);
        int slotNo = 0, holdSec = 30;
        din >> slotNo >> holdSec;
        holdSec = holdSec < 0 ? 0 : holdSec > 120 ? 120 : holdSec;
        if (!NetManager::Get().IsHost() || slotNo < 2 || slotNo > static_cast<int>(kMaxPlayers)) { Log("BodyProbe: downcopy <player 2-4> [hold seconds 0-120] (host, in a session)"); return; }
        const uint8_t slot = static_cast<uint8_t>(slotNo - 1);
        APawn* p = SquadManager::Get().PawnForSlot(slot);
        if (!p || !eb.IsLiveObject(p) || !eb.IsA(p, "BioPawn")) { Log("BodyProbe: downcopy: Player " + arg + " has no squadmate pawn here"); return; }
        auto state = [&]() {
            char b[200];
            snprintf(b, sizeof(b), "health %.0f/%.0f, shields %.0f, 1-HP floor %d, bIsDowned %d, down or dead %d", eb.GetHealth(p), eb.GetMaxHealth(p),
                     eb.GetShields(p), (Field<uint32_t>(p, BioPawn_FlagsE1C) & BioPawn_bMin1Health) ? 1 : 0,
                     (Field<uint32_t>(p, BioPawn_FlagsE20) & BioPawn_bIsDowned) ? 1 : 0, eb.IsDownOrDead(p) ? 1 : 0);
            return std::string(b);
        };
        const std::string before = state();
        if (m_downHold) { m_downHoldUntilMs = 0; TickDownHold(); }   // an earlier hold ends first
        UObject* ai = eb.ControllerOf(p);
        const bool canHold = holdSec > 0 && ai && eb.IsLiveObject(ai) && eb.IsA(ai, "SFXAI_Core");
        if (canHold) {
            Field<uint32_t>(ai, SFXAICore_Flags828) &= ~SFXAICore_bCanResurrect;
            m_downHold = p; m_downHoldAI = ai; m_downHoldEpoch = eb.WorldEpoch();
            m_downHoldUntilMs = EngineBridge::NowMs() + holdSec * 1000.0;
        }
        eb.SetMin1Health(p, false);
        const float total = std::max(eb.GetHealth(p), 0.0f) + std::max(eb.GetShields(p), 0.0f) + 1000.0f;
        const bool dmg = eb.ApplyDamage(p, total, nullptr);
        const std::string afterDamage = state();
        std::string died = "not needed";
        if (!(Field<uint32_t>(p, BioPawn_FlagsE20) & BioPawn_bIsDowned) && !eb.IsDead(p)) {
            struct { Parms::Died d; uint8_t locals[0x20]; } buf{};   // Died's locals follow at 0x20-0x3C (SFXGame_f_structs.h)
            Parms::Died& d = buf.d;
            d.DamageType = eb.FindClass("SFXDamageType");
            const FVector at = eb.Location(p);
            d.HitLocation = { at.X, at.Y, at.Z };
            const bool ok = eb.Call(p, "Died", "BioPawn", &buf);
            died = ok ? std::string("called (returned ") + (d.ReturnValue ? "1, a permanent death" : "0, downed") + ")" : std::string("FAILED");
        }
        Log("BodyProbe: downcopy: Player " + std::to_string(slotNo) + "'s " + eb.NameWithNumber(p) + ": before " + before + "; TakeDamage " +
            std::to_string(static_cast<int>(total)) + (dmg ? " called" : " FAILED") + " -> " + afterDamage + "; Died " + died + "; now " + state() +
            (canHold ? "; held down " + std::to_string(holdSec) + " s (its AI's m_bCanResurrect off)"
                     : holdSec > 0 ? std::string("; NOT held (no SFXAI_Core controller: the game may revive it at once)") : std::string("; no hold")));
    }
    else if (cmd == "gravity0") {                // v0.21.74: as SFXAI_Henchman.ResetToIdle does: our squadmate's m_fGravityScaling = 0
        APawn* me = SquadManager::Get().PossessedPawn();
        EngineBridge& eb = EngineBridge::Get();
        if (!me || !eb.IsLiveObject(me)) Log("BodyProbe: gravity0: we play no squadmate");
        else { Field<float>(me, Actor_GravityScaling) = 0.0f; Log("BodyProbe: gravity0: " + eb.NameWithNumber(me) + "'s gravity scaling set to 0 (SquadManager should put 1 back)"); }
    }
    else if (cmd == "slowload") {                // v0.21.69: slowload <seconds 1-20> | slowload off
        const int s = std::atoi(arg.c_str());
        if (arg == "off" || s <= 0) { m_slowLoadMs = 0; Log("BodyProbe: slowload off"); }
        else {
            m_slowLoadMs = std::min(s, 20) * 1000;
            m_slowLoadEpoch = EngineBridge::Get().WorldEpoch();
            m_slowLoadWorld = EngineBridge::Get().WorldInfo();
            Log("BodyProbe: slowload armed: " + std::to_string(m_slowLoadMs) + " ms at the next new world");
        }
    }
    else if (cmd == "manualsave" || cmd == "forcesave") {   // v0.21.147: forcesave <n> = the same without asking CanSave (003786)
                     // v0.21.64 (me3-qa: Resume with a save made by hand as the newest): manualsave <n>
        const bool number = !arg.empty() && arg.size() <= 4 && arg.find_first_not_of("0123456789") == std::string::npos;
        SaveSync::Get().ProbeManualSave(number ? std::atoi(arg.c_str()) : 0, cmd == "forcesave");
    }
    else if (cmd == "panelwidth") {             // v0.16.8: "panelwidth <px>" (0 = off): styled boxes as in a window that wide
        const float px = static_cast<float>(std::atof(arg.c_str()));
        LobbyUI::SetPanelWidthCap(px);
        Log("BodyProbe: styled boxes now sized for a window " + (px > 0 ? std::to_string(int(px)) + " px wide" : std::string("as wide as the game's")));
    }
    else if (cmd == "loadsave") {                // "<career> <file> [force]"
        // v0.15.1 (Cowork: a load at "press any key" was called but ignored): say so when no new world follows a load.
        std::string a = arg;
        bool force = false;
        if (a.size() > 6 && Lower(a.substr(a.size() - 6)) == " force") { force = true; a.resize(a.size() - 6); }
        const size_t s2 = a.find(' ');
        if (s2 == std::string::npos) { Log("BodyProbe: loadsave <career> <file> [force]"); return; }
        // v0.16.8 (Cowork 2026-10-17: a load at "PRESS ANY KEY" 57 s after start worked; the 01:11 failure came 0.05 s
        // after "game thread identified"): the cause was timing, not the title screen. Wait until the game thread has
        // run kLoadWarmupMs, then load ('force' loads at once).
        EngineBridge& eb = EngineBridge::Get();
        m_loadCareer = a.substr(0, s2);
        m_loadFile = a.substr(s2 + 1);
        const double wait = force ? 0.0 : kLoadWarmupMs - eb.MsSinceGameThread();
        if (wait > 0) {
            m_loadAtMs = EngineBridge::NowMs() + wait;
            Log("BodyProbe: loadsave " + m_loadFile + ": the game thread started " + std::to_string(int(eb.MsSinceGameThread())) +
                " ms ago; loading in " + std::to_string(int(wait)) + " ms");
        } else {
            m_loadAtMs = 0;
            StartLoad();
        }
    }
    else if (cmd == "saveinfo") {
        EngineBridge& eb = EngineBridge::Get();
        UObject* pc = eb.PC();
        Log("BodyProbe: engine save '" + eb.CurrentSaveFilename() + "', PC class " +
            (pc ? eb.Name(eb.ClassOf(pc)) : "none") + ", map " + eb.MapName());
    }
    else if (cmd == "kwatch") {
        KismetSync::Get().SetWatch(!KismetSync::Get().Watching());
        Log(std::string("BodyProbe: Kismet watch ") + (KismetSync::Get().Watching() ? "on" : "off"));
    }
    else if (cmd == "klist") KismetSync::Get().List(arg);
    // v0.4.5 single-PC checks: no pausing, conversation wheel capture and reply application.
    else if (cmd == "nopause") {
        WorldSync::Get().SetForceKeepRunning(!WorldSync::Get().ForceKeepRunning());
        Log(std::string("BodyProbe: keep the world running without a session: ") + (WorldSync::Get().ForceKeepRunning() ? "on" : "off"));
    }
    else if (cmd == "pausestate") WorldSync::Get().LogPauseState();
    else if (cmd == "convwatch") {
        WorldSync::Get().SetConvWatch(!WorldSync::Get().ConvWatch());
        EngineBridge::Get().SetPeWatch(WorldSync::Get().ConvWatch());
        Log(std::string("BodyProbe: conversation wheel logging ") + (WorldSync::Get().ConvWatch() ? "on" : "off"));
    }
    else if (cmd == "tpnear") {                  // "<ActorName_N>": move Shepard next to that actor (single PC)
        // v0.18.11 (WORKLIST_2026-10-23b F5.5): the host may move its Shepard in a session too (two-copy recipes); a client
        // plays a squadmate and follows the host, so it still may not move its Shepard.
        // v0.18.73 (QA 000792: W53-3's co-op Singularity had no enemy in reach): "<target> me" on a client moves the squadmate
        // it plays (its transform is the client's own to send, as in play)
        EngineBridge& eb = EngineBridge::Get();
        APawn* me = eb.PlayerPawn();
        if (arg.size() > 3 && arg.compare(arg.size() - 3, 3, " me") == 0) {
            arg.resize(arg.size() - 3);
            me = SquadManager::Get().PossessedPawn();
            // v0.18.74 (QA 000798): in a hub a client walks its own (hidden) Shepard and its body follows it; that moves
            if (!me && NetManager::Get().IsClient() && !eb.InMission()) me = eb.PlayerPawn();
            if (!me) { Log("BodyProbe: tpnear ... me: we play no squadmate now"); return; }
        } else if (NetManager::Get().IsClient()) {
            Log("BodyProbe: tpnear refused (a client in a session moves only its squadmate: tpnear <target> me)");
            return;
        }
        if (arg.empty()) { Log("BodyProbe: tpnear: no name"); return; }
        UObject* target = nullptr;
        float scale = 1.0f;
        if (arg == "nearest" && me) {   // v0.18.4 (D1 probes): the nearest live pawn outside the party, from ~600 units
            float bestD = 1e12f;
            // v0.21.122 (003490: tag=SFXPawn_Trooper matched 7 here, the host has 6): on a client, host enemies only, as face nearest
            if (NetManager::Get().IsClient()) {
                if (UObject* h = RecipeSteps::NearestHostEnemy()) { target = h; bestD = (eb.Location(static_cast<AActor*>(h)) - eb.Location(me)).Size(); }
            } else
            for (APawn* p : eb.CollectPawns()) {
                if (p == me || eb.FNameToString(eb.TagOf(p)).rfind("hench_", 0) == 0 || eb.IsDownOrDead(p)) continue;
                const float d = (eb.Location(p) - eb.Location(me)).Size();
                if (d < bestD) { bestD = d; target = p; }
            }
            scale = 5.0f;
            if (target) Log("BodyProbe: tpnear nearest = " + eb.NameWithNumber(target) + " (" + std::to_string(static_cast<int>(bestD)) + " units away)");
            // v0.18.10 (WORKLIST_2026-10-23 B9): 000218 had no enemy spawned yet and fell through to a name search
            else { Log("BodyProbe: tpnear nearest: no live pawn outside the party in this world yet (enemies not spawned?)"); return; }
        }
        // C10 (WORKLIST_2026-10-22b): names repeat across streaming levels (SFXStuntActor_7 is Traynor in
        // BioD_Nor_001Global and someone else elsewhere): "tag=<tag>" or a full path (with a '.') picks one exactly.
        int matches = 0;
        if (!target && me) target = FindActorArg(arg, &matches);   // v0.18.28: shared with face/use
        if (!target) { Log("BodyProbe: tpnear: no actor " + arg + " in this world"); return; }
        if (matches > 1) Log("BodyProbe: tpnear: " + std::to_string(matches) + " actors match '" + arg + "'; using " + eb.FullPath(target) +
                             " (give tag=<tag> or the full path for another)");
        const FVector at = eb.Location(target);
        const float offs[][3] = { {120, 0, 60}, {-120, 0, 60}, {0, 120, 60}, {0, -120, 60}, {85, 85, 60}, {-85, 85, 60}, {85, -85, 60},
                                  {-85, -85, 60}, {0, 0, 120}, {200, 0, 100} };
        // v0.21.124 (003502: the spot taken was in mid-air, Liara fell): a spot needs a floor within 400 units below it (a world
        // trace down); the first accepted spot is kept, with a warning, only when none has one
        // v0.21.127 (003511/003514: the spot was behind cover): a spot with a floor whose line to the target (world geometry,
        // from 60 up) is clear wins; else the first spot with a floor, logged as blocked
        bool firstSet = false, floorSet = false;
        FVector first, floorSpot;
        FVector camLoc, camOff; FRotator camRot; float camFov = 70.0f;
        const bool haveCam = eb.GetCameraPOV(camLoc, camRot, camFov);
        const double camYaw = camRot.Yaw * (6.283185307179586 / 65536.0);
        if (haveCam) camOff = camLoc - eb.Location(me);
        for (auto& o : offs) {
            const FVector spot(at.X + o[0] * scale, at.Y + o[1] * scale, at.Z + o[2]);
            Parms::SetLocation loc{ { spot.X, spot.Y, spot.Z }, 0, 0 };
            eb.Call(me, "SetLocation", "Actor", &loc);
            if (!loc.ReturnValue) continue;
            Parms::ActorTrace down{};
            down.TraceStart = { spot.X, spot.Y, spot.Z };
            down.TraceEnd = { spot.X, spot.Y, spot.Z - 400.0f };
            down.bTraceActors = 0;
            // me3-qa 003704 (BioP_SPNov): the spot's "floor" stopped a zero-width line but not a body, and Garrus fell through it.
            // A box as the trace (Extent) hits only what holds a pawn; a hit at the start is a spot inside something, not a floor
            down.Extent = { 20.0f, 20.0f, 20.0f };
            const bool floor = eb.Call(me, "Trace", "Actor", &down) && down.ReturnValue && down.HitLocation.Z < spot.Z - 1.0f;
            if (!floor) { if (!firstSet) { firstSet = true; first = spot; } continue; }
            // v0.21.130 (me3-qa 003528: a clear world line from +60, yet shoot clear found nothing): also a trace with actors from
            // where the camera will be (its offset from the body now, turned to face the target), as shoot clear traces it
            bool camClear = true;
            if (scale > 1.0f && haveCam) {
                const double ty = std::atan2(at.Y - spot.Y, at.X - spot.X), dy = ty - camYaw;
                const FVector eye(spot.X + static_cast<float>(camOff.X * std::cos(dy) - camOff.Y * std::sin(dy)),
                                  spot.Y + static_cast<float>(camOff.X * std::sin(dy) + camOff.Y * std::cos(dy)), spot.Z + camOff.Z);
                const FVector to = at - eye;
                const float dist = to.Size();
                if (dist > 1.0f) camClear = RecipeSteps::SightHeight(eye + to * (std::min((spot - eye).Size() + 60.0f, dist * 0.5f) / dist), target, true) >= 0;
            }
            if (scale > 1.0f && (!camClear || RecipeSteps::SightHeight(spot + FVector(0.0f, 0.0f, 60.0f), target, false) < 0)) {
                if (!floorSet) { floorSet = true; floorSpot = spot; }
                continue;
            }
            char line[200];
            snprintf(line, sizeof(line), "BodyProbe: tpnear %s: moved to (%.0f, %.0f, %.0f)%s", arg.c_str(), spot.X, spot.Y, spot.Z,
                     scale > 1.0f ? ", a clear line to it" : "");
            Log(line);
            Log("BodyProbe: tpnear: facing it: " + FaceActor(target));   // v0.18.28 (A4: 000399 left Shepard facing a wall)
            return;
        }
        if (floorSet) {
            Parms::SetLocation loc{ { floorSpot.X, floorSpot.Y, floorSpot.Z }, 0, 0 };
            eb.Call(me, "SetLocation", "Actor", &loc);
            char line[220];
            snprintf(line, sizeof(line), "BodyProbe: tpnear %s: moved to (%.0f, %.0f, %.0f); no spot has a clear line to it (cover in the way)",
                     arg.c_str(), floorSpot.X, floorSpot.Y, floorSpot.Z);
            Log(line);
            Log("BodyProbe: tpnear: facing it: " + FaceActor(target));
            return;
        }
        if (firstSet) {
            Parms::SetLocation loc{ { first.X, first.Y, first.Z }, 0, 0 };
            eb.Call(me, "SetLocation", "Actor", &loc);
            char line[240];
            snprintf(line, sizeof(line), "BodyProbe: tpnear %s: moved to (%.0f, %.0f, %.0f), WARNING: no floor within 400 units under any spot "
                     "(it will fall)", arg.c_str(), first.X, first.Y, first.Z);
            Log(line);
            Log("BodyProbe: tpnear: facing it: " + FaceActor(target));
            return;
        }
        Log("BodyProbe: tpnear " + arg + ": every spot was refused");
    }
    else if (cmd == "tpback") {                  // v0.21.3 (QA 001331): "<units> [me]": straight back from where we face
        // a far-away client for the airlock pull: "tpback 1400 me" moves the body a client plays (as tpnear ... me); the log
        // names where it landed and, on a client, how far that is from the host's Shepard
        EngineBridge& eb = EngineBridge::Get();
        APawn* me = eb.PlayerPawn();
        if (arg.size() > 3 && arg.compare(arg.size() - 3, 3, " me") == 0) {
            arg.resize(arg.size() - 3);
            me = SquadManager::Get().PossessedPawn();
            if (!me && NetManager::Get().IsClient() && !eb.InMission()) me = eb.PlayerPawn();
            if (!me) { Log("BodyProbe: tpback ... me: we play no squadmate now"); return; }
        } else if (NetManager::Get().IsClient()) {
            Log("BodyProbe: tpback refused (a client in a session moves only its squadmate: tpback <units> me)");
            return;
        }
        const float units = static_cast<float>(atof(arg.c_str()));
        if (!me || units <= 0.0f || units > 20000.0f) { Log("BodyProbe: tpback <units> [me]"); return; }
        const FVector at = eb.Location(me);
        const double yaw = eb.Rotation(me).Yaw * (6.283185307179586 / 65536.0);
        for (float extra : { 0.0f, 300.0f, 600.0f, -300.0f }) {
            const float d = units + extra;
            if (d <= 0.0f) continue;
            const FVector to(at.X - static_cast<float>(std::cos(yaw) * d), at.Y - static_cast<float>(std::sin(yaw) * d), at.Z + 20.0f);
            Parms::SetLocation loc{ { to.X, to.Y, to.Z }, 0, 0 };
            eb.Call(me, "SetLocation", "Actor", &loc);
            if (!loc.ReturnValue) continue;
            char line[200];
            snprintf(line, sizeof(line), "BodyProbe: tpback %.0f: moved to (%.0f, %.0f, %.0f)", d, to.X, to.Y, to.Z);
            std::string s = line;
            TransformSample hs;
            if (NetManager::Get().IsClient() && SquadManager::Get().RemoteSample(0, hs)) {
                const FVector host(hs.pos[0], hs.pos[1], hs.pos[2]);
                s += ", " + std::to_string(static_cast<int>((to - host).Size())) + " units from the host's Shepard";
            }
            Log(s);
            return;
        }
        Log("BodyProbe: tpback " + arg + ": every spot was refused");
    }
    else if (cmd == "tpto") {                    // C10: "x y z": move Shepard there (single PC)
        EngineBridge& eb = EngineBridge::Get();
        APawn* me = eb.PlayerPawn();
        const bool own = arg.size() > 3 && arg.compare(arg.size() - 3, 3, " me") == 0;   // v0.21.282: as tpnear .. me, in a session too
        if (own && NetManager::Get().IsClient()) me = SquadManager::Get().PossessedPawn();
        if (!own && NetManager::Get().IsActive()) { Log("BodyProbe: tpto refused (session active; tpto <x> <y> <z> me moves the body we play)"); return; }
        if (own && !me) { Log("BodyProbe: tpto ... me: we play no squadmate now"); return; }
        float x = 0, y = 0, z = 0;
        if (!me || sscanf(arg.c_str(), "%f %f %f", &x, &y, &z) != 3) { Log("BodyProbe: tpto <x> <y> <z>"); return; }
        Parms::SetLocation loc{ { x, y, z }, 0, 0 };
        eb.Call(me, "SetLocation", "Actor", &loc);
        char line[160];
        snprintf(line, sizeof(line), "BodyProbe: tpto (%.0f, %.0f, %.0f): %s", x, y, z, loc.ReturnValue ? "moved" : "refused (blocked there?)");
        Log(line);
    }
    else if (cmd == "unity" || cmd == "unitywatch") {   // v0.5.0 medi-gel/ragdoll probe: "unity <op> [tag]", "unitywatch [tag]"
        if (NetManager::Get().IsActive()) { Log("BodyProbe: unity refused (session active)"); return; }
        int op = 0;
        std::string tag = arg;
        if (cmd == "unity") {
            std::istringstream ss(arg);
            ss >> op;
            tag.clear();
            ss >> tag;
        }
        APawn* target = FindPawnByTag(tag);
        if (cmd == "unitywatch") {
            m_unityWatch = (m_unityWatch == target) ? nullptr : target;
            Log(std::string("BodyProbe: unitywatch ") + (m_unityWatch ? "on " + EngineBridge::Get().NameWithNumber(m_unityWatch) : "off"));
            return;
        }
        Log("BodyProbe: unity " + std::to_string(op) + ": " + SquadManager::Get().ProbeUnity(target, op));
    }
    else if (cmd == "convreply") {
        // v0.18.17 (WORKLIST_2026-10-25b M1): the host may answer its own wheel in a session (its pick goes to the clients as a
        // normal host choice); a client's wheel belongs to the host's conversation, so it is refused there only
        if (NetManager::Get().IsClient() || arg.empty()) { Log("BodyProbe: convreply refused (" + std::string(arg.empty() ? "no index" : "on a client: the host picks") + ")"); return; }
        WorldSync::Get().ProbeReply(std::atoi(arg.c_str()));
    }
    else if (cmd == "newgame") RecipeSteps::Get().NewGame(arg);         // v0.21.223 (me3-qa's Earth plan): "[m|f]" at the main menu
    else if (cmd == "charcreate") RecipeSteps::Get().CharCreate(arg);   // v0.21.223: "iconic [class] [gametype] [bonus]"
    else if (cmd == "convauto") WorldSync::Get().ProbeConvAuto(Lower(arg));   // v0.21.223: "on [seconds] [position]" | "off"
    else if (cmd == "convclick") WorldSync::Get().ProbeConvClick(Lower(arg));   // v0.21.220 (me3-qa): "investigate|return|<n>", host
    else if (cmd == "voteraw") WorldSync::Get().ProbeVoteRaw(arg);              // v0.21.220: "<reply> [<conversation> <entry>]", client
    else if (cmd == "vote") WorldSync::Get().ProbeVote(std::atoi(arg.c_str()));   // v0.21.51 (me3-qa: V2150-1): Ctrl+n
    else if (cmd == "kfire") {
        if (NetManager::Get().IsActive() || arg.empty()) { Log("BodyProbe: kfire refused (session active or no filter)"); return; }
        KismetSync::Get().FireLocal(arg);
    }
    else if (cmd == "orbit") {                   // "[radius] [speed]": toggles; body circles Shepard's spot
        EngineBridge& eb = EngineBridge::Get();
        if (m_orbit) { m_orbit = false; Log("BodyProbe: orbit off"); return; }
        if (!m_body || eb.IsPendingKill(m_body) || !eb.PlayerPawn()) { Log("BodyProbe: orbit: no body (adopt first)"); return; }
        float r = 300.0f, sp = 250.0f;
        std::sscanf(arg.c_str(), "%f %f", &r, &sp);
        m_orbitRadius = r; m_orbitSpeed = sp;
        if (m_follow) ToggleFollow();
        if (m_bodyAdopted && m_bodyIsPawn && !m_aiDisabledByUs) m_aiDisabledByUs = eb.SetAIEnabled(m_body, false);
        const FVector me = eb.Location(eb.PlayerPawn());
        const FRotator rot = eb.Rotation(eb.PlayerPawn());
        const double yaw = rot.Yaw * (6.283185307179586 / 65536.0);
        m_orbitCenter = FVector(me.X + static_cast<float>(std::cos(yaw) * (r + 250.0f)),
                                me.Y + static_cast<float>(std::sin(yaw) * (r + 250.0f)), me.Z);
        m_orbitAngle = 0; m_orbitLastMs = EngineBridge::NowMs(); m_orbitLogMs = 0;
        m_orbit = true;
        Log("BodyProbe: orbit on: radius " + std::to_string(static_cast<int>(r)) + ", speed " + std::to_string(static_cast<int>(sp)) +
            ", centre in front of Shepard");
    }
    else if (cmd == "puppetmode") {              // bits: 1 force walking physics, 2 engine acceleration, 4 Actor.Move
        EngineBridge::Get().SetPuppetMode(std::atoi(arg.c_str()));
        Log("BodyProbe: puppet mode " + std::to_string(EngineBridge::Get().PuppetMode()));
    }
    else if (cmd == "weapons") {
        EngineBridge& eb = EngineBridge::Get();
        for (APawn* p : eb.CollectPawns()) {
            if (!SquadManager::Get().IsPartyPawn(p)) continue;
            Log("BodyProbe: " + eb.NameWithNumber(p) + " holds '" + eb.WeaponClassName(p) + "'; on the body: " + WeaponsOnBody(p));   // v0.21.236
        }
    }
    else if (cmd == "equip") {                   // "<weaponClass>": on the adopted body, else our pawn
        EngineBridge& eb = EngineBridge::Get();
        APawn* target = (m_body && m_bodyIsPawn) ? m_body : eb.PlayerPawn();
        Log(std::string("BodyProbe: equip ") + arg + " on " + eb.NameWithNumber(target) + " -> " +
            (eb.EquipWeaponByClass(target, arg) ? "ok" : "not in inventory"));
    }
    else if (cmd == "fulldump") {               // "on" | "off" (v0.21.179, E4117-4): a crash also writes a full-memory dump (~6 GB)
        const bool want = Lower(arg) == "on";
        const bool is = CrashDump::SetFullCrashDump(want);
        Log(std::string("FULLDUMP ") + (is ? "ON: a crash also writes <time>.full.dmp, then <time>.full.crash.txt"
                                           : want ? "REFUSED: under 16 GB free on the logs' disk, or no dbghelp" : "OFF"));
    }
    else if (cmd == "quit") {                   // clean exit between probe builds (any map, no session)
        if (NetManager::Get().IsActive()) {
            if (Lower(arg) != "force") { Log("BodyProbe: quit refused: co-op session active (quit force leaves first)"); return; }
            NetManager::Get().Disconnect();       // v0.11.1: "quit force" for the two-PC watcher
            Log("BodyProbe: quit force: left the session");
        }
        Log("BodyProbe: quit: console command 'exit'");
        EngineBridge::Get().ExecuteConsoleCommand(L"exit");
    }
    else Log("BodyProbe: command file: unknown command '" + cmd + "'");
}

// ---------------------------------------------------------------------------
// Experiment #1 (run 8): in missions squadmates are pawns placed by their own BioH_* level
// packages, streamed in by the game. WorldSync caps its list at 96 (both PCs reported exactly
// 96 on BioP_Nor), so read WorldInfo.StreamingLevels directly and look for BioH_* entries.
// ---------------------------------------------------------------------------
std::string BodyProbe::DescribeStreaming(UObject* lvl) {
    EngineBridge& eb = EngineBridge::Get();
    const uint32_t f = Field<uint32_t>(lvl, LevelStreaming_Flags);
    const bool loaded = Field<UObject*>(lvl, LevelStreaming_LoadedLevel) != nullptr;
    std::string out = eb.FNameToString(Field<FNameRaw>(lvl, LevelStreaming_PackageName)) +
        " | " + eb.Name(eb.ClassOf(lvl)) +
        " | loaded=" + (loaded ? "1" : "0") +
        " visible=" + ((f & LevelStreaming_bIsVisible) ? "1" : "0") +
        " shouldLoad=" + ((f & LevelStreaming_bShouldBeLoaded) ? "1" : "0") +
        " shouldShow=" + ((f & LevelStreaming_bShouldBeVisible) ? "1" : "0") +
        " pending=" + ((f & LevelStreaming_bHasLoadRequestPending) ? "1" : "0");
    return out;
}

void BodyProbe::ListStreamingLevels(const std::string& filter) {
    // v0.18.25b (Cowork WORKLIST_0540 R1: `levels` was refused in a session, so S5's marks couldn't be read): reading only,
    // so it runs in a session too
    EngineBridge& eb = EngineBridge::Get();
    if (!eb.InGame() || !eb.WorldSettled() || !eb.WorldInfo()) { Log("BodyProbe: List levels: load a save and wait for the world to settle"); return; }
    auto& levels = Field<TArray<UObject*>>(eb.WorldInfo(), WorldInfo_StreamingLevels);
    if (!levels.Data || levels.Count <= 0) { m_status = "List levels: WorldInfo.StreamingLevels is empty."; Log("BodyProbe: " + m_status); return; }
    const int n = std::min(levels.Count, 4096);
    const std::string want = Lower(filter);
    Log("BodyProbe: ---- WorldInfo.StreamingLevels on " + eb.MapName() + ": " + std::to_string(levels.Count) +
        " entries (WorldSync caps at 96)" + (want.empty() ? "" : ", filter '" + filter + "'") + " ----");
    int bioh = 0, loaded = 0, visible = 0, shown = 0;
    std::string biohNames;
    for (int i = 0; i < n; ++i) {
        UObject* lvl = levels.Data[i];
        if (!lvl) continue;
        const std::string name = eb.FNameToString(Field<FNameRaw>(lvl, LevelStreaming_PackageName));
        const std::string lname = Lower(name);
        const bool isBioH = lname.rfind("bioh_", 0) == 0;
        const uint32_t f = Field<uint32_t>(lvl, LevelStreaming_Flags);
        if (Field<UObject*>(lvl, LevelStreaming_LoadedLevel)) ++loaded;
        if (f & LevelStreaming_bIsVisible) ++visible;
        if (isBioH) { ++bioh; if (biohNames.size() < 400) biohNames += (biohNames.empty() ? "" : ", ") + name; }
        if (!want.empty() && lname.find(want) == std::string::npos && !isBioH) continue;
        ++shown;
        Log(std::string("BodyProbe:   [") + std::to_string(i) + "]" + (i >= 96 ? " (past cap)" : "") +
            (isBioH ? " [BioH] " : " ") + DescribeStreaming(lvl) +
            // v0.18.24 (overnight O2): the S5 hold's view of it
            (Field<UObject*>(lvl, LevelStreaming_LoadedLevel) && WorldSync::Get().StoodIn(Field<UObject*>(lvl, LevelStreaming_LoadedLevel), EngineBridge::NowMs())
                 ? " [we stand in it, or did < 15 s ago: the host's streaming won't hide it]" : ""));
    }
    m_status = "List levels: " + std::to_string(levels.Count) + " streaming levels (" + std::to_string(loaded) +
               " loaded, " + std::to_string(visible) + " visible), " + std::to_string(bioh) + " BioH_*" +
               (biohNames.empty() ? "" : ": " + biohNames) + ". " + std::to_string(shown) + " logged.";
    Log("BodyProbe: " + m_status);
}

void BodyProbe::StreamLevelIn(const std::string& name) {
    EngineBridge& eb = EngineBridge::Get();
    // v0.18.75 (QA 000803: `stream BioH_SelectGUI` did nothing on a host in a session, so V74-1's squad screen never came): the
    // host may stream a level in a session (its world is the truth); a client still may not
    const bool hostOk = NetManager::Get().IsHost() && eb.InGame() && eb.WorldSettled();
    if (!hostOk && !Ready("Stream level in")) return;
    // v0.18.85 (QA 000904: the host's stream logged "requested" and no check after it): only Ready() moved the probe's world
    // epoch, and CheckStreamedLevel drops its checks on a stale one; the host's path now resets it too
    if (hostOk && eb.WorldEpoch() != m_epoch) (void)Ready("Stream level in");
    auto& levels = Field<TArray<UObject*>>(eb.WorldInfo(), WorldInfo_StreamingLevels);
    const std::string want = Lower(name);
    UObject* found = nullptr;
    for (int i = 0; levels.Data && i < std::min(levels.Count, 4096); ++i) {
        UObject* lvl = levels.Data[i];
        if (lvl && Lower(eb.FNameToString(Field<FNameRaw>(lvl, LevelStreaming_PackageName))) == want) { found = lvl; break; }
    }
    if (!found) {
        m_status = "Stream level in: '" + name + "' is not in WorldInfo.StreamingLevels (List levels first).";
        Log("BodyProbe: " + m_status);
        return;
    }
    Log("BodyProbe: before: " + DescribeStreaming(found));
    m_streamWantLoaded = true;
    Parms::LevelStreamingStatusChanged p{ found, 1u, 1u, 0u };
    const bool called = eb.Call(eb.PC(), "LevelStreamingStatusChanged", "PlayerController", &p);
    m_streamLevel = found;
    m_streamLevelName = name;
    m_streamChecks = 0;
    m_streamCheckAtMs = EngineBridge::NowMs() + 1000.0;
    m_status = "Stream level in " + name + ": " + (called ? "requested; checking every second for 10 s" : "call FAILED");
    Log("BodyProbe: " + m_status);
}

void BodyProbe::CheckStreamedLevel() {
    EngineBridge& eb = EngineBridge::Get();
    m_streamCheckAtMs = 0;
    if (!m_streamLevel || eb.WorldEpoch() != m_epoch) return;
    ++m_streamChecks;
    const bool loaded = Field<UObject*>(m_streamLevel, LevelStreaming_LoadedLevel) != nullptr;
    const bool visible = (Field<uint32_t>(m_streamLevel, LevelStreaming_Flags) & LevelStreaming_bIsVisible) != 0;
    Log("BodyProbe: +" + std::to_string(m_streamChecks) + " s: " + DescribeStreaming(m_streamLevel));
    if ((m_streamWantLoaded ? (loaded && visible) : !loaded) || m_streamChecks >= 10) {
        UClass* hench = eb.FindClass("SFXPawn_Henchman");
        int henchPawns = 0;
        for (APawn* p : eb.CollectPawns()) {
            if (!hench || !eb.IsA(p, hench)) continue;
            ++henchPawns;
            AController* c = eb.ControllerOf(p);
            const uint32_t f25c = Field<uint32_t>(p, Actor_Flags25C);
            Log("BodyProbe:   henchman pawn " + eb.FullPath(p, 6) + " | class=" + eb.Name(eb.ClassOf(p)) +
                " | tag=" + eb.FNameToString(eb.TagOf(p)) + " | ctrl=" + (c ? eb.Name(eb.ClassOf(c)) : "None") +
                " | hidden=" + ((f25c & Actor_bHidden) ? "1" : "0") +
                " | mesh=" + (Field<UObject*>(p, Pawn_Mesh) ? "yes" : "NO"));
        }
        m_status = "Stream level in " + m_streamLevelName + ": loaded=" + (loaded ? "1" : "0") + " visible=" +
                   (visible ? "1" : "0") + " after " + std::to_string(m_streamChecks) + " s; " +
                   std::to_string(henchPawns) + " henchman pawns in PawnList. Next: Adopt henchman, or Scan.";
        Log("BodyProbe: " + m_status);
        return;
    }
    m_streamCheckAtMs = EngineBridge::NowMs() + 1000.0;
}

// What did a streamed level bring in? Walk GObjects for live Actors whose path starts with the
// package name (e.g. "BioH_Garrus_00_NC.TheWorld.PersistentLevel.*"). Run 8: the _NC level loads
// but adds no Pawn, so it must hold something else (stunt actor, Kismet, a pawn of another class).
void BodyProbe::ListLevelActors(const std::string& package) {
    if (!Ready("Level actors")) return;
    EngineBridge& eb = EngineBridge::Get();
    UClass* actorClass = eb.FindClass("Actor");
    UClass* pawnClass = eb.FindClass("Pawn");
    TArray<UObject*>* objs = eb.GObjects();
    if (!actorClass || !objs || package.empty()) { m_status = "Level actors: need a package name."; Log("BodyProbe: " + m_status); return; }
    const std::string want = Lower(package) + ".";
    int total = 0;
    std::string histogram;
    std::vector<std::pair<std::string, int>> counts;
    Log("BodyProbe: ---- actors in " + package + " ----");
    for (int32_t i = 0; i < objs->Count; ++i) {
        UObject* o = objs->Data[i];
        if (!o || !eb.IsA(o, actorClass) || eb.IsPendingKill(o)) continue;
        if (strncmp(eb.Name(o), "Default__", 9) == 0) continue;
        const std::string path = eb.FullPath(o, 6);
        if (Lower(path).rfind(want, 0) != 0) continue;
        ++total;
        const std::string cls = eb.Name(eb.ClassOf(o));
        bool found = false;
        for (auto& c : counts) if (c.first == cls) { ++c.second; found = true; break; }
        if (!found) counts.emplace_back(cls, 1);
        if (cls == "StaticMeshActor" || cls == "BlockingVolume" || cls == "PathNode" || cls == "CoverSlotMarker" || cls == "CoverLink") continue;
        if (total > 120) continue;
        FVector l = eb.Location(static_cast<AActor*>(o));
        char pos[96];
        snprintf(pos, sizeof(pos), "(%.0f, %.0f, %.0f)", l.X, l.Y, l.Z);
        const uint32_t f25c = Field<uint32_t>(o, Actor_Flags25C);
        std::string line = "BodyProbe:   " + path + " | class=" + cls +
            " | tag=" + eb.FNameToString(eb.TagOf(static_cast<AActor*>(o))) +
            " | archetype=" + eb.FullPath(Field<UObject*>(o, Object_ObjectArchetype), 16) +
            " | pos=" + pos + " | hidden=" + ((f25c & Actor_bHidden) ? "1" : "0");
        if (pawnClass && eb.IsA(o, pawnClass)) {
            AController* c = eb.ControllerOf(static_cast<APawn*>(o));
            line += std::string(" | PAWN ctrl=") + (c ? eb.Name(eb.ClassOf(c)) : "None") +
                    " mesh=" + (Field<UObject*>(o, Pawn_Mesh) ? "yes" : "NO");
        }
        Log(line);
    }
    for (auto& c : counts) histogram += c.first + "=" + std::to_string(c.second) + " ";
    m_status = "Level actors " + package + ": " + std::to_string(total) + " actors. " + histogram;
    Log("BodyProbe: " + m_status);
}

AActor* BodyProbe::FindActorByTag(const std::string& tag, bool placedOnly) {
    EngineBridge& eb = EngineBridge::Get();
    UClass* actorClass = eb.FindClass("Actor");
    TArray<UObject*>* objs = eb.GObjects();
    if (!actorClass || !objs) return nullptr;
    const std::string want = Lower(tag);
    for (int32_t i = 0; i < objs->Count; ++i) {
        UObject* o = objs->Data[i];
        if (!o || !eb.IsA(o, actorClass) || eb.IsPendingKill(o)) continue;
        if (strncmp(eb.Name(o), "Default__", 9) == 0) continue;
        if (placedOnly && Field<UObject*>(o, Actor_WorldInfo) == nullptr) continue;   // archetypes have no world
        if (o == m_body) continue;
        if (Lower(eb.FNameToString(eb.TagOf(static_cast<AActor*>(o)))) == want) return static_cast<AActor*>(o);
    }
    return nullptr;
}

void BodyProbe::AdoptActorByTag(const std::string& tag) {
    if (!Ready("Adopt tag")) return;
    EngineBridge& eb = EngineBridge::Get();
    if (m_body) { m_status = "Adopt tag: release/destroy the current body first."; return; }
    AActor* a = FindActorByTag(tag, true);
    if (!a) { m_status = "Adopt tag: no placed actor tagged '" + tag + "'."; Log("BodyProbe: " + m_status); return; }
    m_body = static_cast<APawn*>(a);
    m_bodyIsPawn = eb.IsA(a, "Pawn");
    m_bodyAdopted = true;
    m_bodyIsFullPlayerPawn = false;
    m_aiDisabledByUs = false;
    m_status = "Adopt tag: using " + eb.FullPath(a, 6) + " (" + eb.Name(eb.ClassOf(a)) + ") as the body. Try bring, then follow.";
    Log("BodyProbe: " + m_status);
    DescribeBody();
}

// A copy, so the level's own actor stays free for the game's Kismet/conversations.
void BodyProbe::SpawnCopyOfTagged(const std::string& tag) {
    if (!Ready("Spawn tag")) return;
    EngineBridge& eb = EngineBridge::Get();
    if (m_body) { m_status = "Spawn tag: destroy the current body first."; return; }
    AActor* src = FindActorByTag(tag, true);
    if (!src) { m_status = "Spawn tag: no placed actor tagged '" + tag + "' (stream its level in first)."; Log("BodyProbe: " + m_status); return; }
    UObject* arch = Field<UObject*>(src, Object_ObjectArchetype);
    if (!arch || strncmp(eb.Name(arch), "Default__", 9) == 0) arch = nullptr;   // use the class default then
    FVector at = InFrontOfPlayer(150.0f);
    FRotator rot = eb.Rotation(eb.PlayerPawn());
    rot.Yaw += 32768;                                      // face Shepard
    Parms::ActorSpawn p{};
    p.SpawnClass = eb.ClassOf(src);
    p.SpawnTag = FNameRaw{ 0, 0 };
    p.SpawnLocation = { at.X, at.Y, at.Z };
    p.SpawnRotation = { rot.Pitch, rot.Yaw, rot.Roll };
    p.ActorTemplate = arch;
    p.bNoCollisionFail = 1;
    Log("BodyProbe: Actor.Spawn(" + std::string(eb.Name(eb.ClassOf(src))) + ", template " +
        (arch ? eb.FullPath(arch, 16) : std::string("class default")) + ") copying " + eb.FullPath(src, 6));
    eb.Call(eb.PlayerPawn(), "Spawn", "Actor", &p);
    m_bodyIsFullPlayerPawn = false;
    m_bodyAdopted = false;
    Adopt(static_cast<UObject*>(p.ReturnValue), "Spawn tag");
}

void BodyProbe::BringBody() {
    if (!Ready("Bring")) return;
    EngineBridge& eb = EngineBridge::Get();
    if (!m_body || eb.IsPendingKill(m_body)) { m_status = "Bring: no body."; return; }
    const FVector before = eb.Location(m_body);
    FVector at = InFrontOfPlayer(150.0f);
    Parms::SetLocation loc{ { at.X, at.Y, at.Z }, 0, 0 };
    eb.Call(m_body, "SetLocation", "Actor", &loc);
    FRotator rot = eb.Rotation(eb.PlayerPawn());
    Parms::SetRotation r{ { 0, rot.Yaw + 32768, 0 }, 0 };
    eb.Call(m_body, "SetRotation", "Actor", &r);
    const FVector after = eb.Location(m_body);
    char line[256];
    snprintf(line, sizeof(line), "Bring: SetLocation %s; (%.0f, %.0f, %.0f) -> (%.0f, %.0f, %.0f), wanted (%.0f, %.0f, %.0f)",
             loc.ReturnValue ? "OK" : "REFUSED", before.X, before.Y, before.Z, after.X, after.Y, after.Z, at.X, at.Y, at.Z);
    m_status = line;
    Log(std::string("BodyProbe: ") + line);
}

// ---------------------------------------------------------------------------
// Run 12: animation. A stunt actor has no locomotion; Matinee drives it through AnimNodeSlots
// (SFXStuntActor.SetAnimPosition(SlotName, ...)). We find the slots of the body's instanced anim
// tree and play the squadmate's own walk/run sequences there while the puppet moves.
// ---------------------------------------------------------------------------
UObject* BodyProbe::BodyMeshComponent() {
    EngineBridge& eb = EngineBridge::Get();
    if (!m_body || eb.IsPendingKill(m_body)) return nullptr;
    if (eb.IsA(m_body, "SFXStuntActor")) return Field<UObject*>(m_body, StuntActor_BodyMesh);
    if (m_bodyIsPawn) return Field<UObject*>(m_body, Pawn_Mesh);
    return nullptr;
}

// Run 12: the instanced tree's nodes are not outered to the component, so walk it from the root
// through AnimNodeBlendBase.Children (FAnimBlendChild.Anim).
void BodyProbe::WalkTree(UObject* node, int depth, std::vector<UObject*>& seen, bool log) {
    EngineBridge& eb = EngineBridge::Get();
    if (!node || depth > 16 || seen.size() > 300) return;
    for (UObject* x : seen) if (x == node) return;
    seen.push_back(node);
    const bool isSlot = eb.IsA(node, "AnimNodeSlot");
    if (isSlot && m_slots.size() < 32) m_slots.push_back(node);
    const bool isSeq = eb.IsA(node, "AnimNodeSequence");
    if (isSeq && m_seqNodes.size() < 64) m_seqNodes.push_back(node);
    if (!m_stuntBlend && eb.IsA(node, "BioAnimNodeBlendStuntActor")) m_stuntBlend = node;
    if (log) {
        std::string line = "BodyProbe:   " + std::string(static_cast<size_t>(depth) * 2, ' ') + eb.Name(eb.ClassOf(node)) +
                           " '" + eb.FNameToString(Field<FNameRaw>(node, AnimNode_NodeName)) + "'";
        if (isSlot) line += " [slot #" + std::to_string(m_slots.size() - 1) + "]";
        if (isSeq) line += " [seq #" + std::to_string(m_seqNodes.size() - 1) + "]";
        if (eb.IsA(node, "AnimNodeBlendList")) line += " active=" + std::to_string(Field<int32_t>(node, AnimBlendList_ActiveChildIndex));
        if (isSeq)
            line += " seq=" + eb.FNameToString(Field<FNameRaw>(node, AnimNodeSequence_AnimSeqName)) +
                    (Field<UObject*>(node, AnimNodeSequence_AnimSeq) ? "" : " (unbound)");
        Log(line);
    }
    if (!eb.IsA(node, "AnimNodeBlendBase")) return;
    auto& kids = Field<TArray<uint8_t>>(node, AnimBlendBase_Children);   // element = FAnimBlendChild
    for (int i = 0; kids.Data && i < std::min(kids.Count, 64); ++i) {
        uint8_t* child = kids.Data + static_cast<size_t>(i) * AnimBlendChild_Stride;
        WalkTree(*reinterpret_cast<UObject**>(child + AnimBlendChild_Anim), depth + 1, seen, log);
    }
}

void BodyProbe::CollectSlots() {
    UObject* comp = BodyMeshComponent();
    if (comp == m_slotsFor && (!m_slots.empty() || !m_seqNodes.empty())) return;
    m_slots.clear();
    m_seqNodes.clear();
    m_stuntBlend = nullptr;
    m_slotsFor = comp;
    if (!comp) return;
    std::vector<UObject*> seen;
    WalkTree(Field<UObject*>(comp, SkelComp_Animations), 0, seen, false);
}

void BodyProbe::DumpAnimTree() {
    if (!Ready("Anim tree")) return;
    UObject* comp = BodyMeshComponent();
    if (!comp) { m_status = "Anim tree: no body mesh."; Log("BodyProbe: " + m_status); return; }
    m_slots.clear();
    m_seqNodes.clear();
    m_stuntBlend = nullptr;
    m_slotsFor = comp;
    std::vector<UObject*> seen;
    Log("BodyProbe: ---- anim tree ----");
    WalkTree(Field<UObject*>(comp, SkelComp_Animations), 0, seen, true);
    m_status = "Anim tree: " + std::to_string(seen.size()) + " nodes, " + std::to_string(m_slots.size()) + " slots, " +
               std::to_string(m_seqNodes.size()) + " sequence nodes" + (m_stuntBlend ? ", stunt blend found." : ".");
    Log("BodyProbe: " + m_status);
}

void BodyProbe::FindAnims(const std::string& args) {
    if (!Ready("Find anims")) return;
    EngineBridge& eb = EngineBridge::Get();
    std::istringstream in(args);
    std::string seqWant, setWant;
    in >> seqWant >> setWant;
    seqWant = Lower(seqWant); setWant = Lower(setWant);
    UClass* setClass = eb.FindClass("AnimSet");
    TArray<UObject*>* objs = eb.GObjects();
    if (!setClass || !objs) return;
    int sets = 0, hits = 0, lines = 0;
    for (int32_t i = 0; i < objs->Count; ++i) {
        UObject* o = objs->Data[i];
        if (!o || !eb.IsA(o, setClass) || eb.IsPendingKill(o)) continue;
        if (strncmp(eb.Name(o), "Default__", 9) == 0) continue;
        const std::string path = eb.FullPath(o, 16);
        if (!setWant.empty() && Lower(path).find(setWant) == std::string::npos) continue;
        ++sets;
        auto& seqs = Field<TArray<UObject*>>(o, AnimSet_Sequences);
        std::string line;
        int n = 0;
        for (int j = 0; seqs.Data && j < std::min(seqs.Count, 4096); ++j) {
            if (!seqs.Data[j]) continue;
            const std::string name = eb.FNameToString(Field<FNameRaw>(seqs.Data[j], AnimSequence_SequenceName));
            if (!seqWant.empty() && Lower(name).find(seqWant) == std::string::npos) continue;
            ++n; ++hits;
            if (line.size() < 400) line += (line.empty() ? "" : ", ") + name;
        }
        if (n > 0 && lines < 80) {
            ++lines;
            Log("BodyProbe:   " + path + " (" + std::to_string(seqs.Count) + " seqs, " + std::to_string(n) + " match): " + line);
        }
    }
    m_status = "Find anims '" + seqWant + "' in sets '" + setWant + "': " + std::to_string(hits) + " sequences in " +
               std::to_string(lines) + " of " + std::to_string(sets) + " sets.";
    Log("BodyProbe: " + m_status);
}

void BodyProbe::UseAnimSet(const std::string& setSubstr) {
    if (!Ready("Use anim set")) return;
    EngineBridge& eb = EngineBridge::Get();
    UObject* comp = BodyMeshComponent();
    if (!comp || setSubstr.empty()) { m_status = "Use anim set: need a body and a set name."; Log("BodyProbe: " + m_status); return; }
    UClass* setClass = eb.FindClass("AnimSet");
    TArray<UObject*>* objs = eb.GObjects();
    const std::string want = Lower(setSubstr);
    // Prefer an exact path or name match (run 14: "...hmm_ex_pistol" also matched "...PistolLadder").
    UObject* pick = nullptr;
    UObject* partial = nullptr;
    for (int32_t i = 0; objs && setClass && i < objs->Count && !pick; ++i) {
        UObject* o = objs->Data[i];
        if (!o || !eb.IsA(o, setClass) || eb.IsPendingKill(o)) continue;
        const std::string path = Lower(eb.FullPath(o, 16));
        if (path == want || Lower(eb.Name(o)) == want) pick = o;
        else if (!partial && path.find(want) != std::string::npos) partial = o;
    }
    if (!pick) pick = partial;
    if (!pick) { m_status = "Use anim set: no loaded AnimSet matches '" + setSubstr + "'."; Log("BodyProbe: " + m_status); return; }
    auto& sets = Field<TArray<UObject*>>(comp, SkelComp_AnimSets);
    for (int i = 0; i < sets.Count; ++i) if (sets.Data[i] == pick) { m_status = "Use anim set: already there."; Log("BodyProbe: " + m_status); return; }
    // We can't allocate engine memory, so append only into existing slack; otherwise replace the
    // last entry (the body is our own copy, so losing a conversation set on it is harmless).
    std::string how;
    Log("BodyProbe: body AnimSets count " + std::to_string(sets.Count) + ", capacity " + std::to_string(sets.Max));
    if (sets.Data && sets.Count < sets.Max) { sets.Data[sets.Count++] = pick; how = "appended"; }
    else if (sets.Data && sets.Count > 0) { how = "replaced " + eb.FullPath(sets.Data[sets.Count - 1], 16); sets.Data[sets.Count - 1] = pick; }
    else { m_status = "Use anim set: the body has no AnimSets array to extend."; Log("BodyProbe: " + m_status); return; }
    eb.Call(comp, "UpdateAnimations", "SkeletalMeshComponent", nullptr);
    m_slotsFor = nullptr;                        // UpdateAnimations may rebuild the tree
    m_status = "Use anim set: " + how + " -> " + eb.FullPath(pick, 16) + "; UpdateAnimations called.";
    Log("BodyProbe: " + m_status);
}

bool BodyProbe::FindSequence(const std::string& name, FNameRaw& out) {
    EngineBridge& eb = EngineBridge::Get();
    UObject* comp = BodyMeshComponent();
    if (!comp) return false;
    const std::string want = Lower(name);
    auto& sets = Field<TArray<UObject*>>(comp, SkelComp_AnimSets);
    for (int i = 0; sets.Data && i < std::min(sets.Count, 64); ++i) {
        UObject* set = sets.Data[i];
        if (!set) continue;
        auto& seqs = Field<TArray<UObject*>>(set, AnimSet_Sequences);
        for (int j = 0; seqs.Data && j < std::min(seqs.Count, 4096); ++j) {
            UObject* q = seqs.Data[j];
            if (!q) continue;
            const FNameRaw n = Field<FNameRaw>(q, AnimSequence_SequenceName);
            if (Lower(eb.FNameToString(n)) == want) { out = n; return true; }
        }
    }
    return false;
}

void BodyProbe::DumpAnims(const std::string& filter) {
    if (!Ready("Anims")) return;
    EngineBridge& eb = EngineBridge::Get();
    UObject* comp = BodyMeshComponent();
    if (!comp) { m_status = "Anims: no body mesh (spawn a body first)."; Log("BodyProbe: " + m_status); return; }
    UObject* tmpl = Field<UObject*>(comp, SkelComp_AnimTreeTemplate);
    UObject* root = Field<UObject*>(comp, SkelComp_Animations);
    Log("BodyProbe: ---- anims of " + eb.NameWithNumber(m_body) + " ----");
    Log("BodyProbe:   mesh=" + eb.FullPath(Field<UObject*>(comp, SkelComp_SkeletalMesh), 16) +
        " | animTreeTemplate=" + eb.FullPath(tmpl, 16) +
        " | animations=" + (root ? std::string(eb.Name(eb.ClassOf(root))) + " " + eb.NameWithNumber(root) : std::string("None")));
    CollectSlots();
    for (size_t i = 0; i < m_slots.size(); ++i)
        Log("BodyProbe:   slot #" + std::to_string(i) + " " + eb.FNameToString(Field<FNameRaw>(m_slots[i], AnimNode_NodeName)) +
            " (" + eb.FullPath(m_slots[i], 4) + ")");
    const std::string want = Lower(filter);
    auto& sets = Field<TArray<UObject*>>(comp, SkelComp_AnimSets);
    int total = 0, shown = 0;
    for (int i = 0; sets.Data && i < std::min(sets.Count, 64); ++i) {
        UObject* set = sets.Data[i];
        if (!set) continue;
        auto& seqs = Field<TArray<UObject*>>(set, AnimSet_Sequences);
        Log("BodyProbe:   animset " + eb.FullPath(set, 16) + ": " + std::to_string(seqs.Count) + " sequences");
        std::string line;
        for (int j = 0; seqs.Data && j < std::min(seqs.Count, 4096); ++j) {
            UObject* q = seqs.Data[j];
            if (!q) continue;
            ++total;
            const std::string n = eb.FNameToString(Field<FNameRaw>(q, AnimSequence_SequenceName));
            if (!want.empty() && Lower(n).find(want) == std::string::npos) continue;
            if (++shown > 300) continue;
            line += (line.empty() ? "" : ", ") + n;
            if (line.size() > 300) { Log("BodyProbe:     " + line); line.clear(); }
        }
        if (!line.empty()) Log("BodyProbe:     " + line);
    }
    m_status = "Anims: " + std::to_string(m_slots.size()) + " slots, " + std::to_string(sets.Count) + " anim sets, " +
               std::to_string(total) + " sequences (" + std::to_string(shown) + " match '" + filter + "').";
    Log("BodyProbe: " + m_status);
}

void BodyProbe::PlayAnim(const std::string& args) {
    if (!Ready("Play anim")) return;
    EngineBridge& eb = EngineBridge::Get();
    std::istringstream in(args);
    int slot = 0; std::string anim; float rate = 1.0f; int loop = 1;
    in >> slot >> anim >> rate >> loop;
    CollectSlots();
    if (slot < 0 || slot >= static_cast<int>(m_slots.size())) { m_status = "Play anim: no slot #" + std::to_string(slot) + " (run anims)."; Log("BodyProbe: " + m_status); return; }
    FNameRaw n{};
    if (!FindSequence(anim, n)) { m_status = "Play anim: sequence '" + anim + "' not in the body's anim sets."; Log("BodyProbe: " + m_status); return; }
    Parms::PlayCustomAnim p{ n, rate, 0.2f, 0.2f, loop ? 1u : 0u, 1u, 0.0f, 0.0f };
    eb.Call(m_slots[slot], "PlayCustomAnim", "AnimNodeSlot", &p);
    m_status = "Play anim " + anim + " on slot #" + std::to_string(slot) + ": length " + std::to_string(p.ReturnValue) + " s" +
               (p.ReturnValue > 0 ? "" : " (0 = not played)");
    Log("BodyProbe: " + m_status);
}

void BodyProbe::StopAnim() {
    EngineBridge& eb = EngineBridge::Get();
    if (!BodyMeshComponent()) return;
    CollectSlots();
    for (UObject* sl : m_slots) { Parms::StopCustomAnim p{ 0.25f }; eb.Call(sl, "StopCustomAnim", "AnimNodeSlot", &p); }
    if (m_stuntBlend) { Parms::SetActiveChild ac{ 1, 0.3f }; eb.Call(m_stuntBlend, "SetActiveChild", "AnimNodeBlendList", &ac); }
    if (!m_seqNodes.empty()) eb.Call(m_seqNodes[0], "StopAnim", "AnimNodeSequence", nullptr);
    Log("BodyProbe: stopped custom anims (" + std::to_string(m_slots.size()) + " slots" + (m_stuntBlend ? ", stunt blend -> child 1" : "") + ")");
}

void BodyProbe::SeqPlay(const std::string& args) {
    if (!Ready("Seq play")) return;
    std::istringstream in(args);
    int idx = 0; std::string anim; float rate = 1.0f; int loop = 1, child = 0;
    in >> idx >> anim >> rate >> loop >> child;
    CollectSlots();
    if (idx < 0 || idx >= static_cast<int>(m_seqNodes.size())) { m_status = "Seq play: no seq node #" + std::to_string(idx) + " (animtree)."; Log("BodyProbe: " + m_status); return; }
    FNameRaw n{};
    if (!FindSequence(anim, n)) { m_status = "Seq play: '" + anim + "' not in the body's anim sets (useanimset first)."; Log("BodyProbe: " + m_status); return; }
    const int before = m_stuntBlend ? Field<int32_t>(m_stuntBlend, AnimBlendList_ActiveChildIndex) : -1;
    const bool bound = PlayOnSeqNode(m_seqNodes[idx], n, rate, loop != 0, child);
    const int after = m_stuntBlend ? Field<int32_t>(m_stuntBlend, AnimBlendList_ActiveChildIndex) : -1;
    m_blendCheckAtMs = EngineBridge::NowMs() + 1000.0;
    m_status = "Seq play " + anim + " on seq #" + std::to_string(idx) + ": " + (bound ? "bound" : "NOT bound") +
               ", stunt blend child " + std::to_string(before) + " -> " + std::to_string(after) + " (rechecked in 1 s).";
    Log("BodyProbe: " + m_status);
}

void BodyProbe::SetWalkAnims(const std::string& args) {
    if (!Ready("Walk anims")) return;
    std::istringstream in(args);
    std::string walk, run, idle; int slot = 0;
    in >> walk >> run >> slot >> idle;
    FNameRaw w{}, r{}, i{};
    const bool okW = FindSequence(walk, w), okR = !run.empty() && FindSequence(run, r);
    m_hasIdle = !idle.empty() && FindSequence(idle, i);
    m_idleAnim = i;
    CollectSlots();
    // Stunt actors have no AnimNodeSlot (run 13); drive their 'MatineeAnim' sequence node instead.
    const bool useSeq = m_slots.empty();
    const int limit = static_cast<int>(useSeq ? m_seqNodes.size() : m_slots.size());
    if (!okW || slot < 0 || slot >= limit) {
        m_status = "Walk anims: need a known walk sequence and a node (walk " + std::string(okW ? "ok" : "not found") +
                   ", " + std::to_string(m_slots.size()) + " slots, " + std::to_string(m_seqNodes.size()) + " seq nodes).";
        Log("BodyProbe: " + m_status);
        return;
    }
    m_walkAnim = w; m_runAnim = okR ? r : w; m_walkSlot = slot; m_walkAnimsSet = true; m_animState = 0; m_walkUsesSeq = useSeq;
    if (useSeq && m_hasIdle) PlayOnSeqNode(m_seqNodes[slot], m_idleAnim, 1.0f, true, 0);
    m_status = "Walk anims: walk=" + walk + " run=" + (okR ? run : walk + " (run not found)") + " idle=" +
               (m_hasIdle ? idle : std::string("gesture branch")) + " on " + (useSeq ? "seq node #" : "slot #") + std::to_string(slot) + ".";
    Log("BodyProbe: " + m_status);
}

bool BodyProbe::PlayOnSeqNode(UObject* node, const FNameRaw& anim, float rate, bool loop, int child) {
    EngineBridge& eb = EngineBridge::Get();
    if (!node) return false;
    Parms::AnimSeqSetAnim sa{ anim };
    eb.Call(node, "SetAnim", "AnimNodeSequence", &sa);
    const bool bound = Field<UObject*>(node, AnimNodeSequence_AnimSeq) != nullptr;
    Parms::AnimSeqPlayAnim pa{ loop ? 1u : 0u, rate, 0.0f };
    eb.Call(node, "PlayAnim", "AnimNodeSequence", &pa);
    if (m_stuntBlend && child >= 0) {
        Parms::SetActiveChild ac{ child, 0.2f };
        eb.Call(m_stuntBlend, "SetActiveChild", "AnimNodeBlendList", &ac);
    }
    return bound;
}

void BodyProbe::UpdateFollowAnim(float speed) {
    if (!m_walkAnimsSet) return;
    EngineBridge& eb = EngineBridge::Get();
    CollectSlots();
    if (m_walkUsesSeq) {
        if (m_walkSlot >= static_cast<int>(m_seqNodes.size())) return;
        UObject* node = m_seqNodes[m_walkSlot];
        // Scale playback to the puppet's speed so feet roughly match ground speed.
        if (m_animState == 1) Field<float>(node, AnimNodeSequence_Rate) = std::max(0.6f, std::min(1.5f, speed / 200.0f));
        if (m_animState == 2) Field<float>(node, AnimNodeSequence_Rate) = std::max(0.7f, std::min(1.4f, speed / 450.0f));
    } else if (m_walkSlot >= static_cast<int>(m_slots.size())) return;
    // Hysteresis so the state doesn't flicker at the thresholds.
    int want = m_animState;
    if (m_animState == 0 && speed > 40.0f) want = speed > 330.0f ? 2 : 1;
    else if (m_animState == 1 && (speed < 15.0f || speed > 360.0f)) want = speed < 15.0f ? 0 : 2;
    else if (m_animState == 2 && speed < 300.0f) want = speed < 15.0f ? 0 : 1;
    if (want == m_animState) return;
    m_animState = want;
    if (m_walkUsesSeq) {
        UObject* node = m_seqNodes[m_walkSlot];
        if (want == 0 && m_hasIdle) {
            PlayOnSeqNode(node, m_idleAnim, 1.0f, true, 0);
        } else if (want == 0) {
            if (m_stuntBlend) { Parms::SetActiveChild ac{ 1, 0.3f }; eb.Call(m_stuntBlend, "SetActiveChild", "AnimNodeBlendList", &ac); }
            eb.Call(node, "StopAnim", "AnimNodeSequence", nullptr);
        } else {
            PlayOnSeqNode(node, want == 2 ? m_runAnim : m_walkAnim, 1.0f, true, 0);
        }
    } else if (want == 0) {
        Parms::StopCustomAnim p{ 0.25f };
        eb.Call(m_slots[m_walkSlot], "StopCustomAnim", "AnimNodeSlot", &p);
    } else {
        Parms::PlayCustomAnim p{ want == 2 ? m_runAnim : m_walkAnim, 1.0f, 0.2f, 0.2f, 1u, 1u, 0.0f, 0.0f };
        eb.Call(m_slots[m_walkSlot], "PlayCustomAnim", "AnimNodeSlot", &p);
    }
    char line[128];
    snprintf(line, sizeof(line), "BodyProbe: follow anim -> %s (speed %.0f)", want == 0 ? "idle" : want == 1 ? "walk" : "run", speed);
    Log(line);
}

void BodyProbe::SetFollowOffset(const std::string& args) {
    std::istringstream in(args);
    float r = m_offsetRight, b = m_offsetBack;
    in >> r >> b;
    m_offsetRight = r; m_offsetBack = b;
    m_status = "Follow offset: right " + std::to_string(static_cast<int>(r)) + ", back " + std::to_string(static_cast<int>(b)) + ".";
    Log("BodyProbe: " + m_status);
}

void BodyProbe::UnstreamLevel(const std::string& name) {
    // v0.21.164 (me3-qa 003948: refused in a session; E3934-1's repair needs a client whose own game unloads a level mid-scene)
    if (!Ready("Unstream", true)) return;
    EngineBridge& eb = EngineBridge::Get();
    if (!eb.WorldInfo() || !eb.PC()) { Log("BodyProbe: Unstream: no world or controller"); return; }
    auto& levels = Field<TArray<UObject*>>(eb.WorldInfo(), WorldInfo_StreamingLevels);
    const std::string want = Lower(name);
    for (int i = 0; levels.Data && i < std::min(levels.Count, 4096); ++i) {
        UObject* lvl = levels.Data[i];
        if (!lvl || Lower(eb.FNameToString(Field<FNameRaw>(lvl, LevelStreaming_PackageName))) != want) continue;
        m_streamWantLoaded = false;
        Parms::LevelStreamingStatusChanged p{ lvl, 0u, 0u, 0u };
        eb.Call(eb.PC(), "LevelStreamingStatusChanged", "PlayerController", &p);
        m_streamLevel = lvl;
        m_streamLevelName = name;
        m_streamChecks = 0;
        m_streamCheckAtMs = EngineBridge::NowMs() + 1000.0;
        m_status = "Unstream " + name + ": requested.";
        Log("BodyProbe: " + m_status);
        return;
    }
    m_status = "Unstream: '" + name + "' not found.";
    Log("BodyProbe: " + m_status);
}

// v0.18.106 (ME3 QA 001037: V105-1 needs a level loaded but not visible, as 200Facility was on 9 Nov): hidelevel <level>
// keeps a loaded level loaded and hides it, so its Kismet stops ticking.
void BodyProbe::HideLevel(const std::string& name) {
    EngineBridge& eb = EngineBridge::Get();
    // v0.18.107 (QA 001041): it runs in a co-op session too (V105-1 needs it on a client); a settled world is enough
    if (!eb.InGame() || !eb.WorldSettled() || !eb.WorldInfo() || !eb.PC()) {
        m_status = "Hidelevel: load a save and wait for the world to settle.";
        Log("BodyProbe: " + m_status);
        return;
    }
    auto& levels = Field<TArray<UObject*>>(eb.WorldInfo(), WorldInfo_StreamingLevels);
    const std::string want = Lower(name);
    for (int i = 0; levels.Data && i < std::min(levels.Count, 4096); ++i) {
        UObject* lvl = levels.Data[i];
        if (!lvl || Lower(eb.FNameToString(Field<FNameRaw>(lvl, LevelStreaming_PackageName))) != want) continue;
        Parms::LevelStreamingStatusChanged p{ lvl, 1u, 0u, 0u };
        eb.Call(eb.PC(), "LevelStreamingStatusChanged", "PlayerController", &p);
        m_status = "Hidelevel " + name + ": requested (loaded, not visible).";
        Log("BodyProbe: " + m_status);
        return;
    }
    m_status = "Hidelevel: '" + name + "' not found.";
    Log("BodyProbe: " + m_status);
}

struct SquadBodyDef { const char* key; const char* level; const char* tag; };
static const SquadBodyDef kSquadBodies[] = {
    { "garrus", "BioH_Garrus_00_NC", "hench_garrus" },   { "liara", "BioH_Liara_00_NC", "hench_liara" },
    { "tali", "BioH_Tali_00_NC", "hench_tali" },         { "edi", "BioH_EDI_00_NC", "hench_edi" },
    { "javik", "BioH_Prothean_00_NC", "hench_prothean" }, { "prothean", "BioH_Prothean_00_NC", "hench_prothean" },
    { "kaidan", "BioH_Kaidan_00_NC", "hench_kaidan" },   { "ashley", "BioH_Ashley_00_NC", "hench_ashley" },
    { "james", "BioH_Marine_00_NC", "hench_marine" },    { "marine", "BioH_Marine_00_NC", "hench_marine" },
};

void BodyProbe::MakeBody(const std::string& name) {
    if (!Ready("Make body")) return;
    const std::string key = Lower(name);
    const SquadBodyDef* def = nullptr;
    for (const auto& d : kSquadBodies) if (key == d.key) def = &d;
    if (!def) { m_status = "Make body: unknown squadmate '" + name + "'."; Log("BodyProbe: " + m_status); return; }
    if (m_follow) ToggleFollow();
    if (m_body) DestroyBody();
    m_mbName = def->key;
    m_mbTag = def->tag;
    m_mbStartMs = EngineBridge::NowMs();
    m_mbDeadlineMs = m_mbStartMs + 10000.0;
    m_streamLevel = nullptr;
    StreamLevelIn(def->level);                   // sets m_streamLevel (already-loaded levels are fine)
    m_mbStage = m_streamLevel ? 1 : 0;
    if (!m_streamLevel) { m_status = "Make body " + m_mbName + ": level " + def->level + " not found."; Log("BodyProbe: " + m_status); }
}

// v0.21.87: downcopy's hold. Ends at its time, when the copy is up again (Unity, a scene), or with its world; m_bCanResurrect
// goes back on, and a copy still down gets the game's end-of-combat Resurrect.
void BodyProbe::TickDownHold() {
    EngineBridge& eb = EngineBridge::Get();
    APawn* p = m_downHold;
    const bool live = m_downHoldEpoch == eb.WorldEpoch() && eb.IsLiveObject(p) && !eb.IsPendingKill(p);
    const bool down = live && eb.IsDownOrDead(p);
    if (live && down && EngineBridge::NowMs() < m_downHoldUntilMs) return;
    if (live && eb.IsLiveObject(m_downHoldAI) && eb.ControllerOf(p) == m_downHoldAI) Field<uint32_t>(m_downHoldAI, SFXAICore_Flags828) |= SFXAICore_bCanResurrect;
    std::string what = !live ? "its world or pawn is gone" : !down ? "it is up again (revived)" : "the hold is over";
    if (live && down) {
        Parms::Resurrect rr{ 1.0f, 0, 0 };
        const bool ok = eb.Call(p, "Resurrect", "SFXPawn_Henchman", &rr);
        what += std::string("; Resurrect(1.0) ") + (!ok ? "FAILED" : rr.ReturnValue ? "called, up" : "refused");
    }
    Log("BodyProbe: downcopy: hold ended for " + (live ? eb.NameWithNumber(p) : std::string("the copy")) + ": " + what);
    m_downHold = nullptr;
    m_downHoldAI = nullptr;
    m_downHoldUntilMs = 0;
}

void BodyProbe::TickMakeBody() {
    EngineBridge& eb = EngineBridge::Get();
    if (m_mbStage != 1 || eb.WorldEpoch() != m_epoch || !m_streamLevel) { m_mbStage = 0; return; }
    const bool loaded = Field<UObject*>(m_streamLevel, LevelStreaming_LoadedLevel) != nullptr;
    const bool visible = (Field<uint32_t>(m_streamLevel, LevelStreaming_Flags) & LevelStreaming_bIsVisible) != 0;
    if (!(loaded && visible)) {
        if (EngineBridge::NowMs() > m_mbDeadlineMs) {
            m_mbStage = 0;
            m_status = "Make body " + m_mbName + ": level did not load within 10 s.";
            Log("BodyProbe: " + m_status);
        }
        return;
    }
    m_mbStage = 0;
    SpawnCopyOfTagged(m_mbTag);
    if (!m_body) { m_status = "Make body " + m_mbName + ": spawn failed. " + m_status; Log("BodyProbe: " + m_status); return; }
    // Locomotion: the player's own exploration set is loaded on the Normandy (HMM skeleton; the
    // game itself puts HMM gesture sets on squadmates, run 12). Females: no HMF set is loaded.
    const char* sets[] = { "MY_DYN_HMM_EX_Pistol", "G_DYN_HMM_EX_Pistol", "BIOG_HMM_EX_A.HMM_EX_Pistol" };
    FNameRaw probe{};
    for (const char* set : sets) {
        if (FindSequence("EX_Walk", probe)) break;
        UseAnimSet(set);
    }
    SetWalkAnims("EX_Walk EX_Run 0 EX_Idle");
    if (!m_follow) ToggleFollow();
    char line[200];
    snprintf(line, sizeof(line), "Make body %s: ready in %.0f ms (walk anims %s, follow %s).", m_mbName.c_str(),
             EngineBridge::NowMs() - m_mbStartMs, m_walkAnimsSet ? "on" : "OFF", m_follow ? "on" : "OFF");
    m_status = line;
    Log(std::string("BodyProbe: ") + line);
}

void BodyProbe::AdoptHenchmanPawn() {
    if (!Ready("Adopt henchman")) return;
    EngineBridge& eb = EngineBridge::Get();
    if (m_body) { m_status = "Adopt henchman: release/destroy the current body first."; return; }
    UClass* hench = eb.FindClass("SFXPawn_Henchman");
    APawn* pick = nullptr;
    for (APawn* p : eb.CollectPawns())
        if (hench && p != eb.PlayerPawn() && eb.IsA(p, hench)) { pick = p; break; }
    if (!pick) {
        m_status = "Adopt henchman: no SFXPawn_Henchman in PawnList (stream a BioH_* level in first).";
        Log("BodyProbe: " + m_status);
        return;
    }
    m_body = pick;
    m_bodyIsPawn = true;
    m_bodyAdopted = true;
    m_bodyIsFullPlayerPawn = false;
    m_aiDisabledByUs = false;
    m_status = "Adopt henchman: using " + eb.NameWithNumber(pick) + " as the body. Try Follow me.";
    Log("BodyProbe: " + m_status);
    DescribeBody();
}


// ---------------------------------------------------------------------------
// v0.10.3 prologue probes (Cowork D4/D5)
// ---------------------------------------------------------------------------
static std::string PowerList(APawn* p) {
    EngineBridge& eb = EngineBridge::Get();
    UObject* pm = Field<UObject*>(p, BioPawn_PowerManager);
    if (!pm) return "no power manager";
    const auto& list = Field<TArray<UObject*>>(pm, PowerManager_Powers);
    std::string s;
    for (int i = 0; list.Data && i < std::min(list.Count, 32); ++i)
        if (list.Data[i]) s += (s.empty() ? "" : ", ") + eb.FNameToString(Field<FNameRaw>(list.Data[i], PowerAction_PowerName));
    return s.empty() ? "none" : s;
}

// D4: a henchman streamed in by hand (James on Earth) has no weapons or powers. Run the game's own
// SFXPawn_Henchman.InitializeHenchman(level) (save record, default weapons, level-up, power state) and log
// what it carries before and after.
void BodyProbe::ProbeArmHench(const std::string& args) {
    EngineBridge& eb = EngineBridge::Get();
    std::istringstream in(args);
    std::string tag;
    int level = 0;
    in >> tag >> level;
    APawn* p = FindPawnByTag(tag);
    if (!p || p == eb.PlayerPawn() || !eb.IsA(p, "SFXPawn_Henchman")) { Log("BodyProbe: armhench <tag> [level]: no henchman '" + tag + "'"); return; }
    if (level <= 0) {   // default: Shepard's level
        APawn* shep = eb.PlayerPawn();
        level = shep && eb.IsA(shep, "SFXPawn_PlayerParty") ? Field<int32_t>(shep, PlayerParty_CharacterLevel) : 1;
        level = std::max(1, std::min(level, 60));
    }
    Log("BodyProbe: armhench " + eb.NameWithNumber(p) + " before: weapon " + eb.WeaponClassName(p) + "; powers " + PowerList(p));
    SquadUpgrade::Get().ProbeLoadout(tag);   // record vs live inventory
    Parms::InitializeHenchman ih{ level };
    const bool ok = eb.Call(p, "InitializeHenchman", "SFXPawn_Henchman", &ih);
    Log("BodyProbe: armhench " + eb.NameWithNumber(p) + " InitializeHenchman(" + std::to_string(level) + ") " + (ok ? "ran" : "FAILED") +
        "; after: weapon " + eb.WeaponClassName(p) + "; powers " + PowerList(p) + ". Next: tpsquad " + tag + " to bring it over");
    SquadUpgrade::Get().ProbeLoadout(tag);
}

// D5: archetypes of a filter that are loaded right now (pawn archetypes, not spawned actors), e.g.
// "archetypes soldier" on the prologue to find a friendly Alliance soldier for a player-3 stand-in.
void BodyProbe::ProbeArchetypes(const std::string& filter) {
    EngineBridge& eb = EngineBridge::Get();
    TArray<UObject*>* objs = eb.GObjects();
    UClass* pawnClass = eb.FindClass("Pawn");
    if (!objs || !pawnClass) return;
    std::string want = filter;
    for (char& c : want) c = static_cast<char>(tolower(static_cast<unsigned char>(c)));
    int shown = 0, total = 0;
    for (int32_t i = 0; i < objs->Count; ++i) {
        UObject* o = objs->Data[i];
        if (!o || eb.IsPendingKill(o) || strncmp(eb.Name(o), "Default__", 9) == 0 || !eb.IsA(o, pawnClass)) continue;
        if (Field<UObject*>(o, Actor_WorldInfo)) continue;          // spawned in the world, not an archetype
        std::string path = eb.FullPath(o);
        std::string low = path;
        for (char& c : low) c = static_cast<char>(tolower(static_cast<unsigned char>(c)));
        if (!want.empty() && low.find(want) == std::string::npos) continue;
        ++total;
        if (shown++ < 60) Log("BodyProbe: archetype " + path + " (" + eb.Name(eb.ClassOf(o)) + ")");
    }
    Log("BodyProbe: archetypes '" + filter + "': " + std::to_string(total) + " pawn archetypes loaded" + (total > 60 ? " (first 60 listed)" : ""));
}
} // namespace ME3Coop
