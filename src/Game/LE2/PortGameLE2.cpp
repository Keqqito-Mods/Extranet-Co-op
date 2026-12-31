// v0.19.0: Mass Effect 2's answers to the port modules (src/Game/Port/PortGame.hpp). Values and calls come from the LE2
// SDK and the Stage 1 probe results (docs/RESEARCH_LE2.md, TESTING.md "ME2 Stage 1").
#include "PortGame.hpp"

#include <algorithm>
#include <atomic>
#include <cctype>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <string>
#include <unordered_map>
#include <vector>

#include "Core/Log.hpp"
#include "Network/NetManager.hpp"
#include "PortCombat.hpp"
#include "PortReact.hpp"
#include "PortFx.hpp"
#include "PortSquad.hpp"
#include "PortBorrow.hpp"
#include "PortScenes.hpp"
#include "PortWorld.hpp"
#include "StateNet.hpp"
#include "Stage1Probe.hpp"
#include "PowerWheelRoute.hpp"
#include "LevelKeep.hpp"
#include "StoreCredits.hpp"
#include "FireBlock.hpp"
#include "FocusSound.hpp"
#include "Backport.hpp"
#include "HeavyLE2.hpp"
#include "GalaxyLE2.hpp"
#include "HammerLE2.hpp"
#include "WheelLE2.hpp"
#include "RankHelperLE2.hpp"
#include "MedigelLE2.hpp"
#include "HudWatchLE2.hpp"
#include "MissionComputerLE2.hpp"
#include "ClientDeathLE2.hpp"
#include "JokerWatchLE2.hpp"
#include "CoverLE2.hpp"
#include "ClassScan.hpp"

