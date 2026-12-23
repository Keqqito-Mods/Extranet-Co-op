// v0.21.220 (KNOWN_ISSUES: "The large health arc at the bottom of a co-op player's screen isn't that player's health").
//
// The HUD's native squad update (BioSFHandler_HUD.UpdateSquadStatusWidgets, image +0xb14590) sends the Flash call
// UpdateSquadStatus1 (the big arc) for squad member m_nShepardIndex and UpdateSquadStatus2/3 (the small bars by the portraits) for
// m_nHench1Index / m_nHench2Index. SiftPlayerSquad (+0xb0f940) sets those three from the squad's own player before every update;
// on a client that player is our hidden copy of the host's Shepard, so the arc showed him (full) and our squadmate got a small bar.
//
// On a client that plays a squadmate the function is hooked (MinHook, once the live HUD's vtable is seen to hold it): for that one
// call the member we play sits in the Shepard slot and Shepard in its old slot, then the game's own numbers go back, so the sift,
// the power columns and the command menu's picks never see the swap. Not while the command menu is open: its columns take their bars
// from the same Flash calls by slot (me1-qa 002661: our column showed Shepard's full bars during a swap), so there the game's own
// order stays. The hook makes no engine call; our tick works out which squad index we play.
// v0.21.221 (coordinator's review of v0.21.220): the hook is enabled only while we are a client that plays a squadmate and disabled
// again otherwise (a host, a client playing its own Shepard, no session, out of a world); DllMain's MH_DisableHook(MH_ALL_HOOKS)
// takes it out on an unload. Across a load, the index our tick found is good for 250 ms only: no tick (a load, a new HUD at the
// old address) and the update runs as the game's (CLAUDE.md: never identify an engine object by its address alone across a load).
// v0.21.222 (me1-qa 002666: with the menu open, Kaidan's column still showed Shepard's full bars): the menu fills its columns when it
// opens, in BioSFHandler_PCHUD.HandleEvent(18) (E:\ME LE 1 Dump\SFXGame.txt #22146: UpdateSquadStatusWidgets, then the sift and
// PopulateCommandsFromPawn per column), before our tick sees game mode 4, so that update was still swapped. HandleEvent comes through
// ProcessEvent (CommandMenuLE1::AllowHudEvent): event 18 stops the swap at once, until the menu has been seen closed again.
// v0.21.223 (me1-qa 002674: the column was still full on .222; whether updates run while the menu is open is unknown): when the menu
// is seen open, one UpdateSquadStatusWidgets of our own runs (no swap), so the menu's columns get the game's numbers whatever filled
// them. Diagnostics, capped: every HUD event (HandleEvent's command) and, from 1 s before to 1 s after a menu, the updates per tick.
// Tests: me1-qa 002647 (a swap from our tick was undone every frame), 002651 (v0.21.218 hooked the wrong vtable slot), 002661
// (v0.21.219's probe: the arc read 42/105 with the swap, every update swapped).
#include "HudArcLE1.hpp"

#include <atomic>
#include <cstdio>
#include <string>

#include <windows.h>
#include <MinHook.h>

#include "Core/Log.hpp"
#include "Network/NetManager.hpp"
#include "EngineBridge.hpp"
#include "PortSquad.hpp"
#include "SdkLayout.hpp"

