// v0.19.0: Mass Effect's (ME1) answers to the port modules (src/Game/Port/PortGame.hpp). Values and calls come from the
// LE1 SDK and the Stage 1 probe results (docs/RESEARCH_LE1.md, TESTING.md "ME1").
#include "PortGame.hpp"
#include "ClassScan.hpp"

#include <unordered_map>
#include <cmath>
#include <unordered_set>
#include <vector>
#include <algorithm>
#include <cctype>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <map>
#include <set>

#include "Core/Log.hpp"
#include "PortCombat.hpp"
#include "PortReact.hpp"
#include "PortSquad.hpp"
#include "Stage1Probe.hpp"
#include "StoreLE1.hpp"
#include "MedigelLE1.hpp"
#include "GrenadeLE1.hpp"
#include "HudArcLE1.hpp"
#include "DownPoseLE1.hpp"
#include "MakoGunnerLE1.hpp"
#include "FallGuardLE1.hpp"
#include "GalaxyLE1.hpp"
#include "GameState.hpp"
#include "Gamepad.hpp"
#include "Util/KeyNames.hpp"
#include "Network/NetManager.hpp"

namespace ME3Coop {
namespace PortGame {

using namespace Sdk;

static constexpr size_t kMemberStride = MemberData_Stride;

static std::string Lower(std::string s) {
    for (char& c : s) c = static_cast<char>(tolower(static_cast<unsigned char>(c)));
    return s;
}

// Tags: SFXGame BioSFHandler_PartySelection (PORT_LE1_LE2.md §3); confirmed in game: hench_turian, hench_quarian.
const std::vector<SquadInfo>& SquadTable() {
    static const std::vector<SquadInfo> kSquad = {
        { 1, "Ashley", "Alliance soldier", { "hench_humanfemale" } },
        { 2, "Kaidan", "Alliance sentinel", { "hench_humanmale" } },
        { 3, "Liara", "Asari scientist", { "hench_asari" } },
        { 4, "Wrex", "Krogan battlemaster", { "hench_krogan" } },
        { 5, "Garrus", "Turian C-Sec officer", { "hench_turian" } },
        { 6, "Tali", "Quarian engineer", { "hench_quarian" } },
        { 7, "Jenkins", "Eden Prime", { "hench_jenkins" } },
    };
    return kSquad;
}

const SquadInfo* Info(uint8_t id) {
    for (const auto& s : SquadTable()) if (s.id == id) return &s;
    return nullptr;
}

uint8_t IdFromName(const std::string& name) {
    const std::string n = Lower(name);
    if (n.empty()) return 0;
    char* end = nullptr;
    const long v = std::strtol(n.c_str(), &end, 10);
    if (end && *end == 0) return Info(static_cast<uint8_t>(v)) ? static_cast<uint8_t>(v) : 0;
    for (const auto& s : SquadTable()) {
        if (Lower(s.name) == n) return s.id;
        for (const char* t : s.tags) if (t && (n == t || "hench_" + n == t)) return s.id;
    }
    return 0;
}

UObject* PlayerSquad() {
    EngineBridge& eb = EngineBridge::Get();
    UObject* wi = eb.WorldInfo();
    return (wi && eb.IsA(wi, "BioWorldInfo")) ? Field<UObject*>(wi, BioWorldInfo_PlayerSquad) : nullptr;
}

std::vector<APawn*> SquadMembers() {
    std::vector<APawn*> out;
    UObject* squad = PlayerSquad();
    if (!squad) return out;
    auto& members = Field<TArray<uint8_t>>(squad, BioBaseSquad_Members);
    if (!members.Data || members.Count <= 0 || members.Count > 16) return out;
    EngineBridge& eb = EngineBridge::Get();
    for (int i = 0; i < members.Count; ++i) {
        APawn* p = Field<APawn*>(members.Data + static_cast<size_t>(i) * kMemberStride, MemberData_SquadMember);
        if (p && eb.IsLiveObject(p) && !eb.IsPendingKill(p)) out.push_back(p);
    }
    return out;
}

// ME1's hub copies share the hench_* tags (RESEARCH_LE1 B2): PortSquad only looks at squad members.
uint8_t Identify(APawn* pawn) {
    EngineBridge& eb = EngineBridge::Get();
    if (!pawn || !eb.IsA(pawn, "BioPawn")) return 0;
    const std::string tag = Lower(eb.FNameToString(eb.TagOf(pawn)));
    if (tag.rfind("hench_", 0) != 0) return 0;
    for (const auto& s : SquadTable())
        for (const char* t : s.tags) if (t && tag == t) return s.id;
    return 0;
}

bool IsPartyPawn(APawn* pawn) {
    EngineBridge& eb = EngineBridge::Get();
    if (!pawn) return false;
    if (pawn == eb.PlayerPawn()) return true;
    for (APawn* m : SquadMembers()) if (m == pawn) return true;
    return false;
}

// Run 000083: possessing Kaidan on the Normandy (a plain BioAiController, as the crew have) left ME1's game thread
// spinning (no more PlayerTick, the last frame on screen). Only a squadmate with its henchman AI qualifies, as in the
// field: on the Normandy none does, so ME1 players walk their own Shepard there.
bool IsHubSquadmate(APawn* pawn) {
    EngineBridge& eb = EngineBridge::Get();
    if (!pawn || pawn == eb.PlayerPawn() || !Identify(pawn)) return false;
    AController* c = eb.ControllerOf(pawn);
    return c && eb.IsA(c, "BioAI_Henchman");
}

bool HubBodyMode() { return true; }
bool IsHubBody(APawn* pawn) {
    EngineBridge& eb = EngineBridge::Get();
    // not one the deck hides (run 000115: Kaidan, parked elsewhere, was hidden: the host couldn't see or talk to him)
    return pawn && pawn != eb.PlayerPawn() && Identify(pawn) && eb.IsA(pawn, "BioPawn") && eb.ControllerOf(pawn) && !IsHubSquadmate(pawn) &&
           (!(Field<uint32_t>(pawn, Actor_HiddenFlags) & Actor_bHidden) || PortSquad::Get().IsPuppet(pawn));
}

// v0.20.45 (F3): the host's body on a client's screen in ME1's hubs (see PortGame.hpp)
namespace {
APawn* s_hostBody = nullptr;
uint64_t s_hostBodyEpoch = 0;
bool s_hostBodyShown = false;
UObject* s_hostBodyLitBy = nullptr;
double s_hostBodyNextTryMs = 0, s_hostBodyNextLightMs = 0;
int s_hostBodyTries = 0;
int s_hostBodyFaceTries = 0;
}

static bool HostBodyLive() {
    EngineBridge& eb = EngineBridge::Get();
    if (s_hostBody && (eb.WorldEpoch() != s_hostBodyEpoch || !eb.IsLiveObject(s_hostBody) || eb.IsPendingKill(s_hostBody))) {
        s_hostBody = nullptr; s_hostBodyShown = false; s_hostBodyLitBy = nullptr;
    }
    return s_hostBody != nullptr;
}

APawn* HostBody() { return HostBodyLive() ? s_hostBody : nullptr; }
// D2 (the user, 30 Dec ~12:29: ME1's briefings on the Normandy pull every player in, as ME2 and ME3). The levels whose talks are all briefings
// (E:\ME LE 1 Dump): 04_DS1 Meet_Captain_in_Comm_Room, 04A_DSG Post_Planet_Huddle, 04_DSG VirmireOpenMessage, 07wake_DSG AfterEdenPrime.
// The ones among ordinary talks: PortScenes::HubNearSlots
bool IsBriefingLevel(const std::string& level) {
    for (const char* l : { "BIOA_NOR10_04_DS1", "BIOA_NOR10_04A_DSG", "BIOA_NOR10_04_DSG", "BIOA_NOR10_07wake_DSG" })
        if (_stricmp(level.c_str(), l) == 0) return true;
    return false;
}

// v0.21.311 (me1-qa 003701: the host's body had the default male Shepard's head beside our custom one): the actor type carries no custom
// head. SFXSaveGame.LoadAppearance (#29297) puts it in m_oAppearanceType.m_oMorphFace, one package object (BIOG_MORPH_FACE.Player_Base_*)
// that any pawn may point to; our Shepard loaded the host's save, so the body takes ours.
static UObject* AppearanceOf(APawn* pawn) {
    EngineBridge& eb = EngineBridge::Get();
    UObject* beh = (pawn && eb.IsLiveObject(pawn) && eb.IsA(pawn, "BioPawn")) ? Field<UObject*>(pawn, BioPawn_Behavior) : nullptr;
    if (!beh || !eb.IsLiveObject(beh) || !eb.IsA(beh, "BioPawnBehavior")) return nullptr;
    UObject* look = Field<UObject*>(beh, BioActorBehavior_AppearanceType);
    return (look && eb.IsLiveObject(look) && eb.IsA(look, "BioInterface_Appearance")) ? look : nullptr;
}
// true when the body took a head it hadn't: its look must be made again
static bool TakeFace(APawn* body, APawn* shepard) {
    EngineBridge& eb = EngineBridge::Get();
    if (!body || !shepard || body == shepard) return false;
    UObject* to = AppearanceOf(body);
    UObject* from = AppearanceOf(shepard);
    if (!to || !from || to == from || eb.ClassOf(body) != eb.ClassOf(shepard)) return false;
    UObject* face = Field<UObject*>(from, Appearance_MorphFace);
    if (!face || !eb.IsLiveObject(face) || !eb.IsA(face, "BioMorphFace") || Field<UObject*>(to, Appearance_MorphFace) == face) return false;
    Field<UObject*>(to, Appearance_MorphFace) = face;
    Log("PortGame: host body: " + eb.NameWithNumber(body) + " takes our Shepard's custom head (" + eb.Name(face) + ")");
    return true;
}

static APawn* SpawnHostBody(APawn* me, const FVector& pos, const FRotator& rot) {
    EngineBridge& eb = EngineBridge::Get();
    UObject* actorType = ActorTypeOf(me);
    if (!actorType) { Log("PortGame: host body: our Shepard has no actor type; none spawned"); return nullptr; }
    UObject* arch = Field<UObject*>(me, Object_ObjectArchetype);   // never the live pawn as the template (v0.20.34: a stack overflow)
    if (arch && strncmp(eb.Name(arch), "Default__", 9) == 0) arch = nullptr;
    Parms::ActorSpawn sp{};
    sp.SpawnClass = eb.ClassOf(me);
    sp.SpawnLocation = { pos.X, pos.Y, pos.Z };
    sp.SpawnRotation = { rot.Pitch, rot.Yaw, rot.Roll };
    sp.ActorTemplate = arch;
    sp.pActorType = actorType;   // v0.20.37: ME1's Spawn takes the look from here
    sp.bNoCollisionFail = 1;
    eb.Call(me, "Spawn", "Actor", &sp);
    APawn* body = static_cast<APawn*>(sp.ReturnValue);
    if (!body) { Log("PortGame: host body: Actor.Spawn returned None"); return nullptr; }
    uint32_t& cf = Field<uint32_t>(body, Pawn_PickupFlags);
    cf = (cf & ~Pawn_bIsFemale) | (Field<uint32_t>(me, Pawn_PickupFlags) & Pawn_bIsFemale);
    UObject* beh = eb.IsA(body, "BioPawn") ? Field<UObject*>(body, BioPawn_Behavior) : nullptr;
    TakeFace(body, me);
    if (beh && eb.IsA(beh, "BioPawnBehavior")) eb.Call(beh, "ForceAppearanceUpdate", "BioPawnBehavior", nullptr);
    Field<FNameRaw>(body, Actor_Tag) = Field<FNameRaw>(eb.ClassOf(body), Object_Name);   // not our Shepard's tag
    Parms::SetCollision sc{ 0u, 0u, 0u };
    eb.Call(body, "SetCollision", "Actor", &sc);
    if (eb.ControllerOf(body) == eb.PC()) Field<AController*>(body, Pawn_Controller) = nullptr;   // a template copy can carry our PC
    SetSelectable(body, false);
    Log("PortGame: host body: " + eb.NameWithNumber(body) + " (" + eb.Name(eb.ClassOf(body)) + ", template " + (arch ? eb.Name(arch) : "class default") +
        ") spawned for the host's Shepard; it follows the host's position");
    return body;
}

// E62-1/E62-2: the copy's own env computes almost no light anywhere; a lit pawn's env lights it ("shepcopy light share", 000686)
static void LightHostBody(APawn* from) {
    EngineBridge& eb = EngineBridge::Get();
    UObject* le = (from && eb.IsLiveObject(from) && eb.IsA(from, "BioPawn")) ? Field<UObject*>(from, BioPawn_LightEnv) : nullptr;
    if (!le || !eb.IsLiveObject(le)) return;
    std::vector<UObject*> parts{ Field<UObject*>(s_hostBody, Pawn_Mesh) };
    if (eb.IsA(s_hostBody, "BioPawn")) {
        auto& arr = Field<TArray<UObject*>>(s_hostBody, BioPawn_Meshes);
        for (int i = 0; i < arr.Count && i < 16 && arr.Data; ++i) parts.push_back(arr.Data[i]);
    }
    int changed = 0;
    for (UObject* c : parts) {
        if (!c || !eb.IsLiveObject(c) || !eb.IsA(c, "PrimitiveComponent") || Field<UObject*>(c, Primitive_LightEnvironment) == le) continue;
        Parms::SetLightEnvironment sl{ le };
        if (eb.Call(c, "SetLightEnvironment", "PrimitiveComponent", &sl)) ++changed;
    }
    if (changed > 0 || le != s_hostBodyLitBy)
        Log("PortGame: host body: " + std::to_string(changed) + " parts lit by " + eb.NameWithNumber(from) + "'s " + eb.NameWithNumber(le));
    s_hostBodyLitBy = le;
}

void HostBodyTick(bool want, const FVector& pos, const FRotator& rot, const FVector& vel, APawn* lightFrom) {
    EngineBridge& eb = EngineBridge::Get();
    const bool live = HostBodyLive();
    if (eb.WorldEpoch() != s_hostBodyEpoch && !live) { s_hostBodyEpoch = eb.WorldEpoch(); s_hostBodyTries = 0; s_hostBodyNextTryMs = 0; }
    const double now = EngineBridge::NowMs();
    if (!want) {
        // v0.20.50: at the main menu the body is destroyed, not hidden (the 5 Nov session: no load from a menu world holding one worked)
        if (live) {
            std::string map = eb.MapName();
            for (char& c : map) c = static_cast<char>(tolower(static_cast<unsigned char>(c)));
            if (map == "entrymenu") {
                Parms::BoolReturn d{};
                eb.Call(s_hostBody, "Destroy", "Actor", &d);
                Log("PortGame: host body: destroyed (we are at the main menu)");
                s_hostBody = nullptr; s_hostBodyShown = false; s_hostBodyLitBy = nullptr;
                return;
            }
        }
        if (live && s_hostBodyShown) {
            Parms::SetHidden h{ 1u };
            eb.Call(s_hostBody, "SetHidden", "Actor", &h);
            s_hostBodyShown = false;
            Log("PortGame: host body: hidden");
        }
        return;
    }
    if (!live) {
        APawn* me = eb.PlayerPawn();
        if (!me || s_hostBodyTries >= 3 || now < s_hostBodyNextTryMs) return;
        ++s_hostBodyTries;
        s_hostBodyNextTryMs = now + 10000.0;
        s_hostBody = SpawnHostBody(me, pos, rot);
        s_hostBodyEpoch = eb.WorldEpoch();
        s_hostBodyShown = false; s_hostBodyLitBy = nullptr; s_hostBodyNextLightMs = 0; s_hostBodyFaceTries = 0;
        if (!s_hostBody) { if (s_hostBodyTries >= 3) Log("PortGame: host body: 3 spawns failed in this world; no host body"); return; }
    }
    if (!s_hostBodyShown) {
        Parms::SetHidden h{ 0u };
        eb.Call(s_hostBody, "SetHidden", "Actor", &h);
        s_hostBodyShown = true;
        Log("PortGame: host body: shown");
    }
    if (now >= s_hostBodyNextLightMs) {
        s_hostBodyNextLightMs = now + 1000.0;
        // v0.21.311: our Shepard's head can come after the body (its save's look is read after the spawn)
        if (s_hostBodyFaceTries < 3 && TakeFace(s_hostBody, PortSquad::Get().LocalShepard())) {
            ++s_hostBodyFaceTries;
            eb.Call(Field<UObject*>(s_hostBody, BioPawn_Behavior), "ForceAppearanceUpdate", "BioPawnBehavior", nullptr);
        }
        LightHostBody(lightFrom);
    }
    eb.ApplyPuppetTransform(s_hostBody, pos, rot, vel);
}

// RESEARCH_LE1 B5: PlayerController.Possess works as is. A squadmate our combat mirror froze (BioAI_Inactive) gets its
// own controller back first, so the hand-back returns it to its real AI.
void BeforePossess(APawn* pawn) { FallGuardLE1::OutOfVehicle(pawn); EngineBridge::Get().SetAIEnabled(pawn, true); }   // v0.20.133: out of the Mako first
void AfterHandBack(APawn*) {}
UObject* ActorTypeOf(APawn* pawn) {
    EngineBridge& eb = EngineBridge::Get();
    UObject* beh = (pawn && eb.IsA(pawn, "BioPawn")) ? Field<UObject*>(pawn, BioPawn_Behavior) : nullptr;
    return (beh && eb.IsA(beh, "BioActorBehavior")) ? Field<UObject*>(beh, BioActorBehavior_ActorType) : nullptr;
}

// v0.20.67 (ME1 QA's 000863: a stand-in geth still showed "Talk"): ME1 keeps sides on squads (BioBaseSquad.SquadFaction, a
// BioFaction class; BioPawn.FactionRelationship goes through the squads), and a spawned pawn joins none. A stand-in joins a live squad of
// ours with the host enemy's faction (BioBaseSquad.AddMember), never the player's squad.
static std::string StandInSideLE1(APawn* pawn) {
    EngineBridge& eb = EngineBridge::Get();
    UObject* beh = (pawn && eb.IsA(pawn, "BioPawn")) ? Field<UObject*>(pawn, BioPawn_Behavior) : nullptr;
    UObject* squad = (beh && eb.IsA(beh, "BioEpicPawnBehavior")) ? Field<UObject*>(beh, EpicBehavior_Squad) : nullptr;
    if (!squad || !eb.IsLiveObject(squad) || !eb.IsA(squad, "BioBaseSquad")) return {};
    UObject* faction = Field<UObject*>(squad, BioBaseSquad_SquadFaction);
    return faction && eb.IsLiveObject(faction) ? eb.Name(faction) : std::string();
}
static std::string StandInJoinLE1(APawn* standIn, const std::string& side) {
    EngineBridge& eb = EngineBridge::Get();
    UClass* cls = eb.FindClass("BioBaseSquad");
    TArray<UObject*>* objs = eb.GObjects();
    UObject* wi = eb.WorldInfo();
    for (int32_t i = 0; cls && objs && objs->Data && i < objs->Count; ++i) {
        UObject* o = objs->Data[i];
        if (!o || !eb.IsA(o, cls) || eb.IsPendingKill(o) || eb.IsA(o, "BioPlayerSquad") || strncmp(eb.Name(o), "Default__", 9) == 0) continue;
        if (Field<UObject*>(o, Actor_WorldInfo) != wi) continue;
        UObject* faction = Field<UObject*>(o, BioBaseSquad_SquadFaction);
        if (!faction || side != eb.Name(faction)) continue;
        // v0.20.69 (ME1 QA's 000879: after AddMember the copy's own Squad still named DefaultSquad (BioFaction_Commoner), and
        // hostility follows that): the game's own way, BioPawnSquadInterface.ChangeSquads (LeaveSquad, then JoinSquad sets
        // Behavior.Squad and SquadClass and adds the member)
        UObject* beh = Field<UObject*>(standIn, BioPawn_Behavior);
        UObject* si = (beh && eb.IsA(beh, "BioEpicPawnBehavior")) ? Field<UObject*>(beh, EpicBehavior_SquadInterface) : nullptr;
        if (si && eb.IsLiveObject(si) && eb.IsA(si, "BioPawnSquadInterface")) {
            Parms::ObjectReturn cs{ o };   // UBioPawnSquadInterface_eventChangeSquads_Parms: NewSquad
            const bool ok = eb.Call(si, "ChangeSquads", "BioPawnSquadInterface", &cs);
            UObject* now = Field<UObject*>(beh, EpicBehavior_Squad);
            return std::string(ok ? "ChangeSquads to " : "ChangeSquads FAILED to ") + eb.NameWithNumber(o) + " (" + side + "); its squad now " +
                   (now ? eb.NameWithNumber(now) : std::string("none"));
        }
        Parms::SquadAddMember a{ standIn, -1 };
        const bool ok = eb.Call(o, "AddMember", "BioBaseSquad", &a);
        if (beh && eb.IsA(beh, "BioEpicPawnBehavior")) Field<UObject*>(beh, EpicBehavior_Squad) = o;   // what JoinSquad sets
        return std::string(ok ? "joined " : "AddMember FAILED on ") + eb.NameWithNumber(o) + " (" + side + ", index " + std::to_string(a.ReturnValue) +
               ", no squad interface: Squad set by hand)";
    }
    return "no squad of " + side + " here; it stays on no side";
}
static int HostileToUs(APawn* pawn);
// v0.21.347 (E4025-1): the squad a copy joins when the host says it fights the players and our game doesn't: one of a hostile faction, of the
// copy's own level and a combat squad if there is one, the one with the most members. The game's own way (BioSeqAct_AddToParty): ChangeSquads
static bool JoinHostileLE1(APawn* pawn, std::string& how) {
    EngineBridge& eb = EngineBridge::Get();
    UObject* beh = (pawn && eb.IsA(pawn, "BioPawn")) ? Field<UObject*>(pawn, BioPawn_Behavior) : nullptr;
    UObject* si = (beh && eb.IsA(beh, "BioEpicPawnBehavior")) ? Field<UObject*>(beh, EpicBehavior_SquadInterface) : nullptr;
    if (!si || !eb.IsLiveObject(si) || !eb.IsA(si, "BioPawnSquadInterface")) { how = "no squad interface"; return false; }
    UClass* cls = eb.FindClass("BioBaseSquad");
    TArray<UObject*>* objs = eb.GObjects();
    UObject* wi = eb.WorldInfo();
    UObject* was = Field<UObject*>(beh, EpicBehavior_Squad);
    UObject* best = nullptr;
    int bestScore = -1;
    ClassScan squads(cls);   // v0.21.365
    for (int32_t i = 0; cls && objs && objs->Data && i < objs->Count; ++i) {
        UObject* o = objs->Data[i];
        if (!o || o == was || !squads.Is(o) || eb.IsPendingKill(o) || eb.IsA(o, "BioPlayerSquad") || strncmp(eb.Name(o), "Default__", 9) == 0) continue;
        if (Field<UObject*>(o, Actor_WorldInfo) != wi) continue;
        UObject* faction = Field<UObject*>(o, BioBaseSquad_SquadFaction);
        if (!faction || !eb.IsLiveObject(faction) || strncmp(eb.Name(faction), "BioFaction_Hostile", 18) != 0) continue;
        const int members = std::max(0, std::min(99, Field<TArray<uint8_t>>(o, BioBaseSquad_Members).Count));
        const int score = (Field<UObject*>(o, Object_Outer) == Field<UObject*>(pawn, Object_Outer) ? 1000 : 0) + (eb.IsA(o, "BioSquadCombat") ? 500 : 0) + members;
        if (score > bestScore) { bestScore = score; best = o; }
    }
    if (!best) { how = "no squad of a hostile faction here"; return false; }
    Parms::ObjectReturn cs{ best };
    const bool ok = eb.Call(si, "ChangeSquads", "BioPawnSquadInterface", &cs);
    how = std::string(ok ? "from " : "ChangeSquads FAILED, from ") + (was && eb.IsLiveObject(was) ? eb.NameWithNumber(was) : std::string("no squad")) + " to " +
          eb.NameWithNumber(best) + " (" + eb.FNameToString(eb.TagOf(static_cast<AActor*>(best))) + ", " + eb.Name(Field<UObject*>(best, BioBaseSquad_SquadFaction)) + ")";
    return ok;
}
// v0.20.68 (000874: copies on BioSquadCombat_6 (BioFaction_Hostile1) still showed "Geth Trooper / Talk"): what decides it, side by side
static std::string StandInDescribeLE1(APawn* pawn) {
    EngineBridge& eb = EngineBridge::Get();
    if (!pawn || !eb.IsA(pawn, "BioPawn")) return "not a BioPawn";
    APawn* us = eb.PlayerPawn();
    int usToIt = -1;
    if (us && us != pawn) { Parms::IsHostile h{ pawn, 0u }; if (eb.Call(us, "IsHostile", "Pawn", &h)) usToIt = h.ReturnValue ? 1 : 0; }
    UObject* beh = Field<UObject*>(pawn, BioPawn_Behavior);
    UObject* squad = (beh && eb.IsA(beh, "BioEpicPawnBehavior")) ? Field<UObject*>(beh, EpicBehavior_Squad) : nullptr;
    UObject* faction = squad && eb.IsLiveObject(squad) ? Field<UObject*>(squad, BioBaseSquad_SquadFaction) : nullptr;
    AController* c = eb.ControllerOf(pawn);
    UObject* type = ActorTypeOf(pawn);
    char flags[16];
    snprintf(flags, sizeof flags, "0x%08X", beh && eb.IsA(beh, "BioActorBehavior") ? Field<uint32_t>(beh, Behavior_Flags274) : 0u);
    return "hostile to us " + std::to_string(HostileToUs(pawn)) + ", we to it " + std::to_string(usToIt) + "; behavior " +
           (beh ? std::string(eb.Name(eb.ClassOf(beh))) : std::string("none")) + " flags274 " + flags + "; squad " +
           (squad ? eb.NameWithNumber(squad) + " (" + (faction ? eb.Name(faction) : "no faction") + ")" : std::string("none")) + "; controller " +
           (c ? eb.Name(eb.ClassOf(c)) : "none") + "; actor type " + (type ? eb.FullPath(type, 8) : std::string("none")) + "; tag " +
           eb.FNameToString(eb.TagOf(pawn));
}
static const StandInSupport kStandInLE1{ &StandInSideLE1, &StandInJoinLE1, &JoinHostileLE1, &StandInDescribeLE1 };
static const bool s_standInRegistered = (RegisterStandInSupport(&kStandInLE1), true);

static UObject* PlayerBehavior() {
    EngineBridge& eb = EngineBridge::Get();
    APawn* p = eb.PlayerPawn();
    UObject* beh = (p && eb.IsA(p, "BioPawn")) ? Field<UObject*>(p, BioPawn_Behavior) : nullptr;
    return (beh && eb.IsA(beh, "BioPawnBehavior")) ? beh : nullptr;
}
float SquadMedigel() {
    UObject* beh = PlayerBehavior();
    Parms::MedigelGet m{ -1 };
    return beh && EngineBridge::Get().Call(beh, "GetMediGel", "BioPawnBehavior", &m) ? static_cast<float>(m.ReturnValue) : -1.0f;
}
bool SpendMedigel(float amount) {
    UObject* beh = PlayerBehavior();
    Parms::MedigelAdjust a{ -static_cast<float>(amount) };
    return beh && EngineBridge::Get().Call(beh, "AdjustMediGel", "BioPawnBehavior", &a);
}
// v0.20.31 (ME1 WORKLIST_2026-11-03 F1, the 3 Nov session's A3): "Use = Game" polled a fixed 'E', but ME1's use is the
// game's PC_Action alias, which players rebind (Runt: LeftShift -> PC_Action, 000035's keybinds probe), so a real press was
// never seen. The key bound to PC_Action in the Default game mode's bindings, read every 5 s on the game thread; 'E' until
// one is found (and off the game thread).
// v0.20.51 (the 5 Nov people session, problem 9: the reading flipped LeftShift -> Space -> LeftShift, and after a 21:47 rejoin it
// stayed Space while the player pressed LeftShift, so no press was seen): every key bound to PC_Action counts (a player can have
// several), read only in a settled world that isn't the main menu; the one held down now is returned, so a caller's poll sees it.
// v0.20.59: the keys bound to a game alias in the Default game mode's bindings (PC_Action, PC_SwapWeapon), with their names; read
// on the game thread in a settled world that isn't the main menu. False: nothing could be read now.
static bool ReadAliasKeys(const char* alias, std::vector<uint32_t>& keys, std::string& names) {
    EngineBridge& eb = EngineBridge::Get();
    keys.clear();
    names.clear();
    if (!eb.IsOnGameThread()) return false;
    std::string map = eb.MapName();
    for (char& c : map) c = static_cast<char>(tolower(static_cast<unsigned char>(c)));
    if (!eb.WorldSettled() || map.empty() || map == "entrymenu") return false;
    UObject* pc = eb.PC();
    UObject* mgr = (pc && eb.IsA(pc, "BioPlayerController")) ? Field<UObject*>(pc, BioPC_GameModeManager) : nullptr;
    if (!mgr) return false;
    auto& modes = Field<TArray<UObject*>>(mgr, GameModeManager_GameModes);
    UObject* mode = (modes.Data && modes.Count > 0) ? modes.Data[0] : nullptr;
    if (!mode) return false;
    auto& binds = Field<TArray<uint8_t>>(mode, GameModeBase_Bindings);
    if (!binds.Data || binds.Count <= 0 || binds.Count > 2000) return false;
    const size_t aliasLen = strlen(alias);
    for (int i = 0; i < binds.Count; ++i) {
        const uint8_t* e = binds.Data + static_cast<size_t>(i) * KeyBind_PackedStride;
        const FStringRaw& c = *reinterpret_cast<const FStringRaw*>(e);
        if (c.Count <= 0 || c.Count > 64 || !c.Data) continue;
        std::string cmd = EngineBridge::FStringToUtf8(c);
        while (!cmd.empty() && cmd.back() == ' ') cmd.pop_back();
        while (!cmd.empty() && cmd.front() == ' ') cmd.erase(cmd.begin());
        if (cmd.size() != aliasLen || _stricmp(cmd.c_str(), alias) != 0) continue;
        const std::string name = eb.FNameToString(*reinterpret_cast<const FNameRaw*>(e + KeyBind_Name));
        uint8_t vk = 0;
        if (!Ue3KeyToVk(name, vk)) continue;   // a gamepad or unknown key
        const uint32_t flags = *reinterpret_cast<const uint32_t*>(e + KeyBind_Flags);
        uint32_t key = vk;
        if (flags & KeyBind_bControl) key |= kKeyCtrl;
        if (flags & KeyBind_bShift) key |= kKeyShift;
        if (flags & KeyBind_bAlt) key |= kKeyAlt;
        if (std::find(keys.begin(), keys.end(), key) != keys.end()) continue;
        keys.push_back(key);
        names += (names.empty() ? "" : ", ") + name;
    }
    return true;
}

uint32_t DefaultUseKey() {
    static uint32_t s_key = 'E';
    static std::vector<uint32_t> s_keys;
    static double s_atMs = -1e12;
    static std::string s_names;
    EngineBridge& eb = EngineBridge::Get();
    const double now = EngineBridge::NowMs();
    auto held = [&]() -> uint32_t {
        for (uint32_t k : s_keys) if (GetAsyncKeyState(static_cast<int>(k & 0xFF)) & 0x8000) return k;
        return s_key;
    };
    if (!eb.IsOnGameThread() || now - s_atMs < 5000.0) return held();
    std::vector<uint32_t> keys;
    std::string names;
    if (!ReadAliasKeys("PC_Action", keys, names)) return held();
    s_atMs = now;
    if (keys.empty()) return held();
    s_keys = keys;
    s_key = keys[0];
    GameState::Get().Settings().gameActionKey.store(s_key);
    if (names != s_names) {
        s_names = names;
        Log("PortGameLE1: the game's Use key (PC_Action) is " + names + " (on " + eb.MapName() + "); Use = Game follows " + (keys.size() > 1 ? "each of them" : "it"));
    }
    return held();
}

bool EndGameFor(APawn*) {
    EngineBridge& eb = EngineBridge::Get();
    UObject* wi = eb.WorldInfo();
    if (!wi || !eb.IsA(wi, "BioWorldInfo")) return false;
    Parms::EndGame p{};
    return eb.Call(wi, "EndGame", "BioWorldInfo", &p);
}   // the game's PC default for the action key

int SquadXP() {
    UObject* squad = PlayerSquad();
    Parms::IntReturn r{ -1 };
    return squad && EngineBridge::Get().Call(squad, "GetPlayerSquadExperience", "BioPlayerSquad", &r) ? r.ReturnValue : -1;
}

// v0.20.0 (Track 3 item 10 for ME1): squad talents through the host. The game's character screen
// (BioSFHandler_CharacterRecord) buys a rank with InitializeLevelUp, IncrementLevelUpRank(index) and ApplyLevelUp on
// pawn.m_oBehavior.m_Talents (ClearLevelUp drops an open one); BuyRank does the same. RankRows only reads (GetTalentRank,
// the spec's max rank and prerequisites, the party attributes' unspent points), so a client's 2 s poll never opens a
// level-up. A row's power is "<talent ID>:<name>": PortRanks shows the name, the ID crosses the wire (two players' games
// may differ in language). Each rank costs 1 point here (the menu's figure only; the host's game decides).
static UObject* TalentBehavior(APawn* pawn) {
    EngineBridge& eb = EngineBridge::Get();
    UObject* beh = (pawn && eb.IsLiveObject(pawn) && eb.IsA(pawn, "BioPawn")) ? Field<UObject*>(pawn, BioPawn_Behavior) : nullptr;
    return (beh && eb.IsA(beh, "BioPawnBehavior")) ? beh : nullptr;
}
static UObject* TalentsOf(APawn* pawn) {
    UObject* beh = TalentBehavior(pawn);
    UObject* t = beh ? Field<UObject*>(beh, PawnBehavior_Talents) : nullptr;
    return (t && EngineBridge::Get().IsA(t, "BioTalentContainer")) ? t : nullptr;
}
static int UnspentTalentPoints(APawn* pawn) {
    EngineBridge& eb = EngineBridge::Get();
    UObject* beh = TalentBehavior(pawn);
    UObject* attr = beh ? Field<UObject*>(beh, EpicBehavior_PawnAttributes) : nullptr;
    return (attr && eb.IsA(attr, "BioAttributesPawnParty")) ? Field<int32_t>(attr, PartyAttributes_TalentPoints) : -1;
}
// v0.20.5 (WORKLIST_2026-10-29 item 3, E20-6: "2 points left there, 3 here"): a client's copy takes the host's count after
// each buy (PortRanks lends it points for the buy, then sets the host's), as ME2's does since v0.19.18
static void SetUnspentTalentPoints(APawn* pawn, int points) {
    EngineBridge& eb = EngineBridge::Get();
    UObject* beh = TalentBehavior(pawn);
    UObject* attr = beh ? Field<UObject*>(beh, EpicBehavior_PawnAttributes) : nullptr;
    if (attr && points >= 0 && eb.IsA(attr, "BioAttributesPawnParty")) Field<int32_t>(attr, PartyAttributes_TalentPoints) = points;
}
static const PointsAccess kPointsLE1{ &UnspentTalentPoints, &SetUnspentTalentPoints };
static const bool s_pointsRegistered = (RegisterPointsAccess(&kPointsLE1), true);

// v0.20.7 (ME2 Code's PortCombat v0.19.22: a client keeps a pawn the host doesn't send when it isn't hostile to us):
// BioPawn.IsHostile(Pawn Other), native (E:\ME LE 1 Dump\SFXGame.txt #6133, over Engine's Pawn.IsHostile #17788), so an
// ME1 client never hides a story character or a bystander the host's snapshot leaves out.
static int HostileToUs(APawn* pawn) {
    EngineBridge& eb = EngineBridge::Get();
    APawn* us = eb.PlayerPawn();
    if (!pawn || !us || pawn == us || !eb.IsA(pawn, "BioPawn")) return -1;
    Parms::IsHostile h{ us, 0u };
    if (!eb.Call(pawn, "IsHostile", "Pawn", &h)) return -1;
    return h.ReturnValue ? 1 : 0;
}
static const bool s_hostileRegistered = (PortCombat::RegisterHostileTest(&HostileToUs), true);
static std::string TalentText(int32_t strRef) {
    static std::map<int32_t, std::string> s_cache;   // the engine strings aren't freed: one call per strref
    if (strRef <= 0) return {};
    auto it = s_cache.find(strRef);
    if (it != s_cache.end()) return it->second;
    EngineBridge& eb = EngineBridge::Get();
    UObject* wi = eb.WorldInfo();
    UObject* game = wi ? Field<UObject*>(wi, WorldInfo_Game) : nullptr;
    std::string out;
    Parms::GetSimpleString p{ strRef, 0, { nullptr, 0, 0 } };
    if (game && eb.IsA(game, "BioSPGame") && eb.Call(game, "GetSimpleString", "BioSPGame", &p)) out = EngineBridge::FStringToUtf8(p.ReturnValue);
    if (s_cache.size() < 512) s_cache[strRef] = out;
    return out;
}
static int TalentRankOf(UObject* talents, int id) {
    Parms::TalentIntOut r{ id, 0, 0 };
    return EngineBridge::Get().Call(talents, "GetTalentRank", "BioTalentContainer", &r) && r.ReturnValue ? r.Out : -1;
}
struct TalentSpecView { int id = 0; int maxRank = 0; int order = 0; int nameRef = 0; int descRef = 0; int pos = 0; bool locked = false; };   // pos: in m_TalentSpecArray
// The spec array, its stride checked live (each element's m_Talent must be a BioTalent; 0x50 tried if the SDK's 0x4C fails).
static bool ReadTalentSpecs(UObject* talents, std::vector<TalentSpecView>& out) {
    out.clear();
    EngineBridge& eb = EngineBridge::Get();
    auto& arr = Field<TArray<uint8_t>>(talents, TalentContainer_SpecArray);
    if (!arr.Data || arr.Count <= 0 || arr.Count > 64) return false;
    static size_t s_stride = 0;   // 1: neither stride reads
    auto fits = [&](size_t stride) {
        for (int i = 0; i < arr.Count; ++i) {
            UObject* t = Field<UObject*>(arr.Data + static_cast<size_t>(i) * stride, TalentSpec_Talent);
            if (!t || !eb.IsLiveObject(t) || !eb.IsA(t, "BioTalent")) return false;
        }
        return true;
    };
    if (!s_stride) {
        for (size_t stride : { TalentSpec_Stride, size_t(0x50) })
            if (fits(stride)) { s_stride = stride; break; }
        Log(s_stride ? "PortGameLE1: talent specs are " + std::to_string(s_stride) + " bytes apart (" + std::to_string(arr.Count) + " in " +
                           eb.NameWithNumber(talents) + ")"
                     : "PortGameLE1: the talent spec array doesn't read as BioTalents 0x4C or 0x50 apart: no talents in the squad menu");
        if (!s_stride) { s_stride = 1; return false; }
    }
    if (s_stride == 1 || !fits(s_stride)) return false;
    for (int i = 0; i < arr.Count; ++i) {
        uint8_t* e = arr.Data + static_cast<size_t>(i) * s_stride;
        TalentSpecView v;
        v.id = Field<int32_t>(Field<UObject*>(e, TalentSpec_Talent), Talent_ID);
        v.maxRank = Field<int32_t>(e, TalentSpec_MaxRank);
        v.order = Field<int32_t>(e, TalentSpec_VisualOrder);
        v.nameRef = Field<int32_t>(e, TalentSpec_LocalizedName);
        v.descRef = Field<int32_t>(e, TalentSpec_LocalizedDesc);
        v.pos = i;
        auto& ids = Field<TArray<int32_t>>(e, TalentSpec_PrereqIDs);
        auto& ranks = Field<TArray<int32_t>>(e, TalentSpec_PrereqRanks);
        for (int k = 0; ids.Data && ranks.Data && k < ids.Count && k < ranks.Count && k < 8; ++k)
            if (TalentRankOf(talents, ids.Data[k]) < ranks.Data[k]) v.locked = true;
        if (v.maxRank > 0) out.push_back(v);
    }
    std::stable_sort(out.begin(), out.end(), [](const TalentSpecView& a, const TalentSpecView& b) { return a.order < b.order; });
    return true;
}

bool RankRows(APawn* pawn, std::vector<RankRow>& rows, int& points) {
    rows.clear();
    points = -1;
    UObject* talents = TalentsOf(pawn);
    std::vector<TalentSpecView> specs;
    if (!talents || !ReadTalentSpecs(talents, specs)) return false;
    points = UnspentTalentPoints(pawn);
    if (points < 0) return false;
    for (const TalentSpecView& v : specs) {
        RankRow r;
        std::string name = TalentText(v.nameRef);
        if (name.empty()) name = "Talent " + std::to_string(v.id);
        r.power = (std::to_string(v.id) + ":" + name).substr(0, 47);   // SquadRankRequestPacket.power is 48 bytes
        r.rank = std::max(0, TalentRankOf(talents, v.id));
        r.locked = v.locked;
        r.nextCost = (!v.locked && r.rank < v.maxRank) ? 1 : -1;
        // v0.21.36 (B3, the ports' squad menu in ME3's layout): the talent's own name and description, and one cell per rank. ME1's
        // per-rank texts come only from an open level-up (BioTalentContainer.GetDynamicLevelUpTalentData), which RankRows never
        // opens, so a cell is the talent's name and rank number
        r.name = name;
        r.desc = TalentText(v.descRef);
        for (int k = 1; k <= v.maxRank && k <= 12; ++k) {
            RankCell c;
            c.name = name + " " + std::to_string(k);
            c.rank = k;
            r.cells.push_back(c);
        }
        rows.push_back(r);
    }
    return true;
}

std::string BuyRank(APawn* pawn, const std::string& power, int, int& pointsAfter) {
    pointsAfter = UnspentTalentPoints(pawn);
    EngineBridge& eb = EngineBridge::Get();
    char* end = nullptr;
    const long id = std::strtol(power.c_str(), &end, 10);
    if (power.empty() || end == power.c_str() || (*end != 0 && *end != ':')) return "no talent ID in '" + power + "'";
    UObject* talents = TalentsOf(pawn);
    if (!talents) return "no talents on this squadmate";
    if (Field<uint32_t>(talents, TalentContainer_Flags) & TalentContainer_bIsLevelUpInProgress)
        return "its squad screen is open (a level-up in progress); try again after";
    const char* kCls = "BioTalentContainer";
    const int before = TalentRankOf(talents, static_cast<int>(id));
    Parms::BoolReturn ok{ 0 };
    if (!eb.Call(talents, "InitializeLevelUp", kCls, &ok) || !ok.ReturnValue) return "InitializeLevelUp refused";
    auto drop = [&](const std::string& why) { Parms::BoolReturn c{ 0 }; eb.Call(talents, "ClearLevelUp", kCls, &c); return why; };
    // The level-up index (v0.20.2, WORKLIST_2026-10-27b item 1): GetTalentLevelUpIndex refused every ID in game (000404), so the
    // spec read the same way as RankRows gives the talent's name strref, and the index is its row in the level-up list the game's
    // character screen numbers its rows by (GetStaticLevelUpTalentData). The native is still asked first and logged.
    std::vector<TalentSpecView> specs;
    ReadTalentSpecs(talents, specs);
    const TalentSpecView* spec = nullptr;
    std::string seen;
    for (const TalentSpecView& v : specs) {
        if (v.id == id) spec = &v;
        seen += (seen.empty() ? "" : " ") + std::to_string(v.id);
    }
    if (!spec) return drop("no talent " + std::to_string(id) + " among [" + seen + "] on " + eb.NameWithNumber(pawn));
    // v0.20.3 (000422: talent 7 at its max and 29 with no points were refused like 21, as "no level-up row")
    if (before >= spec->maxRank) return drop("talent " + std::to_string(id) + " is at its max rank (" + std::to_string(before) + ")");
    if (pointsAfter == 0) return drop("no talent points (" + std::to_string(pointsAfter) + ")");
    // v0.20.3 (WORKLIST_2026-10-27c item 1): outside the character screen GetStaticLevelUpTalentData gave no rows (000422: -1), so
    // each route is logged raw and two more are tried: the talent's row in GetTalentDebugData (the spec array's talents by ID, the
    // simple ones after simpleTalentStartIndex) and its spec-array position. A row not found by the native or by name is used only
    // when GetTalentLevelUpRank at that row reads the talent's own rank (so a wrong row is never bought).
    Parms::TalentIntOut native{ static_cast<int32_t>(id), -1, 0 };
    const bool nativeOk = eb.Call(talents, "GetTalentLevelUpIndex", kCls, &native) && native.ReturnValue && native.Out >= 0;
    Parms::TalentIndex num{ -1, 0 };
    const bool numOk = eb.Call(talents, "GetNumLevelUpTalents", kCls, &num) && num.ReturnValue;
    int listed = -1, matches = 0, byName = -1;
    Parms::StaticTalentData list{ nullptr, 0, 0, 0 };
    const bool listCalled = eb.Call(talents, "GetStaticLevelUpTalentData", kCls, &list);
    if (listCalled && list.ReturnValue && list.Data && list.Count > 0 && list.Count <= 64) {
        listed = list.Count;
        for (int i = 0; i < list.Count; ++i) {
            const uint8_t* e = static_cast<const uint8_t*>(list.Data) + static_cast<size_t>(i) * TalentStatic_Stride;
            if (Field<int32_t>(e, TalentStatic_Name) != spec->nameRef) continue;
            ++matches;
            if (byName < 0 || Field<int32_t>(e, TalentStatic_MaxRank) == spec->maxRank) byName = i;
        }
    }
    int byDebug = -1, debugRows = -1, debugSimple = -1;
    Parms::TalentDebugData dbg{ nullptr, 0, 0, -1, 0 };
    if (eb.Call(talents, "GetTalentDebugData", kCls, &dbg) && dbg.ReturnValue && dbg.Data && dbg.Count > 0 && dbg.Count <= 256) {
        debugRows = dbg.Count;
        debugSimple = dbg.SimpleStart;
        const int complexRows = (dbg.SimpleStart >= 0 && dbg.SimpleStart <= dbg.Count) ? dbg.SimpleStart : dbg.Count;
        for (int i = 0; i < complexRows && byDebug < 0; ++i)
            if (Field<int32_t>(static_cast<const uint8_t*>(dbg.Data) + static_cast<size_t>(i) * TalentDebug_Stride, TalentDebug_ID) == id) byDebug = i;
    }
    auto levelUpRank = [&](int row) {
        Parms::TalentIntOut r{ row, -1, 0 };
        return eb.Call(talents, "GetTalentLevelUpRank", kCls, &r) && r.ReturnValue ? r.Out : -1;
    };
    std::string tried;
    int index = nativeOk ? native.Out : byName;
    if (index < 0) {
        for (int row : { byDebug, spec->pos }) {
            if (row < 0 || (numOk && row >= num.talentIndex)) continue;
            const int lr = levelUpRank(row);
            tried += " row " + std::to_string(row) + " level-up rank " + std::to_string(lr) + ";";
            if (lr >= 0 && lr == before) { index = row; break; }
        }
    }
    UObject* target = Field<UObject*>(talents, TalentContainer_Target);
    Log("PortGameLE1: " + eb.NameWithNumber(pawn) + " talent " + std::to_string(id) + " on " + eb.NameWithNumber(talents) + " (m_Target " +
        (target ? eb.NameWithNumber(target) : std::string("none")) + "): GetTalentLevelUpIndex " +
        (nativeOk ? std::to_string(native.Out) : std::string("refused")) + "; GetNumLevelUpTalents " +
        (numOk ? std::to_string(num.talentIndex) : std::string("refused")) + "; GetStaticLevelUpTalentData " +
        (!listCalled ? std::string("not called") : (list.ReturnValue ? "true" : "false") + std::string(", ") + std::to_string(list.Count) + " rows") +
        ", by name " + std::to_string(byName) + " (" + std::to_string(matches) + " of " + std::to_string(listed) + "); GetTalentDebugData " +
        std::to_string(debugRows) + " rows (simple from " + std::to_string(debugSimple) + "), its row " + std::to_string(byDebug) +
        "; spec position " + std::to_string(spec->pos) + ";" + tried + " using " + std::to_string(index));
    if (index < 0) {
        // v0.20.4 (WORKLIST_2026-10-28 item 1): 000448 had every route answer -1 (none of the level-up natives works outside the
        // character screen). The level-up is closed again and the rank is raised by ScaleTalentByIncrement, the native the
        // game's own GiveSpectreTalents uses; the rank is read back before and after, and only a rise of exactly one spends the
        // point (m_TalentPoints - 1, m_TalentPointsSpent + 1, as ApplyLevelUp would). The menu already refused locked talents.
        drop("");
        if (spec->locked) return "talent " + std::to_string(id) + " is locked (its prerequisites)";
        const int r0 = TalentRankOf(talents, static_cast<int>(id));
        if (r0 < 0) return "no level-up row and GetTalentRank refused " + std::to_string(id) + ": not raised";
        Parms::TalentScale up{ static_cast<int32_t>(id), 1 };
        const bool called = eb.Call(talents, "ScaleTalentByIncrement", kCls, &up);
        const int r1 = TalentRankOf(talents, static_cast<int>(id));
        Log("PortGameLE1: " + eb.NameWithNumber(pawn) + " talent " + std::to_string(id) + ": no level-up row; ScaleTalentByIncrement(" +
            std::to_string(id) + ", 1) " + (called ? "called" : "NOT called") + ": rank read back " + std::to_string(r0) + " -> " + std::to_string(r1));
        if (r1 != r0 + 1) {
            if (r1 > r0 + 1) {   // never more than one rank: take back what it added
                Parms::TalentScale back{ static_cast<int32_t>(id), r0 - r1 };
                eb.Call(talents, "ScaleTalentByIncrement", kCls, &back);
                Log("PortGameLE1: talent " + std::to_string(id) + ": took the extra ranks back: rank now " + std::to_string(TalentRankOf(talents, static_cast<int>(id))));
            }
            return "the rank didn't rise by one (" + std::to_string(r0) + " -> " + std::to_string(r1) + "; no level-up row either: " +
                   std::to_string(listed) + " rows; talents [" + seen + "])";
        }
        UObject* beh = TalentBehavior(pawn);
        UObject* attr = beh ? Field<UObject*>(beh, EpicBehavior_PawnAttributes) : nullptr;
        const int p0 = UnspentTalentPoints(pawn);
        if (attr && p0 > 0) Field<int32_t>(attr, PartyAttributes_TalentPoints) = p0 - 1;
        Field<int32_t>(talents, TalentContainer_PointsSpent) += 1;
        pointsAfter = UnspentTalentPoints(pawn);
        Log("PortGameLE1: " + eb.NameWithNumber(pawn) + " talent " + power + " rank " + std::to_string(r0) + " -> " + std::to_string(r1) +
            " (ScaleTalentByIncrement); points " + std::to_string(p0) + " -> " + std::to_string(pointsAfter) + " (read back), spent " +
            std::to_string(Field<int32_t>(talents, TalentContainer_PointsSpent)));
        return pointsAfter == p0 - 1 ? "" : "the rank rose but the points read " + std::to_string(pointsAfter) + " (were " + std::to_string(p0) + ")";
    }
    Parms::TalentIndex can{ index, 0 };
    eb.Call(talents, "CanIncrementLevelUpRank", kCls, &can);
    if (!can.ReturnValue) return drop("can't rank up now (rank " + std::to_string(before) + ", " + std::to_string(pointsAfter) + " points)");
    Parms::TalentIndex inc{ index, 0 };
    if (!eb.Call(talents, "IncrementLevelUpRank", kCls, &inc) || !inc.ReturnValue) return drop("IncrementLevelUpRank refused");
    Parms::BoolReturn applied{ 0 };
    eb.Call(talents, "ApplyLevelUp", kCls, &applied);
    if (!applied.ReturnValue) return drop("ApplyLevelUp refused");
    const int after = TalentRankOf(talents, static_cast<int>(id));
    const int pointsBefore = pointsAfter;
    pointsAfter = UnspentTalentPoints(pawn);
    Log("PortGameLE1: " + eb.NameWithNumber(pawn) + " talent " + power + " rank " + std::to_string(before) + " -> " + std::to_string(after) +
        "; points " + std::to_string(pointsBefore) + " -> " + std::to_string(pointsAfter));
    return after > before ? "" : "the rank didn't change (" + std::to_string(after) + ")";
}

int RejoinSquad(APawn* pawn) {
    UObject* squad = PlayerSquad();
    if (!pawn || !squad) return -1;
    Parms::SquadAddMember m{ pawn, -1 };
    return EngineBridge::Get().Call(squad, "AddMember", "BioBaseSquad", &m) ? m.ReturnValue : -1;
}

// RESEARCH_LE1 B6 (passed 2026-10-17): m_bTargetableOverride TRUE + m_bTargetable FALSE (behavior 0x274), as the Mako does
// with its passengers, removes the prompt; the old bits come back after.
// v0.19.10 (Track 3 item 7): ME1's health doesn't come back on its own the way ME2/ME3's does (a gear/talent regen stat,
// BioComplexFloatStructAttribute m_HealthRegenRate, and medi-gel), so the slow co-op regen has nothing to steer here.
// v0.21.376 (DECISIONS 27 Dec): the game's own counted switch (BioActorBehavior.MakeInvulnerable, as for the Mako's riders): call it once with
// on and once with off for the same pawn. True when it was called; the log line has the state after it
bool SetNoDamage(APawn* pawn, bool on) {
    EngineBridge& eb = EngineBridge::Get();
    if (!pawn || !eb.IsLiveObject(pawn) || eb.IsPendingKill(pawn) || !eb.IsA(pawn, "BioPawn")) return false;
    UObject* beh = Field<UObject*>(pawn, BioPawn_Behavior);
    if (!beh || !eb.IsLiveObject(beh) || !eb.IsA(beh, "BioActorBehavior")) return false;
    Parms::BoolParm b{ on ? 1u : 0u };
    if (!eb.Call(beh, "MakeInvulnerable", "BioActorBehavior", &b)) return false;
    Parms::BoolReturn r{ 0 };
    eb.Call(beh, "IsInvulnerable", "BioActorBehavior", &r);
    Log("PortGame: " + eb.NameWithNumber(pawn) + (on ? " takes no damage now" : " takes damage again") + " (IsInvulnerable " + std::to_string(r.ReturnValue ? 1 : 0) + ")");
    return true;
}
bool ReadRegen(APawn*, RegenState&) { return false; }
bool WriteRegen(UObject*, float, bool) { return false; }
int HoldEffectRegen(APawn*, bool) { return 0; }

// v0.20.1 (Track 3 item 1 for ME1): containers through the host. A loot "module" is a container's BioArtPlaceableBehavior;
// its contents live in the behavior's own BioInventory, generated at random by each game at level load, so a client's copy
// holds other items than the host's. PortLoot's loop fits as it is: what a player takes from a container in its own game
// (anything at all: one item, a salvage, or all) reads as "taken" (percent 0), the client asks the host, and the host
// takes everything still in ITS copy for the party the way the loot screen's "Take all" does (the host's ticker names
// it); everyone else's copy is emptied. What a client took in its own game stays until the host's next save is loaded.
static UObject* ContainerInventory(UObject* module) {
    EngineBridge& eb = EngineBridge::Get();
    if (!module || !eb.IsLiveObject(module) || !eb.IsA(module, "BioArtPlaceableBehavior")) return nullptr;
    UObject* inv = Field<UObject*>(module, ActorBehavior_Inventory);
    return (inv && eb.IsLiveObject(inv) && eb.IsA(inv, "BioInventory")) ? inv : nullptr;
}
static int ItemCount(UObject* inv) {
    const auto& items = Field<TArray<UObject*>>(inv, Inventory_Items);
    return items.Data && items.Count > 0 && items.Count < 1000 ? items.Count : 0;
}
// Items count 1000 each so a taken item always lowers it; the resources as they are (credits, grenades, medi-gel, omni-gel).
static double ContainerAmount(UObject* inv) {
    return ItemCount(inv) * 1000.0 + Field<int32_t>(inv, Inventory_Credits) + Field<int32_t>(inv, Inventory_Grenades) +
           Field<float>(inv, Inventory_Medigel) + Field<float>(inv, Inventory_Salvage);
}
static std::string ContainerText(UObject* inv) {
    char b[160];
    snprintf(b, sizeof(b), "%d items, %d credits, %d grenades, %.0f medi-gel, %.0f omni-gel", ItemCount(inv), Field<int32_t>(inv, Inventory_Credits),
             Field<int32_t>(inv, Inventory_Grenades), Field<float>(inv, Inventory_Medigel), Field<float>(inv, Inventory_Salvage));
    return b;
}

const char* LootClassName() { return "BioArtPlaceableBehavior"; }

static std::map<UObject*, double>& LootMost() { static std::map<UObject*, double> m; return m; }
void ForgetLoot(UObject* module) { LootMost().erase(module); }
bool ReadLoot(UObject* module, LootInfo& out) {
    static uint64_t s_epoch = 0;
    std::map<UObject*, double>& s_most = LootMost();   // the most each container held in this world (a lower amount = something taken)
    EngineBridge& eb = EngineBridge::Get();
    if (eb.WorldEpoch() != s_epoch) { s_epoch = eb.WorldEpoch(); s_most.clear(); }
    UObject* inv = ContainerInventory(module);
    if (!inv) return false;
    out.owner = Field<AActor*>(module, BaseComponent_Owner);
    if (!out.owner || !eb.IsLiveObject(out.owner)) return false;
    const double held = ContainerAmount(inv);
    auto it = s_most.find(module);
    if (it == s_most.end()) {
        if (held <= 0) return false;            // nothing in it (yet): not a pickup
        if (s_most.size() >= 4000) return false;
        it = s_most.emplace(module, held).first;
    }
    if (held > it->second) it->second = held;   // filled after we first saw it
    out.percent = (held > 0 && held >= it->second) ? 100 : 0;
    out.type = 0;
    out.targetable = true;
    return true;
}

const char* LootTypeName(int) { return "container"; }

// v0.21.374 (E4318-1, me1-qa 004318): an emptied container is no longer offered, as the game marks one itself (SFXGame.txt #9559)
static void NoMorePrompt(UObject* module) {
    UObject* inv = ContainerInventory(module);
    if (!inv || ContainerAmount(inv) > 0) return;   // something was left (the party's stock is full): still offered
    uint32_t& f = Field<uint32_t>(module, Behavior_Flags274);
    f = (f & ~Behavior_bTargetable) | Behavior_bTargetableOverride;
    static int s_logs = 0;
    if (s_logs++ < 40) Log("PortGameLE1: " + EngineBridge::Get().NameWithNumber(Field<UObject*>(module, BaseComponent_Owner)) + " is empty: no longer offered here");
}

bool TakeLoot(UObject* module, APawn* user) {
    EngineBridge& eb = EngineBridge::Get();
    UObject* inv = ContainerInventory(module);
    UObject* beh = (user && eb.IsLiveObject(user) && eb.IsA(user, "BioPawn")) ? Field<UObject*>(user, BioPawn_Behavior) : nullptr;
    if (!inv || !beh || !eb.IsA(beh, "BioPawnBehavior")) return false;
    Parms::ObjectReturn get{ nullptr };
    eb.Call(beh, "GetInventory", "BioPawnBehavior", &get);
    UObject* party = static_cast<UObject*>(get.ReturnValue);
    if (!party || !eb.IsA(party, "BioInventory")) { Log("PortGameLE1: take a container: the player pawn has no inventory"); return false; }
    UObject* wi = eb.WorldInfo();
    UObject* notifier = (wi && eb.IsA(wi, "BioWorldInfo")) ? Field<UObject*>(wi, BioWorldInfo_EventNotifier) : nullptr;
    const std::string before = ContainerText(inv);
    if (notifier) { Parms::TickerItems t{ notifier }; eb.Call(inv, "TickerItems", "BioInventory", &t); }   // the HUD names the items
    Parms::SubsumeResources res{ inv, notifier, 1, 0, 0 };
    eb.Call(party, "SubsumeResources", "BioInventory", &res);
    Parms::SubsumeItems items{ inv, 1, 0 };
    eb.Call(party, "SubsumeItems", "BioInventory", &items);
    Parms::NoParms none{};
    eb.Call(party, "Sort", "BioInventory", &none);
    Log("PortGameLE1: took " + eb.NameWithNumber(Field<UObject*>(module, BaseComponent_Owner)) + " for the party (the loot screen's Take all): had " +
        before + ", left " + ContainerText(inv) + "; SubsumeResources " + std::to_string(res.ReturnValue) + ", SubsumeItems " + std::to_string(items.ReturnValue));
    NoMorePrompt(module);
    return true;
}

bool HideLoot(UObject* module) {
    UObject* inv = ContainerInventory(module);
    if (!inv) return false;
    Parms::NoParms none{};
    const bool ok = EngineBridge::Get().Call(inv, "Empty", "BioInventory", &none);
    if (ok) NoMorePrompt(module);
    return ok;
}

static UObject* StationBehavior(APawn* pawn) {
    EngineBridge& eb = EngineBridge::Get();
    UObject* beh = (pawn && eb.IsA(pawn, "BioPawn")) ? Field<UObject*>(pawn, BioPawn_Behavior) : nullptr;
    return (beh && eb.IsA(beh, "BioActorBehavior")) ? beh : nullptr;
}
bool InActionStation(APawn* pawn) {
    UObject* beh = StationBehavior(pawn);
    return beh && (Field<uint32_t>(beh, Behavior_Flags274) & Behavior_bInActionStation) != 0;
}
bool LeaveActionStation(APawn* pawn, int how) {
    UObject* beh = StationBehavior(pawn);
    if (!beh) return false;
    Field<int32_t>(beh, Behavior_LeaveActionStation) = how;
    return true;
}

void SetSelectable(APawn* pawn, bool selectable) {
    static std::vector<std::pair<APawn*, uint32_t>> s_saved;   // pawn, its two bits before
    EngineBridge& eb = EngineBridge::Get();
    UObject* beh = (pawn && eb.IsA(pawn, "BioPawn")) ? Field<UObject*>(pawn, BioPawn_Behavior) : nullptr;
    if (!beh || !eb.IsA(beh, "BioActorBehavior")) return;
    uint32_t& f = Field<uint32_t>(beh, Behavior_Flags274);
    const uint32_t bits = Behavior_bTargetable | Behavior_bTargetableOverride;
    auto it = std::find_if(s_saved.begin(), s_saved.end(), [pawn](const auto& e) { return e.first == pawn; });
    const uint32_t before = f;
    if (!selectable) {
        if (it == s_saved.end()) s_saved.emplace_back(pawn, f & bits);
        f = (f | Behavior_bTargetableOverride) & ~Behavior_bTargetable;
    } else if (it != s_saved.end()) {
        f = (f & ~bits) | it->second;
        s_saved.erase(it);
    }
    if (f != before) {
        char line[160];
        snprintf(line, sizeof(line), "PortGame (ME1): %s %s (behavior flags 0x%X -> 0x%X)", eb.NameWithNumber(pawn).c_str(),
                 selectable ? "can be selected again" : "can't be selected (no Talk prompt)", before, f);
        Log(line);
    }
}

// ---- Powers (behavior m_powers: BioPower nmPower 0x6C8, cooldown 0x708, m_nEnabled 0x70C) ---------------------------
std::vector<PowerInfo> PowersOf(APawn* pawn) {
    std::vector<PowerInfo> out;
    EngineBridge& eb = EngineBridge::Get();
    if (!pawn || !eb.IsA(pawn, "BioPawn")) return out;
    UObject* beh = Field<UObject*>(pawn, BioPawn_Behavior);
    if (!beh || !eb.IsA(beh, "BioEpicPawnBehavior")) return out;
    auto& powers = Field<TArray<UObject*>>(beh, EpicBehavior_Powers);
    for (int i = 0; powers.Data && i < powers.Count && i < 32; ++i) {
        UObject* pw = powers.Data[i];
        if (!pw || !eb.IsLiveObject(pw)) continue;
        PowerInfo info;
        info.name = Field<FNameRaw>(pw, Power_nmPower);
        info.label = eb.FNameToString(info.name);
        if (info.label.empty() || info.label == "None") continue;
        info.rank = Field<int32_t>(pw, Power_Enabled) > 0 ? 1.0f : 0.0f;
        info.cooldown = Field<float>(pw, Power_CooldownRemaining);
        // v0.21.19 (me1-qa 001424: Garrus's Alt+1..3 were Rifle_Butt, Pistol_Whip and Shield Boost, and his Damping, EMP,
        // Sabotage and Adrenaline sat at 5-9): a power the game's own wheel can't map (melee) isn't one of ours to cast
        info.passive = Field<uint8_t>(pw, Power_HUDType) == PowerHUD_NotMappable;
        // v0.21.21 (me1-qa 001426/001429: AW_Suppression never started 38-49 s after a krogan's own Suppression): the game's
        // suppression count on the power (BioGameEffectSuppression is native; the count is what BioPower keeps)
        info.suppressed = Field<int32_t>(pw, Power_SuppressedCount) > 0;
        out.push_back(info);
    }
    return out;
}

// v0.20.13 (000510 E32-1: Shepard's Barrier was aimed at the geth drone on both screens, and no OnImpact came on the client):
// every ME1 script that acts only when oImpacted == oCaster is a buff (SFXGameContent_Powers.txt); such a cast is aimed at
// its caster. Matched by the power's name (KF_Barrier, AT_Immunity, AR_ShieldBoost, FT_/EMT_Adrenaline, LW_Marksman, ...).
bool IsSelfBuffLE1(const std::string& power) {
    std::string l = power;
    for (char& c : l) c = static_cast<char>(tolower(static_cast<unsigned char>(c)));
    for (const char* b : { "barrier", "immunity", "shieldboost", "adrenaline", "marksman", "overkill", "entrench", "assassin",
                           "snipercrit", "regen", "takedown" })
        if (l.find(b) != std::string::npos) return true;
    return false;
}

// v0.20.20 (000552 E38-1/E38-2): Shepard's EMP ordered at BioPawn_20 (SquadOrderUsePower with his behavior's target set)
// ran as a cast at a spot with no pawn within 400 units, so the host sent no target and the client's copy, given none,
// never started it. The target of the last order per caster is kept 6 s; the host's cast reader falls back to it.
struct OrderTarget { APawn* caster; AActor* target; double ms; };
static std::vector<OrderTarget> s_orderTargets;
void NoteOrderTargetLE1(APawn* caster, AActor* target) {
    if (!caster) return;
    for (OrderTarget& o : s_orderTargets) if (o.caster == caster) { o.target = target; o.ms = EngineBridge::NowMs(); return; }
    if (s_orderTargets.size() >= 8) s_orderTargets.erase(s_orderTargets.begin());
    s_orderTargets.push_back({ caster, target, EngineBridge::NowMs() });
}
// v0.21.190 (E2269-3, me1-qa 002115/002263: our own cast's look flew at the camera's spot 3908/5908 units out, not at the ordered
// enemy): on our possessed squadmate's cast with an order target and no target in its BioActivePower, the power is pointed at the
// target (BioActivePower.SetTargetActor/SetTargetLocation, natives) at its StartPhase. Probe `castaim on|off`.
static bool s_ownCastAim = true;
void SetOwnCastAimLE1(bool on) {
    s_ownCastAim = on;
    Log(std::string("PortGame (ME1): castaim ") + (on ? "on: our own cast with an order target is pointed at it" : "off: our own cast keeps the game's aim"));
}
static AActor* RecentOrderTarget(APawn* caster, double* agoMs) {
    EngineBridge& eb = EngineBridge::Get();
    for (const OrderTarget& o : s_orderTargets) {
        if (o.caster != caster || !o.target || o.target == caster) continue;
        const double ago = EngineBridge::NowMs() - o.ms;
        if (ago > 6000.0 || !eb.IsLiveObject(o.target) || eb.IsPendingKill(o.target)) return nullptr;
        if (agoMs) *agoMs = ago;
        return o.target;
    }
    return nullptr;
}

// RESEARCH_LE1 D1: SquadOrderUsePower has no target parameter (the caster's behavior m_oCurrentTarget is the target),
// then ApplyTacticalOrders, as the game's UsePower cheat does; BioAiController.AddUsePower is the other path.
bool OrderPower(APawn* caster, const FNameRaw& power, AActor* target, std::string* why) {
    EngineBridge& eb = EngineBridge::Get();
    UObject* beh = (caster && eb.IsA(caster, "BioPawn")) ? Field<UObject*>(caster, BioPawn_Behavior) : nullptr;
    const bool selfBuff = IsSelfBuffLE1(eb.FNameToString(power));   // v0.20.13: a buff is aimed at its caster
    if (selfBuff) target = caster;
    else NoteOrderTargetLE1(caster, target);
    if (beh && target) Field<AActor*>(beh, Behavior_CurrentTarget) = target;
    UObject* pc = eb.PC();
    if (pc && eb.IsA(pc, "BioPlayerController")) {
        Parms::SquadOrderUsePower o{ power, caster };
        if (eb.Call(pc, "SquadOrderUsePower", "BioPlayerController", &o)) {
            Parms::NoParms n{};
            eb.Call(pc, "ApplyTacticalOrders", "BioPlayerController", &n);
            if (why) *why = std::string("SquadOrderUsePower + ApplyTacticalOrders") + (selfBuff ? " (a buff: aimed at the caster)" : "");
            return true;
        }
    }
    AController* ai = eb.ControllerOf(caster);
    if (ai && eb.IsA(ai, "BioAiController") && !eb.IsA(ai, "BioAI_Inactive")) {
        Parms::AddUsePower u{};
        u.nmPower = power;
        u.oTarget = target;
        u.bOrderedByPlayer = 1;
        u.fTimeOut = 5.0f;
        if (target) { const FVector l = eb.Location(target); u.vTarget = { l.X, l.Y, l.Z }; }
        if (eb.Call(ai, "AddUsePower", "BioAiController", &u) && u.ReturnValue) { if (why) *why = std::string("AddUsePower") + (selfBuff ? " (a buff: aimed at the caster)" : ""); return true; }
    }
    if (why) *why = "no order path took it";
    return false;
}

// ---- Other players' casts on every screen (v0.20.6, Track 3 item 5) -------------------------------------------------
// ME1 has no BioPawn.OnPowerCast and no fake-cast flag (SDK: UBioPower has none; ME2's m_bDisableDamageAndEffects is
// ME2's). The host's signal (v0.20.9) is BioPowerScript.StartPhase(ePhase, oCaster, fDuration), the event the running cast
// calls natively on its script at each phase, for every power incl. buffs (SFXGame.txt #16928). v0.20.6 used
// BioBaseSquad.OnMemberCasting, but 000486's function traces showed it only on enemy squads (BioSquadProxMine), never on
// the player's squad (BioSquadPlayer), with Shepard's and Tali's casts firing. On a client the copy really casts (BioAiController.AddUsePower, the
// UsePower cheat's path for an AI pawn; the copy's controller is our frozen BioAI_Inactive, whether it runs the queued
// cast is the open question of row E26-2) and every OnImpact of that cast's script is swallowed: ME1's power scripts
// apply all their effects, buffs included, in OnImpact (SFXGameContent_Powers.txt, e.g. BioThrowScript #1361,
// BioImmunityScript #903); StartPhase only reads values, except BioHealSquadScript / BioRepairScript, which spend medi-gel
// / omni-gel there (refused by name: PortCastFx's "heal" / "repair").
static UObject* CopyPowerNamed(APawn* pawn, const FNameRaw& name, std::string* list = nullptr) {
    EngineBridge& eb = EngineBridge::Get();
    UObject* beh = (pawn && eb.IsA(pawn, "BioPawn")) ? Field<UObject*>(pawn, BioPawn_Behavior) : nullptr;
    if (!beh || !eb.IsA(beh, "BioEpicPawnBehavior")) return nullptr;
    auto& powers = Field<TArray<UObject*>>(beh, EpicBehavior_Powers);
    // v0.20.9 (E26-1): exact name first; else a power whose name is the given one plus a suffix (`EL_Damping` ->
    // `EL_Damping_Delivery`: ME1's power names end in `_Delivery`), case-insensitive, for names typed into the probe.
    const std::string want = eb.FNameToString(name);
    UObject* byPrefix = nullptr;
    for (int i = 0; powers.Data && i < powers.Count && i < 32; ++i) {
        UObject* pw = powers.Data[i];
        if (!pw || !eb.IsLiveObject(pw)) continue;
        const FNameRaw n = Field<FNameRaw>(pw, Power_nmPower);
        if (n.Index == name.Index && n.Number == name.Number) return pw;
        const std::string have = eb.FNameToString(n);
        if (list) *list += (list->empty() ? "" : ", ") + have;
        if (!byPrefix && !want.empty() && have.size() > want.size() + 1 && have[want.size()] == '_' &&
            _strnicmp(have.c_str(), want.c_str(), want.size()) == 0)
            byPrefix = pw;
    }
    return byPrefix;
}

static bool ReadCastLE1(UObject*, FNameRaw&, AActor*&, FVector&) { return false; }   // ME1 reads the event (below)

static bool ReadCastEventLE1(UObject* script, void* parms, APawn*& caster, FNameRaw& name, AActor*& target, FVector& aim) {
    EngineBridge& eb = EngineBridge::Get();
    caster = nullptr;
    target = nullptr;
    aim = FVector();
    if (!parms || !script || !eb.IsA(script, "BioPowerScript")) return false;
    const auto* p = static_cast<const Parms::StartPhase*>(parms);
    if (p->ePhase != 1 && p->ePhase != 2) return false;   // BIO_POWER_CASTING, or RELEASE for a cast with no casting phase
    // One send per cast: a script seen in the last 4 s (its casting phase, then its release) is the same cast.
    struct Seen { UObject* script; double ms; };
    static Seen s_seen[16] = {};
    static int s_next = 0;
    const double now = EngineBridge::NowMs();
    for (const Seen& s : s_seen) if (s.script == script && now - s.ms < 4000.0) return false;
    s_seen[s_next] = { script, now };
    s_next = (s_next + 1) % 16;
    UObject* pw = Field<UObject*>(script, PowerScript_Power);
    APawn* who = static_cast<APawn*>(p->oCaster);
    if (!pw || !eb.IsLiveObject(pw) || !who || !eb.IsLiveObject(who) || !eb.IsA(who, "BioPawn")) return false;
    caster = who;
    name = Field<FNameRaw>(pw, Power_nmPower);
    // The target: the caster's own current target (SquadOrderUsePower and the AI set it), else, for a party caster, the
    // running cast's. 000493: the script's Outer is the caster pawn, not the BioActivePower, and Shepard's casts had no
    // current target; the BioActivePower whose m_oPowerScript is this script is found in GObjects (party casts only).
    std::string from = "none";
    UObject* outer = Field<UObject*>(script, Object_Outer);
    const bool selfBuff = IsSelfBuffLE1(eb.FNameToString(name));   // v0.20.13: sent with no target (the client aims it at its copy)
    if (selfBuff) from = "the caster (a buff)";
    if (UObject* beh = selfBuff ? nullptr : Field<UObject*>(who, BioPawn_Behavior)) {
        AActor* t = Field<AActor*>(beh, Behavior_CurrentTarget);
        if (t && t != who && eb.IsLiveObject(t) && !eb.IsPendingKill(t)) { target = t; aim = eb.Location(t); from = "its current target"; }
    }
    if (!target && !selfBuff && (who == eb.PlayerPawn() || Identify(who))) {
        UClass* apClass = eb.FindClass("BioActivePower");
        UObject* apObj = nullptr;   // v0.21.190
        TArray<UObject*>* objs = eb.GObjects();
        for (int32_t i = 0; apClass && objs && objs->Data && i < objs->Count; ++i) {
            UObject* o = objs->Data[i];
            if (!o || !eb.IsA(o, apClass) || Field<UObject*>(o, ActivePower_PowerScript) != script) continue;
            apObj = o;
            AActor* t = Field<AActor*>(o, ActivePower_TargetToAimAt);
            if (t && t != who && eb.IsLiveObject(t) && !eb.IsPendingKill(t)) { target = t; aim = eb.Location(t); from = "the cast"; }
            else {
                aim = Field<FVector>(o, ActivePower_LocationToAimAt);
                const FVector c = eb.Location(who);
                char b[120];
                snprintf(b, sizeof(b), "the cast (a spot at (%.0f, %.0f, %.0f), %.0f units from the caster)", aim.X, aim.Y, aim.Z,
                         std::sqrt((aim.X - c.X) * (aim.X - c.X) + (aim.Y - c.Y) * (aim.Y - c.Y) + (aim.Z - c.Z) * (aim.Z - c.Z)));
                from = b;
            }
            break;
        }
        // v0.20.20 (000552): the target of an order given in the last 6 s (our OrderPower, the probe's `cast`)
        double ago = 0.0;
        if (!target) if (AActor* t = RecentOrderTarget(who, &ago)) {
            target = t;
            aim = eb.Location(t);
            from += (from == "none" ? std::string() : "; ") + "the order's target (" + std::to_string(static_cast<int>(ago)) + " ms ago)";
            // v0.21.190 (E2269-3): our possessed squadmate's own cast (a client; the host's player pawn is Shepard) is pointed at it
            if (s_ownCastAim && apObj && eb.IsLiveObject(apObj) && who == eb.PlayerPawn() && Identify(who) &&
                !Field<AActor*>(apObj, ActivePower_TargetToAimAt)) {
                struct { AActor* oTarget; } st{ t };
                struct { FVector vLocation; } sl{ eb.Location(t) };
                const bool c1 = eb.Call(apObj, "SetTargetActor", "BioActivePower", &st);
                const bool c2 = eb.Call(apObj, "SetTargetLocation", "BioActivePower", &sl);
                AActor* now = Field<AActor*>(apObj, ActivePower_TargetToAimAt);
                const FVector l = Field<FVector>(apObj, ActivePower_LocationToAimAt), c = eb.Location(who);
                char b[200];
                snprintf(b, sizeof(b), "; pointed at it (SetTargetActor %s, SetTargetLocation %s: target %s, spot %.0f units from the caster)",
                         c1 ? "ok" : "FAILED", c2 ? "ok" : "FAILED", now == t ? "set" : (now ? "another" : "none"),
                         std::sqrt((l.X - c.X) * (l.X - c.X) + (l.Y - c.Y) * (l.Y - c.Y) + (l.Z - c.Z) * (l.Z - c.Z)));
                from += b;
            }
        }
        // v0.20.16 (000530 E34-2: Shepard's EMP at BioPawn_20 came as a spot; the client's copy, given no target, never cast):
        // the pawn nearest the spot is sent as the target (v0.20.20: within 1000 units, was 400; a spot with X or Y set)
        if (!target && (aim.X != 0.0f || aim.Y != 0.0f)) {
            APawn* best = nullptr;
            float bestD2 = 1000.0f * 1000.0f;
            for (APawn* c : eb.CollectPawns()) {
                if (!c || c == who || !eb.IsLiveObject(c) || eb.IsPendingKill(c)) continue;
                // v0.21.74 (me1-qa 001630: a client's targetless Throw was sent at the host's own Shepard, 690 units from the spot):
                // the party (our Shepard, Shepards, squad members) is never the target picked near a spot
                if (c == eb.PlayerPawn() || eb.IsA(c, "SFXPawn_Player") || Identify(c)) continue;
                const FVector l = eb.Location(c);
                const float dx = l.X - aim.X, dy = l.Y - aim.Y, dz = l.Z - aim.Z, d2 = dx * dx + dy * dy + dz * dz;
                if (d2 < bestD2) { bestD2 = d2; best = c; }
            }
            if (best) { target = best; from += "; the pawn nearest it, " + std::to_string(static_cast<int>(std::sqrt(bestD2))) + " units"; }
            else from += "; no pawn within 1000 units of it";
        }
    }
    // v0.20.12 (000504: the cap of 20 was used up before Shepard's EMP): each power name has its own count (first 12, then
    // every 25th), as PortCastFx's lines since v0.20.11.
    static std::unordered_map<std::string, int> s_logsBy;
    const std::string powerLabel = eb.FNameToString(name);
    const int nLog = ++s_logsBy[eb.NameWithNumber(caster) + "|" + powerLabel];   // v0.20.18 (000547): per caster and power
    if (nLog <= 12 || nLog % 25 == 0)
        Log("PortGame (ME1): StartPhase " + std::to_string(p->ePhase) + " " + eb.NameWithNumber(caster) + " " + powerLabel +
            (target ? " at " + eb.NameWithNumber(target) : std::string(" (no target)")) + ", target from " + from + "; script's outer " +
            (outer ? std::string(eb.Name(eb.ClassOf(outer))) : std::string("none")));
    return true;
}

// v0.20.14 (000517 E33-1: `no cast event of the copy here`): the host's Shepard's copy on a client has no AI controller (its
// Controller field still names our BioPlayerController, which drives our squadmate) and SquadOrderUsePower +
// ApplyTacticalOrders never starts its cast. It gets a BioAI_Inactive of its own, the frozen controller Tali's copy casts
// through (E26-1/E33-3). Controller.Possess unpossesses the pawn's old controller first (Engine.txt #1871), which would
// take our squadmate from our PlayerController: a stale Controller field naming our PC is cleared before. Our
// PlayerController.Possess of Shepard at the hand-back unpossesses it the same way; the orphaned controller is destroyed
// at the next cast (or kept for the next one while it still has the copy).
struct CastAI { APawn* copy; AController* ai; };
static std::vector<CastAI> s_castAIs;
static AController* CastControllerFor(APawn* copy, std::string& how) {
    EngineBridge& eb = EngineBridge::Get();
    for (auto it = s_castAIs.begin(); it != s_castAIs.end();) {
        const bool live = eb.IsLiveObject(it->ai) && !eb.IsPendingKill(it->ai);
        if (live && it->copy == copy && eb.ControllerOf(copy) == it->ai) return it->ai;
        if (live) {
            Parms::BoolReturn d{};
            eb.Call(it->ai, "Destroy", "Actor", &d);
            Log("PortGame (ME1): cast controller " + eb.NameWithNumber(it->ai) + " no longer has its copy: destroyed");
        }
        it = s_castAIs.erase(it);
    }
    UClass* cls = eb.FindClass("BioAI_Inactive");
    if (!cls) { how = "no BioAI_Inactive class"; return nullptr; }
    const FVector l = eb.Location(copy);
    Parms::ActorSpawn sp{};
    sp.SpawnClass = cls;
    sp.SpawnLocation = { l.X, l.Y, l.Z };
    sp.bNoCollisionFail = 1;
    eb.Call(copy, "Spawn", "Actor", &sp);
    AController* ai = static_cast<AController*>(sp.ReturnValue);
    if (!ai) { how = "Spawn(BioAI_Inactive) returned None"; return nullptr; }
    AController* old = eb.ControllerOf(copy);
    if (old && old == eb.PC() && eb.PlayerPawn() != copy) {
        Field<AController*>(copy, Pawn_Controller) = nullptr;   // stale: our PC drives another pawn
        how = "its stale controller field (our PlayerController) cleared; ";
    }
    if (!eb.PossessWithController(ai, copy)) {
        Parms::BoolReturn d{};
        eb.Call(ai, "Destroy", "Actor", &d);
        if (old && !eb.ControllerOf(copy)) Field<AController*>(copy, Pawn_Controller) = old;
        how += "Possess by a new BioAI_Inactive failed";
        return nullptr;
    }
    Parms::NoParms n{};
    eb.Call(ai, "Initialize", "BioAiController", &n);
    s_castAIs.push_back({ copy, ai });
    how += "given its own BioAI_Inactive " + eb.NameWithNumber(ai);
    Log("PortGame (ME1): " + eb.NameWithNumber(copy) + " " + how + " (it had " + (old ? eb.Name(eb.ClassOf(old)) : std::string("none")) + ")");
    return ai;
}

// v0.20.16 (000530 E34-3): our PlayerController.Possess of Shepard at the hand-back unpossessed this controller through
// script, and the client's game stopped ticking 0.1 s later (no ASI frame). Before that Possess the controller is now taken
// off the copy by hand and destroyed.
// v0.20.16b (000538 E36-1, full stall dump): the copy's Controller field must then name our PlayerController again, as it
// did before v0.20.14 gave it a cast controller. PlayerController.Possess(Shepard) calls UnPossess on that field, and with
// our PC there it lets go of the squadmate first. With the field cleared (0.20.16) the squadmate kept our PC in its own
// Controller field, its henchman AI's Possess right after called UnPossess on our PC, and that took Shepard away: both
// pawn links None, the world left in bPlayersOnly, PlayerTick never called again.
static void ReleaseCopyLE1(APawn* pawn) {
    EngineBridge& eb = EngineBridge::Get();
    for (auto it = s_castAIs.begin(); it != s_castAIs.end();) {
        if (it->copy != pawn) { ++it; continue; }
        AController* ai = it->ai;
        if (eb.IsLiveObject(ai) && !eb.IsPendingKill(ai)) {
            const bool held = eb.ControllerOf(pawn) == ai;
            AController* pc = reinterpret_cast<AController*>(eb.PC());
            if (held) Field<AController*>(pawn, Pawn_Controller) = pc;   // v0.20.16b: our PC, so its Possess unpossesses the squadmate
            Field<APawn*>(ai, Controller_Pawn) = nullptr;
            Parms::BoolReturn d{};
            eb.Call(ai, "Destroy", "Actor", &d);
            Log("PortGame (ME1): before our PlayerController takes " + eb.NameWithNumber(pawn) + " back: cast controller " + eb.NameWithNumber(ai) +
                (held ? " taken off it (its controller field names our PlayerController again, so the Possess lets go of our squadmate first)" : " (no longer its controller)") +
                " and destroyed (" + (d.ReturnValue ? "ok" : "Destroy said no") + ")");
        }
        it = s_castAIs.erase(it);
    }
}

static bool FakeCastLE1(APawn* copy, const FNameRaw& power, AActor* target, bool noFlag, UObject*& scriptOut, UObject*& powerOut, std::string* why) {
    EngineBridge& eb = EngineBridge::Get();
    scriptOut = powerOut = nullptr;
    auto fail = [&](const std::string& w) { if (why) *why = w; return false; };
    std::string have;
    UObject* pw = CopyPowerNamed(copy, power, &have);
    if (!pw) return fail("the copy has no such power (it has " + (have.empty() ? std::string("none") : have) + ")");
    const FNameRaw powerName = Field<FNameRaw>(pw, Power_nmPower);   // the copy's own name (a prefix may have matched)
    AController* ai = eb.ControllerOf(copy);
    // v0.20.13 (000510 E32-1): a buff plays on the copy itself, wherever the host's cast was aimed
    const bool selfBuff = IsSelfBuffLE1(eb.FNameToString(powerName));
    if (selfBuff) target = copy;
    // v0.20.20 (000552 E38-1/E38-2: the host's EMP came with no target and the copy's AddUsePower with none never started a
    // cast): a cast that isn't a buff is aimed at the living pawn nearest the copy that is hostile to it (within 4000 units).
    // Only the look: its OnImpact is swallowed either way.
    std::string aimNote;
    if (!target && !selfBuff) {
        APawn* best = nullptr;
        float bestD2 = 4000.0f * 4000.0f;
        const FVector c = eb.Location(copy);
        for (APawn* e : eb.CollectPawns()) {
            if (!e || e == copy || !eb.IsLiveObject(e) || eb.IsPendingKill(e) || !eb.IsA(e, "BioPawn")) continue;
            const FVector l = eb.Location(e);
            const float d2 = (l.X - c.X) * (l.X - c.X) + (l.Y - c.Y) * (l.Y - c.Y) + (l.Z - c.Z) * (l.Z - c.Z);
            if (d2 >= bestD2) continue;
            Parms::IsHostile h{ e, 0u };
            if (!eb.Call(copy, "IsHostile", "Pawn", &h) || !h.ReturnValue) continue;
            bestD2 = d2;
            best = e;
        }
        if (best) {
            target = best;
            aimNote = "; no target from the host: aimed at " + eb.NameWithNumber(best) + ", the nearest hostile, " +
                      std::to_string(static_cast<int>(std::sqrt(bestD2))) + " units from the copy";
        } else aimNote = "; no target from the host and no hostile within 4000 units: cast with none";
    }
    // The copy's own cooldown says nothing (its casts are the host's): cleared, or the cast is refused.
    const float cooldownWas = Field<float>(pw, Power_CooldownRemaining);   // v0.20.30: named if AddUsePower refuses
    Field<float>(pw, Power_CooldownRemaining) = 0.0f;
    if (UObject* beh = Field<UObject*>(copy, BioPawn_Behavior)) Field<AActor*>(beh, Behavior_CurrentTarget) = target;
    const std::string tail = std::string(noFlag ? "; no fake-cast flag in ME1" : "; OnImpact swallowed by its power") +
                             (selfBuff ? "; a buff: aimed at the copy itself, its OnImpact on itself let through" : "") + aimNote;
    std::string aiHow;
    if ((!ai || !eb.IsA(ai, "BioAiController")) && copy != eb.PlayerPawn()) {
        if (AController* own = CastControllerFor(copy, aiHow)) ai = own;
    }
    if (!ai || !eb.IsA(ai, "BioAiController")) {
        // v0.20.10 (000493 E29-1): the host's Shepard's copy on a client has no AI controller (its controller field names
        // our BioPlayerController). It casts the way the host's own Shepard is ordered to (RESEARCH_LE1 D1):
        // SquadOrderUsePower + ApplyTacticalOrders on our player controller.
        std::string how;
        if (!aiHow.empty()) how = "no own controller (" + aiHow + "); ";
        std::string order;
        const bool ordered = OrderPower(copy, powerName, target, &order);
        how += order;
        if (!ordered)
            return fail(std::string("the copy has no BioAiController (") + (ai ? eb.Name(eb.ClassOf(ai)) : "none") + ") and the order failed: " + how);
        powerOut = pw;
        if (why) *why = how + " (the copy's controller: " + (ai ? eb.Name(eb.ClassOf(ai)) : "none") + ")" + tail;
        return true;
    }
    // v0.20.10 (000493 E29-2): after a copy's first fake, every AddUsePower on its frozen BioAI_Inactive was refused for
    // minutes; the likely cause is the inactive AI never working off its queue, so the first cast's action stays in it.
    // A queue with actions is cleared first (ClearActionQueue, native), and a refusal clears it and tries once more.
    // v0.21.75 (D4, me1-qa 001634: the host's Shepard's copy on a client, AddUsePower accepted, no cast; its BioAI_Inactive sat in
    // BioAiController's state BioSeqAct_Movement, a Kismet move's latent state, where its queue isn't worked off; casts ran with
    // the controller in its own state BioAI_Inactive): a frozen controller in another state goes back to BioAI_Inactive first
    std::string stateFix;
    if (eb.IsA(ai, "BioAI_Inactive")) {
        Parms::NameReturn sn{};
        static FNameRaw s_inactive{};
        static bool s_haveInactive = false;
        if (!s_haveInactive) s_haveInactive = eb.FindName("BioAI_Inactive", s_inactive);
        if (s_haveInactive && eb.Call(ai, "GetStateName", "Object", &sn) && sn.ReturnValue.Index != s_inactive.Index) {
            const std::string was = eb.FNameToString(sn.ReturnValue);
            Parms::GotoState g{ s_inactive, {}, 0u, 0u };
            eb.Call(ai, "GotoState", "Object", &g);
            Parms::NameReturn now{};
            eb.Call(ai, "GetStateName", "Object", &now);
            stateFix = "; its controller was in state " + was + ", now " + eb.FNameToString(now.ReturnValue);
        }
    }
    Parms::BoolReturn has{};
    eb.Call(ai, "HasActions", "BioAiController", &has);
    const bool hadActions = has.ReturnValue != 0;
    if (hadActions) { Parms::BoolReturn c{}; eb.Call(ai, "ClearActionQueue", "BioAiController", &c); }
    auto add = [&]() {
        Parms::AddUsePower u{};
        u.nmPower = powerName;
        u.oTarget = target;
        u.bOrderedByPlayer = 1;
        u.fTimeOut = 5.0f;
        if (target) { const FVector l = eb.Location(target); u.vTarget = { l.X, l.Y, l.Z }; }
        return eb.Call(ai, "AddUsePower", "BioAiController", &u) && u.ReturnValue != nullptr;
    };
    bool ok = add(), retried = false;
    if (!ok) {
        Parms::BoolReturn c{};
        eb.Call(ai, "ClearActionQueue", "BioAiController", &c);
        retried = true;
        ok = add();
    }
    const std::string queue = std::string(hadActions ? "; its queue had actions (cleared)" : "") + (retried ? "; retried after clearing its queue" : "") + stateFix;
    auto yes = [&](UObject* o, const char* fn, const char* cls) {
        Parms::BoolReturn r{};
        if (!eb.Call(o, fn, cls, &r)) return std::string(fn) + " ?";
        return std::string(fn) + (r.ReturnValue ? " yes" : " no");
    };
    // v0.21.76 (D4, me1-qa 001636/001638: accepted, queued, never cast; on 13 Nov the same path's StartPhase came 27 ms after):
    // the game's checks are logged for accepted plays too (first 20), with the queue right after and the copy/controller pairing
    static int s_okChecks = 0;
    std::string okChecks;
    if (ok && s_okChecks < 20 && ++s_okChecks) {
        Parms::BoolReturn after{};
        eb.Call(ai, "HasActions", "BioAiController", &after);
        okChecks = "; checks: " + yes(pw, "IsEnabled", "BioPower") + ", " + yes(pw, "IsSuppressed", "BioPower") + ", " + yes(pw, "IsActive", "BioPower") +
                   ", " + yes(pw, "IsRequiredResourceAvailable", "BioPower") + ", controller " + yes(ai, "CanUsePowers", "BioAiController") +
                   ", " + yes(ai, "CanUseQueue", "BioAiController") +   // v0.21.77 (001645: every check yes, the queue never popped)
                   ", the copy's latent Kismet actions " + std::to_string(Field<TArray<UObject*>>(copy, Actor_LatentActions).Count) +
                   ", queue after " + (after.ReturnValue ? "holds it" : "empty (started or dropped)") + ", controller's pawn " +
                   (Field<APawn*>(ai, Controller_Pawn) == copy ? "is the copy" : "NOT the copy") + ", the copy's controller " +
                   (eb.ControllerOf(copy) == ai ? "is it" : "NOT it");
    }
    if (!ok) {
        // v0.20.30 (ME1 QA's 000642, E26-2: Garrus's Damping at the turret refused with a live target): what the game's own
        // checks say (BioPower's and the controller's natives), the cooldown we cleared, the target
        char cd[48];
        snprintf(cd, sizeof(cd), "cooldown was %.1f (cleared)", cooldownWas);
        std::string checks = yes(pw, "IsEnabled", "BioPower") + ", " + yes(pw, "IsSuppressed", "BioPower") + ", " + yes(pw, "IsActive", "BioPower") +
                             ", " + yes(pw, "IsRequiredResourceAvailable", "BioPower") + ", " + yes(pw, "IsRequiredWeaponEquipped", "BioPower") + ", controller " +
                             yes(ai, "CanUsePowers", "BioAiController") + ", " + cd;
        if (target) {
            const FVector a = eb.Location(copy), b = eb.Location(target);
            const float d = std::sqrt((a.X - b.X) * (a.X - b.X) + (a.Y - b.Y) * (a.Y - b.Y) + (a.Z - b.Z) * (a.Z - b.Z));
            checks += "; target " + eb.NameWithNumber(target) + " (" + eb.Name(eb.ClassOf(target)) + ", " + std::to_string(static_cast<int>(d)) + " units)";
        } else checks += "; no target";
        return fail(std::string("AddUsePower refused (controller ") + eb.Name(eb.ClassOf(ai)) + ")" + queue + "; the game's checks: " + checks);
    }
    powerOut = pw;   // its script exists only once the cast runs: matched through ScriptPowerLE1
    if (why) *why = std::string("AddUsePower on ") + eb.Name(eb.ClassOf(ai)) + (aiHow.empty() ? std::string() : " (" + aiHow + ")") + queue + okChecks + tail;
    return true;
}

static void EndFakeCastLE1(UObject*) {}   // no flag to clear in ME1

static UObject* ScriptPowerLE1(UObject* script) {
    EngineBridge& eb = EngineBridge::Get();
    if (!script || !eb.IsA(script, "BioPowerScript")) return nullptr;
    return Field<UObject*>(script, PowerScript_Power);
}

// v0.20.11 (000497: every Delivery fake swallowed 0 impacts): BioSpawnBeacon's own OnImpact does nothing; its EndPhase
// (RELEASE) spawns a BioPawn tagged 'TechBeacon' whose Owner is the caster (SpawnBeacon's SetOwner), and that pawn's own
// `*_Activation` power applies the effect. A script whose caster (the first BioPawn up its Outer chain, or its power's) is
// such a beacon names the beacon's owner.
static APawn* ScriptBeaconOwnerLE1(UObject* script) {
    EngineBridge& eb = EngineBridge::Get();
    if (!script || !eb.IsA(script, "BioPowerScript")) return nullptr;
    static FNameRaw s_beacon{};
    static bool s_have = false;
    static double s_lookedMs = -1e9;
    if (!s_have) {
        const double now = EngineBridge::NowMs();
        if (now - s_lookedMs < 5000.0) return nullptr;
        s_lookedMs = now;
        if (!(s_have = eb.FindName("TechBeacon", s_beacon))) return nullptr;
    }
    auto pawnUp = [&](UObject* o) -> AActor* {
        for (int i = 0; o && i < 4; ++i, o = Field<UObject*>(o, Object_Outer))
            if (eb.IsA(o, "BioPawn")) return reinterpret_cast<AActor*>(o);
        return nullptr;
    };
    AActor* caster = pawnUp(Field<UObject*>(script, Object_Outer));
    if (!caster) {
        UObject* pw = Field<UObject*>(script, PowerScript_Power);
        if (pw && eb.IsLiveObject(pw)) caster = pawnUp(Field<UObject*>(pw, Object_Outer));
    }
    if (!caster) return nullptr;
    const FNameRaw tag = eb.TagOf(caster);
    if (tag.Index != s_beacon.Index || tag.Number != s_beacon.Number) return nullptr;
    AActor* owner = Field<AActor*>(caster, Actor_Owner);
    if (!owner || !eb.IsLiveObject(owner) || !eb.IsA(owner, "BioPawn")) return nullptr;
    return reinterpret_cast<APawn*>(owner);
}

// v0.20.12 (user decision 1 Nov: buff glows on other screens): an OnImpact's caster and impacted actor. Every ME1 script
// that acts when oImpacted == oCaster is a buff on the caster (SFXGameContent_Powers: BioBarrierScript, BioImmunityScript,
// BioShieldBoostScript, BioAdrenalineScript, BioMarksmanScript, BioOverkillScript, BioShieldEntrenchScript, ...); the
// damage scripts return early for a friend (GetFactionRelationship), and the medi-gel / omni-gel ones are never replayed.
static bool ImpactActorsLE1(const void* parms, AActor*& caster, AActor*& impacted) {
    if (!parms) return false;
    const auto* p = static_cast<const Parms::OnImpact*>(parms);
    caster = static_cast<AActor*>(p->oCaster);
    impacted = static_cast<AActor*>(p->oImpacted);
    EngineBridge& eb = EngineBridge::Get();
    if (caster && !eb.IsLiveObject(caster)) caster = nullptr;
    if (impacted && !eb.IsLiveObject(impacted)) impacted = nullptr;
    return true;
}

// v0.21.7 (the 13 Nov session's D3: a client's power pick was cast by the host and shown to everyone but the caster, whose own
// screen showed nothing): the caster's own look. Our possessed squadmate is PC.Pawn, so FakeCastLE1 orders it the way the host's
// Shepard copy is (SquadOrderUsePower + ApplyTacticalOrders); PortCastFx tracks it as our own fake (its OnImpact swallowed, no
// damage report from it), the host's cast is the real one.
static bool OwnCastLE1(APawn* me, const FNameRaw& power, AActor* target, UObject*& scriptOut, UObject*& powerOut, std::string* why) {
    if (IsMeleePowerLE1(EngineBridge::Get().FNameToString(power))) {   // the melee trial (RUNT2 000326: a squad order starts no strike): the host's way
        scriptOut = nullptr;
        powerOut = CopyPowerNamed(me, power, nullptr);
        APawn* at = target && EngineBridge::Get().IsA(target, "BioPawn") ? static_cast<APawn*>(target) : nullptr;
        std::string how;
        const bool ok = powerOut && MeleeLE1(me, power, at, how);
        if (why) *why = powerOut ? how : "our squadmate has no such power";
        return ok;
    }
    return FakeCastLE1(me, power, target, false, scriptOut, powerOut, why);
}

static CastSupport MakeCastSupportLE1() {
    CastSupport cs{ &ReadCastLE1, &FakeCastLE1, &EndFakeCastLE1 };
    cs.castEvent = "StartPhase";   // v0.20.9 (was OnMemberCasting)
    cs.readEvent = &ReadCastEventLE1;
    cs.scriptPower = &ScriptPowerLE1;
    cs.scriptBeaconOwner = &ScriptBeaconOwnerLE1;   // v0.20.11
    cs.impactActors = &ImpactActorsLE1;             // v0.20.12
    cs.releaseCopy = &ReleaseCopyLE1;               // v0.20.16
    cs.ownCast = &OwnCastLE1;                       // v0.21.7 (D3)
    return cs;
}
static const CastSupport kCastSupportLE1 = MakeCastSupportLE1();
static const bool s_castRegistered = (RegisterCastSupport(&kCastSupportLE1), true);

// ---- Hit reactions (v0.20.23, ME1 QA's 000599) ----------------------------------------------------------------------
// The host's hit runs BioPawn.TakeDamage -> ProxyTakeDamage -> BioPawnBehavior.PlayDamageAnim(fDamage, vMomentum): it raises
// m_bPlayDamageAnim with m_vDamageAnimDir = the momentum and m_fDamageAnimMag = damage / max health / the pawn type's
// threshold (at most 1), and the anim tree's BioAnimNodeBlendByDamage plays it (front/rear/left/right by the direction).
// A ragdolling hit (AddImpulse) or a death raises nothing. Code: bits 0-4 the direction's yaw in 32 steps, bits 5-7 the
// size in sevenths n / 7 (v0.20.24; v0.20.23 sent eighths (n + 1) / 8). A client's copy gets the same call with that direction, then the size written over.
static UObject* PawnBehaviorOf(APawn* pawn) {
    if (!pawn) return nullptr;
    EngineBridge& eb = EngineBridge::Get();
    UObject* beh = Field<UObject*>(pawn, BioPawn_Behavior);
    return (beh && eb.IsLiveObject(beh) && eb.IsA(beh, "BioPawnBehavior")) ? beh : nullptr;
}
static bool ReactPendingLE1(APawn* pawn) {
    UObject* beh = PawnBehaviorOf(pawn);
    return beh && (Field<uint32_t>(beh, PawnBehavior_Flags578) & PawnBehavior_bPlayDamageAnim) != 0;
}
static bool ReactReadLE1(APawn* pawn, const void* parms, uint8_t& code, std::string& what) {
    UObject* beh = PawnBehaviorOf(pawn);
    if (!beh) return false;
    EngineBridge& eb = EngineBridge::Get();
    FVectorRaw dir = Field<FVectorRaw>(beh, PawnBehavior_DamageAnimDir);
    const char* from = "the hit's push";
    if (std::fabs(dir.X) + std::fabs(dir.Y) < 0.001f && parms) {
        // no push (some powers): from whoever hit it, toward it
        Parms::TakeDamage td; memcpy(&td, parms, sizeof(td));
        AActor* by = nullptr;
        if (td.InstigatedBy && eb.IsLiveObject(static_cast<UObject*>(td.InstigatedBy))) by = Field<AActor*>(td.InstigatedBy, Controller_Pawn);
        if (by && eb.IsLiveObject(by)) {
            const FVector d = eb.Location(pawn) - eb.Location(by);
            dir = { d.X, d.Y, 0.0f };
            from = "from its attacker";
        }
    }
    double yaw = 0.0;
    if (std::fabs(dir.X) + std::fabs(dir.Y) >= 0.001f) yaw = std::atan2(static_cast<double>(dir.Y), static_cast<double>(dir.X));
    else from = "no direction";
    if (yaw < 0) yaw += 2.0 * 3.14159265358979;
    const int step = static_cast<int>(std::lround(yaw / (2.0 * 3.14159265358979) * 32.0)) & 31;
    float mag = Field<float>(beh, PawnBehavior_DamageAnimMag);
    if (!(mag > 0.0f)) mag = 0.0f;
    if (mag > 1.0f) mag = 1.0f;
    // v0.20.24 (000603: a host 0.00 arrived as 0.12): sevenths, 0 kept; a reaction of size 0 shows nothing and isn't sent
    int size = static_cast<int>(std::lround(mag * 7.0f));
    size = size < 0 ? 0 : (size > 7 ? 7 : size);
    if (size == 0) { what = "size 0"; return false; }
    code = static_cast<uint8_t>(step | (size << 5));
    char b[96];
    snprintf(b, sizeof(b), "yaw %d/32 %s, size %.2f", step, from, mag);
    what = b;
    return true;
}
static bool ReactPlayLE1(APawn* copy, uint8_t code, std::string& what) {
    UObject* beh = PawnBehaviorOf(copy);
    if (!beh) { what = "no BioPawnBehavior"; return false; }
    EngineBridge& eb = EngineBridge::Get();
    if (eb.IsDownOrDead(copy)) { what = "dead"; return false; }
    const double yaw = (code & 31) * (2.0 * 3.14159265358979 / 32.0);
    const float mag = static_cast<float>((code >> 5) & 7) / 7.0f;   // v0.20.24: sevenths
    Parms::PlayDamageAnim p{};
    p.fDamage = 1.0f;
    p.vMomentum = { static_cast<float>(std::cos(yaw) * 1000.0), static_cast<float>(std::sin(yaw) * 1000.0), 0.0f };
    if (!eb.Call(beh, "PlayDamageAnim", "BioPawnBehavior", &p)) { what = "PlayDamageAnim refused"; return false; }
    Field<float>(beh, PawnBehavior_DamageAnimMag) = mag;
    const bool up = (Field<uint32_t>(beh, PawnBehavior_Flags578) & PawnBehavior_bPlayDamageAnim) != 0;
    char b[96];
    snprintf(b, sizeof(b), "yaw %d/32, size %.2f, flag %s", code & 31, mag, up ? "up" : "NOT up");
    what = b;
    return up;
}
// v0.20.24: a client's reported hit on the host's pawn: the game's PlayDamageAnim with the real damage (its own size rule)
static bool ReactApplyLE1(APawn* pawn, float damage, const FVector& momentum, std::string& what) {
    UObject* beh = PawnBehaviorOf(pawn);
    if (!beh) { what = "no BioPawnBehavior"; return false; }
    EngineBridge& eb = EngineBridge::Get();
    if (eb.IsDownOrDead(pawn)) { what = "dead"; return false; }
    Parms::PlayDamageAnim p{};
    p.fDamage = damage;
    p.vMomentum = { momentum.X, momentum.Y, momentum.Z };
    if (!eb.Call(beh, "PlayDamageAnim", "BioPawnBehavior", &p)) { what = "PlayDamageAnim refused"; return false; }
    const bool up = (Field<uint32_t>(beh, PawnBehavior_Flags578) & PawnBehavior_bPlayDamageAnim) != 0;
    char b[96];
    snprintf(b, sizeof(b), "damage %.0f, size %.2f, flag %s", damage, Field<float>(beh, PawnBehavior_DamageAnimMag), up ? "up" : "NOT up");
    what = b;
    return up;
}
// v0.20.27 (000619): the hit's damage and its instigator (a Controller: its pawn, and whether it is our own PlayerController)
static void ReactDescribeLE1(const void* parms, std::string& what) {
    EngineBridge& eb = EngineBridge::Get();
    Parms::TakeDamage td; memcpy(&td, parms, sizeof(td));
    std::string by = "nobody";
    if (td.InstigatedBy && eb.IsLiveObject(static_cast<UObject*>(td.InstigatedBy))) {
        UObject* c = static_cast<UObject*>(td.InstigatedBy);
        AActor* p = eb.IsA(c, "Controller") ? Field<AActor*>(c, Controller_Pawn) : nullptr;
        by = eb.NameWithNumber(c) + (p && eb.IsLiveObject(p) ? " (" + eb.NameWithNumber(p) + ")" : std::string());
        if (APawn* me = eb.PlayerPawn(); me && Field<UObject*>(me, Pawn_Controller) == c) by += ", ours";
    }
    char b[64];
    snprintf(b, sizeof(b), "damage %.1f", td.Damage);
    what = std::string(b) + " by " + by;
}
// v0.20.87 (the 8 Nov session, problem 8: 95 hits logged "no drop: nothing to report" against 5 damage reports): a hit's damage
// and instigator from BioPawn.TakeDamage's parms, for me2-code's PortReact report-by-damage (a616fed)
static bool ReactHitDamageLE1(const void* parms, float& damage, UObject*& instigator) {
    if (!parms) return false;
    Parms::TakeDamage td; memcpy(&td, parms, sizeof(td));
    if (!std::isfinite(td.Damage) || td.Damage <= 0.0f || td.Damage > 1.0e6f) return false;
    damage = td.Damage;
    instigator = static_cast<UObject*>(td.InstigatedBy);
    return true;
}
static ReactSupport MakeReactSupportLE1() {
    ReactSupport rs{ "TakeDamage", &ReactPendingLE1, &ReactReadLE1, &ReactPlayLE1 };
    rs.apply = &ReactApplyLE1;
    rs.describe = &ReactDescribeLE1;
    rs.hitDamage = &ReactHitDamageLE1;
    return rs;
}
static const ReactSupport kReactSupportLE1 = MakeReactSupportLE1();
static const bool s_reactRegistered = (RegisterReactSupport(&kReactSupportLE1), true);

// ---- Conversations (E1/E2: m_oCurrentConversation 0xB1C; no current-reply field and no interrupts in ME1) ------------
bool ReadConversation(ConvState& out) {
    out = ConvState{};
    EngineBridge& eb = EngineBridge::Get();
    UObject* wi = eb.WorldInfo();
    UObject* conv = (wi && eb.IsA(wi, "BioWorldInfo")) ? Field<UObject*>(wi, BioWorldInfo_CurrentConversation) : nullptr;
    if (!conv || !eb.IsLiveObject(conv)) return false;
    out.active = true;
    out.conv = conv;
    out.resRef = Field<int32_t>(conv, Conversation_ResRefID);
    out.entry = Field<int32_t>(conv, Conversation_CurrentEntry);
    out.selected = Field<int32_t>(conv, Conversation_SelectedReply);
    out.owner = Field<UObject*>(conv, Conversation_Owner);
    out.speaker = Field<UObject*>(conv, Conversation_Speaker);
    out.listener = Field<UObject*>(conv, Conversation_Listener);
    out.reply = -1;
    out.ended = (Field<uint32_t>(conv, Conversation_Flags2C0) & Conversation_bConversationEnded) != 0;
    auto& idx = Field<TArray<int32_t>>(conv, Conversation_ReplyIndices);
    for (int i = 0; idx.Data && i < idx.Count && i < 12; ++i) out.replies.push_back(idx.Data[i]);
    return true;
}

int ConversationOpAmbient(UObject* op) {
    EngineBridge& eb = EngineBridge::Get();
    if (!op || !eb.IsA(op, "BioSeqAct_StartConversation")) return -1;
    UObject* conv = Field<UObject*>(op, StartConversation_Conv);
    if (!conv || !eb.IsLiveObject(conv) || !eb.IsA(conv, "BioConversation")) return -1;
    return (Field<uint32_t>(conv, Conversation_Flags2C0) & Conversation_bAmbient) ? 1 : 0;
}

UObject* SelectionTarget() {
    EngineBridge& eb = EngineBridge::Get();
    UObject* pc = eb.PC();
    UObject* sel = (pc && eb.IsA(pc, "BioPlayerController")) ? Field<UObject*>(pc, BioPC_PlayerSelection) : nullptr;
    return (sel && eb.IsLiveObject(sel)) ? Field<UObject*>(sel, PlayerSelection_CurrentTarget) : nullptr;
}

bool ChooseReply(UObject* conv, int32_t index) {
    if (!conv) return false;
    // v0.20.137 (ME1 QA 001274: QueueReply at a position whose reply index is -1 crashed the game, +0xc7c16d): only a real reply
    auto& idx = Field<TArray<int32_t>>(conv, Conversation_ReplyIndices);
    if (index < 0 || !idx.Data || index >= idx.Count || idx.Data[index] < 0) {
        Log("PortGame (ME1): reply " + std::to_string(index) + " isn't on this wheel (" + std::to_string(idx.Data ? idx.Count : 0) + " entries); not queued");
        return false;
    }
    Parms::ConvReply r{ index, 0 };
    return EngineBridge::Get().Call(conv, "QueueReply", "BioConversation", &r) && r.ReturnValue != 0;
}

// v0.21.52 (the 23 Nov session: B8's client crash 0.2 s after PortTalk's forced end, BioSeqAct_StartConversation.Deactivated
// twice; B1/A7 "a conversation is already running here" after an "ended here"): BioConversation.EndConversation alone left
// BioWorldInfo.m_oCurrentConversation set, so UpdateConversation ended it a second time. The game's own end is
// BioWorldInfo.EndCurrentConversation (SFXGame: UpdateConversation and the wheel's failed QueueReply call it; native).
// v0.21.58: the game mode and the player camera's current mode (probe `cammode`, and each stale-talk end)
std::string CameraModeLE1() {
    EngineBridge& eb = EngineBridge::Get();
    UObject* pc = eb.PC();
    UObject* cam = pc && eb.IsLiveObject(pc) ? Field<UObject*>(pc, PC_PlayerCamera) : nullptr;
    UObject* mode = cam && eb.IsLiveObject(cam) && eb.IsA(cam, "SFXCameraNativeBase") ? Field<UObject*>(cam, SFXCamera_CurrentCameraMode) : nullptr;
    FVector at; FRotator r; float fov = 0;
    const bool pov = eb.GetCameraPOV(at, r, fov);
    char b[64];
    const bool off = cam && eb.IsLiveObject(cam) && eb.IsA(cam, "SFXCameraNativeBase") && (Field<uint32_t>(cam, SFXCamera_Flags58C) & SFXCamera_bDisabled);
    snprintf(b, sizeof b, ", fov %.0f%s", pov ? fov : -1.0f, off ? ", switched off (it keeps its last picture)" : "");
    return std::string("game mode ") + ModeName(eb.CurrentGameMode()) + ", camera " + (cam ? eb.Name(eb.ClassOf(cam)) : std::string("none")) + " mode " +
           (mode && eb.IsLiveObject(mode) ? eb.NameWithNumber(mode) + " (" + eb.Name(eb.ClassOf(mode)) + ")" : std::string("none")) + b;
}

static bool EndStaleConversationLE1(UObject* conv, std::string& how) {
    EngineBridge& eb = EngineBridge::Get();
    UObject* wi = eb.WorldInfo();
    if (!conv || !wi || !eb.IsA(wi, "BioWorldInfo")) { how = "no BioWorldInfo"; return false; }
    if (Field<UObject*>(wi, BioWorldInfo_CurrentConversation) != conv) { how = "not the world's current conversation: left alone"; return false; }
    if (!eb.Call(wi, "EndCurrentConversation", "BioWorldInfo", nullptr)) { how = "BioWorldInfo.EndCurrentConversation refused"; return false; }
    UObject* after = Field<UObject*>(wi, BioWorldInfo_CurrentConversation);
    how = after == conv ? "BioWorldInfo.EndCurrentConversation; still the world's current" : "BioWorldInfo.EndCurrentConversation; cleared";
    // v0.21.55 (me1-qa 001562: 12 s after a forced end the client still showed the conversation's letterbox and close-up): the
    // conversation panel goes the game's way too, MassEffectGuiManager.HideConversationGui (SFXGame.txt #21434: removes the
    // 'Conversation' panel if it is up and calls BioPlayerController.EndConversationMode)
    how += "; before the panel: " + CameraModeLE1();
    if (after != conv) {
        UObject* pc = eb.PC();
        Parms::ObjectReturn r{ nullptr };
        UObject* mgr = (pc && eb.Call(pc, "GetScaleFormManager", "PlayerController", &r)) ? static_cast<UObject*>(r.ReturnValue) : nullptr;
        if (mgr && eb.IsLiveObject(mgr) && eb.IsA(mgr, "MassEffectGuiManager"))
            how += eb.Call(mgr, "HideConversationGui", "MassEffectGuiManager", nullptr) ? "; HideConversationGui called" : "; HideConversationGui FAILED";
        else how += "; no MassEffectGuiManager for the panel";
    }
    return after != conv;
}
static const bool s_endStaleRegistered = (RegisterEndStaleConversation(&EndStaleConversationLE1), true);

bool ReadInterrupt(UObject*, bool& enabled, bool& activated, int& type) { enabled = activated = false; type = 0; return false; }   // ME1 has none
bool TakeInterrupt(UObject*) { return false; }

// LE1 EGameModes: 0 Default, 1 Vehicle, 2 PowerWheel, 3 WeaponWheel, 4 Command, 5 Conversation, 6 Cinematic, 7 GUI,
// 8 Movie, 9 Galaxy, 10 Minigame, 11 Photo, 12 FlyCam.
bool IsConversationMode(int mode) { return mode == 5; }
bool IsCinematicMode(int mode) { return mode == 6 || mode == 8; }
bool IsGalaxyMode(int mode) { return mode == 9; }   // v0.20.115: ME1 reads 9 (Galaxy) at the galaxy map (8 Nov host log 19:58:44)
bool IsMenuMode(int mode) { return mode == 2 || mode == 3 || mode == 4 || mode == 7 || mode == 9 || mode == 10 || mode == 11 || mode == 12; }
UObject* GameModeObject(int mode) {
    EngineBridge& eb = EngineBridge::Get();
    UObject* pc = eb.PC();
    UObject* mgr = (pc && eb.IsA(pc, "BioPlayerController")) ? Field<UObject*>(pc, BioPC_GameModeManager) : nullptr;
    if (!mgr || mode < 0) return nullptr;
    auto& modes = Field<TArray<UObject*>>(mgr, GameModeManager_GameModes);
    return (modes.Data && mode < modes.Count && mode < 32) ? modes.Data[mode] : nullptr;
}
const char* SpecialSectionName(int mode) { return mode == 1 ? "the Mako" : nullptr; }
const char* ModeName(int m) {
    static const char* k[] = { "Default", "Vehicle", "PowerWheel", "WeaponWheel", "Command", "Conversation", "Cinematic",
                               "GUI", "Movie", "Galaxy", "Minigame", "Photo", "FlyCam" };
    return (m >= 0 && m < 13) ? k[m] : "?";
}

// ---- Pausing (F1/F2: bPlayersOnly 0x790 & 0x80 and m_bPausedByFocusLoss 0xC88 & 0x20000) -------------------------------
std::string ClearPause() {
    EngineBridge& eb = EngineBridge::Get();
    UObject* wi = eb.WorldInfo();
    if (!wi) return {};
    std::string what;
    uint32_t& f = Field<uint32_t>(wi, WorldInfo_Flags790);
    if (f & (WorldInfo_bPlayersOnly | WorldInfo_bPlayersOnlyPending)) { f &= ~(WorldInfo_bPlayersOnly | WorldInfo_bPlayersOnlyPending); what = "bPlayersOnly"; }
    if (eb.IsA(wi, "BioWorldInfo")) {
        uint32_t& g = Field<uint32_t>(wi, BioWorldInfo_FlagsC88);
        if (g & BioWorldInfo_bPausedByFocusLoss) { g &= ~BioWorldInfo_bPausedByFocusLoss; what += what.empty() ? "focus loss" : " + focus loss"; }
    }
    return what;
}

// ---- Doors (BioDoor : BioArtPlaceable; its behavior's FSM: 'Closed' / 'Opened' (GetCurrentState / SetState)) ---------
static uint8_t DoorStateOf(EngineBridge& eb, UObject* beh) {
    Parms::NameReturn n{};
    if (!eb.Call(beh, "GetCurrentState", "BioArtPlaceableBehavior", &n)) return 2;
    const std::string s = Lower(eb.FNameToString(n.ReturnValue));
    if (s == "closed") return 0;
    if (s == "opened") return 1;
    static std::set<std::string> s_logged;      // a locked or broken door: its state name, once
    if (s_logged.size() < 16 && s_logged.insert(s).second) Log("PortGameLE1: a door in state '" + s + "' (neither Closed nor Opened: not synced)");
    return 2;
}

std::vector<DoorInfo> Doors() {
    std::vector<DoorInfo> out;
    EngineBridge& eb = EngineBridge::Get();
    UClass* cls = eb.FindClass("BioDoor");
    TArray<UObject*>* objs = eb.GObjects();
    if (!cls || !objs || !objs->Data) return out;
    ClassScan doors(cls);   // v0.21.364 (me1-qa 004219: PortWorld up to 35-60 ms in one frame; this walk checked every object's memory)
    for (int i = 0; i < objs->Count; ++i) {
        UObject* o = objs->Data[i];
        if (!o || !doors.Is(o) || eb.IsPendingKill(o)) continue;
        if (strncmp(eb.Name(o), "Default__", 9) == 0 || Field<UObject*>(o, Actor_WorldInfo) != eb.WorldInfo()) continue;
        UObject* beh = Field<UObject*>(o, ArtPlaceable_Behavior);
        if (!beh || !eb.IsLiveObject(beh) || !eb.IsA(beh, "BioArtPlaceableBehavior")) continue;
        out.push_back({ static_cast<AActor*>(o), DoorStateOf(eb, beh) });
    }
    return out;
}

bool SetDoorState(AActor* door, uint8_t state) {
    EngineBridge& eb = EngineBridge::Get();
    if (!door || state > 1 || !eb.IsA(door, "BioDoor")) return false;
    UObject* beh = Field<UObject*>(door, ArtPlaceable_Behavior);
    if (!beh || !eb.IsLiveObject(beh)) return false;
    static FNameRaw s_open{}, s_closed{};
    static bool s_have = false;
    if (!s_have) s_have = eb.FindName("Opened", s_open) && eb.FindName("Closed", s_closed);
    if (!s_have) return false;
    Parms::ArtSetState p{};
    p.ToState = state ? s_open : s_closed;
    const bool ok = eb.Call(beh, "SetState", "BioArtPlaceableBehavior", &p) && p.ReturnValue != 0;
    // v0.20.56 (the 5 Nov ME1 session: "door BioDoor_5 1 -> 0 (the host's): refused here" on the Normandy, in Port Hanshan and the
    // Citadel): why a door here won't take the host's close, once per door. ME1 doors open and close by themselves around a pawn
    // (BioDoor.BioDoProximityCheck, m_oPlayerWithinDoorProximity, m_fFarCloseDistance).
    static std::set<std::string> s_whyLogged;
    if (!ok && state == 0 && s_whyLogged.size() < 32 && s_whyLogged.insert(eb.FullPath(door, 16)).second) {
        Parms::NameReturn cur{};
        eb.Call(beh, "GetCurrentState", "BioArtPlaceableBehavior", &cur);
        Parms::ArtHasTransition ht{};
        ht.ToState = s_closed;
        const bool haveHt = eb.Call(beh, "HasTransition", "BioArtPlaceableBehavior", &ht);
        UObject* nearPawn = Field<UObject*>(door, BioDoor_PlayerWithinProximity);
        std::string who = "nobody";
        if (nearPawn && eb.IsLiveObject(nearPawn)) {
            APawn* me = PortSquad::Get().PossessedPawn();
            if (!me) me = eb.PlayerPawn();
            who = eb.NameWithNumber(nearPawn) + (nearPawn == me ? " (our pawn)" : "") + " at " +
                  std::to_string(static_cast<int>((eb.Location(static_cast<AActor*>(nearPawn)) - eb.Location(door)).Size())) + " units";
        }
        char farText[32];
        snprintf(farText, sizeof(farText), "%.0f", Field<float>(door, BioDoor_FarCloseDistance));
        Log("PortGameLE1: " + eb.NameWithNumber(door) + " won't close here (state '" + eb.FNameToString(cur.ReturnValue) + "', a plain close " +
            (haveHt ? (ht.ReturnValue ? "is" : "isn't") : "can't be checked") + " one of its transitions; within its proximity: " + who +
            ", far-close distance " + farText + "); logged once per door");
    }
    return ok;
}

// ---- Streaming states (v0.20.75, census C: me2-code's PortWorld sends the host's on-states; ME1 registers its offsets) -----
// ME1 has no BioWorldInfo.SetStreamingState, so `add` is null: a name new to our list is only logged (PortWorld).
// v0.21.307 (after me2-code's v0.21.193, me2-qa 003660): the rest of what the host's op does. ME1's BioSeqAct_SetStreamingState.Activated
// (SFXGame.txt #19219) calls BioTriggerStream.Retouch (#24323, native, no parameters) on the first trigger of the world after the name
// change, so a trigger our pawn already stands in picks again by the new names.
static std::string RetouchStreamTriggersLE1() {
    EngineBridge& eb = EngineBridge::Get();
    UClass* cls = eb.FindClass("BioTriggerStream");
    TArray<UObject*>* objs = eb.GObjects();
    if (!cls || !objs || !objs->Data || !eb.WorldInfo()) return "no BioTriggerStream class or world";
    for (int32_t i = 0; i < objs->Count; ++i) {
        UObject* o = objs->Data[i];
        if (!o || Field<void*>(o, Object_Class) != cls || eb.IsPendingKill(o) || strncmp(eb.Name(o), "Default__", 9) == 0) continue;
        return eb.Call(o, "Retouch", "BioTriggerStream", nullptr) ? std::string() : "the Retouch call failed";
    }
    return "no BioTriggerStream in this world";
}
static const PortGame::StreamStateSupport kStreamStatesLE1{ BioWorldInfo_WorldStreamingStates, WorldStreamingState_Size,
    WorldStreamingState_Name, WorldStreamingState_Flags, BioTriggerStream_StreamingStates, BioStreamingState_Size,
    BioStreamingState_StateName, nullptr, &RetouchStreamTriggersLE1 };
static const bool s_streamStatesRegistered = (PortGame::RegisterStreamStateSupport(&kStreamStatesLE1), true);

// ---- Plot (G7: m_oGlobalVariables 0xAFC, plain arrays) ----------------------------------------------------------------
UObject* PlotTable() {
    EngineBridge& eb = EngineBridge::Get();
    UObject* wi = eb.WorldInfo();
    return (wi && eb.IsA(wi, "BioWorldInfo")) ? Field<UObject*>(wi, BioWorldInfo_GlobalVariables) : nullptr;
}
bool PlotSetBool(int index, bool value) {
    UObject* t = PlotTable();
    Parms::PlotSetBool p{ index, value ? 1u : 0u, 0u };
    return t && EngineBridge::Get().Call(t, "SetBool", "BioGlobalVariableTable", &p);
}
bool PlotSetInt(int index, int value) {
    UObject* t = PlotTable();
    Parms::PlotSetInt p{ index, value };
    return t && EngineBridge::Get().Call(t, "SetInt", "BioGlobalVariableTable", &p);
}
bool PlotSetFloat(int index, float value) {
    UObject* t = PlotTable();
    Parms::PlotSetFloat p{ index, value };
    return t && EngineBridge::Get().Call(t, "SetFloat", "BioGlobalVariableTable", &p);
}

// v0.21.369 (E4266-1, me1-qa 004266: the ambush's touch 'fired' on the client and started nothing): SeqEvent_Touch's own CheckActivate
// (image +0x51a890) always calls the base one with bTest set: it says yes and runs nothing, so no replayed touch ever ran on a client. The
// game runs a touch through CheckTouchActivate (+0x51b540: the Touched output) and CheckUnTouchActivate (+0x51b650: UnTouched, and Empty
// when nobody is left; only for somebody in TouchedList, where the Touched call puts the instigator). bForceOverlapping (on by default)
// asks that the instigator stands in the volume; the host's did, our copy may lag: lifted for the call.
// Not for a touch that hands on who touched (me3-code's warning; 503 of ME1's 1557, docs/LE1/code_tools/touch_instigator.py): the host's
// message doesn't say who, so ours would name our Shepard copy, and 29 levels' kill zones and crushing doors hurt that Instigator.
bool g_le1TouchRun = true;   // probe touchrun 0|1
static bool HandsOnInstigator(UObject* seqEvent) {
    // v0.21.372: these two hand it to a SeqAct_Log and nothing else (the dump), so nobody is hurt by it; each has a scene behind it
    const std::string path = EngineBridge::Get().FullPath(seqEvent, 12);
    for (const char* logOnly : { "BIOA_ICE20_09_DSG.TheWorld.PersistentLevel.Main_Sequence.SeqEvent_Touch_0",
                                 "BIOA_WAR20_05a_DSG.TheWorld.PersistentLevel.Main_Sequence.SeqEvent_Touch_1" })
        if (_stricmp(path.c_str(), logOnly) == 0) return false;
    auto& links = Field<TArray<uint8_t>>(seqEvent, SeqOp_VariableLinks);
    for (int l = 0; links.Data && l < links.Count; ++l) {
        uint8_t* vl = links.Data + static_cast<size_t>(l) * SeqVarLink_Stride;
        if (Field<TArray<UObject*>>(vl, SeqVarLink_LinkedVariables).Count > 0 &&
            _stricmp(EngineBridge::FStringToUtf8(Field<FStringRaw>(vl, SeqVarLink_LinkDesc)).c_str(), "Instigator") == 0) return true;
    }
    return false;
}
bool TouchLeftOut(UObject* seqEvent) { return g_le1TouchRun && HandsOnInstigator(seqEvent); }
static bool RunTouch(UObject* seqEvent, AActor* originator, AActor* instigator, const int32_t* indices, int count) {
    if (!originator || !instigator) return false;
    EngineBridge& eb = EngineBridge::Get();
    bool in = count <= 0, out = false;
    for (int i = 0; i < count; ++i) { in = in || indices[i] == 0; out = out || indices[i] == 1 || indices[i] == 2; }
    if (in && out) {   // v0.21.370 (me2-code, 004273): one UnTouched run of the host's, its Touched ops run by another chain meanwhile
        const auto& touched = Field<TArray<UObject*>>(seqEvent, SeqEventTouch_TouchedList);
        for (int i = 0; touched.Data && i < touched.Count; ++i) if (touched.Data[i] == instigator) { in = false; break; }
    }
    uint32_t& flags = Field<uint32_t>(seqEvent, SeqEventTouch_Flags);
    const uint32_t force = flags & SeqEventTouch_bForceOverlapping;
    flags &= ~SeqEventTouch_bForceOverlapping;
    const int32_t before = Field<int32_t>(seqEvent, SeqEvent_TriggerCount);
    if (in) {
        Parms::CheckTouchActivate p{ originator, instigator, 0, 0 };
        eb.Call(seqEvent, "CheckTouchActivate", "SeqEvent_Touch", &p);
    }
    if (out) {
        Parms::CheckTouchActivate p{ originator, instigator, 0, 0 };
        eb.Call(seqEvent, "CheckUnTouchActivate", "SeqEvent_Touch", &p);
    }
    flags |= force;
    return Field<int32_t>(seqEvent, SeqEvent_TriggerCount) > before;
}

bool ActivateEvent(UObject* seqEvent, AActor* originator, AActor* instigator, int32_t* indices, int count) {
    if (g_le1TouchRun && EngineBridge::Get().IsA(seqEvent, "SeqEvent_Touch") && !HandsOnInstigator(seqEvent)) return RunTouch(seqEvent, originator, instigator, indices, count);
    Parms::CheckActivate p{};
    p.InOriginator = originator;
    p.InInstigator = instigator;
    p.ActivateIndices = { count > 0 ? indices : nullptr, count, count };
    return EngineBridge::Get().Call(seqEvent, "CheckActivate", "SequenceEvent", &p) && p.ReturnValue != 0;
}

// ---- Saves: every game mode's bAllowSave off while a client (run 000079: raising BioWorldInfo.nNoSaveVolumeCount
// without a matching lstNoSaveVolumeReasons entry made IsAbleToSave read index -1 and crash ME1) ----------------------
bool ClientSaveBlock(bool on) {
    static std::vector<std::pair<UObject*, bool>> s_modes;   // mode object, its own bAllowSave
    static UObject* s_pc = nullptr;
    EngineBridge& eb = EngineBridge::Get();
    UObject* pc = eb.PC();
    if (on) {
        UObject* mgr = (pc && eb.IsA(pc, "BioPlayerController")) ? Field<UObject*>(pc, BioPC_GameModeManager) : nullptr;
        if (!mgr) return false;
        if (pc != s_pc) { s_pc = pc; s_modes.clear(); }
        auto& modes = Field<TArray<UObject*>>(mgr, GameModeManager_GameModes);
        for (int i = 0; modes.Data && i < modes.Count && i < 16; ++i) {
            UObject* m = modes.Data[i];
            if (!m || !eb.IsLiveObject(m)) continue;
            uint32_t& f = Field<uint32_t>(m, GameModeBase_Flags);
            bool known = false;
            for (auto& sm : s_modes) if (sm.first == m) { known = true; break; }
            if (!known) s_modes.emplace_back(m, (f & GameModeBase_bAllowSave) != 0);
            f &= ~GameModeBase_bAllowSave;
        }
        return true;
    }
    const bool same = s_pc && s_pc == pc;
    for (auto& sm : s_modes)
        if (same && eb.IsLiveObject(sm.first) && sm.second) Field<uint32_t>(sm.first, GameModeBase_Flags) |= GameModeBase_bAllowSave;
    s_modes.clear();
    s_pc = nullptr;
    return same;
}

bool IsHubMap(const std::string& map) { return Lower(map).rfind("bioa_nor", 0) == 0; }
int Difficulty() { return -1; }

// v0.19.11 (Track 3 item 8): ME1's BioSFHandler_BlackScreen keeps only a fade mode (SdkLayout: BlackScreen_*); "up" =
// fade mode 1 (FadeToBlack), black once m_bFadeInProgress is clear. Unconfirmed in game (rows P6-4/P6-5 log both fields).
bool ReadBlackScreen(UObject* handler, float& alpha, int& mode) {
    EngineBridge& eb = EngineBridge::Get();
    alpha = 0.0f; mode = -1;
    if (!handler || !eb.IsLiveObject(handler) || !eb.IsA(handler, "BioSFHandler_BlackScreen")) return false;
    mode = Field<uint8_t>(handler, BlackScreen_FadeMode);
    const bool fading = (Field<uint32_t>(handler, BlackScreen_Flags9C) & BlackScreen_bFadeInProgress) != 0;
    if (mode == 1) { alpha = fading ? 0.5f : 1.0f; return true; }
    // v0.21.151 (me1-qa 001918): a finished fade to black reads NoFade with the panel still up; black while the GUI manager holds it
    if (mode != 0) return false;   // 2 = fading from black: being lifted
    UObject* pc = eb.PC();
    Parms::ObjectReturn r{ nullptr };
    UObject* mgr = (pc && eb.Call(pc, "GetScaleFormManager", "PlayerController", &r)) ? static_cast<UObject*>(r.ReturnValue) : nullptr;
    if (!mgr || !eb.IsLiveObject(mgr) || !eb.IsA(mgr, "MassEffectGuiManager")) return false;
    if (Field<UObject*>(mgr, GuiManager_BlackScreenHandler) != handler) return false;
    alpha = 1.0f;
    return true;
}
bool SetBlackScreen(UObject* handler, bool show) {
    EngineBridge& eb = EngineBridge::Get();
    if (!handler || !eb.IsLiveObject(handler)) return false;
    Parms::BlackScreenHide h{};
    h.bWithFade = 1u;
    return eb.Call(handler, show ? "Show" : "Hide", "BioSFHandler_BlackScreen", &h);   // Show takes the same one parameter
}

// v0.20.26 (ME1 QA's 000612/000613): the fire key (SFXGameModeBase.FireWeapon) sets Controller.bFire and draws the weapon
// only for an SFXPawn_Player (Shepard); a squadmate our PlayerController possesses is a plain BioPawn, so its weapon stayed
// on its back and BioPawn.Tick's CanFireWeapon never let it fire. While fire is held and that pawn's weapon isn't out, call
// the game's own BioPawn.DrawPrimaryWeapon (SetActionState(1)), at most every 0.5 s.
static double s_drawAtMs = 0;
static int s_drawLogged = 0;
std::string FireStateLE1(APawn* pawn) {
    EngineBridge& eb = EngineBridge::Get();
    UObject* beh = PawnBehaviorOf(pawn);
    UObject* pc = eb.PC();
    char b[220];
    Parms::BoolReturn can{}, firing{};
    if (pawn) { eb.Call(pawn, "CanFireWeapon", "BioPawn", &can); eb.Call(pawn, "IsFiring", "BioPawn", &firing); }
    UObject* w = pawn ? Field<UObject*>(pawn, Pawn_Weapon) : nullptr;
    snprintf(b, sizeof(b), "bFire %d, action state %d, weapon %s, port arms %s, CanFireWeapon %s, IsFiring %s", pc ? Field<uint8_t>(pc, Controller_bFire) : -1,
             beh ? Field<uint8_t>(beh, PawnBehavior_ActionState) : -1, w && eb.IsLiveObject(w) ? eb.NameWithNumber(w).c_str() : "none",
             pawn && eb.IsA(pawn, "BioPawn") && (Field<uint32_t>(pawn, BioPawn_CoverFlags) & BioPawn_bInPortArms) ? "yes" : "no",
             can.ReturnValue ? "yes" : "no", firing.ReturnValue ? "yes" : "no");
    return b;
}
// v0.21.333 (me1-qa 003878, 003884, 003903: the client's Kaidan couldn't fire near Jenkins, 'CanFireWeapon no' at all 11 tries; the stills
// show Shepard close in front of him and his gun raised): the game's port arms update (exe +0xaa31xx) raises a pawn's weapon while its squad's
// leader stands within 200 units and in front (dot of facing over 0.7), and CanFireWeapon (+0xa974d0) refuses while bInPortArms is set. Meant for AI
// squadmates; the leader himself is left out, so the host never has it. While the leader stands so to the squadmate we play, our pawn's
// bCanUsePortArms is off (the update then lowers the weapon itself); it comes back once he doesn't, so the raise at a wall stays.
// v0.21.349 (E4046-1, me1-qa 004046: on the host's screen Kaidan's gun pointed up beside his helmet while his player aimed and fired, Shepard 199
// units ahead; 'port arms no' on the client): the same for every squadmate a player controls, on every screen, not only our own on ours.
static void PossessedPortArmsTick() {
    EngineBridge& eb = EngineBridge::Get();
    static std::unordered_set<APawn*> s_off;   // whose bCanUsePortArms we took
    static uint64_t s_epoch = 0;
    static int s_logs = 0;
    if (s_epoch != eb.WorldEpoch()) { s_epoch = eb.WorldEpoch(); s_off.clear(); }
    APawn* own = eb.PlayerPawn();
    std::vector<APawn*> players;
    if (NetManager::Get().IsActive()) {
        if (own && NetManager::Get().IsClient()) players.push_back(own);
        for (APawn* p : SquadMembers()) if (p != own && PortSquad::Get().IsPlayerPawn(p)) players.push_back(p);
    }
    std::unordered_set<APawn*> near200;
    for (APawn* pawn : players) {
        if (!eb.IsA(pawn, "BioPawn") || eb.IsA(pawn, "SFXPawn_Player")) continue;
        UObject* beh = PawnBehaviorOf(pawn);
        UObject* squad = beh ? Field<UObject*>(beh, EpicBehavior_Squad) : nullptr;
        Parms::ObjectReturn l{ nullptr };
        if (squad && eb.IsLiveObject(squad)) eb.Call(squad, "GetSquadLeader", "BioBaseSquad", &l);
        UObject* leader = static_cast<UObject*>(l.ReturnValue);
        if (!leader || leader == pawn || !eb.IsLiveObject(leader) || !eb.IsA(leader, "Pawn")) continue;
        const FVector a = Field<FVector>(pawn, Actor_Location), b = Field<FVector>(leader, Actor_Location);
        const float dx = b.X - a.X, dy = b.Y - a.Y, dz = b.Z - a.Z;
        const float dist = std::sqrt(dx * dx + dy * dy + dz * dz);
        const float yaw = static_cast<float>(Field<FRotator>(pawn, Actor_Rotation).Yaw) * 3.14159265f / 32768.0f;
        const bool on = s_off.count(pawn) != 0;   // a little wider than the game's own test, wider still once off
        if (dist >= (on ? 260.0f : 220.0f) || (dx * std::cos(yaw) + dy * std::sin(yaw)) <= (on ? 0.5f : 0.6f) * dist) continue;
        near200.insert(pawn);
        if (on) continue;
        uint32_t& flags = Field<uint32_t>(pawn, BioPawn_CoverFlags);
        if (!(flags & BioPawn_bCanUsePortArms)) continue;   // off for another reason: not ours to give back
        const bool was = (flags & BioPawn_bInPortArms) != 0;
        flags &= ~BioPawn_bCanUsePortArms;
        s_off.insert(pawn);
        if (s_logs < 20 && ++s_logs)
            Log("PortGameLE1: the squad leader stands " + std::to_string(static_cast<int>(dist)) + " units in front of " + eb.NameWithNumber(pawn) + ": " +
                (pawn == own ? "our" : "its player's") + " weapon isn't raised for him (it was " + (was ? "raised" : "not raised") + ")");
    }
    for (auto it = s_off.begin(); it != s_off.end();) {
        if (near200.count(*it)) { ++it; continue; }
        if (eb.IsLiveObject(*it) && eb.IsA(*it, "BioPawn")) Field<uint32_t>(*it, BioPawn_CoverFlags) |= BioPawn_bCanUsePortArms;
        it = s_off.erase(it);
    }
}
static void PossessedDrawTick() {
    EngineBridge& eb = EngineBridge::Get();
    UObject* pc = eb.PC();
    APawn* pawn = eb.PlayerPawn();
    if (!pc || !pawn || Field<uint8_t>(pc, Controller_bFire) == 0) return;
    if (!eb.IsA(pawn, "BioPawn") || eb.IsA(pawn, "SFXPawn_Player")) return;   // Shepard: FireWeapon draws it itself
    UObject* beh = PawnBehaviorOf(pawn);
    if (!beh) return;
    const double now = EngineBridge::NowMs();
    if (now < s_drawAtMs) return;
    Parms::IsCombatActionState st{};
    st.EActionState = Field<uint8_t>(beh, PawnBehavior_ActionState);
    if (!eb.Call(pawn, "IsCombatActionState", "BioPawn", &st) || st.ReturnValue) return;
    s_drawAtMs = now + 500.0;
    const std::string before = FireStateLE1(pawn);
    eb.Call(pawn, "DrawPrimaryWeapon", "BioPawn", nullptr);
    if (s_drawLogged < 20 && ++s_drawLogged)
        Log("PortGameLE1: fire held with " + eb.NameWithNumber(pawn) + "'s weapon away: DrawPrimaryWeapon (before: " + before + "; after: " +
            FireStateLE1(pawn) + ")");
}

// v0.21.264 (me1-qa 003193, A263-2: a client riding the Normandy lift lost its own Kaidan from view within 3 s): the actor rode down
// (physics None, no base) but every mesh's bounds and bones stayed up the shaft (dz 576-629), so the meshes were culled, and an unrendered
// skeletal mesh never updates its pose, so the bounds never followed. The probe's `bones <tag> update` (ActorComponent.ForceUpdate(false))
// brought him back for good. Here: our squadmate's meshes (the hub body, else the possessed one), checked every 250 ms; one whose bounds origin lies over 250 units
// from the actor gets that ForceUpdate while none of the pawn's meshes has been drawn for 0.5 s.
// v0.21.267 (me1-qa 003208, A265-1: .265's one ForceUpdate brought Kaidan down, then his meshes froze again while drawn, 229 units over
// the actor at arrival, only a boot showing at the ceiling): the meshes' transforms don't follow the actor on that ride. FrozenFollow
// looks every 100 ms: the actor moved 10+ units since the last look while the main mesh's bounds moved under 1 and lie 40+ units off ->
// a follow: ForceUpdate on every mesh each tick until the actor has stood still 0.5 s (a final update then). Logged at start and end.
static bool FrozenFollow(EngineBridge& eb, APawn* pawn, const std::vector<UObject*>& meshes, const FVector& at, double now) {
    static APawn* s_pawn = nullptr;
    static uint64_t s_epoch = 0;
    static FVector s_lookAt, s_lookBounds, s_lastAt;
    static double s_lookMs = 0, s_movedMs = 0;
    static bool s_follow = false;
    static int s_ticks = 0, s_logs = 0;
    if (meshes.empty()) return false;
    const float* b0 = &Field<float>(meshes[0], PrimComp_Bounds);
    const FVector bounds(b0[0], b0[1], b0[2]);
    auto dist = [](const FVector& a, const FVector& c) { const float x = a.X - c.X, y = a.Y - c.Y, z = a.Z - c.Z; return std::sqrt(x * x + y * y + z * z); };
    if (pawn != s_pawn || s_epoch != eb.WorldEpoch()) {
        s_pawn = pawn; s_epoch = eb.WorldEpoch(); s_follow = false; s_lookMs = now; s_lookAt = s_lastAt = at; s_lookBounds = bounds;
        return false;
    }
    if (s_follow) {
        if (dist(at, s_lastAt) > 0.5f) s_movedMs = now;
        s_lastAt = at;
        for (UObject* m : meshes) { Parms::ForceUpdate u{ 0 }; eb.Call(m, "ForceUpdate", "ActorComponent", &u); }
        ++s_ticks;
        if (now - s_movedMs > 500.0) {
            s_follow = false;
            s_lookMs = now; s_lookAt = at; s_lookBounds = Field<FVector>(meshes[0], PrimComp_Bounds);
            if (s_logs < 20 && ++s_logs) {
                const float* nb = &Field<float>(meshes[0], PrimComp_Bounds);
                char line[220];
                snprintf(line, sizeof line, "PortGameLE1: %s stood still: mesh follow ends after %d ticks (bounds dz now %.0f)", eb.NameWithNumber(pawn).c_str(), s_ticks, nb[2] - at.Z);
                Log(line);
            }
        }
        return true;
    }
    if (now - s_lookMs < 100.0) return false;
    const float actorMoved = dist(at, s_lookAt), boundsMoved = dist(bounds, s_lookBounds), off = dist(bounds, at);
    s_lookMs = now; s_lookAt = s_lastAt = at; s_lookBounds = bounds;
    if (actorMoved < 10.0f || boundsMoved >= 1.0f || off < 40.0f) return false;
    s_follow = true; s_movedMs = now; s_ticks = 0;
    if (s_logs < 20 && ++s_logs) {
        char line[260];
        snprintf(line, sizeof line, "PortGameLE1: %s's mesh %s is frozen (the actor moved %.0f units in 0.1 s, its bounds %.1f; %.0f units off, dz %.0f, physics %u): ForceUpdate every tick while it moves",
                 eb.NameWithNumber(pawn).c_str(), eb.NameWithNumber(meshes[0]).c_str(), actorMoved, boundsMoved, off, bounds.Z - at.Z, Field<uint8_t>(pawn, Actor_Physics));
        Log(line);
    }
    for (UObject* m : meshes) { Parms::ForceUpdate u{ 0 }; eb.Call(m, "ForceUpdate", "ActorComponent", &u); }
    return true;
}

static void PossessedBoundsTick() {
    static double s_atMs = 0;
    static int s_logs = 0;
    EngineBridge& eb = EngineBridge::Get();
    const double now = EngineBridge::NowMs();
    // v0.21.265 (me1-qa 003198: .264 never fired on the lift): in ME1's hubs a client doesn't possess its squadmate, the squadmate is
    // PortSquad's body following our hidden Shepard, so that body is checked first, else the pawn our PlayerController possesses
    APawn* pawn = PortSquad::Get().HubBody();
    if (!pawn || !PortSquad::Get().IsLivePawn(pawn)) pawn = eb.PlayerPawn();
    if (!pawn || !eb.IsA(pawn, "BioPawn") || eb.IsA(pawn, "SFXPawn_Player") || !eb.WorldInfo()) return;
    const float nowS = Field<float>(eb.WorldInfo(), WorldInfo_TimeSeconds);
    const FVector at = eb.Location(pawn);
    std::vector<UObject*> meshes;
    if (UObject* m = Field<UObject*>(pawn, Pawn_Mesh); m && eb.IsLiveObject(m)) meshes.push_back(m);
    auto& arr = Field<TArray<UObject*>>(pawn, BioPawn_Meshes);
    for (int i = 0; arr.Data && i < arr.Count && i < 16; ++i)
        if (UObject* m = arr.Data[i]; m && eb.IsLiveObject(m) && std::find(meshes.begin(), meshes.end(), m) == meshes.end()) meshes.push_back(m);
    if (FrozenFollow(eb, pawn, meshes, at, now)) return;
    if (now < s_atMs) return;
    s_atMs = now + 250.0;
    // v0.21.266 (me1-qa 003202: two of Kaidan's m_aoMeshes read "not drawn for 1025 s" while he was on screen, so each teleport fired):
    // 'not drawn' is the pawn's newest render time over all its meshes; a pawn any of whose meshes was drawn within 0.5 s is left alone
    float newest = -1e30f;
    for (UObject* m : meshes) newest = std::max(newest, Field<float>(m, PrimComp_LastRenderTime));
    const float idle = nowS - newest;
    if (meshes.empty() || idle < 0.5f) return;
    for (UObject* m : meshes) {
        const float* b = &Field<float>(m, PrimComp_Bounds);
        const float dx = b[0] - at.X, dy = b[1] - at.Y, dz = b[2] - at.Z;
        if (dx * dx + dy * dy + dz * dz < 250.0f * 250.0f) continue;
        Parms::ForceUpdate u{ 0 };
        const bool ok = eb.Call(m, "ForceUpdate", "ActorComponent", &u);
        if (s_logs < 20 && ++s_logs) {
            char line[260];
            snprintf(line, sizeof line, "PortGameLE1: %s's mesh %s was left behind (bounds %.0f units from the actor, dz %.0f, not drawn for %.1f s): ForceUpdate %s",
                     eb.NameWithNumber(pawn).c_str(), eb.NameWithNumber(m).c_str(), std::sqrt(dx * dx + dy * dy + dz * dz), dz, idle, ok ? "called" : "FAILED");
            Log(line);
        }
    }
}

// v0.21.426 (E439-1, me1-qa RUNT2 000439: given back after the debriefing, Tali was moved 2300 units from her own room to the comm room on the
// host, undrawn; her meshes' bounds stayed there, so she was never drawn, only her name tag): the same check as above for the other players'
// squadmates in the hubs (on that run's client the one ForceUpdate brought her back)
// v0.21.427 (RUNT2 000444, 000441: that one ForceUpdate put her meshes where she stood then, in the host's Shepard, and they stayed there while she
// walked on, as Kaidan's on the lift, see FrozenFollow): a body found so once is followed for the rest of the world: ForceUpdate on every tick it moves
static void HubPuppetBoundsTick() {
    struct Follow { APawn* pawn = nullptr; uint64_t epoch = 0; FVector at; double movedMs = 0; int updates = 0; };
    static Follow s_follow[kMaxPlayers];
    static double s_atMs = 0;
    static int s_logs = 0;
    EngineBridge& eb = EngineBridge::Get();
    NetManager& net = NetManager::Get();
    PortSquad& squad = PortSquad::Get();
    const double now = EngineBridge::NowMs();
    const bool look = now >= s_atMs;
    if (look) s_atMs = now + 250.0;
    if (!net.IsActive() || !eb.InGame() || eb.InMission() || !eb.WorldSettled() || !eb.WorldInfo()) return;
    const float nowS = Field<float>(eb.WorldInfo(), WorldInfo_TimeSeconds);
    for (uint8_t s = 1; s < kMaxPlayers; ++s) {
        if ((net.IsClient() && s == net.MySlot()) || !squad.ClaimOf(s)) continue;
        Follow& fo = s_follow[s];
        if (fo.pawn && fo.epoch != eb.WorldEpoch()) fo = Follow{};
        if (!look && !fo.pawn) continue;
        APawn* pawn = squad.FindCompanion(squad.ClaimOf(s));
        if (pawn != fo.pawn) fo = Follow{};
        if (!pawn || pawn == eb.PlayerPawn() || !squad.IsPuppet(pawn) || !eb.IsA(pawn, "BioPawn") || (Field<uint32_t>(pawn, Actor_HiddenFlags) & Actor_bHidden)) continue;
        std::vector<UObject*> meshes;
        if (UObject* m = Field<UObject*>(pawn, Pawn_Mesh); m && eb.IsLiveObject(m)) meshes.push_back(m);
        auto& arr = Field<TArray<UObject*>>(pawn, BioPawn_Meshes);
        for (int i = 0; arr.Data && i < arr.Count && i < 16; ++i)
            if (UObject* m = arr.Data[i]; m && eb.IsLiveObject(m) && std::find(meshes.begin(), meshes.end(), m) == meshes.end()) meshes.push_back(m);
        const FVector at = eb.Location(pawn);
        if (fo.pawn && !meshes.empty()) {
            const float mx = at.X - fo.at.X, my = at.Y - fo.at.Y, mz = at.Z - fo.at.Z;
            if (mx * mx + my * my + mz * mz > 0.25f) fo.movedMs = now;
            fo.at = at;
            if (now - fo.movedMs > 500.0) continue;   // it stands; the last updates put the meshes where it is
            for (UObject* m : meshes) { Parms::ForceUpdate u{ 0 }; eb.Call(m, "ForceUpdate", "ActorComponent", &u); }
            if (++fo.updates == 100 && s_logs < 20 && ++s_logs) {
                const float* b = &Field<float>(meshes[0], PrimComp_Bounds);
                char line[200];
                snprintf(line, sizeof line, "PortGameLE1: Player %d's %s: 100 mesh updates while it moved; bounds now %.0f units from the actor", s + 1, eb.NameWithNumber(pawn).c_str(),
                         std::sqrt((b[0] - at.X) * (b[0] - at.X) + (b[1] - at.Y) * (b[1] - at.Y) + (b[2] - at.Z) * (b[2] - at.Z)));
                Log(line);
            }
            continue;
        }
        float newest = -1e30f;
        for (UObject* m : meshes) newest = std::max(newest, Field<float>(m, PrimComp_LastRenderTime));
        if (meshes.empty() || nowS - newest < 0.5f) continue;
        for (UObject* m : meshes) {
            const float* b = &Field<float>(m, PrimComp_Bounds);
            const float dx = b[0] - at.X, dy = b[1] - at.Y, dz = b[2] - at.Z;
            if (dx * dx + dy * dy + dz * dz < 250.0f * 250.0f) continue;
            Parms::ForceUpdate u{ 0 };
            const bool ok = eb.Call(m, "ForceUpdate", "ActorComponent", &u);
            if (!fo.pawn) { fo.pawn = pawn; fo.epoch = eb.WorldEpoch(); fo.at = at; fo.movedMs = now; }
            if (s_logs < 20 && ++s_logs) {
                char line[300];
                snprintf(line, sizeof line, "PortGameLE1: Player %d's %s: mesh %s was left behind (bounds %.0f units from the actor, dz %.0f, not drawn for %.1f s): ForceUpdate %s; followed from here", s + 1,
                         eb.NameWithNumber(pawn).c_str(), eb.NameWithNumber(m).c_str(), std::sqrt(dx * dx + dy * dy + dz * dz), dz, nowS - newest, ok ? "called" : "FAILED");
                Log(line);
            }
        }
    }
}

// v0.20.59 (ME1 QA's 000835, E77-2: a client playing Garrus pressed X three times and nothing happened): the game's swap key
// (PC_SwapWeapon -> SFXGameModeDefault.TrySwapWeapon, SFXGame script) acts only for an SFXPawn_Player (it draws the weapon, or
// SwitchToBackupWeapon), so a possessed squadmate never swapped. Exec functions never reach ProcessEvent, so the keys bound to
// PC_SwapWeapon are polled: on a press while we play a squadmate in the game's Default mode, its weapon is drawn if it is away
// (DrawPrimaryWeapon), else it takes the next filled quick slot (the WeaponSupport's take: ChangeToQuickSlot, drawn again).
static void PossessedSwapTick() {
    static std::vector<uint32_t> s_keys;
    static std::string s_names;
    static double s_readMs = -1e12;
    static bool s_wasDown = false;
    static int s_logs = 0;
    EngineBridge& eb = EngineBridge::Get();
    const double now = EngineBridge::NowMs();
    if (now - s_readMs > 5000.0) {
        std::vector<uint32_t> keys;
        std::string names;
        if (ReadAliasKeys("PC_SwapWeapon", keys, names)) {
            s_readMs = now;
            if (!keys.empty() && names != s_names) Log("PortGameLE1: the game's weapon swap key (PC_SwapWeapon) is " + names + "; a possessed squadmate swaps on it");
            if (!keys.empty()) { s_keys = keys; s_names = names; }
        }
    }
    bool down = false;
    for (uint32_t k : s_keys) if (Gamepad::KeyDown(k)) down = true;   // v0.20.60 (000841): only with our window in focus, modifiers as bound
    const bool pressed = down && !s_wasDown;
    s_wasDown = down;
    if (!pressed) return;
    APawn* pawn = eb.PlayerPawn();
    if (!pawn || !eb.IsA(pawn, "BioPawn") || eb.IsA(pawn, "SFXPawn_Player")) return;   // Shepard: the game's own swap
    const std::string mode = ModeName(eb.CurrentGameMode());
    if (mode != "Default") {
        if (s_logs < 30 && ++s_logs) Log("PortGameLE1: swap key with " + eb.NameWithNumber(pawn) + " in game mode " + mode + ": nothing (Default mode only)");
        return;
    }
    UObject* beh = PawnBehaviorOf(pawn);
    if (!beh) return;
    Parms::BoolReturn sw{ 0 };
    if (eb.Call(pawn, "IsSwitchingWeapons", "BioPawn", &sw) && sw.ReturnValue) {
        if (s_logs < 30 && ++s_logs) Log("PortGameLE1: swap key with " + eb.NameWithNumber(pawn) + ": already switching; nothing");
        return;
    }
    Parms::IsCombatActionState st{};
    st.EActionState = Field<uint8_t>(beh, PawnBehavior_ActionState);
    const bool out = eb.Call(pawn, "IsCombatActionState", "BioPawn", &st) && st.ReturnValue;
    if (!out) {
        eb.Call(pawn, "DrawPrimaryWeapon", "BioPawn", nullptr);
        if (s_logs < 30 && ++s_logs) Log("PortGameLE1: swap key with " + eb.NameWithNumber(pawn) + "'s weapon away: DrawPrimaryWeapon");
        return;
    }
    const WeaponSupport* ws = GetWeaponSupport();
    const std::string held = ws && ws->held ? ws->held(pawn) : std::string();
    const int cur = (held.size() == 6 && held[5] >= '0' && held[5] <= '3') ? held[5] - '0' : -1;
    for (int step = 1; ws && ws->take && step <= 3; ++step) {
        const int next = ((cur < 0 ? 0 : cur) + step) % 4;
        if (ws->take(pawn, "slot:" + std::to_string(next))) {
            if (s_logs < 30 && ++s_logs) Log("PortGameLE1: swap key with " + eb.NameWithNumber(pawn) + ": quick slot " + std::to_string(cur) + " -> " + std::to_string(next));
            return;
        }
    }
    if (s_logs < 30 && ++s_logs) Log("PortGameLE1: swap key with " + eb.NameWithNumber(pawn) + ": no other filled quick slot (holds " + (held.empty() ? "none" : held) + ")");
}

// v0.21.37 (the 17 Nov A8: "the client can't holster with H"; ME1 QA 001477: H -> PC_Holster -> SFXGameModeDefault.TryHolster): TryHolster
// (E:\ME LE 1 Dump\SFXGame.txt line 139772) casts the pawn to SFXPawn_Player, so for a squadmate it does nothing. The keys bound to
// PC_Holster are polled as the swap key's are, and on a press while we play a squadmate in Default mode TryHolster's own steps run for
// that pawn: the weapon drawn if it is away (DrawPrimaryWeapon); nothing while it switches; else the current active released (a power
// or the shot) and the behavior's action state set to 0 (away). The holster reaches the other screens with our transforms (v0.20.134).
static void PossessedHolsterTick() {
    static std::vector<uint32_t> s_keys;
    static std::string s_names;
    static double s_readMs = -1e12;
    static bool s_wasDown = false;
    static int s_logs = 0;
    EngineBridge& eb = EngineBridge::Get();
    const double now = EngineBridge::NowMs();
    if (now - s_readMs > 5000.0) {
        std::vector<uint32_t> keys;
        std::string names;
        if (ReadAliasKeys("PC_Holster", keys, names)) {
            s_readMs = now;
            if (!keys.empty() && names != s_names) Log("PortGameLE1: the game's holster key (PC_Holster) is " + names + "; a possessed squadmate holsters on it");
            if (!keys.empty()) { s_keys = keys; s_names = names; }
        }
    }
    bool down = false;
    for (uint32_t k : s_keys) if (Gamepad::KeyDown(k)) down = true;
    const bool pressed = down && !s_wasDown;
    s_wasDown = down;
    if (!pressed) return;
    APawn* pawn = eb.PlayerPawn();
    if (!pawn || !eb.IsA(pawn, "BioPawn") || eb.IsA(pawn, "SFXPawn_Player")) return;   // Shepard: the game's own holster
    const std::string mode = ModeName(eb.CurrentGameMode());
    if (mode != "Default") {
        if (s_logs < 30 && ++s_logs) Log("PortGameLE1: holster key with " + eb.NameWithNumber(pawn) + " in game mode " + mode + ": nothing (Default mode only)");
        return;
    }
    UObject* beh = PawnBehaviorOf(pawn);
    if (!beh) return;
    Parms::IsCombatActionState st{};
    st.EActionState = Field<uint8_t>(beh, PawnBehavior_ActionState);
    const bool out = eb.Call(pawn, "IsCombatActionState", "BioPawn", &st) && st.ReturnValue;
    if (!out) {
        eb.Call(pawn, "DrawPrimaryWeapon", "BioPawn", nullptr);
        if (s_logs < 30 && ++s_logs) Log("PortGameLE1: holster key with " + eb.NameWithNumber(pawn) + "'s weapon away: DrawPrimaryWeapon");
        return;
    }
    Parms::BoolReturn sw{ 0 };
    if (eb.Call(pawn, "IsSwitchingWeapons", "BioPawn", &sw) && sw.ReturnValue) {
        if (s_logs < 30 && ++s_logs) Log("PortGameLE1: holster key with " + eb.NameWithNumber(pawn) + ": switching weapons; nothing");
        return;
    }
    UObject* active = Field<UObject*>(beh, Behavior_CurrentModalActive);
    bool released = false;
    if (active && eb.IsLiveObject(active)) {
        Parms::BoolReturn rel{ 0 };
        released = eb.Call(beh, "ReleaseActive", "BioActorBehavior", &rel) && rel.ReturnValue;
    }
    Parms::SetActionState as{ 0, {}, 0.0f, 0, {} };
    const bool ok = eb.Call(beh, "SetActionState", "BioPawnBehavior", &as);
    if (s_logs < 30 && ++s_logs)
        Log("PortGameLE1: holster key with " + eb.NameWithNumber(pawn) + ": put away (" + (active ? std::string(released ? "its active released, " : "its active kept, ") : std::string()) +
            (ok ? "SetActionState 0" : "SetActionState FAILED") + ")");
}

// v0.21.39 (the 17 Nov D12 "the client's squadmate T-poses when sprinting"; ME1 QA 001480 reproduced it on the client's own screen,
// Kaidan at 55 u/s with arms spread): SFXGameModeDefault.StormOn sets bWantsToStorm for any BioPawn, and the storm state's
// animation is missing from a squadmate's anim tree. For a possessed squadmate the storm key is now a faster run instead: the
// storm request and state are cleared each tick, and while it's held the pawn's ground speeds take its own storm speeds (restored
// on release, or when another pawn is ours). Shepard storms the game's way.
// v0.21.47 (L3, me1-qa 001531): the yaw our possessed squadmate sends (PortSquad sends its Actor rotation), once a second while it
// stands, and at once when it turns over 20 degrees in one tick while standing (capped), with our PlayerController's yaw
static void PossessedYawLogTick() {
    static APawn* s_pawn = nullptr;
    static int32_t s_last = 0;
    static double s_nextMs = 0;
    static int s_logs = 0, s_jumps = 0;
    EngineBridge& eb = EngineBridge::Get();
    UObject* pc = eb.PC();
    APawn* pawn = eb.PlayerPawn();
    if (!pc || !pawn || !eb.IsLiveObject(pawn) || !eb.IsA(pawn, "BioPawn") || eb.IsA(pawn, "SFXPawn_Player") || eb.IsA(pawn, "BioVehicleBase")) { s_pawn = nullptr; return; }
    const int32_t yaw = eb.Rotation(pawn).Yaw;
    const double now = EngineBridge::NowMs();
    const bool standing = eb.Velocity(pawn).Size2D() < 15.0f;
    const int32_t step = s_pawn == pawn ? static_cast<int16_t>((yaw - s_last) & 0xFFFF) : 0;
    auto deg = [](int32_t u) { return static_cast<double>(static_cast<int16_t>(u & 0xFFFF)) * 360.0 / 65536.0; };
    auto line = [&](const char* why) {
        const FVector ad = Field<FVector>(pawn, BioPawn_AimDirection);   // v0.21.48
        char b[240];
        snprintf(b, sizeof b, " yaw sent (%s): %.1f (step %.1f), our controller %.1f, speed %.0f, aim %.1f (z %.2f)", why, deg(yaw), deg(step),
                 deg(Field<FRotator>(pc, Actor_Rotation).Yaw), eb.Velocity(pawn).Size2D(), std::atan2(ad.Y, ad.X) * 180.0 / 3.14159265358979, ad.Z);
        Log("PortGameLE1: " + eb.NameWithNumber(pawn) + b);
    };
    if (standing && now >= s_nextMs && s_logs < 1500) { ++s_logs; s_nextMs = now + 1000.0; line("1/s"); }
    else if (standing && std::abs(step) > 3641 && s_jumps < 120) { ++s_jumps; line("turn"); }
    s_pawn = pawn; s_last = yaw;
}

// v0.21.292 (#4 of the 19 Dec session, no sniper scope for a client; me1-qa 003549/003566: 'PC.IsZoomed yes ... scoped no, zoom FOV
// 90.0' for the possessed Kaidan/Ashley, Shepard's pistol 39.6): BioWeaponRanged.InitializeWeapon (SFXGame.txt #10716) makes the
// weapon's Stats only when its Instigator is human-controlled, so a squadmate's weapons, made under its AI, have none: no zoom FOV,
// no scope, the default camera setup (SFXGameModeDefault.GetCameraMode, SFXCameraMode_TightAim.Tick). Each ranged weapon of the
// squadmate we play that has no Stats is initialized again once, now that our PlayerController drives it.
static void PossessedWeaponStatsTick() {
    static APawn* s_pawn = nullptr;
    static std::set<UObject*> s_done;
    static double s_nextMs = 0;
    static int s_logs = 0;
    EngineBridge& eb = EngineBridge::Get();
    const double now = EngineBridge::NowMs();
    if (now < s_nextMs) return;
    s_nextMs = now + 1000.0;
    APawn* pawn = eb.PlayerPawn();
    if (pawn != s_pawn) { s_pawn = pawn; s_done.clear(); }
    if (!pawn || !eb.IsLiveObject(pawn) || !eb.IsA(pawn, "BioPawn") || eb.IsA(pawn, "SFXPawn_Player")) return;
    UObject* pc = eb.PC();
    if (!pc || eb.ControllerOf(pawn) != pc) return;
    UObject* beh = PawnBehaviorOf(pawn);
    UObject* equip = beh ? Field<UObject*>(beh, PawnBehavior_Equipment) : nullptr;
    if (!equip || !eb.IsLiveObject(equip)) return;
    for (int k = 0; k < 4; ++k) {
        UObject* w = Field<UObject*>(equip, Equipment_QuickSlots + 8 * static_cast<size_t>(k));
        if (!w || !eb.IsLiveObject(w) || eb.IsPendingKill(w) || !eb.IsA(w, "BioWeaponRanged")) continue;
        if (Field<UObject*>(w, WeaponRanged_Stats) || Field<APawn*>(w, Actor_Instigator) != pawn || !s_done.insert(w).second) continue;
        const bool called = eb.Call(w, "InitializeWeapon", "BioWeaponRanged", nullptr);
        UObject* st = Field<UObject*>(w, WeaponRanged_Stats);
        Parms::FloatReturn fov{};
        if (st) eb.Call(w, "GetZoomFOV", "BioWeaponRanged", &fov);
        if (s_logs < 40 && ++s_logs) {
            char b[96];
            snprintf(b, sizeof b, " (zoom FOV %.1f)", fov.ReturnValue);
            Log("PortGameLE1: " + eb.NameWithNumber(pawn) + "'s " + eb.NameWithNumber(w) + " had no weapon stats (made under its AI): InitializeWeapon " +
                (called ? "called" : "FAILED") + "; stats " + (st ? std::string(eb.Name(eb.ClassOf(st))) + b : std::string("still none")));
        }
    }
}

static void PossessedStormTick() {
    struct Saved { APawn* pawn = nullptr; float ground = 0, combat = 0; bool on = false; };
    static Saved s;
    static int s_logs = 0;
    EngineBridge& eb = EngineBridge::Get();
    UObject* pc = eb.PC();
    APawn* pawn = eb.PlayerPawn();
    auto restore = [&](const char* why) {
        if (s.on && s.pawn && eb.IsLiveObject(s.pawn) && !eb.IsPendingKill(s.pawn)) {
            Field<float>(s.pawn, Pawn_GroundSpeed) = s.ground;
            Field<float>(s.pawn, BioPawn_CombatGroundSpeed) = s.combat;
            if (s_logs < 30 && ++s_logs) Log(std::string("PortGameLE1: ") + eb.NameWithNumber(s.pawn) + "'s sprint ends (" + why + ")");
        }
        s = Saved{};
    };
    const bool squadmate = pc && pawn && eb.IsLiveObject(pawn) && eb.IsA(pawn, "BioPawn") && !eb.IsA(pawn, "SFXPawn_Player") && !eb.IsA(pawn, "BioVehicleBase");
    if (!squadmate) { restore("not a squadmate of ours"); return; }
    if (s.on && s.pawn != pawn) restore("another pawn");
    const bool wants = Field<uint8_t>(pc, BioPC_WantsToStorm) != 0;
    Field<uint8_t>(pc, BioPC_WantsToStorm) = 0;
    Field<uint32_t>(pc, BioPC_Flags0BB0) &= ~BioPC_bStorming;
    if (wants && !s.on) {
        const float storm = Field<float>(pawn, BioPawn_StormSpeed), combatStorm = Field<float>(pawn, BioPawn_CombatStormSpeed);
        s.pawn = pawn; s.on = true;
        s.ground = Field<float>(pawn, Pawn_GroundSpeed);
        s.combat = Field<float>(pawn, BioPawn_CombatGroundSpeed);
        // v0.21.80 (E2178-1, me1-qa 001661: 1.27x a walk, the squadmate's own combat storm speed 525/400): Shepard's storm speeds
        // (the Shepard pawn in this world), at least 1.6x the squadmate's own run, whichever is higher
        float shepStorm = 0.0f, shepCombat = 0.0f;
        if (APawn* shep = PortSquad::Get().LocalShepard(); shep && shep != pawn && eb.IsLiveObject(shep) && eb.IsA(shep, "BioPawn")) {
            shepStorm = Field<float>(shep, BioPawn_StormSpeed);
            shepCombat = Field<float>(shep, BioPawn_CombatStormSpeed);
        }
        const float g = std::max({ storm, shepStorm, s.ground * 1.6f }), c = std::max({ combatStorm, shepCombat, s.combat * 1.6f });
        Field<float>(pawn, Pawn_GroundSpeed) = g;
        Field<float>(pawn, BioPawn_CombatGroundSpeed) = c;
        if (s_logs < 30 && ++s_logs) {
            char line[200];
            std::snprintf(line, sizeof line, " sprints as a faster run (ground %.0f -> %.0f, combat %.0f -> %.0f; no storm state: its anim tree has none)", s.ground, g, s.combat, c);
            Log("PortGameLE1: " + eb.NameWithNumber(pawn) + line);
        }
    } else if (!wants && s.on) {
        // v0.21.78 (J6, the 23 Nov session: "Player 2 couldn't run"; every sprint ended 16 ms after it began): the game sets
        // bWantsToStorm once at the press (StormOn), and we clear it each tick, so its absence never meant a release. The run
        // ends when the action key (PC_Action's binds, DefaultUseKey; ME1's sprint is the held action key) is up.
        const uint32_t k = DefaultUseKey();
        // v0.21.79 (me1-qa: the relay holds one key at a time): the probe's `storm <s>` counts as the key held
        const bool probeHeld = EngineBridge::NowMs() < Stage1Probe::Get().StormHoldUntilMs();
        if (!probeHeld && !(GetAsyncKeyState(static_cast<int>(k & 0xFF)) & 0x8000)) restore("the action key is up");
    }
}

// v0.20.96 (8 Nov session problem 2, WORKLIST_2026-11-09 §7; E99-1/E99-2): the squad command menu for a possessed squadmate.
// The game's key (PC_EnterCommandMenu, LeftShift by default) runs SFXGameModeDefault.EnterCommandMenu (E:\ME LE 1 Dump\SFXGame.txt
// #26525), which casts the pawn to SFXPawn_Player: for a squadmate it reads None and does nothing. Exec functions never reach
// ProcessEvent, so the keys bound to PC_EnterCommandMenu are polled, and on a press while we play a squadmate in Default mode the
// function's own steps run for that pawn: nothing unless BioPlayerInput.IsCombatEnabled(); the weapon drawn if it is away; else
// GameModeManager.EnableMode(4). The menu's own close (PC_ExitCommandMenu -> SFXGameModeCommand.ExitCommandMenu #26413, DisableMode(4))
// casts nothing, so releasing the key closes it as for Shepard. A pick in it goes to the host on a client (CommandMenuLE1, v0.20.95).
static void PossessedCommandMenuTick() {
    static std::vector<uint32_t> s_keys;
    static std::string s_names;
    static double s_readMs = -1e12;
    static bool s_wasDown = false;
    static int s_logs = 0;
    EngineBridge& eb = EngineBridge::Get();
    const double now = EngineBridge::NowMs();
    if (now - s_readMs > 5000.0) {
        std::vector<uint32_t> keys;
        std::string names;
        if (ReadAliasKeys("PC_EnterCommandMenu", keys, names)) {
            s_readMs = now;
            if (!keys.empty() && names != s_names) Log("PortGameLE1: the game's squad command menu key (PC_EnterCommandMenu) is " + names + "; a possessed squadmate opens it too");
            if (!keys.empty()) { s_keys = keys; s_names = names; }
        }
    }
    bool down = false;
    for (uint32_t k : s_keys) if (Gamepad::KeyDown(k)) down = true;   // only with our window in focus
    const bool pressed = down && !s_wasDown;
    s_wasDown = down;
    if (!pressed) return;
    APawn* pawn = eb.PlayerPawn();
    if (!pawn || !eb.IsA(pawn, "BioPawn") || eb.IsA(pawn, "SFXPawn_Player")) return;   // Shepard: the game's own menu
    auto note = [&](const std::string& what) { if (s_logs < 30 && ++s_logs) Log("PortGameLE1: command menu key with " + eb.NameWithNumber(pawn) + ": " + what); };
    const std::string mode = ModeName(eb.CurrentGameMode());
    if (mode != "Default") return note("game mode " + mode + ", nothing (Default mode only)");
    UObject* pc = eb.PC();
    UObject* input = pc && eb.IsA(pc, "BioPlayerController") ? Field<UObject*>(pc, PlayerController_PlayerInput) : nullptr;
    Parms::BoolReturn combat{ 0 };
    if (!input || !eb.IsLiveObject(input) || !eb.IsA(input, "BioPlayerInput") || !eb.Call(input, "IsCombatEnabled", "BioPlayerInput", &combat))
        return note("no BioPlayerInput, nothing");
    if (!combat.ReturnValue) return note("combat is off here (IsCombatEnabled false), nothing");
    UObject* beh = PawnBehaviorOf(pawn);
    if (!beh) return;
    Parms::IsCombatActionState st{};
    st.EActionState = Field<uint8_t>(beh, PawnBehavior_ActionState);
    if (!(eb.Call(pawn, "IsCombatActionState", "BioPawn", &st) && st.ReturnValue)) {
        eb.Call(pawn, "DrawPrimaryWeapon", "BioPawn", nullptr);
        return note("weapon away: DrawPrimaryWeapon (as the game does for Shepard)");
    }
    UObject* mgr = Field<UObject*>(pc, BioPC_GameModeManager);
    Parms::EnableMode m{};
    m.Mode = 4;
    const bool ok = mgr && eb.IsLiveObject(mgr) && eb.Call(mgr, "EnableMode", "SFXGameModeManager", &m);
    note(ok ? std::string("EnableMode(4): the squad command menu; game mode now ") + ModeName(eb.CurrentGameMode()) : std::string("EnableMode(4) NOT called (no game mode manager)"));
}

} // namespace PortGame
void LE1BodyPhysicsSweep();   // v0.20.101 (EngineBridgeGame.cpp)
namespace PortGame {
void ShepLookTick();   // v0.21.3 (SquadMenuLE1.cpp): the host's Shepard's armour and helmet on clients
void CopyHolsterTick();   // v0.21.99 (SquadMenuLE1.cpp): a holstered copy stuck in combat

// v0.21.148 (me1-qa 001887, StuckWatch's first catch: 'STUCK conversation for 20 s (... id 00000000; host: menu)'): a client asked
// Opold's talk; the host's talk ended in OpenShop; our copy of the conversation ended (22:48:31.115) and the shop opened over it
// (22:48:31.272, the host's run). When the shop closed, the game's mode went back to Conversation with no conversation left: the
// letterbox camera and no control. SFXGameModeConversation is enabled and disabled natively by the conversation; nothing turned it
// off. Here: our game mode Conversation for 3 s with no active conversation (PortGame::ReadConversation) -> the game's own
// SFXGameModeManager.DisableMode(Conversation) (SFXGame.txt #22259: deactivates that mode and UpdateCurrentMode; same parms as
// EnableMode, LExSDK LE1 USFXGameModeManager_eventDisableMode_Parms). Any player (the host too).
// v0.21.316 (me1-qa 003744: the client crashed at +0xC858E7 at the end of Kirrahe's talk): a talk notes each squadmate's weapon state
// when it begins (m_mapPreviousWeps) and gives it back when it ends, by pawn pointer. The camp's beach squad was destroyed 0.36 s after
// our copy of the talk began (MirrorHostSoloSquad), and nothing takes a dead pawn out of that native map. The give-back skips a null
// key (exe 0xc858ab), so a pawn that is gone or going has its key cleared, every tick: its memory lasts until the next GC.
static void DeadPawnsInTalkTick() {
    EngineBridge& eb = EngineBridge::Get();
    UObject* wi = eb.WorldInfo();
    if (!wi || !eb.IsA(wi, "BioWorldInfo")) return;
    UObject* conv = Field<UObject*>(wi, BioWorldInfo_CurrentConversation);
    if (!conv || !eb.IsLiveObject(conv)) return;
    uint8_t* map = reinterpret_cast<uint8_t*>(conv) + Conversation_PreviousWeps;
    auto& el = *reinterpret_cast<TArray<uint8_t>*>(map);
    const int bits = *reinterpret_cast<int32_t*>(map + PreviousWeps_NumBits);
    if (!el.Data || el.Count <= 0 || el.Count > 64 || bits < el.Count || bits > 1024) return;
    const uint32_t* heap = *reinterpret_cast<uint32_t**>(map + PreviousWeps_BitsHeap);
    const uint32_t* words = heap ? heap : reinterpret_cast<uint32_t*>(map + PreviousWeps_Bits);
    for (int i = 0; i < el.Count; ++i) {
        if (!(words[i / 32] & (1u << (i % 32)))) continue;   // a free slot
        UObject*& key = *reinterpret_cast<UObject**>(el.Data + static_cast<size_t>(i) * PreviousWeps_Stride);
        if (!key) continue;
        // v0.21.317 (003755: noticed 23 s after the destroy): Destroy sets only bDeleteMe; IsPendingKill is true once it is freed
        const bool freed = eb.IsPendingKill(key);
        if (!freed && !(eb.IsA(key, "Actor") && (Field<uint32_t>(key, Actor_DeleteFlags) & Actor_bDeleteMe))) continue;
        const std::string who = eb.IsLiveObject(key) ? eb.NameWithNumber(key) : std::string("a pawn already freed");
        key = nullptr;
        static int s_logs = 0;
        if (s_logs < 30) { ++s_logs; Log("PortGame (ME1): " + who + " is gone, but the running talk (" + eb.NameWithNumber(conv) + ") still had it on its list to give its weapon back: taken off"); }
    }
}

// v0.21.317 (me1-qa 003762): the mission has failed here (EndGame ran) and no save is loaded yet. The game still lets us save then.
bool GameOver() {
    EngineBridge& eb = EngineBridge::Get();
    UObject* wi = eb.WorldInfo();
    return wi && eb.IsA(wi, "BioWorldInfo") && (Field<uint32_t>(wi, BioWorldInfo_FlagsC88) & BioWorldInfo_bTriggeredGameOver) != 0;
}

static double s_orphanSoonMs = 0;   // v0.21.314 (003733): we just ended a talk of our own: its mode goes after 0.2 s, not 3 s
void EndOrphanModeSoon() { s_orphanSoonMs = EngineBridge::NowMs(); }
static double s_orphanNowMs = 0;   // v0.21.401 (E148-1): that talk's end is certain: its mode goes on the next tick
void OrphanConversationModeTick() {
    static double s_sinceMs = 0;
    static int s_fixes = 0;
    EngineBridge& eb = EngineBridge::Get();
    const int mode = eb.CurrentGameMode();
    ConvState cs;
    const bool orphan = mode >= 0 && IsConversationMode(mode) && !(ReadConversation(cs) && cs.active);
    const double now = EngineBridge::NowMs();
    if (!orphan) { s_sinceMs = 0; return; }
    if (s_sinceMs == 0) { s_sinceMs = now; return; }
    const bool soon = s_orphanSoonMs > 0 && now - s_orphanSoonMs < 3000.0;
    const bool atOnce = s_orphanNowMs > 0 && now - s_orphanNowMs < 1000.0;
    if (now - s_sinceMs < (atOnce ? 0.0 : soon ? 200.0 : 3000.0)) return;
    s_sinceMs = 0;
    s_orphanSoonMs = 0;
    s_orphanNowMs = 0;
    UObject* pc = eb.PC();
    UObject* mgr = (pc && eb.IsA(pc, "BioPlayerController")) ? Field<UObject*>(pc, BioPC_GameModeManager) : nullptr;
    Parms::EnableMode m{};   // DisableMode's parms have the same layout (Mode 0x0, the optional ModeSpecifier 0x4)
    m.Mode = static_cast<uint8_t>(mode);
    const bool ok = mgr && eb.IsLiveObject(mgr) && eb.Call(mgr, "DisableMode", "SFXGameModeManager", &m);
    // v0.21.164 (automation item 5): the v0.21.148 fix (E2248-1) stays checked in every run: the orphan mode is gone after DisableMode
    const int after = eb.CurrentGameMode();
    COOP_EXPECT_MSG(ok && !IsConversationMode(after), "E2248-1",
                    std::string("orphan ") + ModeName(mode) + (ok ? std::string(" still ") + ModeName(after) + " after DisableMode" : std::string(": no game mode manager")));
    if (++s_fixes <= 20)
        Log(std::string("PortGame (ME1): game mode ") + ModeName(mode) + (soon ? " still on after a talk ended here: " : " for 3 s with no conversation: ") +
            (ok ? std::string("DisableMode called, game mode now ") + ModeName(eb.CurrentGameMode()) : std::string("DisableMode NOT called (no game mode manager)")));
}

// v0.21.410 (E2155-1; RUNT2 000037, 001573: after a talk the client's camera stayed on the talk's last picture until a load). A talk switches the
// camera off between its lines and on again for the next line and at its end, always by BioConversation.DisableCamera (SFXGame.txt #12337), which
// goes through the controller of the talk's player pawn (m_pConversationPlayer). Our squadmate lent while the camera was off: that pawn has an
// AI's controller by then, so nothing switches ours on again. So: off while no talk runs here, or while the talk's player pawn isn't ours -> on.
static void CameraOffAfterTalkTick() {
    static double s_sinceMs = 0;
    static int s_fixes = 0;
    EngineBridge& eb = EngineBridge::Get();
    UObject* pc = eb.PC();
    UObject* cam = NetManager::Get().IsClient() && pc && eb.IsLiveObject(pc) && eb.IsA(pc, "BioPlayerController") ? Field<UObject*>(pc, PC_PlayerCamera) : nullptr;
    if (!cam || !eb.IsLiveObject(cam) || !eb.IsA(cam, "SFXCameraNativeBase")) { s_sinceMs = 0; return; }
    uint32_t& f = Field<uint32_t>(cam, SFXCamera_Flags58C);
    if (!(f & SFXCamera_bDisabled)) { s_sinceMs = 0; return; }
    ConvState cs;
    const bool talk = ReadConversation(cs) && cs.active;
    if (talk) {
        UObject* who = Field<UObject*>(cs.conv, Conversation_Player);
        if (!who || !eb.IsLiveObject(who) || !eb.IsA(who, "Pawn") || Field<UObject*>(who, Pawn_Controller) == pc) { s_sinceMs = 0; return; }
    }
    const double now = EngineBridge::NowMs();
    if (s_sinceMs <= 0) { s_sinceMs = now; return; }
    if (now - s_sinceMs < 40.0) return;   // the game's own end of the talk goes first
    f &= ~SFXCamera_bDisabled;
    s_sinceMs = 0;
    if (++s_fixes <= 30) Log(std::string("PortGame (ME1): our camera was still switched off ") + (talk ? "by a talk whose player pawn we no longer play" : "with no talk running here") +
                             " (we play " + eb.NameWithNumber(eb.PlayerPawn()) + "): on again");
}

// v0.21.381 (G3, G4, the user's session of 27 Dec: after a talk the client could turn and shoot but not walk until a load). A talk's start sets
// BioPlayerController.m_bIsStoppedForConv (native 0xc81665); its end clears it on the controller of the talk's player pawn (0xc8502b). When our
// squadmate was lent during the talk that pawn no longer has our controller, so the flag stays, and ABioPawn::TickMoveControl skips walking.
// With no talk running here for half a second it is cleared. Whatever else keeps us from walking is logged.
static void StoppedForTalkTick() {
    static double s_sinceMs = 0, s_stillMs = 0, s_loggedMs = 0;
    static bool s_fromTalk = false;   // v0.21.401: the flag was set while a talk ran here, and has stayed since
    static int s_fixes = 0, s_logs = 0;
    static FVector s_at;
    static APawn* s_pawn = nullptr;
    EngineBridge& eb = EngineBridge::Get();
    UObject* pc = eb.PC();
    if (!NetManager::Get().IsClient() || !pc || !eb.IsLiveObject(pc) || !eb.IsA(pc, "BioPlayerController")) { s_sinceMs = s_stillMs = 0; return; }
    const double now = EngineBridge::NowMs();
    ConvState cs;
    const bool talk = ReadConversation(cs) && cs.active && !cs.ambient;
    uint32_t& f = Field<uint32_t>(pc, BioPC_Flags0BB0);
    if (!(f & BioPC_bIsStoppedForConv)) s_fromTalk = false;
    else if (talk) s_fromTalk = true;
    if (!(f & BioPC_bIsStoppedForConv) || talk) s_sinceMs = 0;
    else if (s_sinceMs <= 0) s_sinceMs = now;
    else if (now - s_sinceMs >= (s_fromTalk ? 40.0 : 500.0)) {
        f &= ~BioPC_bIsStoppedForConv;
        s_sinceMs = 0;
        if (s_fromTalk) s_orphanNowMs = now;
        s_fromTalk = false;
        EndOrphanModeSoon();   // v0.21.400: a Conversation mode the same talk left on goes now, not after 3 s
        if (++s_fixes <= 30) Log("PortGame (ME1): no talk runs here, but our controller was still stopped for one (we play " +
                                 eb.NameWithNumber(eb.PlayerPawn()) + "): it can walk again");
    }
    APawn* p = eb.PlayerPawn();
    UObject* in = Field<UObject*>(pc, PlayerController_PlayerInput);
    const int mode = eb.CurrentGameMode();
    const bool pushing = p && in && eb.IsLiveObject(p) && eb.IsLiveObject(in) && !talk && mode == 0 && eb.IsA(p, "BioPawn") && !eb.IsA(p, "BioVehicleBase") &&
                         std::fabs(Field<float>(in, PlayerInput_aBaseY)) + std::fabs(Field<float>(in, PlayerInput_aForward)) + std::fabs(Field<float>(in, PlayerInput_aStrafe)) > 0.0f;
    if (!pushing || p != s_pawn || s_stillMs <= 0 || (eb.Location(p) - s_at).SizeSquared() > 400.0f) {
        s_stillMs = pushing ? now : 0;
        s_pawn = p;
        if (pushing) s_at = eb.Location(p);
        return;
    }
    if (now - s_stillMs < 2000.0 || now - s_loggedMs < 10000.0 || s_logs >= 20) return;
    ++s_logs;
    s_loggedMs = now;
    char b[260];
    snprintf(b, sizeof b, " hasn't moved in %.1f s with a move key held: controller flags %08X, move input ignored %d, physics %d, ground speed %.0f, "
             "pawn flags %08X %08X (a wall, or something holds it)", (now - s_stillMs) / 1000.0, f, static_cast<int>(Field<uint8_t>(pc, PlayerController_IgnoreMoveInput)),
             static_cast<int>(Field<uint8_t>(p, Actor_Physics)), Field<float>(p, Pawn_GroundSpeed), Field<uint32_t>(p, BioPawn_TalkFlags), Field<uint32_t>(p, BioPawn_CoverFlags));
    Log("PortGame (ME1): our " + eb.NameWithNumber(p) + b);
}

// v0.21.203 (R2432-1/E2440-1, me1-qa 002440): the save the failure screen's Resume went back to. BioSFHandler_GameOver.HandleEvent case 3
// (ME1 dump SFXGame.txt #20704) calls CurrentGame.LoadMostRecentSaveRecord, and that native (exe 0xb6e250 -> 0xadb560) loads the record whose
// file name is the profile's m_sLastSaveGame (the career's first record only when none has that name). The game writes the field in two
// places, after a load (0xcc81c0) and after a finished save (0xae2d13), so once the new world has settled it names the save it came from.
static bool ReloadedSaveLE1(std::string& career, std::string& file) {
    EngineBridge& eb = EngineBridge::Get();
    UObject* wi = eb.WorldInfo();
    if (!wi || !eb.IsA(wi, "BioWorldInfo")) return false;
    Parms::GetBioGamerProfile p{};
    if (!eb.Call(wi, "GetBioGamerProfile", "BioWorldInfo", &p)) { Log("PortGame (ME1): reloaded save: no GetBioGamerProfile"); return false; }
    UObject* profile = static_cast<UObject*>(p.ReturnValue);
    if (!profile || !eb.IsLiveObject(profile) || !eb.IsA(profile, "BioGamerProfile")) { Log("PortGame (ME1): reloaded save: no gamer profile"); return false; }
    const std::string last = EngineBridge::FStringToUtf8(Field<FStringRaw>(profile, BioGamerProfile_LastSaveGame));
    UObject* game = Field<UObject*>(wi, BioWorldInfo_CurrentGame);
    const std::string id = game && eb.IsLiveObject(game) ? EngineBridge::FStringToUtf8(Field<FStringRaw>(game, BioSaveGame_CharacterID)) : std::string();
    Log("PortGame (ME1): the save the game went back to: the profile's last save '" + last + "', career '" + id +
        "'; the engine's current save '" + eb.CurrentSaveFilename() + "'");
    // E325-1 (me1-qa RUNT2 000325: a QuickSave, 0.3 s later a load of the AutoSave): the save was still being written when the load began and
    // put its own name into the profile after the load's. The engine's current save carries a folder only once it was read from its file, so
    // that one was loaded; it wins when it is this career's and the profile's save was written less than 60 s ago.
    if (const std::string full = eb.CurrentSaveFilename(); !id.empty() && full.find_last_of("\\/") != std::string::npos) {
        const size_t fc = full.find_last_of("\\/");
        std::string real = full.substr(fc + 1), prof = last.substr(last.find_last_of("\\/") == std::string::npos ? 0 : last.find_last_of("\\/") + 1);
        if (const size_t d = real.find_last_of('.'); d != std::string::npos) real.resize(d);
        if (const size_t d = prof.find_last_of('.'); d != std::string::npos) prof.resize(d);
        const std::string profUtf8 = full.substr(0, fc + 1) + prof + ".pcsav";
        std::wstring profPath(profUtf8.size() + 1, L'\0');
        profPath.resize(static_cast<size_t>(std::max(0, MultiByteToWideChar(CP_UTF8, 0, profUtf8.c_str(), static_cast<int>(profUtf8.size()), profPath.data(), static_cast<int>(profPath.size())))));
        WIN32_FILE_ATTRIBUTE_DATA fa{};
        FILETIME nowFt{};
        GetSystemTimeAsFileTime(&nowFt);
        const auto u64 = [](const FILETIME& ft) { return (static_cast<uint64_t>(ft.dwHighDateTime) << 32) | ft.dwLowDateTime; };
        const bool ours = real.size() > id.size() + 1 && real[id.size()] == '_' && _strnicmp(real.c_str(), id.c_str(), id.size()) == 0;
        if (ours && !prof.empty() && _stricmp(real.c_str(), prof.c_str()) != 0 && GetFileAttributesExW(profPath.c_str(), GetFileExInfoStandard, &fa) &&
            u64(nowFt) < u64(fa.ftLastWriteTime) + 600000000ull) {
            Log("PortGame (ME1): the profile names '" + prof + "', a save finished as the load began; the save really loaded is '" + real + "'");
            career = id;
            file = real + ".pcsav";
            return true;
        }
    }
    // "John03_QuickSave", with or without a folder and an extension.
    const size_t cut = last.find_last_of("\\/");
    std::string name = cut == std::string::npos ? last : last.substr(cut + 1);
    const size_t dot = name.find_last_of('.');
    if (dot != std::string::npos) name.resize(dot);
    if (id.empty() || name.size() <= id.size() + 1 || name[id.size()] != '_' || _strnicmp(name.c_str(), id.c_str(), id.size()) != 0) return false;
    career = id;
    file = name + ".pcsav";
    return true;
}
static const bool s_reloadedSaveRegistered = (RegisterReloadedSave(&ReloadedSaveLE1, true), true);

// v0.21.204 (MedigelLE1: one medi-gel pool): UseFirstAid casts the pawn to SFXPawn_Player, so the first-aid key does nothing for a squadmate.
// The keys bound to PC_FirstAid are polled as the swap key's are; a press in Default mode asks the host.
static void PossessedFirstAidTick() {
    static std::vector<uint32_t> s_keys;
    static std::string s_names;
    static double s_readMs = -1e12;
    static bool s_wasDown = false;
    EngineBridge& eb = EngineBridge::Get();
    const double now = EngineBridge::NowMs();
    if (now - s_readMs > 5000.0) {
        std::vector<uint32_t> keys;
        std::string names;
        if (ReadAliasKeys("PC_FirstAid", keys, names)) {
            s_readMs = now;
            if (!keys.empty() && names != s_names) Log("PortGameLE1: the game's first-aid key (PC_FirstAid) is " + names + "; a co-op player's press asks the host for a medi-gel");
            if (!keys.empty()) { s_keys = keys; s_names = names; }
        }
    }
    bool down = false;
    for (uint32_t k : s_keys) if (Gamepad::KeyDown(k)) down = true;
    const bool pressed = down && !s_wasDown;
    s_wasDown = down;
    if (!pressed) return;
    APawn* pawn = eb.PlayerPawn();
    if (!pawn || !eb.IsA(pawn, "BioPawn") || eb.IsA(pawn, "SFXPawn_Player")) return;   // Shepard: the game's own key
    if (std::string(ModeName(eb.CurrentGameMode())) != "Default") return;
    MedigelLE1::RequestHeal("first-aid key");
}

// The melee trial (E312-1): TryMelee (#26477) sets the power for the weapon in hand and starts it, for an SFXPawn_Player only. A squadmate has
// both powers and the same behavior, so the host does the same on its copy
std::string MeleePowerLE1(APawn* pawn) {
    EngineBridge& eb = EngineBridge::Get();
    UObject* beh = pawn && eb.IsA(pawn, "BioPawn") ? Field<UObject*>(pawn, BioPawn_Behavior) : nullptr;
    UObject* eq = beh && eb.IsLiveObject(beh) && eb.IsA(beh, "BioPawnBehavior") ? Field<UObject*>(beh, PawnBehavior_Equipment) : nullptr;
    return eq && eb.IsLiveObject(eq) && Field<uint8_t>(eq, Equipment_QuickSlotCurrent) == Equipment_SlotPistol ? "Pistol_Whip" : "Rifle_Butt";
}
bool IsMeleePowerLE1(const std::string& power) { return power == "Pistol_Whip" || power == "Rifle_Butt"; }
bool MeleeLE1(APawn* pawn, const FNameRaw& power, APawn* target, std::string& how) {
    EngineBridge& eb = EngineBridge::Get();
    UObject* beh = pawn && eb.IsA(pawn, "BioPawn") ? Field<UObject*>(pawn, BioPawn_Behavior) : nullptr;
    UClass* cls = eb.FindClass("BioActivePower");
    if (!beh || !eb.IsLiveObject(beh) || !eb.IsA(beh, "BioEpicPawnBehavior") || !cls) { how = "no behavior or no BioActivePower"; return false; }
    if (target) Field<AActor*>(beh, Behavior_CurrentTarget) = target;
    Parms::SetCurrentPower sp{ power, 0.0f, 0 };
    if (!eb.Call(beh, "SetCurrentPower", "BioEpicPawnBehavior", &sp)) { how = "SetCurrentPower not callable"; return false; }
    Parms::AcquireActive a{ cls, 1u, nullptr };
    const bool ok = eb.Call(beh, "AcquireActive", "BioActorBehavior", &a) && a.ReturnValue;
    how = std::string("melee: SetCurrentPower ") + (sp.ReturnValue ? "yes" : "no") + ", recharge " + std::to_string(sp.fCooldownRemaining).substr(0, 4) + " s, AcquireActive " +
          (ok ? "gave " + eb.NameWithNumber(static_cast<UObject*>(a.ReturnValue)) : std::string("gave none"));
    return ok;
}
static void PossessedMeleeTick() {
    static std::vector<uint32_t> s_keys;
    static std::string s_names;
    static double s_readMs = -1e12;
    static bool s_wasDown = false;
    EngineBridge& eb = EngineBridge::Get();
    const double now = EngineBridge::NowMs();
    if (now - s_readMs > 5000.0) {
        std::vector<uint32_t> keys;
        std::string names;
        if (ReadAliasKeys("PC_Melee", keys, names)) {
            s_readMs = now;
            if (!keys.empty() && names != s_names) Log("PortGameLE1: the game's melee key (PC_Melee) is " + names + "; a co-op player's press asks the host for a strike");
            if (!keys.empty()) { s_keys = keys; s_names = names; }
        }
    }
    bool down = false;
    for (uint32_t k : s_keys) if (Gamepad::KeyDown(k)) down = true;
    const bool pressed = down && !s_wasDown;
    s_wasDown = down;
    if (!pressed) return;
    APawn* pawn = eb.PlayerPawn();
    if (!pawn || !eb.IsA(pawn, "BioPawn") || eb.IsA(pawn, "SFXPawn_Player")) return;   // Shepard: the game's own key
    if (std::string(ModeName(eb.CurrentGameMode())) != "Default") return;
    PortCombat::Get().RequestMelee();
}

// v0.21.319: the same for the grenade key: UseGrenade (#26519) also wants an SFXPawn_Player
static void PossessedGrenadeTick() {
    static std::vector<uint32_t> s_keys;
    static std::string s_names;
    static double s_readMs = -1e12;
    static bool s_wasDown = false;
    EngineBridge& eb = EngineBridge::Get();
    const double now = EngineBridge::NowMs();
    if (now - s_readMs > 5000.0) {
        std::vector<uint32_t> keys;
        std::string names;
        if (ReadAliasKeys("PC_Grenade", keys, names)) {
            s_readMs = now;
            if (!keys.empty() && names != s_names) Log("PortGameLE1: the game's grenade key (PC_Grenade) is " + names + "; a co-op player's press asks the host for a grenade");
            if (!keys.empty()) { s_keys = keys; s_names = names; }
        }
    }
    bool down = false;
    for (uint32_t k : s_keys) if (Gamepad::KeyDown(k)) down = true;
    const bool pressed = down && !s_wasDown;
    s_wasDown = down;
    if (!pressed) return;
    APawn* pawn = eb.PlayerPawn();
    if (!pawn || !eb.IsA(pawn, "BioPawn") || eb.IsA(pawn, "SFXPawn_Player")) return;   // Shepard: the game's own key
    if (std::string(ModeName(eb.CurrentGameMode())) != "Default") return;
    GrenadeLE1::RequestThrow("grenade key");
}

void ProbeTick() { DeadPawnsInTalkTick(); OrphanConversationModeTick(); StoppedForTalkTick(); CameraOffAfterTalkTick(); ShepLookTick(); CopyHolsterTick(); PossessedPortArmsTick(); PossessedDrawTick(); PossessedBoundsTick(); HubPuppetBoundsTick(); PossessedSwapTick(); PossessedHolsterTick(); PossessedFirstAidTick(); PossessedMeleeTick(); PossessedGrenadeTick(); GrenadeLE1::Tick(); PossessedWeaponStatsTick(); PossessedStormTick(); PossessedYawLogTick(); PossessedCommandMenuTick(); LE1BodyPhysicsSweep(); StoreLE1::Tick(); MedigelLE1::Tick(); HudArcLE1::Tick(); DownPoseLE1::Tick(); MakoGunnerLE1::Tick(); FallGuardLE1::Tick(); GalaxyLE1::Tick(); Stage1Probe::Get().Tick(); }   // v0.21.264: PossessedBoundsTick; v0.21.224: DownPoseLE1; v0.21.220: HudArcLE1; v0.20.57: StoreLE1; v0.20.59: swap; v0.20.96: command menu; v0.20.113: Mako gunner seat
void ProbeRun(const std::string& line) { Stage1Probe::Get().Run(line); }

} // namespace PortGame
} // namespace ME3Coop