namespace ME3Coop {
namespace PortGame {

using namespace Sdk;

static std::string Lower(std::string s) {
    for (char& c : s) c = static_cast<char>(tolower(static_cast<unsigned char>(c)));
    return s;
}

// Tags: Default__SFXGame.HenchmanPackageMap (PORT_LE1_LE2.md §3); confirmed in game: hench_grunt, hench_leading,
// hench_vixen, hench_garrus, hench_thief, hench_wilson (TESTING.md G2 henchrecords). Morinth shares Samara's tag.
const std::vector<SquadInfo>& SquadTable() {
    static const std::vector<SquadInfo> kSquad = {
        { 1, "Garrus", "Turian vigilante", { "hench_garrus" } },
        { 2, "Miranda", "Cerberus officer", { "hench_vixen", "hench_vixen2" } },
        { 3, "Jacob", "Cerberus soldier", { "hench_leading", "hench_leading2" } },
        { 4, "Jack", "Biotic convict", { "hench_convict" } },
        { 5, "Mordin", "Salarian scientist", { "hench_professor" } },
        { 6, "Grunt", "Krogan", { "hench_grunt" } },
        { 7, "Tali", "Quarian engineer", { "hench_tali" } },
        { 8, "Thane", "Drell assassin", { "hench_assassin" } },
        { 9, "Samara", "Justicar", { "hench_mystic" } },
        { 10, "Legion", "Geth platform", { "hench_geth" } },
        { 11, "Kasumi", "Master thief", { "hench_thief" } },
        { 12, "Zaeed", "Mercenary", { "hench_veteran" } },
        { 13, "Liara", "Information broker", { "hench_liara" } },
        { 14, "Morinth", "Ardat-Yakshi", { "hench_vampire" } },
        { 15, "Wilson", "Lazarus Station", { "hench_wilson" } },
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
        APawn* p = Field<APawn*>(members.Data + static_cast<size_t>(i) * MemberData_Size, MemberData_SquadMember);
        if (p && eb.IsLiveObject(p) && !eb.IsPendingKill(p)) out.push_back(p);
    }
    return out;
}

uint8_t Identify(APawn* pawn) {
    EngineBridge& eb = EngineBridge::Get();
    if (!pawn || !eb.IsA(pawn, "BioPawn")) return 0;
    const std::string tag = Lower(eb.FNameToString(eb.TagOf(pawn)));
    if (tag.rfind("hench_", 0) != 0) return 0;
    if (tag == "hench_mystic") {                       // Morinth: SFXPawn_Samara_01 (BioH_Mystic_01)
        const std::string cls = Lower(eb.Name(eb.ClassOf(pawn)));
        return (cls.find("morinth") != std::string::npos || cls.find("samara_01") != std::string::npos) ? 14 : 9;
    }
    for (const auto& s : SquadTable())
        for (const char* t : s.tags) if (t && tag == t) return s.id;
    return 0;
}

bool IsPartyPawn(APawn* pawn) {
    EngineBridge& eb = EngineBridge::Get();
    if (!pawn) return false;
    if (pawn == eb.PlayerPawn()) return true;
    UObject* squad = PlayerSquad();
    return squad && eb.IsA(pawn, "BioPawn") && Field<UObject*>(pawn, BioPawn_Squad) == squad;
}

bool HubBodyMode() { return false; }          // ME2's hub squadmates are possessed (row P12)
bool IsHubBody(APawn*) { return false; }
// v0.21.122 (the user, 15 Dec ~08:00, DECISIONS: "see if you can work out the issue with adding bodies"; me2-code's verdict 15 Dec
// 12:59 after probe shepbody SB1-SB4, 002984-003003): on a client playing its own Shepard as the fallback (the host has no squad
// here, e.g. Arrival), the host's Shepard had no body on this screen. A second Shepard body stands for it, as ME1's F3 hub body does:
// spawned on and owned by the WorldInfo (its Outer the persistent level; both old ME2 spawn crashes, 000108 and 001211, were other
// spawns), dressed as our Shepard (our copy of the host's: the joined save), never damaged, no collision, no controller,
// moved by the puppet mover to the host's received transform. PortSquad::HostBodyTick decides when (FallbackHostBody, below).
static APawn* s_hostBody = nullptr;
static uint64_t s_hostBodyEpoch = 0;
static bool s_hostBodyShown = false;
static double s_hostBodyNextTryMs = 0, s_hostBodyNextDressMs = 0;
static int s_hostBodyTries = 0;
static bool HostBodyLive() {
    EngineBridge& eb = EngineBridge::Get();
    if (s_hostBody && (eb.WorldEpoch() != s_hostBodyEpoch || !eb.IsLiveObject(s_hostBody) || eb.IsPendingKill(s_hostBody))) {
        s_hostBody = nullptr; s_hostBodyShown = false;
    }
    return s_hostBody != nullptr;
}
APawn* HostBody() { return HostBodyLive() ? s_hostBody : nullptr; }
static const bool s_fallbackBodyRegistered = (PortGame::RegisterFallbackHostBody(true), true);
// v0.21.141 (PortGame::SoloCombatMap; me2-qa 003260): Arrival's maps (BioP_ArvLvl1-5, Shepard alone against the Project's guards).
static bool ArrivalMap() {
    const std::string& m = EngineBridge::Get().MapName();
    return m.size() >= 8 && (m[0] | 0x20) == 'b' && (m[1] | 0x20) == 'i' && (m[2] | 0x20) == 'o' && (m[3] | 0x20) == 'p' && m[4] == '_' &&
           (m[5] | 0x20) == 'a' && (m[6] | 0x20) == 'r' && (m[7] | 0x20) == 'v';
}
// v0.21.147 (me2-qa 003303, BioP_N7DriveBy: the level stored the squad for the Hammerhead drive, so the host sent no enemy snapshots
// and the client's geth copies stood at their spawn spots for 9 min while the host's moved): a world that had a mission squad keeps
// enemy authority and the census (as N7Ruins, whose squad stays listed through the drive, always had)
bool LE2MissionWorldNow();   // EngineBridgeGame.cpp
static bool SoloCombatHere() {
    if (ArrivalMap()) return true;
    if (!LE2MissionWorldNow()) return false;
    static uint64_t s_loggedEpoch = 0;
    if (s_loggedEpoch != EngineBridge::Get().WorldEpoch()) {
        s_loggedEpoch = EngineBridge::Get().WorldEpoch();
        Log("PortGame (ME2): " + EngineBridge::Get().MapName() + "'s squad is stored (a vehicle section); its enemies stay the host's as in the mission");
    }
    return true;
}
static const bool s_soloCombatRegistered = (PortGame::RegisterSoloCombatMap(&SoloCombatHere), true);

// The game's own steps (shepbody look, 002994/002999): GameInfo.SpawnDefaultPawnFor gives a new player pawn its MorphHead (without
// one UpdateBodyAppearance takes the pawn type's default face); SFXPawn_Player.CopyPawnAppearance (the outfit screen's call) copies
// the outfit IDs and updates; OverrideHelmetID (ForceShowHelmet's breather helmet) and bUseCasualAppearance it leaves out. Only when
// something differs, so a change of our Shepard's outfit or helmet (a vacuum level's breather) reaches the body within a second.
static void DressHostBody(APawn* body, APawn* me) {
    EngineBridge& eb = EngineBridge::Get();
    if (!eb.IsA(body, "SFXPawn_Player") || !me || !eb.IsLiveObject(me) || !eb.IsA(me, "SFXPawn_Player")) return;
    UObject* morph = Field<UObject*>(me, BioPawn_MorphHead);
    if (morph && !eb.IsLiveObject(morph)) morph = nullptr;
    const uint8_t* a = reinterpret_cast<const uint8_t*>(me) + PlayerPawn_CasualID;
    const uint8_t* c = reinterpret_cast<const uint8_t*>(body) + PlayerPawn_CasualID;
    const uint32_t casualMe = Field<uint32_t>(me, PlayerPawn_FlagsDB0) & PlayerPawn_bUseCasualAppearance;
    const bool same = std::memcmp(a, c, 13 * 4) == 0 && Field<UObject*>(body, BioPawn_MorphHead) == morph &&
                      (Field<uint32_t>(body, PlayerPawn_FlagsDB0) & PlayerPawn_bUseCasualAppearance) == casualMe &&
                      Field<uint8_t>(body, PlayerPawn_CombatAppearance) == Field<uint8_t>(me, PlayerPawn_CombatAppearance);
    if (same) return;
    if (morph) Field<UObject*>(body, BioPawn_MorphHead) = morph;   // shared: ours keeps it
    Parms::CopyPawnAppearance cp{ me };
    const bool ok = eb.Call(body, "CopyPawnAppearance", "SFXPawn_Player", &cp);
    Field<int32_t>(body, PlayerPawn_OverrideHelmetID) = Field<int32_t>(me, PlayerPawn_OverrideHelmetID);
    uint32_t& f = Field<uint32_t>(body, PlayerPawn_FlagsDB0);
    f = (f & ~PlayerPawn_bUseCasualAppearance) | casualMe;
    const bool up = eb.Call(body, "UpdateAppearance", "SFXPawn_Player", nullptr);
    Log("PortGame: host body: dressed as " + eb.NameWithNumber(me) + " (helmet " + std::to_string(Field<int32_t>(me, PlayerPawn_HelmetID)) + ", override " +
        std::to_string(Field<int32_t>(me, PlayerPawn_OverrideHelmetID)) + ", casual " + (casualMe ? "1" : "0") + "): " + (ok && up ? "ok" : "a call FAILED"));
}

static APawn* SpawnHostBody(APawn* me, const FVector& pos, const FRotator& rot) {
    EngineBridge& eb = EngineBridge::Get();
    if (!me || !eb.IsA(me, "SFXPawn_Player")) { Log("PortGame: host body: our pawn is no SFXPawn_Player; none spawned"); return nullptr; }
    UObject* wi = eb.WorldInfo();
    UObject* wiOuter = wi ? Field<UObject*>(wi, Object_Outer) : nullptr;
    if (!wi || !wiOuter || !eb.IsLiveObject(wiOuter) || !eb.IsA(wiOuter, "Level")) { Log("PortGame: host body: the WorldInfo's outer is no Level; none spawned"); return nullptr; }
    UObject* type = ActorTypeOf(me);
    if (!type) { Log("PortGame: host body: our Shepard has no pawn type; none spawned (a spawn without one crashed ME2, 000108)"); return nullptr; }
    UObject* arch = Field<UObject*>(me, Object_ObjectArchetype);   // never the live pawn as the template
    if (arch == me || (arch && !eb.IsLiveObject(arch))) arch = nullptr;
    Parms::ActorSpawn sp{};
    sp.SpawnClass = eb.ClassOf(me);
    sp.SpawnOwner = wi;
    sp.SpawnLocation = { pos.X, pos.Y, pos.Z };
    sp.SpawnRotation = { 0, rot.Yaw, 0 };
    sp.ActorTemplate = arch;
    sp.pActorType = type;
    sp.bNoCollisionFail = 1;
    eb.Call(wi, "Spawn", "Actor", &sp);
    APawn* body = static_cast<APawn*>(sp.ReturnValue);
    if (!body || !eb.IsLiveObject(body)) { Log("PortGame: host body: Actor.Spawn returned None"); return nullptr; }
    Field<uint32_t>(body, Actor_Flags27C) &= ~Actor_bCanBeDamaged;
    Field<FNameRaw>(body, Actor_Tag) = Field<FNameRaw>(eb.ClassOf(body), Object_Name);   // not our Shepard's tag
    if (eb.ControllerOf(body)) Field<AController*>(body, Pawn_Controller) = nullptr;   // never ours
    Parms::SetCollision sc{ 0u, 0u, 0u };
    eb.Call(body, "SetCollision", "Actor", &sc);
    DressHostBody(body, me);
    Log("PortGame: host body: " + eb.NameWithNumber(body) + " (" + eb.Name(eb.ClassOf(body)) + ", template " + (arch ? eb.Name(arch) : "none") +
        ", on the WorldInfo) spawned for the host's Shepard; it follows the host's position");
    return body;
}

void HostBodyTick(bool want, const FVector& pos, const FRotator& rot, const FVector& vel, APawn*) {
    EngineBridge& eb = EngineBridge::Get();
    const bool live = HostBodyLive();
    if (eb.WorldEpoch() != s_hostBodyEpoch && !live) { s_hostBodyEpoch = eb.WorldEpoch(); s_hostBodyTries = 0; s_hostBodyNextTryMs = 0; }
    const double now = EngineBridge::NowMs();
    if (!want) {
        if (live) {
            std::string map = eb.MapName();
            for (char& ch : map) ch = static_cast<char>(tolower(static_cast<unsigned char>(ch)));
            if (map == "entrymenu") {   // as ME1 (v0.20.50): never a spawned body in the menu world
                Parms::BoolReturn d{};
                eb.Call(s_hostBody, "Destroy", "Actor", &d);
                Log("PortGame: host body: destroyed (we are at the main menu)");
                s_hostBody = nullptr; s_hostBodyShown = false;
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
    APawn* me = eb.PlayerPawn();
    if (!live) {
        if (!me || s_hostBodyTries >= 3 || now < s_hostBodyNextTryMs) return;
        ++s_hostBodyTries;
        s_hostBodyNextTryMs = now + 10000.0;
        s_hostBody = SpawnHostBody(me, pos, rot);
        s_hostBodyEpoch = eb.WorldEpoch();
        s_hostBodyShown = false;
        s_hostBodyNextDressMs = now + 1000.0;
        if (!s_hostBody) { if (s_hostBodyTries >= 3) Log("PortGame: host body: 3 spawns failed in this world; no host body"); return; }
    }
    if (!s_hostBodyShown) {
        Parms::SetHidden h{ 0u };
        eb.Call(s_hostBody, "SetHidden", "Actor", &h);
        s_hostBodyShown = true;
        Log("PortGame: host body: shown");
    }
    if (now >= s_hostBodyNextDressMs) { s_hostBodyNextDressMs = now + 1000.0; DressHostBody(s_hostBody, me); }
    eb.ApplyPuppetTransform(s_hostBody, pos, FRotator(0, rot.Yaw, 0), vel);
}
// v0.19.67 (ME3 v0.18.57 X1 back-port): the Normandy's briefing levels in the ME2 dump (E:\ME LE 2 Dump): the comm room's briefing
// table BioD_Nor_104Comm, the Illusive Man's QEC calls BioD_Nor_104aCommIM, the debriefs BioD_Nor_110DebriefLeadVixen ..
// BioD_Nor_122DebriefCR3 (incl. 117DebriefStart) and Arrival's BioD_Nor_Hackett.
bool IsBriefingLevel(const std::string& level) {
    std::string l = level;
    for (char& c : l) c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
    if (l.rfind("biod_nor_", 0) != 0) return false;
    return l.rfind("biod_nor_104comm", 0) == 0 || l.rfind("biod_nor_104acommim", 0) == 0 || l.find("debrief") != std::string::npos ||
           l.rfind("biod_nor_hackett", 0) == 0;
}

bool IsHubSquadmate(APawn* pawn) {
    EngineBridge& eb = EngineBridge::Get();
    if (!pawn || pawn == eb.PlayerPawn() || !Identify(pawn) || !eb.IsA(pawn, "SFXPawn_Henchman")) return false;
    AController* c = eb.ControllerOf(pawn);
    return c && eb.IsA(c, "SFXAI_Henchman");   // their field AI (ME1's Normandy crew AI hung the game: run 000083)
}

// RESEARCH_LE2 B6: PlayerController.Possess with the squadmate's AI running crashed ME2 within seconds
// (MassEffect2.exe+0x9c408f); with EnableAI(false, 64) first it worked, and EnableAI(true, 64) after the hand-back.
void BeforePossess(APawn* pawn) { EngineBridge::Get().SetAIEnabled(pawn, false); }
// v0.21.134 (me2-qa 003175/003184, Thane's recruitment BioP_TwrAsA, a client crash 2 of 2: MassEffect2+0xA28BED reading 0x0, 8 s
// after the host's story borrowed the client's Miranda): our own arrival scene had set its conversation up while our PlayerController
// played Miranda, so its m_pConversationPlayer named her; at the hand-back she got her henchman AI back, and when the talk began
// (BioSeqAct_StartConversation's UpdateOp, Kismet scheduler 0x725f50 -> slot 127) the game cast her Controller to a
// BioPlayerController, checked it once to set m_bIsStoppedForConv (+0xB7C bit 0x4000), then called an event on it anyway
// (image from 003184, UBioConversation at the function's this: +0x2C0 owner, +0x2C8 player, +0x300 MatineeSequence). Each live
// conversation still naming the pawn we hand back as its player takes the pawn our PlayerController has now.
void FixTalkSeats(UObject* conv, APawn* from, APawn* to);   // TalkStageLE2.cpp (v0.21.337, E4675-1)
static void RetargetConversationPlayer(APawn* from) {
    EngineBridge& eb = EngineBridge::Get();
    APawn* to = eb.PlayerPawn();
    UClass* cls = eb.FindClass("BioConversation");
    TArray<UObject*>* objs = eb.GObjects();
    if (!from || !to || to == from || !cls || !objs || !objs->Data) return;
    for (int i = 0; i < objs->Count; ++i) {
        UObject* o = objs->Data[i];
        if (!o || eb.ClassOf(o) != cls || eb.IsPendingKill(o)) continue;
        AActor*& player = Field<AActor*>(o, Conversation_Player);
        if (player != static_cast<AActor*>(from)) continue;
        player = to;
        Log("PortGame (ME2): conversation " + eb.NameWithNumber(o) + " named " + eb.NameWithNumber(from) + " as its player; it has " +
            eb.NameWithNumber(to) + " now (the pawn our PlayerController plays after the hand-back)");
        FixTalkSeats(o, from, to);
    }
}

void AfterHandBack(APawn* pawn) {
    EngineBridge::Get().SetAIEnabled(pawn, true);
    RetargetConversationPlayer(pawn);
}
// ---- Squad ranks (RUNT 000100-000101): the live SFXPowerLevelUpHelper of the global Kismet sequence
// (Show_Squad_Level_Weapons.SFXSeqAct_CanSpendTallentPoints_0) in every level. Initialize + SetPawn list the pawn's wheel
// powers; IncreaseRank + ApplyChanges raise the pawn's own power and spend BioPawn.TalentPoints (3 -> 4 cost 4, points
// 6 -> 2). The class default objects are never used: the game copies them into every helper it creates. ----------------
// v0.21.29 (me2-qa 001885, a client crash at PortRanks::Tick -> RankRows -> GetRemainingPoints, a call into the heap): ME2 makes
// helpers in three places (ME2 dump SFXGame.txt): SFXSeqAct_CanSpendTallentPoints.m_Helper (the global Kismet's, lives with the
// level), BioSFHandler_CharacterRecord2.InitializeCharacterRecord (the squad/record screen's, freed after the screen closes:
// BlbGtl's pre-mission screens) and BioLevelUpSystem.AutoLevelUpPowers (a temporary one). The first live one was taken and kept for
// the world, checked only by IsLiveObject: after the pre-mission screen closed, its helper was freed and another object took its
// address and GObjects slot, so Initialize/SetPawn wrote helper fields into that object. Now the Kismet action's helper is
// preferred, a screen's or the level-up system's never taken, and the kept one is checked by slot and class each time.
static UObject* LevelUpHelper() {
    static UObject* s_helper = nullptr;
    static int32_t s_slot = -1;
    static uint64_t s_epoch = 0;
    EngineBridge& eb = EngineBridge::Get();
    UClass* cls = eb.FindClass("SFXPowerLevelUpHelper");
    TArray<UObject*>* objs = eb.GObjects();
    if (!cls || !objs || !objs->Data) return nullptr;
    if (s_epoch == eb.WorldEpoch() && s_helper && s_slot >= 0 && s_slot < objs->Count && objs->Data[s_slot] == s_helper &&
        eb.ClassOf(s_helper) == cls && !eb.IsPendingKill(s_helper))
        return s_helper;
    s_helper = nullptr;
    s_slot = -1;
    s_epoch = eb.WorldEpoch();
    int fallback = -1;
    for (int i = 0; i < objs->Count && !s_helper; ++i) {
        UObject* o = objs->Data[i];
        if (!o || eb.ClassOf(o) != cls || eb.IsPendingKill(o)) continue;
        const std::string path = eb.FullPath(o, 6);
        if (path.find("Default__") != std::string::npos || path.find("BioSFHandler") != std::string::npos ||
            path.find("BioLevelUpSystem") != std::string::npos)
            continue;
        if (path.find("SFXSeqAct_CanSpendTallentPoints") != std::string::npos) { s_helper = o; s_slot = i; }
        else if (fallback < 0) fallback = i;
    }
    if (!s_helper && fallback >= 0) { s_helper = objs->Data[fallback]; s_slot = fallback; }
    RankHelperLE2::OnLooked(s_helper != nullptr);   // v0.21.81
    static int s_logs = 0;
    if (s_helper && s_logs < 20) { ++s_logs; Log("PortGame (ME2): squad ranks use the level-up helper " + eb.FullPath(s_helper, 6)); }
    return s_helper;
}

static UObject* HelperFor(APawn* pawn) {
    EngineBridge& eb = EngineBridge::Get();
    UObject* h = (pawn && eb.IsA(pawn, "BioPawn")) ? LevelUpHelper() : nullptr;
    if (!h) return nullptr;
    Parms::LevelUpInit init{ eb.WorldInfo(), 0 };
    eb.Call(h, "Initialize", "SFXPowerLevelUpHelper", &init);
    Parms::LevelUpSetPawn sp{ pawn, 0 };
    if (!eb.Call(h, "SetPawn", "SFXPowerLevelUpHelper", &sp) || !sp.ReturnValue) return nullptr;
    return h;
}

std::string GalaxyStringRef(int32_t ref);   // below (SFXGame.GetSimpleString, cached)

// v0.21.13 (B3, the squad menu toward ME3's): a string ref's text as the menu shows it: the game's markup (<...>) taken out,
// the spaces it leaves folded
static std::string MenuText(int32_t ref) {
    const std::string raw = GalaxyStringRef(ref);
    std::string out;
    bool tag = false;
    for (char c : raw) {
        if (c == '<') { tag = true; continue; }
        if (c == '>' && tag) { tag = false; continue; }
        if (tag || c == '\r') continue;
        if (c == ' ' && !out.empty() && out.back() == ' ') continue;
        out += c;
    }
    while (!out.empty() && (out.back() == ' ' || out.back() == '\n')) out.pop_back();
    return out;
}
// a rank-4 evolution's name and text, from its class's default object (found once per class name: a GObjects scan)
static std::pair<std::string, std::string> EvolutionText(UObject* cls) {
    static std::unordered_map<std::string, std::pair<std::string, std::string>> s_cache;
    EngineBridge& eb = EngineBridge::Get();
    if (!cls || !eb.IsLiveObject(cls)) return {};
    const std::string key = eb.Name(cls);
    auto it = s_cache.find(key);
    if (it != s_cache.end() && !it->second.first.empty()) return it->second;
    std::pair<std::string, std::string> t;
    if (UObject* def = eb.FindDefaultObject(static_cast<UClass*>(cls))) {
        t.first = MenuText(Field<int32_t>(def, Power_DisplayName));
        t.second = MenuText(Field<int32_t>(def, Power_Description));
    }
    if (s_cache.size() > 256) s_cache.clear();
    s_cache[key] = t;   // an empty name (no game yet to read strings) is asked again next time
    return t;
}
// the power's texts and its rank track: ranks 1-3 from Ranks[], rank 4 as the two evolutions (an evolved power is a subclass of
// its base, so it carries both classes too: the one it is tells which was taken)
static void FillRankText(UObject* pw, RankRow& r) {
    EngineBridge& eb = EngineBridge::Get();
    r.name = MenuText(Field<int32_t>(pw, Power_DisplayName));
    r.desc = MenuText(Field<int32_t>(pw, Power_Description));
    const auto& ranks = Field<TArrayRaw>(pw, Power_Ranks);
    for (int k = 0; ranks.Data && k < ranks.Count && k < 3; ++k) {
        const uint8_t* ri = static_cast<const uint8_t*>(ranks.Data) + k * RankInfo_Size;
        RankCell c;
        c.rank = k + 1;
        c.name = MenuText(*reinterpret_cast<const int32_t*>(ri + RankInfo_Name));
        c.desc = MenuText(*reinterpret_cast<const int32_t*>(ri + RankInfo_Description));
        r.cells.push_back(c);
    }
    UObject* e1 = Field<UObject*>(pw, Power_EvolvedPowerClass1);
    UObject* e2 = Field<UObject*>(pw, Power_EvolvedPowerClass2);
    UObject* mine = eb.ClassOf(pw);
    // v0.21.14 (001478: at rank 4 the pane lost its rank-4 cells): an evolved class sets both to None (dump BioD_EndGm1_110ROMJacob:
    // Default__SFXPower_Pull_Heavy_Hench, superclass SFXPower_Pull_Heavy, then SFXPower_Pull, whose default names Pull_Heavy and
    // Pull_Radius): the nearest ancestor class whose default object names evolutions gives them
    for (UClass* c = mine ? Field<UClass*>(mine, Field_SuperField) : nullptr; !e1 && !e2 && c && eb.IsLiveObject(c); c = Field<UClass*>(c, Field_SuperField)) {
        if (strcmp(eb.Name(c), "SFXPower") == 0) break;
        UObject* def = eb.FindDefaultObject(c);
        if (!def || !eb.IsA(def, "SFXPower")) break;
        e1 = Field<UObject*>(def, Power_EvolvedPowerClass1);
        e2 = Field<UObject*>(def, Power_EvolvedPowerClass2);
    }
    if (!e1 && !e2) return;   // no evolutions (a passive or a loyalty marker)
    r.evolved = 0;   // the evolution taken: our class or one of its ancestors (Pull_Heavy_Hench under Pull_Heavy)
    for (UClass* c = static_cast<UClass*>(mine); !r.evolved && c && eb.IsLiveObject(c); c = Field<UClass*>(c, Field_SuperField))
        r.evolved = c == e1 ? 1 : c == e2 ? 2 : 0;
    for (int evo = 1; evo <= 2; ++evo) {
        const auto t = EvolutionText(evo == 1 ? e1 : e2);
        RankCell c;
        c.rank = 4;
        c.evo = evo;
        c.name = t.first;
        c.desc = t.second;
        r.cells.push_back(c);
    }
}

static void HubPawnTakesRecord(APawn* pawn);   // v0.21.17, below
static void PointsToRecords(APawn* pawn, int points);   // v0.21.21, below

bool RankRows(APawn* pawn, std::vector<RankRow>& rows, int& points) {
    rows.clear();
    points = -1;
    EngineBridge& eb = EngineBridge::Get();
    HubPawnTakesRecord(pawn);   // v0.21.17
    UObject* h = HelperFor(pawn);
    if (!h) return false;
    const char* kCls = "SFXPowerLevelUpHelper";
    Parms::LevelUpPoints pts{ -1 };
    eb.Call(h, "GetRemainingPoints", kCls, &pts);
    points = pts.ReturnValue;
    auto& powers = Field<TArray<UObject*>>(h, LevelUpHelper_Powers);
    for (int i = 0; powers.Data && i < powers.Count && i < 12; ++i) {
        UObject* pw = powers.Data[i];
        if (!pw) continue;
        RankRow r;
        r.power = eb.FNameToString(Field<FNameRaw>(pw, Power_PowerName));
        Parms::LevelUpIndexFloat cur{ i, 0.0f };
        eb.Call(h, "GetCurrentRank", kCls, &cur);
        r.rank = static_cast<int>(cur.ReturnValue + 0.01f);
        Parms::LevelUpIndexBool unl{ i, 0 };
        eb.Call(h, "IsUnlocked", kCls, &unl);
        r.locked = !unl.ReturnValue;
        Parms::LevelUpIndexInt avail{ i, 0 };
        eb.Call(h, "GetAvailableRank", kCls, &avail);
        if (!r.locked && r.rank < avail.ReturnValue) {
            // CanIncreaseRank's cost out-parameter (whether it is filled when the points don't cover it isn't checked: -1 then)
            Parms::LevelUpCanIncrease can{ i, -1, 0 };
            eb.Call(h, "CanIncreaseRank", kCls, &can);
            r.nextCost = can.nCostToIncrease > 0 ? can.nCostToIncrease : -1;
        }
        r.passive = Lower(r.power).find("passive") != std::string::npos;
        // v0.19.117 (the user's decision 7 Nov): the icon the squad screen shows for it, the current rank's (rank 0: the first)
        {
            const auto& ranks = Field<TArrayRaw>(pw, Power_Ranks);
            const int ri = std::max(0, std::min(r.rank, ranks.Count) - 1);
            if (ranks.Data && ri < ranks.Count) {
                const int icon = *reinterpret_cast<const int32_t*>(static_cast<const uint8_t*>(ranks.Data) + ri * RankInfo_Size + RankInfo_Icon);
                if (icon > 0 && icon < 1000) r.picture = "GUI_SF_RecordScreen.RecordScreen#" + std::to_string(icon);
            }
        }
        FillRankText(pw, r);   // v0.21.13
        rows.push_back(r);
    }
    eb.Call(h, "CancelChanges", kCls, nullptr);
    return true;
}

static void SaveRanksToRecord(APawn* pawn);   // below

std::string BuyRank(APawn* pawn, const std::string& power, int evo, int& pointsAfter) {
    pointsAfter = -1;
    EngineBridge& eb = EngineBridge::Get();
    HubPawnTakesRecord(pawn);   // v0.21.17: a buy on a hub pawn behind its record would write the old ranks back
    UObject* h = HelperFor(pawn);
    if (!h) return "no level-up helper in this world";
    const char* kCls = "SFXPowerLevelUpHelper";
    auto& powers = Field<TArray<UObject*>>(h, LevelUpHelper_Powers);
    int idx = -1;
    for (int i = 0; powers.Data && i < powers.Count && i < 12 && idx < 0; ++i)
        if (powers.Data[i] && Lower(eb.FNameToString(Field<FNameRaw>(powers.Data[i], Power_PowerName))) == Lower(power)) idx = i;
    Parms::LevelUpPoints pts{ -1 };
    eb.Call(h, "GetRemainingPoints", kCls, &pts);
    if (idx < 0) { eb.Call(h, "CancelChanges", kCls, nullptr); pointsAfter = pts.ReturnValue; return "no power " + power + " on this squadmate"; }
    UObject* pw = powers.Data[idx];
    // v0.21.22 (ME2 QA 001528: a maxed Heavy Pull was refused as "can't rank up now (16 points)"): rank 4 is the top
    Parms::LevelUpIndexFloat top{ idx, 0.0f };
    eb.Call(h, "GetCurrentRank", kCls, &top);
    if (top.ReturnValue >= 3.99f) {
        eb.Call(h, "CancelChanges", kCls, nullptr);
        pointsAfter = pts.ReturnValue;
        return "already at its top rank";
    }
    Parms::LevelUpCanIncrease can{ idx, 0, 0 };
    eb.Call(h, "CanIncreaseRank", kCls, &can);
    if (!can.ReturnValue) {
        eb.Call(h, "CancelChanges", kCls, nullptr);
        pointsAfter = pts.ReturnValue;
        return "can't rank up now (" + std::to_string(pts.ReturnValue) + " points)";
    }
    Parms::LevelUpIndexFloat cur{ idx, 0.0f };
    eb.Call(h, "GetCurrentRank", kCls, &cur);
    UObject* evolved = nullptr;
    if (cur.ReturnValue >= 3.0f) {   // rank 4 is the evolution: the squad screen asks which one
        evolved = Field<UObject*>(pw, evo == 2 ? Power_EvolvedPowerClass2 : Power_EvolvedPowerClass1);
        if (evo != 1 && evo != 2) { eb.Call(h, "CancelChanges", kCls, nullptr); pointsAfter = pts.ReturnValue; return "rank 4: pick evolution A or B"; }
        if (!evolved) { eb.Call(h, "CancelChanges", kCls, nullptr); pointsAfter = pts.ReturnValue; return "no evolution " + std::to_string(evo) + " for " + power; }
    }
    Parms::LevelUpIndexBool inc{ idx, 0 };
    eb.Call(h, "IncreaseRank", kCls, &inc);
    if (!inc.ReturnValue) { eb.Call(h, "CancelChanges", kCls, nullptr); pointsAfter = pts.ReturnValue; return "IncreaseRank refused"; }
    if (evolved) {
        Parms::LevelUpEvolve ev{ pw, evolved };
        eb.Call(h, "EvolvePower", kCls, &ev);
    }
    eb.Call(h, "ApplyChanges", kCls, nullptr);
    Parms::LevelUpPoints after{ -1 };
    eb.Call(h, "GetRemainingPoints", kCls, &after);
    pointsAfter = after.ReturnValue;
    Log("PortGameLE2: " + eb.NameWithNumber(pawn) + " " + power + " rank " + std::to_string(static_cast<int>(cur.ReturnValue + 0.01f)) + " -> " +
        std::to_string(static_cast<int>(cur.ReturnValue + 1.01f)) + (evolved ? std::string(" as ") + eb.Name(evolved) : std::string()) +
        "; points " + std::to_string(pts.ReturnValue) + " -> " + std::to_string(after.ReturnValue));
    SaveRanksToRecord(pawn);   // v0.21.15
    return "";
}

// v0.19.18 (WORKLIST_2026-10-27b item 1): SFXPowerLevelUpHelper.GetRemainingPoints reads m_Pawn.TalentPoints itself
// (minus what it has spent), so setting the field before SetPawn is what the helper sees.
static int SquadPoints(APawn* pawn) {
    HubPawnTakesRecord(pawn);   // v0.21.18 (001514: the host sent the level file's 0 where the record had 7)
    return (pawn && EngineBridge::Get().IsA(pawn, "BioPawn")) ? Field<int32_t>(pawn, BioPawn_TalentPoints) : -1;
}
static void SetSquadPoints(APawn* pawn, int points) {
    if (pawn && points >= 0 && EngineBridge::Get().IsA(pawn, "BioPawn")) Field<int32_t>(pawn, BioPawn_TalentPoints) = points;
    PointsToRecords(pawn, points);   // v0.21.21 (001523: the client's records kept the points lent for its copy's buy)
}
static const PointsAccess kPointsLE2{ &SquadPoints, &SetSquadPoints };
static const bool s_pointsRegistered = (RegisterPointsAccess(&kPointsLE2), true);

// v0.19.22 (docs/LE2/WORKLIST_2026-10-31 items 1, 4): BioPawn.IsHostile(our pawn) (native; E:\ME LE 2 Dump\SFXGame.txt
// #8455), so a client never hides a story character (Mordin) or an Omega bystander the host doesn't send.
static int HostileToUs(APawn* pawn) {
    EngineBridge& eb = EngineBridge::Get();
    APawn* us = eb.PlayerPawn();
    if (!pawn || !us || pawn == us || !eb.IsA(pawn, "BioPawn")) return -1;
    Parms::PawnIsHostile h{ us, 0u };
    if (!eb.Call(pawn, "IsHostile", "BioPawn", &h)) return -1;
    return h.ReturnValue ? 1 : 0;
}
static const bool s_hostileRegistered = (PortCombat::RegisterHostileTest(&HostileToUs), true);

UObject* ActorTypeOf(APawn* pawn) {
    return (pawn && EngineBridge::Get().IsA(pawn, "BioPawn")) ? Field<UObject*>(pawn, BioPawn_PawnType) : nullptr;
}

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
    Parms::MedigelAdjust a{ -static_cast<int32_t>(amount) };
    return beh && EngineBridge::Get().Call(beh, "AdjustMediGel", "BioPawnBehavior", &a);
}
// v0.19.151 (ME2 QA 001144: Runt's host copy has LeftShift -> PC_Action and SpaceBar -> PC_EnterCommandMenu, the slot-2 copy the
// game's defaults): the keys bound to PC_Action in the Default game mode's bindings, read every 5 s on the game thread (as ME1's
// v0.20.51/59), every one of them counts (the one held now is returned); Space (the game's default) until one is read
uint32_t DefaultUseKey() {
    static uint32_t s_key = 0x20;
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
    if (!HeavyLE2::ReadBindKeys("PC_Action", keys, names)) return held();
    s_atMs = now;
    if (keys.empty()) return held();
    s_keys = keys;
    s_key = keys[0];
    if (names != s_names) {
        s_names = names;
        Log("PortGame (ME2): the game's Use key (PC_Action) is " + names + "; Use = Game follows " + (keys.size() > 1 ? "each of them" : "it"));
    }
    return held();
}

// v0.19.33 (me2-qa 000519): BioPawn.Died alone gave no game over (the world ran on for 1.5 min). The game's own game over is
// SFXGame.SignalEndGame (BioPlayerSquad.Died -> SFXGame.OnPlayerSquadDeath, BioSeqAct_EndGame): the death mode, the
// game-over screen after BioWorldInfo.m_fGameOverPauseTime, its Load / Main menu buttons.
bool EndGameFor(APawn*) {
    EngineBridge& eb = EngineBridge::Get();
    UObject* wi = eb.WorldInfo();
    UObject* game = wi ? Field<UObject*>(wi, WorldInfo_Game) : nullptr;
    if (!game || !eb.IsLiveObject(game) || !eb.IsA(game, "SFXGame")) return false;
    Parms::SignalEndGame p{};
    return eb.Call(game, "SignalEndGame", "SFXGame", &p);
}   // the game's PC default for the action key

int SquadXP() { return -1; }   // ME2 awards experience at the end of a mission, not per kill

int RejoinSquad(APawn* pawn) {
    UObject* squad = PlayerSquad();
    if (!pawn || !squad) return -1;
    Parms::SquadAddMember m{ pawn, 0u, -1 };
    return EngineBridge::Get().Call(squad, "AddMember", "BioBaseSquad", &m) ? m.ReturnValue : -1;
}
void SetSelectable(APawn*, bool) {}   // no Talk prompt seen on ME2's Shepard copy
bool InActionStation(APawn*) { return false; }           // v0.20.35 (ME1 F2): ME2's hub squadmates are possessed
bool LeaveActionStation(APawn*, int) { return false; }

// v0.19.10 (Track 3 item 7): SFXModule_DamageParty in the pawn's Modules (SdkLayout: DamageParty_*).
bool ReadRegen(APawn* pawn, RegenState& out) {
    EngineBridge& eb = EngineBridge::Get();
    if (!pawn || !eb.IsLiveObject(pawn) || !eb.IsA(pawn, "BioPawn")) return false;
    auto& mods = Field<TArray<UObject*>>(pawn, Actor_Modules);
    for (int i = 0; mods.Data && i < mods.Count && i < 32; ++i) {
        UObject* m = mods.Data[i];
        if (!m || !eb.IsLiveObject(m) || !eb.IsA(m, "SFXModule_DamageParty")) continue;
        out.module = m;
        out.rate = Field<float>(m, DamageParty_HealthRegenRate);
        out.regenerates = (Field<uint32_t>(m, DamageParty_Flags138) & DamageParty_bHealthRegenerates) != 0;
        out.timeLastHurt = Field<float>(m, DamageParty_TimeLastHurt);
        return true;
    }
    return false;
}

bool WriteRegen(UObject* module, float rate, bool regenerates) {
    EngineBridge& eb = EngineBridge::Get();
    if (!module || !eb.IsLiveObject(module) || !eb.IsA(module, "SFXModule_DamageParty")) return false;
    Field<float>(module, DamageParty_HealthRegenRate) = rate;
    uint32_t& f = Field<uint32_t>(module, DamageParty_Flags138);
    f = regenerates ? (f | DamageParty_bHealthRegenerates) : (f & ~DamageParty_bHealthRegenerates);
    return true;
}

// v0.19.13 (WORKLIST_0400 Q1): a regen talent heals outside the module above (an effect on the pawn's
// SFXModule_GameEffectManager); held at 0 while the co-op rule steers the squadmate, its own value back after.
// v0.19.17 (WORKLIST_2026-10-27 item 2): the effect is SFXGameEffect_Regeneration or a permanent SFXGameEffect_HealOverTime
// (Grunt's GruntPassive; a temporary one is the krogan rage heal and keeps healing). Each pawn's effects are logged once.
static std::vector<std::pair<UObject*, float>> s_heldRegenEffects;
static std::vector<APawn*> s_listedRegenPawns;
static bool IsRegenEffect(UObject* e) {
    EngineBridge& eb = EngineBridge::Get();
    if (eb.IsA(e, "SFXGameEffect_Regeneration")) return true;
    return eb.IsA(e, "SFXGameEffect_HealOverTime") && Field<uint8_t>(e, GameEffect_DurationType) == GameEffect_DurationPermanent;
}
int HoldEffectRegen(APawn* pawn, bool hold) {
    EngineBridge& eb = EngineBridge::Get();
    int changed = 0;
    if (!hold) {
        for (auto it = s_heldRegenEffects.begin(); it != s_heldRegenEffects.end();) {
            UObject* e = it->first;
            const bool live = e && eb.IsLiveObject(e) && IsRegenEffect(e);
            if (live && Field<AActor*>(e, GameEffect_Owner) != pawn) { ++it; continue; }
            if (live && Field<float>(e, GameEffect_EffectValue) == 0.0f) { Field<float>(e, GameEffect_EffectValue) = it->second; ++changed; }
            it = s_heldRegenEffects.erase(it);
        }
        return changed;
    }
    if (!pawn || !eb.IsLiveObject(pawn)) return 0;
    static uint64_t s_listEpoch = 0;
    if (s_listEpoch != eb.WorldEpoch()) { s_listEpoch = eb.WorldEpoch(); s_listedRegenPawns.clear(); }
    const bool list = std::find(s_listedRegenPawns.begin(), s_listedRegenPawns.end(), pawn) == s_listedRegenPawns.end() && s_listedRegenPawns.size() < 32;
    std::string seen;
    auto& mods = Field<TArray<UObject*>>(pawn, Actor_Modules);
    for (int i = 0; mods.Data && i < mods.Count && i < 32; ++i) {
        UObject* m = mods.Data[i];
        if (!m || !eb.IsLiveObject(m) || !eb.IsA(m, "SFXModule_GameEffectManager")) continue;
        auto& fx = Field<TArray<UObject*>>(m, GameEffectManager_GameEffects);
        for (int k = 0; fx.Data && k < fx.Count && k < 64; ++k) {
            UObject* e = fx.Data[k];
            if (!e || !eb.IsLiveObject(e)) continue;
            if (list) {
                char b[160];
                snprintf(b, sizeof(b), " [%s %s %.2f type %u]", eb.Name(eb.ClassOf(e)), eb.FNameToString(Field<FNameRaw>(e, GameEffect_Category)).c_str(),
                         Field<float>(e, GameEffect_EffectValue), static_cast<unsigned>(Field<uint8_t>(e, GameEffect_DurationType)));
                seen += b;
            }
            if (!IsRegenEffect(e)) continue;
            float& v = Field<float>(e, GameEffect_EffectValue);
            if (v == 0.0f) continue;
            auto it = std::find_if(s_heldRegenEffects.begin(), s_heldRegenEffects.end(), [&](const std::pair<UObject*, float>& h) { return h.first == e; });
            if (it == s_heldRegenEffects.end()) s_heldRegenEffects.emplace_back(e, v);
            else it->second = v;   // the game set it again (talents re-applied): keep its newest value
            v = 0.0f;
            ++changed;
        }
    }
    if (list) {
        s_listedRegenPawns.push_back(pawn);
        Log("PortRegen: " + eb.NameWithNumber(pawn) + "'s game effects:" + (seen.empty() ? std::string(" none") : seen));
    }
    return changed;
}

// ---- Loot (v0.19.12, Track 3 item 1): SFXTreasureUseModule (SdkLayout: TreasureUse_*) ------------------------------
const char* LootClassName() { return "SFXTreasureUseModule"; }

bool ReadLoot(UObject* module, LootInfo& out) {
    EngineBridge& eb = EngineBridge::Get();
    if (!module || !eb.IsLiveObject(module) || !eb.IsA(module, "SFXTreasureUseModule")) return false;
    out.owner = Field<AActor*>(module, SFXModule_Owner);
    out.percent = Field<int32_t>(module, TreasureUse_ResourcePercent);
    out.type = Field<uint8_t>(module, TreasureUse_TreasureType);
    out.targetable = (Field<uint32_t>(module, SelectionModule_Flags) & SelectionModule_bTargetable) != 0;
    return out.owner != nullptr && eb.IsLiveObject(out.owner);
}

const char* LootTypeName(int type) {
    static const char* kNames[] = {"heavy ammo", "medi-gel", "credits", "element zero", "palladium", "iridium", "platinum", "probes"};
    return (type >= 0 && type < 8) ? kNames[type] : "?";
}

bool TakeLoot(UObject* module, APawn* user) {
    EngineBridge& eb = EngineBridge::Get();
    if (!module || !eb.IsLiveObject(module) || !eb.IsA(module, "SFXTreasureUseModule")) return false;
    // v0.19.145 (heavy weapons, item 1): heavy ammo (AMMO_TREASURE, type 0) is the taker's: SFXTreasureUseModule.GiveAmmo fills the
    // local PlayerController's pawn's heavy weapon and thermal clips (E:\ME LE 2 Dump\SFXGame.txt #15703), so the client's own take
    // already filled the squadmate it plays. Our copy is emptied without filling our Shepard too.
    if (Field<uint8_t>(module, TreasureUse_TreasureType) == 0 && NetManager::Get().IsHost()) {
        const bool hidden = HideLoot(module);
        Log("PortGame (ME2): heavy ammo taken by a co-op player: our copy emptied (" + std::string(hidden ? "OK" : "FAILED") +
            "), not given to our Shepard (the taker's game filled its own squadmate)");
        return hidden;
    }
    Parms::TreasureOnUsed p{};
    p.User = user;
    return eb.Call(module, "OnUsed", "SFXTreasureUseModule", &p);
}

bool HideLoot(UObject* module) {
    EngineBridge& eb = EngineBridge::Get();
    if (!module || !eb.IsLiveObject(module) || !eb.IsA(module, "SFXTreasureUseModule")) return false;
    Parms::TreasureSetTargetable p{};
    p.bTargetable = 0;
    if (!eb.Call(module, "SetTargetable", "SFXTreasureUseModule", &p)) return false;
    Field<int32_t>(module, TreasureUse_ResourcePercent) = 0;   // SetTargetable(false) does this too
    return true;
}

// ---- Powers (D3: SFXPowerManager.Powers, PowerName 0xF0, Rank 0x188; ME2 uses a shared cooldown) -----------------
std::vector<PowerInfo> PowersOf(APawn* pawn) {
    std::vector<PowerInfo> out;
    EngineBridge& eb = EngineBridge::Get();
    if (!pawn || !eb.IsA(pawn, "BioPawn")) return out;
    UObject* pm = Field<UObject*>(pawn, BioPawn_PowerManager);
    if (!pm) return out;
    auto& powers = Field<TArray<UObject*>>(pm, PowerManager_Powers);
    for (int i = 0; powers.Data && i < powers.Count && i < 32; ++i) {
        UObject* pw = powers.Data[i];
        if (!pw) continue;
        PowerInfo info;
        info.name = Field<FNameRaw>(pw, Power_PowerName);
        info.label = eb.FNameToString(info.name);
        if (info.label.empty() || info.label == "None") continue;
        info.rank = Field<float>(pw, Power_Rank);
        info.cooldown = Field<float>(pw, Power_TimeUntilNextUse);
        const std::string low = Lower(info.label);
        // Passives and the loyalty power's unlock marker ("LoyaltyRequirement", run 000088) can't be cast.
        info.passive = low.find("passive") != std::string::npos || low.find("requirement") != std::string::npos;
        out.push_back(info);
    }
    return out;
}

static std::string StateOf(UObject* o) {
    EngineBridge& eb = EngineBridge::Get();
    Parms::NameReturn n{};
    return eb.Call(o, "GetStateName", "Object", &n) ? eb.FNameToString(n.ReturnValue) : std::string();
}

// The Disabled state's UsePowerOnTarget (SFXAI_Core.Disabled): a disabled AI casts on Kismet's (here: our) order;
// the class-level version only logs "Trying to force an active AI to use a power".
static UFunction* DisabledUsePower() {
    static UFunction* s_fn = nullptr;
    static double s_triedMs = -1e9;
    EngineBridge& eb = EngineBridge::Get();
    if (s_fn && eb.IsLiveObject(s_fn)) return s_fn;
    s_fn = nullptr;
    if (EngineBridge::NowMs() - s_triedMs < 10000.0) return nullptr;
    s_triedMs = EngineBridge::NowMs();
    TArray<UObject*>* objs = eb.GObjects();
    UClass* fnClass = eb.FindClass("Function");
    for (int i = 0; objs && objs->Data && fnClass && i < objs->Count; ++i) {
        UObject* o = objs->Data[i];
        if (!o || eb.ClassOf(o) != fnClass || strcmp(eb.Name(o), "UsePowerOnTarget") != 0) continue;
        UObject* state = Field<UObject*>(o, Object_Outer);
        UObject* cls = state ? Field<UObject*>(state, Object_Outer) : nullptr;
        if (state && cls && strcmp(eb.Name(state), "Disabled") == 0 && strcmp(eb.Name(cls), "SFXAI_Core") == 0) { s_fn = o; break; }
    }
    Log(std::string("PortGame (ME2): SFXAI_Core.Disabled.UsePowerOnTarget ") + (s_fn ? "found" : "NOT found"));
    return s_fn;
}

bool OrderPower(APawn* caster, const FNameRaw& power, AActor* target, std::string* why) {
    EngineBridge& eb = EngineBridge::Get();
    AController* ai = eb.ControllerOf(caster);
    if (ai && eb.IsA(ai, "SFXAI_Core") && StateOf(ai) == "Disabled") {
        if (UFunction* fn = DisabledUsePower()) {
            Parms::UsePowerOnTarget u{};
            u.nmPowerToUse = power;
            u.oTarget = target;
            u.bIgnoreSuppression = 1;
            if (eb.Call(ai, fn, &u)) { if (why) *why = "Disabled.UsePowerOnTarget"; return true; }
        }
    }
    UObject* pc = eb.PC();
    if (!pc || !eb.IsA(pc, "BioPlayerController")) { if (why) *why = "no BioPlayerController"; return false; }
    Parms::SquadOrderUsePower o{};
    o.nmPower = power;
    o.pPawn = caster;
    o.nQueue = 0;
    o.bShowIndicator = 0;
    o.pDesiredTarget = target;
    const bool called = eb.Call(pc, "SquadOrderUsePower", "BioPlayerController", &o);
    Parms::NoParms n{};
    eb.Call(pc, "ApplyTacticalOrders", "BioPlayerController", &n);   // what the game's UsePower cheat does after the order
    if (why) *why = called ? "SquadOrderUsePower + ApplyTacticalOrders" : "SquadOrderUsePower not found";
    return called;
}

// ---- Fake casts (v0.19.16, Track 3 item 5) ------------------------------------------------------------------------
// The ME2 cast path (RESEARCH_LE2 D1: CanStartPower -> StartPhase -> OnImpact -> BioActivePower.OnCastAt -> OnPowerCast)
// runs on the SFXPower's old BioPower and its BioPowerScript. The game's own cinematic fake cast (the native
// BioSeqAct_FakeUsePowerOn) marks that BioPower with m_bDisableDamageAndEffects; BioPowerScriptDesign's script helpers
// return early on it. PortCastFx also swallows the script's OnImpact / EffectUnapply events in case a native path doesn't.
bool IsMeleePowerLE2(const std::string& power);   // MeleeLE2.cpp
bool MeleeFakeLE2(APawn* copy, const FNameRaw& power, AActor* target, UObject*& scriptOut, UObject*& powerOut, std::string* why);
static UObject* PowerNamed(APawn* pawn, const FNameRaw& name) {
    EngineBridge& eb = EngineBridge::Get();
    UObject* pm = pawn && eb.IsA(pawn, "BioPawn") ? Field<UObject*>(pawn, BioPawn_PowerManager) : nullptr;
    if (!pm) return nullptr;
    auto& powers = Field<TArray<UObject*>>(pm, PowerManager_Powers);
    for (int i = 0; powers.Data && i < powers.Count && i < 32; ++i) {
        UObject* pw = powers.Data[i];
        if (pw && Field<FNameRaw>(pw, Power_PowerName).Index == name.Index && Field<FNameRaw>(pw, Power_PowerName).Number == name.Number) return pw;
    }
    return nullptr;
}

static bool ReadCastLE2(UObject* sfxPower, FNameRaw& name, AActor*& target, FVector& aim) {
    EngineBridge& eb = EngineBridge::Get();
    target = nullptr;
    aim = FVector();
    if (!sfxPower || !eb.IsLiveObject(sfxPower) || !eb.IsA(sfxPower, "SFXPower")) return false;
    name = Field<FNameRaw>(sfxPower, Power_PowerName);
    UObject* old = Field<UObject*>(sfxPower, Power_OldPower);
    UObject* script = old && eb.IsLiveObject(old) ? Field<UObject*>(old, BioPower_Script) : nullptr;
    if (script && eb.IsLiveObject(script)) {
        AActor* t = Field<AActor*>(script, PowerScript_TargetToAimAt);
        if (t && eb.IsLiveObject(t) && !eb.IsPendingKill(t)) target = t;
        aim = Field<FVector>(script, PowerScript_LocationToAimAt);
    }
    return true;
}

// v0.19.42 (me2-qa 000574, WORKLIST_2026-10-31 item 6): the host's Shepard's copy on a client that possesses a squadmate
// has no AI: its Controller field still names our PlayerController (`controller SFXPlayerController_1, state PlayerWalking,
// its pawn SFXPawn_Miranda_0`), so the Disabled state's UsePowerOnTarget had nothing to run on and no cast of the host's
// Shepard ever showed on a client. As ME1 v0.20.14-v0.20.17 do with BioAI_Inactive: the copy gets an SFXAI_None of its own
// (the ME2 dump's do-nothing SFXAI_Core, behaviour AI_None) switched off with our EnableAI bit, which is the Disabled state.
// Controller.Possess unpossesses the pawn's old controller first, which would take our squadmate from our PC, so the stale
// field is cleared before; before our PC takes Shepard back (releaseCopy) the field names our PC again and the controller
// is destroyed (ME1 000530/000538: the other two orders stopped the game).
struct CastAI2 { APawn* copy; AController* ai; };
static std::vector<CastAI2> s_castAIs2;
static AController* CastControllerForLE2(APawn* copy, std::string& how) {
    EngineBridge& eb = EngineBridge::Get();
    for (auto it = s_castAIs2.begin(); it != s_castAIs2.end();) {
        const bool live = eb.IsLiveObject(it->ai) && !eb.IsPendingKill(it->ai);
        if (live && it->copy == copy && eb.ControllerOf(copy) == it->ai) return it->ai;
        if (live && eb.ControllerOf(it->copy) != it->ai) {
            Field<APawn*>(it->ai, Controller_Pawn) = nullptr;
            Parms::BoolReturn d{};
            eb.Call(it->ai, "Destroy", "Actor", &d);
            Log("PortGame (ME2): cast controller " + eb.NameWithNumber(it->ai) + " no longer has its copy: destroyed");
        } else if (live) { ++it; continue; }   // another copy's, still its own
        it = s_castAIs2.erase(it);
    }
    AController* old = eb.ControllerOf(copy);
    if (old && old != eb.PC()) { how = "it has another controller (" + eb.NameWithNumber(eb.ClassOf(old)) + ")"; return nullptr; }
    if (eb.PlayerPawn() == copy) { how = "it is our own pawn"; return nullptr; }
    UClass* cls = eb.FindClass("SFXAI_None");
    if (!cls) { how = "no SFXAI_None class"; return nullptr; }
    const FVector l = eb.Location(copy);
    Parms::ActorSpawn sp{};
    sp.SpawnClass = cls;
    sp.SpawnLocation = { l.X, l.Y, l.Z };
    sp.bNoCollisionFail = 1;
    eb.Call(copy, "Spawn", "Actor", &sp);
    AController* ai = static_cast<AController*>(sp.ReturnValue);
    if (!ai) { how = "Spawn(SFXAI_None) returned None"; return nullptr; }
    if (old) {
        Field<AController*>(copy, Pawn_Controller) = nullptr;   // stale: our PC drives our squadmate
        how = "its stale controller field (our PlayerController) cleared; ";
    }
    if (!eb.PossessWithController(ai, copy) || eb.ControllerOf(copy) != ai) {
        Field<APawn*>(ai, Controller_Pawn) = nullptr;
        Parms::BoolReturn d{};
        eb.Call(ai, "Destroy", "Actor", &d);
        if (old && !eb.ControllerOf(copy)) Field<AController*>(copy, Pawn_Controller) = old;
        how += "Possess by a new SFXAI_None failed";
        return nullptr;
    }
    eb.SetAIEnabled(copy, false);
    s_castAIs2.push_back({ copy, ai });
    how += "given its own SFXAI_None " + eb.NameWithNumber(ai) + " (state " + StateOf(ai) + ")";
    Log("PortGame (ME2): " + eb.NameWithNumber(copy) + " " + how + " (it had " + (old ? eb.NameWithNumber(eb.ClassOf(old)) : std::string("none")) + ")");
    return ai;
}

static void ReleaseCopyLE2(APawn* pawn);
// v0.19.181 (QA 001298: the client's copy of the host's Shepard, which names our PlayerController, showed no cover pose; the host's
// copy of Jack, with its own disabled AI, did): CoverLE2 gives a copy in cover the same own controller as a cast does
AController* GiveCopyOwnControllerLE2(APawn* copy, std::string& how) { return CastControllerForLE2(copy, how); }
} // namespace PortGame
bool PowerWheelRoute::IsCastController(const UObject* controller) {
    if (!controller) return false;
    for (const PortGame::CastAI2& c : PortGame::s_castAIs2) if (c.ai == controller) return true;
    return false;
}
namespace PortGame {
static void ReleaseCopyLE2(APawn* pawn) {
    EngineBridge& eb = EngineBridge::Get();
    for (auto it = s_castAIs2.begin(); it != s_castAIs2.end();) {
        if (it->copy != pawn) { ++it; continue; }
        AController* ai = it->ai;
        if (eb.IsLiveObject(ai) && !eb.IsPendingKill(ai)) {
            const bool held = eb.ControllerOf(pawn) == ai;
            if (held) Field<AController*>(pawn, Pawn_Controller) = reinterpret_cast<AController*>(eb.PC());   // so our PC's Possess lets go of the squadmate first
            Field<APawn*>(ai, Controller_Pawn) = nullptr;
            Parms::BoolReturn d{};
            eb.Call(ai, "Destroy", "Actor", &d);
            Log("PortGame (ME2): before our PlayerController takes " + eb.NameWithNumber(pawn) + " back: cast controller " + eb.NameWithNumber(ai) +
                (held ? " taken off it (its controller field names our PlayerController again)" : " (no longer its controller)") +
                " and destroyed (" + (d.ReturnValue ? "ok" : "Destroy said no") + ")");
        }
        it = s_castAIs2.erase(it);
    }
}

static bool FakeCastLE2(APawn* copy,const FNameRaw& power, AActor* target, bool noFlag, UObject*& scriptOut, UObject*& powerOut, std::string* why) {
    EngineBridge& eb = EngineBridge::Get();
    scriptOut = powerOut = nullptr;
    auto fail = [&](const char* w) { if (why) *why = w; return false; };
    UObject* pw = PowerNamed(copy, power);
    if (!noFlag && IsMeleePowerLE2(eb.FNameToString(power))) {   // v0.21.335; v0.21.338 (E356-1, RUNT2 000356): the host's Shepard's copy too, whose
        // UsePowerOnTarget reported a melee nobody saw. Its Controller field names our PC, for which the melee's script lunges: its own one first
        AController* c = eb.ControllerOf(copy);
        std::string own;
        if ((!c || c == eb.PC()) && !CastControllerForLE2(copy, own)) { if (why) *why = "the copy has no AI and none could be given (" + own + ")"; return false; }
        const bool ok = MeleeFakeLE2(copy, power, target, scriptOut, powerOut, why);
        if (why && !own.empty()) *why += "; controller: " + own;
        return ok;
    }
    if (!pw) return fail("the copy has no such power");
    UObject* old = Field<UObject*>(pw, Power_OldPower);
    UObject* script = old && eb.IsLiveObject(old) ? Field<UObject*>(old, BioPower_Script) : nullptr;
    if (!script || !eb.IsLiveObject(script)) return fail("the power has no BioPower script here");
    AController* ai = eb.ControllerOf(copy);
    std::string given;
    if (!ai || ai == eb.PC()) {   // v0.19.42: the host's Shepard's copy (no AI; the field names our PC)
        if (AController* own = CastControllerForLE2(copy, given)) ai = own;
    }
    if (!ai || !eb.IsA(ai, "SFXAI_Core") || StateOf(ai) != "Disabled") {
        if (why && !given.empty() && (!ai || ai == eb.PC())) { *why = "the copy has no AI and none could be given (" + given + ")"; return false; }
        // v0.19.41 (WORKLIST_2026-10-31 item 6: the host's First Aid on a client's copy of Shepard): say what the copy has
        if (why) {
            if (!ai) *why = "the copy's AI isn't in its Disabled state (it has no controller)";
            else
                *why = "the copy's AI isn't in its Disabled state (controller " + eb.NameWithNumber(ai) + ", class " +
                       eb.NameWithNumber(eb.ClassOf(ai)) + ", state " + StateOf(ai) + (ai == eb.PC() ? ", our PlayerController" : "") +
                       ", its pawn " + (Field<APawn*>(ai, Controller_Pawn) ? eb.NameWithNumber(Field<APawn*>(ai, Controller_Pawn)) : std::string("none")) + ")";
        }
        return false;
    }
    UFunction* fn = DisabledUsePower();
    if (!fn) return fail("SFXAI_Core.Disabled.UsePowerOnTarget not found");
    // The copy's own cooldowns say nothing (its casts are the host's): cleared, or CanStartPower refuses.
    Field<float>(pw, Power_TimeUntilNextUse) = 0.0f;
    Field<float>(old, BioPower_CooldownRemaining) = 0.0f;
    if (UObject* pm = Field<UObject*>(copy, BioPawn_PowerManager)) Field<float>(pm, PowerManager_SharedCooldownRemaining) = 0.0f;
    if (!noFlag) Field<uint32_t>(old, BioPower_Flags) |= BioPower_bDisableDamageAndEffects;
    scriptOut = script;
    powerOut = old;
    Parms::UsePowerOnTarget u{};
    u.nmPowerToUse = power;
    u.oTarget = target;
    u.bIgnoreSuppression = 1;
    if (!eb.Call(ai, fn, &u)) {
        Field<uint32_t>(old, BioPower_Flags) &= ~BioPower_bDisableDamageAndEffects;
        return fail("UsePowerOnTarget call failed");
    }
    if (why) *why = noFlag ? "Disabled.UsePowerOnTarget, flag off" : "Disabled.UsePowerOnTarget, m_bDisableDamageAndEffects";
    return true;
}

static void EndFakeCastLE2(UObject* power) {
    EngineBridge& eb = EngineBridge::Get();
    if (power && eb.IsLiveObject(power) && eb.IsA(power, "BioPower")) Field<uint32_t>(power, BioPower_Flags) &= ~BioPower_bDisableDamageAndEffects;
}

// ---- v0.19.53: the 3 Nov people session (C3, C4, C5) ---------------------------------------------------------------
// ME2 powers that act on their caster (or its squad) and are never aimed at an enemy. Ammo, drones and medi-gel are never
// replayed at all (PortCastFx's Denied).
static bool IsSelfBuffLE2(const std::string& power) {
    std::string l = power;
    for (char& ch : l) ch = static_cast<char>(tolower(static_cast<unsigned char>(ch)));
    for (const char* b : { "powerarmor", "techarmor", "barrier", "fortification", "shieldboost", "adrenaline", "cloak", "firstaid", "unity" })
        if (l.find(b) != std::string::npos) return true;
    return false;
}

// C5 (Tech Armor never showed on the client: its fake's one impact was swallowed): as ME1's v0.20.12, a fake's OnImpact with
// the copy as both caster and impacted actor is a buff's and is let through, so its shell shows here. The host keeps the
// copy's health and shields.
static bool ImpactActorsLE2(const void* parms, AActor*& caster, AActor*& impacted) {
    if (!parms) return false;
    const auto* p = static_cast<const Parms::OnImpact*>(parms);
    EngineBridge& eb = EngineBridge::Get();
    caster = static_cast<AActor*>(p->oCaster);
    impacted = static_cast<AActor*>(p->oImpacted);
    if (caster && !eb.IsLiveObject(caster)) caster = nullptr;
    if (impacted && !eb.IsLiveObject(impacted)) impacted = nullptr;
    return true;
}

// C4 (the host's Throw and Warp were sent with no target, 21:49:17/22: the host's Shepard aims by the crosshair, so his
// power script names none, and their fakes did nothing): a fake that isn't a buff is aimed at the living pawn hostile to the
// copy nearest it (within 4000 units), as ME1's v0.20.20.
static AActor* AimTargetlessLE2(APawn* copy, const FNameRaw& powerName) {
    EngineBridge& eb = EngineBridge::Get();
    if (!copy || IsSelfBuffLE2(eb.FNameToString(powerName)) || IsMeleePowerLE2(eb.FNameToString(powerName))) return nullptr;   // a swing at nobody stays so
    APawn* best = nullptr;
    float bestD2 = 4000.0f * 4000.0f;
    const FVector c = eb.Location(copy);
    for (APawn* e : eb.CollectPawns()) {
        if (!e || e == copy || !eb.IsLiveObject(e) || eb.IsPendingKill(e) || !eb.IsA(e, "BioPawn") || eb.GetHealth(e) <= 0.0f) continue;
        const FVector d = eb.Location(e) - c;
        const float d2 = d.SizeSquared();
        if (d2 >= bestD2) continue;
        Parms::PawnIsHostile h{ e, 0u };
        if (!eb.Call(copy, "IsHostile", "BioPawn", &h) || !h.ReturnValue) continue;
        bestD2 = d2;
        best = e;
    }
    return best;
}

// C3 (a client saw none of its own squadmate's casts: it cancels its own order and the host sends the cast to everyone else):
// the look of the cast on our own pawn. ApplyTacticalOrders casts a player's order through BioPlayerInput.ActivatePower on the
// controller's pawn (SFXGame.txt BioPlayerController.ApplyTacticalOrders), which is our squadmate while we play it. The power
// gets the game's fake-cast flag first, and PortCastFx swallows its script's impacts, as for other players' fakes.
// v0.19.54: what became of our own look's cast (sampled 0.1-1.5 s after it started; QA 000648 saw nothing play).
struct OwnCastCheck { UObject* beh = nullptr; UObject* power = nullptr; double startMs = 0; int stage = 5; std::string name, pawn; };
static OwnCastCheck s_ownCheck;

static bool OwnCastLE2(APawn* me, const FNameRaw& power, AActor* target, UObject*& scriptOut, UObject*& powerOut, std::string* why) {
    EngineBridge& eb = EngineBridge::Get();
    scriptOut = powerOut = nullptr;
    auto fail = [&](const std::string& w) { if (why) *why = w; return false; };
    UObject* pc = eb.PC();
    if (!me || !pc || eb.ControllerOf(me) != reinterpret_cast<AController*>(pc)) return fail("our PlayerController doesn't drive it");
    UObject* pw = PowerNamed(me, power);
    if (!pw) return fail("our squadmate has no such power here");
    UObject* old = Field<UObject*>(pw, Power_OldPower);
    UObject* script = old && eb.IsLiveObject(old) ? Field<UObject*>(old, BioPower_Script) : nullptr;
    if (!script || !eb.IsLiveObject(script)) return fail("the power has no BioPower script here");
    UObject* input = Field<UObject*>(pc, PlayerController_PlayerInput);
    if (!input || !eb.IsLiveObject(input) || !eb.IsA(input, "BioPlayerInput")) return fail("our PlayerController has no BioPlayerInput");
    if (IsSelfBuffLE2(eb.FNameToString(power))) target = nullptr;
    if (target && (!eb.IsLiveObject(target) || eb.IsPendingKill(target))) target = nullptr;
    Field<float>(pw, Power_TimeUntilNextUse) = 0.0f;   // the host keeps the real cooldown; ours would refuse the look
    Field<float>(old, BioPower_CooldownRemaining) = 0.0f;
    if (UObject* pm = Field<UObject*>(me, BioPawn_PowerManager)) Field<float>(pm, PowerManager_SharedCooldownRemaining) = 0.0f;
    Field<uint32_t>(old, BioPower_Flags) |= BioPower_bDisableDamageAndEffects;
    Parms::GetPlayerViewPoint vp{};
    eb.Call(pc, "GetPlayerViewPoint", "Controller", &vp);
    PowerWheelRoute::NoteOwnLook();
    // v0.19.54 (QA 000648): ActivatePower said yes for Miranda's Warp and Overload, but nothing played and no impact came. The AI's
    // own path (SFXAI_Core.UsingPower.StartPower), which animates squadmates, goes first; ActivatePower stays as the fallback.
    std::string how, aiWhy;
    UObject* beh = Field<UObject*>(me, BioPawn_Behavior);
    if (beh && eb.IsLiveObject(beh)) {
        Parms::SetCurrentPower sc{};
        sc.nmPower = power;
        UClass* activeCls = eb.FindClass("BioActivePower");
        if (!eb.Call(beh, "SetCurrentPower", "BioEpicPawnBehavior", &sc) || !sc.ReturnValue) aiWhy = "SetCurrentPower said no";
        else if (!activeCls) aiWhy = "no BioActivePower class";
        else {
            Parms::AcquireActive aa{};
            aa.clsActive = activeCls;
            UObject* active = (eb.Call(beh, "AcquireActive", "BioActorBehavior", &aa) && aa.ReturnValue) ? static_cast<UObject*>(aa.ReturnValue) : nullptr;
            if (!active) aiWhy = "AcquireActive gave none";
            else {
                Parms::ActiveTargetActor ta{ target };
                eb.Call(active, "SetTargetActor", "BioActivePower", &ta);
                Parms::ActiveTargetLocation tl{};
                if (target) { const FVector l = eb.Location(target); tl.vLocation = { l.X, l.Y, l.Z }; }
                eb.Call(active, "SetTargetLocation", "BioActivePower", &tl);
                Parms::UpdatePowerOrder uo{ 1u, 0u };
                eb.Call(active, "UpdatePowerOrder", "BioActivePower", &uo);
                Parms::StartActiveFromScript st{};
                if (eb.Call(active, "StartActiveFromScript", "BioActive", &st) && st.ReturnValue) how = "the AI's cast path (StartActiveFromScript)";
                else {
                    aiWhy = "StartActiveFromScript said no";
                    if (Field<UObject*>(beh, ActorBehavior_CurrentModalActive) == active) Field<UObject*>(beh, ActorBehavior_CurrentModalActive) = nullptr;
                }
            }
        }
    } else aiWhy = "no BioPawnBehavior";
    if (how.empty()) {
        Parms::ActivatePower a{};
        a.nmPower = power;
        a.oTarget = target;
        if (target) { const FVector l = eb.Location(target); a.vTargetLocation = { l.X, l.Y, l.Z }; }
        a.vOriginalCameraLocation = vp.out_Location;
        a.rOriginalCameraRotation = vp.out_Rotation;
        const bool called = eb.Call(input, "ActivatePower", "BioPlayerInput", &a);
        if (!called || !a.ReturnValue) {
            Field<uint32_t>(old, BioPower_Flags) &= ~BioPower_bDisableDamageAndEffects;
            return fail(aiWhy + "; " + (called ? "BioPlayerInput.ActivatePower said no" : "BioPlayerInput.ActivatePower call failed"));
        }
        how = "BioPlayerInput.ActivatePower (" + aiWhy + ")";
    }
    s_ownCheck = OwnCastCheck{ beh, old, EngineBridge::NowMs(), 0, eb.FNameToString(power), eb.NameWithNumber(me) };
    scriptOut = script;
    powerOut = old;
    if (why) *why = how + ", m_bDisableDamageAndEffects";
    return true;
}

static CastSupport MakeCastSupportLE2() {
    CastSupport cs{ &ReadCastLE2, &FakeCastLE2, &EndFakeCastLE2 };
    cs.releaseCopy = &ReleaseCopyLE2;   // v0.19.42
    cs.impactActors = &ImpactActorsLE2;     // v0.19.53 (C5)
    cs.aimTargetless = &AimTargetlessLE2;   // v0.19.53 (C4)
    cs.ownCast = &OwnCastLE2;               // v0.19.53 (C3)
    cs.petClass = "SFXPawn_EngineerCombatDrone";   // v0.19.117 (O6, 000926): a fake's drone is switched off here
    return cs;
}
static const CastSupport kCastSupportLE2 = MakeCastSupportLE2();
static const bool s_castRegistered = (RegisterCastSupport(&kCastSupportLE2), true);

// ---- Conversations (E1-E3: m_oCurrentConversation 0xA4C, QueueReply works) -----------------------------------------
static bool FillConversation(UObject* conv, ConvState& out);
bool ReadConversation(ConvState& out) {
    out = ConvState{};
    EngineBridge& eb = EngineBridge::Get();
    UObject* wi = eb.WorldInfo();
    UObject* conv = (wi && eb.IsA(wi, "BioWorldInfo")) ? Field<UObject*>(wi, BioWorldInfo_CurrentConversation) : nullptr;
    return FillConversation(conv, out);
}
// v0.21.37 (me2-qa 001945): a given conversation object (one pushed out of the world's current slot); PortTalk's DisplacedCopyTick
static bool ReadConversationObjLE2(UObject* conv, ConvState& out) {
    out = ConvState{};
    return conv && EngineBridge::Get().IsA(conv, "BioConversation") && FillConversation(conv, out);
}
static const bool s_readConvObjRegistered = (RegisterReadConversationObj(&ReadConversationObjLE2), true);
static bool FillConversation(UObject* conv, ConvState& out) {
    EngineBridge& eb = EngineBridge::Get();
    if (!conv || !eb.IsLiveObject(conv)) return false;
    out.active = true;
    out.conv = conv;
    out.resRef = Field<int32_t>(conv, Conversation_ResRefID);
    out.entry = Field<int32_t>(conv, Conversation_CurrentEntry);
    out.selected = Field<int32_t>(conv, Conversation_SelectedReply);
    out.owner = Field<UObject*>(conv, Conversation_Owner);
    out.speaker = Field<UObject*>(conv, Conversation_Speaker);
    out.listener = Field<UObject*>(conv, Conversation_Listener);
    out.reply = Field<int32_t>(conv, Conversation_CurrentReply);
    out.ended = (Field<uint32_t>(conv, Conversation_Flags38C) & Conversation_bConversationEnded) != 0;
    out.ambient = (Field<uint32_t>(conv, Conversation_Flags38C) & Conversation_bAmbient) != 0;   // v0.21.40
    auto& idx = Field<TArray<int32_t>>(conv, Conversation_ReplyIndices);
    for (int i = 0; idx.Data && i < idx.Count && i < 12; ++i) out.replies.push_back(idx.Data[i]);
    return true;
}

int ConversationOpAmbient(UObject* op) {
    EngineBridge& eb = EngineBridge::Get();
    if (!op || !eb.IsA(op, "BioSeqAct_StartConversation")) return -1;
    UObject* conv = Field<UObject*>(op, StartConversation_Conv);
    if (!conv || !eb.IsLiveObject(conv) || !eb.IsA(conv, "BioConversation")) return -1;
    return (Field<uint32_t>(conv, Conversation_Flags38C) & Conversation_bAmbient) ? 1 : 0;
}

UObject* SelectionTarget() {
    EngineBridge& eb = EngineBridge::Get();
    UObject* pc = eb.PC();
    UObject* sel = (pc && eb.IsA(pc, "BioPlayerController")) ? Field<UObject*>(pc, BioPC_PlayerSelection) : nullptr;
    return (sel && eb.IsLiveObject(sel)) ? Field<UObject*>(sel, PlayerSelection_CurrentTarget) : nullptr;
}

bool ChooseReply(UObject* conv, int32_t index) {
    EngineBridge& eb = EngineBridge::Get();
    if (!conv || !eb.IsLiveObject(conv)) return false;
    // v0.19.77 (000740: the probe's QueueReply on an NPC line, replies [-1], crashed ME2 at +0xa222e4): for every caller (host picks,
    // votes, the catch-up's one continuation) the wheel position must hold a reply index >= 0
    const auto& idx = Field<TArray<int32_t>>(conv, Conversation_ReplyIndices);
    if (index < 0 || !idx.Data || index >= idx.Count || idx.Data[index] < 0) {
        static int s_logs = 0;
        if (s_logs++ < 10) Log("PortGame (ME2): no reply queued at wheel position " + std::to_string(index) + ": no open wheel there");
        return false;
    }
    Parms::ConvReply r{ index, 0 };
    return eb.Call(conv, "QueueReply", "BioConversation", &r) && r.ReturnValue != 0;
}

// m_tInterruptInfo (0x2A0): FBioInterruptReplyInfo { reply index, window start, window left, bEnabled 1 | bActivated 2 at
// +0x0C, eInterruptType +0x10 } (RESEARCH_LE2 E4).
bool ReadInterrupt(UObject* conv, bool& enabled, bool& activated, int& type) {
    if (!conv) return false;
    const uint8_t* ii = reinterpret_cast<const uint8_t*>(conv) + Conversation_InterruptInfo;
    const uint32_t f = *reinterpret_cast<const uint32_t*>(ii + 0x0C);
    enabled = (f & 1u) != 0;
    activated = (f & 2u) != 0;
    type = ii[0x10];
    return true;
}

bool TakeInterrupt(UObject* conv) {
    Parms::BoolReturn r{ 0 };
    return conv && EngineBridge::Get().Call(conv, "SelectInterruption", "BioConversation", &r) && r.ReturnValue != 0;
}

// LE2 EGameModes (F3): 0 Default, 1 PowerWheel, 2 WeaponWheel, 3 Command, 4 Vehicle, 5 Conversation, 6 Cinematic, 7 GUI,
// 8 Movie, 9 Galaxy, 10 Orbital, 11 Photo, 12 Cheat.
bool IsConversationMode(int mode) { return mode == 5; }
bool IsCinematicMode(int mode) { return mode == 6 || mode == 8; }
bool IsGalaxyMode(int mode) { return mode == 9; }
bool IsMenuMode(int mode) { return mode == 1 || mode == 2 || mode == 3 || mode == 7 || mode == 9 || mode == 10 || mode == 11 || mode == 12; }
UObject* GameModeObject(int mode) {
    EngineBridge& eb = EngineBridge::Get();
    UObject* pc = eb.PC();
    UObject* mgr = (pc && eb.IsA(pc, "BioPlayerController")) ? Field<UObject*>(pc, BioPC_GameModeManager2) : nullptr;
    if (!mgr || mode < 0) return nullptr;
    auto& modes = Field<TArray<UObject*>>(mgr, GameModeManager_GameModes);
    return (modes.Data && mode < modes.Count && mode < 32) ? modes.Data[mode] : nullptr;
}
const char* SpecialSectionName(int mode) { return mode == 4 ? "the Hammerhead" : nullptr; }
const char* ModeName(int m) {
    static const char* k[] = { "Default", "PowerWheel", "WeaponWheel", "Command", "Vehicle", "Conversation", "Cinematic",
                               "GUI", "Movie", "Galaxy", "Orbital", "Photo", "Cheat" };
    return (m >= 0 && m < 13) ? k[m] : "?";
}

// ---- The galaxy map (v0.19.147; the user 11 Nov ~16:25: the clients' box says where the host is) ----------------------------
// SFXGameModeGalaxy (mode 9) and SFXGameModeOrbital (mode 10, the planet scan) hold the BioCameraBehaviorGalaxy whose m_nCurrentState
// is 1 galaxy, 2 cluster, 3 system, 4 planet, 5 planet scan (SDK LE2; SFXGame.txt #24938 and the GUI handler's state checks), and its
// current galaxy / cluster / system / planet objects, whose DisplayName string refs read through SFXGame.GetSimpleString.
std::string GalaxyObjectName(UObject* obj);   // v0.19.151: for Stage1Probe
// v0.19.152: a string ref through SFXGame.GetSimpleString, cached ("" when none)
std::string GalaxyStringRef(int32_t ref) {
    EngineBridge& eb = EngineBridge::Get();
    static std::unordered_map<int32_t, std::string> s_names;   // the engine's string is not freed; the cache bounds it
    if (ref <= 0) return {};
    auto it = s_names.find(ref);
    if (it != s_names.end()) return it->second;
    UObject* game = eb.WorldInfo() ? Field<UObject*>(eb.WorldInfo(), WorldInfo_Game) : nullptr;
    if (!game || !eb.IsA(game, "SFXGame")) return {};   // no game yet: asked again later
    std::string name;
    Parms::GetSimpleString p{ ref, 0, { nullptr, 0, 0 } };
    if (eb.Call(game, "GetSimpleString", "SFXGame", &p)) name = EngineBridge::FStringToUtf8(p.ReturnValue);
    if (s_names.size() > 512) s_names.clear();
    s_names[ref] = name;
    return name;
}

static std::string GalaxyNameOf(UObject* obj) {
    EngineBridge& eb = EngineBridge::Get();
    if (!obj || !eb.IsLiveObject(obj) || !eb.IsA(obj, "SFXGalaxyMapObject")) return {};
    const std::string name = GalaxyStringRef(Field<int32_t>(obj, GalaxyMapObject_DisplayName));
    return name.empty() ? std::string(eb.Name(obj)) : name;   // no string: the object's own name (e.g. a cluster's)
}

std::string GalaxyObjectName(UObject* obj) { return GalaxyNameOf(obj); }

static bool GalaxyWhereLE2(GalaxyWhere& out) {
    EngineBridge& eb = EngineBridge::Get();
    out = {};
    const int mode = eb.CurrentGameMode();
    if (mode != 9 && mode != 10) return false;
    // v0.19.148 (ME2 QA 001118): the scan mode's own GalaxyCam is an empty one (state 0, no objects); the galaxy mode's (9) keeps
    // the planet being scanned, so the names always come from mode 9's camera
    UObject* gm = GameModeObject(9);
    UObject* cam = (gm && eb.IsA(gm, "SFXGameModeGalaxy")) ? Field<UObject*>(gm, GameModeGalaxy_GalaxyCam) : nullptr;
    static std::string s_lastCluster, s_lastSystem, s_lastPlanet;   // the names last seen before a scan, if mode 9's camera has none then
    if (!cam || !eb.IsLiveObject(cam) || !eb.IsA(cam, "BioCameraBehaviorGalaxy")) {
        out.state = kGalaxyOn;
        if (mode == 10 && !s_lastPlanet.empty()) { out.state = kGalaxyScanning; out.cluster = s_lastCluster; out.system = s_lastSystem; out.planet = s_lastPlanet; }
        return true;
    }
    const int st = Field<int32_t>(cam, GalaxyCam_CurrentState);
    UObject* galaxy = Field<UObject*>(cam, GalaxyCam_GalaxyMap);
    UObject* cluster = Field<UObject*>(cam, GalaxyCam_CurrentCluster);
    UObject* system = Field<UObject*>(cam, GalaxyCam_CurrentSystem);
    UObject* planet = Field<UObject*>(cam, GalaxyCam_CurrentPlanet);
    const bool scan = mode == 10 || st == 5;
    out.cluster = (st <= 1 && !scan) ? GalaxyNameOf(galaxy) : GalaxyNameOf(cluster);
    if (out.cluster.empty()) out.cluster = GalaxyNameOf(galaxy);
    if (st >= 3 || scan) out.system = GalaxyNameOf(system);
    if (st >= 4 || scan) out.planet = GalaxyNameOf(planet);
    out.state = scan ? kGalaxyScanning : st == 4 ? kGalaxyOrbiting : (st >= 1 && st <= 3) ? kGalaxyFlying : kGalaxyOn;
    if (scan && out.planet.empty() && !s_lastPlanet.empty()) { out.cluster = s_lastCluster; out.system = s_lastSystem; out.planet = s_lastPlanet; }
    if (!scan && st == 4 && !out.planet.empty()) { s_lastCluster = out.cluster; s_lastSystem = out.system; s_lastPlanet = out.planet; }
    if (!scan && st <= 3) s_lastPlanet.clear();
    static int s_lastSt = -1, s_lastMode = -1;
    static int s_logs = 0;
    if ((st != s_lastSt || mode != s_lastMode) && s_logs < 60) {
        ++s_logs;
        auto nm = [&eb](UObject* o) { return o && eb.IsLiveObject(o) ? eb.NameWithNumber(o) : std::string("none"); };
        Log("PortGame (ME2): galaxy map mode " + std::to_string(mode) + ", camera state " + std::to_string(st) + ": galaxy " + nm(galaxy) +
            ", cluster " + nm(cluster) + ", system " + nm(system) + ", planet " + nm(planet) +
            " -> '" + out.cluster + "' / '" + out.system + "' / '" + out.planet + "'");
    }
    s_lastSt = st; s_lastMode = mode;
    return true;
}
static const GalaxySupport kGalaxySupportLE2{ &GalaxyWhereLE2, &GalaxyLE2::OnInput };   // v0.19.157: the input hook
static const bool s_galaxyRegistered = (RegisterGalaxySupport(&kGalaxySupportLE2), true);

// ---- Pausing (F1/F2: bPlayersOnly and the focus-loss pause; clearing both every tick keeps the screens working) -------
std::string ClearPause() {
    EngineBridge& eb = EngineBridge::Get();
    UObject* wi = eb.WorldInfo();
    if (!wi) return {};
    FocusSound::Tick();   // v0.21.268
    std::string what;
    uint32_t& f = Field<uint32_t>(wi, WorldInfo_Flags7D8);
    if (f & (WorldInfo_bPlayersOnly | WorldInfo_bPlayersOnlyPending)) { f &= ~(WorldInfo_bPlayersOnly | WorldInfo_bPlayersOnlyPending); what = "bPlayersOnly"; }
    if (eb.IsA(wi, "BioWorldInfo")) {
        uint32_t& g = Field<uint32_t>(wi, BioWorldInfo_FlagsB0C);
        if (g & BioWorldInfo_bPausedByFocusLoss) { g &= ~BioWorldInfo_bPausedByFocusLoss; what += what.empty() ? "focus loss" : " + focus loss"; }
    }
    return what;
}

// ---- Doors (G3: SFXDoor.m_CurrentDoorState 0x3CC, SetDoorState(ToState, User, bInstant)) ------------------------------
std::vector<DoorInfo> Doors() {
    std::vector<DoorInfo> out;
    EngineBridge& eb = EngineBridge::Get();
    UClass* cls = eb.FindClass("SFXDoor");
    TArray<UObject*>* objs = eb.GObjects();
    if (!cls || !objs || !objs->Data) return out;
    ClassScan doors(cls);   // v0.21.253
    for (int i = 0; i < objs->Count; ++i) {
        UObject* o = objs->Data[i];
        if (!o || !doors.Is(o) || eb.IsPendingKill(o)) continue;
        if (strncmp(eb.Name(o), "Default__", 9) == 0) continue;
        if (Field<UObject*>(o, Actor_WorldInfo) != eb.WorldInfo()) continue;
        out.push_back({ static_cast<AActor*>(o), Field<uint8_t>(o, Door_CurrentDoorState) });
    }
    return out;
}

bool SetDoorState(AActor* door, uint8_t state) {
    EngineBridge& eb = EngineBridge::Get();
    if (!door || !eb.IsA(door, "SFXDoor")) return false;
    Parms::SetDoorState s{};
    s.ToState = state;
    s.User = nullptr;
    s.bInstantTransition = 0;
    return eb.Call(door, "SetDoorState", "SFXDoor", &s);
}

// v0.21.126 (the 15 Dec people session, ME2 #4): SFXDoor.OnUse(User) is what a press runs (SFXGame.txt #23786: the module's OnUsed
// delegate): TriggerInteraction(User) fires the door's SFXSeqEvt_SFXDoorInteraction outputs (UsedWhenUnlocked on a closed door: the
// Double Cross talk in BioD_PrsCvA_104bLastCheckIn), then SetDoorState(1, User) when m_bOpenWhenInteractedWhileUnlocked
static bool PressDoorLE2(AActor* door, AActor* user) {
    EngineBridge& eb = EngineBridge::Get();
    if (!door || !user || !eb.IsA(door, "SFXDoor") || !eb.IsLiveObject(user)) return false;
    Parms::DoorOnUse p{};
    p.User = user;
    if (!eb.Call(door, "OnUse", "SFXDoor", &p)) return false;
    return Field<uint8_t>(door, Door_CurrentDoorState) == 1;   // 1 Open (set at once, or pending while it moves: then SetDoorState pends too)
}
static const bool s_doorPressRegistered = (PortGame::RegisterDoorPress(&PressDoorLE2), true);

// v0.19.71 (user decision 5 Nov ~10:20: every game its own squad menu; ME2's variation: outfits are the squad screen's
// appearances). The ME2 dump (SFXGame.txt BioSFHandler_PartySelection): each squadmate's outfit is the plot int named by its
// lstMemberInfo AppearanceLabel ("AppearanceVixen", ...; SetCharacterAppearance sets it with SetIntByName, as the cheat
// manager's SetHenchmanAppearance does). 0 is the default; each lstAppearances entry with the squadmate's tag adds one
// (AddAppearance 1 = the loyalty outfit), offered once its PlotFlag bool is set (PlotFlag < 0: always). The lists are config,
// so the class default object holds them with any appearance pack's entries. The pawn shows a new outfit from its next spawn
// (each outfit is its own BioH_<name>_0N package); the host's plot int reaches every client through PortPlot.
static UObject* PartySelectDefaults() {
    EngineBridge& eb = EngineBridge::Get();
    static UObject* s_def = nullptr;
    if (s_def && eb.IsLiveObject(s_def)) return s_def;
    UClass* cls = eb.FindClass("BioSFHandler_PartySelection");
    s_def = cls ? eb.FindDefaultObject(cls) : nullptr;
    return s_def;
}

static bool OutfitLabelOf(APawn* pawn, FNameRaw& label, FNameRaw& tag) {
    EngineBridge& eb = EngineBridge::Get();
    UObject* def = PartySelectDefaults();
    if (!def || !pawn) return false;
    tag = eb.TagOf(pawn);
    auto& members = Field<TArrayRaw>(def, PartySelect_lstMemberInfo);
    const uint8_t* data = static_cast<const uint8_t*>(members.Data);
    for (int i = 0; data && i < members.Count && i < 32; ++i) {
        const uint8_t* m = data + static_cast<size_t>(i) * PartyMember_Stride;
        const FNameRaw t = *reinterpret_cast<const FNameRaw*>(m + PartyMember_Tag);
        if (t.Index != tag.Index || t.Number != tag.Number) continue;
        label = *reinterpret_cast<const FNameRaw*>(m + PartyMember_AppearanceLabel);
        return label.Index != 0;
    }
    return false;
}

static bool OutfitRowsLE2(APawn* pawn, std::vector<OutfitRow>& rows, int& current) {
    EngineBridge& eb = EngineBridge::Get();
    rows.clear();
    current = -1;
    FNameRaw label{}, tag{};
    UObject* table = PlotTable();
    if (!table || !OutfitLabelOf(pawn, label, tag)) return false;
    Parms::PlotGetIntByName g{ label, 0 };
    if (eb.Call(table, "GetIntByName", "BioGlobalVariableTable", &g)) current = g.ReturnValue;
    rows.push_back({ 0, "Default outfit", true });
    auto& adds = Field<TArrayRaw>(PartySelectDefaults(), PartySelect_lstAppearances);
    const uint8_t* data = static_cast<const uint8_t*>(adds.Data);
    for (int i = 0; data && i < adds.Count && i < 64; ++i) {
        const uint8_t* a = data + static_cast<size_t>(i) * AddAppearance_Stride;
        const FNameRaw t = *reinterpret_cast<const FNameRaw*>(a + AddAppearance_Tag);
        if (t.Index != tag.Index || t.Number != tag.Number) continue;
        const int id = *reinterpret_cast<const int32_t*>(a + AddAppearance_Value);
        const int flag = *reinterpret_cast<const int32_t*>(a + AddAppearance_PlotFlag);
        bool seen = false;
        for (const OutfitRow& r : rows) seen = seen || r.id == id;
        if (seen || id <= 0 || id > 31) continue;
        bool unlocked = flag < 0;
        if (!unlocked) {
            Parms::PlotGetBool b{ flag, 0 };
            unlocked = eb.Call(table, "GetBool", "BioGlobalVariableTable", &b) && b.ReturnValue != 0;
        }
        rows.push_back({ id, id == 1 ? std::string("Loyalty outfit") : "Alternate outfit " + std::to_string(id - 1), unlocked });
    }
    return true;
}

static std::string SetOutfitLE2(APawn* pawn, int id) {
    EngineBridge& eb = EngineBridge::Get();
    std::vector<OutfitRow> rows;
    int current = -1;
    if (!OutfitRowsLE2(pawn, rows, current)) return "this squadmate has no outfits in the squad screen's list";
    const OutfitRow* row = nullptr;
    for (const OutfitRow& r : rows) if (r.id == id) row = &r;
    if (!row) return "no outfit " + std::to_string(id) + " for this squadmate";
    if (!row->unlocked) return row->label + " isn't unlocked yet";
    if (current == id) return "";
    FNameRaw label{}, tag{};
    OutfitLabelOf(pawn, label, tag);
    Parms::PlotSetIntByName s{ label, id };
    if (!eb.Call(PlotTable(), "SetIntByName", "BioGlobalVariableTable", &s)) return "SetIntByName failed";
    Parms::PlotGetIntByName g{ label, -1 };
    eb.Call(PlotTable(), "GetIntByName", "BioGlobalVariableTable", &g);
    Log("PortGame (ME2): outfit of " + eb.NameWithNumber(pawn) + ": " + eb.FNameToString(label) + " " + std::to_string(current) + " -> " +
        std::to_string(g.ReturnValue) + " (" + row->label + "; shows from its next spawn)");
    return g.ReturnValue == id ? "" : "the value read back " + std::to_string(g.ReturnValue);
}

// v0.19.72 (the squad menu's Gear, ME2's variation of ME3's loadouts; ME2 dump SFXGame.txt): a squadmate's loadout is
// SFXEngine.HenchmanRecords[i].LoadoutWeapons[group] (class path names; the squad screen's SFXSeqAct_ChooseLoadoutBase.
// ApplyHenchmanLoadout writes it), and the weapons it may take are SFXPlayerSquadLoadoutData's config lists per group, checked by
// the static CanHenchmanUseWeaponClass2(tag, class name) (its class, the weapon's unlock plot int, its special weapons). A change
// writes the record and calls BioPawn.CreateWeapon(FindWeaponClass(name), equip), whose ReplaceWeapon swaps the group's weapon.
static UObject* LoadoutDefaults() {
    EngineBridge& eb = EngineBridge::Get();
    static UObject* s_def = nullptr;
    if (s_def && eb.IsLiveObject(s_def)) return s_def;
    UClass* cls = eb.FindClass("SFXPlayerSquadLoadoutData");
    s_def = cls ? eb.FindDefaultObject(cls) : nullptr;
    return s_def;
}

// the squadmate's HenchmanRecords entry in the live SFXEngine (by its tag), nullptr if none; v0.21.16: or in another object's
// record array (the current save game's, SaveGame_HenchmanRecords)
static uint8_t* HenchRecordIn(UObject* owner, size_t offset, APawn* pawn);
static uint8_t* HenchRecordOf(APawn* pawn) { return HenchRecordIn(EngineBridge::Get().SfxEngine(), SFXEngine_HenchmanRecords, pawn); }
static uint8_t* HenchRecordIn(UObject* owner, size_t offset, APawn* pawn) {
    EngineBridge& eb = EngineBridge::Get();
    if (!owner || !pawn) return nullptr;
    const FNameRaw tag = eb.TagOf(pawn);
    auto& recs = Field<TArrayRaw>(owner, offset);
    uint8_t* data = static_cast<uint8_t*>(recs.Data);
    for (int i = 0; data && i < recs.Count && i < 32; ++i) {
        uint8_t* r = data + static_cast<size_t>(i) * HenchRecord_Stride;
        const FNameRaw t = *reinterpret_cast<const FNameRaw*>(r + HenchRecord_Tag);
        if (t.Index == tag.Index && t.Number == tag.Number) return r;
    }
    return nullptr;
}

// v0.21.20: the powers this record ranks above the pawn ("Pull 1 -> 3, ..."), "" when none (a pawn behind its record is the level
// file's; see HubPawnTakesRecord)
// v0.21.21 (ME2 QA 001523: after the Heavy Pull buy the pawn looked "behind" on Pull 0 -> 3, and the apply put Pull 3 back with the
// record's points): an evolved power has its own PowerName (EvolvedPull_Heavy). Its base's name is the first different PowerName up
// its class's parents' defaults (Pull_Heavy_Hench -> Pull_Heavy -> Pull). Cached by class name; {Index -1} when it has none.
static FNameRaw EvolvedBaseName(UObject* pw) {
    static std::unordered_map<std::string, FNameRaw> s_base;
    EngineBridge& eb = EngineBridge::Get();
    UClass* cls = eb.ClassOf(pw);
    FNameRaw none{}; none.Index = -1;
    if (!cls) return none;
    const std::string key = eb.Name(cls);
    auto it = s_base.find(key);
    if (it != s_base.end()) return it->second;
    const FNameRaw own = Field<FNameRaw>(pw, Power_PowerName);
    FNameRaw base = none;
    for (UClass* c = Field<UClass*>(cls, Field_SuperField); c && eb.IsLiveObject(c); c = Field<UClass*>(c, Field_SuperField)) {
        if (strcmp(eb.Name(c), "SFXPower") == 0) break;
        UObject* def = eb.FindDefaultObject(c);
        if (!def || !eb.IsA(def, "SFXPower")) break;
        const FNameRaw n = Field<FNameRaw>(def, Power_PowerName);
        if (n.Index != own.Index || n.Number != own.Number) { base = n; break; }
    }
    if (s_base.size() > 128) s_base.clear();
    s_base[key] = base;
    return base;
}

static std::string RanksBehind(APawn* pawn, const uint8_t* rec) {
    EngineBridge& eb = EngineBridge::Get();
    UObject* pm = pawn ? Field<UObject*>(pawn, BioPawn_PowerManager) : nullptr;
    if (!rec || !pm || !eb.IsLiveObject(pm)) return {};
    const TArrayRaw& recPowers = *reinterpret_cast<const TArrayRaw*>(rec + HenchRecord_Powers);
    const auto& have = Field<TArray<UObject*>>(pm, PowerManager_Powers);
    std::string behind;
    for (int i = 0; recPowers.Data && i < recPowers.Count && i < 16; ++i) {
        const uint8_t* pr = static_cast<const uint8_t*>(recPowers.Data) + static_cast<size_t>(i) * PowerRecord_Size;
        const FNameRaw name = *reinterpret_cast<const FNameRaw*>(pr + PowerRecord_PowerName);
        const float want = *reinterpret_cast<const float*>(pr + PowerRecord_CurrentRank);
        float best = 0.0f;
        for (int k = 0; have.Data && k < have.Count && k < 24; ++k) {
            UObject* pw = have.Data[k];
            if (!pw || !eb.IsLiveObject(pw)) continue;
            const FNameRaw n = Field<FNameRaw>(pw, Power_PowerName);
            if (n.Index == name.Index && n.Number == name.Number) best = std::max(best, Field<float>(pw, Power_Rank));
            else if (Field<float>(pw, Power_Rank) > 0.0f) {   // v0.21.21: an evolution counts for its base (rank 4)
                const FNameRaw base = EvolvedBaseName(pw);
                if (base.Index == name.Index && base.Number == name.Number) best = std::max(best, Field<float>(pw, Power_Rank));
            }
        }
        if (want > best + 0.01f)
            behind += (behind.empty() ? "" : ", ") + eb.FNameToString(name) + " " + std::to_string(static_cast<int>(best + 0.01f)) + " -> " +
                      std::to_string(static_cast<int>(want + 0.01f));
    }
    return behind;
}

// v0.21.21: the points the mod sets on a squadmate (the client's lend and its reset, the host's count) go to its records too
static void PointsToRecords(APawn* pawn, int points) {
    EngineBridge& eb = EngineBridge::Get();
    UObject* engine = eb.SfxEngine();
    if (!pawn || points < 0 || !engine || !eb.IsA(pawn, "SFXPawn_Henchman")) return;
    UObject* save = Field<UObject*>(engine, SFXEngine_CurrentSaveGame);
    if (uint8_t* r = HenchRecordOf(pawn)) *reinterpret_cast<int32_t*>(r + HenchRecord_TalentPoints) = points;
    if (save && eb.IsLiveObject(save) && eb.IsA(save, "SFXSaveGame"))
        if (uint8_t* r = HenchRecordIn(save, SaveGame_HenchmanRecords, pawn)) *reinterpret_cast<int32_t*>(r + HenchRecord_TalentPoints) = points;
}

// v0.21.15 (ME2 QA 001493: after a rejoin the client had Pull 1 where the host had bought Heavy Pull 4): a save writes the records
// of the active squad's henchmen only (SFXSaveGame.SaveHenchmen, E:\ME LE 2 Dump\SFXGame.txt #4076: Player.Squad), so ranks bought
// for a squadmate outside it (a claimed one on the Normandy) never reached a save, the host's own included. After a buy, the
// squadmate's HenchmanRecords entry takes its powers the game's way (SFXSaveGame.SavePowers #4093 into the record's array, as
// SaveHenchmen does), its points and its level; a missing record is made first (EnsureHenchmanRecordExists #4063).
static void SaveRanksToRecord(APawn* pawn) {
    EngineBridge& eb = EngineBridge::Get();
    UObject* engine = eb.SfxEngine();
    if (!pawn || !engine || !eb.IsA(pawn, "SFXPawn_Henchman")) return;
    UObject* save = Field<UObject*>(engine, SFXEngine_CurrentSaveGame);
    if (!save || !eb.IsLiveObject(save) || !eb.IsA(save, "SFXSaveGame")) { Log("PortGameLE2: no current save game: the record of " + eb.NameWithNumber(pawn) + " not written"); return; }
    if (!HenchRecordOf(pawn)) {
        Parms::EnsureHenchRecord e{ pawn };
        eb.Call(save, "EnsureHenchmanRecordExists", "SFXSaveGame", &e);
    }
    // v0.21.16 (ME2 QA 001502: the record written, yet after the rejoin the client had rank 1): a henchman's powers load from the
    // current save game's own record array (SFXSaveGame.LoadHenchman #4125: `HenchmanRecords[Idx].Powers`, unqualified, beside
    // Engine.HenchmanRecords' points and level; InitializeHenchman #27734 calls it at each spawn): that entry takes them too
    // (only an entry the game made; none is added there)
    std::string where;
    const struct { const char* what; UObject* owner; size_t off; } kArrays[] = {
        { "SFXEngine", engine, SFXEngine_HenchmanRecords }, { "CurrentSaveGame", save, SaveGame_HenchmanRecords } };
    for (const auto& a : kArrays) {
        uint8_t* rec = HenchRecordIn(a.owner, a.off, pawn);   // after the calls: the arrays may have moved
        if (!rec) { where += std::string(where.empty() ? "" : ", ") + a.what + ": no record"; continue; }
        // v0.21.20 (me2-qa on 001510/001514: v0.21.16/17 wrote the stale pawn's level 1 over the record's 11): a pawn still behind
        // this record on a rank (its apply failed) writes nothing here; the level only goes up; the points are the pawn's (a buy
        // spends them)
        const std::string lag = RanksBehind(pawn, rec);
        if (!lag.empty()) { where += std::string(where.empty() ? "" : ", ") + a.what + ": left alone (the pawn is behind it: " + lag + ")"; continue; }
        TArrayRaw& powers = *reinterpret_cast<TArrayRaw*>(rec + HenchRecord_Powers);
        Parms::SavePowers sp{ pawn, powers };
        const bool ok = eb.Call(save, "SavePowers", "SFXSaveGame", &sp);
        powers = sp.Records;   // the out array: the script may have resized it (the old block is the engine's, reallocated)
        *reinterpret_cast<int32_t*>(rec + HenchRecord_TalentPoints) = Field<int32_t>(pawn, BioPawn_TalentPoints);
        int32_t& recLevel = *reinterpret_cast<int32_t*>(rec + HenchRecord_CharacterLevel);
        recLevel = std::max(recLevel, Field<int32_t>(pawn, BioPawn_CharacterLevel));
        std::string ranks;
        for (int i = 0; ok && powers.Data && i < powers.Count && i < 12; ++i) {
            const uint8_t* pr = static_cast<const uint8_t*>(powers.Data) + static_cast<size_t>(i) * PowerRecord_Size;
            ranks += (ranks.empty() ? "" : " ") + eb.FNameToString(*reinterpret_cast<const FNameRaw*>(pr + PowerRecord_PowerName)) + " " +
                     std::to_string(static_cast<int>(*reinterpret_cast<const float*>(pr + PowerRecord_CurrentRank) + 0.01f));
        }
        where += std::string(where.empty() ? "" : ", ") + a.what + ": " + (ok ? ranks : std::string("SavePowers FAILED"));
    }
    Log("PortGameLE2: the record of " + eb.NameWithNumber(pawn) + " takes its ranks (" + std::to_string(Field<int32_t>(pawn, BioPawn_TalentPoints)) +
        " points; " + where + ")");
}

// v0.21.17 (ME2 QA 001510: both records held Pull 2 after the rejoin, the client's hub Jacob still had rank 1): a henchman takes its
// record's powers only when it joins the player's squad (BioSeqAct ... AddMember, then InitializeHenchman #27734 -> LoadHenchman), which
// the Normandy's hub squadmates never do: their pawns keep the level file's ranks after every load, the host's too. A squadmate
// outside the squad whose current save game record (LoadHenchman's list) has a higher rank for any power than its pawn takes the
// record's powers the game's way (SFXSaveGame.LoadPowers #4425, SFXPowerManager.LoadPowers: each rank set, an evolution added). Never
// lowers a rank; squad members (whose pawn the game loaded from the record, or ranked since) are left alone.
// v0.21.18 (ME2 QA 001514): the client never took its record (its possessed squadmate is in its own squad, so the squad check
// skipped it), and the reloaded hub pawn kept the level file's 0 points (the records said 7). A pawn is stale when its level is
// below its record's: the level file's (B315-2: Jacob level 1), while a squad member is the record's level or more (LoadHenchman,
// then LevelUpPawn to Shepard's). A stale pawn takes the record's powers, level and points (LoadHenchman's fields); any pawn
// takes the record's powers when the record ranks a power higher. No squad check.
static void HubPawnTakesRecord(APawn* pawn) {
    EngineBridge& eb = EngineBridge::Get();
    UObject* engine = eb.SfxEngine();
    if (!pawn || !engine || !eb.IsA(pawn, "SFXPawn_Henchman")) return;
    UObject* save = Field<UObject*>(engine, SFXEngine_CurrentSaveGame);
    if (!save || !eb.IsLiveObject(save) || !eb.IsA(save, "SFXSaveGame")) return;
    uint8_t* rec = HenchRecordIn(save, SaveGame_HenchmanRecords, pawn);
    UObject* pm = Field<UObject*>(pawn, BioPawn_PowerManager);
    if (!rec || !pm || !eb.IsLiveObject(pm)) return;
    TArrayRaw& recPowers = *reinterpret_cast<TArrayRaw*>(rec + HenchRecord_Powers);
    const std::string behind = RanksBehind(pawn, rec);
    // the level and points LoadHenchman reads from SFXEngine's list (the client's points then follow the host's sync anyway)
    uint8_t* erec = HenchRecordOf(pawn);
    const int recLevel = erec ? *reinterpret_cast<const int32_t*>(erec + HenchRecord_CharacterLevel) : -1;
    const int recPoints = erec ? *reinterpret_cast<const int32_t*>(erec + HenchRecord_TalentPoints) : -1;
    const int level = Field<int32_t>(pawn, BioPawn_CharacterLevel), points = Field<int32_t>(pawn, BioPawn_TalentPoints);
    const bool stale = recLevel > 0 && level < recLevel && recPoints >= 0;
    if (behind.empty() && !stale) return;
    bool ok = true;
    if (!behind.empty()) {
        Parms::LoadPowers lp{ pawn, recPowers };
        ok = eb.Call(save, "LoadPowers", "SFXSaveGame", &lp);
        recPowers = lp.Records;   // an out array (LoadPowers only reads it)
    }
    // v0.21.19 (me2-qa on 001510/001514: Jacob's record and pawn are both level 1, so the level rule alone never fired): a pawn
    // behind its record on a rank is a level-file pawn too (a squad member is the record or ahead of it), so it takes the
    // record's points with its powers; its level only goes up
    if ((stale || !behind.empty()) && recPoints >= 0) {
        if (recLevel > level) Field<int32_t>(pawn, BioPawn_CharacterLevel) = recLevel;
        Field<int32_t>(pawn, BioPawn_TalentPoints) = recPoints;
    }
    Log("PortGameLE2: " + eb.NameWithNumber(pawn) + " takes its saved record: " + (behind.empty() ? std::string("ranks as saved") : behind) +
        ((stale || !behind.empty()) && recPoints >= 0 ? "; level " + std::to_string(level) + " -> " + std::to_string(std::max(level, recLevel)) +
                                                          ", points " + std::to_string(points) + " -> " + std::to_string(recPoints)
                                                        : std::string()) + (ok ? "" : " (LoadPowers FAILED)"));
}

// v0.19.74 (000716): the weapon each squadmate's group held when we first read it (by tag), so a weapon the lists don't name (DLC
// or mod weapons, e.g. Runt's SFXGameContentDLC_Tajfun16.SFXWeapon_Crusader) can be put back from the menu
struct GearOriginal { int32_t tag; int32_t tagNumber; uint8_t group; FNameRaw weapon; };
static std::vector<GearOriginal>& GearOriginals() { static std::vector<GearOriginal> s; return s; }
static const FNameRaw* GearOriginalOf(APawn* pawn, uint8_t group) {
    const FNameRaw tag = EngineBridge::Get().TagOf(pawn);
    for (const GearOriginal& o : GearOriginals())
        if (o.tag == tag.Index && o.tagNumber == tag.Number && o.group == group) return &o.weapon;
    return nullptr;
}

static bool HenchMayUse(APawn* pawn, const FNameRaw& weapon) {
    UObject* def = LoadoutDefaults();
    if (!def) return false;
    Parms::CanHenchUseWeapon p{};
    p.HenchTag = EngineBridge::Get().TagOf(pawn);
    p.WeaponClassName = weapon;
    return EngineBridge::Get().Call(def, "CanHenchmanUseWeaponClass2", "SFXPlayerSquadLoadoutData", &p) && p.ReturnValue != 0;
}

static bool GearStateLE2(APawn* pawn, uint8_t& allowed, std::string current[6], std::vector<std::pair<uint8_t, std::string>>& options) {
    EngineBridge& eb = EngineBridge::Get();
    allowed = 0;
    options.clear();
    UObject* def = LoadoutDefaults();
    uint8_t* rec = HenchRecordOf(pawn);
    if (!def || !rec) {
        static int s_logs = 0;
        if (s_logs++ < 5) Log(std::string("PortGame (ME2): gear: ") + (!def ? "no SFXPlayerSquadLoadoutData defaults" : "no HenchmanRecords entry tagged ") +
                              (def ? eb.FNameToString(eb.TagOf(pawn)) : std::string()));
        return false;
    }
    for (int g = 0; g < 6; ++g) {
        const FNameRaw cur = *reinterpret_cast<const FNameRaw*>(rec + HenchRecord_LoadoutWeapons + static_cast<size_t>(g) * sizeof(FNameRaw));
        current[g] = cur.Index ? eb.FNameToString(cur) : std::string();
        if (current[g] == "None") current[g].clear();
        if (!current[g].empty() && !GearOriginalOf(pawn, static_cast<uint8_t>(g)) && GearOriginals().size() < 128) {
            const FNameRaw tag = eb.TagOf(pawn);
            GearOriginals().push_back({ tag.Index, tag.Number, static_cast<uint8_t>(g), cur });
        }
        const FNameRaw* orig = GearOriginalOf(pawn, static_cast<uint8_t>(g));
        bool origListed = false;
        auto& list = Field<TArrayRaw>(def, SquadLoadout_Groups + static_cast<size_t>(g) * SquadLoadout_GroupStride);
        const uint8_t* data = static_cast<const uint8_t*>(list.Data);
        for (int i = 0; data && i < list.Count && i < 32; ++i) {
            const FNameRaw cls = *reinterpret_cast<const FNameRaw*>(data + static_cast<size_t>(i) * LoadoutWeaponInfo_Stride + LoadoutWeaponInfo_ClassName);
            if (orig && cls.Index == orig->Index && cls.Number == orig->Number) origListed = true;
            if (!cls.Index || !HenchMayUse(pawn, cls)) continue;
            options.push_back({ static_cast<uint8_t>(g), eb.FNameToString(cls) });
            allowed |= static_cast<uint8_t>(1u << g);
        }
        if (orig && !origListed) options.push_back({ static_cast<uint8_t>(g), eb.FNameToString(*orig) });   // the original, unlisted
        if (!current[g].empty()) allowed |= static_cast<uint8_t>(1u << g);
    }
    // v0.19.145 (heavy weapons, the user 10 Nov ~19:21, item 3): group 5 is the heavy weapon HeavyLE2 gives the squadmate a player plays
    // (the game's own loadout never gives a squadmate one; its record's group 5 is only the squad screen's default)
    allowed &= static_cast<uint8_t>(~(1u << 5));
    current[5].clear();
    options.erase(std::remove_if(options.begin(), options.end(), [](const std::pair<uint8_t, std::string>& o) { return o.first == 5; }), options.end());
    std::vector<std::string> heavies;
    if (HeavyLE2::HeavyOptions(pawn, heavies)) {
        allowed |= static_cast<uint8_t>(1u << 5);
        current[5] = HeavyLE2::CurrentHeavyPath(pawn);
        for (const std::string& h : heavies) options.push_back({ 5, h });
    }
    return true;
}

static std::string SetGearLE2(APawn* pawn, uint8_t group, const std::string& weapon) {
    EngineBridge& eb = EngineBridge::Get();
    if (group >= 6) return "no such weapon group";
    if (group == 5) return HeavyLE2::ChooseHeavy(pawn, weapon);   // v0.19.145: the heavy weapon a played squadmate carries
    uint8_t* rec = HenchRecordOf(pawn);
    UObject* def = LoadoutDefaults();
    if (!rec || !def) return "no loadout record for this squadmate here";
    FNameRaw name{};
    if (!eb.FindName(weapon.c_str(), name)) return "no weapon named " + weapon + " here";
    // the weapon must be in that group's list and allowed for this squadmate (the game's own checks)
    bool listed = false;
    auto& list = Field<TArrayRaw>(def, SquadLoadout_Groups + static_cast<size_t>(group) * SquadLoadout_GroupStride);
    const uint8_t* data = static_cast<const uint8_t*>(list.Data);
    for (int i = 0; data && i < list.Count && i < 32 && !listed; ++i) {
        const FNameRaw cls = *reinterpret_cast<const FNameRaw*>(data + static_cast<size_t>(i) * LoadoutWeaponInfo_Stride + LoadoutWeaponInfo_ClassName);
        listed = cls.Index == name.Index && cls.Number == name.Number;
    }
    // v0.19.74: the group's original weapon may always go back; a client applies what the host already checked
    const FNameRaw* orig = GearOriginalOf(pawn, group);
    const bool original = orig && orig->Index == name.Index && orig->Number == name.Number;
    if (!original && !NetManager::Get().IsClient()) {
        if (!listed) return weapon + " isn't a weapon of that group";
        if (!HenchMayUse(pawn, name)) return "your squadmate can't use " + weapon + " (or it isn't unlocked)";
    }
    Parms::FindWeaponClass f{};
    f.WeaponClassName = name;
    const size_t dot = weapon.rfind('.');
    const std::string shortName = dot == std::string::npos ? weapon : weapon.substr(dot + 1);
    void* cls = (eb.Call(def, "FindWeaponClass", "SFXPlayerSquadLoadoutData", &f) && f.ReturnValue) ? f.ReturnValue : nullptr;
    // v0.19.76 (000727): a DLC/mod weapon (Runt's SFXGameContentDLC_Tajfun16.SFXWeapon_Crusader) loads at the squadmate's spawn
    // but FindWeaponClass misses it later; take the class if it is still in memory, else write the record only (the game's
    // spawn loads it, as it did from the save)
    if (!cls) cls = eb.FindClass(shortName.c_str());
    if (!cls && !original && !NetManager::Get().IsClient()) return "the game couldn't load " + shortName;   // short: the refusal text is cut on the wire
    FNameRaw& slot = *reinterpret_cast<FNameRaw*>(rec + HenchRecord_LoadoutWeapons + static_cast<size_t>(group) * sizeof(FNameRaw));
    const std::string was = slot.Index ? eb.FNameToString(slot) : std::string("None");
    slot = name;
    if (!cls) {
        Log("PortGame (ME2): gear of " + eb.NameWithNumber(pawn) + ": group " + std::to_string(group) + " " + was + " -> " + weapon +
            " (record written; its class isn't loaded here, so it shows from the squadmate's next spawn)");
        return "";
    }
    Parms::BioPawnCreateWeapon c{};
    c.WeaponClass = cls;
    c.bEquipWeapon = eb.InMission() ? 1 : 0;   // v0.19.74 (000716): on the Normandy squadmates hold no weapon
    const bool made = eb.Call(pawn, "CreateWeapon", "BioPawn", &c);
    Log("PortGame (ME2): gear of " + eb.NameWithNumber(pawn) + ": group " + std::to_string(group) + " " + was + " -> " + weapon + " (record written; CreateWeapon " +
        (made ? (c.ReturnValue ? "ok" : "said no") : std::string("FAILED")) + (c.bEquipWeapon ? ", equipped" : ", not equipped outside a mission") +
        (original ? ", the group's original" : "") + ", holds " + eb.WeaponClassName(pawn) + ")");
    return made ? "" : "the weapon wasn't made (the record was written; it shows from the next spawn)";
}

// v0.19.110 (P106-1d, 000897: outfitlive changed Jacob's armour in his talk close-up, no respawn): the Outfits tab shows the change
// at once on every copy, through outfitlive's loader (the outfit's BioH_<Name>_<value> level, hidden, lends its look)
static std::string LiveOutfitLE2(APawn* pawn, int id) { return Stage1Probe::Get().StartOutfitLive(pawn, id); }

// v0.19.146 (ME2 QA 001075: the Gear tab showed class names): the game's own name, SFXWeapon.GetPrettyName (static, on the class's
// default object; SFXGame.txt #26036), for a weapon class loaded here; "" otherwise (never loads a class for a menu line)
// v0.21.14 (001475: GethShotgun, FreezeGun, ... showed class names, their classes not loaded on the Normandy): the class default's
// PrettyName string ref, read from the dump (E:\ME LE 2 Dump, "Default__<class>" exports: SFXWeapon_Shotguns.txt,
// SFXHeavyWeapon_*.txt, SFXWeapon_GethShotgun.txt ...), through SFXGame.GetSimpleString (the game's own text, any language).
static int32_t WeaponNameRefLE2(const std::string& bare) {
    static const struct { const char* cls; int32_t ref; } kRefs[] = {
        { "SFXWeapon_AssaultRifle", 209727 }, { "SFXWeapon_Needler", 209728 }, { "SFXWeapon_MachineGun", 209729 },
        { "SFXWeapon_GethPulseRifle", 339362 }, { "SFXWeapon_DesertAssaultRifle", 362192 },
        { "SFXWeapon_Shotgun", 209734 }, { "SFXWeapon_HeavyShotgun", 209735 }, { "SFXWeapon_FlakGun", 209736 },
        { "SFXWeapon_GethShotgun", 362189 }, { "SFXWeapon_CerberusShotgun", 314330 },
        { "SFXWeapon_SniperRifle", 209737 }, { "SFXWeapon_AntiMatRifle", 209738 }, { "SFXWeapon_MassCannon", 209739 },
        { "SFXWeapon_IncisorSniperRifle", 351642 },
        { "SFXWeapon_AutoPistol", 209730 }, { "SFXWeapon_SMG", 209731 }, { "SFXWeapon_TacticalMachinePistol", 360317 },
        { "SFXWeapon_HeavyPistol", 209732 }, { "SFXWeapon_HandCannon", 209733 }, { "SFXWeapon_LaserPistol", 362186 },
        { "SFXHeavyWeapon_GrenadeLauncher", 212281 }, { "SFXHeavyWeapon_MissileLauncher", 234096 },
        { "SFXHeavyWeapon_ParticleBeam", 228858 }, { "SFXHeavyWeapon_NukeLauncher", 236016 }, { "SFXHeavyWeapon_FreezeGun", 338231 },
        { "SFXHeavyWeapon_Blackstorm", 344477 }, { "SFXHeavyWeapon_FlameThrower_Player", 350736 }, { "SFXHeavyWeapon_ArcProjector", 360309 },
    };
    for (const auto& e : kRefs) if (bare == e.cls) return e.ref;
    return 0;
}

static std::string WeaponShownLE2(const std::string& weapon) {
    EngineBridge& eb = EngineBridge::Get();
    const std::string bare = weapon.substr(weapon.find('.') + 1);
    if (bare.empty()) return {};
    UClass* cls = eb.FindClass(bare.c_str());
    UObject* cdo = cls ? eb.FindDefaultObject(cls) : nullptr;
    if (!cdo || !eb.IsA(cdo, "SFXWeapon")) {
        const int32_t ref = WeaponNameRefLE2(bare);
        if (!ref) return {};
        // v0.21.15 (001493: "-23 Katana Shotgun", "-22 Eviscerator Shotgun"): the game's raw text and its first bytes, once each
        // v0.21.16 (001502: raw "<CUSTOM1>-23<CUSTOM0> Katana Shotgun"): the game draws <CUSTOM1> as the "M" glyph in these names
        const std::string raw = GalaxyStringRef(ref);
        std::string shown = MenuText(ref);
        if (raw.rfind("<CUSTOM1>", 0) == 0 && !shown.empty() && shown.front() == '-') shown = "M" + shown;
        static std::unordered_map<int32_t, bool> s_logged;
        if (!raw.empty() && !s_logged[ref]) {
            s_logged[ref] = true;
            char hex[64] = {};
            for (size_t i = 0; i < raw.size() && i < 12; ++i) snprintf(hex + i * 3, 4, "%02x ", static_cast<unsigned char>(raw[i]));
            Log("PortGame (ME2): weapon name " + std::to_string(ref) + " raw \"" + raw + "\" (" + hex + ") shown \"" + shown + "\"");
        }
        return shown;
    }
    Parms::WeaponPrettyName p{};
    if (!eb.Call(cdo, "GetPrettyName", "SFXWeapon", &p)) return {};
    std::string name = EngineBridge::FStringToUtf8(p.ReturnValue);
    while (!name.empty() && (name.back() == ' ' || name.front() == ' ')) name = name.back() == ' ' ? name.substr(0, name.size() - 1) : name.substr(1);
    if (!name.empty() && name.front() == '-') Log("PortGame (ME2): GetPrettyName of " + bare + " gave \"" + name + "\" (v0.21.15: 001493's lost \"M\")");
    return name;
}

static SquadMenuSupport MakeMenuSupportLE2() {
    SquadMenuSupport s;
    s.outfitRows = &OutfitRowsLE2;
    s.setOutfit = &SetOutfitLE2;
    s.liveOutfit = &LiveOutfitLE2;
    s.gearState = &GearStateLE2;
    s.setGear = &SetGearLE2;
    s.weaponShown = &WeaponShownLE2;
    s.outfitNote = "A new outfit shows at once where the area has it; otherwise from the next time your squadmate is loaded.";
    return s;
}
static const SquadMenuSupport kMenuSupportLE2 = MakeMenuSupportLE2();
static const bool s_menuRegistered = (RegisterSquadMenuSupport(&kMenuSupportLE2), true);

// ---- Hit reactions (v0.19.73; P6-8's react data, 000715) --------------------------------------------------------------
// ME2's reactions are the AI's custom actions: a hit runs BioPawn.PlayAnimatedReaction(action, ...), whose
// SFXAI_Core.StartCustomAction pushes CustomAction_DamageReaction and sets CurrentCustomAction (0x650). The action is an
// EAICustomAction value (SFXCustomActionTypes), the same meaning in every class (the class at that index differs: 58 Meleed
// is SFXCustomAction_Meleed on a Vorcha, StandardImpact on a krogan). The host polls it (PortReact, pollHost); a client's copy
// plays the same value through PlayAnimatedReaction (the game's priority rules; a copy's state code returns it to 'Disabled',
// since our EnableAI bit stays in m_nEnabledFlags).
static bool IsReactionLE2(uint8_t a) {
    switch (a) {
    case 14: case 15: case 16: case 17: case 18: case 20: case 21:                       // Knockback .. Reave, hit legs
    case 28: case 29: case 30: case 31: case 32: case 33: case 34: case 35: case 36: case 37:   // OnFire .. ShieldStandardImpact
    case 41: case 47: case 48: case 49: case 50: case 51: case 52:                      // NeuralShock, Player* reactions
    case 55: case 56: case 57: case 58: case 59: case 63: case 64: case 66: case 67: case 68:   // Explosion_Level*, Meleed .. StumbleForward
    case 71: case 72: case 73: case 74: case 75: case 76: case 80: case 81: case 82:    // Electric/Robotic impact .. SpiderImpact
        return true;
    default:
        return a >= 85 && a <= 98;                                                       // ExplosiveKnockback, Power_*
    }
}
static UObject* ReactAiOf(APawn* pawn) {
    EngineBridge& eb = EngineBridge::Get();
    if (!pawn || !eb.IsLiveObject(pawn) || !eb.IsA(pawn, "BioPawn")) return nullptr;
    UObject* c = Field<UObject*>(pawn, Pawn_Controller);
    return (c && eb.IsLiveObject(c) && eb.IsA(c, "SFXAI_Core")) ? c : nullptr;
}
static std::string ReactActionName(UObject* ai, uint8_t a) {
    const auto& classes = Field<TArray<UObject*>>(ai, AINative_CustomActionClasses);
    UObject* cls = (a < classes.Count && classes.Data) ? classes.Data[a] : nullptr;
    return std::to_string(a) + " (" + (cls ? EngineBridge::Get().Name(cls) : std::string("no class")) + ")";
}
static bool ReactPendingLE2(APawn* pawn) {
    UObject* ai = ReactAiOf(pawn);
    return ai && IsReactionLE2(Field<uint8_t>(ai, AINative_CurrentCustomAction));
}
static bool ReactReadLE2(APawn* pawn, const void*, uint8_t& code, std::string& what) {
    UObject* ai = ReactAiOf(pawn);
    if (!ai) return false;
    code = Field<uint8_t>(ai, AINative_CurrentCustomAction);
    if (!IsReactionLE2(code)) return false;
    what = "custom action " + ReactActionName(ai, code);
    return true;
}
static bool ReactStartLE2(APawn* pawn, uint8_t code, UObject* instigatedBy, std::string& what) {
    EngineBridge& eb = EngineBridge::Get();
    UObject* ai = ReactAiOf(pawn);
    if (!ai) { what = "no SFXAI_Core controller"; return false; }
    if (!IsReactionLE2(code)) { what = "action " + std::to_string(code) + " is no hit reaction"; return false; }
    // v0.19.75 (000725): CustomActions are made on first use (VerifyCAHasBeenInstanced), so the class list decides
    const auto& classes = Field<TArray<UObject*>>(ai, AINative_CustomActionClasses);
    if (code >= classes.Count || !classes.Data || !classes.Data[code]) { what = "its class has no action " + ReactActionName(ai, code); return false; }
    const uint8_t before = Field<uint8_t>(ai, AINative_CurrentCustomAction);
    Parms::PlayAnimatedReaction p{};
    p.CustomAction = code;
    p.InstigatedBy = instigatedBy;
    p.HitLocation = Field<FVectorRaw>(pawn, Actor_Location);
    const bool called = eb.Call(pawn, "PlayAnimatedReaction", "BioPawn", &p);
    const uint8_t after = Field<uint8_t>(ai, AINative_CurrentCustomAction);
    what = "custom action " + ReactActionName(ai, code) + ", current " + std::to_string(before) + " -> " + std::to_string(after) +
           (called ? (p.ReturnValue ? "" : "; PlayAnimatedReaction said no (ragdolled, or a stronger reaction playing)") : "; the call FAILED");
    return called && p.ReturnValue != 0;
}
static bool ReactPlayLE2(APawn* copy, uint8_t code, std::string& what) { return ReactStartLE2(copy, code, nullptr, what); }
// a client's damage report on the host's pawn (applied as health, no hit ran here): a standard impact, at most one per pawn per
// 1.5 s (the game itself doesn't react to every hit; a report every 250 ms would stun-lock it)
static bool ReactApplyLE2(APawn* pawn, float damage, const FVector&, std::string& what) {
    struct Last { APawn* pawn; double ms; };
    static std::vector<Last> s_last;
    const double now = EngineBridge::NowMs();
    s_last.erase(std::remove_if(s_last.begin(), s_last.end(), [&](const Last& l) { return now - l.ms > 5000.0; }), s_last.end());
    for (const Last& l : s_last)
        if (l.pawn == pawn && now - l.ms < 1500.0) { what = "one in the last 1.5 s"; return false; }
    UObject* ai = ReactAiOf(pawn);
    if (!ai) { what = "no SFXAI_Core controller"; return false; }
    const auto& classes = Field<TArray<UObject*>>(ai, AINative_CustomActionClasses);
    uint8_t code = 31;                                                   // StandardImpact, else StaggerImpact
    if (code >= classes.Count || !classes.Data || !classes.Data[code]) code = 30;
    char b[48];
    snprintf(b, sizeof(b), "%.1f damage; ", damage);
    std::string r;
    const bool ok = ReactStartLE2(pawn, code, nullptr, r);
    what = b + r;
    if (ok) s_last.push_back({ pawn, now });
    return ok;
}
static void ReactDescribeLE2(const void* parms, std::string& what) {
    EngineBridge& eb = EngineBridge::Get();
    Parms::TakeDamage td; memcpy(&td, parms, sizeof(td));
    char b[48];
    snprintf(b, sizeof(b), "damage %.1f", td.Damage);
    what = b;
    UObject* by = static_cast<UObject*>(td.InstigatedBy);
    if (by && eb.IsLiveObject(by)) {
        UObject* bp = Field<UObject*>(by, Controller_Pawn);
        what += " by " + ((bp && eb.IsLiveObject(bp)) ? eb.NameWithNumber(reinterpret_cast<APawn*>(bp)) : eb.Name(by));
    }
}
static ReactSupport MakeReactSupportLE2() {
    ReactSupport rs{ "TakeDamage", &ReactPendingLE2, &ReactReadLE2, &ReactPlayLE2 };
    rs.apply = &ReactApplyLE2;
    rs.describe = &ReactDescribeLE2;
    rs.pollHost = true;
    rs.watchTaken = false;
    return rs;
}
static const ReactSupport kReactSupportLE2 = MakeReactSupportLE2();
static const bool s_reactRegistered = (RegisterReactSupport(&kReactSupportLE2), true);

// v0.19.115 (O6, ME3's HitFlash for ME2; the 3 Nov session's missing hit feel): SFXPawn_Player.PlayHit gives the player a
// damage indicator toward the shooter (BioPlayerController.QueueDamageIndicator) and shakes the camera with its HitShake; a
// possessed henchman, hit on the host only, got neither. Our camera takes Shepard's class default HitShake. Explosion/flame
// frame-buffer effects (SFXModule_DamagePlayer) need the damage type, which the client doesn't know: not played.
static bool HitFeelPlayLE2(APawn* own, APawn* from, std::string* what) {
    EngineBridge& eb = EngineBridge::Get();
    UObject* pc = eb.PC();
    if (!pc || !eb.IsA(pc, "BioPlayerController") || Field<UObject*>(pc, Controller_Pawn) != own) { if (what) *what = "we don't control it"; return false; }
    bool any = false;
    std::string w;
    if (from) {
        Parms::QueueDamageIndicator qi{ from };
        const bool ok = eb.Call(pc, "QueueDamageIndicator", "BioPlayerController", &qi);
        any = any || ok;
        w += ok ? "indicator" : "indicator refused";
    }
    UObject* cam = Field<UObject*>(pc, PC_PlayerCamera);
    static UObject* s_def = nullptr;
    if (!s_def || !eb.IsLiveObject(s_def)) {
        UClass* cls = eb.FindClass("SFXPawn_Player");
        s_def = cls ? eb.FindDefaultObject(cls) : nullptr;
    }
    if (cam && eb.IsLiveObject(cam) && eb.IsA(cam, "SFXPlayerCamera") && s_def) {
        Parms::AddScreenShake sh{};
        std::memcpy(sh.Shake, reinterpret_cast<const uint8_t*>(s_def) + PawnPlayer_HitShake, ScreenShake_Size);
        const bool ok = eb.Call(cam, "AddScreenShake", "SFXPlayerCamera", &sh);
        any = any || ok;
        w += std::string(w.empty() ? "" : ", ") + (ok ? "shake" : "shake refused");
    } else w += std::string(w.empty() ? "" : ", ") + "no SFXPlayerCamera or Shepard default for the shake";
    if (what) *what = w;
    return any;
}
static const PortGame::HitFeelSupport kHitFeelLE2{ &HitFeelPlayLE2 };
static const bool s_hitFeelRegistered = (PortGame::RegisterHitFeelSupport(&kHitFeelLE2), true);

// v0.19.118 (census N1, ME3 v0.18.34/35): the host's streaming state names on clients (PortWorld). A name new to our list is
// added through BioWorldInfo.SetStreamingState (native; only the name list, no streaming)
static bool AddStreamStateLE2(UObject* wi, const FNameRaw& name) {
    Parms::SetStreamingState s{ name, 1u };
    return EngineBridge::Get().Call(wi, "SetStreamingState", "BioWorldInfo", &s);
}
// v0.21.193 (me2-qa 003660, BioP_Exp1Lvl1's office airlock: the client's Miranda had touched BioTriggerStream_5 at 20:38:51 under its
// default state, which shows 300Atrium/270/310; the host's terminal chain then set officeload..officestart, and its own
// BioSeqAct_SetStreamingState ops retouched the trigger, so the host showed 420OfficeHall/430OfficeBomb/450Downstairs; our names
// changed too, but no trigger picked again, and the client kept the atrium for minutes): ME2 dump SFXGame.txt #17084
// BioSeqAct_SetStreamingState.Activated = the name change, then the native RetouchTriggers (#17079). We call it on a live op of
// that class in our world (any one: it takes no parameters and writes nothing to the op).
static std::string RetouchStreamTriggersLE2() {
    EngineBridge& eb = EngineBridge::Get();
    UClass* cls = eb.FindClass("BioSeqAct_SetStreamingState");
    TArray<UObject*>* objs = eb.GObjects();
    UObject* wi = eb.WorldInfo();
    if (!cls || !objs || !objs->Data || !wi) return "no BioSeqAct_SetStreamingState class or world";
    static UObject* s_op = nullptr;
    static uint64_t s_epoch = 0;
    if (s_epoch != eb.WorldEpoch() || !s_op || !eb.IsLiveObject(s_op) || !eb.IsA(s_op, cls)) {
        s_op = nullptr;
        s_epoch = eb.WorldEpoch();
        for (int32_t i = 0; i < objs->Count && !s_op; ++i) {
            UObject* o = objs->Data[i];
            if (!o || Field<void*>(o, Object_Class) != cls || eb.IsPendingKill(o)) continue;
            if (strncmp(eb.Name(o), "Default__", 9) == 0) continue;
            s_op = o;
        }
    }
    if (!s_op) return "no BioSeqAct_SetStreamingState op in this world";
    return eb.Call(s_op, "RetouchTriggers", "BioSeqAct_SetStreamingState", nullptr) ? std::string() : "the RetouchTriggers call failed";
}
static const PortGame::StreamStateSupport kStreamStatesLE2{ BioWorldInfo_WorldStreamingStates, WorldStreamingState_Size,
    WorldStreamingState_Name, WorldStreamingState_Flags, BioTriggerStream_StreamingStates, BioStreamingState_Size,
    BioStreamingState_StateName, &AddStreamStateLE2, &RetouchStreamTriggersLE2 };
static const bool s_streamStatesRegistered = (PortGame::RegisterStreamStateSupport(&kStreamStatesLE2), true);

// v0.21.36 (me2-qa 001939: after PortTalk ended a client's leftover conversation with BioConversation.EndConversation, its 4-reply wheel
// stayed drawn over play): ME2's own way to drop the conversation GUI is MassEffectGuiManager.HideConversationGui (ME2 dump SFXGame.txt
// #18550: the conversation panel's input off, SetVisible(false)), called after the end.
static bool EndStaleConversationLE2(UObject* conv, std::string& how) {
    EngineBridge& eb = EngineBridge::Get();
    // v0.21.178 (me2-qa 003447, BioP_EndGm3: our copy of the host's 2267, caught up by SkipNode, crashed in its EndConversation at
    // MassEffect2.exe+0xa4293a, a loop over the talk's actors calling a virtual on one that was gone): the talk's actor fields
    // (m_SpeakerList aSpeaker, m_aExtraParticipants, owner/player/speaker/previous speaker/listener) lose any actor that is no
    // longer a live object before the end runs
    int dropped = 0;
    if (conv && eb.IsLiveObject(conv)) {
        auto dead = [&](UObject* a) { return a && !eb.IsLiveObject(a); };
        auto& extra = Field<TArray<UObject*>>(conv, Conversation_ExtraParticipants);
        if (extra.Data && extra.Count > 0 && extra.Count < 256) {
            int w = 0;
            for (int r = 0; r < extra.Count; ++r) { if (dead(extra.Data[r])) { ++dropped; continue; } extra.Data[w++] = extra.Data[r]; }
            for (int r = w; r < extra.Count; ++r) extra.Data[r] = nullptr;
            extra.Count = w;
        }
        auto& speakers = Field<TArray<uint8_t>>(conv, Conversation_SpeakerList);
        for (int k = 0; speakers.Data && k < speakers.Count && k < 64; ++k) {
            UObject*& a = *reinterpret_cast<UObject**>(speakers.Data + static_cast<size_t>(k) * DialogSpeaker_Size + DialogSpeaker_Actor);
            if (dead(a)) { a = nullptr; ++dropped; }
        }
        for (size_t off : { Conversation_Owner, Conversation_Player, Conversation_Speaker, Conversation_PrevSpeaker, Conversation_Listener }) {
            UObject*& a = Field<UObject*>(conv, off);
            if (dead(a)) { a = nullptr; ++dropped; }
        }
    }
    const bool ended = conv && eb.IsLiveObject(conv) && eb.Call(conv, "EndConversation", "BioConversation", nullptr);
    how = ended ? "BioConversation.EndConversation" : "BioConversation.EndConversation FAILED";
    if (dropped) how += " (" + std::to_string(dropped) + " gone actor(s) taken out of the talk first)";
    UObject* pc = eb.PC();
    Parms::ObjectReturn r{};
    UObject* mgr = (pc && eb.IsLiveObject(pc) && eb.Call(pc, "GetScaleFormManager", "PlayerController", &r)) ? static_cast<UObject*>(r.ReturnValue) : nullptr;
    if (mgr && eb.IsLiveObject(mgr) && eb.IsA(mgr, "MassEffectGuiManager"))
        how += eb.Call(mgr, "HideConversationGui", "MassEffectGuiManager", nullptr) ? " + HideConversationGui" : " + HideConversationGui FAILED";
    else
        how += " (no GUI manager)";
    return ended;
}
static const bool s_endStaleRegistered = (PortGame::RegisterEndStaleConversation(&EndStaleConversationLE2), true);

// v0.21.39 (me2-qa 001964: our 492 left the world's slot but its wheel and the Cinematic game mode stayed): a conversation's leftovers
// cleared: MassEffectGuiManager.HideConversationGui (SFXGame #18550), then SFXGameModeManager.DisableMode(Conversation 5) and
// (Cinematic 6) (#20101: neither mode overrides the specifier, so DisableMode deactivates it and UpdateCurrentMode picks the next).
// A Movie (8) is never touched.
static bool ClearConversationLeftoversLE2(std::string& how) {
    EngineBridge& eb = EngineBridge::Get();
    const int mode = eb.CurrentGameMode();
    if (mode == 8) { how = "a movie plays: left alone"; return false; }
    UObject* pc = eb.PC();
    if (!pc || !eb.IsLiveObject(pc) || !eb.IsA(pc, "BioPlayerController")) { how = "no player controller"; return false; }
    Parms::ObjectReturn r{};
    UObject* gui = eb.Call(pc, "GetScaleFormManager", "PlayerController", &r) ? static_cast<UObject*>(r.ReturnValue) : nullptr;
    how = (gui && eb.IsLiveObject(gui) && eb.IsA(gui, "MassEffectGuiManager") && eb.Call(gui, "HideConversationGui", "MassEffectGuiManager", nullptr))
              ? "HideConversationGui" : "no conversation GUI hidden";
    // v0.21.44 (me2-qa 001983-001985): v0.21.40/42's rebuild of the conversation panel's options (UpdateConversationOptions, from the
    // current conversation or None) is gone: it drew an empty wheel ring and switched the HUD to its conversation layout (no weapon panel).
    // v0.21.87 (me2-qa 002471; 002370, 002404, 002423): the scene's end that never came here is BioPlayerController.SetCinematicMode(false) (#14234),
    // which also gives back what its start took: the whole game HUD (myHUD.bShowHUD: weapon and ammo, labels, crosshair), the move and look
    // input, motion blur, the squad's AI. DisableMode(Cinematic) alone left the HUD off for the rest of the mission. So the game's own end
    // runs first; it shows the pawn too, so a pawn that was hidden is hidden again.
    {
        auto hudShown = [&]() {
            UObject* hud = Field<UObject*>(pc, PC_MyHUD);
            return hud && eb.IsLiveObject(hud) && eb.IsA(hud, "HUD") ? ((Field<uint32_t>(hud, HUD_Flags) & HUD_bShowHUD) != 0 ? 1 : 0) : -1;
        };
        const int before = hudShown();
        const bool flag = (Field<uint32_t>(pc, PC_CinematicFlags) & PC_bCinematicMode) != 0;
        APawn* own = eb.PlayerPawn();
        const bool hidden = own && (Field<uint32_t>(own, Actor_HiddenFlags) & Actor_bHidden) != 0;
        Parms::SetCinematicMode c{};
        c.bAffectsHUD = c.bAffectsMovement = c.bAffectsTurning = c.bAffectsButtons = 1;
        const bool ok = eb.Call(pc, "SetCinematicMode", "BioPlayerController", &c);
        if (hidden && own == eb.PlayerPawn()) { Parms::SetHidden h{ 1u }; eb.Call(own, "SetHidden", "Actor", &h); }
        const int after = hudShown();
        how += std::string(" + SetCinematicMode(false)") + (ok ? "" : " FAILED") + " (cinematic flag " + (flag ? "on" : "off") + ", the game's HUD " +
               (before == 1 ? "shown" : before == 0 ? "HIDDEN" : "none") + " before, " + (after == 1 ? "shown" : after == 0 ? "HIDDEN" : "none") + " after)";
        COOP_EXPECT(after != 0, "V287.hud");
    }
    UObject* mgr = Field<UObject*>(pc, BioPC_GameModeManager2);
    bool any = false;
    if (mgr && eb.IsLiveObject(mgr)) {
        for (uint8_t m : { uint8_t(5), uint8_t(6) }) {
            Parms::GameModeChange g{};
            g.Mode = m;
            if (eb.Call(mgr, "DisableMode", "SFXGameModeManager", &g)) { any = true; how += m == 5 ? " + DisableMode(Conversation)" : " + DisableMode(Cinematic)"; }
        }
    }
    return any;
}
static const bool s_leftoversRegistered = (PortGame::RegisterClearConversationLeftovers(&ClearConversationLeftoversLE2), true);

// v0.21.82 (me2-qa 002432, R2432-1): the failure screen's Resume (BioSFHandler_GameOver -> SFXEngine.ResumeGame, ME2 dump SFXGame.txt #4757)
// loads GetCurrentSaveDescriptor(), which follows the host's loads as well as its saves: the same call names the save here.
static bool ReloadedSaveLE2(std::string& career, std::string& file) {
    EngineBridge& eb = EngineBridge::Get();
    UObject* engine = eb.SfxEngine();
    if (!engine) return false;
    Parms::GetCurrentSaveDescriptor d{};
    if (!eb.Call(engine, "GetCurrentSaveDescriptor", "SFXEngine", &d)) return false;
    career = EngineBridge::FStringToUtf8(d.ReturnValue.Career);
    if (career.empty()) return false;
    switch (d.ReturnValue.Type) {
        case SaveGameType_Manual: {
            if (d.ReturnValue.Index <= 0) return false;
            char name[32];
            snprintf(name, sizeof(name), "Save_%04d.pcsav", static_cast<int>(d.ReturnValue.Index));
            file = name;
            return true;
        }
        case SaveGameType_Quick: file = "QuickSave.pcsav"; return true;
        case SaveGameType_Auto: file = "AutoSave.pcsav"; return true;
        case SaveGameType_Chapter: file = "ChapterSave.pcsav"; return true;
        default: return false;
    }
}
static const bool s_reloadedSaveRegistered = (PortGame::RegisterReloadedSave(&ReloadedSaveLE2), true);

// ---- Plot (G6: m_oGlobalVariables 0xA34; plain arrays; SetBool has a third, optional parameter) ----------------------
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

// ---- Kismet (CheckActivate: LE2 has no bSFXForceThisFrame; return at 0x28) ----------------------------------------
// v0.21.262 (me1-code's E4266-1, the same in ME2's native code): SeqEvent_Touch's CheckActivate (0x723c30) calls the base one (0x724100) with
// bTest set: it says yes and runs nothing, so no touch of the host's we replayed ever ran here. The game runs a touch through
// CheckTouchActivate (0x724970: Touched, and the instigator goes into TouchedList) and CheckUnTouchActivate (0x724a80: only for somebody in
// TouchedList; UnTouched, and Empty when nobody is left). bForceOverlapping asks that the instigator stands in the volume; the host's did,
// our copy may lag: lifted for the call. SFXSeqEvt_Touch is one too.
// Not for a touch that hands on who touched (me3-code's warning; 144 of ME2's 3478, docs/LE2/code_release/research): the host's message
// doesn't say who, so ours would name our Shepard copy, and levels kill, hurt or destroy that Instigator. Those only test, as before.
bool g_le2TouchRun = true;   // probe touchrun 0|1
static bool HandsOnInstigator(UObject* seqEvent) {
    auto& links = Field<TArray<uint8_t>>(seqEvent, SeqOp_VariableLinks);
    for (int l = 0; links.Data && l < links.Count; ++l) {
        uint8_t* vl = links.Data + static_cast<size_t>(l) * SeqVarLink_Stride;
        if (Field<TArray<UObject*>>(vl, SeqVarLink_LinkedVariables).Count > 0 &&
            _stricmp(EngineBridge::FStringToUtf8(Field<FStringRaw>(vl, SeqVarLink_LinkDesc)).c_str(), "Instigator") == 0) return true;
    }
    return false;
}
static bool RunTouch(UObject* seqEvent, AActor* originator, AActor* instigator, const int32_t* indices, int count) {
    if (!originator || !instigator) return false;
    EngineBridge& eb = EngineBridge::Get();
    bool in = count <= 0, out = false;
    for (int i = 0; i < count; ++i) { in = in || indices[i] == 0; out = out || indices[i] == 1 || indices[i] == 2; }
    // v0.21.264 (004273: three touches sent as 0x7 with the host's count up by one ran 3 times here, 2 there): one run is Touched or UnTouched.
    // Both named, and the instigator is in already from the host's Touched: the Touched only looked fired there (another chain ran its ops)
    if (in && out) {
        auto& inside = Field<TArray<UObject*>>(seqEvent, SeqEventTouch_TouchedList);
        for (int i = 0; inside.Data && i < std::min(inside.Count, 64); ++i) if (inside.Data[i] == instigator) { in = false; break; }
    }
    uint32_t& flags = Field<uint32_t>(seqEvent, SeqEventTouch_Flags);
    const uint32_t force = flags & SeqEventTouch_bForceOverlapping;
    flags &= ~SeqEventTouch_bForceOverlapping;
    const int32_t before = Field<int32_t>(seqEvent, SeqEvent_TriggerCount);
    Parms::CheckTouchActivate p{ originator, instigator, 0, 0 };
    if (in) eb.Call(seqEvent, "CheckTouchActivate", "SeqEvent_Touch", &p);
    p = Parms::CheckTouchActivate{ originator, instigator, 0, 0 };
    if (out) eb.Call(seqEvent, "CheckUnTouchActivate", "SeqEvent_Touch", &p);
    flags |= force;
    return Field<int32_t>(seqEvent, SeqEvent_TriggerCount) > before;
}

bool ActivateEvent(UObject* seqEvent, AActor* originator, AActor* instigator, int32_t* indices, int count) {
    if (g_le2TouchRun && EngineBridge::Get().IsA(seqEvent, "SeqEvent_Touch") && !HandsOnInstigator(seqEvent)) return RunTouch(seqEvent, originator, instigator, indices, count);
    Parms::CheckActivate p{};
    p.InOriginator = originator;
    p.InInstigator = instigator;
    p.ActivateIndices = { count > 0 ? indices : nullptr, count, count };
    return EngineBridge::Get().Call(seqEvent, "CheckActivate", "SequenceEvent", &p) && p.ReturnValue != 0;
}

// ---- Saves: BioPlayerController.bKismetNoSave (0xB7C & 0x2000), what Kismet's "no save" uses ----------------------
bool ClientSaveBlock(bool on) {
    static UObject* s_pc = nullptr;
    static bool s_orig = false;
    EngineBridge& eb = EngineBridge::Get();
    UObject* pc = eb.PC();
    if (on) {
        if (!pc || !eb.IsA(pc, "BioPlayerController")) return false;
        if (pc != s_pc) { s_pc = pc; s_orig = (Field<uint32_t>(pc, BioPC_FlagsB7C) & BioPC_bKismetNoSave) != 0; }
        Field<uint32_t>(pc, BioPC_FlagsB7C) |= BioPC_bKismetNoSave;
        return true;
    }
    UObject* was = s_pc;
    s_pc = nullptr;
    if (!was || was != pc || !eb.IsLiveObject(was) || eb.IsPendingKill(was)) return false;   // that world is gone
    uint32_t& f = Field<uint32_t>(was, BioPC_FlagsB7C);
    f = s_orig ? (f | BioPC_bKismetNoSave) : (f & ~BioPC_bKismetNoSave);
    return true;
}

bool IsHubMap(const std::string& map) { return Lower(map).rfind("biop_nor", 0) == 0; }
int Difficulty() { return -1; }

// v0.19.11 (Track 3 item 8): BioSFHandler_BlackScreen as ME3's (SdkLayout: BlackScreen_*).
bool ReadBlackScreen(UObject* handler, float& alpha, int& mode) {
    EngineBridge& eb = EngineBridge::Get();
    alpha = 0.0f; mode = -1;
    if (!handler || !eb.IsLiveObject(handler) || !eb.IsA(handler, "BioSFHandler_BlackScreen")) return false;
    alpha = Field<float>(handler, BlackScreen_CurrentAlpha);
    mode = Field<uint8_t>(handler, BlackScreen_DisplayMode);
    // v0.19.13 (Cowork's WORKLIST_0400 Q4): a finished Show reads mode 0 (None) with m_CurrentAlpha 100 (a 0..100 scale in
    // 000375, not 0..1): the alpha decides; only a turn-off or fade-from-black in progress counts as going down.
    if (alpha > 1.5f) alpha /= 100.0f;
    return alpha > 0.5f && mode != 2 && mode != 4;
}
bool SetBlackScreen(UObject* handler, bool show) {
    EngineBridge& eb = EngineBridge::Get();
    if (!handler || !eb.IsLiveObject(handler)) return false;
    Parms::BlackScreenHide h{ 1u };
    return eb.Call(handler, show ? "Show" : "Hide", "BioSFHandler_BlackScreen", &h);   // Show takes the same one parameter
}

// v0.19.49 (me2-qa's 000624): a client sent damage reports while its player fired nothing, and its copy of Jacob cast
// Carnage on its own: a pawn whose AI we turned off (our bit in m_nEnabledFlags) was fighting again. SFXAI_NativeBase.
// EnableAI goes to 'Disabled' only when the flags change, and a later GotoState (a custom action's end, orders, Kismet)
// can take the controller out of it with our bit still set; nothing brought it back. Once a second, every such controller
// outside Disabled/Dying is switched off again the game's way (our bit cleared and set: PopState + GotoState('Disabled')).
// Pushed states (our casts' UsingPower on top of Disabled, custom actions, reactions) get 6 s to end first.
bool AiFireSkipOn();     // v0.21.327 (EngineBridgeGame.cpp)
void AiFireNameTick();
static void AIOffWatchTick() {   // v0.21.327: a FiringWeapon left on top of Disabled ends the game's way first (CancelAction, as SFXSeqAct_FireWeaponAt.CancelFire)
    static double s_lastMs = 0;
    static uint64_t s_epoch = 0;
    static std::unordered_map<AController*, double> s_since;   // first seen out of Disabled
    static std::unordered_map<std::string, int> s_logs;        // per pawn: lines written
    EngineBridge& eb = EngineBridge::Get();
    if (eb.WorldEpoch() != s_epoch) { s_epoch = eb.WorldEpoch(); s_since.clear(); }
    const double now = EngineBridge::NowMs();
    if (now - s_lastMs < 1000.0) return;
    s_lastMs = now;
    AiFireNameTick();
    if (!NetManager::Get().IsActive() || !eb.InGame()) { s_since.clear(); return; }
    std::unordered_map<AController*, double> seen;
    for (APawn* pawn : eb.CollectPawns()) {
        AController* ctrl = eb.ControllerOf(pawn);
        if (!ctrl || !eb.IsLiveObject(ctrl) || !eb.IsA(ctrl, "SFXAI_NativeBase")) continue;
        if (!(Field<int32_t>(ctrl, SFXAI_EnabledFlags) & AIRequester_Coop)) continue;
        const std::string state = StateOf(ctrl);
        if (state.empty() || state == "Disabled" || state == "Dying") continue;
        if (state == "None") {   // v0.19.50 (000627): enemy copies sit in no state at all and GotoState('Disabled') leaves them
            // there (5 tries each, every one `now None`); no state code runs in None, so they are left alone and named once
            int& n = s_logs[eb.NameWithNumber(pawn)];
            if (n == 0) {
                n = 5;
                char line[320];
                snprintf(line, sizeof(line), "PortGame (ME2): %s's AI is ours to keep off; its %s (%s) is in no state (flags 0x%x): left alone",
                         eb.NameWithNumber(pawn).c_str(), eb.NameWithNumber(ctrl).c_str(), eb.Name(eb.ClassOf(ctrl)), Field<int32_t>(ctrl, SFXAI_EnabledFlags));
                Log(line);
            }
            continue;
        }
        const bool waits = state.rfind("CustomAction", 0) == 0 || state == "UsingPower" || state == "Resurrecting" || state == "WaitingForAnimatedTransition";
        auto it = s_since.find(ctrl);
        const double since = it != s_since.end() ? it->second : now;
        seen[ctrl] = since;
        if (waits && now - since < 6000.0) continue;
        if (state == "FiringWeapon" && AiFireSkipOn() && NetManager::Get().IsClient() && eb.IsA(ctrl, "SFXAI_Core")) {   // the EnableAI pair below does nothing while Kismet's own bit is set (0x44)
            struct { int32_t nReason; } c{ 0 };
            eb.Call(ctrl, "CancelAction", "SFXAI_Core", &c);
        }
        Parms::EnableAI on{ 1u, AIRequester_Coop, 0 }, off{ 0u, AIRequester_Coop, 0 };
        eb.Call(ctrl, "EnableAI", "SFXAI_NativeBase", &on);
        eb.Call(ctrl, "EnableAI", "SFXAI_NativeBase", &off);
        const std::string after = StateOf(ctrl);
        seen.erase(ctrl);
        int& n = s_logs[eb.NameWithNumber(pawn)];
        if (n < 5) {
            ++n;
            char line[320];
            snprintf(line, sizeof(line), "PortGame (ME2): %s's AI is ours to keep off, but %s was in state %s (flags 0x%x, %.1f s): switched off again, now %s%s",
                     eb.NameWithNumber(pawn).c_str(), eb.NameWithNumber(ctrl).c_str(), state.c_str(), Field<int32_t>(ctrl, SFXAI_EnabledFlags),
                     (now - since) / 1000.0, after.c_str(), after == "Disabled" ? "" : " (STILL NOT DISABLED)");
            Log(line);
        }
    }
    s_since.swap(seen);
}

// v0.19.57 (QA 000658: a `goto` 1915 units from Jacob's room set BioH_Leading_01 to should load no, and 2 s later the game
// crashed in the power wheel's handler with no PlayerController, +0xbe3e7a): the level holding the pawn we play is never let
// go while we play it (as PortSquad::KeepBodyLevelsShown does for ME1's bodies); it is asked back at once, each time the
// game lets go of it. v0.19.59 (000662: the same crash with no line at all: after the move no tick of ours ran again) also
// from inside the game's BioTriggerStream.Touch/UnTouch of our pawn (native-called events: DoTouch sets the trigger's
// streaming state at once), so it is asked back in the same call. The first 20 per world are logged. Returns the level's
// state for the watch line.
static std::string KeepPossessedLevel(APawn* me, const std::string& why) {
    EngineBridge& eb = EngineBridge::Get();
    std::string path = eb.FullPath(me, 4);
    const std::string pkg = path.substr(0, path.find('.'));
    std::string level = pkg + ": not a streaming level here";
    UObject* wi = eb.WorldInfo();
    if (!wi) return level;
    auto& levels = Field<TArray<UObject*>>(wi, WorldInfo_StreamingLevels);
    for (int i = 0; levels.Data && i < levels.Count && i < 1024; ++i) {
        UObject* ls = levels.Data[i];
        if (!ls || eb.FNameToString(Field<FNameRaw>(ls, LevelStreaming_PackageName)) != pkg) continue;
        const uint32_t f = Field<uint32_t>(ls, LevelStreaming_Flags);
        level = pkg + ": loaded " + (Field<UObject*>(ls, LevelStreaming_LoadedLevel) ? "yes" : "NO") + ", shown " +
                ((f & LevelStreaming_bIsVisible) ? "yes" : "NO") + ", should load " + ((f & LevelStreaming_bShouldBeLoaded) ? "yes" : "no") +
                ", should show " + ((f & LevelStreaming_bShouldBeVisible) ? "yes" : "no");
        if (!(f & LevelStreaming_bShouldBeLoaded) || !(f & LevelStreaming_bShouldBeVisible)) {
            static int s_keeps = 0;
            static uint64_t s_keepEpoch = 0;
            if (s_keepEpoch != eb.WorldEpoch()) { s_keepEpoch = eb.WorldEpoch(); s_keeps = 0; }
            Parms::UpdateLevelStreaming u{ Field<FNameRaw>(ls, LevelStreaming_PackageName), 1u, 1u, 0u };
            UObject* kpc = eb.PC();
            const bool called = kpc && eb.Call(kpc, "ClientUpdateLevelStreamingStatus", "PlayerController", &u);
            if (++s_keeps <= 20)
                Log("PortGame (ME2): our game let go of " + pkg + ", the level of the " + eb.NameWithNumber(me) + " we play (" + why + "); asked back: " +
                    (called ? "OK" : "FAILED") + ", now should load " + ((Field<uint32_t>(ls, LevelStreaming_Flags) & LevelStreaming_bShouldBeLoaded) ? "yes" : "no") +
                    " (" + std::to_string(s_keeps) + " in this world)");
        }
        break;
    }
    return level;
}

// v0.21.5: PortSquad's hub grace (a played squadmate out of the pawn list) asks through the same keep
std::string KeepPossessedLevelLE2(APawn* me, const std::string& why) { return KeepPossessedLevel(me, why); }

// v0.21.251 (E4117-4, ME3's client crash when a claimed squadmate's level unloaded): when something other than our own pawn's
// touch lets go of the level (Kismet, the Shepard copy), the watch asked it back up to 250 ms later. Now at the end of every
// tick too. The level is found by pointer (the pawn's Outer), so a tick where nothing is wrong builds no strings.
void KeepPossessedLevelTickEnd() {
    APawn* me = NetManager::Get().IsClient() ? PortSquad::Get().PossessedPawn() : nullptr;
    if (!me) return;
    EngineBridge& eb = EngineBridge::Get();
    UObject* wi = eb.WorldInfo();
    if (!wi || !eb.IsLiveObject(me) || eb.IsPendingKill(me)) return;
    UObject* home = Field<UObject*>(me, Object_Outer);
    auto& levels = Field<TArray<UObject*>>(wi, WorldInfo_StreamingLevels);
    if (!home || !levels.Data) return;
    for (int i = 0; i < levels.Count && i < 1024; ++i) {
        UObject* ls = levels.Data[i];
        if (!ls || Field<UObject*>(ls, LevelStreaming_LoadedLevel) != home) continue;
        const uint32_t both = LevelStreaming_bShouldBeLoaded | LevelStreaming_bShouldBeVisible;
        if ((Field<uint32_t>(ls, LevelStreaming_Flags) & both) != both) KeepPossessedLevel(me, "the end of our tick");
        return;
    }
}

// v0.21.12 (me2-qa 001412/001440: once the galaxy map had unloaded the level of the squadmate we handed back for it, no ask by
// name loaded it again, and a re-claim of the same squadmate found nothing to take): PortSquad names that level at the hand-back,
// and it is held as the keep above holds a played squadmate's: asked back inside every stream trigger's Touch/UnTouch and on
// every tick whenever the game lets go of it, so it never unloads while the map is open. Cleared (empty) once the squadmate is
// ours again, another is claimed, or the take-back gives up.
static std::string s_holdPkg;
static uint64_t s_holdEpoch = 0;
static int s_holdAsks = 0;
static void KeepHeldLevel(const char* why) {
    if (s_holdPkg.empty()) return;
    EngineBridge& eb = EngineBridge::Get();
    if (s_holdEpoch != eb.WorldEpoch()) { s_holdPkg.clear(); return; }
    UObject* wi = eb.WorldInfo();
    if (!wi) return;
    auto& levels = Field<TArray<UObject*>>(wi, WorldInfo_StreamingLevels);
    for (int i = 0; levels.Data && i < levels.Count && i < 1024; ++i) {
        UObject* ls = levels.Data[i];
        if (!ls || eb.FNameToString(Field<FNameRaw>(ls, LevelStreaming_PackageName)) != s_holdPkg) continue;
        const uint32_t f = Field<uint32_t>(ls, LevelStreaming_Flags);
        if ((f & LevelStreaming_bShouldBeLoaded) && (f & LevelStreaming_bShouldBeVisible)) return;
        Parms::UpdateLevelStreaming u{ Field<FNameRaw>(ls, LevelStreaming_PackageName), 1u, 1u, 0u };
        UObject* kpc = eb.PC();
        const bool called = kpc && eb.Call(kpc, "ClientUpdateLevelStreamingStatus", "PlayerController", &u);
        if (++s_holdAsks <= 20)
            Log("PortGame (ME2): our game let go of " + s_holdPkg + ", held for our squadmate through the galaxy map (" + why + "; loaded " +
                (Field<UObject*>(ls, LevelStreaming_LoadedLevel) ? "yes" : "NO") + "); asked back: " + (called ? "OK" : "FAILED") + ", now should load " +
                ((Field<uint32_t>(ls, LevelStreaming_Flags) & LevelStreaming_bShouldBeLoaded) ? "yes" : "no") + " (" + std::to_string(s_holdAsks) + ")");
        return;
    }
}
void HoldLevelLE2(const std::string& pkg, const std::string& why) {
    if (pkg == s_holdPkg) return;
    if (!s_holdPkg.empty() || !pkg.empty())
        Log("PortGame (ME2): " + (pkg.empty() ? "no longer holding " + s_holdPkg : "holding " + pkg + " loaded") + " (" + why + ")");
    s_holdPkg = pkg;
    s_holdEpoch = EngineBridge::Get().WorldEpoch();
    s_holdAsks = 0;
    KeepHeldLevel("the hand-back");
}
} // namespace PortGame
namespace LevelKeepLE2 {
using namespace Sdk;
std::atomic<uint32_t> g_touchName{0xFFFFFFFFu}, g_untouchName{0xFFFFFFFFu};
std::atomic<void*> g_triggerClass{nullptr};
// The detour, after a Touch/UnTouch event ran (game thread).
void AfterEvent(UObject* object, const FNameRaw& fname, void* parms) {
    if (!parms || Field<void*>(object, Object_Class) != g_triggerClass.load(std::memory_order_relaxed)) return;
    const bool touch = fname.Index == g_touchName.load(std::memory_order_relaxed);
    PortGame::KeepHeldLevel(touch ? "a stream trigger's Touch" : "a stream trigger's UnTouch");   // v0.21.12
    APawn* me = NetManager::Get().IsClient() ? PortSquad::Get().PossessedPawn() : nullptr;
    if (!me || *static_cast<UObject**>(parms) != me) return;
    EngineBridge& eb = EngineBridge::Get();
    const std::string level = PortGame::KeepPossessedLevel(me, std::string(touch ? "touched " : "left ") + eb.NameWithNumber(object));
    static int s_lines = 0;
    static uint64_t s_epoch = 0;
    if (s_epoch != eb.WorldEpoch()) { s_epoch = eb.WorldEpoch(); s_lines = 0; }
    if (++s_lines <= 40) Log("PortGame (ME2): our " + eb.NameWithNumber(me) + (touch ? " touched " : " left ") + eb.NameWithNumber(object) + "; " + level);
}
// ProbeTick: the names and class it compares (once found, kept).
// v0.19.133: our pawn's held-back stream-trigger events, first and last per trigger
struct HeldEvent { UObject* trigger = nullptr; bool firstTouch = false, lastTouch = false; Parms::TouchEvent touch{}; APawn* pawn = nullptr; };
static std::vector<HeldEvent> s_held;
static uint64_t s_heldEpoch = 0;
static int s_holdLogs = 0;
static double s_firstHeldMs = 0;   // v0.19.135: a hold lasts 30 s at most
static double s_noHoldUntilMs = 0;   // v0.21.75: StopHolding

// v0.21.75 (me2-qa 002337: our pawn fell through a floor its held trigger would have shown): the levels a held trigger's states show
// that aren't shown here now, for the log (which state the trigger would pick isn't worked out here)
static std::string NotShownHere(UObject* trigger) {
    EngineBridge& eb = EngineBridge::Get();
    UObject* wi = eb.WorldInfo();
    if (!wi) return {};
    std::vector<std::string> shown;
    auto& levels = Field<TArray<UObject*>>(wi, WorldInfo_StreamingLevels);
    for (int i = 0; levels.Data && i < levels.Count && i < 1024; ++i)
        if (UObject* ls = levels.Data[i]; ls && (Field<uint32_t>(ls, LevelStreaming_Flags) & LevelStreaming_bIsVisible))
            shown.push_back(eb.FNameToString(Field<FNameRaw>(ls, LevelStreaming_PackageName)));
    std::string out;
    auto& states = Field<TArray<uint8_t>>(trigger, BioTriggerStream_StreamingStates);
    for (int i = 0; states.Data && i < states.Count && i < 16 && out.size() < 400; ++i) {
        uint8_t* st = states.Data + static_cast<size_t>(i) * BioStreamingState_Size;
        auto& names = *reinterpret_cast<TArray<FNameRaw>*>(st + BioStreamingState_VisibleChunkNames);
        std::string miss;
        for (int k = 0; names.Data && k < names.Count && k < 64; ++k) {
            const std::string n = eb.FNameToString(names.Data[k]);
            if (n.empty() || n == "None") continue;
            bool have = false;
            for (const std::string& s : shown) have = have || _stricmp(s.c_str(), n.c_str()) == 0;
            if (!have) miss += (miss.empty() ? "" : " ") + n;
        }
        if (!miss.empty()) out += (out.empty() ? "" : "; ") + std::string("state ") + eb.FNameToString(*reinterpret_cast<FNameRaw*>(st + BioStreamingState_StateName)) + ": " + miss;
    }
    return out;
}

// v0.21.348 (E4818-1, RUNT 004818): the debriefing after the Collectors' attack needs the CIC's rooms here, and they come as our copy of the host's
// Shepard leaves the trigger it stood in, when we have our squadmate back. From the attack to the end of that debriefing his copy streams as up to .341
static double s_attackMs = 0;
static uint64_t s_attackEpoch = 0;
static void AttackStoryTick() {
    if (JokerWatchLE2::Active()) { s_attackMs = EngineBridge::NowMs(); s_attackEpoch = EngineBridge::Get().WorldEpoch(); }
    else if (PortScenes::Get().DebriefHereLE2()) s_attackMs = 0;   // from here the debriefing itself says how long
}
static bool AttackStory() {
    return JokerWatchLE2::Active() || PortScenes::Get().DebriefHereLE2() ||
           (s_attackMs > 0 && s_attackEpoch == EngineBridge::Get().WorldEpoch() && EngineBridge::NowMs() - s_attackMs < 30000.0);
}
bool HoldTriggerEvent(UObject* object, const FNameRaw& fname, void* parms) {
    if (!parms || Field<void*>(object, Object_Class) != g_triggerClass.load(std::memory_order_relaxed)) return false;
    if (!NetManager::Get().IsClient()) return false;
    // v0.21.340 (E4733-1, RUNT 004733): a load destroys our PlayerController and frees it before our next tick; a trigger event in between read it here
    // (EngineBridge::PlayerPawn) and crashed. Without one there is nothing of ours to hold
    if (UObject* pc = EngineBridge::Get().PC(); !pc || !EngineBridge::Get().IsLiveObject(pc) || !EngineBridge::Get().IsA(pc, "PlayerController")) return false;
    // v0.21.216 (me2-qa 003914): our copy of the host's Shepard, moved by our own scene: the scene's places aren't a player's walk. Not
    // run later: a trigger he left stays its tier's current one until another's DoTouch replaces it (v0.21.198)
    // Any other scene on our screen (me2-qa 003915, Exp1Lvl4's opening: BioD_Exp1Lvl4_Stage1_1 went 0-4 s after our mirror took his
    // collision off at the scene's place (0 0 0), and the scene's own end with it): only what he leaves
    if (APawn* shep = PortSquad::Get().LocalShepard(); shep && *static_cast<UObject**>(parms) == shep) {
        const bool leaves = fname.Index == g_untouchName.load(std::memory_order_relaxed);
        const bool part = PortScenes::Get().ShepardCopyInOurScene();
        const bool watch = JokerWatchLE2::NoStreaming();   // v0.21.309
        // v0.21.345 (E483-1, me2-qa RUNT2 000483): on the Normandy the host walked on the CIC deck and his copy's triggers took the crew deck
        // away from under a client's Jacob (and the CIC's own Jacob level moved him to his station): our own squadmate's walk streams for us
        const bool ours = PortSquad::Get().PossessedPawn() && PortGame::IsHubMap(EngineBridge::Get().MapName()) && !AttackStory();
        if (part || watch || ours || (leaves && PortGame::IsCinematicMode(EngineBridge::Get().CurrentGameMode()))) {
            static int s_copyLogs = 0;
            static uint64_t s_copyEpoch = 0;
            if (s_copyEpoch != EngineBridge::Get().WorldEpoch()) { s_copyEpoch = EngineBridge::Get().WorldEpoch(); s_copyLogs = 0; }
            if (s_copyLogs++ < 20)
                Log("PortGame (ME2): our copy of the host's Shepard " + std::string(leaves ? "left " : "entered ") + EngineBridge::Get().NameWithNumber(object) +
                    (part ? " in our own scene" : ours ? " while we walk the ship as our own squadmate" : watch ? " while we watch the host's scene" : " while a scene plays here") + ": no streaming for it");
            return true;
        }
        // v0.21.220 (me2-qa 003924/003935: the levels under Exp1Lvl4's start went within 0.3 s of the scene's end, by nothing we log)
        static int s_passLogs = 0;
        static uint64_t s_passEpoch = 0;
        if (s_passEpoch != EngineBridge::Get().WorldEpoch()) { s_passEpoch = EngineBridge::Get().WorldEpoch(); s_passLogs = 0; }
        if (s_passLogs++ < 20)
            Log("PortGame (ME2): our copy of the host's Shepard " + std::string(leaves ? "left " : "entered ") + EngineBridge::Get().NameWithNumber(object) +
                (EngineBridge::Get().PlayerPawn() == shep ? ", our PC's pawn" : ", not our PC's pawn") + ": let through");
    }
    APawn* me = PortSquad::Get().PossessedPawn();
    if (!me || *static_cast<UObject**>(parms) != me || !PortScenes::Get().KeepingSceneLevels()) return false;
    if (EngineBridge::NowMs() < s_noHoldUntilMs) return false;   // v0.21.75
    EngineBridge& eb = EngineBridge::Get();
    if (s_heldEpoch != eb.WorldEpoch()) { s_heldEpoch = eb.WorldEpoch(); s_held.clear(); s_holdLogs = 0; }
    const bool touch = fname.Index == g_touchName.load(std::memory_order_relaxed);
    HeldEvent* h = nullptr;
    for (HeldEvent& e : s_held) if (e.trigger == object) h = &e;
    if (s_held.empty()) s_firstHeldMs = EngineBridge::NowMs();
    if (!h) {
        if (s_held.size() >= 32) return false;
        s_held.push_back(HeldEvent{ object, touch, touch, {}, me });
        h = &s_held.back();
    }
    h->lastTouch = touch;
    if (touch) h->touch = *static_cast<const Parms::TouchEvent*>(parms);
    if (s_holdLogs < 20) {
        ++s_holdLogs;
        Log("PortGame (ME2): our " + eb.NameWithNumber(me) + (touch ? " entered " : " left ") + eb.NameWithNumber(object) +
            " while a level is kept for a scene here: held back, run when the scene is over");
        if (touch)
            if (const std::string miss = NotShownHere(object); !miss.empty())
                Log("PortGame (ME2): " + eb.NameWithNumber(object) + " would show levels that aren't shown here: " + miss);
    }
    return true;
}

void ReplayTick() {
    // v0.19.135 (001002/001004: no `run now` line ever; a keep that outlives its scene held our streaming): run them when the keep is
    // over, or 30 s after the first one was held, whichever comes first
    if (s_held.empty()) return;
    EngineBridge& eb0 = EngineBridge::Get();
    const bool keeping = PortScenes::Get().KeepingSceneLevels();
    const bool stopped = EngineBridge::NowMs() < s_noHoldUntilMs;   // v0.21.75
    // v0.21.196 (me2-qa 003677, 003672: Liara's office not shown here for 72 s of her talk): the story took our Miranda back 0.3 s after
    // three of her trigger events were held; run 10 s later, they did nothing: BioTriggerStream.Touch/UnTouch (SFXGame.txt #21863, #21867)
    // stream only for a pawn whose IsPlayerPawn() is true. After a hand-back our PlayerController plays the Shepard copy, which has no
    // collision and touches nothing itself, so a trigger our squadmate entered is run by DoTouch, the part of Touch that
    // IsPlayerPawn() guards. v0.21.198 (me2-qa 003688: .196 ran DoUntouch for the copy too and ended Liara's talk here): the native
    // DoUntouch (MassEffect2.exe+0xaf79f0) looks at the pawn's Location: the copy still stood outside every trigger there, so it dropped
    // BioTriggerStream_16's levels, the talk's own with them. DoTouch (+0xaec310) takes no pawn or place and replaces its tier's
    // current trigger itself, so a trigger she left needs nothing. We watch the host's story then, whose own triggers have already run, so they wait
    // only until the host's ops due here have started (kOpStartDelayMs 1.5 s), not until 10 s after the kept scene
    APawn* const plays = eb0.PlayerPawn();
    const bool handedBack = plays && s_held.front().pawn && plays != s_held.front().pawn && EngineBridge::NowMs() - s_firstHeldMs > 2500.0;
    if (keeping && !stopped && !handedBack && EngineBridge::NowMs() - s_firstHeldMs < 30000.0) return;
    if (keeping && !stopped)
        Log(handedBack ? "PortGame (ME2): our squadmate was handed back: its held stream-trigger events run now although a level is still kept"
                       : "PortGame (ME2): our held stream-trigger events have waited 30 s; run now although a level is still kept");
    EngineBridge& eb = EngineBridge::Get();
    std::vector<HeldEvent> held;
    held.swap(s_held);
    if (s_heldEpoch != eb.WorldEpoch()) return;   // they went with the old world
    for (HeldEvent& h : held) {
        // v0.19.136 (001009: the 30 s run met no possessed pawn, our squadmate lent to the story, and dropped them silently): the
        // pawn that was held, whoever plays it now
        APawn* me = h.pawn;
        if (!me || !eb.IsLiveObject(me) || eb.IsPendingKill(me) || !h.trigger || !eb.IsLiveObject(h.trigger) || eb.IsPendingKill(h.trigger)) {
            Log("PortGame (ME2): a held stream-trigger event is gone with its pawn or trigger; not run");
            continue;
        }
        if (h.firstTouch && !h.lastTouch) {   // entered and left again while held: nothing for the trigger to know
            Log("PortGame (ME2): our " + eb.NameWithNumber(me) + " entered and left " + eb.NameWithNumber(h.trigger) + " while held: nothing to run");
            continue;
        }
        bool ok = false;
        if (h.lastTouch) { h.touch.Other = me; ok = eb.Call(h.trigger, "Touch", "Actor", &h.touch); }
        else { Parms::UnTouchEvent u{ me }; ok = eb.Call(h.trigger, "UnTouch", "Actor", &u); }
        std::string forPlayer;   // v0.21.196
        if (plays && plays != me && eb.IsLiveObject(plays)) {
            UObject* tier = Field<UObject*>(h.trigger, BioTriggerStream_TierInfo);
            const uint32_t tf = tier && eb.IsLiveObject(tier) ? Field<uint32_t>(tier, BioTierInfo_Flags) : 0;
            if ((tf & BioTierInfo_Enabled) && !(tf & BioTierInfo_IsGlobal)) {
                forPlayer = "; we play " + eb.NameWithNumber(plays) + " now: " + (!h.lastTouch ? "its levels are left as they are" :
                            eb.Call(h.trigger, "DoTouch", "BioTriggerStream", nullptr) ? "its levels streamed for it: OK" : "its levels streamed for it: FAILED");
            } else forPlayer = "; we play " + eb.NameWithNumber(plays) + " now; the trigger's tier is off or global: nothing streamed";
        }
        Log("PortGame (ME2): " + std::string(stopped ? "no longer held" : !keeping ? "the scene is over" : handedBack ? "handed back" : "after 30 s") + ": our " +
            eb.NameWithNumber(me) + (h.lastTouch ? " entering " : " leaving ") + eb.NameWithNumber(h.trigger) + " run now: " + (ok ? "OK" : "FAILED") + forPlayer);
    }
}

void StopHolding(const char* why) {
    s_noHoldUntilMs = EngineBridge::NowMs() + 15000.0;
    if (!s_held.empty()) Log("PortGame (ME2): " + std::to_string(s_held.size()) + " held stream trigger(s) run now and none held for 15 s: " + why);
    ReplayTick();
}

std::string TouchTriggersAround(APawn* me) {
    EngineBridge& eb = EngineBridge::Get();
    void* cls = g_triggerClass.load();
    TArray<UObject*>* objs = eb.GObjects();
    std::vector<UObject*> around;
    if (!me || !eb.IsLiveObject(me) || eb.PlayerPawn() != me) return {};
    for (int i = 0; cls && objs && objs->Data && i < objs->Count; ++i) {   // listed first: a Touch can load levels
        UObject* o = objs->Data[i];
        if (!o || Field<void*>(o, Object_Class) != cls || eb.IsPendingKill(o) || strncmp(eb.Name(o), "Default__", 9) == 0) continue;
        Parms::VolumeEncompasses en{ me, 0u };
        if (eb.Call(o, "Encompasses", "Volume", &en) && (en.ReturnValue & 1)) around.push_back(o);
    }
    std::string names;
    const FVector at = eb.Location(me);
    for (UObject* o : around) {
        if (!eb.IsLiveObject(o)) continue;
        Parms::TouchEvent t{};
        t.Other = me;
        t.HitLocation = { at.X, at.Y, at.Z };
        t.HitNormal = { at.X, at.Y, at.Z };
        names += (names.empty() ? "" : " ") + eb.NameWithNumber(o) + (eb.Call(o, "Touch", "Actor", &t) ? "" : "(FAILED)");
    }
    return names;
}

static void Resolve() {
    EngineBridge& eb = EngineBridge::Get();
    static double s_nextMs = 0;
    if (g_touchName.load() != 0xFFFFFFFFu && g_untouchName.load() != 0xFFFFFFFFu && g_triggerClass.load()) return;
    if (EngineBridge::NowMs() < s_nextMs) return;
    s_nextMs = EngineBridge::NowMs() + 2000.0;
    FNameRaw n{};
    if (g_touchName.load() == 0xFFFFFFFFu && eb.FindName("Touch", n)) g_touchName.store(n.Index);
    if (g_untouchName.load() == 0xFFFFFFFFu && eb.FindName("UnTouch", n)) g_untouchName.store(n.Index);
    if (!g_triggerClass.load()) g_triggerClass.store(eb.FindClass("BioTriggerStream"));
}
} // namespace LevelKeepLE2
namespace PortGame {

// v0.19.53 (the 3 Nov session's crash at 21:11:01, MassEffect2.exe+0x94a464: the engine read GEngine.GamePlayers[0].Actor
// (UPlayer+0x68) = null, then PlayerController.PlayerInput (+0x6F8), while the client rode the Normandy elevator as Legion;
// its last line was a door 6 s before). What our possessed squadmate's level and our PlayerController do around such a ride
// is logged on every change (4 times a second while we play a squadmate): the level's streaming flags, whether our
// PlayerController still has that pawn and its PlayerInput, and the game mode.
// v0.21.126 (the 15 Dec people session, ME2 #3: "Player 2 saw weapon select screens and had to manually clear"): after a client's
// confirm, its own pre-mission chain shows Powers, then Squad Weapons (BioP_PrsCvA.txt Show_Squad_Level_Weapons: SFXSeqAct_ChooseLoadout_0
// after SFXSeqAct_ShowCharacterRecordGUI_0). A client's weapons are the co-op squad menu's (benches off for clients, as its lockers:
// PortKismet::LockerBlockTick), so its Squad Weapons screen is closed 1 s after it opens, as its Exit does (SFXGame.txt #29251
// CharacterMenuHandler(false): m_bFinished; Update hides the menu and fires Out, the chain goes on). The Powers screen stays
// (talent points at the launch, the user's decision of 6 Nov).
// v0.21.154 (me2-qa 003325, N7Spdr3: the client sat in its own Powers screen through the whole fight; the recipe's late Escape closed
// it at 11:39:37, we closed the Squad Weapons screen after it, and the routine's "Don't let Shepard move" (BioP_N7Spdr3.txt
// Sequence_693.BioSeqAct_BioToggleCinematicMode_1) left us in Cinematic: its "Restore player control" (_0) comes only after the
// arrival matinee SeqAct_Interp_0, which had played and ended here 7 minutes before. STUCK cinematic, no HUD, a fixed camera to the end):
// after our own Squad Weapons close in a mission, for 60 s: a Cinematic game mode here for 5 s, the host in play (StateNet mode None),
// no cinematic of ours playing -> the routine's leftover cleared as a conversation's (SetCinematicMode(false), DisableMode). Up to 3 tries.
static double s_lateChainFromMs = 0, s_lateChainCineMs = 0;
static int s_lateChainTries = 0;
// v0.21.155 (me2-qa 003330, N7Mmnt4: after the recipe's late Escape our routine went on past Squad Weapons, its SeqAct_Interp_0 played, and
// its end (BioP_N7mmnt4.txt Main_Sequence.SequenceReference_0 'LevelLoadedFinished' -> SeqAct_ActivateRemoteEvent_4, re_LevelStartupFinished)
// fired the level's start a second time here, 7 minutes after the host's (replayed here at 12:40:47): Setup, the countdown, Combat_Encounter_1's
// SpawnEnemies all 'host 1, here 2', three 10 s stalls, hidden enemies). ActivateRemoteEvent is native in ME2 (no script Activated: the skip
// table can't see it), so each of our re_LevelStartupFinished events that has fired already is capped at its count (MaxTriggerCount) for 60 s
// when we close our own Squad Weapons screen in a mission: a first startup (count 0, ours before the host's) is never capped.
struct StartupCap { UObject* evt; int32_t oldMax; };
static std::vector<StartupCap> s_startupCaps;
static double s_startupCapMs = 0;

static void StartupCapRestore(const char* why) {
    EngineBridge& eb = EngineBridge::Get();
    int n = 0;
    for (const StartupCap& c : s_startupCaps)
        if (c.evt && eb.IsLiveObject(c.evt) && eb.IsA(c.evt, "SeqEvent_RemoteEvent")) { Field<int32_t>(c.evt, SeqEvent_MaxTriggerCount) = c.oldMax; ++n; }
    if (!s_startupCaps.empty()) Log("PortGame (ME2): our start-event cap lifted (" + std::to_string(n) + " event(s)): " + why);
    s_startupCaps.clear();
    s_startupCapMs = 0;
}

static void StartupCapArm(double now) {
    EngineBridge& eb = EngineBridge::Get();
    if (!s_startupCaps.empty()) StartupCapRestore("capped again");
    UClass* cls = eb.FindClass("SeqEvent_RemoteEvent");
    UClass* act = eb.FindClass("SeqAct_ActivateRemoteEvent");
    TArray<UObject*>* objs = eb.GObjects();
    if (!cls || !objs || !objs->Data) return;
    // v0.21.157 (me2-qa 003335: re_PlayIntroCine, the persistent level's other start event (BioP_N7mmnt4.txt Main_Sequence
    // .SeqAct_ActivateRemoteEvent_0), ran a second time here too: 'host 1, here 2' on Combat_Encounter_1's SpawnEnemies): every event
    // named by an ActivateRemoteEvent at the top of the map's own Main_Sequence (the level's start, outside the routine), plus
    // re_LevelStartupFinished
    std::vector<uint64_t> names;
    FNameRaw lsf{};
    if (eb.FindName("re_LevelStartupFinished", lsf)) names.push_back((static_cast<uint64_t>(static_cast<uint32_t>(lsf.Number)) << 32) | lsf.Index);
    const std::string top = eb.MapName() + ".TheWorld.PersistentLevel.Main_Sequence.";
    for (int i = 0; act && i < objs->Count; ++i) {
        UObject* o = objs->Data[i];
        if (!o || !eb.IsA(o, act) || strncmp(eb.Name(o), "Default__", 9) == 0) continue;
        const std::string path = eb.FullPath(o, 8);
        if (_strnicmp(path.c_str(), top.c_str(), top.size()) != 0 || path.find('.', top.size()) != std::string::npos) continue;
        const FNameRaw en = Field<FNameRaw>(o, SeqActRemote_EventName);
        const uint64_t k = (static_cast<uint64_t>(static_cast<uint32_t>(en.Number)) << 32) | en.Index;
        if (std::find(names.begin(), names.end(), k) == names.end()) names.push_back(k);
    }
    if (names.empty()) return;
    std::string list;
    for (int i = 0; i < objs->Count; ++i) {
        UObject* o = objs->Data[i];
        if (!o || !eb.IsA(o, cls) || strncmp(eb.Name(o), "Default__", 9) == 0) continue;
        const FNameRaw en = Field<FNameRaw>(o, SeqEvtRemote_EventName);
        const uint64_t k = (static_cast<uint64_t>(static_cast<uint32_t>(en.Number)) << 32) | en.Index;
        if (std::find(names.begin(), names.end(), k) == names.end()) continue;
        const int32_t count = Field<int32_t>(o, SeqEvent_TriggerCount);
        if (count < 1) continue;
        int32_t& mx = Field<int32_t>(o, SeqEvent_MaxTriggerCount);
        s_startupCaps.push_back({ o, mx });
        mx = count;
        if (list.size() < 600) list += (list.empty() ? "" : ", ") + eb.FullPath(o, 4) + " " + eb.FNameToString(en) + " (count " + std::to_string(count) + ")";
    }
    if (s_startupCaps.empty()) return;
    s_startupCapMs = now;
    Log("PortGame (ME2): our own pre-mission routine goes on after the level has started here: the level's start events capped at their counts for 60 s, "
        "so the routine's end doesn't start the level again: " + list);
}

static void StartupCapTick(double now) {
    if (s_startupCapMs <= 0) return;
    if (!NetManager::Get().IsActive() || !EngineBridge::Get().InGame()) { s_startupCaps.clear(); s_startupCapMs = 0; return; }
    if (now - s_startupCapMs > 60000.0) StartupCapRestore("60 s after our Squad Weapons close");
}

static void LateChainArm(double now) { s_lateChainFromMs = now; s_lateChainCineMs = 0; s_lateChainTries = 0; StartupCapArm(now); }

static void LateChainTick(double now) {
    if (s_lateChainFromMs <= 0) return;
    EngineBridge& eb = EngineBridge::Get();
    NetManager& net = NetManager::Get();
    if (!net.IsActive() || !net.IsClient() || !eb.InGame() || now - s_lateChainFromMs > 60000.0 || s_lateChainTries >= 3) { s_lateChainFromMs = 0; return; }
    const int mode = eb.CurrentGameMode();
    if (!PortGame::IsCinematicMode(mode)) { s_lateChainCineMs = 0; return; }
    if (s_lateChainCineMs <= 0) s_lateChainCineMs = now;
    if (now - s_lateChainCineMs < 5000.0 * (s_lateChainTries + 1)) return;
    int32_t hm[3] = { 0, 0, 0 };
    if (!StateNet::PeerValue(kSlotHost, "mode.player1", StateNet::Field::Mode, hm) || hm[0] != 0) return;   // the host isn't in play
    std::string ours;
    if (PortScenes::Get().OurCinematicPlaying(&ours)) return;
    ++s_lateChainTries;
    std::string how;
    const bool ok = PortGame::ClearConversationLeftovers(how);
    Log("PortGame (ME2): Cinematic game mode " + std::to_string(static_cast<int>((now - s_lateChainFromMs) / 1000.0)) + " s after we closed our own Squad "
        "Weapons screen, the host in play, no cinematic of ours: our pre-mission routine's leftover " + (ok ? "cleared (" : "clearing FAILED (") + how +
        "); game mode now " + PortGame::ModeName(eb.CurrentGameMode()) + " (try " + std::to_string(s_lateChainTries) + ")");
    if (!PortGame::IsCinematicMode(eb.CurrentGameMode())) s_lateChainFromMs = 0;
}

// v0.21.216 (me2-qa 003915, Exp1Lvl4: our own opening scene's level went and came back while it played, so its end never ran here:
// Cinematic, no control, for the rest of the run): a mission's Cinematic mode here for 10 s with the host in play and no cinematic
// of ours playing is cleared as above, up to 3 tries in a world, also when no Squad Weapons screen came before it
static void StrandedCinematicTick(double now) {
    static double s_sinceMs = 0;
    static int s_tries = 0;
    static uint64_t s_epoch = 0;
    EngineBridge& eb = EngineBridge::Get();
    NetManager& net = NetManager::Get();
    if (s_epoch != eb.WorldEpoch()) { s_epoch = eb.WorldEpoch(); s_sinceMs = 0; s_tries = 0; }
    if (s_lateChainFromMs > 0 || s_tries >= 3 || !net.IsActive() || !net.IsClient() || !net.IsHandshaken() || !eb.InGame() || !eb.WorldSettled() ||
        !(eb.InMission() || PortGame::SoloCombatMap()) || eb.CurrentGameMode() != 6) { s_sinceMs = 0; return; }
    int32_t hm[3] = { 0, 0, 0 };
    if (!StateNet::PeerValue(kSlotHost, "mode.player1", StateNet::Field::Mode, hm) || hm[0] != 0 || PortScenes::Get().OurCinematicPlaying(nullptr)) { s_sinceMs = 0; return; }
    if (s_sinceMs <= 0) s_sinceMs = now;
    if (now - s_sinceMs < 10000.0) return;
    ++s_tries;
    s_sinceMs = 0;
    std::string how;
    const bool ok = PortGame::ClearConversationLeftovers(how);
    Log("PortGame (ME2): Cinematic game mode for 10 s with the host in play and no cinematic of ours playing: a scene here lost its end; " +
        std::string(ok ? "cleared (" : "clearing FAILED (") + how + "); game mode now " + PortGame::ModeName(eb.CurrentGameMode()) + " (try " + std::to_string(s_tries) + ")");
}

static void ClientLoadoutCloseTick() {
    static double s_lastMs = 0;
    static UObject* s_op = nullptr;
    static double s_sinceMs = 0;
    const double now = EngineBridge::NowMs();
    if (now - s_lastMs < 500.0) return;
    s_lastMs = now;
    EngineBridge& eb = EngineBridge::Get();
    NetManager& net = NetManager::Get();
    if (!net.IsActive() || !net.IsClient() || !net.IsHandshaken() || !eb.InGame()) { s_op = nullptr; return; }
    UClass* cls = eb.FindClass("SFXSeqAct_ChooseLoadout");
    TArray<UObject*>* objs = eb.GObjects();
    if (!cls || !objs || !objs->Data) return;
    UObject* active = nullptr;
    ClassScan ops(cls);   // v0.21.253
    for (int i = 0; i < objs->Count && !active; ++i) {
        UObject* o = objs->Data[i];
        if (!o || !ops.Is(o) || strncmp(eb.Name(o), "Default__", 9) == 0) continue;
        if (Field<uint32_t>(o, SeqOp_Flags) & 0x1u) active = o;   // bActive: its menu is up
    }
    if (!active) { s_op = nullptr; return; }
    if (active != s_op) { s_op = active; s_sinceMs = now; return; }
    if (now - s_sinceMs < 1000.0) return;
    Parms::ChooseLoadoutMenu p{ 0u, 0 };
    const bool ok = eb.Call(active, "CharacterMenuHandler", "SFXSeqAct_ChooseLoadoutBase", &p);
    Log("PortGame (ME2): closed our own Squad Weapons screen (" + eb.FullPath(active, 6) + "): a co-op player's weapons come from the "
        "squad menu" + (ok ? "" : " (the call FAILED)"));
    s_sinceMs = now + 4000.0;   // one try every 5 s while it stays up
    if (ok && (eb.InMission() || PortGame::SoloCombatMap())) LateChainArm(now);
}

static void PossessWatchTick() {
    static double s_lastMs = 0;
    static std::string s_last;
    static int s_lines = 0;
    static uint64_t s_epoch = 0;
    EngineBridge& eb = EngineBridge::Get();
    if (eb.WorldEpoch() != s_epoch) { s_epoch = eb.WorldEpoch(); s_last.clear(); s_lines = 0; }
    const double now = EngineBridge::NowMs();
    if (now - s_lastMs < 250.0) return;
    s_lastMs = now;
    APawn* me = NetManager::Get().IsClient() ? PortSquad::Get().PossessedPawn() : nullptr;
    if (!me || !eb.IsLiveObject(me)) { s_last.clear(); return; }
    const std::string level = KeepPossessedLevel(me, "the watch");
    LevelKeepLE2::Resolve();
    UObject* pc = eb.PC();
    const APawn* pcPawn = pc ? Field<APawn*>(pc, Controller_Pawn) : nullptr;
    const UObject* input = pc ? Field<UObject*>(pc, PlayerController_PlayerInput) : nullptr;
    const std::string state = "our " + eb.NameWithNumber(me) + " is in " + level + "; our PlayerController " +
                              (!pc ? std::string("NONE") : pcPawn == me ? std::string("has it") : "has " + (pcPawn ? eb.NameWithNumber(const_cast<APawn*>(pcPawn)) : std::string("NO pawn"))) +
                              (input ? "" : ", NO PlayerInput");
    const int mode = static_cast<int>(eb.CurrentGameMode());
    const std::string line = state + (mode == 1 || mode == 2 ? std::string() : "; game mode " + std::to_string(mode));   // not the wheels
    if (line == s_last) return;
    s_last = line;
    if (++s_lines <= 60) Log("PortGame (ME2): " + line);
}

// v0.19.55 (QA 000653), v0.19.56 (000657): the active stayed modal 1.5 s, no cast event, no impact, no pose: the active's state is sampled
// (100/300/600/1000/1500 ms), and a cast still in CASTING at 600 ms is released the way BioPawn.ReleasePower does (the anim
// notify's AnimationReadyForPowerRelease), so its effect plays even if the cast animation never starts.
static void OwnCastCheckTick() {
    static const double kAt[] = { 100.0, 300.0, 600.0, 1000.0, 1500.0 };
    constexpr int kStages = 5;
    OwnCastCheck& c = s_ownCheck;
    if (c.stage >= kStages) return;
    const double age = EngineBridge::NowMs() - c.startMs;
    if (age < kAt[c.stage]) return;
    const int stage = c.stage++;
    EngineBridge& eb = EngineBridge::Get();
    std::string what;
    if (!c.beh || !eb.IsLiveObject(c.beh)) what = "its behavior is gone";
    else {
        UObject* active = Field<UObject*>(c.beh, ActorBehavior_CurrentModalActive);
        if (!active || !eb.IsLiveObject(active)) what = "no modal active";
        else {
            const bool isPower = eb.IsA(active, "BioActivePower");
            UObject* p = isPower ? Field<UObject*>(active, ActivePower_Power) : nullptr;
            what = "modal active " + eb.NameWithNumber(active) +
                   (p == c.power ? std::string(" (this power)") : p ? " (another power: " + eb.NameWithNumber(p) + ")" : std::string(" (no power)"));
            if (isPower) {
                static const char* kStates[] = { "DONE", "CASTING", "RELEASE", "FINISHING" };
                const uint8_t st = Field<uint8_t>(active, ActivePower_State);
                const uint32_t f = Field<uint32_t>(active, ActivePower_Flags);
                UObject* caster = Field<UObject*>(active, ActivePower_Caster);
                UObject* asPc = Field<UObject*>(active, ActivePower_CasterAsPC);
                UObject* set = Field<UObject*>(active, ActivePower_AnimSet);
                char buf[96];
                snprintf(buf, sizeof(buf), "flags 0x%X, in state %.2f s, anim wait %.2f of %.2f s", f, Field<float>(active, ActivePower_StateElapsed),
                         Field<float>(active, ActivePower_CurAnimWait), Field<float>(active, ActivePower_MaxAnimWait));
                what += std::string("; state ") + (st < 4 ? kStates[st] : "?") + ", " + buf +
                        " (henchman " + ((f & 0x1u) ? "yes" : "no") + ", play anims " + ((f & 0x20u) ? "yes" : "no") +
                        ", anim ready " + ((f & 0x40u) ? "yes" : "no") + ", waiting for anim " + ((f & 0x100u) ? "yes" : "no") +
                        ", player ordered " + ((f & 0x2000u) ? "yes" : "no") + "); caster " + (caster ? eb.NameWithNumber(caster) : std::string("none")) +
                        ", as PC " + (asPc ? eb.NameWithNumber(asPc) : std::string("none")) + ", anim set " + (set ? eb.NameWithNumber(set) : std::string("none"));
                // v0.19.56 (QA 000657): the release changed nothing and the state's own time never ran: the cast was still
                // waiting for its animation to start (flag 0x100), which only the anim's OnAnimCastingBegin ends. The anim
                // never starts on our possessed pawn, so the client plays each step of it by hand and logs what each did.
                auto shortState = [&]() {
                    const uint8_t s2 = Field<uint8_t>(active, ActivePower_State);
                    char b2[48];
                    snprintf(b2, sizeof(b2), "%s, flags 0x%X", s2 < 4 ? kStates[s2] : "?", Field<uint32_t>(active, ActivePower_Flags));
                    return std::string(b2);
                };
                auto step = [&](const char* fn) {
                    const bool ok = eb.Call(active, fn, "BioActivePower", nullptr);
                    what += std::string("; ") + fn + (ok ? "" : " (call failed)") + " -> " + shortState();
                };
                if (p == c.power) {
                    if (stage == 1 && st == 1 && (f & 0x100u)) step("OnAnimCastingBegin");
                    else if (stage == 2 && st == 1) {
                        step("AnimationReadyForPowerRelease");
                        if (Field<uint8_t>(active, ActivePower_State) == 1) step("OnAnimCastingEnd");
                    } else if (stage == 3 && st == 2) step("OnAnimReleaseBegin");
                    else if (stage == 4 && st == 2) step("OnAnimReleaseEnd");
                }
            }
        }
    }
    Log("PortGame (ME2): our own " + c.name + " on " + c.pawn + " after " + std::to_string(static_cast<int>(age)) + " ms: " + what);
}

} // namespace PortGame
using namespace Sdk;   // v0.19.67: the back-port ticks below sit outside PortGame

// v0.19.67 (ME3 v0.18.21 S1 back-port, docs/LE2/BACKPORT_ME3_2026-11-05.md): in ME3's 26 Oct session a scene's matinee let go of
// the squadmate a client played without putting its physics back (PHYS_Interpolating, 7), so the client could aim and shoot but
// not walk. Every second while we play a squadmate: physics Interpolating or None three checks in a row, outside conversations
// and cutscenes, with no playing matinee holding it, is set back to walking (world collision on again: a matinee move turns it off).
static bool MatineeHolds(APawn* pawn, std::string& which) {
    EngineBridge& eb = EngineBridge::Get();
    UClass* cls = eb.FindClass("SeqAct_Interp");
    TArray<UObject*>* objs = eb.GObjects();
    ClassScan matinees(cls);   // v0.21.253
    for (int i = 0; cls && objs && objs->Data && i < objs->Count; ++i) {
        UObject* o = objs->Data[i];
        if (!o || !matinees.Is(o) || eb.IsPendingKill(o) || !(Field<uint32_t>(o, Interp_Flags) & Interp_bIsPlaying)) continue;
        auto& groups = Field<TArray<UObject*>>(o, Interp_GroupInst);
        for (int g = 0; groups.Data && g < std::min(groups.Count, 48); ++g) {
            UObject* gi = groups.Data[g];
            if (gi && IsValidReadPtr(gi, InterpGroupInst_GroupActor + 8) && Field<UObject*>(gi, InterpGroupInst_GroupActor) == pawn) {
                which = eb.FullPath(o, 4);
                return true;
            }
        }
    }
    return false;
}

static void PhysicsWatchTick() {
    static double s_lastMs = 0;
    static int s_bad = 0, s_logs = 0;
    static uint64_t s_epoch = 0;
    EngineBridge& eb = EngineBridge::Get();
    if (eb.WorldEpoch() != s_epoch) { s_epoch = eb.WorldEpoch(); s_bad = 0; s_logs = 0; }
    const double now = EngineBridge::NowMs();
    if (now - s_lastMs < 1000.0) return;
    s_lastMs = now;
    APawn* me = NetManager::Get().IsClient() ? PortSquad::Get().PossessedPawn() : nullptr;
    if (!me || !eb.IsLiveObject(me) || eb.IsPendingKill(me) || eb.PlayerPawn() != me || !eb.WorldSettled()) { s_bad = 0; return; }
    const uint8_t phys = Field<uint8_t>(me, Actor_Physics);
    const int mode = static_cast<int>(eb.CurrentGameMode());
    if ((phys != Physics_Interpolating && phys != Physics_None) || PortGame::IsConversationMode(mode) || PortGame::IsCinematicMode(mode)) { s_bad = 0; return; }
    if (++s_bad < 3) return;   // a scene's last frames pass
    s_bad = 0;
    std::string which;
    if (MatineeHolds(me, which)) {
        if (s_logs < 20) { ++s_logs; Log("PortGame (ME2): our " + eb.NameWithNumber(me) + " is in physics " + std::to_string(phys) + ": the playing matinee " + which + " holds it (left alone)"); }
        return;
    }
    const uint32_t flags = Field<uint32_t>(me, Actor_Flags27C);
    const bool world = (flags & Actor_bCollideWorld) != 0;
    if (!world) Field<uint32_t>(me, Actor_Flags27C) = flags | Actor_bCollideWorld;
    Parms::SetPhysics ph{ Physics_Walking, {} };   // walking falls by itself with no floor under it
    eb.Call(me, "SetPhysics", "Actor", &ph);
    if (s_logs < 20) {
        ++s_logs;
        Log("PortGame (ME2): physics of our " + eb.NameWithNumber(me) + " was " + std::to_string(phys) + " for 3 s with no matinee playing on it (game mode " +
            std::to_string(mode) + "); set walking (now " + std::to_string(Field<uint8_t>(me, Actor_Physics)) + ")" + (world ? "" : ", world collision back on") +
            "; actor collision " + ((flags & Actor_bCollideActors) ? "on" : "OFF"));
    }
}

// v0.19.67: a BioSFHandler_BlackScreen that is up now (PortWorld keeps its own private copy; this one is walked only when the
// after-scene check runs, once a second for 12 s)
static UObject* BlackScreenUpNow(float& alpha, int& mode) {
    EngineBridge& eb = EngineBridge::Get();
    alpha = 0.0f; mode = -1;
    UClass* cls = eb.FindClass("BioSFHandler_BlackScreen");
    TArray<UObject*>* objs = eb.GObjects();
    ClassScan handlers(cls);   // v0.21.253
    for (int i = 0; cls && objs && objs->Data && i < objs->Count; ++i) {
        UObject* o = objs->Data[i];
        if (!o || !handlers.Is(o) || eb.IsPendingKill(o)) continue;
        float a = 0; int m = -1;
        if (PortGame::ReadBlackScreen(o, a, m)) { alpha = a; mode = m; return o; }
    }
    return nullptr;
}

// v0.19.67 (ME3 v0.18.28 A1 back-port, docs/LE2/BACKPORT_ME3_2026-11-05.md): nothing looked after a client's camera once the
// host's scene ended. Our own copy of the scene's matinee can leave the view target on a scene camera, the black screen up or
// the camera faded. For 12 s after the host's scene ends (checks from 1.5 s, once a second; not while a conversation, a
// cutscene, a lend of ours or a hub scene we watch has the camera): the view target goes back on our pawn, and after 2.5 s a
// black screen still up is lifted and a fade still over half is turned off (FadeAmount zeroed too: the HUD draws at
// 1 - FadeAmount whether fading is on or not, ME3 v0.18.32).
static double g_sceneEndArmMs = 0;   // probe `camstate`: when to treat a host scene as just ended

// v0.19.97 (REVIEW O2, 3 Nov A2 "idle and sitting animations persist": P96-1's animwatch, 000838, shows both the client's played
// Jacob and the host's copy walking at 400 u/s in PHYS_Walking with their BioAnimNodeBlendByAction on child 10, Gestures, playing
// the station's WI_TypeStanding1Idle). A hub squadmate's station Kismet turns gesture mode on (BioD_Nor_141Jacob
// Dialog_Leading.BioSeqAct_SetGestureMode_0: "Turn on gestures mode so no popping happens at end of ambient") and only its own
// Leading_ActionStation op turns it off; nothing does when a player takes the squadmate. In hubs, a played squadmate (ours on a
// client, a player's puppet on the host) whose action blend stays on Gestures for 0.7 s while it moves gets its level's own
// BioSeqAct_SetGestureMode Off op (whose Pawns variable names it) run, with that op's outputs held off (the station's bools).
static UObject* ActionBlendOf(APawn* p) {
    EngineBridge& eb = EngineBridge::Get();
    UObject* mesh = Field<UObject*>(p, Pawn_Mesh);
    if (!mesh || !eb.IsLiveObject(mesh) || !eb.IsA(mesh, "SkeletalMeshComponent")) return nullptr;
    std::vector<UObject*> stack{ Field<UObject*>(mesh, SkelMeshComp_Animations) };
    int visited = 0;
    while (!stack.empty() && visited < 400) {
        UObject* n = stack.back();
        stack.pop_back();
        if (!n || !eb.IsLiveObject(n)) continue;
        ++visited;
        if (eb.IsA(n, "BioAnimNodeBlendByAction")) return n;
        if (!eb.IsA(n, "AnimNodeBlendBase")) continue;
        const auto& ch = Field<TArray<uint8_t>>(n, AnimBlend_Children);
        for (int i = 0; ch.Data && i < std::min(ch.Count, 32); ++i)
            stack.push_back(*reinterpret_cast<UObject* const*>(ch.Data + i * AnimBlendChild_Size + AnimBlendChild_Anim));
    }
    return nullptr;
}

static bool GestureOpNames(UObject* op, APawn* p, const std::string& tag) {
    EngineBridge& eb = EngineBridge::Get();
    auto& links = Field<TArray<uint8_t>>(op, SeqOp_VariableLinks);
    for (int l = 0; links.Data && l < std::min(links.Count, 8); ++l) {
        auto& vars = Field<TArray<UObject*>>(links.Data + static_cast<size_t>(l) * SeqVarLink_Stride, SeqVarLink_LinkedVariables);
        for (int v = 0; vars.Data && v < std::min(vars.Count, 8); ++v) {
            UObject* var = vars.Data[v];
            if (!var || !eb.IsLiveObject(var)) continue;
            if (eb.IsA(var, "SeqVar_Object") && Field<UObject*>(var, SeqVarObject_ObjValue) == p) return true;
            if (eb.IsA(var, "BioSeqVar_ObjectFindByTag")) {
                std::string t = EngineBridge::FStringToUtf8(Field<FStringRaw>(var, SeqVarFindByTag_Tag));
                if (!t.empty() && _stricmp(t.c_str(), tag.c_str()) == 0) return true;
            }
        }
    }
    return false;
}

static void GestureModeTick() {
    struct Held { UObject* op; uint32_t wasOff; double untilMs; };
    static std::vector<Held> s_held;
    static std::unordered_map<APawn*, double> s_since;
    static std::unordered_map<APawn*, int> s_tries;
    static uint64_t s_epoch = 0;
    static double s_nextMs = 0;
    static int s_logs = 0;
    EngineBridge& eb = EngineBridge::Get();
    const double now = EngineBridge::NowMs();
    for (auto it = s_held.begin(); it != s_held.end();) {   // the op's outputs back after it ran
        if (now < it->untilMs) { ++it; continue; }
        if (eb.IsLiveObject(it->op)) {
            auto& outs = Field<TArray<uint8_t>>(it->op, SeqOp_OutputLinks);
            for (int i = 0; outs.Data && i < std::min(outs.Count, 32); ++i)
                if (!(it->wasOff & (1u << i))) Field<uint32_t>(outs.Data + static_cast<size_t>(i) * SeqOutputLink_Stride, SeqOutputLink_Flags) &= ~SeqOutputLink_bDisabled;
        }
        it = s_held.erase(it);
    }
    if (eb.WorldEpoch() != s_epoch) { s_epoch = eb.WorldEpoch(); s_since.clear(); s_tries.clear(); s_held.clear(); s_logs = 0; }
    if (now < s_nextMs) return;
    s_nextMs = now + 250.0;
    NetManager& net = NetManager::Get();
    if (!net.IsActive() || !eb.InGame() || !eb.WorldSettled() || eb.InMission()) return;
    PortSquad& sq = PortSquad::Get();
    std::vector<APawn*> played;
    if (net.IsClient()) { if (APawn* m = sq.PossessedPawn()) played.push_back(m); }
    else for (APawn* p : sq.Puppets()) played.push_back(p);
    for (APawn* p : played) {
        if (!sq.IsLivePawn(p) || s_tries[p] >= 3) continue;
        UObject* blend = ActionBlendOf(p);
        const bool gestures = blend && Field<int32_t>(blend, AnimBlendList_ActiveChild) == BlendByAction_Gestures;
        const bool moving = Field<FVector>(p, Actor_Velocity).Size() > 50.0f;
        if (!gestures || !moving) { s_since.erase(p); continue; }
        auto [it, fresh] = s_since.emplace(p, now);
        if (fresh || now - it->second < 700.0) continue;
        s_since.erase(p);
        ++s_tries[p];
        const std::string tag = eb.FNameToString(eb.TagOf(p));
        UClass* cls = eb.FindClass("BioSeqAct_SetGestureMode");
        TArray<UObject*>* objs = eb.GObjects();
        int fired = 0;
        std::string which;
        for (int i = 0; cls && objs && objs->Data && i < objs->Count && fired < 2; ++i) {
            UObject* op = objs->Data[i];
            if (!op || !eb.IsA(op, cls) || eb.IsPendingKill(op) || strncmp(eb.Name(op), "Default__", 9) == 0) continue;
            if (Field<uint8_t>(op, SetGestureMode_GestureMode) != 1 || !GestureOpNames(op, p, tag)) continue;
            auto& outs = Field<TArray<uint8_t>>(op, SeqOp_OutputLinks);
            uint32_t wasOff = 0;
            for (int k = 0; outs.Data && k < std::min(outs.Count, 32); ++k) {
                uint32_t& fl = Field<uint32_t>(outs.Data + static_cast<size_t>(k) * SeqOutputLink_Stride, SeqOutputLink_Flags);
                if (fl & SeqOutputLink_bDisabled) wasOff |= 1u << k;
                fl |= SeqOutputLink_bDisabled;
            }
            Parms::ForceActivateInput f{ 0 };
            const bool ok = eb.Call(op, "ForceActivateInput", "SequenceOp", &f);
            s_held.push_back(Held{ op, wasOff, now + 2000.0 });
            which += std::string(fired++ ? ", " : "") + eb.FullPath(op, 4) + (ok ? " OK" : " FAILED");
        }
        if (s_logs++ < 20)
            Log("PortGame (ME2): " + eb.NameWithNumber(p) + " (played by a player) walks but its animation stays on the station's gestures; " +
                (fired ? "ran its gesture-mode Off op (outputs held): " + which : "no gesture-mode Off op here names it (tag " + tag + ")") +
                " (try " + std::to_string(s_tries[p]) + " of 3)");
    }
}

static void SceneEndTick() {
    static bool s_hostCine = false;
    static double s_endMs = 0, s_nextMs = 0;
    static bool s_viewFixed = false, s_blackFixed = false, s_fadeFixed = false, s_oursLogged = false;
    static int s_logs = 0;
    EngineBridge& eb = EngineBridge::Get();
    const double now = EngineBridge::NowMs();
    PortWorld& w = PortWorld::Get();
    const bool cine = NetManager::Get().IsClient() && w.HostInCinematic();
    if (cine != s_hostCine) {
        s_hostCine = cine;
        if (!cine && NetManager::Get().IsClient()) { s_endMs = now; s_nextMs = now + 1500.0; s_viewFixed = s_blackFixed = s_fadeFixed = s_oursLogged = false; }
        else s_endMs = 0;
    }
    if (g_sceneEndArmMs > 0) { s_endMs = g_sceneEndArmMs; s_nextMs = now + 1500.0; s_viewFixed = s_blackFixed = s_fadeFixed = false; g_sceneEndArmMs = 0; }
    if (s_endMs <= 0 || now < s_nextMs) return;
    s_nextMs = now + 1000.0;
    const double since = now - s_endMs;
    if (since > 12000.0 || !NetManager::Get().IsClient() || !eb.InGame() || !eb.WorldSettled()) { s_endMs = 0; return; }
    const int mode = static_cast<int>(eb.CurrentGameMode());
    if (PortGame::IsConversationMode(mode) || PortGame::IsCinematicMode(mode) || PortBorrow::Get().MineLent() || PortScenes::Get().HubWatching()) return;
    // v0.19.83 (000785: ME2's game mode Movie covers only part of each arrival matinee, so the host's "scene" ended while our
    // own copy of part4 still played, and this took its camera five times): our own director cutscene keeps the camera, and
    // the check counts from when it ends
    std::string ours;
    if (PortScenes::Get().OurCinematicPlaying(&ours)) {
        if (!s_oursLogged && s_logs < 40) {
            ++s_logs;
            Log("PortGame (ME2): the host's scene ended, but our own copy of a cutscene still plays here (" + ours +
                "); the camera is left to it (checked again when it ends)");
        }
        s_oursLogged = true;
        s_endMs = now;
        return;
    }
    UObject* pc = eb.PC();
    APawn* me = eb.PlayerPawn();
    if (!pc || !me || !eb.IsLiveObject(pc) || !eb.IsLiveObject(me)) return;
    UObject* cam = Field<UObject*>(pc, PC_PlayerCamera);
    if (cam && (!eb.IsLiveObject(cam) || eb.IsPendingKill(cam))) cam = nullptr;
    UObject* vt = Field<UObject*>(pc, PC_ViewTarget);
    float alpha = 0.0f;
    int bmode = -1;
    UObject* blackScreen = BlackScreenUpNow(alpha, bmode);
    const bool black = blackScreen != nullptr;
    const float fade = cam ? Field<float>(cam, Camera_FadeAmount) : 0.0f;
    char before[200];
    snprintf(before, sizeof(before), "view target %s, black screen %s (mode %d, alpha %.2f), fade %.2f, game mode %d",
             vt ? eb.NameWithNumber(vt).c_str() : "none", black ? "UP" : "down", bmode, alpha, fade, mode);
    std::string fixes;
    if (vt != me && vt != pc) {
        const bool again = s_viewFixed;
        eb.SetViewTarget(me);
        s_viewFixed = true;
        fixes += std::string(again ? "the view target was taken again; " : "") + "view target back on our " + eb.NameWithNumber(me) +
                 (Field<UObject*>(pc, PC_ViewTarget) == me ? "" : " (REFUSED)");
    }
    if (!s_blackFixed && black && since >= 2500.0) {
        const bool ok = PortGame::SetBlackScreen(blackScreen, false);
        s_blackFixed = true;
        fixes += std::string(fixes.empty() ? "" : ", ") + (ok ? "our black screen lifted" : "our black screen: Hide FAILED");
    }
    if (!s_fadeFixed && cam && fade > 0.5f && since >= 2500.0) {
        Parms::ClientSetCameraFade cf{};
        cf.bEnableFading = 0;
        const bool ok = eb.Call(pc, "ClientSetCameraFade", "PlayerController", &cf);
        Field<float>(cam, Camera_FadeAmount) = 0.0f;
        s_fadeFixed = true;
        fixes += std::string(fixes.empty() ? "" : ", ") + (ok ? "the camera fade turned off" : "the camera fade: ClientSetCameraFade FAILED (FadeAmount zeroed)");
    }
    if (fixes.empty()) {
        if (since < 2500.0 && s_logs < 40) { ++s_logs; Log(std::string("PortGame (ME2): the host's scene ended; our camera: ") + before); }
        return;
    }
    if (s_logs < 40) {
        ++s_logs;
        char head[96];
        snprintf(head, sizeof(head), "PortGame (ME2): the host's scene ended %.1f s ago; ", since / 1000.0);
        Log(head + fixes + "; it was: " + before);
    }
}

void BackportLE2::ProbePhysics(const std::string& arg) {
    EngineBridge& eb = EngineBridge::Get();
    APawn* me = eb.PlayerPawn();
    if (!me || !eb.IsLiveObject(me)) { Log("PortGame (ME2): physics: no pawn of ours"); return; }
    const uint32_t f = Field<uint32_t>(me, Actor_Flags27C);
    auto line = [&](const char* head) {
        Log(std::string("PortGame (ME2): physics ") + head + ": our " + eb.NameWithNumber(me) + " is in physics " + std::to_string(Field<uint8_t>(me, Actor_Physics)) +
            "; collision world " + ((Field<uint32_t>(me, Actor_Flags27C) & Actor_bCollideWorld) ? "on" : "OFF") + ", actors " + ((f & Actor_bCollideActors) ? "on" : "OFF") +
            "; game mode " + std::to_string(eb.CurrentGameMode()) + (PortSquad::Get().PossessedPawn() == me ? "; we play this squadmate" : ""));
    };
    if (arg.empty()) { line("now"); return; }
    const int n = atoi(arg.c_str());
    if (n < 0 || n > 12) { Log("PortGame (ME2): physics: 0..12 (1 walking, 2 falling, 7 interpolating)"); return; }
    Parms::SetPhysics ph{ static_cast<uint8_t>(n), {} };
    const bool ok = eb.Call(me, "SetPhysics", "Actor", &ph);
    line(ok ? "set" : "SetPhysics FAILED");
}

void BackportLE2::ProbeCamState(const std::string& arg) {
    EngineBridge& eb = EngineBridge::Get();
    UObject* pc = eb.PC();
    APawn* me = eb.PlayerPawn();
    UObject* cam = pc && eb.IsLiveObject(pc) ? Field<UObject*>(pc, PC_PlayerCamera) : nullptr;
    if (cam && !eb.IsLiveObject(cam)) cam = nullptr;
    auto state = [&]() {
        float a = 0; int m = -1;
        const bool up = BlackScreenUpNow(a, m) != nullptr;
        UObject* vt = pc ? Field<UObject*>(pc, PC_ViewTarget) : nullptr;
        char b[240];
        snprintf(b, sizeof(b), "view target %s (our pawn %s), black screen %s (mode %d, alpha %.2f), fade %.2f, game mode %d",
                 vt ? eb.NameWithNumber(vt).c_str() : "none", me ? eb.NameWithNumber(me).c_str() : "none", up ? "UP" : "down", m, a,
                 cam ? Field<float>(cam, Camera_FadeAmount) : -1.0f, eb.CurrentGameMode());
        return std::string(b);
    };
    if (!pc || !me) { Log("PortGame (ME2): camstate: no player controller or pawn"); return; }
    if (arg.empty()) { Log("PortGame (ME2): camstate: " + state()); return; }
    std::string done;
    if ((arg == "break" || arg == "all") && cam) {
        eb.SetViewTarget(cam);
        done += std::string("view target set to our camera ") + eb.NameWithNumber(cam);
    }
    if (arg == "fade" || arg == "all") {
        Parms::ClientSetCameraFade cf{};
        cf.bEnableFading = 1;
        cf.FadeColor[3] = 255;   // FColor B, G, R, A: black
        cf.FadeAlpha[0] = cf.FadeAlpha[1] = 1.0f;
        cf.FadeTime = 0.25f;
        const bool ok = eb.Call(pc, "ClientSetCameraFade", "PlayerController", &cf);
        if (ok && cam) Field<float>(cam, Camera_FadeAmount) = 1.0f;
        done += std::string(done.empty() ? "" : ", ") + (ok ? "the camera faded out" : "ClientSetCameraFade FAILED");
    }
    if (done.empty()) { Log("PortGame (ME2): camstate: break|fade|all (or nothing to log)"); return; }
    g_sceneEndArmMs = EngineBridge::NowMs();
    Log("PortGame (ME2): camstate " + arg + ": " + done + "; the after-scene check runs from 1.5 s to 12 s" +
        (NetManager::Get().IsClient() ? "" : " (clients only: we aren't one, so nothing puts it back)") + "; now: " + state());
}

// v0.19.68 (ME3 v0.18.21 S2 back-port): see FireBlock.hpp.
static double s_guiOffMs = 0;   // v0.21.203: when to look at the game mode after a skipped game-over screen (0: not)
void ClientEndGameLE2::Tick() {
    EngineBridge& eb = EngineBridge::Get();
    static double s_nextTryMs = 0;
    if ((!g_endGameActivated.load() || !g_signalEndGame.load() || !g_spawnGameOver.load()) && EngineBridge::NowMs() >= s_nextTryMs) {
        s_nextTryMs = EngineBridge::NowMs() + 2000.0;
        if (!g_endGameActivated.load()) g_endGameActivated.store(eb.FindFunction("Activated", "BioSeqAct_EndGame"));
        if (!g_signalEndGame.load()) g_signalEndGame.store(eb.FindFunction("SignalEndGame", "SFXGame"));
        // v0.19.162 (QA 001223): SpawnGameOverGUI is BioSPGame's (SFXGame.txt #21539, SignalEndGame's timer), so it never resolved on SFXGame
        if (!g_spawnGameOver.load()) g_spawnGameOver.store(eb.FindFunction("SpawnGameOverGUI", "BioSPGame"));
    }
    g_on.store(NetManager::Get().IsClient());
    // v0.21.203 (me2-qa 003778: a frozen picture for 2 min): SignalEndGame (SFXGame.txt #21442) turned game mode 7 (GUI) on before its
    // timer's screen, which we skip. ClientDeathLE2 turns it off for a dead pawn; ours alive (a driver) kept it: off here
    if (s_guiOffMs > 0 && EngineBridge::NowMs() >= s_guiOffMs) {
        s_guiOffMs = 0;
        APawn* me = eb.PlayerPawn();
        UObject* pc = eb.PC();
        if (g_on.load() && me && eb.IsLiveObject(me) && !eb.IsDownOrDead(me) && eb.CurrentGameMode() == 7 && pc && eb.IsA(pc, "BioPlayerController")) {
            UObject* mgr = Field<UObject*>(pc, BioPC_GameModeManager2);
            struct { uint8_t Mode; uint8_t pad0[3]; FNameRaw ModeSpecifier; uint8_t pad[0x10]; } m{};   // as ClientDeathLE2's ModeParms
            m.Mode = 7;
            const bool ok = mgr && eb.IsLiveObject(mgr) && eb.Call(mgr, "DisableMode", "SFXGameModeManager", &m);
            Log(std::string("PortGame (ME2): the skipped game over had left the GUI mode on with our pawn alive: turned off ") + (ok ? "OK" : "FAILED") +
                "; game mode now " + std::to_string(eb.CurrentGameMode()));
        }
    }
    MissionFailTick();
}

// v0.21.101 (ME2 protocol 519; me2-qa 002704: the host's Hammerhead was destroyed, the host's game showed CRITICAL MISSION FAILURE,
// and the client played on with nothing shown; the coordinator's go, 12 Dec): the host tells its clients when its game shows the
// mission-failed screen (BioSPGame.SpawnGameOverGUI, the screen's timer, SFXGame.txt #21539: every game over, whatever caused it)
// and when it leaves it with a load (its world changes). A client shows "The host's mission failed: waiting for the host" until
// then, or until its own world changes (it followed the host's Resume or Load, PortSave). Text only: the client's game doesn't fail.
namespace {
bool s_mfRegistered = false;
bool s_mfHostFailed = false;              // host: our game over screen is up (until our world changes)
uint64_t s_mfHostEpoch = 0;
uint16_t s_mfSerial = 0;
double s_mfResendMs = 0;
bool s_mfClientShown = false;             // client: the host's word is on screen
uint64_t s_mfClientEpoch = 0;
uint16_t s_mfClientSerial = 0;
double s_mfRefreshMs = 0;
bool s_overHere = false;                  // v0.21.201: our own game over screen came up in the world of s_overEpoch, hosting or not
uint64_t s_overEpoch = 0;
constexpr const char* kMissionFailedText = "The host's mission failed: waiting for the host";
void MissionFailSend(bool failed) {
    HostMissionFailedPacket p{};
    p.failed = failed ? 1 : 0;
    p.serial = s_mfSerial;
    NetManager::Get().Broadcast(CH_WORLD, p, true);
}
void MissionFailClear(const char* why) {
    if (!s_mfClientShown) return;
    s_mfClientShown = false;
    PortGame::ShowNotice("", "", 0);
    Log(std::string("PortGame (ME2): the host's mission-failed notice cleared (") + why + ")");
}
} // namespace

namespace PortGame { bool HostFailedLE2() { return s_mfClientShown; } }   // v0.21.304: the host's mission-failed screen is up (JokerWatchLE2)

void ClientEndGameLE2::MissionFailTick() {
    EngineBridge& eb = EngineBridge::Get();
    NetManager& net = NetManager::Get();
    if (!s_mfRegistered) {
        s_mfRegistered = true;
        net.RegisterHandler(PacketType::HostMissionFailed, [](uint8_t, const uint8_t* d, size_t) {
            if (!NetManager::Get().IsClient()) return;
            HostMissionFailedPacket p; memcpy(&p, d, sizeof(p));
            if (!p.failed) { MissionFailClear("the host left its mission-failed screen"); return; }
            if (s_mfClientShown && p.serial == s_mfClientSerial) return;   // the host's resend
            s_mfClientShown = true;
            s_mfClientSerial = p.serial;
            s_mfClientEpoch = EngineBridge::Get().WorldEpoch();
            s_mfRefreshMs = 0;
            Log("PortGame (ME2): the host's game shows its mission-failed screen (game over " + std::to_string(p.serial) +
                "): notice shown; our game goes on until we follow the host's Resume or Load");
        });
    }
    const double now = EngineBridge::NowMs();
    if (!net.IsClient() && g_gameOverHere.load()) { s_overHere = true; s_overEpoch = eb.WorldEpoch(); }
    if (net.IsHost()) {
        if (g_gameOverHere.exchange(false)) {
            if (!s_mfHostFailed) {
                s_mfHostFailed = true;
                s_mfHostEpoch = eb.WorldEpoch();
                ++s_mfSerial;
                Log("PortGame (ME2): our game shows its mission-failed screen (game over " + std::to_string(s_mfSerial) + " on " + eb.MapName() +
                    "): told " + std::to_string(net.ConnectedClientCount()) + " client(s)");
            }
            MissionFailSend(true);
            s_mfResendMs = now + 5000.0;
        } else if (s_mfHostFailed && eb.WorldEpoch() != s_mfHostEpoch) {
            s_mfHostFailed = false;
            MissionFailSend(false);
            Log("PortGame (ME2): our world changed after the mission-failed screen: told the clients it's over");
        } else if (s_mfHostFailed && now >= s_mfResendMs) {   // a client that joined or missed it meanwhile
            s_mfResendMs = now + 5000.0;
            MissionFailSend(true);
        }
        return;
    }
    s_mfHostFailed = false;
    g_gameOverHere.store(false);
    if (!s_mfClientShown) return;
    if (!net.IsClient()) { MissionFailClear("the session ended"); return; }
    if (eb.WorldEpoch() != s_mfClientEpoch) { MissionFailClear("our world changed: we followed the host's load"); return; }
    if (now >= s_mfRefreshMs) {   // another notice may have taken the one slot: put ours back every 2 s
        s_mfRefreshMs = now + 2000.0;
        PortGame::ShowNotice("HOST", kMissionFailedText, 3000.0);
    }
}

// v0.21.201 (ME1's 003762, me1-code): the mission has failed here and no save is loaded yet. BioPlayerController.CanSave (SFXGame.txt
// #14252) refuses in combat and for a dead Shepard, but not for the failure itself, and GUI mode 7 allows saving (002673): a mission
// failed by its script, with Shepard alive out of combat, could be saved for a joiner. SFXGame.SignalEndGame (#21442) sets the timer
// SpawnGameOverGUI (m_fGameOverPauseTime, 3 s); from the screen on, s_overHere holds until our world changes.
bool PortGame::GameOver() {
    EngineBridge& eb = EngineBridge::Get();
    if (s_overHere && s_overEpoch == eb.WorldEpoch()) return true;
    static double s_askedMs = 0;
    static bool s_pending = false;
    const double now = EngineBridge::NowMs();
    if (now - s_askedMs < 250.0) return s_pending;
    s_askedMs = now;
    s_pending = false;
    UObject* wi = eb.WorldInfo();
    UObject* game = wi ? Field<UObject*>(wi, WorldInfo_Game) : nullptr;
    Parms::IsTimerActive p{};
    if (game && eb.IsLiveObject(game) && eb.IsA(game, "BioSPGame") && eb.FindName("SpawnGameOverGUI", p.inTimerFunc) &&
        eb.Call(game, "IsTimerActive", "Actor", &p)) s_pending = p.ReturnValue != 0;
    return s_pending;
}

void ClientEndGameLE2::OnDropped(UObject* object, UFunction* function) {
    if (function == g_spawnGameOver.load()) s_guiOffMs = EngineBridge::NowMs() + 250.0;   // v0.21.203
    static std::unordered_map<UObject*, int> s_logged;   // once per op or game object (the game may ask again and again)
    if (s_logged.size() > 64) return;
    if (s_logged[object]++ > 0) return;
    EngineBridge& eb = EngineBridge::Get();
    const char* what = function == g_endGameActivated.load() ? "BioSeqAct_EndGame" : function == g_signalEndGame.load() ? "SFXGame.SignalEndGame" : "SFXGame.SpawnGameOverGUI";
    Log(std::string("PortGame (ME2): our game wanted a game over (") + what + ", " + eb.FullPath(object, 10) + ") on " + eb.MapName() +
        "; skipped: the host's game goes on (a game over there reaches us through its reload)");
}

void BackportLE2::ProbeEndGame(const std::string& arg) {
    EngineBridge& eb = EngineBridge::Get();
    const bool client = NetManager::Get().IsClient();
    if (!client && arg != "force") { Log("PortGame (ME2): endgame: not a client here, so it would really end the game; `endgame force` to do it"); return; }
    UObject* wi = eb.WorldInfo();
    UObject* game = wi ? Field<UObject*>(wi, WorldInfo_Game) : nullptr;
    if (!game || !eb.IsLiveObject(game)) { Log("PortGame (ME2): endgame: no game object"); return; }
    Parms::SignalEndGame p{};
    const bool ran = eb.Call(game, "SignalEndGame", "SFXGame", &p);
    Log(std::string("PortGame (ME2): endgame: SFXGame.SignalEndGame called (") + (ran ? "the call went through ProcessEvent" : "the call FAILED") + "); " +
        (client ? "the guard's line above should say it was skipped; game mode now " : "game mode now ") + std::to_string(eb.CurrentGameMode()));
}

void BackportLE2::ProbeBriefings() {
    EngineBridge& eb = EngineBridge::Get();
    UObject* wi = eb.WorldInfo();
    if (!wi) { Log("PortGame (ME2): briefings: no world"); return; }
    auto& levels = Field<TArray<UObject*>>(wi, WorldInfo_StreamingLevels);
    std::string yes, no;
    int n = 0;
    for (int i = 0; levels.Data && i < levels.Count; ++i) {
        UObject* ls = levels.Data[i];
        if (!ls || !eb.IsLiveObject(ls)) continue;
        ++n;
        const std::string pkg = eb.FNameToString(Field<FNameRaw>(ls, LevelStreaming_PackageName));
        if (!PortGame::IsBriefingLevel(pkg)) continue;
        const bool loaded = Field<UObject*>(ls, LevelStreaming_LoadedLevel) != nullptr;
        const bool visible = (Field<uint32_t>(ls, LevelStreaming_Flags) & LevelStreaming_bIsVisible) != 0;
        yes += (yes.empty() ? "" : ", ") + pkg + (visible ? " (visible)" : loaded ? " (loaded)" : "");
    }
    Log("PortGame (ME2): briefings on " + eb.MapName() + ": " + std::to_string(n) + " streaming levels; briefing levels: " + (yes.empty() ? std::string("none") : yes));
}

// v0.19.67 (ME3 v0.18.47 back-port): see FireBlock.hpp. The pawn is our own Shepard copy (the host's Shepard here) while we play
// a squadmate in a session; a fire held as we took control is stopped once. Logged on each change (10 lines a world).
void FireBlockLE2::Tick() {
    static APawn* s_was = nullptr;
    static int s_logs = 0;
    static uint64_t s_epoch = 0;
    EngineBridge& eb = EngineBridge::Get();
    if (eb.WorldEpoch() != s_epoch) { s_epoch = eb.WorldEpoch(); s_was = nullptr; s_logs = 0; g_pawn.store(nullptr); g_down.store(nullptr); }
    if (!g_bioPawnTick.load()) {
        static double s_nextTryMs = 0;
        if (EngineBridge::NowMs() >= s_nextTryMs) {
            s_nextTryMs = EngineBridge::NowMs() + 2000.0;
            g_bioPawnTick.store(eb.FindFunction("Tick", "BioPawn"));
        }
    }
    APawn* want = nullptr;
    PortSquad& sq = PortSquad::Get();
    APawn* mine = sq.PossessedPawn();
    if (NetManager::Get().IsClient() && mine && eb.InGame()) {
        APawn* shep = sq.LocalShepard();
        if (shep && shep != mine && shep != eb.PlayerPawn() && eb.IsLiveObject(shep) && !eb.IsPendingKill(shep) && eb.IsA(shep, "BioPawn"))
            want = shep;
    }
    if (want != s_was) {
        if (want) {
            Parms::PawnStopFire sf{ 0 };
            eb.Call(want, "StopFire", "Pawn", &sf);   // a fire held as we took control ends here
            if (s_logs < 10) {
                ++s_logs;
                UObject* c = eb.ControllerOf(want);
                Log("PortGame (ME2): " + eb.NameWithNumber(want) + " (Controller " + (c ? eb.NameWithNumber(c) : std::string("none")) +
                    ") won't fire on our fire input while we play " + eb.NameWithNumber(mine) + (g_bioPawnTick.load() ? "" : " (BioPawn.Tick not found yet)"));
            }
        } else if (s_was && s_logs < 10) {
            ++s_logs;
            Log("PortGame (ME2): Shepard's copy is no longer held from firing (we play no squadmate)");
        }
        s_was = want;
    }
    g_pawn.store(want);
    // v0.21.330 (ME3 v0.21.165, E3955-1): the input lock of a downed player covers moving and looking only; a trigger held or pressed still fired
    APawn* down = NetManager::Get().IsClient() && mine && sq.MyDownSeen() && eb.InGame() && eb.IsLiveObject(mine) && !eb.IsPendingKill(mine) && eb.IsA(mine, "BioPawn") ? mine : nullptr;
    if (down != g_down.load()) {
        if (down) {
            Parms::PawnStopFire sf{ 0 };
            eb.Call(down, "StopFire", "Pawn", &sf);
        }
        static int s_downLogs = 0;
        if (s_downLogs < 40 && ++s_downLogs)
            Log(down ? "PortGame (ME2): we are down: our " + eb.NameWithNumber(down) + " doesn't fire until it is up again" : std::string("PortGame (ME2): our fire input is back on"));
        g_down.store(down);
    }
}

namespace PortGame {
// v0.21.272 (DECISIONS 27 Dec): SFXGame's ReduceDamage makes a hit 0 while AActor.bCanBeDamaged is off (SFXGame.txt 129338), shields included. A custom
// action's end, a damage immunity's end and SFXSeqAct_PreventDamage write the flag too, so it is kept off every tick and put back as they last left it
namespace {
struct NoDamage { APawn* pawn; uint64_t epoch; bool had; };
std::vector<NoDamage> s_noDamage;
void NoDamageTick() {
    EngineBridge& eb = EngineBridge::Get();
    for (size_t i = 0; i < s_noDamage.size();) {
        NoDamage& n = s_noDamage[i];
        if (n.epoch != eb.WorldEpoch() || !eb.IsLiveObject(n.pawn) || eb.IsPendingKill(n.pawn)) { s_noDamage.erase(s_noDamage.begin() + static_cast<std::ptrdiff_t>(i)); continue; }
        uint32_t& f = Field<uint32_t>(n.pawn, Actor_Flags27C);
        if (f & Actor_bCanBeDamaged) { n.had = true; f &= ~Actor_bCanBeDamaged; }
        ++i;
    }
}
}
bool SetNoDamage(APawn* pawn, bool on) {
    EngineBridge& eb = EngineBridge::Get();
    if (!pawn || !eb.IsLiveObject(pawn) || eb.IsPendingKill(pawn) || !eb.IsA(pawn, "Pawn")) return false;
    NoDamageTick();   // forgets another world's
    const auto it = std::find_if(s_noDamage.begin(), s_noDamage.end(), [&](const NoDamage& n) { return n.pawn == pawn; });
    if (on == (it != s_noDamage.end())) return false;
    if (on) { s_noDamage.push_back({ pawn, eb.WorldEpoch(), false }); NoDamageTick(); }
    else {
        const bool had = it->had;
        s_noDamage.erase(it);
        if (had) Field<uint32_t>(pawn, Actor_Flags27C) |= Actor_bCanBeDamaged;
    }
    return true;
}
void TurnWatchTick();   // v0.21.325 (EngineBridgeGame.cpp)
// v0.21.326 (T1b, RUNT2 000300: the client's own Kasumi stood with DesiredRotation -86.9 for minutes; BioPlayerController.PlayerMoveCombatOrExplore sets it
// every tick, SFXGame.txt:78416): an AI's custom action locks its pawn's facing until the action's state is popped (SFXAI_Core.CustomAction, :70466/:70490),
// and we take the pawn over in between. Locked for 1 s of play with the same wanted yaw, out of cover: unlocked, as PoppedState does. Every change is logged
static bool s_playedUnlock = true;   // probe `playedlock on|off`
static double s_viewLeft = 0, s_viewPerMs = 0, s_viewMs = 0;   // probe `turnview <degrees> <ms>`: only the view turns, as by the mouse (PlayerWalking.UpdateRotation)
static void TurnViewTick() {
    if (s_viewLeft == 0) return;
    EngineBridge& eb = EngineBridge::Get();
    UObject* pc = eb.PC();
    const double now = EngineBridge::NowMs();
    if (!pc || !eb.InGame()) { s_viewLeft = 0; return; }
    double step = s_viewPerMs * std::min(100.0, now - s_viewMs);
    s_viewMs = now;
    if (std::fabs(step) >= std::fabs(s_viewLeft)) step = s_viewLeft;
    s_viewLeft -= step;
    if (std::fabs(s_viewLeft) < 0.001) s_viewLeft = 0;
    Field<FRotator>(pc, Actor_Rotation).Yaw += static_cast<int32_t>(std::lround(step * 65536.0 / 360.0));
    if (s_viewLeft == 0) Log("Probe: turnview: done, view yaw " + std::to_string(Field<FRotator>(pc, Actor_Rotation).Yaw & 0xFFFF));
}
void TurnViewProbe(const std::string& arg) {
    double deg = 0, ms = 0;
    if (std::sscanf(arg.c_str(), "%lf %lf", &deg, &ms) < 1 || deg == 0 || std::fabs(deg) > 360.0) { Log("Probe: turnview <degrees, + right, at most 360> [ms 1000]"); return; }
    if (!(ms >= 50.0 && ms <= 20000.0)) ms = 1000.0;
    s_viewLeft = deg; s_viewPerMs = deg / ms; s_viewMs = EngineBridge::NowMs();
    char b[120];
    snprintf(b, sizeof b, "Probe: turnview %.0f degrees in %.0f ms, the view only", deg, ms);
    Log(b);
}
void PlayedLockProbe(const std::string& arg) {
    if (arg.rfind("on", 0) == 0) s_playedUnlock = true; else if (arg.rfind("off", 0) == 0) s_playedUnlock = false;
    Log(std::string("Probe: playedlock ") + (s_playedUnlock ? "on: a facing left locked is unlocked after 1 s of play" : "off: only logged"));
}
static double s_stormUntilMs = 0;   // v0.21.329: probe `storm <ms>` (with the forward key held), and a line when our storm starts or ends
static void StormTick() {
    EngineBridge& eb = EngineBridge::Get();
    UObject* pc = eb.PC();
    if (!pc || !eb.InGame() || !eb.IsA(pc, "BioPlayerController")) { s_stormUntilMs = 0; return; }
    if (s_stormUntilMs > 0) {
        const bool on = EngineBridge::NowMs() < s_stormUntilMs;
        Field<uint8_t>(pc, BioPC_bWantsToStorm) = on ? 1 : 0;
        if (!on) { s_stormUntilMs = 0; Log("Probe: storm: over"); }
    }
    static bool s_was = false;
    static int s_lines = 0;
    const bool storming = (Field<uint32_t>(pc, BioPC_Flags0B7C) & BioPC_bStorming) != 0;
    if (storming == s_was) return;
    s_was = storming;
    APawn* me = eb.PlayerPawn();
    if (me && s_lines < 40) { ++s_lines; Log("PortGame (ME2): our " + eb.NameWithNumber(me) + (storming ? " starts to storm" : " stops storming") + ", speed " + std::to_string(static_cast<int>(Field<FVector>(me, Actor_Velocity).Size2D()))); }
}
void StormProbe(const std::string& arg) {
    double ms = std::atof(arg.c_str());
    if (!(ms >= 100.0 && ms <= 20000.0)) ms = 3000.0;
    s_stormUntilMs = EngineBridge::NowMs() + ms;
    Log("Probe: storm: wanted for " + std::to_string(static_cast<int>(ms)) + " ms (hold the forward key)");
}
void MeleeProbe() {
    EngineBridge& eb = EngineBridge::Get();
    UObject* pc = eb.PC();
    APawn* me = eb.PlayerPawn();
    const bool ok = pc && me && eb.IsA(pc, "BioPlayerController") && Field<UObject*>(me, Pawn_Weapon) && eb.Call(pc, "ActivateMelee", "BioPlayerController", nullptr);
    std::string has;   // v0.21.332 (E312-1): does the pawn have the weapon's melee power at all?
    UObject* w = me ? Field<UObject*>(me, Pawn_Weapon) : nullptr;
    UObject* beh = me && eb.IsA(me, "BioPawn") ? Field<UObject*>(me, BioPawn_Behavior) : nullptr;
    if (w && beh && eb.IsLiveObject(w) && eb.IsLiveObject(beh) && eb.IsA(w, "SFXWeapon")) {
        struct { FNameRaw nm; UObject* ReturnValue; } fp{ Field<FNameRaw>(w, Weapon_MeleePowerName), nullptr };
        const bool asked = eb.Call(beh, "FindPower", "BioEpicPawnBehavior", &fp);
        has = "; its power " + eb.FNameToString(fp.nm) + ": " + (!asked ? "FindPower not called" : fp.ReturnValue ? "it has it" : "it does NOT have it");
    }
    Log("Probe: melee: " + (me ? eb.NameWithNumber(me) : std::string("no pawn")) + has + (ok ? ": ActivateMelee called" : ": NOT called (no pawn, no weapon or no function)"));
}
static void PlayedLockTick() {
    static APawn* s_pawn = nullptr;
    static int s_was = -1, s_lines = 0;
    static int32_t s_yaw = 0;
    static double s_sinceMs = 0;
    EngineBridge& eb = EngineBridge::Get();
    APawn* me = NetManager::Get().IsClient() ? PortSquad::Get().PossessedPawn() : nullptr;
    if (!me || !eb.IsLiveObject(me) || !eb.IsA(me, "BioPawn")) { s_pawn = nullptr; return; }
    const double now = EngineBridge::NowMs();
    const bool locked = (Field<uint32_t>(me, Pawn_Flags5E0) & Pawn_bLockDesiredRotation) != 0;
    const int32_t wanted = Field<FRotator>(me, Pawn_DesiredRotation).Yaw;
    if (me != s_pawn) { s_pawn = me; s_was = -1; s_sinceMs = now; s_yaw = wanted; }
    if (static_cast<int>(locked) != s_was) {
        if (s_lines < 40 && (locked || s_was == 1)) {
            ++s_lines;
            Log("PortGame (ME2): the facing of our " + eb.NameWithNumber(me) + " is " + (locked ? "LOCKED" : "free") + ", wanted yaw " + std::to_string(wanted & 0xFFFF) + ", body " + std::to_string(eb.Rotation(me).Yaw & 0xFFFF));
        }
        s_was = locked; s_sinceMs = now; s_yaw = wanted;
    }
    if (!locked) return;
    if (wanted != s_yaw || Field<UObject*>(me, BioPawn_CurrentLink) || static_cast<int>(eb.CurrentGameMode()) != 0 || Field<uint8_t>(me, Actor_Physics) != Physics_Walking) { s_yaw = wanted; s_sinceMs = now; return; }
    if (!s_playedUnlock || now - s_sinceMs < 1000.0) return;
    s_sinceMs = now;
    struct { uint32_t Lock, InUnlockWhenReached; } u{ 0, 0 };   // APawn_execLockDesiredRotation_Parms (Engine_f_structs.h:22248)
    const bool ok = eb.Call(me, "LockDesiredRotation", "Pawn", &u);
    if (s_lines < 40) { ++s_lines; Log("PortGame (ME2): locked for 1 s of play, left over from its AI: LockDesiredRotation(false) " + std::string(ok ? "called" : "FAILED")); }
}
void MeleeTryTick();   // MeleeLE2.cpp
void TalkSeatTick();   // TalkStageLE2.cpp (v0.21.338)
void ProbeTick() { LevelKeepLE2::AttackStoryTick(); MeleeTryTick(); TalkSeatTick(); TurnWatchTick(); TurnViewTick(); StormTick(); PlayedLockTick(); NoDamageTick(); Stage1Probe::Get().Tick(); PowerWheelRoute::Tick(); AIOffWatchTick(); PossessWatchTick(); PortGame::KeepHeldLevel("the tick"); LevelKeepLE2::ReplayTick(); OwnCastCheckTick(); StoreCredits::Tick(); FireBlockLE2::Tick(); PhysicsWatchTick(); SceneEndTick(); GestureModeTick(); ClientEndGameLE2::Tick(); HeavyLE2::Tick(); GalaxyLE2::Tick(); HammerLE2::Tick(); ClientDeathLE2::Tick(); CoverLE2::Tick(); WheelLE2::Tick(); RankHelperLE2::Tick(); MedigelLE2::Tick(); ClientLoadoutCloseTick(); LateChainTick(EngineBridge::NowMs()); StrandedCinematicTick(EngineBridge::NowMs()); StartupCapTick(EngineBridge::NowMs()); HudWatchLE2::Tick(); MissionComputerLE2::Tick(); JokerWatchLE2::Tick(); }   // v0.19.25: item 7, the game's wheel for a client
void ProbeRun(const std::string& line) { Stage1Probe::Get().Run(line); }

} // namespace PortGame
} // namespace ME3Coop