namespace ME3Coop {
namespace HudArcLE1 {

using namespace Sdk;

namespace {

constexpr int kGameModeCommand = 4;   // SdkLayout GameModeManager_CurrentMode: 4 Command (002647: EnableMode(4) opened the menu)

bool s_enabled = true, s_hookTried = false;
UObject* s_hud = nullptr;
int32_t s_hudIndex = -1;
double s_scanMs = 0, s_logMs = 0;
std::atomic<int32_t> s_mine{ -1 };        // the squad index of the member we play; -1: swap nothing
std::atomic<uint64_t> s_mineAt{ 0 };      // GetTickCount64() of the tick that set it (good for kFreshMs)
constexpr uint64_t kFreshMs = 250;
void* s_target = nullptr;                 // the hooked function (created once, enabled only while needed)
bool s_hookOn = false;
uint64_t s_epoch = 0;
std::atomic<UObject*> s_hookHud{ nullptr };
std::atomic<int> s_calls{ 0 }, s_swapped{ 0 };
int32_t s_loggedMine = -2;
bool s_loggedMenu = false;
bool s_menuHold = false, s_menuSeen = false;   // event 18 came: no swap until the menu has opened and closed (or 1 s with no menu)
double s_menuHoldMs = 0;
int s_eventLogs = 0, s_menuLogs = 0, s_menuOpenings = 0;   // diagnostics (v0.21.223)
double s_menuEndMs = -1e9;
int s_lastCalls = 0, s_lastSwapped = 0;

using HudFn = void (*)(UObject*);
HudFn s_orig = nullptr;

void UpdateDetour(UObject* self) {
    s_calls.fetch_add(1, std::memory_order_relaxed);
    const int32_t mine = s_mine.load(std::memory_order_relaxed);
    if (mine < 0 || self != s_hookHud.load(std::memory_order_relaxed) ||
        GetTickCount64() - s_mineAt.load(std::memory_order_relaxed) > kFreshMs) { s_orig(self); return; }
    int32_t* idx = &Field<int32_t>(self, Hud_ShepardIndex);   // Shepard, hench 1, hench 2
    const int k = idx[1] == mine ? 1 : idx[2] == mine ? 2 : 0;
    if (k == 0) { s_orig(self); return; }
    // v0.21.286 (me1-qa 003474, 003446: while we play Kaidan our squad HUD showed Ashley's face twice): the small slots' faces come from
    // the member's hench icon (BioSFHandler_HUD.DeriveNameIconRef, EHUDHenchNameIconRefs: Ashley 1, Kaidan 2 ..., SFXGame.txt #20740),
    // and Shepard, swapped into our slot, has none. Our slot now keeps us (our own face and bars); only the big arc moves to us.
    // Shepard's bars are in the co-op list at the top right.
    const int32_t a = idx[0], b = idx[k];
    idx[0] = b;
    s_orig(self);
    if (idx[0] == b && idx[k] == b) idx[0] = a;   // the game's own number back (unless the update changed them)
    s_swapped.fetch_add(1, std::memory_order_relaxed);
}

UObject* FindHud(double now) {
    EngineBridge& eb = EngineBridge::Get();
    if (s_hud && eb.IsLiveAt(s_hud, s_hudIndex) && !eb.IsPendingKill(s_hud)) return s_hud;
    s_hud = nullptr;
    if (now - s_scanMs < 2000.0) return nullptr;
    s_scanMs = now;
    UClass* cls = eb.FindClass("BioSFHandler_HUD");
    TArray<UObject*>* objs = eb.GObjects();
    if (!cls || !objs || !objs->Data) return nullptr;
    for (int32_t i = 0; i < objs->Count; ++i) {
        UObject* o = objs->Data[i];
        if (!o || eb.IsPendingKill(o) || !eb.IsA(o, cls) || eb.NameWithNumber(o).rfind("Default__", 0) == 0) continue;
        UObject* panel = Field<UObject*>(o, SFHandler_Panel);
        if (!panel || !eb.IsLiveObject(panel)) continue;
        s_hud = o; s_hudIndex = i;
    }
    return s_hud;
}

void TryHook(UObject* hud) {
    s_hookTried = true;   // one try per game run
    EngineBridge& eb = EngineBridge::Get();
    const uintptr_t exe = reinterpret_cast<uintptr_t>(GetModuleHandleW(nullptr));
    void* target = reinterpret_cast<void*>(exe + RVA_HudUpdateSquadStatusWidgets);
    void* const* vt = *reinterpret_cast<void* const* const*>(hud);
    int slot = -1;
    for (int k = 0; k < 0x400 && slot < 0; ++k) {   // the HUD classes' vtables hold well under 1024 slots
        MEMORY_BASIC_INFORMATION mbi{};
        if ((k & 63) == 0 && (!VirtualQuery(vt + k, &mbi, sizeof mbi) || mbi.State != MEM_COMMIT)) break;
        if (vt[k] == target) slot = k;
    }
    char line[240];
    if (slot < 0) {
        snprintf(line, sizeof line, "HudArc: %s's vtable doesn't hold UpdateSquadStatusWidgets (image +0x%llx): the big arc stays the game's",
                 eb.NameWithNumber(hud).c_str(), static_cast<unsigned long long>(RVA_HudUpdateSquadStatusWidgets));
        Log(line);
        return;
    }
    const MH_STATUS st = MH_CreateHook(target, reinterpret_cast<void*>(&UpdateDetour), reinterpret_cast<void**>(&s_orig));
    const MH_STATUS en = st == MH_OK ? MH_EnableHook(target) : st;
    if (en == MH_OK) { s_target = target; s_hookOn = true; }
    snprintf(line, sizeof line, "HudArc: hook of %s's UpdateSquadStatusWidgets (image +0x%llx, vtable slot 0x%x): %s",
             eb.NameWithNumber(hud).c_str(), static_cast<unsigned long long>(RVA_HudUpdateSquadStatusWidgets), slot * 8,
             en == MH_OK ? "in place" : "FAILED");
    Log(line);
    if (en != MH_OK) s_orig = nullptr;
}

// Enabled only while needed: a host or a client playing its own Shepard runs the game's code untouched.
void SetHookOn(bool on) {
    if (!s_target || on == s_hookOn) return;
    const MH_STATUS st = on ? MH_EnableHook(s_target) : MH_DisableHook(s_target);
    if (st == MH_OK) s_hookOn = on;
    Log(std::string("HudArc: hook ") + (on ? "enabled" : "disabled") + (st == MH_OK ? "" : " FAILED " + std::to_string(st)));
}

} // namespace

void Tick() {
    NetManager& net = NetManager::Get();
    EngineBridge& eb = EngineBridge::Get();
    if (eb.WorldEpoch() != s_epoch) { s_epoch = eb.WorldEpoch(); s_mine = -1; s_hookHud = nullptr; s_hud = nullptr; s_loggedMine = -2; }
    APawn* me = PortSquad::Get().PossessedPawn();   // a client playing a squadmate; null: our own Shepard, or the host
    if (!s_enabled || !net.IsClient() || !me || !eb.InGame()) { s_mine = -1; SetHookOn(false); return; }
    const double now = EngineBridge::NowMs();
    UObject* hud = FindHud(now);
    if (!hud) { s_mine = -1; return; }
    if (!s_hookTried) TryHook(hud);
    if (!s_orig) { s_mine = -1; return; }
    SetHookOn(true);
    s_hookHud = hud;
    const bool menuMode = eb.CurrentGameMode() == kGameModeCommand;
    if (s_menuHold) {
        if (menuMode) s_menuSeen = true;
        else if (s_menuSeen || now - s_menuHoldMs > 1000.0) s_menuHold = false;
    }
    const bool menu = menuMode || s_menuHold;
    if (menu != s_loggedMenu) {
        s_loggedMenu = menu;
        if (menu) ++s_menuOpenings;
        char how[80];
        snprintf(how, sizeof how, " (game mode %d, after event 18: %s)", eb.CurrentGameMode(), s_menuHold ? "yes" : "no");
        Log(std::string("HudArc: the command menu ") + (menu ? "is open: the HUD's own slot order while it is (its columns use the same bars)" : "closed: the big arc follows our squadmate again") + how);
        if (menu) {
            // v0.21.223: one update of our own, unswapped, so the columns show the game's numbers (the detour passes it through)
            s_mine = -1;
            const int before = s_calls.load(), sw = s_swapped.load();
            uint8_t none[8] = {};
            const bool ok = eb.Call(hud, "UpdateSquadStatusWidgets", "BioSFHandler_HUD", none);
            Log(std::string("HudArc: an unswapped squad update for the menu: ") + (ok ? "called" : "FAILED") + " (the hook saw " +
                std::to_string(s_calls.load() - before) + " call(s), " + std::to_string(s_swapped.load() - sw) + " swapped)");
        } else {
            s_menuEndMs = now;
        }
    }
    // v0.21.223 diagnostics: the updates per tick around a menu (first 3 openings, 60 lines each at most)
    {
        const int c = s_calls.load(), w = s_swapped.load();
        if ((menu || now - s_menuEndMs < 1000.0) && s_menuOpenings <= 3 && s_menuLogs < 60 * s_menuOpenings) {
            ++s_menuLogs;
            Log("HudArc: tick" + std::string(menu ? " (menu open)" : " (menu just closed)") + ": " + std::to_string(c - s_lastCalls) + " update(s), " +
                std::to_string(w - s_lastSwapped) + " swapped since the last tick");
        }
        s_lastCalls = c; s_lastSwapped = w;
    }
    UObject* squad = Field<UObject*>(hud, Hud_PlayerSquad);
    if (menu || !squad || !eb.IsLiveObject(squad)) { s_mine = -1; return; }
    const int32_t* idx = &Field<int32_t>(hud, Hud_ShepardIndex);   // the game's own numbers here (the hook puts them back)
    int32_t mine = -1;
    for (int k = 0; k < 3 && mine < 0; ++k) {
        if (idx[k] < 0) continue;
        Parms::GetMember gm{ idx[k], nullptr };
        if (eb.Call(squad, "GetMember", "BioBaseSquad", &gm) && gm.ReturnValue == me) mine = idx[k];
    }
    if (mine == idx[0]) mine = -1;   // already in the Shepard slot: nothing to swap
    s_mineAt = GetTickCount64();
    s_mine = mine;
    if (mine != s_loggedMine) {
        s_loggedMine = mine;
        Log("HudArc: " + eb.NameWithNumber(me) + (mine >= 0 ? " is squad member " + std::to_string(mine) + ": the big arc shows it" : std::string(" is in no squad slot to swap: the HUD as the game has it")) +
            " (slots " + std::to_string(idx[0]) + "/" + std::to_string(idx[1]) + "/" + std::to_string(idx[2]) + ")");
    }
    if (now - s_logMs > 60000.0) {
        s_logMs = now;
        Log("HudArc: the HUD's squad update ran " + std::to_string(s_calls.load()) + " time(s), " + std::to_string(s_swapped.load()) + " with our squadmate in the big arc");
    }
}

void OnHudEvent(int command) {
    if (s_eventLogs < 40 && PortSquad::Get().PossessedPawn()) {
        ++s_eventLogs;
        Log("HudArc: HUD event " + std::to_string(command) + " (swap index then " + std::to_string(s_mine.load()) + ", game mode " +
            std::to_string(EngineBridge::Get().CurrentGameMode()) + ")");
    }
    if (command == 18) OnCommandMenuFill();
}

void OnCommandMenuFill() {
    s_mine = -1;   // before the game's HandleEvent(18) runs its UpdateSquadStatusWidgets
    if (!s_menuHold) { s_menuHold = true; s_menuSeen = false; }
    s_menuHoldMs = EngineBridge::NowMs();
}

void SetEnabled(bool on) {
    s_enabled = on;
    if (!on) { s_mine = -1; SetHookOn(false); }
    Log(std::string("HudArc: ") + (on ? "on: a client's big arc shows the squadmate it plays" : "off: the HUD as the game has it (the hook stays, it swaps nothing)"));
}

bool Enabled() { return s_enabled; }

} // namespace HudArcLE1
} // namespace ME3Coop
