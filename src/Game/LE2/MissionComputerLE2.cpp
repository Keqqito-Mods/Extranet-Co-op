// ME2 v0.21.85 (me2-qa 002436's still: a co-op player's Mission Computer on the Normandy showed Heavy Weapon Ammo 0 and every mineral 0).
//
// The game (E:\ME LE 2 Dump, SFXGame.txt #17810): BioSFHandler_BrowserWheel.SetResourceValues fills the screen's numbers once, as it opens, from
// the inventory of the local player's pawn. A co-op player's pawn is a squadmate, whose own inventory has none of the party's minerals
// and, in a hub, no heavy weapon. Our copy of the host's Shepard has them, from the host's save.
//
// Display only (the coordinator's condition: nobody may spend from a wrong number, and nothing of the host's is written). So the
// numbers are not copied into the squadmate's inventory, which a store or the research terminal would then spend from. While the screen is open,
// the same function is run again with the other inventory in place for just that call, on the game thread, and put back right after:
//   * no heavy weapon of its own: the pawn's InvManager is Shepard's for the call (all seven numbers are the party's);
//   * its own heavy weapon (a mission): its ammo is the right number, so only the four mineral fields are lent for the call.

#include "MissionComputerLE2.hpp"

#include <string>

#include "Core/Log.hpp"
#include "Network/NetManager.hpp"
#include "EngineBridge.hpp"
#include "PortSquad.hpp"
#include "SdkLayout.hpp"

