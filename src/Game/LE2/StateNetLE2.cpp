// ME2 v0.21.54 (me2-qa's automation round, 9 Dec; docs/LE2/AUTOMATION_COVERAGE.md rows B2/B3 and D-P118-1): ME2's own StateNet values
// beyond the shared players, pickups and tags (PortStateNet::RegisterExtra), so a nightly run judges these rows by DIVERGE:
// * "res.<kind>" (Custom, a = count): the party's credits, eezo, iridium, palladium, platinum, probes and fuel as this screen's Shepard
//   holds them (SFXInventoryManager.GetResource; on a client its own hidden Shepard, never the squadmate it plays: 001858 read
//   minerals 0 off the helm from the squadmate's inventory; in a Hammerhead its driver's, v0.21.55/56). Every 2 s.
// * "stream.<package>" (Custom, a = should load + 2 * should show, b = shown): each streaming level of the world, lower case. The
//   henchmen's own levels (BioH_*) are left out: a client keeps its squadmate's level loaded for itself (PortGame::HoldLevelLE2).
//   Every 3 s, at most 200 levels.
#include <algorithm>
#include <cctype>
#include <string>

#include "Core/Log.hpp"
#include "EngineBridge.hpp"
#include "Network/NetManager.hpp"
#include "PortSquad.hpp"
#include "PortStateNet.hpp"
#include "StateNet.hpp"
#include "StateNetLE2.hpp"
#include "SdkLayout.hpp"

