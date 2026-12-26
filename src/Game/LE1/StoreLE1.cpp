// v0.20.57 (ME1 review O1; HANDOFF_Code_2026-10-27 item 5; ME2's B3 user decision 4 Nov: "store credits should be shared"):
// ME1's stores through the host, with the host's credits, as ME3's StoreSync does for ME3 (reusing its PurchaseRequest /
// PurchaseResult packets; no wire change).
//
// The ME1 dump's script (BioSFHandler_Shop): the screen's Flash sends HandleEvent 6 (buy: BuyCurrentItem) or 7 (sell:
// SellCurrentItem). A buy takes item m_currentMasterIndex of m_combinedShopInventory (price = CalculatePurchasePriceFromBasePrice(
// m_shop.GetItemPriceAtMasterIndex), or CalculateSellPriceFromBasePrice for the buy-back slot) into the party inventory and takes
// the credits (BioInventory resource 0 = m_nResourceCredits), or a plot item (m_aPlotItem: credits, then
// BioWorldInfo.ExecuteStateTransition(m_exportID)). A sell takes party item m_currentMasterIndex out and pays
// CalculateSellPriceFromBasePrice(Item.CalculatePrice()).
//
// Client in a session: the press is swallowed and sent to the host (item = "i<ID>.m<manufacturer>.l<level>" or "p<exportID>",
// itemName = the price its screen shows). The host does it in its own party inventory (an item made the save loader's way,
// BioItemImporter.LoadGameItem + BioInventory.Add; a sold item found by the same key) and answers with its credits; on yes
// the client's screen runs its own press again, so both inventories get the item. The host's credits go to the clients
// whenever they change and every 10 s (PurchaseResult ok 2): the squad has one purse. Shops are random per game in ME1
// (as containers), so the host's game makes the client's item even when its own shop doesn't list it.

#include "StoreLE1.hpp"
#include "ClassScan.hpp"

#include <cctype>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <string>
#include <vector>

#include "Core/Log.hpp"
#include "Network/NetManager.hpp"
#include "Util/Validation.hpp"
#include "GameState.hpp"
#include "SdkLayout.hpp"
#include "PortSquad.hpp"
#include "PortKismet.hpp"
#include "MedigelLE1.hpp"
#include "PortGame.hpp"
#include <algorithm>

