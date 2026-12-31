// ME2 v0.21.54 (me2-qa's automation round, 9 Dec; docs/LE2/AUTOMATION_COVERAGE.md rows B2/B3 and D-P118-1): ME2's own StateNet values
// beyond the shared players, pickups and tags (PortStateNet::RegisterExtra), so a nightly run judges these rows by DIVERGE:
// * "res.<kind>" (Custom, a = count): the party's credits, eezo, iridium, palladium, platinum, probes and fuel as this screen's Shepard
//   holds them (SFXInventoryManager.GetResource; on a client its own hidden Shepard, never the squadmate it plays: 001858 read
//   minerals 0 off the helm from the squadmate's inventory; in a Hammerhead its driver's, v0.21.55/56). Every 2 s.
// * "stream.<package>" (Custom, a = should load + 2 * should show, b = shown): each streaming level of the world, lower case. The
//   henchmen's own levels (BioH_*) are left out: a client keeps its squadmate's level loaded for itself (PortGame::HoldLevelLE2);
//   v0.21.293: only by a client, the host tells its own (a client that watches Joker shows them as the host does).
//   Every 3 s, at most 200 levels.
// * "obj.<package>.<name>" (v0.21.69, D2: a barrel shot on one screen, destroyed on every screen?): each destructible placeable
//   (a BioArtPlaceable whose type has a destroyed state; barrels, crates, consoles that break), lower case: Present a = 1 while
//   not destroyed (BioArtPlaceable.IsDestroyed's test, SFXGame.txt #2660; v0.21.71: reported as Custom, not Present, so a level
//   streamed on one screen only is no difference), Hidden a = bHidden. v0.21.70: also each damageable
//   BioPhysicsActor (m_fHealth > 0: Omega's explosive barrels, Legion's hubs), Present a = 1 while its current health is above 0
//   and it isn't hidden (the blast's Kismet toggles it). Every 3 s, at most 300. On a client,
//   COOP_EXPECT D2.placeable fails when the host's says destroyed and ours stays whole for 10 s.
// * v0.21.71 (me2-qa 002300, D2 both ways: a barrel shot on one screen broke only there): not a report but the barrels' damage
//   itself, FollowDamage below.
#include <algorithm>
#include <cctype>
#include <string>

#include <unordered_map>
#include <vector>

#include "Core/Log.hpp"
#include "EngineBridge.hpp"
#include "Network/NetManager.hpp"
#include "PortSquad.hpp"
#include "PortStateNet.hpp"
#include "StateNet.hpp"
#include "StateNetLE2.hpp"
#include "ClassScan.hpp"
#include "SdkLayout.hpp"

