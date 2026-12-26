// v0.21.204 (user decision 11 Dec ~08:00: "ME1's medigel should be shared like the credits"): one medi-gel pool, the host's.
//
// The game (E:\ME LE 1 Dump): the count is the party inventory's m_fResourceMedigel (BioInventory +0xC0). A use is the power
// INTERNAL_POWER_ID_HEAL on Shepard (SFXGameModeDefault.UseFirstAid #26517; BioSFHandler_HUD.HandleEvent commands 3, token -2, and 20).
// Its script (SFXGameContent_Powers.txt BioHealSquadScript) needs someone hurt, takes one medi-gel at its RELEASE phase and heals
// the caster's whole squad. For a client that plays a squadmate it did nothing (002465): UseFirstAid wants an SFXPawn_Player, and the
// command menu's order on its hidden Shepard never started the heal.
//
// Now: a client asks (PurchaseRequest, itemType kMedigelUse; no new packet, as Quasar's results). The host orders the game's own heal on
// its Shepard, which takes one from the pool, heals everyone and keeps the game's checks and recharge. One order at a time: a second
// player's request while one runs, or with none left, is refused, so two players can't both use the last one. The count every player
// sees is the host's: it comes with the vitals (PlayerVitalsPacket.hostMedigel, 4 a second) and is written into our party inventory, so
// our own game refuses at 0 too. What our own game adds (a pickup's copy) goes back to the host's count. The save a client keeps is
// the host's, with the host's number; the mod saves nothing else on a client.

#include "MedigelLE1.hpp"

#include <cmath>
#include <cstring>
#include <string>
#include <windows.h>

#include "Core/Log.hpp"
#include "Network/NetManager.hpp"
#include "Util/Validation.hpp"
#include "EngineBridge.hpp"
#include "ClassScan.hpp"
#include "GameState.hpp"
#include "PortGame.hpp"
#include "PortRevive.hpp"
#include "PortSquad.hpp"
#include "SdkLayout.hpp"