namespace ME3Coop {
namespace StoreLE1 {

using namespace Sdk;

const void* g_shopClass = nullptr;
void SendJunkNext();   // v0.21.2, below the anonymous namespace

namespace {

constexpr uint8_t kBuyItem = 0, kSellItem = 1, kBuyPlot = 2;   // PurchaseRequest.itemType (ME1)
// v0.21.26 (user decision, DECISIONS: a co-op player's Quasar winnings and losses go to the host's shared credits): a client's credit
// change while its own Quasar game runs (v0.21.22 keeps that game on its screen) goes to the host as a win or a loss
constexpr uint8_t kQuasarWin = 3, kQuasarLoss = 4;
constexpr const char* kQuasarKey = "quasar";
constexpr long kQuasarMaxWin = 1000, kQuasarMaxLoss = 500;   // v0.21.27: one result, generous (see HostRequest)
constexpr int32_t kQuasarMaxNetWin = 2000;                   // v0.21.27: a player's net Quasar winnings in a minute
struct QuasarWindow { double startMs = -1e12; int32_t net = 0; };
QuasarWindow s_quasarWin[kMaxPlayers];
constexpr uint8_t kResultNo = 0, kResultYes = 1, kResultCredits = 2;   // PurchaseResult.ok (ME1: 2 = the host's credits only)

struct Pending {
    bool active = false;
    UObject* handler = nullptr;
    uint8_t command = 0, type = 0;
    int32_t masterIndex = -1, plotIndex = -1;
    std::string key;
    int32_t price = 0;
    double sentMs = 0;
    bool junk = false;   // v0.21.2: one item of a "sell all junk"
};
Pending s_pending;
bool s_replaying = false;
bool s_registered = false;
UObject* s_openShop = nullptr;       // client: the shop handler last seen (its cash line is redrawn on a credits change)
// v0.21.26: client: Flux's Quasar game (BioSeqAct_DUISetQuasarLayout ops, bShow 0x0F8 bit 1: the game's screen shown / hidden) and
// our credits as last seen, so a change our own game made during it is told from the host's
std::vector<std::pair<UObject*, int32_t>> s_quasarOps;
uint64_t s_quasarEpoch = 0;
double s_quasarScanMs = 0, s_quasarOffMs = 0;
bool s_quasarOn = false;
int32_t s_seenCredits = -1;
// v0.21.202 (me1-qa 002405, 002351: after a kill a client's credits read 30 too high for about 10 s: the host's new count came first,
// then our own copy of the kill added its reward): client: the host's last count; a change our own game makes goes back to it at once
int32_t s_hostCredits = -1;
int s_hostCreditLogs = 0;
int32_t s_sentCredits = -1;
double s_lastCreditsCheckMs = 0, s_lastCreditsSendMs = 0;
int s_syncLogs = 0;
// v0.21.2 (DECISIONS 2683d765 item 5): a client's "sell all junk": its junk items, asked of the host one at a time
struct JunkItem { std::string key; int32_t price; };
std::vector<JunkItem> s_junkQueue;
UObject* s_junkHandler = nullptr;
int s_junkSold = 0, s_junkKept = 0;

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
UObject* PlayerSquad() {
    EngineBridge& eb = EngineBridge::Get();
    UObject* wi = eb.WorldInfo();
    UObject* squad = (wi && eb.IsA(wi, "BioWorldInfo")) ? Field<UObject*>(wi, BioWorldInfo_PlayerSquad) : nullptr;
    return squad && eb.IsLiveObject(squad) && eb.IsA(squad, "BioPlayerSquad") ? squad : nullptr;
}
TArray<UObject*>& Items(UObject* inv) { return Field<TArray<UObject*>>(inv, Inventory_Items); }

std::string ItemKey(UObject* item) {
    char b[48];
    snprintf(b, sizeof b, "i%d.m%d.l%u", Field<int32_t>(item, Item_ID), Field<int32_t>(item, ItemSoph_Manufacturer), Field<uint8_t>(item, ItemSoph_Level));
    return b;
}
bool ParseKey(const std::string& key, int& id, int& manu, unsigned& level) {
    return sscanf(key.c_str(), "i%d.m%d.l%u", &id, &manu, &level) == 3 && level < 256;
}

int32_t Credits(UObject* inv) { return inv ? Field<int32_t>(inv, Inventory_Credits) : -1; }
void SetCredits(UObject* inv, int32_t v) {
    if (!inv) return;
    const int32_t maxC = Field<int32_t>(inv, Inventory_MaxCredits);
    if (v < 0) v = 0;
    if (maxC > 0 && v > maxC) v = maxC;
    Field<int32_t>(inv, Inventory_Credits) = v;
}
void RedrawCash() {
    EngineBridge& eb = EngineBridge::Get();
    if (!s_openShop || !eb.IsLiveObject(s_openShop) || eb.IsPendingKill(s_openShop) || !eb.IsA(s_openShop, "BioSFHandler_Shop")) {
        s_openShop = nullptr;
        return;
    }
    Parms::ShopPrice scratch{};   // UpdatePartyCash has no parameters, only locals (0x30)
    eb.Call(s_openShop, "UpdatePartyCash", "BioSFHandler_Shop", &scratch);
}

// v0.21.3 (me1-qa 001323: the host's open shop kept its list and credits after a client's sales): host: our open shop screen, if
// any (a handler pre-initialized on a shop), rebuilt and its credits redrawn after a client's buy or sell
void HostRedrawShop() {
    EngineBridge& eb = EngineBridge::Get();
    UClass* cls = eb.FindClass("BioSFHandler_Shop");
    TArray<UObject*>* objs = eb.GObjects();
    for (int32_t i = 0; cls && objs && objs->Data && i < objs->Count; ++i) {
        UObject* o = objs->Data[i];
        if (!o || !eb.IsA(o, cls) || eb.IsPendingKill(o) || strncmp(eb.Name(o), "Default__", 9) == 0) continue;
        if (!(Field<uint32_t>(o, Shop_Flags) & 1u) || !Field<UObject*>(o, Shop_Shop)) continue;
        Parms::ShopRebuild rb{ Field<int32_t>(o, Shop_GuiIndex), 0, 0, {} };
        eb.Call(o, "RebuildAndUpdateShopInventory", "BioSFHandler_Shop", &rb);
        Parms::ShopPrice scratch{};
        eb.Call(o, "UpdatePartyCash", "BioSFHandler_Shop", &scratch);
        return;
    }
}

int32_t ScreenPrice(UObject* handler, float base, bool sell) {
    Parms::ShopPrice p{};
    p.basePrice = base;
    EngineBridge::Get().Call(handler, sell ? "CalculateSellPriceFromBasePrice" : "CalculatePurchasePriceFromBasePrice", "BioSFHandler_Shop", &p);
    return p.ReturnValue;
}

UObject* ItemImporter() {
    static UObject* s_cdo = nullptr;
    EngineBridge& eb = EngineBridge::Get();
    if (s_cdo && eb.IsLiveObject(s_cdo)) return s_cdo;
    UClass* cls = eb.FindClass("BioItemImporter");
    s_cdo = cls ? eb.FindDefaultObject(cls) : nullptr;
    return s_cdo;
}

void Answer(uint8_t slot, uint8_t ok, uint8_t type, int32_t price, int32_t creditsAfter, const std::string& key, const std::string& reason) {
    PurchaseResultPacket r{};
    r.ok = ok;
    r.itemType = type;
    r.price = price;
    r.creditsAfter = creditsAfter;
    CopyToField(r.item, key);
    CopyToField(r.reason, reason);
    NetManager::Get().SendToSlot(slot, CH_WORLD, r, true);
}

// Host: a client's buy or sell, in our own party inventory.
void HostRequest(uint8_t slot, const PurchaseRequestPacket& q) {
    EngineBridge& eb = EngineBridge::Get();
    const std::string key = SafeString(q.item);
    const std::string who = "Player " + std::to_string(slot + 1);
    UObject* inv = PartyInventory();
    if (!inv) { Answer(slot, kResultNo, q.itemType, 0, -1, key, "the host isn't in the game"); return; }
    const int32_t have = Credits(inv);
    long price = strtol(SafeString(q.itemName).c_str(), nullptr, 10);
    const int32_t maxC = Field<int32_t>(inv, Inventory_MaxCredits);
    if (price < 0 || (maxC > 0 && price > maxC)) price = -1;
    auto refuse = [&](const std::string& why) {
        Log("StoreLE1: " + who + " asked to " + (q.itemType == kSellItem ? "sell " : "buy ") + key + " for " + std::to_string(price) +
            " credits: refused (" + why + ")");
        Answer(slot, kResultNo, q.itemType, static_cast<int32_t>(price), have, key, why);
    };
    if (q.itemType == kQuasarWin || q.itemType == kQuasarLoss) {   // v0.21.26: a co-op player's Quasar result, to the squad's credits
        if (price <= 0) { refuse("a Quasar amount out of range"); return; }
        // v0.21.27 (the coordinator, the authority model: a client asks, the host decides): the host checks the result. The player
        // must stand at one of Flux's Quasar machines here (BIOA_STA60_09casino_DSG: BioInert_0 (-9684, -90, -29801), BioInert_1
        // (-10450, -1380, -29801)) in a Citadel map. One result is at most kQuasarMaxWin / kQuasarMaxLoss credits: the dump's Kismet
        // holds no payout table we could read (the low-stakes game costs 20 a play), so these are generous caps, not the game's own.
        // The player's net winnings are at most kQuasarMaxNetWin a minute.
        {
            std::string map = eb.MapName();
            for (char& ch : map) ch = static_cast<char>(toupper(static_cast<unsigned char>(ch)));
            FVector at;
            const bool here = PortSquad::Get().RecentPosition(slot, at, 3000.0);
            const FVector m0(-9684.0f, -90.0f, -29801.0f), m1(-10450.0f, -1380.0f, -29801.0f);
            const float d = here ? std::min((at - m0).Size(), (at - m1).Size()) : -1.0f;
            if (map.find("STA") == std::string::npos || !here || d > 1000.0f) {
                refuse(here ? "not at a Quasar machine (" + std::to_string(static_cast<int>(d)) + " units away)" : "no position of that player");
                return;
            }
            if ((q.itemType == kQuasarWin && price > kQuasarMaxWin) || (q.itemType == kQuasarLoss && price > kQuasarMaxLoss)) {
                refuse("more than one Quasar game can pay or take");
                return;
            }
            const double t = EngineBridge::NowMs();
            QuasarWindow& w = s_quasarWin[slot];
            if (t - w.startMs > 60000.0) { w.startMs = t; w.net = 0; }
            const int32_t netAfter = w.net + (q.itemType == kQuasarWin ? static_cast<int32_t>(price) : -static_cast<int32_t>(price));
            if (q.itemType == kQuasarWin && netAfter > kQuasarMaxNetWin) { refuse("more Quasar winnings in a minute than the game pays"); return; }
            w.net = netAfter;
        }
        int32_t after = q.itemType == kQuasarWin ? have + static_cast<int32_t>(price) : have - static_cast<int32_t>(price);
        if (after < 0) after = 0;   // its game played it already: the squad pays what it has
        if (maxC > 0 && after > maxC) after = maxC;
        SetCredits(inv, after);
        Log("StoreLE1: " + who + (q.itemType == kQuasarWin ? " won " : " lost ") + std::to_string(price) + " credits at Quasar (credits " +
            std::to_string(have) + " -> " + std::to_string(Credits(inv)) + ")");
        Answer(slot, kResultYes, q.itemType, static_cast<int32_t>(price), Credits(inv), kQuasarKey, "");
        HostRedrawShop();
        s_lastCreditsSendMs = 0;
        return;
    }
    if (price < 0 || (q.itemType == kSellItem && price == 0)) { refuse("a price out of range"); return; }
    if (q.itemType == kBuyItem || q.itemType == kBuyPlot) {
        if (have < price) { refuse("the squad has " + std::to_string(have) + " credits"); return; }
    }
    if (q.itemType == kBuyItem) {
        int id = 0, manu = -1; unsigned level = 0;
        if (!ParseKey(key, id, manu, level)) { refuse("not an item"); return; }
        if (UObject* squad = PlayerSquad()) {
            Parms::InventoryFull f{ 0, 1, 0 };
            if (eb.Call(squad, "IsInventoryFull", "BioPlayerSquad", &f) && f.ReturnValue) { refuse("the squad's inventory is full"); return; }
        }
        UObject* imp = ItemImporter();
        Parms::LoadGameItem m{};
        m.nID = id;
        m.sophistication = static_cast<uint8_t>(level);
        m.nmPackage = FNameRaw{ 0, 0 };   // 'None', as the save loader passes
        m.InOuter = inv;
        m.manuID = manu;
        if (!imp || !eb.Call(imp, "LoadGameItem", "BioItemImporter", &m) || !m.ReturnValue) { refuse("the host's game couldn't make that item"); return; }
        Parms::InventoryAdd a{ m.ReturnValue, -1 };
        eb.Call(inv, "Add", "BioInventory", &a);
        SetCredits(inv, have - static_cast<int32_t>(price));
    } else if (q.itemType == kSellItem) {
        TArray<UObject*>& items = Items(inv);
        int at = -1;
        for (int i = 0; items.Data && i < items.Count && i < 2000; ++i)
            if (items.Data[i] && eb.IsLiveObject(items.Data[i]) && ItemKey(items.Data[i]) == key) { at = i; break; }
        if (at < 0) { refuse("the host's game has no such item in the squad's inventory"); return; }
        Parms::InventoryRemove r{ at, nullptr };
        eb.Call(inv, "Remove", "BioInventory", &r);
        SetCredits(inv, have + static_cast<int32_t>(price));
    } else if (q.itemType == kBuyPlot) {
        int exportId = 0;
        if (sscanf(key.c_str(), "p%d", &exportId) != 1 || exportId <= 0) { refuse("not a plot item"); return; }
        UObject* wi = eb.WorldInfo();
        Parms::StateTransition t{ exportId, 0 };
        if (!wi || !eb.IsA(wi, "BioWorldInfo") || !eb.Call(wi, "ExecuteStateTransition", "BioWorldInfo", &t)) { refuse("the host's game didn't run its plot change"); return; }
        SetCredits(inv, have - static_cast<int32_t>(price));
    } else {
        refuse("an unknown request");
        return;
    }
    const int32_t after = Credits(inv);
    Log("StoreLE1: " + who + (q.itemType == kSellItem ? " sold " : " bought ") + key + " for " + std::to_string(price) +
        " credits in the host's game (credits " + std::to_string(have) + " -> " + std::to_string(after) + ")");
    Answer(slot, kResultYes, q.itemType, static_cast<int32_t>(price), after, key, "");
    HostRedrawShop();   // v0.21.3
    s_lastCreditsSendMs = 0;   // the others hear the new count at the next check
}

// Client: the host's answer.
void ClientResult(const PurchaseResultPacket& r) {
    EngineBridge& eb = EngineBridge::Get();
    UObject* inv = PartyInventory();
    if (r.creditsAfter >= 0) s_hostCredits = r.creditsAfter;   // v0.21.202
    if (r.ok == kResultCredits) {
        if (s_pending.active || !inv || r.creditsAfter < 0) return;
        if (Credits(inv) != r.creditsAfter) {
            if (s_syncLogs++ < 20) Log("StoreLE1: our credits " + std::to_string(Credits(inv)) + " -> the host's " + std::to_string(r.creditsAfter));
            SetCredits(inv, r.creditsAfter);
            RedrawCash();
        }
        s_seenCredits = Credits(inv);   // v0.21.26: the host's change, not our Quasar's
        return;
    }
    const std::string key = SafeString(r.item);
    if (key == kQuasarKey) {   // v0.21.26: the host took our Quasar result into the squad's credits
        if (inv && r.creditsAfter >= 0) { SetCredits(inv, r.creditsAfter); RedrawCash(); s_seenCredits = Credits(inv); }
        Log(std::string("StoreLE1: the host ") + (r.ok ? "took" : "REFUSED") + " our Quasar " + (r.itemType == kQuasarWin ? "win" : "loss") + " of " +
            std::to_string(r.price) + "; credits now " + std::to_string(r.creditsAfter));
        return;
    }
    if (!s_pending.active || key != s_pending.key) {
        Log("StoreLE1: the host's answer for " + key + " came for no request of ours; ignored");
        return;
    }
    Pending p = s_pending;
    s_pending = Pending{};
    if (p.junk) {   // v0.21.2: one junk item; our own copy goes on yes, stays on no
        if (r.ok && inv) {
            TArray<UObject*>& items = Items(inv);
            int at = -1;
            for (int i = 0; items.Data && i < items.Count && i < 2000; ++i)
                if (items.Data[i] && eb.IsLiveObject(items.Data[i]) && (Field<uint32_t>(items.Data[i], Item_Flags) & Item_bJunkItem) &&
                    ItemKey(items.Data[i]) == key) { at = i; break; }
            if (at >= 0) { Parms::InventoryRemove rm{ at, nullptr }; eb.Call(inv, "Remove", "BioInventory", &rm); }
            SetCredits(inv, r.creditsAfter);
            ++s_junkSold;
            Log("StoreLE1: the host sold our junk " + key + " for " + std::to_string(r.price) + " credits" + (at >= 0 ? "" : " (ours was gone already)") +
                "; credits now " + std::to_string(r.creditsAfter));
        } else {
            ++s_junkKept;
            Log("StoreLE1: the host refused our junk " + key + " (" + SafeString(r.reason) + "); it stays in our inventory");
            if (inv && r.creditsAfter >= 0) SetCredits(inv, r.creditsAfter);
        }
        RedrawCash();
        SendJunkNext();
        return;
    }
    if (!r.ok) {
        const std::string why = SafeString(r.reason);
        Log("StoreLE1: the host refused " + key + " (" + why + ")");
        GameState::Get().SetStatus("The host's game refused: " + why);
        if (inv && r.creditsAfter >= 0) { SetCredits(inv, r.creditsAfter); RedrawCash(); }
        return;
    }
    UObject* h = p.handler;
    const bool live = h && eb.IsLiveObject(h) && !eb.IsPendingKill(h) && eb.IsA(h, "BioSFHandler_Shop");
    const bool same = live && Field<int32_t>(h, Shop_MasterIndex) == p.masterIndex && Field<int32_t>(h, Shop_PlotItemIndex) == p.plotIndex;
    if (!same) {
        Log("StoreLE1: the host " + std::string(p.type == kSellItem ? "sold " : "bought ") + key + ", but our shop screen " +
            (live ? "moved to another item" : "is closed") + "; our inventory shows it at the next host save load");
        if (inv) { SetCredits(inv, r.creditsAfter); RedrawCash(); }
        return;
    }
    // our own screen does it again, from credits that end at the host's
    if (inv) SetCredits(inv, p.type == kSellItem ? r.creditsAfter - p.price : r.creditsAfter + p.price);
    Parms::ShopHandleEvent e{};
    e.nCommand = p.command;
    s_replaying = true;
    const bool ran = eb.Call(h, "HandleEvent", "BioSFHandler_Shop", &e);
    s_replaying = false;
    if (inv) SetCredits(inv, r.creditsAfter);
    RedrawCash();
    Log("StoreLE1: the host " + std::string(p.type == kSellItem ? "sold " : "bought ") + key + " for " + std::to_string(r.price) +
        " credits; our screen did the same (" + (ran ? "ok" : "HandleEvent FAILED") + "), credits now " + std::to_string(r.creditsAfter));
}

// v0.21.26: client: while our own Quasar game is up (and 2 s after it hides, for the last payout), a change of our credits that the
// host didn't send is our game's result: it goes to the host as a win or a loss
void QuasarTick(double now) {
    EngineBridge& eb = EngineBridge::Get();
    UObject* inv = PartyInventory();
    if (!inv) { s_seenCredits = -1; return; }
    if (s_quasarEpoch != eb.WorldEpoch()) { s_quasarEpoch = eb.WorldEpoch(); s_quasarOps.clear(); s_quasarScanMs = 0; s_quasarOn = false; s_quasarOffMs = 0; }
    if (s_quasarOps.empty() && now >= s_quasarScanMs) {
        s_quasarScanMs = now + 5000.0;
        UClass* cls = eb.FindClass("BioSeqAct_DUISetQuasarLayout");
        TArray<UObject*>* objs = eb.GObjects();
        ClassScan layouts(cls);   // v0.21.365: every 5 s on a client in every level without a Quasar machine
        for (int32_t i = 0; cls && objs && objs->Data && i < objs->Count; ++i) {
            UObject* o = objs->Data[i];
            if (o && layouts.Is(o) && !eb.IsPendingKill(o) && strncmp(eb.Name(o), "Default__", 9) != 0)
                s_quasarOps.emplace_back(o, Field<int32_t>(o, SeqOp_ActivateCount));
        }
    }
    for (auto& [op, count] : s_quasarOps) {
        if (!eb.IsLiveObject(op)) continue;
        const int32_t c = Field<int32_t>(op, SeqOp_ActivateCount);
        if (c == count) continue;
        count = c;
        const bool show = (Field<uint32_t>(op, QuasarLayout_Flags) & QuasarLayout_bShow) != 0;
        if (show && !s_quasarOn) { s_quasarOn = true; s_quasarOffMs = 0; Log("StoreLE1: our Quasar game started; its wins and losses go to the host's credits"); }
        else if (!show && s_quasarOn) { s_quasarOn = false; s_quasarOffMs = now + 2000.0; Log("StoreLE1: our Quasar game ended"); }
    }
    // v0.21.29 (me1-qa 001464: after Exit our "game up" stayed on, since the exit path doesn't run a hiding layout op): away from both
    // machines (1500 units) our game is over
    if (s_quasarOn) {
        APawn* me = eb.PlayerPawn();
        const FVector m0(-9684.0f, -90.0f, -29801.0f), m1(-10450.0f, -1380.0f, -29801.0f);
        if (me && std::min((eb.Location(me) - m0).Size(), (eb.Location(me) - m1).Size()) > 1500.0f) {
            s_quasarOn = false; s_quasarOffMs = now + 2000.0;
            Log("StoreLE1: our Quasar game is over (we left the machines)");
        }
    }
    const int32_t have = Credits(inv);
    const bool watching = s_quasarOn || now < s_quasarOffMs;
    if (!watching && s_seenCredits >= 0 && have != s_seenCredits && s_hostCredits >= 0 && have != s_hostCredits && !s_pending.active) {   // v0.21.202
        SetCredits(inv, s_hostCredits);
        RedrawCash();
        if (s_hostCreditLogs++ < 20) Log("StoreLE1: our own game changed our credits " + std::to_string(s_seenCredits) + " -> " + std::to_string(have) + "; back to the host's " + std::to_string(s_hostCredits));
        s_seenCredits = Credits(inv);
        return;
    }
    if (!watching || s_seenCredits < 0) { s_seenCredits = have; return; }
    if (have == s_seenCredits) return;
    const int32_t delta = have - s_seenCredits;
    s_seenCredits = have;
    PurchaseRequestPacket q{};
    q.itemType = delta > 0 ? kQuasarWin : kQuasarLoss;
    CopyToField(q.item, kQuasarKey);
    CopyToField(q.itemName, std::to_string(delta > 0 ? delta : -delta));
    NetManager::Get().SendToHost(CH_WORLD, q, true);
    Log("StoreLE1: our Quasar game " + std::string(delta > 0 ? "won " : "lost ") + std::to_string(delta > 0 ? delta : -delta) + " credits; sent to the host");
}

void HostShopTick(double now);           // v0.21.38 (below)
bool OpenShopAt(const std::string& path);

void Register() {
    PortKismet::RegisterShopOpener(&OpenShopAt);   // v0.21.38: a HubUseResult OpenShop from the host
    NetManager& net = NetManager::Get();
    net.RegisterHandler(PacketType::PurchaseRequest, [](uint8_t slot, const uint8_t* d, size_t) {
        if (!NetManager::Get().IsHost() || slot == 0 || slot >= kMaxPlayers) return;
        PurchaseRequestPacket q; memcpy(&q, d, sizeof(q));
        if (q.itemType == MedigelLE1::kMedigelUse) { MedigelLE1::HostRequest(slot); return; }   // v0.21.204
        HostRequest(slot, q);
    });
    net.RegisterHandler(PacketType::PurchaseResult, [](uint8_t, const uint8_t* d, size_t) {
        if (!NetManager::Get().IsClient()) return;
        PurchaseResultPacket r; memcpy(&r, d, sizeof(r));
        if (r.ok != kResultCredits && r.itemType == MedigelLE1::kMedigelUse) { MedigelLE1::ClientResult(r); return; }   // v0.21.204
        ClientResult(r);
    });
    Log("StoreLE1: stores go through the host (buy and sell requests, the host's credits for everyone)");
}

} // namespace

void Tick() {
    if (!s_registered) { s_registered = true; Register(); }
    NetManager& net = NetManager::Get();
    const double now = EngineBridge::NowMs();
    if (!net.IsActive()) { s_pending = Pending{}; s_sentCredits = -1; s_hostCredits = -1; s_seenCredits = -1; return; }
    if (net.IsClient()) {
        QuasarTick(now);   // v0.21.26
        if (s_pending.active && now - s_pending.sentMs > 8000.0) {
            Log("StoreLE1: the host never answered our request for " + s_pending.key + " (8 s); dropped");
            GameState::Get().SetStatus("The host didn't answer the store request; try again.");
            s_pending = Pending{};
            if (!s_junkQueue.empty()) { Log("StoreLE1: the rest of our junk sale is dropped (" + std::to_string(s_junkQueue.size()) + " items)"); s_junkQueue.clear(); }
        }
        return;
    }
    if (net.IsHost()) HostShopTick(now);   // v0.21.38
    if (!net.IsHost() || net.ConnectedClientCount() == 0 || now - s_lastCreditsCheckMs < 1000.0) return;
    s_lastCreditsCheckMs = now;
    UObject* inv = PartyInventory();
    if (!inv) return;
    const int32_t c = Credits(inv);
    if (c == s_sentCredits && now - s_lastCreditsSendMs < 10000.0) return;
    s_sentCredits = c;
    s_lastCreditsSendMs = now;
    PurchaseResultPacket r{};
    r.ok = kResultCredits;
    r.creditsAfter = c;
    net.Broadcast(CH_WORLD, r, true);
}

// v0.21.2 (DECISIONS 2683d765 item 5): the next junk item of a "sell all junk" to the host; at the end the shop's list is rebuilt
void SendJunkNext() {
    EngineBridge& eb = EngineBridge::Get();
    if (s_junkQueue.empty()) {
        UObject* h = s_junkHandler;
        if (h && eb.IsLiveObject(h) && !eb.IsPendingKill(h) && eb.IsA(h, "BioSFHandler_Shop")) {
            Parms::ShopRebuild rb{ Field<int32_t>(h, Shop_GuiIndex), 0, 0, {} };
            eb.Call(h, "RebuildAndUpdateShopInventory", "BioSFHandler_Shop", &rb);
        }
        s_junkHandler = nullptr;
        Log("StoreLE1: our junk sale through the host is done: " + std::to_string(s_junkSold) + " sold, " + std::to_string(s_junkKept) + " kept");
        GameState::Get().SetStatus(s_junkKept ? "Sold " + std::to_string(s_junkSold) + " junk items through the host; " + std::to_string(s_junkKept) +
                                                    " the host's game doesn't have stay in your inventory."
                                              : "Sold " + std::to_string(s_junkSold) + " junk items through the host.");
        return;
    }
    const JunkItem j = s_junkQueue.front();
    s_junkQueue.erase(s_junkQueue.begin());
    Pending p;
    p.active = true;
    p.junk = true;
    p.handler = s_junkHandler;
    p.type = kSellItem;
    p.key = j.key;
    p.price = j.price;
    p.sentMs = EngineBridge::NowMs();
    PurchaseRequestPacket q{};
    q.itemType = kSellItem;
    if (s_junkHandler && eb.IsLiveObject(s_junkHandler)) CopyToField(q.store, eb.FullPath(Field<UObject*>(s_junkHandler, Shop_Shop), 6));
    CopyToField(q.item, j.key);
    CopyToField(q.itemName, std::to_string(j.price));
    NetManager::Get().SendToHost(CH_WORLD, q, true);
    s_pending = p;
}

bool AllowSellAllJunk(UObject* handler) {
    NetManager& net = NetManager::Get();
    if (!net.IsClient() || !net.IsHandshaken()) return true;
    EngineBridge& eb = EngineBridge::Get();
    s_openShop = handler;
    if (s_pending.active) { GameState::Get().SetStatus("Waiting for the host's answer to the last store request..."); return false; }
    UObject* inv = PartyInventory();
    if (!inv) return true;
    TArray<UObject*>& items = Items(inv);
    s_junkQueue.clear();
    int unpriced = 0;
    for (int i = 0; items.Data && i < items.Count && i < 2000; ++i) {
        UObject* item = items.Data[i];
        if (!item || !eb.IsLiveObject(item) || !(Field<uint32_t>(item, Item_Flags) & Item_bJunkItem)) continue;
        Parms::FloatReturn base{ 0.0f };
        eb.Call(item, "CalculatePrice", "BioItem", &base);
        const int32_t price = ScreenPrice(handler, base.ReturnValue, true);
        if (price <= 0) { ++unpriced; continue; }
        s_junkQueue.push_back({ ItemKey(item), price });
    }
    if (s_junkQueue.empty()) return true;   // nothing to sell: the game's own box says so
    s_junkHandler = handler;
    s_junkSold = s_junkKept = 0;
    Log("StoreLE1: \"sell all junk\": asking the host to sell our " + std::to_string(s_junkQueue.size()) + " junk items, one at a time" +
        (unpriced ? " (" + std::to_string(unpriced) + " with no price left out)" : std::string()));
    GameState::Get().SetStatus("Selling " + std::to_string(s_junkQueue.size()) + " junk items through the host...");
    SendJunkNext();
    return false;
}

bool AllowShopEvent(UObject* handler, uint8_t command) {
    if (s_replaying || (command != 6 && command != 7)) return true;
    NetManager& net = NetManager::Get();
    if (!net.IsClient() || !net.IsHandshaken()) return true;
    EngineBridge& eb = EngineBridge::Get();
    s_openShop = handler;
    if (s_pending.active) {
        GameState::Get().SetStatus("Waiting for the host's answer to the last store request...");
        return false;
    }
    const bool buying = (Field<uint32_t>(handler, Shop_Flags) & Shop_bPlayerBuying) != 0;
    Pending p;
    p.handler = handler;
    p.command = command;
    p.masterIndex = Field<int32_t>(handler, Shop_MasterIndex);
    p.plotIndex = Field<int32_t>(handler, Shop_PlotItemIndex);
    if (command == 6 && buying) {
        UObject* combined = Field<UObject*>(handler, Shop_CombinedInventory);
        UObject* shop = Field<UObject*>(handler, Shop_Shop);
        if (!combined || !eb.IsLiveObject(combined) || !shop || !eb.IsLiveObject(shop)) return true;
        TArray<UObject*>& items = Items(combined);
        TArrayRaw& plots = Field<TArrayRaw>(combined, Inventory_PlotItems);
        if (p.masterIndex >= 0 && items.Data && p.masterIndex < items.Count && items.Data[p.masterIndex]) {
            Parms::ShopItemPrice ip{ p.masterIndex, 0.0f };
            eb.Call(shop, "GetItemPriceAtMasterIndex", "BioShop", &ip);
            p.price = ScreenPrice(handler, ip.ReturnValue, Field<uint8_t>(handler, Shop_CurrentSlot) == Shop_SlotBuyback);
            p.key = ItemKey(items.Data[p.masterIndex]);
            p.type = kBuyItem;
        } else if (p.plotIndex >= 0 && plots.Data && p.plotIndex < plots.Count) {
            const uint8_t* rec = static_cast<const uint8_t*>(plots.Data) + static_cast<size_t>(p.plotIndex) * PlotItem_Stride;
            p.price = ScreenPrice(handler, static_cast<float>(*reinterpret_cast<const int32_t*>(rec + PlotItem_BasePrice)), false);
            p.key = "p" + std::to_string(*reinterpret_cast<const int32_t*>(rec + PlotItem_ExportID));
            p.type = kBuyPlot;
        } else {
            return true;   // nothing to buy: the game says so itself
        }
        UObject* inv = PartyInventory();
        if (inv && Credits(inv) < p.price) return true;   // the game's own "insufficient credits" (our credits are the host's)
    } else if (command == 7 && !buying) {
        UObject* inv = PartyInventory();
        if (!inv) return true;
        TArray<UObject*>& items = Items(inv);
        if (p.masterIndex < 0 || !items.Data || p.masterIndex >= items.Count || !items.Data[p.masterIndex]) return true;
        UObject* item = items.Data[p.masterIndex];
        Parms::FloatReturn base{ 0.0f };
        eb.Call(item, "CalculatePrice", "BioItem", &base);
        p.price = ScreenPrice(handler, base.ReturnValue, true);
        p.key = ItemKey(item);
        p.type = kSellItem;
        // v0.20.60 (000841: the grenade entry sold for price -1, nothing moved): an item with no price isn't sold through the host
        if (p.price <= 0) {
            Log("StoreLE1: " + p.key + " (" + eb.Name(eb.ClassOf(item)) + ") has no sell price (" + std::to_string(p.price) + "); not sold");
            return false;
        }
    } else {
        return true;   // the game's own mode warning
    }
    p.active = true;
    p.sentMs = EngineBridge::NowMs();
    PurchaseRequestPacket q{};
    q.itemType = p.type;
    CopyToField(q.store, eb.FullPath(Field<UObject*>(handler, Shop_Shop), 6));
    CopyToField(q.item, p.key);
    CopyToField(q.itemName, std::to_string(p.price));
    net.SendToHost(CH_WORLD, q, true);
    s_pending = p;
    Log("StoreLE1: asked the host to " + std::string(p.type == kSellItem ? "sell " : "buy ") + p.key + " for " + std::to_string(p.price) + " credits");
    GameState::Get().SetStatus("Asking the host's game...");
    return false;
}

// v0.20.58 (ME1 QA after 000833: no shop in Runt's saves; ME2's `store yes|no` as the model). `store open` calls the game's own
// MassEffectGuiManager.ShowShopGui(shop) on a loaded BioShop (BioSeqAct_OpenShop is native and does this with its m_shop), so a
// shop level streamed in by `cooptest stream <package>` (the Normandy's NOR10_11_DSG) opens without walking there. `store buy|sell
// <n>` set the screen's trade state and index and send the screen's own press (HandleEvent 6 / 7) through ProcessEvent, so a
// client's press takes the co-op path exactly as a click does.
namespace {
std::string LowerS(std::string s) { for (char& c : s) c = static_cast<char>(tolower(static_cast<unsigned char>(c))); return s; }
UObject* OpenShopHandler() {
    EngineBridge& eb = EngineBridge::Get();
    if (s_openShop && eb.IsLiveObject(s_openShop) && !eb.IsPendingKill(s_openShop) && (Field<uint32_t>(s_openShop, Shop_Flags) & 1u)) return s_openShop;
    UClass* cls = eb.FindClass("BioSFHandler_Shop");
    TArray<UObject*>* objs = eb.GObjects();
    for (int32_t i = 0; cls && objs && objs->Data && i < objs->Count; ++i) {
        UObject* o = objs->Data[i];
        if (!o || !eb.IsA(o, cls) || eb.IsPendingKill(o) || strncmp(eb.Name(o), "Default__", 9) == 0) continue;
        if ((Field<uint32_t>(o, Shop_Flags) & 1u) && Field<UObject*>(o, Shop_Shop)) { s_openShop = o; return o; }   // pre-initialized on a shop
    }
    return nullptr;
}
void ListItems(const char* what, UObject* inv, int maxRows) {
    EngineBridge& eb = EngineBridge::Get();
    if (!inv) { Log(std::string("StoreLE1: probe: ") + what + ": none"); return; }
    TArray<UObject*>& items = Items(inv);
    std::string s;
    for (int i = 0; items.Data && i < items.Count && i < maxRows; ++i) {
        UObject* it = items.Data[i];
        if (!it || !eb.IsLiveObject(it)) continue;
        Parms::FloatReturn base{ 0.0f };
        eb.Call(it, "CalculatePrice", "BioItem", &base);
        s += " [" + std::to_string(i) + "] " + ItemKey(it) + " " + eb.Name(eb.ClassOf(it)) + " " + std::to_string(static_cast<int>(base.ReturnValue));
    }
    Log(std::string("StoreLE1: probe: ") + what + " (" + std::to_string(items.Count) + " items):" + (s.empty() ? " none" : s));
}
} // namespace

// `store open` and v0.21.38's HubUseResult OpenShop: the loaded BioShop whose path holds `path` (lower case; "" = the first), opened
// with the game's own MassEffectGuiManager.ShowShopGui
namespace {   // the same anonymous namespace as the declarations above Register
bool OpenShopAt(const std::string& pathIn) {
    EngineBridge& eb = EngineBridge::Get();
    const std::string want = LowerS(pathIn);
    UClass* cls = eb.FindClass("BioShop");
    TArray<UObject*>* objs = eb.GObjects();
    UObject* shop = nullptr;
    for (int32_t i = 0; cls && objs && objs->Data && i < objs->Count && !shop; ++i) {
        UObject* o = objs->Data[i];
        if (!o || !eb.IsA(o, cls) || eb.IsPendingKill(o) || strncmp(eb.Name(o), "Default__", 9) == 0) continue;
        if (want.empty() || LowerS(eb.FullPath(o, 8)).find(want) != std::string::npos) shop = o;
    }
    if (!shop) { Log("StoreLE1: store open: no loaded BioShop" + (want.empty() ? std::string() : " matching '" + want + "'") + " (stream its level in first: cooptest stream <package>)"); return false; }
    UObject* pc = eb.PC();
    Parms::ObjectReturn r{ nullptr };
    UObject* mgr = (pc && eb.Call(pc, "GetScaleFormManager", "PlayerController", &r)) ? static_cast<UObject*>(r.ReturnValue) : nullptr;
    if (!mgr || !eb.IsA(mgr, "MassEffectGuiManager")) { Log("StoreLE1: store open: no MassEffectGuiManager"); return false; }
    Parms::ShowShopGui p{};
    p.shop = shop;
    const bool ok = eb.Call(mgr, "ShowShopGui", "MassEffectGuiManager", &p);
    Log("StoreLE1: store open " + eb.FullPath(shop, 8) + ": ShowShopGui " + (ok ? "called" : "FAILED") + "; `store list` names the screen's items");
    return ok;
}

} // namespace

// v0.21.60 (001552, still o2_client_12s: two Store screens drawn over each other on the client). The host's first talk opened the
// standard shop in our copy; the host left its shop, ours stayed up (a client closes its own), and the host's second talk's
// OpenShop opened the upgrade shop. MassEffectGuiManager.ShowShopGui (SFXGame.txt #21487) creates and adds a 'shop' panel
// whatever is up, so both stayed, with both item lists and descriptions. Before it runs, a 'shop' panel still up goes through the
// game's own HideShopGui (#21489: RemovePanel(GetPanelByTag('shop')), mode 7 off, the pause flag back).
void BeforeShowShop(UObject* mgr) {
    if (!NetManager::Get().IsActive() || !mgr) return;
    EngineBridge& eb = EngineBridge::Get();
    static FNameRaw s_tag{};
    static bool s_haveTag = false;
    if (!s_haveTag) s_haveTag = eb.FindName("shop", s_tag) || eb.FindName("Shop", s_tag);
    if (!s_haveTag || !eb.IsLiveObject(mgr) || !eb.IsA(mgr, "MassEffectGuiManager")) return;
    Parms::GetPanelByTag g{ s_tag, nullptr };
    if (!eb.Call(mgr, "GetPanelByTag", "BioSFManager", &g) || !g.ReturnValue) return;
    const bool ok = eb.Call(mgr, "HideShopGui", "MassEffectGuiManager", nullptr);
    Log(std::string("StoreLE1: a shop screen opens while another is still up: ") +
        (ok ? "the old one closed first (HideShopGui)" : "HideShopGui FAILED, both stay"));
}

namespace {
// v0.21.38 (the 17 Nov B5/B6/B8; ME1 QA 001479: Player 2 asked for Opold's talk, the host's game ran it with its Shepard, and the
// talk's BioSeqAct_OpenShop opened the shop on the HOST's screen; the client's stayed in the world). A shop screen that opens on the
// host within 3 minutes of accepting a client's hub use (a talk the client asked for), the first one after that accept, is that
// client's: the host's screen closes (BioSFHandler_Shop.ShutDown) and the client is sent HubUseResult
// OpenShop with the shop's path, which opens it there. Its purchases go through the host's credits as every client shop does.
void HostShopTick(double now) {
    static UObject* s_handled = nullptr;
    static bool s_used = false;   // one shop per accepted talk; the next accept clears it
    static double s_checkMs = 0;
    if (now - s_checkMs < 250.0) return;
    s_checkMs = now;
    const uint8_t slot = PortKismet::Get().HubAcceptedFor(180000.0);
    if (!slot || slot >= kMaxPlayers) { s_used = false; return; }
    if (s_used) return;
    UObject* h = OpenShopHandler();
    if (!h) { s_handled = nullptr; return; }
    if (h == s_handled) return;
    s_handled = h;
    EngineBridge& eb = EngineBridge::Get();
    UObject* shop = Field<UObject*>(h, Shop_Shop);
    if (!shop || !eb.IsLiveObject(shop)) return;
    const std::string path = eb.FullPath(shop, 8);
    if (!NetManager::Get().IsSlotReady(slot)) { Log("StoreLE1: the shop " + path + " opened after Player " + std::to_string(slot + 1) + "'s talk, but that player left: ours"); return; }
    s_used = true;
    eb.Call(h, "ShutDown", "BioSFHandler_Shop", nullptr);
    HubUseResultPacket r{};
    r.result = HubUseResultCode::OpenShop;
    r.group = HubUseGroup::Story;
    std::string tail = path;
    if (tail.size() >= static_cast<size_t>(kMaxHubUseWhat)) tail = tail.substr(tail.size() - (kMaxHubUseWhat - 1));   // the end names the shop
    CopyToField(r.what, tail);
    NetManager::Get().SendToSlot(slot, CH_WORLD, r, true);
    Log("StoreLE1: the shop " + path + " opened on our screen from Player " + std::to_string(slot + 1) + "'s talk: closed here, sent to that player");
    PortGame::ShowNotice("SHOP", "Player " + std::to_string(slot + 1) + " asked for this talk: the shop opens on their screen.", 6000);
}
} // namespace

void Probe(const std::string& argIn) {
    EngineBridge& eb = EngineBridge::Get();
    const std::string arg = LowerS(argIn);
    const size_t sp = arg.find(' ');
    const std::string cmd = arg.substr(0, sp);
    const std::string rest = sp == std::string::npos ? "" : arg.substr(arg.find_first_not_of(' ', sp) == std::string::npos ? arg.size() : arg.find_first_not_of(' ', sp));
    UObject* inv = PartyInventory();
    if (cmd == "quasar") {   // v0.21.28 (me1-qa 001462: the relay can't press Quasar's in-round buttons): `store quasar <+n|-n>` changes our
        // credits by n as the Quasar game would; during our own Quasar game (and 2 s after) the tick sends it to the host as a win or a loss
        const long d = strtol(rest.c_str(), nullptr, 10);
        if (!inv || d == 0) { Log("StoreLE1: probe quasar <+n|-n>: no inventory or no amount"); return; }
        SetCredits(inv, Credits(inv) + static_cast<int32_t>(d));
        Log("StoreLE1: probe quasar: our credits changed by " + std::to_string(d) + " to " + std::to_string(Credits(inv)) +
            (s_quasarOn || EngineBridge::NowMs() < s_quasarOffMs ? " (our Quasar game is up: it goes to the host)" : " (no Quasar game of ours is up: the host's next sync puts them back)"));
        return;
    }
    if (cmd.empty() || cmd == "list") {
        UClass* cls = eb.FindClass("BioShop");
        TArray<UObject*>* objs = eb.GObjects();
        int n = 0;
        for (int32_t i = 0; cls && objs && objs->Data && i < objs->Count; ++i) {
            UObject* o = objs->Data[i];
            if (!o || !eb.IsA(o, cls) || eb.IsPendingKill(o) || strncmp(eb.Name(o), "Default__", 9) == 0) continue;
            const std::string path = eb.FullPath(o, 8);
            if (!rest.empty() && LowerS(path).find(rest) == std::string::npos) continue;
            Log("StoreLE1: probe: shop " + path);
            ++n;
        }
        UObject* h = OpenShopHandler();
        Log("StoreLE1: probe: " + std::to_string(n) + " shop(s) loaded; our credits " + std::to_string(Credits(inv)) + "; a shop screen " +
            (h ? "is open (" + std::string((Field<uint32_t>(h, Shop_Flags) & Shop_bPlayerBuying) ? "buying" : "selling") + ", index " +
                 std::to_string(Field<int32_t>(h, Shop_MasterIndex)) + ")" : std::string("isn't open")) +
            (s_pending.active ? "; waiting for the host on " + s_pending.key : ""));
        if (h) ListItems("the shop's", Field<UObject*>(h, Shop_CombinedInventory), 200);
        ListItems("the squad's", inv, 200);
        return;
    }
    if (cmd == "open") {
        OpenShopAt(rest);
        return;
    }
    if (cmd == "buy" || cmd == "sell") {
        UObject* h = OpenShopHandler();
        if (!h) { Log("StoreLE1: probe: store " + cmd + ": no shop screen is open (store open first)"); return; }
        const bool buy = cmd == "buy";
        const int n = rest.empty() ? 0 : atoi(rest.c_str());
        Parms::ShopHandleEvent mode{};
        mode.nCommand = buy ? 10 : 9;   // SetTradeState(TRUE / FALSE)
        if (((Field<uint32_t>(h, Shop_Flags) & Shop_bPlayerBuying) != 0) != buy) eb.Call(h, "HandleEvent", "BioSFHandler_Shop", &mode);
        Field<int32_t>(h, Shop_MasterIndex) = n;
        Field<int32_t>(h, Shop_PlotItemIndex) = -1;
        if (Field<uint8_t>(h, Shop_CurrentSlot) == Shop_SlotBuyback) Field<uint8_t>(h, Shop_CurrentSlot) = 0;   // not the buy-back slot
        Log("StoreLE1: probe: store " + cmd + " " + std::to_string(n) + ": the screen's own press (HandleEvent " + (buy ? "6" : "7") + ")");
        Parms::ShopHandleEvent press{};
        press.nCommand = buy ? 6 : 7;
        eb.Call(h, "HandleEvent", "BioSFHandler_Shop", &press);
        return;
    }
    if (cmd == "junk") {   // v0.21.2: `store junk <n>[,<m>...]` marks the squad's items n, m ... as junk (the screen's own flag)
        if (!inv) { Log("StoreLE1: probe: store junk: no party inventory"); return; }
        TArray<UObject*>& items = Items(inv);
        std::string done;
        for (size_t at = 0; at < rest.size();) {
            const int n = atoi(rest.c_str() + at);
            if (items.Data && n >= 0 && n < items.Count && items.Data[n]) {
                Field<uint32_t>(items.Data[n], Item_Flags) |= Item_bJunkItem;
                done += " " + std::to_string(n) + "=" + ItemKey(items.Data[n]);
            }
            const size_t comma = rest.find(',', at);
            if (comma == std::string::npos) break;
            at = comma + 1;
        }
        Log("StoreLE1: probe: store junk: marked" + (done.empty() ? std::string(" nothing") : done));
        return;
    }
    if (cmd == "selljunk") {   // v0.21.2: the screen's own "sell all junk" call (through ProcessEvent, so a client takes the co-op path)
        UObject* h = OpenShopHandler();
        if (!h) { Log("StoreLE1: probe: store selljunk: no shop screen is open (store open first)"); return; }
        uint8_t parms[0x20] = {};
        const bool ok = eb.Call(h, "SellAllJunk", "BioSFHandler_Shop", parms);
        Log(std::string("StoreLE1: probe: store selljunk: SellAllJunk ") + (ok ? "called" : "FAILED"));
        return;
    }
    Log("StoreLE1: probe: store [list [filter]] | open [filter] | buy <n> | sell <n> | junk <n>[,<m>...] | selljunk");
}

} // namespace StoreLE1
} // namespace ME3Coop