namespace ME3Coop {
namespace StateNetLE2 {

using namespace Sdk;

namespace {

struct Res { int type; const char* name; };
// EInventoryResourceTypes (SDK LE2, as GalaxyLE2's): 0 credits, 4-7 eezo/iridium/palladium/platinum, 8 probes, 9 fuel; v0.21.83: 1 medi-gel
constexpr Res kRes[] = { { 0, "credits" }, { 1, "medigel" }, { 4, "eezo" }, { 5, "iridium" }, { 6, "palladium" }, { 7, "platinum" }, { 8, "probes" }, { 9, "fuel" } };

// v0.21.56 (me2-qa 002096: a client driving its own Hammerhead reported no res.* at all, its driver not found): the pawn's own
// inventory; a vehicle's driver's (its Driver field, else a pawn whose DrivenVehicle names it). Why nothing was found is logged on
// change. v0.21.58 (me2-qa 002104: the driver was found, but its death on the client's screen had destroyed its inventory; v0.21.56's
// fallback, the inventory last read on foot, was that destroyed one and read 0): no fallback; ClientDeathLE2 makes a new inventory
// and puts back the values last read here (RestoreResources).
std::string s_lastWhy;
APawn* s_invPawn = nullptr;                 // the pawn whose inventory ShepardInventory returned
APawn* s_snapPawn = nullptr;                // the last full read: whose, in which world, the values (kRes order)
uint64_t s_snapEpoch = 0;
constexpr int kResCount = static_cast<int>(sizeof(kRes) / sizeof(kRes[0]));
int32_t s_snap[kResCount] = {};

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
    int32_t got[kResCount] = {};
    for (size_t i = 0; i < sizeof(kRes) / sizeof(kRes[0]); ++i) {
        Parms::GetResource p{};
        p.eInvResType = static_cast<uint8_t>(kRes[i].type);
        if (!eb.Call(inv, "GetResource", "SFXInventoryManager", &p)) { Why("not read: GetResource refused on " + eb.NameWithNumber(inv)); return; }
        StateNet::Report(std::string("res.") + kRes[i].name, StateNet::Field::Custom, p.ReturnValue);
        got[i] = p.ReturnValue;
    }
    if (s_invPawn) { s_snapPawn = s_invPawn; s_snapEpoch = eb.WorldEpoch(); for (int i = 0; i < kResCount; ++i) s_snap[i] = got[i]; }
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
        if (pkg.empty() || (pkg.rfind("bioh_", 0) == 0 && NetManager::Get().IsClient())) continue;   // v0.21.293: the host tells its own (JokerWatchLE2)
        const uint32_t f = Field<uint32_t>(ls, LevelStreaming_Flags);
        const int32_t should = ((f & LevelStreaming_bShouldBeLoaded) ? 1 : 0) + ((f & LevelStreaming_bShouldBeVisible) ? 2 : 0);
        StateNet::Report("stream." + pkg, StateNet::Field::Custom, should, (f & LevelStreaming_bIsVisible) ? 1 : 0);
        ++n;
    }
}

// v0.21.69 (D2): destructible placeables, from a GObjects scan every 10 s (kept with their slots, as PortLoot's pickups)
struct Placeable { UObject* o; int32_t index; std::string name; bool physics; };
std::vector<Placeable> s_placeables;
uint64_t s_placeEpoch = 0;
std::unordered_map<std::string, double> s_wholeSinceMs;   // client: host destroyed, ours whole since
int s_placeLogs = 0;

bool Destructible(UObject* o, FNameRaw* destroyedState) {
    EngineBridge& eb = EngineBridge::Get();
    UObject* type = Field<UObject*>(o, Actor_ActorType);
    if (!type || !eb.IsLiveObject(type) || !eb.IsA(type, "BioArtPlaceableType")) return false;
    const FNameRaw d = Field<FNameRaw>(type, BioArtPlaceableType_DestroyedState);
    if (d.Index == 0) return false;   // None: never destroyed
    if (destroyedState) *destroyedState = d;
    return true;
}

void ScanPlaceables() {
    EngineBridge& eb = EngineBridge::Get();
    UClass* cls = eb.FindClass("BioArtPlaceable");
    UClass* phys = eb.FindClass("BioPhysicsActor");   // v0.21.70
    TArray<UObject*>* objs = eb.GObjects();
    if ((!cls && !phys) || !objs || !objs->Data) return;
    if (s_placeEpoch != eb.WorldEpoch()) { s_placeables.clear(); s_wholeSinceMs.clear(); s_placeEpoch = eb.WorldEpoch(); }
    s_placeables.erase(std::remove_if(s_placeables.begin(), s_placeables.end(), [&](const Placeable& p) { return !eb.IsLiveAt(p.o, p.index); }),
                       s_placeables.end());
    size_t before = s_placeables.size();
    ClassScan scan;   // v0.21.253: 1 a placeable, 2 a physics actor
    auto kindOf = [&](const UObject* o) -> uint8_t { return phys && eb.IsA(o, phys) ? 2 : cls && eb.IsA(o, cls) ? 1 : 0; };
    for (int32_t i = 0; i < objs->Count && s_placeables.size() < 300; ++i) {
        UObject* o = objs->Data[i];
        const uint8_t kind = o ? scan.Of(o, kindOf) : 0;
        if (!kind || eb.IsPendingKill(o)) continue;
        const bool isPhys = kind == 2;
        if (std::any_of(s_placeables.begin(), s_placeables.end(), [&](const Placeable& p) { return p.o == o && p.index == i; })) continue;
        if (isPhys ? !(Field<float>(o, BioPhysicsActor_Health) > 0.0f) : !Destructible(o, nullptr)) continue;   // the class defaults: no type, health 0
        if (eb.FullPath(o, 2).rfind("Default__", 0) == 0 || eb.NameWithNumber(o).rfind("Default__", 0) == 0) continue;
        const std::string path = eb.FullPath(o, 12);
        const size_t dot = path.find('.');
        std::string name = "obj." + (dot == std::string::npos ? path : path.substr(0, dot) + "." + eb.NameWithNumber(o));
        for (char& c : name) c = static_cast<char>(tolower(static_cast<unsigned char>(c)));
        // v0.21.70 (me2-qa 002285: all six were obj.biog_uiworld.bioinert_0..5): the UI's own preview world (BioG_*) is no level's
        if (name.rfind("obj.biog_", 0) == 0) continue;
        s_placeables.push_back({ o, i, name, isPhys });
    }
    if (s_placeables.size() != before && s_placeLogs < 10) {
        ++s_placeLogs;
        int nPhys = 0;
        for (const Placeable& p : s_placeables) if (p.physics) ++nPhys;
        Log("StateNetLE2: " + std::to_string(s_placeables.size()) + " destructible object(s) in this world reported as obj.* (" +
            std::to_string(nPhys) + " damageable BioPhysicsActors, " + std::to_string(s_placeables.size() - nPhys) + " placeables)");
    }
}

void ReportPlaceables() {
    EngineBridge& eb = EngineBridge::Get();
    const bool client = NetManager::Get().IsClient();
    const double now = EngineBridge::NowMs();
    for (const Placeable& p : s_placeables) {
        if (!eb.IsLiveAt(p.o, p.index) || eb.IsPendingKill(p.o)) continue;
        const bool hidden = (Field<uint32_t>(p.o, Actor_HiddenFlags) & Actor_bHidden) != 0;
        // v0.21.236 (me2-qa 004015/004020: a crate the level had destroyed read as whole or broken by its last health): Destroy sets
        // bDeleteMe at once; the object stays, not pending kill, until nothing refers to it
        const bool gone = (Field<uint32_t>(p.o, Actor_Flags278) & Actor_bDeleteMe) != 0;
        bool destroyed = gone;
        if (gone) {}
        else if (p.physics) destroyed = hidden || !(Field<float>(p.o, BioPhysicsActor_CurrentHealth) > 0.0f);   // v0.21.70
        else {
            FNameRaw d{};
            if (!Destructible(p.o, &d)) continue;
            UObject* beh = Field<UObject*>(p.o, BioArtPlaceable_Behavior);
            destroyed = beh && eb.IsLiveObject(beh) && Field<FNameRaw>(beh, BioArtPlaceableBehavior_LastState).Index == d.Index &&
                        Field<FNameRaw>(beh, BioArtPlaceableBehavior_LastState).Number == d.Number;
        }
        // v0.21.71 (me2-qa 002299: 'present host=missing client=1' for hubs while a hub room was streamed on one screen only, every
        // n06): Custom (a = 1 whole, 0 broken) compares only when both screens report it; Present also counted one-sided reports
        StateNet::Report(p.name, StateNet::Field::Custom, destroyed ? 0 : 1);
        StateNet::Report(p.name, StateNet::Field::Hidden, hidden ? 1 : 0);
        if (!client) continue;
        int32_t host[3] = {};
        const bool hostDestroyed = StateNet::PeerValue(kSlotHost, p.name, StateNet::Field::Custom, host) && host[0] == 0;
        if (!hostDestroyed || destroyed) { s_wholeSinceMs.erase(p.name); continue; }
        auto it = s_wholeSinceMs.find(p.name);
        if (it == s_wholeSinceMs.end()) { s_wholeSinceMs[p.name] = now; continue; }
        if (it->second > 0 && now - it->second >= 10000.0) {
            it->second = -1;   // once per placeable
            COOP_EXPECT_MSG(false, "D2.placeable", p.name + " is destroyed on the host but whole here for 10 s (" + eb.NameWithNumber(p.o) + ")");
        }
    }
}

// v0.21.71 (me2-qa 002300, D2: the host shot ContCell BioPhysicsActor_2428, the client shot _2429; each broke on the shooter's screen
// only). A damageable BioPhysicsActor breaks by its own m_fCurrentHealth (BioPhysicsActor.TakeDamage, SFXGame.txt #11866; Omega's
// ContCell has m_fHealth 100), and a shot from another screen deals none here (replayed shots are suppressed). Its Kismet does reach
// every screen: its SeqEvent_TakeDamage events (attached to it by SeqAct_AttachToEvent; ContCell's _5 has DamageThreshold 100 and
// starts Blow_It_Up) fire on the host for a client's shot (PortKismet's own-fire report) and on a client for the host's (the host's
// event mirrored). An event that fired took at least its DamageThreshold of damage on the screen it came from, so when one of these
// events' TriggerCount rises and our copy's health is still above m_fHealth - DamageThreshold, ours takes that much: the health
// set (not TakeDamage, which would fire the events again) and ChangeMaterialParameters, the native that shows it. An event that
// fired here from our own damage finds the health lowered already. Every 250 ms, for the obj.* scan's BioPhysicsActors.
std::unordered_map<UObject*, int32_t> s_dmgCounts;   // event -> TriggerCount last seen
uint64_t s_dmgEpoch = 0;
int s_dmgLogs = 0;

void FollowDamage() {
    EngineBridge& eb = EngineBridge::Get();
    if (s_dmgEpoch != eb.WorldEpoch()) { s_dmgCounts.clear(); s_dmgEpoch = eb.WorldEpoch(); }
    UClass* dmgCls = eb.FindClass("SeqEvent_TakeDamage");
    if (!dmgCls) return;
    for (const Placeable& p : s_placeables) {
        if (!p.physics || !eb.IsLiveAt(p.o, p.index) || eb.IsPendingKill(p.o)) continue;
        if (Field<uint32_t>(p.o, Actor_Flags278) & Actor_bDeleteMe) continue;   // v0.21.236
        const float maxHealth = Field<float>(p.o, BioPhysicsActor_Health);
        float& cur = Field<float>(p.o, BioPhysicsActor_CurrentHealth);
        auto& evs = Field<TArray<UObject*>>(p.o, Actor_GeneratedEvents);
        if (!evs.Data || evs.Count <= 0 || evs.Count > 64) continue;
        float floor = cur;
        std::string why;
        for (int32_t i = 0; i < evs.Count; ++i) {
            UObject* ev = evs.Data[i];
            if (!ev || !eb.IsLiveObject(ev) || !eb.IsA(ev, dmgCls)) continue;
            const int32_t count = Field<int32_t>(ev, SeqEvent_TriggerCount);
            auto it = s_dmgCounts.find(ev);
            // v0.21.72: a first sight counts from 0: the event may have been fired for another screen's shot as soon as its level was
            // shown, before we saw it; one our own damage fired finds the health lowered already
            if (it == s_dmgCounts.end()) it = s_dmgCounts.emplace(ev, 0).first;
            if (count <= it->second) { it->second = count; continue; }
            it->second = count;
            const float threshold = Field<float>(ev, SeqEventTakeDamage_DamageThreshold);
            const float f = std::max(0.0f, maxHealth - threshold);
            if (f < floor) { floor = f; why = eb.NameWithNumber(ev) + " (threshold " + std::to_string(static_cast<int>(threshold)) + ")"; }
        }
        if (!(cur > 0.0f) || !(floor < cur)) continue;
        const float was = cur;
        cur = floor;
        const bool shown = eb.Call(p.o, "ChangeMaterialParameters", "BioPhysicsActor", nullptr);
        if (s_dmgLogs < 40) {
            ++s_dmgLogs;
            Log("StateNetLE2: " + eb.NameWithNumber(p.o) + "'s " + why + " fired with less damage here: health " +
                std::to_string(static_cast<int>(was)) + " -> " + std::to_string(static_cast<int>(floor)) + " of " +
                std::to_string(static_cast<int>(maxHealth)) + " (" + (shown ? "shown" : "ChangeMaterialParameters FAILED") + ")");
        }
    }
}

void Report() {
    EngineBridge& eb = EngineBridge::Get();
    if (!NetManager::Get().IsActive() || !eb.InGame() || !eb.WorldSettled()) return;
    static double s_resMs = 0, s_streamMs = 0, s_scanMs = 0, s_objMs = 0, s_dmgMs = 0;
    const double now = EngineBridge::NowMs();
    if (now - s_resMs >= 2000.0) { s_resMs = now; ReportResources(); }
    if (now - s_streamMs >= 3000.0) { s_streamMs = now; ReportStreaming(); }
    if (now - s_scanMs >= 10000.0 || s_placeEpoch != eb.WorldEpoch()) { s_scanMs = now; ScanPlaceables(); }   // v0.21.69
    if (now - s_objMs >= 3000.0) { s_objMs = now; ReportPlaceables(); }
    if (now - s_dmgMs >= 250.0) { s_dmgMs = now; FollowDamage(); }   // v0.21.71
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
