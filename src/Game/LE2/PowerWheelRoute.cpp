#include "PowerWheelRoute.hpp"

#include <atomic>
#include <cctype>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <vector>
#include <windows.h>

#include "Core/Log.hpp"
#include "Gamepad.hpp"
#include "GameState.hpp"
#include "Network/NetManager.hpp"
#include "PortCombat.hpp"
#include "PortGame.hpp"
#include "PortSquad.hpp"
#include "SdkLayout.hpp"

namespace ME3Coop { namespace PortGame { bool NoteOwnMelee(APawn* me, UObject* sfxPower); } }   // MeleeLE2.cpp
namespace ME3Coop {
namespace PowerWheelRoute {

using namespace Sdk;

namespace {

constexpr uint32_t kUnresolved = 0xFFFFFFFFu;
std::atomic<uint32_t> g_orderedName{ kUnresolved };   // "OnPowerOrdered"
std::atomic<uint32_t> g_castName{ kUnresolved };      // "OnPowerCast"
std::atomic<uint32_t> g_wheelShownName{ kUnresolved };// "WheelVisibilityChanged"
std::atomic<uint32_t> g_destroyedName{ kUnresolved }; // v0.21.2: "Destroyed" (a BioPlayerController's clears the GUI's Player)
std::atomic<uint32_t> g_panelRemovedName{ kUnresolved }; // v0.21.3: "OnPanelRemoved" (the wheel's CleanupReferences)
std::atomic<uint32_t> g_sessionEndedName{ kUnresolved }; // v0.21.3: "GameSessionEnded" (the same)

constexpr double kSettleMs = 1500.0;        // after a possession, before the first setup (the Possess has run its course)
constexpr double kRecheckMs = 2000.0;       // while possessed: does the wheel still list us?
constexpr int kMaxSetups = 6;               // per possession; then the wheel is left as it is (logged)
constexpr double kKeyOrderWindowMs = 600.0; // an order this soon after our own key request is the game's hotkey: not sent again
constexpr double kLocalCastWindowMs = 1500.0;

struct State {
    APawn* possessed = nullptr;
    double possessedMs = 0, nextCheckMs = 0, restoreAtMs = 0, lastWheelOpenMs = 0;
    int setups = 0;
    bool listed = false, gaveUp = false, movedToFront = false;
    std::string keptVariant;   // v0.19.28: the setup variant that listed us (tried first next time)
    // v0.19.29 (000503): `squadpawn` lists us only while the squad's m_playerPawn is the old Shepard; the game's own update
    // empties the wheel again by the next check once it is put back. So it is held: while the wheel is open (mode "open"),
    // for the whole possession ("always", probe), or never ("off").
    std::string holdMode = "open";
    bool holding = false;
    UObject* heldSquad = nullptr;
    APawn* heldShep = nullptr;
    UObject* heldOld = nullptr;
    double holdSinceMs = 0;
    int holdLogs = 0, holdRefreshes = 0;
    bool waitLogged = false;
    double openUntilMs = 0;   // v0.19.31: probe `powerwheel open <s>`
    int shepOrders = 0;
    bool keysOn = true;
    bool keyDown[8] = {};
    double lastKeyMs = 0;
    double orderMs = 0;
    std::string orderPower;
    bool localCastLogged = true;
    int unorderedCasts = 0, orders = 0;
    double ownLookMs = -1e9;          // v0.19.53: PortGameLE2 played the look of our own cast (its cast event is that)
    bool ownCastSeen = true;          // v0.19.54: its cast event logged once
    double noPowerLogMs = 0;
};
State s;

void Resolve() {
    static double nextTry = 0;
    if (g_orderedName.load() != kUnresolved && g_castName.load() != kUnresolved && g_wheelShownName.load() != kUnresolved &&
        g_destroyedName.load() != kUnresolved && g_panelRemovedName.load() != kUnresolved && g_sessionEndedName.load() != kUnresolved) return;
    const double now = EngineBridge::NowMs();
    if (now < nextTry) return;
    nextTry = now + 2000.0;
    EngineBridge& eb = EngineBridge::Get();
    FNameRaw n{};
    if (g_orderedName.load() == kUnresolved && eb.FindName("OnPowerOrdered", n)) g_orderedName.store(n.Index);
    if (g_castName.load() == kUnresolved && eb.FindName("OnPowerCast", n)) g_castName.store(n.Index);
    if (g_wheelShownName.load() == kUnresolved && eb.FindName("WheelVisibilityChanged", n)) g_wheelShownName.store(n.Index);
    if (g_destroyedName.load() == kUnresolved && eb.FindName("Destroyed", n)) g_destroyedName.store(n.Index);
    if (g_panelRemovedName.load() == kUnresolved && eb.FindName("OnPanelRemoved", n)) g_panelRemovedName.store(n.Index);
    if (g_sessionEndedName.load() == kUnresolved && eb.FindName("GameSessionEnded", n)) g_sessionEndedName.store(n.Index);
}

std::string NameOf(const UObject* o) {
    if (!o) return "none";
    EngineBridge& eb = EngineBridge::Get();
    return eb.IsLiveObject(o) ? eb.NameWithNumber(o) : "(gone)";
}

UObject* GuiManager() {
    EngineBridge& eb = EngineBridge::Get();
    UObject* pc = eb.PC();
    if (!pc || !eb.IsLiveObject(pc)) return nullptr;
    Parms::ObjectReturn r{};
    if (!eb.Call(pc, "GetScaleFormManager", "PlayerController", &r) || !r.ReturnValue) return nullptr;
    UObject* mgr = static_cast<UObject*>(r.ReturnValue);
    return (eb.IsLiveObject(mgr) && eb.IsA(mgr, "MassEffectGuiManager")) ? mgr : nullptr;
}

// v0.21.2 (people session 13 Nov, Player 2 crashed at +0xbe3e7a taking the galaxy map as Mordin): MassEffectGuiManager.Player
// was None. The map's panel change runs the wheel handler's CleanupReferences (m_pPlayerController = None); its native tick then
// takes the controller from GuiMan.Player and reads its GameModeManager2 without a check. BioPlayerController.Destroyed sets
// GuiMan.Player to None (any BioPlayerController's, through the one GUI manager), and only a PC's RegisterOnlineDelegates sets it
// again. So our own live PlayerController is written back whenever it is missing: right after a Destroyed, and every 500 ms.
void GuardGuiPlayer(const char* when, const UObject* destroyed) {
    EngineBridge& eb = EngineBridge::Get();
    UObject* pc = eb.PC();
    if (!pc || pc == destroyed || !eb.IsLiveObject(pc) || eb.IsPendingKill(pc) || !eb.IsA(pc, "BioPlayerController")) return;
    UObject* mgr = GuiManager();
    if (!mgr) return;
    UObject*& player = Field<UObject*>(mgr, GuiManager_Player);
    if (player == pc) return;
    const bool gone = !player || player == destroyed || !eb.IsLiveObject(player) || eb.IsPendingKill(player) ||
                      !eb.IsA(player, "PlayerController");
    if (!gone) return;   // another live controller (a load in progress): the game's own
    static int logs = 0;
    const std::string was = player ? (eb.IsLiveObject(player) ? eb.NameWithNumber(player) + " (destroyed)" : std::string("(freed)")) : "None";
    player = pc;
    if (logs < 20) {
        ++logs;
        Log(std::string("PowerWheelRoute: the GUI's player controller was ") + was + " (" + when + "); set back to our " +
            eb.NameWithNumber(pc) + " (the power wheel's tick reads it when the galaxy map or a menu opens)");
    }
}

UObject* Handler() {
    EngineBridge& eb = EngineBridge::Get();
    UObject* mgr = GuiManager();
    if (!mgr) return nullptr;
    UObject* h = Field<UObject*>(mgr, GuiManager_PowerWheelHandler);
    return (h && eb.IsLiveObject(h) && eb.IsA(h, "SFXSFHandler_PowerWheel")) ? h : nullptr;
}

// v0.19.26 (me2-qa's 000489): the wheel's rows follow the squad's member order (after the hand-back Jacob, Shepard,
// Miranda, as BioPlayerController.Possess and our re-add left them). The squad the wheel reads, its order, and moving a
// member to the front (FMemberData is plain data: two vectors, pointers, an FName, a flag word).
UObject* SquadOf(UObject* h) {
    EngineBridge& eb = EngineBridge::Get();
    UObject* sq = h ? Field<UObject*>(h, PowerWheel_PlayerSquad) : nullptr;
    if (sq && eb.IsLiveObject(sq) && eb.IsA(sq, "BioBaseSquad")) return sq;
    UObject* wi = eb.WorldInfo();
    if (!wi || !eb.IsA(wi, "BioWorldInfo")) return nullptr;
    sq = Field<UObject*>(wi, BioWorldInfo_PlayerSquad);
    return (sq && eb.IsLiveObject(sq) && eb.IsA(sq, "BioBaseSquad")) ? sq : nullptr;
}

TArray<uint8_t>* MembersOf(UObject* squad) {
    if (!squad) return nullptr;
    auto& m = Field<TArray<uint8_t>>(squad, BioBaseSquad_Members);
    return (m.Data && m.Count > 0 && m.Count <= 16) ? &m : nullptr;
}

APawn* MemberAt(const TArray<uint8_t>& m, int i) {
    return Field<APawn*>(m.Data + static_cast<size_t>(i) * MemberData_Size, MemberData_SquadMember);
}

int MemberIndex(UObject* squad, APawn* p) {
    TArray<uint8_t>* m = MembersOf(squad);
    if (!m || !p) return -1;
    for (int i = 0; i < m->Count; ++i) if (MemberAt(*m, i) == p) return i;
    return -1;
}

bool MoveToFront(UObject* squad, APawn* p, int& from) {
    from = MemberIndex(squad, p);
    TArray<uint8_t>* m = MembersOf(squad);
    if (!m || from <= 0) return false;
    uint8_t tmp[MemberData_Size];
    uint8_t* a = m->Data;
    uint8_t* b = m->Data + static_cast<size_t>(from) * MemberData_Size;
    memcpy(tmp, a, MemberData_Size);
    memcpy(a, b, MemberData_Size);
    memcpy(b, tmp, MemberData_Size);
    return true;
}

std::string SquadLine(UObject* h) {
    EngineBridge& eb = EngineBridge::Get();
    UObject* squad = SquadOf(h);
    if (!squad) return "; no squad";
    UObject* wheelSquad = h ? Field<UObject*>(h, PowerWheel_PlayerSquad) : nullptr;
    std::string out = "; squad " + NameOf(squad) + (wheelSquad == squad ? "" : " (the wheel's: " + NameOf(wheelSquad) + ")") + " [";
    if (TArray<uint8_t>* m = MembersOf(squad)) {
        for (int i = 0; i < m->Count; ++i) {
            APawn* p = MemberAt(*m, i);
            out += (i ? ", " : "") + NameOf(p);
            if (p && eb.IsLiveObject(p)) {
                AController* c = eb.ControllerOf(p);
                out += std::string(" (") + (c == static_cast<AController*>(eb.PC()) ? "us" : NameOf(c)) + ")";
            }
        }
    }
    out += "]";
    if (eb.IsA(squad, "BioPlayerSquad"))
        out += ", player pawn " + NameOf(Field<UObject*>(squad, BioPlayerSquad_PlayerPawn)) + ", initial " +
               NameOf(Field<UObject*>(squad, BioPlayerSquad_InitialPlayerPawn));
    if (UObject* pc = eb.PC()) out += ", our controller's pawn " + NameOf(Field<UObject*>(pc, Controller_Pawn));
    return out;
}

TArray<uint8_t>& Icons(UObject* h) { return Field<TArray<uint8_t>>(h, PowerWheel_PowerIcons); }

// One of the three rows is our pawn and at least one power icon is its (v0.19.28: any row; a hench row works too: its
// picks are orders for that pawn, which OnAfter sends to the host).
bool ListsUs(UObject* h, APawn* me) {
    if (!h || !me) return false;
    if (Field<APawn*>(h, PowerWheel_ShepardPawn) != me && Field<APawn*>(h, PowerWheel_Hench1Pawn) != me &&
        Field<APawn*>(h, PowerWheel_Hench2Pawn) != me) return false;
    auto& icons = Icons(h);
    if (!icons.Data || icons.Count <= 0 || icons.Count > 64) return false;
    for (int i = 0; i < icons.Count; ++i)
        if (Field<APawn*>(icons.Data + static_cast<size_t>(i) * PowerWheelIcon_Size, PowerWheelIcon_Pawn) == me) return true;
    return false;
}

std::string Describe(UObject* h) {
    if (!h) return "no wheel handler";
    EngineBridge& eb = EngineBridge::Get();
    std::string out = "Shepard row " + NameOf(Field<UObject*>(h, PowerWheel_ShepardPawn)) + ", hench1 " +
                      NameOf(Field<UObject*>(h, PowerWheel_Hench1Pawn)) + ", hench2 " + NameOf(Field<UObject*>(h, PowerWheel_Hench2Pawn)) +
                      ", controller " + NameOf(Field<UObject*>(h, PowerWheel_PlayerController)) + ", squad pop " +
                      std::to_string(Field<int32_t>(h, PowerWheel_ProcessedSquadPop)) + ", mode " +
                      std::to_string(Field<uint8_t>(h, PowerWheel_Mode));
    out += SquadLine(h);
    auto& icons = Icons(h);
    if (!icons.Data || icons.Count <= 0 || icons.Count > 64) return out + ", icons " + std::to_string(icons.Count);
    out += ", icons " + std::to_string(icons.Count) + ":";
    int shown = 0;
    for (int i = 0; i < icons.Count; ++i) {
        const uint8_t* ic = icons.Data + static_cast<size_t>(i) * PowerWheelIcon_Size;
        UObject* power = Field<UObject*>(ic, PowerWheelIcon_Power);
        if (!power) continue;
        if (++shown > 16) { out += " ..."; break; }
        char b[48];
        snprintf(b, sizeof(b), "#%d f%X s%u", Field<int32_t>(ic, PowerWheelIcon_ID), Field<uint32_t>(ic, PowerWheelIcon_Flags),
                 static_cast<unsigned>(Field<uint8_t>(ic, PowerWheelIcon_State)));
        out += " [" + std::to_string(i) + " " + NameOf(Field<UObject*>(ic, PowerWheelIcon_Pawn)) + ": " +
               eb.FNameToString(Field<FNameRaw>(ic, PowerWheelIcon_Name)) + " " + b + "]";
    }
    if (!shown) out += " (no icon has a power)";
    return out;
}

bool RunSetup(UObject* h) {
    Parms::NoParms p{};
    return EngineBridge::Get().Call(h, "SetupPlayerPowers", "SFXSFHandler_PowerWheel", &p);
}

// The squad member other than `me` whose Controller is still our PlayerController (our Shepard after Possess(squadmate)).
APawn* OldShepard(UObject* h, APawn* me) {
    EngineBridge& eb = EngineBridge::Get();
    TArray<uint8_t>* m = MembersOf(SquadOf(h));
    AController* pc = static_cast<AController*>(eb.PC());
    if (!m || !pc) return nullptr;
    for (int i = 0; i < m->Count; ++i) {
        APawn* p = MemberAt(*m, i);
        // v0.19.42: or held by the cast controller the port gave it for the host's casts
        if (p && p != me && eb.IsLiveObject(p) && (eb.ControllerOf(p) == pc || IsCastController(eb.ControllerOf(p)))) return p;
    }
    return nullptr;
}

// v0.19.28: one setup with something SetupPlayerPowers may read changed for that call only.
//   ctrl      the old Shepard's Controller cleared
//   pcpawn    our PlayerController's Pawn = the old Shepard (the game's own setup only ever runs for Shepard)
//   squadpawn the squad's m_playerPawn = the old Shepard
//   both      pcpawn + squadpawn
bool TryVariant(UObject* h, APawn* me, const std::string& v) {
    EngineBridge& eb = EngineBridge::Get();
    APawn* shep = OldShepard(h, me);
    UObject* pc = eb.PC();
    UObject* squad = SquadOf(h);
    if (!shep || !pc) { Log("PowerWheelRoute: variant " + v + ": no old Shepard with our controller in the squad"); return false; }
    const bool setCtrl = v == "ctrl";
    const bool setPc = v == "pcpawn" || v == "both";
    const bool setSquad = (v == "squadpawn" || v == "both") && squad && eb.IsA(squad, "BioPlayerSquad");
    if (!setCtrl && !setPc && !setSquad) { Log("PowerWheelRoute: variant " + v + ": nothing to change"); return false; }
    AController* oldCtrl = eb.ControllerOf(shep);
    APawn* oldPcPawn = Field<APawn*>(pc, Controller_Pawn);
    UObject* oldSquadPawn = setSquad ? Field<UObject*>(squad, BioPlayerSquad_PlayerPawn) : nullptr;
    if (setCtrl) Field<AController*>(shep, Pawn_Controller) = nullptr;
    if (setPc) Field<APawn*>(pc, Controller_Pawn) = shep;
    if (setSquad) Field<UObject*>(squad, BioPlayerSquad_PlayerPawn) = shep;
    Field<int32_t>(h, PowerWheel_ProcessedSquadPop) = 0;
    const bool ran = RunSetup(h);
    const std::string during = Describe(h);
    if (setCtrl) Field<AController*>(shep, Pawn_Controller) = oldCtrl;
    if (setPc) Field<APawn*>(pc, Controller_Pawn) = oldPcPawn;
    if (setSquad) Field<UObject*>(squad, BioPlayerSquad_PlayerPawn) = oldSquadPawn;
    const bool listed = ListsUs(h, me);
    Log("PowerWheelRoute: variant " + v + " (" + NameOf(shep) + ")" + (ran ? "" : " [the call failed]") + ": " +
        (listed ? "LISTS " + eb.NameWithNumber(me) : std::string("lists nobody of ours")) + "; while it held: " + during +
        "; after the put-back: rows " + NameOf(Field<UObject*>(h, PowerWheel_ShepardPawn)) + "/" + NameOf(Field<UObject*>(h, PowerWheel_Hench1Pawn)) +
        "/" + NameOf(Field<UObject*>(h, PowerWheel_Hench2Pawn)) + ", pop " + std::to_string(Field<int32_t>(h, PowerWheel_ProcessedSquadPop)));
    return listed;
}

constexpr double kMaxOpenHoldMs = 60000.0;   // an "open" hold with no close seen is put back after this
constexpr int kMaxHoldLogs = 40;

bool HoldLog() { return ++s.holdLogs <= kMaxHoldLogs; }

// v0.19.29: the squad's m_playerPawn = the old Shepard until EndHold, and the wheel set up while it holds.
bool BeginHold(UObject* h, APawn* me, const char* why) {
    EngineBridge& eb = EngineBridge::Get();
    if (s.holding) {
        if (ListsUs(h, me)) return true;
        Field<int32_t>(h, PowerWheel_ProcessedSquadPop) = 0;
        RunSetup(h);
        const bool listed = ListsUs(h, me);
        if (++s.holdRefreshes <= 10)
            Log(std::string("PowerWheelRoute: holding, but the wheel had dropped ") + eb.NameWithNumber(me) + " (" + why + "); set up again: " +
                (listed ? std::string("listed") : "still not listed: " + Describe(h)) + " (" + std::to_string(s.holdRefreshes) + " of 10 logged)");
        return listed;
    }
    APawn* shep = OldShepard(h, me);
    UObject* squad = SquadOf(h);
    if (!shep || !squad || !eb.IsA(squad, "BioPlayerSquad")) {
        if (HoldLog())
            Log(std::string("PowerWheelRoute: can't hold the squad's player pawn (") + why + "): " +
                (shep ? "no BioPlayerSquad" : "no old Shepard with our controller in the squad"));
        return false;
    }
    s.heldOld = Field<UObject*>(squad, BioPlayerSquad_PlayerPawn);
    s.heldSquad = squad;
    s.heldShep = shep;
    s.holding = true;
    s.holdSinceMs = EngineBridge::NowMs();
    Field<UObject*>(squad, BioPlayerSquad_PlayerPawn) = shep;
    Field<int32_t>(h, PowerWheel_ProcessedSquadPop) = 0;
    RunSetup(h);
    const bool listed = ListsUs(h, me);
    if (HoldLog())
        Log("PowerWheelRoute: holding the squad's player pawn = " + NameOf(shep) + " (was " + NameOf(s.heldOld) + "; " + why + ", mode " +
            s.holdMode + "): " + (listed ? "lists " + eb.NameWithNumber(me) + ": " : std::string("lists nobody of ours: ")) + Describe(h));
    return listed;
}

// Puts m_playerPawn back, unless the game changed it meanwhile or our controller's pawn is no longer the squadmate we held
// for (a hand-back's Possess(Shepard) while Shepard is held keeps Shepard, which is what the game would have set).
void EndHold(const char* why) {
    if (!s.holding) return;
    s.holding = false;
    EngineBridge& eb = EngineBridge::Get();
    UObject* squad = s.heldSquad;
    UObject* pc = eb.PC();
    std::string what;
    if (!squad || !eb.IsLiveObject(squad)) what = "the squad is gone";
    else if (Field<UObject*>(squad, BioPlayerSquad_PlayerPawn) != s.heldShep)
        what = "the game had changed it to " + NameOf(Field<UObject*>(squad, BioPlayerSquad_PlayerPawn)) + "; left";
    else if (!s.possessed || !pc || Field<APawn*>(pc, Controller_Pawn) != s.possessed)
        what = "we no longer play the squadmate; left as " + NameOf(s.heldShep);
    else if (s.heldOld && !eb.IsLiveObject(s.heldOld)) what = "what it was is gone; left as " + NameOf(s.heldShep);
    else { Field<UObject*>(squad, BioPlayerSquad_PlayerPawn) = s.heldOld; what = "put back to " + NameOf(s.heldOld); }
    if (HoldLog())
        Log("PowerWheelRoute: the squad's player pawn hold ended (" + std::string(why) + ", held " +
            std::to_string(static_cast<int>(EngineBridge::NowMs() - s.holdSinceMs)) + " ms): " + what);
    s.heldSquad = nullptr;
    s.heldShep = nullptr;
    s.heldOld = nullptr;
}

bool HoldsWheel() { return s.keptVariant == "squadpawn" && s.holdMode != "off"; }

// The wheel set up for `me` (our possessed squadmate). Logs every step.
void Ensure(APawn* me, const char* why) {
    EngineBridge& eb = EngineBridge::Get();
    UObject* h = Handler();
    if (!h) {
        if (++s.setups >= kMaxSetups) { s.gaveUp = true; Log("PowerWheelRoute: no power wheel handler here (" + std::string(why) + "); giving up for this possession"); }
        return;
    }
    if (ListsUs(h, me)) { s.listed = true; return; }
    if (HoldsWheel()) return;   // v0.19.29: set up while held (each time the wheel opens, or all along); see OnAfter/Tick
    if (!s.keptVariant.empty() && TryVariant(h, me, s.keptVariant)) { s.listed = true; return; }   // v0.19.28: what worked before
    if (++s.setups > kMaxSetups) {
        s.gaveUp = true;
        Log("PowerWheelRoute: the wheel still doesn't list " + eb.NameWithNumber(me) + " after " + std::to_string(kMaxSetups) +
            " setups; left as it is: " + Describe(h));
        return;
    }
    Log("PowerWheelRoute: setting the wheel up for " + eb.NameWithNumber(me) + " (" + why + "); before: " + Describe(h));
    const bool ran = RunSetup(h);
    if (ListsUs(h, me)) {
        s.listed = true;
        Log("PowerWheelRoute: SetupPlayerPowers listed " + eb.NameWithNumber(me) + ": " + Describe(h));
        return;
    }
    // v0.19.26: the rows follow the squad's order, so our squadmate goes to the front of the squad (back in it first if the
    // game's Possess left it out).
    UObject* squad = SquadOf(h);
    if (squad && MemberIndex(squad, me) < 0) {
        const int idx = PortGame::RejoinSquad(me);
        Log("PowerWheelRoute: " + eb.NameWithNumber(me) + " isn't in the squad; AddMember -> " + std::to_string(idx));
    }
    int from = -1;
    if (squad && MoveToFront(squad, me, from)) {
        s.movedToFront = true;
        Field<int32_t>(h, PowerWheel_ProcessedSquadPop) = 0;
        RunSetup(h);
        s.listed = ListsUs(h, me);
        Log("PowerWheelRoute: moved " + eb.NameWithNumber(me) + " to the front of the squad (it was member " + std::to_string(from) +
            ") and set the wheel up: " + (s.listed ? "listed: " : "still not listed: ") + Describe(h));
        if (s.listed) return;
    }
    // v0.19.28 (000496/000499): the move to the front and clearing the old Shepard's controller both left every row empty
    // (`squad pop 1`). Each variant changes one thing SetupPlayerPowers may read for the setup only, logs the rows while it
    // holds, then puts it back. A variant that lists us (in any row) is kept.
    for (const char* v : { "ctrl", "pcpawn", "squadpawn", "both" }) {
        if (TryVariant(h, me, v)) {
            s.listed = true;
            s.keptVariant = v;
            if (HoldsWheel()) {
                Log("PowerWheelRoute: kept variant squadpawn; the squad's player pawn is held " +
                    std::string(s.holdMode == "always" ? "from now until the hand-back" : "while the wheel is open"));
                if (s.holdMode == "always") BeginHold(h, me, "kept variant");
            }
            return;
        }
    }
    Log(std::string("PowerWheelRoute: SetupPlayerPowers ") + (ran ? "ran" : "could not be called") + " and the wheel lists " +
        NameOf(Field<UObject*>(h, PowerWheel_ShepardPawn)) + "; writing " + eb.NameWithNumber(me) + " into its Shepard row");
    Field<APawn*>(h, PowerWheel_ShepardPawn) = me;
    Field<int32_t>(h, PowerWheel_ProcessedSquadPop) = 0;
    RunSetup(h);
    s.listed = ListsUs(h, me);
    Log(std::string("PowerWheelRoute: after the write: ") + (s.listed ? "listed: " : "still not listed: ") + Describe(h));
}

// v0.19.31 (me2-qa, 000507): the wheel opened and closed the game's way (the watcher can't hold the wheel key and click).
bool WheelMode(bool open) {
    EngineBridge& eb = EngineBridge::Get();
    UObject* pc = eb.PC();
    UObject* mgr = (pc && eb.IsA(pc, "BioPlayerController")) ? Field<UObject*>(pc, BioPC_GameModeManager2) : nullptr;
    if (!mgr || !eb.IsLiveObject(mgr)) return false;
    Parms::GameModeChange p{};
    p.Mode = GameMode_PowerWheel;
    return eb.Call(mgr, open ? "EnableMode" : "DisableMode", "SFXGameModeManager", &p);
}

// v0.19.31 (me2-qa, 000507): where each squad member stands relative to our pawn (does Jacob follow Miranda?).
std::string SquadDistances(UObject* h, APawn* me) {
    EngineBridge& eb = EngineBridge::Get();
    TArray<uint8_t>* m = MembersOf(SquadOf(h));
    if (!m || !me) return "no squad or pawn";
    const FVectorRaw at = Field<FVectorRaw>(me, Actor_Location);
    std::string out;
    for (int i = 0; i < m->Count; ++i) {
        APawn* p = MemberAt(*m, i);
        if (!p || !eb.IsLiveObject(p)) continue;
        const FVectorRaw l = Field<FVectorRaw>(p, Actor_Location);
        const float dx = l.X - at.X, dy = l.Y - at.Y, dz = l.Z - at.Z;
        char b[64];
        snprintf(b, sizeof(b), " %.0f units", std::sqrt(dx * dx + dy * dy + dz * dz));
        out += (out.empty() ? "" : ", ") + NameOf(p) + (p == me ? " (us)" : b);
    }
    UObject* sq = SquadOf(h);
    if (sq && eb.IsA(sq, "BioPlayerSquad")) out += "; squad player pawn " + NameOf(Field<UObject*>(sq, BioPlayerSquad_PlayerPawn));
    return out;
}

int PowerIndex(const std::string& name) {
    const auto& mine = PortCombat::Get().MyPowers();
    for (size_t i = 0; i < mine.size(); ++i) if (mine[i] == name) return static_cast<int>(i);
    auto low = [](std::string t) { for (auto& c : t) c = static_cast<char>(std::tolower(static_cast<unsigned char>(c))); return t; };
    const std::string l = low(name);
    for (size_t i = 0; i < mine.size(); ++i) if (low(mine[i]) == l) return static_cast<int>(i);
    return -1;
}

bool Routing() {
    NetManager& net = NetManager::Get();
    return net.IsClient() && net.IsHandshaken() && GameState::Get().Settings().powerHotkeys.load();
}

std::string MyList() {
    std::string list;
    for (const auto& p : PortCombat::Get().MyPowers()) list += (list.empty() ? "" : ", ") + p;
    return list.empty() ? "none" : list;
}

void KeysTick(APawn* me, double now) {
    GameState& gs = GameState::Get();
    const bool free = s.keysOn && me && Routing() && !gs.chatOpen.load() && !gs.overlayVisible.load() &&
                      EngineBridge::Get().CurrentGameMode() == 0;
    for (int i = 0; i < 8; ++i) {
        const bool down = free && Gamepad::KeyDown(static_cast<uint32_t>('1' + i));
        const bool pressed = down && !s.keyDown[i];
        s.keyDown[i] = down;
        if (!pressed) continue;
        const auto& mine = PortCombat::Get().MyPowers();
        if (i >= static_cast<int>(mine.size())) {
            if (now - s.noPowerLogMs > 3000.0) {
                s.noPowerLogMs = now;
                Log("PowerWheelRoute: key " + std::to_string(i + 1) + ": no power there (" + EngineBridge::Get().NameWithNumber(me) +
                    "'s powers: " + MyList() + ")");
            }
            continue;
        }
        s.lastKeyMs = now;
        Log("PowerWheelRoute: key " + std::to_string(i + 1) + " = " + mine[static_cast<size_t>(i)]);
        PortCombat::Get().RequestPower(i);   // logs `PortCombat: Alt+N <power>: asked the host`
    }
}

} // namespace

void NoteOwnLook() { s.ownLookMs = EngineBridge::NowMs(); s.ownCastSeen = false; }

bool IsWatched(const FNameRaw& fname) {
    if (fname.Number != 0) return false;
    const uint32_t i = fname.Index;
    return i == g_orderedName.load(std::memory_order_relaxed) || i == g_castName.load(std::memory_order_relaxed) ||
           i == g_wheelShownName.load(std::memory_order_relaxed) || i == g_destroyedName.load(std::memory_order_relaxed) ||
           i == g_panelRemovedName.load(std::memory_order_relaxed) || i == g_sessionEndedName.load(std::memory_order_relaxed);
}

void OnAfter(UObject* object, const FNameRaw& fname, void* parms) {
    // v0.21.3 (me2-qa 001358: v0.21.2 still crashed at +0xbe3e7a, and GuiMan.Player was never None): the wheel handler's native tick
    // takes m_pPlayerController at its start (+0xbe3c7c), then its own calls (+0xbe3d1e .. +0xbe3e6d) hide the panel as the galaxy map
    // opens: OnPanelRemoved -> CleanupReferences sets it to None, and the same tick reads it at +0xbe3e7a. Those are events (they reach
    // ProcessEvent), so right after one our live PlayerController goes back into m_pPlayerController (only that field; the pawns stay
    // cleared, and the next setup fills them).
    if (object && (fname.Index == g_panelRemovedName.load() || fname.Index == g_sessionEndedName.load())) {
        EngineBridge& eb = EngineBridge::Get();
        if (!eb.IsA(object, "SFXSFHandler_PowerWheel")) return;
        UObject*& ctl = Field<UObject*>(object, PowerWheel_PlayerController);
        UObject* pc = eb.PC();
        static int logs = 0;
        if (!ctl && pc && eb.IsLiveObject(pc) && !eb.IsPendingKill(pc) && eb.IsA(pc, "BioPlayerController")) {
            ctl = pc;
            if (logs++ < 20)
                Log("PowerWheelRoute: the wheel's " + std::string(fname.Index == g_panelRemovedName.load() ? "OnPanelRemoved" : "GameSessionEnded") +
                    " cleared its player controller; set back to our " + eb.NameWithNumber(pc) + " (its tick reads it next; the galaxy map crash)");
        }
        return;
    }
    if (object && fname.Index == g_destroyedName.load()) {   // v0.21.2
        EngineBridge& eb = EngineBridge::Get();
        if (eb.IsA(object, "BioPlayerController")) {
            Log("PowerWheelRoute: " + eb.NameWithNumber(object) + " was destroyed" + (object == eb.PC() ? " (our own PlayerController)" : ""));
            GuardGuiPlayer("a BioPlayerController's Destroyed", object);
        }
        return;
    }
    APawn* me = s.possessed;
    if (!me || !object) return;
    EngineBridge& eb = EngineBridge::Get();
    const double now = EngineBridge::NowMs();
    if (fname.Index == g_wheelShownName.load()) {
        if (!parms || !eb.IsA(object, "SFXSFHandler_PowerWheel")) return;
        const bool visible = *static_cast<const uint32_t*>(parms) != 0;
        if (HoldsWheel()) {   // v0.19.29
            if (!visible) { if (s.holdMode == "open") EndHold("the wheel closed"); return; }
            s.listed = BeginHold(object, me, "the wheel opened");
            return;
        }
        if (!visible || s.gaveUp) return;
        if (ListsUs(object, me)) return;
        if (now - s.lastWheelOpenMs < 1000.0) return;
        s.lastWheelOpenMs = now;
        s.listed = false;
        Ensure(me, "the wheel opened listing someone else");
        return;
    }
    if (object != me) {
        // v0.19.28: with a variant the wheel can list our old (hidden) Shepard's powers too; an order for him is cancelled.
        if (fname.Index == g_orderedName.load() && parms && Routing() && s.listed && eb.IsA(object, "Pawn") &&
            eb.ControllerOf(static_cast<APawn*>(object)) == static_cast<AController*>(eb.PC())) {
            const auto* p = static_cast<const Parms::PowerOrdered*>(parms);
            Parms::CancelLastOrderedPower c{};
            c.oOrderedPawn = object;
            c.nmPower = p->nmPower;
            const bool cancelled = eb.Call(eb.PC(), "CancelLastOrderedPower", "BioPlayerController", &c);
            if (++s.shepOrders <= 10)
                Log("PowerWheelRoute: " + eb.NameWithNumber(object) + " (our Shepard, not played here) was ordered to use " +
                    eb.FNameToString(p->nmPower) + ": " + (cancelled ? "cancelled" : "NOT cancelled") + " (" +
                    std::to_string(s.shepOrders) + " of 10 logged)");
        }
        return;
    }
    if (fname.Index == g_orderedName.load()) {
        if (!parms || !Routing()) return;
        if (now - s.ownLookMs < 250.0) return;   // v0.19.53: an order our own look raised (never sent again)
        const auto* p = static_cast<const Parms::PowerOrdered*>(parms);
        const std::string power = eb.FNameToString(p->nmPower);
        const std::string target = p->oTargetActor ? NameOf(static_cast<UObject*>(p->oTargetActor)) : "none";
        ++s.orders;
        std::string asked;
        if (now - s.lastKeyMs < kKeyOrderWindowMs) asked = "not sent again (our key asked the host " +
                                                          std::to_string(static_cast<int>(now - s.lastKeyMs)) + " ms ago)";
        else if (const int idx = PowerIndex(power); idx >= 0) {
            APawn* aim = nullptr;   // v0.19.26: the order's own target (000489: the crosshair's was another enemy)
            if (p->oTargetActor && eb.IsLiveObject(static_cast<UObject*>(p->oTargetActor)) && eb.IsA(static_cast<UObject*>(p->oTargetActor), "Pawn"))
                aim = static_cast<APawn*>(p->oTargetActor);
            PortCombat::Get().RequestPower(idx, aim);
            asked = "asked the host";
        }
        else asked = "not one of its powers here (" + MyList() + "), not sent";
        Parms::CancelLastOrderedPower c{};
        c.oOrderedPawn = me;
        c.nmPower = p->nmPower;
        UObject* pc = eb.PC();
        const bool cancelled = pc && eb.Call(pc, "CancelLastOrderedPower", "BioPlayerController", &c);
        Log("PowerWheelRoute: " + eb.NameWithNumber(me) + " was ordered to use " + power + " (target " + target + "): " + asked +
            "; our own order " + (cancelled ? "cancelled" : "NOT cancelled (the call failed)"));
        s.orderMs = now;
        s.orderPower = power;
        s.localCastLogged = false;
        return;
    }
    if (fname.Index == g_castName.load()) {
        if (parms && PortGame::NoteOwnMelee(me, *static_cast<UObject**>(parms))) return;   // v0.21.335: our melee, shown on the host
        if (now - s.ownLookMs < 3000.0) {   // v0.19.53: our own look (PortCastFx logs it)
            if (!s.ownCastSeen) {   // v0.19.54: QA 000648 saw nothing play; did the game cast it at all?
                s.ownCastSeen = true;
                Log("PowerWheelRoute: our own look's cast event came " + std::to_string(static_cast<int>(now - s.ownLookMs)) + " ms after it started");
            }
            return;
        }
        if (!s.localCastLogged && now - s.orderMs < kLocalCastWindowMs) {
            s.localCastLogged = true;
            Log("PowerWheelRoute: our own cast of " + s.orderPower + " still ran here " + std::to_string(static_cast<int>(now - s.orderMs)) +
                " ms after the cancel (the host casts it too: its damage may count twice)");
        } else if (now - s.orderMs >= kLocalCastWindowMs && ++s.unorderedCasts <= 5) {
            UObject* power = parms ? *static_cast<UObject**>(parms) : nullptr;
            Log("PowerWheelRoute: " + eb.NameWithNumber(me) + " cast " + NameOf(power) + " here with no order we saw (" +
                std::to_string(s.unorderedCasts) + " of 5 logged)");
        }
    }
}

// v0.21.137 / v0.21.167: a wheel handler without its controller gets our live PlayerController back (before our tick and, since
// v0.21.167, right after the game's PlayerTick too: me2-qa 003402's client crashed at +0xbe3e7a 0.3 s after its own Return closed
// a message box; that input runs inside PlayerTick, after our tick, and the wheel's native GUI tick read the None the same frame)
void GuardWheelController(const char* when) {
    // v0.21.137 (me2-qa 003228, Overlord's third base: the client crashed at +0xbe3e7a again, 0xA68 read off a None m_pPlayerController,
    // as the host's arrival scene started; neither OnPanelRemoved nor GameSessionEnded reached ProcessEvent, so v0.21.3's set-back never
    // ran): every tick, a wheel handler without its controller gets our live PlayerController back before its own tick reads it.
    {
        EngineBridge& eb = EngineBridge::Get();
        UObject* pc = eb.PC();
        if (pc && eb.IsLiveObject(pc) && !eb.IsPendingKill(pc) && eb.IsA(pc, "BioPlayerController")) {
            if (UObject* h = Handler()) {
                UObject*& ctl = Field<UObject*>(h, PowerWheel_PlayerController);
                if (!ctl) {
                    ctl = pc;
                    static int logs = 0;
                    if (logs++ < 20) {
                        UObject* mgr = GuiManager();
                        UObject* gp = mgr ? Field<UObject*>(mgr, GuiManager_Player) : nullptr;
                        Log("PowerWheelRoute: the wheel's player controller was None outside its own events (" + std::string(when) + "); set back to our " + eb.NameWithNumber(pc) +
                            " (the GUI's player " + (gp ? (eb.IsLiveObject(gp) ? eb.NameWithNumber(gp) : std::string("(freed)")) : std::string("None")) +
                            ", game mode " + std::to_string(eb.CurrentGameMode()) + ")");
                    }
                }
            }
        }
    }
}

void Tick() {
    Resolve();
    const double now = EngineBridge::NowMs();
    static double nextGuard = 0;
    if (now >= nextGuard) { nextGuard = now + 500.0; GuardGuiPlayer("the 500 ms check", nullptr); }   // v0.21.2
    GuardWheelController("before our tick");
    NetManager& net = NetManager::Get();
    APawn* me = net.IsClient() ? PortSquad::Get().PossessedPawn() : nullptr;
    if (me != s.possessed) {
        EndHold("the possession changed");   // v0.19.29: before s.possessed moves (EndHold checks it)
        s.holdLogs = s.holdRefreshes = 0;
        s.waitLogged = false;
        if (s.possessed && !me) s.restoreAtMs = now + kSettleMs;   // handed back: set the wheel up for Shepard again
        s.possessed = me;
        s.possessedMs = now;
        s.nextCheckMs = now + kSettleMs;
        s.setups = 0;
        s.listed = s.gaveUp = false;
        s.keptVariant.clear();
        s.shepOrders = 0;
        s.unorderedCasts = 0;
        if (me) s.restoreAtMs = 0;
    }
    if (s.restoreAtMs > 0 && now >= s.restoreAtMs) {
        s.restoreAtMs = 0;
        if (UObject* h = Handler()) {
            // v0.19.26: the game's Possess(Shepard) re-adds Shepard at the end and our re-add puts the squadmate after
            // him (000489: [Jacob, Shepard, Miranda], Jacob in the Shepard row). Shepard goes back to the front first.
            int from = -1;
            APawn* shep = EngineBridge::Get().PlayerPawn();
            if (UObject* squad = SquadOf(h); squad && shep && MoveToFront(squad, shep, from)) {
                Field<int32_t>(h, PowerWheel_ProcessedSquadPop) = 0;
                Log("PowerWheelRoute: handed back; moved " + NameOf(shep) + " to the front of the squad (it was member " +
                    std::to_string(from) + (s.movedToFront ? "; we had moved our squadmate there" : "") + ")");
            }
            s.movedToFront = false;
            const bool ran = RunSetup(h);
            Log(std::string("PowerWheelRoute: handed back; the wheel set up again ") + (ran ? "" : "(the call failed) ") + "for " +
                NameOf(EngineBridge::Get().PlayerPawn()) + ": " + Describe(h));
        }
    }
    if (s.openUntilMs > 0 && now >= s.openUntilMs) {
        s.openUntilMs = 0;
        Log(std::string("Probe: powerwheel open: time is up; closing the wheel: ") + (WheelMode(false) ? "DisableMode called" : "the call failed"));
    }
    // v0.19.32 (000515): not while the probe holds the wheel open (an `open 120` lost its hold at 60 s).
    if (s.holding && s.holdMode == "open" && s.openUntilMs <= 0 && now - s.holdSinceMs > kMaxOpenHoldMs) EndHold("no close seen in 60 s");
    if (me && !s.gaveUp && now >= s.nextCheckMs) {
        s.nextCheckMs = now + kRecheckMs;
        if (!EngineBridge::Get().IsLiveObject(me)) return;
        UObject* h = Handler();
        if (HoldsWheel() && h) {   // v0.19.29: no setup every 2 s (000503: 284 of them); the hold sets the wheel up
            if (s.holding || s.holdMode == "always") s.listed = BeginHold(h, me, "the recheck");
            else if (!s.waitLogged) {
                s.waitLogged = true;
                Log("PowerWheelRoute: the wheel is set up for " + EngineBridge::Get().NameWithNumber(me) + " each time it opens");
            }
            KeysTick(me, now);
            return;
        }
        if (h && ListsUs(h, me)) {
            if (!s.listed) { s.listed = true; Log("PowerWheelRoute: the wheel lists " + EngineBridge::Get().NameWithNumber(me) + ": " + Describe(h)); }
        } else {
            if (s.listed) Log("PowerWheelRoute: the wheel stopped listing " + EngineBridge::Get().NameWithNumber(me) + ": " + Describe(h));
            s.listed = false;
            Ensure(me, s.setups == 0 ? "after the possession" : "the recheck");
        }
    }
    KeysTick(me, now);
}

void Probe(const std::string& argsIn) {
    EngineBridge& eb = EngineBridge::Get();
    std::string args = argsIn;
    const size_t sp = args.find(' ');
    const std::string cmd = args.substr(0, sp);
    const std::string rest = sp == std::string::npos ? "" : args.substr(sp + 1);
    UObject* h = Handler();
    APawn* me = PortSquad::Get().PossessedPawn();
    if (cmd.empty() || cmd == "dump") {
        Log("Probe: powerwheel: " + Describe(h) + "; possessed " + NameOf(me) + ", our pawn " + NameOf(eb.PlayerPawn()) +
            ", orders seen " + std::to_string(s.orders) + ", keys " + (s.keysOn ? "on" : "off") + ", powers " + MyList());
    } else if (cmd == "guiplayer") {   // v0.21.2: `powerwheel guiplayer [clear]` (the 13 Nov crash's state, for the guard's test)
        UObject* mgr = GuiManager();
        if (!mgr) { Log("Probe: powerwheel guiplayer: no GUI manager"); return; }
        UObject*& player = Field<UObject*>(mgr, GuiManager_Player);
        const std::string was = NameOf(player);
        if (rest == "clear") player = nullptr;
        Log("Probe: powerwheel guiplayer: the GUI's player controller " + was + (rest == "clear" ? " -> None (the guard sets it back within 0.5 s)" : "") +
            "; the wheel's own " + NameOf(h ? Field<UObject*>(h, PowerWheel_PlayerController) : nullptr) + ", ours " + NameOf(eb.PC()));
    } else if (cmd == "setup") {
        if (!h) { Log("Probe: powerwheel setup: no wheel handler"); return; }
        const bool ran = RunSetup(h);
        Log(std::string("Probe: powerwheel setup ") + (ran ? "ran: " : "failed: ") + Describe(h));
    } else if (cmd == "bind") {
        APawn* who = me ? me : eb.PlayerPawn();
        if (!h || !who) { Log("Probe: powerwheel bind: no wheel handler or pawn"); return; }
        s.setups = 0;
        s.gaveUp = false;
        Ensure(who, "probe");
    } else if (cmd == "order") {
        APawn* who = me ? me : eb.PlayerPawn();
        UObject* pc = eb.PC();
        FNameRaw n{};
        if (!who || !pc || rest.empty() || !eb.FindName(rest.c_str(), n)) { Log("Probe: powerwheel order <power name>: no pawn or unknown name '" + rest + "'"); return; }
        Parms::SquadOrderUsePower o{};
        o.nmPower = n;
        o.pPawn = who;
        o.bShowIndicator = 0;
        const bool ok = eb.Call(pc, "SquadOrderUsePower", "BioPlayerController", &o);
        Log("Probe: powerwheel order " + rest + " for " + eb.NameWithNumber(who) + ": " + (ok ? "called" : "the call failed") +
            " (an OnPowerOrdered line follows if the game raised it)");
    } else if (cmd == "try") {   // v0.19.28: one setup variant (ctrl|pcpawn|squadpawn|both), logged
        if (!h || !me) { Log("Probe: powerwheel try: needs the wheel handler and a possessed squadmate"); return; }
        const bool listed = TryVariant(h, me, rest.empty() ? "both" : rest);
        if (listed) { s.listed = true; s.keptVariant = rest.empty() ? "both" : rest; }
        Log(std::string("Probe: powerwheel try ") + (rest.empty() ? "both" : rest) + ": " + (listed ? "listed (kept)" : "not listed"));
    } else if (cmd == "open") {   // v0.19.31: open <seconds> (default 20, 3..300; v0.19.32: was 3..120); `open 0` closes it
        const int secs = rest.empty() ? 20 : std::atoi(rest.c_str());
        if (secs <= 0) {
            s.openUntilMs = 0;
            Log(std::string("Probe: powerwheel open 0: ") + (WheelMode(false) ? "DisableMode called" : "the call failed"));
            return;
        }
        const int held = secs < 3 ? 3 : secs > 300 ? 300 : secs;
        const bool ok = WheelMode(true);
        if (ok) s.openUntilMs = EngineBridge::NowMs() + held * 1000.0;
        Log("Probe: powerwheel open " + std::to_string(held) + " s: " + (ok ? "EnableMode called (game mode now " +
            std::to_string(eb.CurrentGameMode()) + "); a WheelVisibilityChanged line should follow" : std::string("the call failed")));
    } else if (cmd == "squad") {   // v0.19.31: each member's distance to our pawn
        APawn* who = me ? me : eb.PlayerPawn();
        Log("Probe: powerwheel squad: " + (h ? SquadDistances(h, who) : std::string("no wheel handler")));
    } else if (cmd == "hold") {   // v0.19.29: open|always|off
        if (rest != "open" && rest != "always" && rest != "off") { Log("Probe: powerwheel hold open|always|off (now " + s.holdMode + ")"); return; }
        EndHold("probe");
        s.holdMode = rest;
        s.waitLogged = false;
        if (rest == "always" && h && me && s.keptVariant == "squadpawn") s.listed = BeginHold(h, me, "probe");
        Log("Probe: powerwheel hold " + rest + (s.keptVariant == "squadpawn" ? std::string() :
            " (applies once the squadpawn variant is kept; now '" + s.keptVariant + "')"));
    } else if (cmd == "keys") {
        s.keysOn = rest != "off";
        Log(std::string("Probe: powerwheel keys ") + (s.keysOn ? "on" : "off"));
    } else {
        Log("Probe: powerwheel [dump|setup|bind|try ctrl|pcpawn|squadpawn|both|hold open|always|off|open <s>|squad|order <power name>|keys on|off]");
    }
}

} // namespace PowerWheelRoute
} // namespace ME3Coop