namespace ME3Coop {
namespace MedigelLE1 {

using namespace Sdk;

namespace {

constexpr double kHealStartMs = 3000.0;     // host: an ordered heal that took no medi-gel by then didn't start
constexpr double kAskTimeoutMs = 5000.0;    // client: no answer by then

// host: the one order that runs now
struct Order { bool active = false; uint8_t slot = 0; float before = 0; double sentMs = 0; uint64_t epoch = 0; };
Order s_order;
// client
double s_askMs = 0;
float s_seen = -1.0f;
uint64_t s_epoch = 0;
int s_syncLogs = 0;

UObject* PartyInventory() {
    EngineBridge& eb = EngineBridge::Get();
    UObject* wi = eb.WorldInfo();
    UObject* squad = (wi && eb.IsA(wi, "BioWorldInfo")) ? Field<UObject*>(wi, BioWorldInfo_PlayerSquad) : nullptr;
    if (!squad || !eb.IsLiveObject(squad) || !eb.IsA(squad, "BioPlayerSquad")) return nullptr;
    Parms::ObjectReturn r{ nullptr };
    eb.Call(squad, "GetInventory", "BioPlayerSquad", &r);
    UObject* inv = static_cast<UObject*>(r.ReturnValue);
    return inv && eb.IsLiveObject(inv) && eb.IsA(inv, "BioInventory") ? inv : nullptr;
}
// v0.21.206 (E2469-1: a client's HUD kept its old number, 5 at Eden Prime, 33 at Port Hanshan). The HUD fills its medi-gel and grenade
// buttons each frame (UpdateAllCustomMappingWidgets, native 0xb10de0 -> UpdateCustomMappingWidget 0xb11eb0): it asks
// BioPowerManager.GetCurrentHealPower for the pawn the player controls. Only Shepard has that power, so for a played squadmate the count
// becomes -1 and the movie keeps what it showed last: the number from before we took the squadmate, or the movie file's own 33. (v0.21.205
// looked for a second inventory instead; there is none.) So we send the same UpdateCustomButtons call with the values the game
// would show for Shepard. The game sends only when its own values change, so ours stay; we send again when anything changed, and every
// 5 s in case the movie was rebuilt. The recharge frame stays empty: the heal runs on the host's Shepard, not on our copy.
constexpr uint8_t kSlotHeal = 5, kSlotGrenade = 6;   // EBioHUDCustomMapSlot as the native code passes them
UObject* s_hud = nullptr;
int32_t s_hudIndex = -1;
double s_hudScanMs = 0, s_hudSentMs = 0;
UObject* s_hudSentPanel = nullptr;
int s_hudSent[10] = {};
int s_hudLogs = 0;

// v0.21.208 (E2488-1, 002488: the number stayed, both icons broke): BioSFPanel.InvokeMethodArgs through ProcessEvent reaches the movie with no
// arguments at all. Its native wrapper (0x1b1140) reads the array only through GPropAddr, and execNativeParm (0x11f210) leaves that empty when
// it is given no result buffer, as the wrapper does; so any native that takes an array by reference gets an empty one from us. This calls the
// function behind the wrapper, UBioSFPanel::InvokeMethodArgs(name, args, FString* result), as the wrapper itself does. Its first bytes are
// compared first; on anything else nothing is called.
bool InvokeArgs(UObject* panel, const wchar_t* name, const TArrayRaw& args) {
    static const uint8_t kHead[] = { 0x48, 0x8B, 0xC4, 0x41, 0x56, 0x48, 0x83, 0xEC, 0x50, 0x48, 0xC7, 0x40, 0xD8, 0xFE, 0xFF, 0xFF, 0xFF };
    using Fn = void (*)(UObject*, const wchar_t*, const TArrayRaw*, void*);
    const uint8_t* at = reinterpret_cast<const uint8_t*>(GetModuleHandleW(nullptr)) + 0x1a5f20;
    static int s_ok = -1;
    if (s_ok < 0) {
        s_ok = IsValidReadPtr(at, sizeof kHead) && memcmp(at, kHead, sizeof kHead) == 0 ? 1 : 0;
        if (!s_ok) Log("MedigelLE1: the HUD's medi-gel number: the game's invoke function isn't where we know it; the number stays the game's");
    }
    if (!s_ok || !EngineBridge::Get().IsOnGameThread()) return false;
    reinterpret_cast<Fn>(const_cast<uint8_t*>(at))(panel, name, &args, nullptr);
    return true;
}

UObject* HudHandler(double now) {
    EngineBridge& eb = EngineBridge::Get();
    auto usable = [&](UObject* o) {
        UObject* panel = Field<UObject*>(o, SFHandler_Panel);
        return panel && eb.IsLiveObject(panel) && !eb.IsPendingKill(panel);
    };
    if (s_hud && eb.IsLiveAt(s_hud, s_hudIndex) && !eb.IsPendingKill(s_hud) && usable(s_hud)) return s_hud;
    s_hud = nullptr;
    if (now - s_hudScanMs < 2000.0) return nullptr;   // at most one scan every 2 s
    s_hudScanMs = now;
    UClass* cls = eb.FindClass("BioSFHandler_HUD");
    TArray<UObject*>* objs = eb.GObjects();
    if (!cls || !objs || !objs->Data) return nullptr;
    ClassScan huds(cls);   // v0.21.364
    for (int32_t i = 0; i < objs->Count; ++i) {
        UObject* o = objs->Data[i];
        if (!o || !huds.Is(o) || eb.IsPendingKill(o)) continue;   // the PC's is a subclass
        if (eb.NameWithNumber(o).rfind("Default__", 0) == 0 || !usable(o)) continue;
        s_hud = o; s_hudIndex = i;
    }
    return s_hud;
}

const Parms::HudMappedPower* MappedPower(UObject* hud, uint8_t slot) {
    const auto& arr = Field<TArrayRaw>(hud, Hud_MappedPowers);
    if (!arr.Data || arr.Count <= 0 || arr.Count > 32 || !IsValidReadPtr(arr.Data, static_cast<size_t>(arr.Count) * sizeof(Parms::HudMappedPower))) return nullptr;
    const auto* e = static_cast<const Parms::HudMappedPower*>(arr.Data);
    for (int i = 0; i < arr.Count; ++i) if (e[i].eMapSlot == slot) return &e[i];
    return nullptr;
}

std::string Values(const Parms::HudMappedPower* e) {
    if (!e) return "none";
    return "icon " + std::to_string(e->nIconRef) + " bar " + std::to_string(e->nBarBehaviorType) + "/" + std::to_string(e->nBarPercentage) +
           " count " + std::to_string(e->nQtyConsumable) + " usable " + std::to_string(e->nActivatable);
}

UObject* HealPower() {
    EngineBridge& eb = EngineBridge::Get();
    UObject* wi = eb.WorldInfo();
    UObject* mgr = (wi && eb.IsA(wi, "BioWorldInfo")) ? Field<UObject*>(wi, BioWorldInfo_PowerManager) : nullptr;
    UObject* shep = PortSquad::Get().LocalShepard();
    if (!mgr || !eb.IsLiveObject(mgr) || !shep || !eb.IsLiveObject(shep) || !eb.IsA(shep, "BioPawn")) return nullptr;
    UObject* beh = Field<UObject*>(shep, BioPawn_Behavior);
    if (!beh || !eb.IsLiveObject(beh) || !eb.IsA(beh, "BioEpicPawnBehavior")) return nullptr;
    Parms::GetCurrentHealPower g{ beh, nullptr, -1, 0u };
    if (!eb.Call(mgr, "GetCurrentHealPower", "BioPowerManager", &g) || !g.ReturnValue) return nullptr;
    UObject* power = static_cast<UObject*>(g.oPower);
    return power && eb.IsLiveObject(power) && eb.IsA(power, "BioPower") ? power : nullptr;
}

void HudTick(double now, int count, int grenades) {
    EngineBridge& eb = EngineBridge::Get();
    if (!PortSquad::Get().PossessedPawn()) { s_hudSentPanel = nullptr; return; }   // we play Shepard (a scene, no claim): the game does it
    UObject* hud = HudHandler(now);
    if (!hud) return;
    const Parms::HudMappedPower* heal = MappedPower(hud, kSlotHeal);
    const Parms::HudMappedPower* gren = MappedPower(hud, kSlotGrenade);
    if (heal && heal->nQtyConsumable >= 0) { s_hudSentPanel = nullptr; return; }   // the game has a count of its own for us
    // The power is looked up at most once a second: its icon and bar don't change on a client
    static double s_powerMs = 0;
    static int s_icon = 0, s_type = 0, s_bar = 0;
    static uint64_t s_powerEpoch = 0;
    if (now - s_powerMs > 1000.0 || s_powerEpoch != eb.WorldEpoch()) {
        s_powerMs = now;
        if (s_powerEpoch != eb.WorldEpoch()) { s_powerEpoch = eb.WorldEpoch(); s_icon = 0; }
        if (UObject* power = HealPower()) {
            struct { int32_t ReturnValue; } icon{ 0 };
            Parms::DeriveBarType t{};
            t.oPower = power;
            if (eb.Call(power, "GetPowerIcon", "BioPower", &icon) && eb.Call(hud, "DeriveComplexPowerBehaviorType", "BioSFHandler_HUD", &t)) {
                Parms::DeriveBarPercentage b{};
                b.eBehaviorType = t.ReturnValue;
                b.oPower = power;
                if (eb.Call(hud, "DerivePowerBarPercentage", "BioSFHandler_HUD", &b)) { s_icon = icon.ReturnValue; s_type = t.ReturnValue; s_bar = b.ReturnValue; }
            }
        }
    }
    if (s_icon <= 0) {
        static bool s_said = false;
        if (!s_said) { s_said = true; Log("MedigelLE1: the HUD's medi-gel number: no heal power (or no icon for it) on our Shepard's copy yet; nothing sent"); }
        return;
    }
    // the order of the native call: icon, bar type, bar percentage, count, usable; medi-gel, then grenades (those as the game has them)
    const int v[10] = { s_icon, s_type, s_bar, count, count > 0 ? 1 : 0,
                        gren ? gren->nIconRef : 15, gren ? gren->nBarBehaviorType : 6, gren ? gren->nBarPercentage : 1,   // as the game had them in 002488
                        gren ? gren->nQtyConsumable : grenades, gren ? gren->nActivatable : (grenades > 0 ? 1 : 0) };
    UObject* panel = Field<UObject*>(hud, SFHandler_Panel);
    bool same = panel == s_hudSentPanel;
    for (int i = 0; i < 10; ++i) same = same && v[i] == s_hudSent[i];
    if (same && now - s_hudSentMs < 5000.0) return;
    Parms::ASParam a[10] = {};
    for (int i = 0; i < 10; ++i) a[i].nVar = v[i];   // Type 0 = integer
    const bool ok = eb.IsA(panel, "BioSFPanel") && InvokeArgs(panel, L"UpdateCustomButtons", TArrayRaw{ a, 10, 10 });
    if (!same && s_hudLogs++ < 40)
        Log("MedigelLE1: the HUD's medi-gel number: sent " + std::to_string(count) + " (icon " + std::to_string(s_icon) + " bar " + std::to_string(s_type) + "/" +
            std::to_string(s_bar) + "; the game's own: medi-gel " + Values(heal) + ", grenades " + Values(gren) + ")" + (ok ? "" : " - the call FAILED"));
    s_hudSentPanel = panel;
    s_hudSentMs = now;
    for (int i = 0; i < 10; ++i) s_hudSent[i] = v[i];
}

int Whole(float v) { return static_cast<int>(std::floor(v + 0.001f)); }   // as PortRevive::MedigelForVitals

void Answer(uint8_t slot, bool ok, int left, const std::string& why) {
    PurchaseResultPacket r{};
    r.ok = ok ? 1 : 0;
    r.itemType = kMedigelUse;
    r.price = left;              // the pool afterwards; creditsAfter stays -1 (no credits changed)
    CopyToField(r.reason, why);
    NetManager::Get().SendToSlot(slot, CH_WORLD, r, true);
    Log("MedigelLE1: Player " + std::to_string(slot + 1) + "'s medi-gel: " + (ok ? "used" : "refused (" + why + ")") + "; " + std::to_string(left) + " left");
}

void HostTick(double now) {
    if (!s_order.active) return;
    EngineBridge& eb = EngineBridge::Get();
    if (s_order.epoch != eb.WorldEpoch()) { s_order = Order{}; return; }   // the host loaded: the client follows anyway
    UObject* inv = PartyInventory();
    const float have = inv ? Field<float>(inv, Inventory_Medigel) : -1.0f;
    if (inv && have < s_order.before - 0.5f) {
        const uint8_t slot = s_order.slot;
        s_order = Order{};
        Answer(slot, true, Whole(have), "");
        return;
    }
    if (now - s_order.sentMs < kHealStartMs) return;
    const uint8_t slot = s_order.slot;
    s_order = Order{};
    Answer(slot, false, inv ? Whole(have) : -1, "it can't be used now: nobody is hurt, or it is still recharging");
}

double s_riseMs = 0;      // client: when our own count last rose (a pickup here), 0 = not waiting
int s_riseHost = -1;      // the host's count at that moment
double s_wroteMs = 0;     // client: when we last wrote the host's count into ours (v0.21.242)

void ClientTick(double now) {
    EngineBridge& eb = EngineBridge::Get();
    if (s_askMs > 0 && now - s_askMs > kAskTimeoutMs) {
        s_askMs = 0;
        Log("MedigelLE1: the host never answered our medi-gel request (5 s)");
    }
    if (s_epoch != eb.WorldEpoch() || !eb.WorldSettled()) { s_epoch = eb.WorldEpoch(); s_seen = -1.0f; s_riseMs = 0; return; }   // a load sets the count itself
    const int host = PortRevive::Get().HostMedigelSeen(now);
    UObject* inv = host >= 0 ? PartyInventory() : nullptr;
    if (!inv) return;
    const float have = Field<float>(inv, Inventory_Medigel);
    // a use our own game ran after all (we play Shepard's copy ourselves, with no squadmate claimed): the host does it for real.
    // v0.21.242 (me1-qa 003024): a use takes exactly 1. Right after we write the host's count our game may cap it at its own
    // maximum (BioInventory.m_fMaxMedigel 5, SFXGame; the host's talents raise its own): at a join on the main menu 7 -> 5. That
    // drop, or any drop within 2 s of our write, is the cap, not a use: no request.
    if (s_seen >= 0 && have < s_seen - 0.5f) {
        const bool one = have > s_seen - 1.5f;
        if (one && now - s_wroteMs > 2000.0) RequestHeal("our own game used one");
        else if (s_syncLogs++ < 30) Log("MedigelLE1: our game lowered our medi-gel " + std::to_string(Whole(s_seen)) + " -> " + std::to_string(Whole(have)) +
                 (one ? " just after we set it" : "") + ": its own maximum, not a use; nothing sent");
    }
    // a pickup raises our own count before the host's number comes: up to 2 s for that, so the display doesn't jump down and up
    if (s_seen >= 0 && have > s_seen + 0.5f) { s_riseMs = now; s_riseHost = host; }
    if (s_riseMs > 0 && (host != s_riseHost || now - s_riseMs > 2000.0)) s_riseMs = 0;
    if (s_riseMs == 0 && Whole(have) != host) {
        if (s_syncLogs++ < 30) Log("MedigelLE1: our medi-gel " + std::to_string(Whole(have)) + " -> the host's " + std::to_string(host));
        Field<float>(inv, Inventory_Medigel) = static_cast<float>(host);
        s_wroteMs = now;
    }
    s_seen = Field<float>(inv, Inventory_Medigel);
    HudTick(now, Whole(s_seen), Field<int32_t>(inv, Inventory_Grenades));
}

} // namespace

void HostRequest(uint8_t slot) {
    EngineBridge& eb = EngineBridge::Get();
    UObject* inv = PartyInventory();
    const float have = inv ? Field<float>(inv, Inventory_Medigel) : -1.0f;
    const int left = inv ? Whole(have) : -1;
    if (!inv || !eb.WorldSettled()) return Answer(slot, false, left, "the host isn't in the game");
    if (have < 1.0f) return Answer(slot, false, left, "no medi-gel left");
    if (PortRevive::Get().HostDowned()) return Answer(slot, false, left, "the host is down: revive him instead");
    if (s_order.active) return Answer(slot, false, left, "one is being used already");
    APawn* shep = eb.PlayerPawn();
    UObject* pc = eb.PC();
    if (!shep || !eb.IsA(shep, "SFXPawn_Player") || eb.IsDownOrDead(shep) || !pc || !eb.IsA(pc, "BioPlayerController"))
        return Answer(slot, false, left, "the host's Shepard can't use it now (the Mako, a scene)");
    Parms::SquadOrderUsePower o{};
    o.pPawn = shep;
    if (!eb.FindName("INTERNAL_POWER_ID_HEAL", o.nmPower) || !eb.Call(pc, "SquadOrderUsePower", "BioPlayerController", &o))
        return Answer(slot, false, left, "the host's game has no heal order");
    Parms::NoParms n{};
    eb.Call(pc, "ApplyTacticalOrders", "BioPlayerController", &n);   // as PortGame::OrderPower
    s_order.active = true;
    s_order.slot = slot;
    s_order.before = have;
    s_order.sentMs = EngineBridge::NowMs();
    s_order.epoch = eb.WorldEpoch();
    Log("MedigelLE1: Player " + std::to_string(slot + 1) + " uses a medi-gel: the heal ordered on our Shepard (" + std::to_string(left) + " left before it)");
}

void ClientResult(const PurchaseResultPacket& r) {
    s_askMs = 0;
    const std::string why = SafeString(r.reason);
    Log("MedigelLE1: the host " + std::string(r.ok ? "used a medi-gel for us" : "refused our medi-gel (" + why + ")") + "; " + std::to_string(r.price) + " left");
    GameState::Get().SetStatus(r.ok ? "Medi-gel used; " + std::to_string(r.price) + " left for the squad." : "Medi-gel: " + why + ".");
}

bool RequestHeal(const char* how) {
    NetManager& net = NetManager::Get();
    if (!net.IsClient() || !net.IsHandshaken()) return false;
    const double now = EngineBridge::NowMs();
    if (s_askMs > 0 && now - s_askMs < kAskTimeoutMs) { Log(std::string("MedigelLE1: ") + how + ": our last request isn't answered yet; nothing sent"); return true; }
    if (PortRevive::Get().HostMedigelSeen(now) == 0) {
        Log(std::string("MedigelLE1: ") + how + ": the squad has no medi-gel; nothing sent");
        GameState::Get().SetStatus("Medi-gel: none left for the squad.");
        return true;
    }
    s_askMs = now;
    PurchaseRequestPacket q{};
    q.itemType = kMedigelUse;
    CopyToField(q.item, std::string("medigel"));
    net.SendToHost(CH_WORLD, q, true);
    Log(std::string("MedigelLE1: ") + how + ": asked the host to use a medi-gel");
    return true;
}

// probe "medigel hud": the counts the game reads here, what the HUD holds for the two buttons, and what we sent
void LogHud() {
    EngineBridge& eb = EngineBridge::Get();
    const double now = EngineBridge::NowMs();
    UObject* inv = PartyInventory();
    UObject* played = PortSquad::Get().PossessedPawn();
    UObject* hud = HudHandler(now);
    UObject* power = HealPower();
    Log("Probe: medigel hud: party inventory " + (inv ? eb.NameWithNumber(inv) + " holds " + std::to_string(Whole(Field<float>(inv, Inventory_Medigel))) : std::string("none")) +
        ", the host's count " + std::to_string(PortRevive::Get().HostMedigelSeen(now)) + ", we play " + (played ? eb.NameWithNumber(played) : std::string("Shepard")) +
        ", heal power on our Shepard " + (power ? eb.NameWithNumber(power) : std::string("none")));
    if (!hud) { Log("Probe: medigel hud: no HUD handler with a panel (asked at most every 2 s)"); return; }
    UObject* squad = Field<UObject*>(hud, Hud_PlayerSquad);
    UObject* wi = eb.WorldInfo();
    const bool ours = wi && eb.IsA(wi, "BioWorldInfo") && squad == Field<UObject*>(wi, BioWorldInfo_PlayerSquad);
    Log("Probe: medigel hud: " + eb.NameWithNumber(hud) + ", its squad " + (ours ? "is the world's" : squad ? "is ANOTHER one" : "none") +
        "; the game's medi-gel button " + Values(MappedPower(hud, kSlotHeal)) + "; grenades " + Values(MappedPower(hud, kSlotGrenade)) +
        "; we sent " + (s_hudSentPanel ? std::to_string(s_hudSent[3]) + ", " + std::to_string(static_cast<int>(now - s_hudSentMs)) + " ms ago" : std::string("nothing")));
}

void Tick() {
    NetManager& net = NetManager::Get();
    if (!net.IsActive()) { s_order = Order{}; s_askMs = 0; s_seen = -1.0f; s_syncLogs = 0; s_hudLogs = 0; s_hudSentPanel = nullptr; return; }
    const double now = EngineBridge::NowMs();
    if (net.IsHost()) HostTick(now);
    else if (net.IsClient()) ClientTick(now);
}

} // namespace MedigelLE1
} // namespace ME3Coop