namespace ME3Coop {
namespace MissionComputerLE2 {

using namespace Sdk;

namespace {

constexpr double kLookMs = 100.0;
constexpr double kAgainMs = 1000.0;   // while it stays open (a number may change under it)
constexpr int kGuiMode = 7;           // EGameModes: GUI
double s_lastMs = 0, s_shownMs = 0;
UObject* s_screen = nullptr;          // compared only
int s_logs = 0;

UObject* InventoryOf(APawn* p) {
    EngineBridge& eb = EngineBridge::Get();
    UObject* inv = p && eb.IsLiveObject(p) && !eb.IsPendingKill(p) && !eb.IsA(p, "Vehicle") ? Field<UObject*>(p, Pawn_InvManager) : nullptr;
    return inv && eb.IsLiveObject(inv) && !eb.IsPendingKill(inv) && eb.IsA(inv, "SFXInventoryManager") ? inv : nullptr;
}
bool CarriesHeavy(UObject* inv) {
    EngineBridge& eb = EngineBridge::Get();
    UObject* it = Field<UObject*>(inv, InvManager_InventoryChain);
    for (int i = 0; it && eb.IsLiveObject(it) && i < 32; ++i, it = Field<UObject*>(it, Inventory_Next))
        if (!eb.IsPendingKill(it) && eb.IsA(it, "SFXHeavyWeapon")) return true;
    return false;
}

// The open Mission Computer's handler: the panel the game itself looks up, MassEffectGuiManager.GetPanelByTag('MenuBrowser') (SFXGame.txt #18567,
// #18572), and its default handler. v0.21.88 (me2-qa 002476: nothing happened and nothing was logged): GetBrowserHandler, used before, returns
// m_oBWHandler, which no script ever sets. `why` names the step that failed; "" while no menu is open.
UObject* OpenScreen(std::string& why) {
    EngineBridge& eb = EngineBridge::Get();
    why.clear();
    UObject* pc = eb.PC();
    if (!pc || !eb.IsLiveObject(pc) || eb.CurrentGameMode() != kGuiMode) return nullptr;
    Parms::ObjectReturn r{};
    UObject* gui = eb.Call(pc, "GetScaleFormManager", "PlayerController", &r) ? static_cast<UObject*>(r.ReturnValue) : nullptr;
    if (!gui || !eb.IsLiveObject(gui) || !eb.IsA(gui, "MassEffectGuiManager")) { why = "no MassEffectGuiManager"; return nullptr; }
    Parms::GetPanelByTag t{};
    if (!eb.FindName("MenuBrowser", t.nmMovieTag)) { why = "no name MenuBrowser"; return nullptr; }
    if (!eb.Call(gui, "GetPanelByTag", "BioSFManager", &t)) { why = "GetPanelByTag failed"; return nullptr; }
    UObject* panel = static_cast<UObject*>(t.ReturnValue);
    if (!panel || !eb.IsLiveObject(panel)) { why = "no MenuBrowser panel (another menu)"; return nullptr; }
    Parms::ObjectReturn h{};
    UObject* screen = eb.Call(panel, "GetDefaultHandler", "BioSFPanel", &h) ? static_cast<UObject*>(h.ReturnValue) : nullptr;
    if (!screen || !eb.IsLiveObject(screen)) { why = "the panel has no default handler"; return nullptr; }
    if (!eb.IsA(screen, "BioSFHandler_BrowserWheel")) { why = std::string("the panel's handler is a ") + eb.Name(eb.ClassOf(screen)); return nullptr; }
    if (Field<UObject*>(screen, SFHandler_Panel) != panel) { why = "the handler names another panel"; return nullptr; }
    return screen;
}

// one line per change of the reason, at most 30
void Say(const std::string& why) {
    static std::string s_last;
    static int s_n = 0;
    if (why == s_last) return;
    s_last = why;
    if (!why.empty() && ++s_n <= 30) Log("MissionComputerLE2: a menu is open, our numbers not given: " + why);
}

} // namespace

void Tick() {
    const double now = EngineBridge::NowMs();
    if (now - s_lastMs < kLookMs) return;
    s_lastMs = now;
    EngineBridge& eb = EngineBridge::Get();
    NetManager& net = NetManager::Get();
    APawn* me = net.IsClient() && net.IsHandshaken() && eb.WorldSettled() ? PortSquad::Get().PossessedPawn() : nullptr;
    APawn* shep = me ? PortSquad::Get().LocalShepard() : nullptr;
    if (!me || !shep || me == shep || me != eb.PlayerPawn()) { s_screen = nullptr; return; }
    std::string why;
    UObject* screen = OpenScreen(why);
    if (!screen) { Say(why); s_screen = nullptr; return; }
    if (screen == s_screen && now - s_shownMs < kAgainMs) return;
    const bool first = screen != s_screen;
    UObject* mine = InventoryOf(me);
    UObject* party = InventoryOf(shep);
    if (!mine || !party || mine == party) { Say(!mine ? "our pawn has no inventory" : !party ? "our copy of Shepard has no inventory" : "one inventory for both"); return; }
    Say("");
    s_screen = screen;
    s_shownMs = now;
    constexpr size_t kMinerals[4] = { SFXInvManager_Eezo, SFXInvManager_Iridium, SFXInvManager_Palladium, SFXInvManager_Platinum };
    const bool ownHeavy = CarriesHeavy(mine);
    Parms::NoParms n{};
    bool ok = false;
    if (ownHeavy) {
        int32_t kept[4];
        for (int i = 0; i < 4; ++i) { kept[i] = Field<int32_t>(mine, kMinerals[i]); Field<int32_t>(mine, kMinerals[i]) = Field<int32_t>(party, kMinerals[i]); }
        ok = eb.Call(screen, "SetResourceValues", "BioSFHandler_BrowserWheel", &n);
        for (int i = 0; i < 4; ++i) Field<int32_t>(mine, kMinerals[i]) = kept[i];
    } else {
        Field<UObject*>(me, Pawn_InvManager) = party;
        ok = eb.Call(screen, "SetResourceValues", "BioSFHandler_BrowserWheel", &n);
        Field<UObject*>(me, Pawn_InvManager) = mine;
    }
    if (first) {
        COOP_EXPECT(ok, "V285.computer");
        if (++s_logs <= 20)
            Log("MissionComputerLE2: our Mission Computer shows the party's numbers: eezo " + std::to_string(Field<int32_t>(party, SFXInvManager_Eezo)) + ", iridium " +
                std::to_string(Field<int32_t>(party, SFXInvManager_Iridium)) + ", palladium " + std::to_string(Field<int32_t>(party, SFXInvManager_Palladium)) +
                ", platinum " + std::to_string(Field<int32_t>(party, SFXInvManager_Platinum)) + ", heavy ammo of " + (ownHeavy ? "our own weapon" : "our copy of the host's Shepard") +
                "; credits " + std::to_string(Field<int32_t>(party, SFXInvManager_Credits)) + ", medi-gel " + std::to_string(Field<int32_t>(party, SFXInvManager_Medigel)) +
                (ok ? "" : " (the call FAILED)"));
    }
}

} // namespace MissionComputerLE2
} // namespace ME3Coop