namespace ME3Coop {
namespace StateNetLE2 {

using namespace Sdk;

namespace {

struct Res { int type; const char* name; };
// EInventoryResourceTypes (SDK LE2, as GalaxyLE2's): 0 credits, 4-7 eezo/iridium/palladium/platinum, 8 probes, 9 fuel
constexpr Res kRes[] = { { 0, "credits" }, { 4, "eezo" }, { 5, "iridium" }, { 6, "palladium" }, { 7, "platinum" }, { 8, "probes" }, { 9, "fuel" } };

// v0.21.56 (me2-qa 002096: a client driving its own Hammerhead reported no res.* at all, its driver not found): the pawn's own
// inventory; a vehicle's driver's (its Driver field, else a pawn whose DrivenVehicle names it). Why nothing was found is logged on
// change. v0.21.58 (me2-qa 002104: the driver was found, but its death on the client's screen had destroyed its inventory; v0.21.56's
// fallback, the inventory last read on foot, was that destroyed one and read 0): no fallback; ClientDeathLE2 makes a new inventory
// and puts back the values last read here (RestoreResources).
std::string s_lastWhy;
APawn* s_invPawn = nullptr;                 // the pawn whose inventory ShepardInventory returned
APawn* s_snapPawn = nullptr;                // the last full read: whose, in which world, the values (kRes order)
uint64_t s_snapEpoch = 0;
int32_t s_snap[7] = {};

UObject* InventoryOf(APawn* p) {
    EngineBridge& eb = EngineBridge::Get();
    if (!p || !eb.IsLiveObject(p) || eb.IsPendingKill(p) || eb.IsA(p, "Vehicle")) return nullptr;
    UObject* inv = Field<UObject*>(p, Pawn_InvManager);
    return inv && eb.IsLiveObject(inv) && eb.IsA(inv, "SFXInventoryManager") ? inv : nullptr;
}

void Why(const std::string& why) {
    if (why == s_lastWhy) return;
    s_lastWhy = why;
    static int s_n = 0;
    if (!why.empty() && ++s_n <= 20) Log("StateNetLE2: res.* " + why);
}

UObject* ShepardInventory() {
    EngineBridge& eb = EngineBridge::Get();
    APawn* shep = PortSquad::Get().PawnForSlot(0);
    s_invPawn = nullptr;
    if (!shep || !eb.IsLiveObject(shep) || eb.IsPendingKill(shep)) { Why("not read: no Shepard pawn here"); return nullptr; }
    UObject* inv = nullptr;
    std::string how;
    if (!eb.IsA(shep, "Vehicle")) {
        inv = InventoryOf(shep);
        if (inv) s_invPawn = shep;
        if (!inv) how = "not read: " + eb.NameWithNumber(shep) + " has no SFXInventoryManager";
    } else {
        APawn* drv = Field<APawn*>(shep, Vehicle_Driver);
        inv = drv != shep ? InventoryOf(drv) : nullptr;
        if (inv) { how.clear(); s_invPawn = drv; }
        else {
            for (APawn* p : eb.CollectPawns()) {
                if (p == shep || Field<UObject*>(p, Pawn_DrivenVehicle) != shep) continue;
                if ((inv = InventoryOf(p))) { s_invPawn = p; how = "read from " + eb.NameWithNumber(p) + ", whose DrivenVehicle is " + eb.NameWithNumber(shep) + " (its Driver field " + (drv && eb.IsLiveObject(drv) ? eb.NameWithNumber(drv) : std::string("none")) + ")"; break; }
            }
            if (!inv) how = "not read: " + eb.NameWithNumber(shep) + " has Driver " + (drv && eb.IsLiveObject(drv) ? eb.NameWithNumber(drv) : std::string("none")) + " (no inventory) and no pawn names it as its vehicle";
        }
    }
    Why(how);
    return inv;
}

void ReportResources() {
    UObject* inv = ShepardInventory();
    if (!inv) return;
    EngineBridge& eb = EngineBridge::Get();
    int32_t got[7] = {};
    for (size_t i = 0; i < sizeof(kRes) / sizeof(kRes[0]); ++i) {
        Parms::GetResource p{};
        p.eInvResType = static_cast<uint8_t>(kRes[i].type);
        if (!eb.Call(inv, "GetResource", "SFXInventoryManager", &p)) { Why("not read: GetResource refused on " + eb.NameWithNumber(inv)); return; }
        StateNet::Report(std::string("res.") + kRes[i].name, StateNet::Field::Custom, p.ReturnValue);
        got[i] = p.ReturnValue;
    }
    if (s_invPawn) { s_snapPawn = s_invPawn; s_snapEpoch = eb.WorldEpoch(); for (int i = 0; i < 7; ++i) s_snap[i] = got[i]; }
}

void ReportStreaming() {
    EngineBridge& eb = EngineBridge::Get();
    UObject* wi = eb.WorldInfo();
    if (!wi || !eb.IsLiveObject(wi)) return;
    auto& levels = Field<TArray<UObject*>>(wi, WorldInfo_StreamingLevels);
    int n = 0;
    for (int i = 0; levels.Data && i < levels.Count && i < 1024 && n < 200; ++i) {
        UObject* ls = levels.Data[i];
        if (!ls || !eb.IsLiveObject(ls)) continue;
        std::string pkg = eb.FNameToString(Field<FNameRaw>(ls, LevelStreaming_PackageName));
        for (char& c : pkg) c = static_cast<char>(tolower(static_cast<unsigned char>(c)));
        if (pkg.empty() || pkg.rfind("bioh_", 0) == 0) continue;
        const uint32_t f = Field<uint32_t>(ls, LevelStreaming_Flags);
        const int32_t should = ((f & LevelStreaming_bShouldBeLoaded) ? 1 : 0) + ((f & LevelStreaming_bShouldBeVisible) ? 2 : 0);
        StateNet::Report("stream." + pkg, StateNet::Field::Custom, should, (f & LevelStreaming_bIsVisible) ? 1 : 0);
        ++n;
    }
}

void Report() {
    EngineBridge& eb = EngineBridge::Get();
    if (!NetManager::Get().IsActive() || !eb.InGame() || !eb.WorldSettled()) return;
    static double s_resMs = 0, s_streamMs = 0;
    const double now = EngineBridge::NowMs();
    if (now - s_resMs >= 2000.0) { s_resMs = now; ReportResources(); }
    if (now - s_streamMs >= 3000.0) { s_streamMs = now; ReportStreaming(); }
}

const bool s_registered = (PortStateNet::RegisterExtra(&Report), true);

} // namespace

std::string RestoreResources(APawn* pawn, UObject* inv) {
    EngineBridge& eb = EngineBridge::Get();
    if (!pawn || pawn != s_snapPawn || s_snapEpoch != eb.WorldEpoch()) return "no values read from it in this world";
    if (!inv || !eb.IsLiveObject(inv) || !eb.IsA(inv, "SFXInventoryManager")) return "no inventory";
    std::string out;
    for (size_t i = 0; i < sizeof(kRes) / sizeof(kRes[0]); ++i) {
        Parms::GetResource g{};
        g.eInvResType = static_cast<uint8_t>(kRes[i].type);
        if (!eb.Call(inv, "GetResource", "SFXInventoryManager", &g)) return out + " (GetResource refused)";
        const int32_t d = s_snap[i] - g.ReturnValue;
        if (!d) continue;
        Parms::AdjustResource a{};
        a.eInvResType = static_cast<uint8_t>(kRes[i].type);
        a.Amount = d;
        a.bShowNotification = 0;
        a.bIgnoreBudget = 1;
        const bool ok = eb.Call(inv, "AdjustResource", "SFXInventoryManager", &a);
        Parms::GetResource n{};
        n.eInvResType = g.eInvResType;
        eb.Call(inv, "GetResource", "SFXInventoryManager", &n);
        out += std::string(out.empty() ? "" : ", ") + kRes[i].name + " " + std::to_string(g.ReturnValue) + " -> " + std::to_string(n.ReturnValue) + (ok ? "" : " (refused)");
    }
    return out.empty() ? "nothing to put back" : out;
}

} // namespace StateNetLE2
} // namespace ME3Coop
