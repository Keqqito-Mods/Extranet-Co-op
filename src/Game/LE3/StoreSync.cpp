#include "StoreSync.hpp"

#include <algorithm>
#include <cctype>
#include <cstdio>
#include <cstring>

#include "Core/Log.hpp"
#include "Network/NetManager.hpp"
#include "Util/Validation.hpp"
#include "GameState.hpp"
#include "SquadManager.hpp"
#include "WorldSync.hpp"

namespace ME3Coop {

using namespace Sdk;

namespace {
constexpr double kArmMs = 8000.0;

std::string Lower(std::string s) {
    for (auto& c : s) c = static_cast<char>(tolower(static_cast<unsigned char>(c)));
    return s;
}
std::string FStr(const uint8_t* at) { return EngineBridge::FStringToUtf8(*reinterpret_cast<const FStringRaw*>(at)); }
// v0.18.34 (WORKLIST_2026-10-31 H11: "Model Citadel (quest item) ... refused (not sold here; it has 1: )"): the store screen fills
// sChoiceName from srChoiceName when it opens, so a store the host's game hasn't opened (its data's defaults) has the strref only
std::string ItemName(const uint8_t* it) {
    std::string n = FStr(it + StoreItem_ChoiceName);
    if (n.empty()) {
        const int32_t sr = *reinterpret_cast<const int32_t*>(it + StoreItem_srChoiceName);
        if (sr > 0) WorldSync::Get().ResolveTlk(sr, n);
    }
    return n;
}
// v0.21.119 (003454: "Medi-Gel Capacity " from the screen vs "Medi-Gel Capacity <CUSTOM0>" in the data): the name
// before its first <token>, lower case, without trailing spaces. The screen fills a token (a tier's numeral) when it
// stocks, the data keeps it raw, so only the text before it can match.
std::string NameKey(const std::string& s) {
    std::string k = Lower(s.substr(0, s.find('<')));
    while (!k.empty() && (k.back() == ' ' || k.back() == ',')) k.pop_back();
    return k;
}
const char* TypeName(uint8_t t) {
    static const char* k[] = { "mod", "quest item", "decoration", "weapon", "weapon upgrade", "helmet", "chest armour", "shoulder armour",
                               "leg armour", "arm armour", "armour", "armour set", "medi-gel upgrade", "bonus power", "respec",
                               "intel reward", "category", "back", "intel summary" };
    return t < sizeof(k) / sizeof(k[0]) ? k[t] : "item";
}
bool Buyable(uint8_t t) { return t != TYPE_NESTEDCATEGORY && t != TYPE_RETURN && t != TYPE_INTELSUMMARY; }
// Bonus powers, respecs and intel rewards change Shepard himself: the host buys those.
bool ShepardOnly(uint8_t t) { return t == TYPE_POWER || t == TYPE_TALENTRESET || t == TYPE_INTELREWARD; }
} // namespace

StoreSync& StoreSync::Get() {
    static StoreSync instance;
    return instance;
}

void StoreSync::Initialize() {
    NetManager& net = NetManager::Get();
    net.RegisterHandler(PacketType::PurchaseRequest, [this](uint8_t slot, const uint8_t* d, size_t) {
        PurchaseRequestPacket p; memcpy(&p, d, sizeof(p));
        if (NetManager::Get().IsHost()) HandleRequest(slot, p);
    });
    net.RegisterHandler(PacketType::PurchaseResult, [this](uint8_t, const uint8_t* d, size_t) {
        PurchaseResultPacket p; memcpy(&p, d, sizeof(p));
        if (NetManager::Get().IsClient()) HandleResult(p);
    });
}

void StoreSync::OnSessionEnded() {
    m_armStore = nullptr;
    m_pending = Pending{};
    m_banner.clear();
}

void StoreSync::Tick() {
    const double now = EngineBridge::NowMs();
    if (!m_banner.empty() && now >= m_bannerUntilMs) m_banner.clear();
    if (m_pending.active && now - m_pending.sentMs > 15000.0) {
        m_pending.active = false;
        SetBanner("No answer from the host about " + m_pending.name, 6.0);
    }
}

void StoreSync::SetBanner(const std::string& text, double seconds) {
    m_banner = text;
    m_bannerUntilMs = EngineBridge::NowMs() + seconds * 1000.0;
}

std::string StoreSync::Banner() const { return m_banner; }

UObject* StoreSync::StoreDefault() {
    EngineBridge& eb = EngineBridge::Get();
    if (m_cdo && !eb.IsPendingKill(m_cdo)) return m_cdo;
    m_cdo = eb.FindDefaultObject(eb.FindClass("SFXGUI_Store"));
    return m_cdo;
}

UObject* StoreSync::PlotTable() {
    EngineBridge& eb = EngineBridge::Get();
    if (!eb.WorldInfo() || !eb.IsA(eb.WorldInfo(), "BioWorldInfo")) return nullptr;
    Parms::ObjectReturn g{};
    if (!eb.Call(eb.WorldInfo(), "GetGlobalVariables", "BioWorldInfo", &g)) return nullptr;
    return static_cast<UObject*>(g.ReturnValue);
}

bool StoreSync::PlotBool(int id) {
    UObject* t = PlotTable();
    if (!t) return false;
    Parms::PlotGetBool g{ id, 0 };
    return EngineBridge::Get().Call(t, "GetBool", "BioGlobalVariableTable", &g) && g.ReturnValue != 0;
}

bool StoreSync::Conditional(int id) {
    EngineBridge& eb = EngineBridge::Get();
    if (!eb.WorldInfo() || !eb.IsA(eb.WorldInfo(), "BioWorldInfo")) return false;
    Parms::CheckConditional c{ id, 0, 0 };
    return eb.Call(eb.WorldInfo(), "CheckConditional", "BioWorldInfo", &c) && c.ReturnValue != 0;
}

APawn* StoreSync::ShepardHere() {
    EngineBridge& eb = EngineBridge::Get();
    APawn* p = eb.PlayerPawn();
    if (p && eb.IsA(p, "SFXPawn_Player")) return p;
    p = SquadManager::Get().OriginalShepard();
    return p && eb.IsA(p, "SFXPawn_Player") ? p : nullptr;
}

UObject* StoreSync::OpenStore() {
    EngineBridge& eb = EngineBridge::Get();
    UClass* cls = eb.FindClass("SFXGUI_Store");
    TArray<UObject*>* objs = eb.GObjects();
    for (int32_t i = 0; cls && objs && i < objs->Count; ++i) {
        UObject* o = objs->Data[i];
        if (!o || !eb.IsA(o, cls) || eb.IsPendingKill(o) || strncmp(eb.Name(o), "Default__", 9) == 0) continue;
        if (Field<uint32_t>(o, Store_Flags56C) & Store_bIsFinished) continue;
        return o;
    }
    return nullptr;
}

std::string StoreSync::ItemsOf(UObject* data, UObject* nested, uint8_t type) {
    std::string out;
    int n = 0;
    for (UObject* d : { nested, data }) {
        if (!d) continue;
        auto& items = Field<TArray<uint8_t>>(d, StoreData_StoreItemArray);
        for (int i = 0; items.Data && i < std::min(items.Count, 512); ++i) {
            const uint8_t* it = items.Data + static_cast<size_t>(i) * StoreItem_Stride;
            if (it[StoreItem_ItemType] != type) continue;
            ++n;
            if (out.size() < 400) {
                std::string nm = ItemName(it);
                const std::string cls = FStr(it + StoreItem_ItemClassName);
                out += (out.empty() ? "" : ", ") + (nm.empty() ? cls : nm + (cls.empty() ? "" : " [" + cls + "]"));
            }
        }
    }
    return n ? std::to_string(n) + ": " + out : std::string("none");
}

uint8_t* StoreSync::FindItem(UObject* data, UObject* nested, const std::string& itemClass, uint8_t type, const std::string& itemName) {
    const std::string want = Lower(itemClass), wantName = NameKey(itemName);
    // v0.18.53 (3 Nov session X4: "Model Citadel not found; this store's quest items here: none" from the store op's live stock,
    // where on 30 Oct the class defaults had it): also the stores' class defaults and their mall stores (MallStoreArray)
    EngineBridge& eb = EngineBridge::Get();
    std::vector<UObject*> stores;
    auto add = [&](UObject* d) {
        if (!d || !eb.IsLiveObject(d) || std::find(stores.begin(), stores.end(), d) != stores.end()) return;
        stores.push_back(d);
    };
    for (UObject* d : { nested, data }) add(d);
    for (UObject* d : { nested, data })
        if (d && eb.IsLiveObject(d)) add(eb.FindDefaultObject(eb.ClassOf(d)));
    for (size_t k = 0, n = stores.size(); k < n; ++k) {
        auto& mall = Field<TArray<UObject*>>(stores[k], StoreData_MallStoreArray);
        for (int m = 0; mall.Data && m < std::min(mall.Count, 32); ++m)
            if (mall.Data[m] && eb.IsA(mall.Data[m], "SFXGUIData_Store")) add(mall.Data[m]);
    }
    // v0.21.119 (003454): items of one name come in tiers (five "Medi-Gel Capacity <CUSTOM0>"); the screen shows the one
    // StockStore keeps, the one whose PlotUnlockID bool and PlotUnlockConditionalID hold. That one first, else the first match.
    uint8_t* first = nullptr;
    for (UObject* d : stores) {
        if (!d) continue;
        auto& items = Field<TArray<uint8_t>>(d, StoreData_StoreItemArray);
        for (int i = 0; items.Data && i < std::min(items.Count, 512); ++i) {
            uint8_t* it = items.Data + static_cast<size_t>(i) * StoreItem_Stride;
            if (it[StoreItem_ItemType] != type) continue;
            // v0.17.0 (P4.3): quest items have no class name; the display name tells them apart.
            if (!(!want.empty() ? Lower(FStr(it + StoreItem_ItemClassName)) == want : (!wantName.empty() && NameKey(ItemName(it)) == wantName)))
                continue;
            const int unlock = Field<int32_t>(it, StoreItem_PlotUnlockID), cond = Field<int32_t>(it, StoreItem_PlotUnlockConditionalID);
            if ((unlock == 0 || PlotBool(unlock)) && (cond == 0 || Conditional(cond))) return it;
            if (!first) first = it;
        }
    }
    return first;
}

UObject* StoreSync::ResolveStoreData(const std::string& path, std::string* how) {
    EngineBridge& eb = EngineBridge::Get();
    if (path.empty()) return nullptr;
    if (UObject* d = eb.FindObjectByPath(path, "SFXGUIData_Store")) { if (how) *how = "by path"; return d; }
    const size_t dot = path.rfind('.');
    if (dot == std::string::npos) return nullptr;
    // 1. Its op (the data object's outer): the stock it opened with, or the storefront class's default object.
    if (UObject* op = eb.FindObjectByPath(path.substr(0, dot), "SFXSeqAct_StoreGUI")) {
        // v0.21.117 (003443): only a stock with items. While the host's own player hasn't opened that store, the op's stock is
        // its archetype's empty Default__SFXSeqAct_StoreGUI.StoreStockData, and every purchase came back "sells no weapon items".
        if (UObject* stock = Field<UObject*>(op, StoreGUIAct_StockData))
            if (!eb.IsPendingKill(stock) && Field<TArray<uint8_t>>(stock, StoreData_StoreItemArray).Count > 0) { if (how) *how = "through its store op (open)"; return stock; }
        if (UObject* cls = Field<UObject*>(op, StoreGUIAct_StorefrontClass))
            if (UObject* cdo = eb.FindDefaultObject(static_cast<UClass*>(cls))) { if (how) *how = "through its store op (" + std::string(eb.Name(cls)) + " defaults)"; return cdo; }
    }
    // 2. The data object is named after its class: that class's default object.
    if (UClass* cls = eb.FindClass(path.substr(dot + 1).c_str()))
        if (UObject* cdo = eb.FindDefaultObject(cls)) { if (how) *how = "by its class name (defaults)"; return cdo; }
    return nullptr;
}

// SFXGUI_Store.GetCalculatedItemCost.
int StoreSync::CalculatedCost(UObject* data, UObject* nested, int base) {
    EngineBridge& eb = EngineBridge::Get();
    int cost = base;
    auto adjust = [&](UObject* d) {
        if (!d) return;
        const int id = Field<int32_t>(d, StoreData_DiscountUnlockID);
        if (id > 0 && PlotBool(id)) cost -= static_cast<int>(static_cast<float>(base) * Field<float>(d, StoreData_DiscountPercent));
        else if (id == -1) cost += static_cast<int>(static_cast<float>(base) * Field<float>(d, StoreData_MarkupPercent));
    };
    adjust(nested);
    adjust(data);
    if (UObject* cdo = StoreDefault()) {
        auto& disc = Field<TArray<uint8_t>>(cdo, Store_GlobalStoreDiscounts);
        for (int i = 0; disc.Data && i < std::min(disc.Count, 64); ++i) {
            const uint8_t* d = disc.Data + static_cast<size_t>(i) * GlobalStoreDiscount_Stride;
            int value = 0;
            if (eb.FindPlayerVariable(FStr(d), nullptr, &value) && value > 0)
                cost -= static_cast<int>(static_cast<float>(base) * Field<float>(d, GlobalStoreDiscount_Strength));
        }
    }
    return cost;
}

// The price SFXGUI_Store's list would show for this item, or -1 (with why) when the list wouldn't show it.
int StoreSync::Price(UObject* data, UObject* nested, const uint8_t* item, std::string& why) {
    EngineBridge& eb = EngineBridge::Get();
    const int unlock = Field<int32_t>(item, StoreItem_PlotUnlockID);
    const int unlockCond = Field<int32_t>(item, StoreItem_PlotUnlockConditionalID);
    if ((unlock != 0 && !PlotBool(unlock)) || (unlockCond != 0 && !Conditional(unlockCond))) { why = "not on sale in the host's game yet"; return -1; }
    const uint8_t type = item[StoreItem_ItemType];
    if (type != TYPE_WEAPONUPGRADE) return CalculatedCost(data, nested, Field<int32_t>(item, StoreItem_BaseCost));
    // Weapon upgrades: SFXGUI_Store's list code (level from the player variable, cost from WeaponUpgradeCosts).
    UObject* cdo = StoreDefault();
    if (!cdo) { why = "store settings not found"; return -1; }
    int level = 0;
    eb.FindPlayerVariable(FStr(item + StoreItem_ItemClassName), nullptr, &level);
    if (level <= 0) { why = "Shepard doesn't have that weapon"; return -1; }
    auto& conds = Field<TArray<int32_t>>(const_cast<uint8_t*>(item), StoreItem_ItemConditionals);
    const int cond0 = conds.Data && conds.Count > 0 ? conds.Data[0] : 0;
    int maxLevel = Field<int32_t>(cdo, Store_MaxWeaponLevel_Normal);
    int modifier = Field<int32_t>(cdo, Store_WeaponLevelIncrease_Normal);
    const int incNgp = Field<int32_t>(cdo, Store_WeaponLevelIncrease_NGP);
    const bool foundNgp = Conditional(cond0);
    if (foundNgp) modifier += incNgp;
    bool skip = true;
    if (level < maxLevel) skip = false;
    else if (Conditional(Field<int32_t>(cdo, Store_NewGamePlusID))) {
        maxLevel = Field<int32_t>(cdo, Store_MaxWeaponLevel_NGP);
        if ((!foundNgp && level + incNgp < maxLevel) || (cond0 == 0 && level < maxLevel) || (foundNgp && level < maxLevel)) skip = false;
    }
    if (skip) { why = "that weapon is at its highest level"; return -1; }
    modifier -= static_cast<int>(Field<float>(item, StoreItem_Value));
    auto& costs = Field<TArray<int32_t>>(cdo, Store_WeaponUpgradeCosts);
    if (!costs.Data || costs.Count <= 0) { why = "no upgrade costs"; return -1; }
    const int idx = std::max(0, std::min(level - modifier, costs.Count - 1));
    return CalculatedCost(data, nested, costs.Data[idx]);
}

// SFXGUI_Store.ConfirmationMessageBoxInputPressed for one item, with `customer` buying (the host's Shepard;
// on a client after the host said yes, its own Shepard without charging).
bool StoreSync::Apply(APawn* customer, UObject* data, UObject* nested, const std::string& itemClass, uint8_t type,
                      bool charge, int& price, std::string& why, const std::string& itemName) {
    EngineBridge& eb = EngineBridge::Get();
    price = 0;
    if (!customer) { why = "no Shepard here"; return false; }
    if (!Buyable(type) || ShepardOnly(type)) { why = std::string("a ") + TypeName(type) + " is Shepard's; the host buys it"; return false; }
    uint8_t* item = FindItem(data, nested, itemClass, type, itemName);
    if (!item) {
        // v0.18.0 (P4.2, "Model Citadel (quest item)" refused six times): what it does sell of that type, for the log.
        // v0.18.4 (WORKLIST_2026-10-20d S8, X17: Player 3 asked for fish at a shop without it): and in the refusal itself.
        const std::string sells = ItemsOf(data, nested, type);
        std::string names;                          // the item names only (no "[class]"), for the 64-character reason
        for (size_t i = 0; i < sells.size(); ++i) {
            if (sells.compare(i, 2, " [") == 0) { const size_t e = sells.find(']', i); if (e != std::string::npos) { i = e; continue; } }
            names += sells[i];
        }
        why = sells.empty() || sells == "none" ? std::string("this store sells no ") + TypeName(type) + " items"
                                               : "not sold here; it has " + names;
        if (why.size() > 63) why = why.substr(0, 60) + "...";
        if (charge) Log("StoreSync: " + (itemName.empty() ? itemClass : itemName) + " not found; this store's " + TypeName(type) + " items here: " + sells);
        return false;
    }
    price = Price(data, nested, item, why);
    if (price < 0) return false;
    UObject* inv = Field<UObject*>(customer, Pawn_InvManager);
    if (!inv || !eb.IsA(inv, "SFXInventoryManager")) { why = "no inventory"; return false; }
    int32_t& credits = Field<int32_t>(inv, InvManager_Credits);
    if (charge && credits < price) { why = "not enough credits (" + std::to_string(credits) + " of " + std::to_string(price) + ")"; return false; }

    // The item itself.
    std::vector<wchar_t> name(itemClass.begin(), itemClass.end());
    name.push_back(L'\0');
    if (type == TYPE_WEAPON || type == TYPE_WEAPONUPGRADE || type == TYPE_MOD) {
        const bool weapon = type != TYPE_MOD;
        UObject* base = eb.FindDefaultObject(eb.FindClass(weapon ? "SFXWeapon" : "SFXWeaponMod"));
        Parms::LoadClassByString l{ { name.data(), static_cast<int32_t>(name.size()), static_cast<int32_t>(name.size()) }, nullptr };
        if (!base || !eb.Call(base, weapon ? "LoadWeaponClass" : "LoadModClass", weapon ? "SFXWeapon" : "SFXWeaponMod", &l) || !l.ReturnValue) {
            why = "its class isn't loaded here";
            return false;
        }
        UObject* cdo = eb.FindDefaultObject(static_cast<UClass*>(l.ReturnValue));
        if (!cdo) { why = "its class has no default object"; return false; }
        bool upgraded = false;
        if (weapon) {
            Parms::WeaponUpgrade u{ customer, l.ReturnValue, 0u, 0u, type == TYPE_WEAPONUPGRADE ? 1u : 0u, 0u, 0u };
            upgraded = eb.Call(cdo, "Upgrade", "SFXWeapon", &u) && u.ReturnValue != 0;
        } else {
            Parms::ModUpgrade u{ customer, 0u, 0u };
            upgraded = eb.Call(cdo, "Upgrade", "SFXWeaponMod", &u) && u.ReturnValue != 0;
        }
        if (!upgraded) { why = "the game refused it (already at its highest level?)"; return false; }
    }
    // Then what every purchase does.
    if (charge) credits -= price;
    UObject* table = PlotTable();
    if (table) {
        auto& bools = Field<TArray<int32_t>>(item, StoreItem_PlotPurchaseID);
        for (int i = 0; bools.Data && i < std::min(bools.Count, 32); ++i) {
            Parms::PlotSetBool s{ bools.Data[i], 1u, 0u, 0u };
            eb.Call(table, "SetBool", "BioGlobalVariableTable", &s);
        }
        const int counter = Field<int32_t>(item, StoreItem_PlotPurchaseInt);
        if (counter != 0) {
            Parms::PlotGetInt g{ counter, 0 };
            eb.Call(table, "GetInt", "BioGlobalVariableTable", &g);
            Parms::PlotSetInt s{ counter, g.ReturnValue + 1, 0u };
            eb.Call(table, "SetInt", "BioGlobalVariableTable", &s);
        }
    }
    auto& pvs = Field<TArray<uint8_t>>(item, StoreItem_PVsToIncrement);
    for (int i = 0; pvs.Data && i < std::min(pvs.Count, 16); ++i) {
        const std::string pv = FStr(pvs.Data + static_cast<size_t>(i) * sizeof(FStringRaw));
        FNameRaw key{};
        int value = 0;
        if (eb.FindPlayerVariable(pv, &key, &value)) {
            Parms::SetPlayerVariable s{ key, value + 1 };
            eb.Call(eb.SfxEngine(), "SetPlayerVariable", "SFXEngine", &s);
        } else if (eb.FindName(pv.c_str(), key)) {
            // v0.21.120 (003462: Store_Medigel_Upgrades): not in the save yet but a known name; SetPlayerVariable adds it,
            // as ConfirmationMessageBoxInputPressed's Name(PV) does
            Parms::SetPlayerVariable s{ key, 1 };
            eb.Call(eb.SfxEngine(), "SetPlayerVariable", "SFXEngine", &s);
            Log("StoreSync: player variable " + pv + " added (1)");
        } else {
            Log("StoreSync: player variable " + pv + " doesn't exist yet; not counted (the host's own next purchase of it will)");
        }
    }
    return true;
}

bool StoreSync::OnStoreBuy(UObject* store, int index) {
    NetManager& net = NetManager::Get();
    if (!net.IsClient() || !net.IsHandshaken()) return true;
    EngineBridge& eb = EngineBridge::Get();
    auto& items = Field<TArray<uint8_t>>(store, Store_StoreItems);
    if (!items.Data || index < 0 || index >= items.Count) return true;
    const uint8_t* item = items.Data + static_cast<size_t>(index) * StoreItem_Stride;
    const uint8_t type = item[StoreItem_ItemType];
    if (!Buyable(type)) return true;                                     // categories, back, summary: the screen's own
    std::string name = ItemName(item);
    while (!name.empty() && name.back() == ' ') name.pop_back();   // v0.21.120 (003462): an empty <CUSTOM0> left a space
    if (name.empty()) name = FStr(item + StoreItem_ItemClassName);
    if (ShepardOnly(type)) {
        SetBanner(name + ": a " + TypeName(type) + " changes Shepard, so only the host can buy it", 6.0);
        Log("StoreSync: " + name + " is Shepard's (" + TypeName(type) + "); not bought from a client");
        return false;
    }
    if (m_pending.active) { SetBanner("Still waiting for the host about " + m_pending.name, 4.0); return false; }
    const double now = EngineBridge::NowMs();
    if (name == m_refusedName && now - m_refusedMs < 5000.0) {   // v0.18.0 (P4.2): one request, not one per click
        SetBanner("The host didn't buy " + name + ": " + m_refusedWhy, 5.0);
        return false;
    }
    const int shown = Field<int32_t>(item, StoreItem_ShownCost);
    if (m_armStore != store || m_armIndex != index || now - m_armMs > kArmMs) {
        m_armStore = store;
        m_armIndex = index;
        m_armMs = now;
        SetBanner("Press Buy again to buy " + name + " for " + std::to_string(shown) + " credits (the host's game buys it for the squad)", kArmMs / 1000.0);
        return false;
    }
    m_armStore = nullptr;
    UObject* data = Field<UObject*>(store, Store_StoreGUIData);
    UObject* nested = Field<UObject*>(store, Store_NestedStoreGUIData);
    PurchaseRequestPacket p{};
    p.itemType = type;
    CopyToField(p.store, data ? eb.FullPath(data, 12) : std::string());
    CopyToField(p.nestedStore, nested ? eb.FullPath(nested, 12) : std::string());
    CopyToField(p.item, FStr(item + StoreItem_ItemClassName));
    CopyToField(p.itemName, name);                                       // v0.17.0: quest items have no class name
    net.SendToHost(CH_WORLD, p, true);
    m_pending = Pending{ true, SafeString(p.store), SafeString(p.nestedStore), SafeString(p.item), name, type, now };
    if (m_pending.item.empty()) m_pending.item = name;
    SetBanner("Buying " + name + " through the host...", 15.0);
    Log("StoreSync: asked the host to buy " + name + " (" + m_pending.item + ", " + TypeName(type) + ", shown " + std::to_string(shown) +
        " credits) from " + m_pending.store + (m_pending.nested.empty() ? "" : " / " + m_pending.nested));
    return false;
}

void StoreSync::HandleRequest(uint8_t slot, const PurchaseRequestPacket& in) {
    if (slot == 0 || slot >= kMaxPlayers) return;
    EngineBridge& eb = EngineBridge::Get();
    const std::string who = SquadManager::Get().PlayerName(slot);
    const std::string itemClass = SafeString(in.item), itemName = SafeString(in.itemName);
    const std::string item = itemClass.empty() ? itemName : itemClass;   // v0.17.0: the log named nothing for quest items
    const std::string storePath = SafeString(in.store), nestedPath = SafeString(in.nestedStore);
    PurchaseResultPacket r{};
    r.itemType = in.itemType;
    CopyToField(r.item, item);
    std::string why;
    int price = 0;
    bool ok = false;
    APawn* shep = eb.PlayerPawn();
    if (!GameState::Get().Settings().clientPurchases.load()) why = "the host turned client purchases off";
    else if (!shep || !eb.IsA(shep, "SFXPawn_Player")) why = "the host's Shepard isn't here";
    else {
        std::string how, howNested;
        UObject* data = ResolveStoreData(storePath, &how);
        UObject* nested = nestedPath.empty() ? nullptr : ResolveStoreData(nestedPath, &howNested);
        if (!data) why = "that store isn't loaded in the host's game (be in the same area)";
        else if (!nestedPath.empty() && !nested) why = "that store section isn't loaded in the host's game";
        else {
            if (how != "by path") Log("StoreSync: found " + who + "'s store " + storePath + " " + how);
            ok = Apply(shep, data, nested, itemClass, in.itemType, true, price, why, itemName);
        }
    }
    if (UObject* inv = shep ? Field<UObject*>(shep, Pawn_InvManager) : nullptr)
        if (eb.IsA(inv, "SFXInventoryManager")) r.creditsAfter = Field<int32_t>(inv, InvManager_Credits);
    r.ok = ok ? 1 : 0;
    r.price = price;
    CopyToField(r.reason, why);
    NetManager::Get().SendToSlot(slot, CH_WORLD, r, true);
    Log("StoreSync: " + who + " buys " + item + " (" + TypeName(in.itemType) + ") from " + storePath + ": " +
        (ok ? "bought for " + std::to_string(price) + " credits, " + std::to_string(r.creditsAfter) + " left" : "refused (" + why + ")"));
    // v0.21.118 (003448): the item's shown name ("M-11 Wraith I"), its class name only when the client sent none
    std::string shown = !itemName.empty() ? itemName : item.substr(item.rfind('.') == std::string::npos ? 0 : item.rfind('.') + 1);
    while (!shown.empty() && shown.back() == ' ') shown.pop_back();   // v0.21.120: from a .119 client too
    if (ok) GameState::Get().SetStatus(who + " bought " + shown +
                                       " for the squad (" + std::to_string(price) + " credits).");
}

void StoreSync::HandleResult(const PurchaseResultPacket& in) {
    EngineBridge& eb = EngineBridge::Get();
    const std::string item = SafeString(in.item);
    const std::string name = m_pending.active && Lower(m_pending.item) == Lower(item) ? m_pending.name : item;
    const Pending pend = m_pending;
    m_pending = Pending{};
    if (!in.ok) {
        SetBanner("The host didn't buy " + name + ": " + SafeString(in.reason), 8.0);
        Log("StoreSync: the host refused " + name + (name != item ? " (" + item + ")" : std::string()) + ": " + SafeString(in.reason));
        m_refusedName = name;
        m_refusedWhy = SafeString(in.reason);
        m_refusedMs = EngineBridge::NowMs();
        return;
    }
    // The squad's credits are the host's; then the same purchase here without charging, so our store and
    // weapon lists match until the next host save arrives.
    APawn* shep = ShepardHere();
    if (UObject* inv = shep ? Field<UObject*>(shep, Pawn_InvManager) : nullptr)
        if (eb.IsA(inv, "SFXInventoryManager") && in.creditsAfter >= 0) Field<int32_t>(inv, InvManager_Credits) = in.creditsAfter;
    std::string why = "no pending purchase";
    int price = 0;
    bool local = false;
    if (pend.active) {
        UObject* data = ResolveStoreData(pend.store, nullptr);
        UObject* nested = pend.nested.empty() ? nullptr : ResolveStoreData(pend.nested, nullptr);
        const bool byName = Lower(item) == Lower(pend.name);   // a quest item: the host answered with its display name
        local = data && Apply(shep, data, nested, byName ? std::string() : item, in.itemType, false, price, why, pend.name);
        if (!data) why = "store not loaded here";
    }
    if (UObject* store = OpenStore()) eb.Call(store, "RefreshStoreGUI", "SFXGUI_Store", nullptr);
    SetBanner("Bought " + name + " for " + std::to_string(in.price) + " credits (squad credits: " + std::to_string(in.creditsAfter) + ")", 8.0);
    // v0.21.123 (003497: "the host bought SFXGameContent.SFXWeapon_AssaultRifle_Vindicator"): the shown name, the class after it
    Log("StoreSync: the host bought " + name + (name != item ? " (" + item + ")" : std::string()) + " for " + std::to_string(in.price) + " credits; squad credits " +
        std::to_string(in.creditsAfter) + (local ? "; applied here too" : "; not applied here (" + why + ")"));
}

// v0.21.116 (003427-003436: the relay's clicks reach the PC store's Purchase button but never make Flash call ExBuy).
// Probe `storebuy`: the open store screen's items with their index; `storebuy <index>`: one press of Buy on that item,
// what Flash's ExBuy(index) does: on a client in a session our hook's own path (the first press arms, a second within
// kArmMs asks the host); anywhere else, or for what the hook leaves to the game, the game's own ExBuy (its confirm box).
// Probes run inside our tick, where the ProcessEvent hook passes ExBuy through, so OnStoreBuy is called directly here.
void StoreSync::ProbeBuy(const std::string& args) {
    EngineBridge& eb = EngineBridge::Get();
    UObject* store = OpenStore();
    if (!store) { Log("StoreSync: storebuy: no store screen is open"); return; }
    auto& items = Field<TArray<uint8_t>>(store, Store_StoreItems);
    if (args.empty()) {
        Log("StoreSync: storebuy: " + eb.NameWithNumber(store) + " shows " + std::to_string(items.Count) + " items");
        for (int i = 0; items.Data && i < std::min(items.Count, 120); ++i) {
            const uint8_t* it = items.Data + static_cast<size_t>(i) * StoreItem_Stride;
            std::string name = ItemName(it);
            if (name.empty()) name = FStr(it + StoreItem_ItemClassName);
            Log("StoreSync:   [" + std::to_string(i) + "] " + TypeName(it[StoreItem_ItemType]) + " " + name + ", shown " +
                std::to_string(Field<int32_t>(it, StoreItem_ShownCost)) + " credits");
        }
        return;
    }
    char* end = nullptr;
    const long index = strtol(args.c_str(), &end, 10);
    if (end == args.c_str() || index < 0 || !items.Data || index >= items.Count) {
        Log("StoreSync: storebuy: no item " + args + " (the screen shows " + std::to_string(items.Count) + ")");
        return;
    }
    Log("StoreSync: storebuy: Buy on item " + std::to_string(index) + " of " + eb.NameWithNumber(store));
    if (!OnStoreBuy(store, static_cast<int>(index))) return;            // the client's path took it (banner + log)
    int32_t parms[2] = { static_cast<int32_t>(index), 0 };
    if (!eb.Call(store, "ExBuy", "SFXGUI_Store", parms)) Log("StoreSync: storebuy: ExBuy could not be called");
    else Log("StoreSync: storebuy: the game's own ExBuy ran (its confirm box, if the item is for sale)");
}

// Probe `storeinfo [path]`: every store data object loaded here, or one store's items with the host's price.
void StoreSync::ProbeStores(const std::string& args) {
    EngineBridge& eb = EngineBridge::Get();
    if (UObject* open = OpenStore()) {
        UObject* d = Field<UObject*>(open, Store_StoreGUIData);
        UObject* n = Field<UObject*>(open, Store_NestedStoreGUIData);
        Log("StoreSync: open store " + eb.NameWithNumber(open) + ": data " + (d ? eb.FullPath(d, 12) : "none") +
            (n ? ", nested " + eb.FullPath(n, 12) : std::string()));
    }
    if (args.empty()) {
        UClass* cls = eb.FindClass("SFXGUIData_Store");
        TArray<UObject*>* objs = eb.GObjects();
        int n = 0;
        for (int32_t i = 0; cls && objs && i < objs->Count && n < 60; ++i) {
            UObject* o = objs->Data[i];
            if (!o || !eb.IsA(o, cls) || eb.IsPendingKill(o) || strncmp(eb.Name(o), "Default__", 9) == 0) continue;
            ++n;
            Log("StoreSync: store data " + eb.FullPath(o, 12) + " (" + std::to_string(Field<TArray<uint8_t>>(o, StoreData_StoreItemArray).Count) + " items)");
        }
        Log("StoreSync: " + std::to_string(n) + " store data objects loaded; `storeinfo <path>` lists one store's items");
        return;
    }
    UObject* data = eb.FindObjectByPath(args, "SFXGUIData_Store");
    if (!data) { Log("StoreSync: no store data " + args); return; }
    APawn* shep = ShepardHere();
    int credits = -1;
    if (UObject* inv = shep ? Field<UObject*>(shep, Pawn_InvManager) : nullptr)
        if (eb.IsA(inv, "SFXInventoryManager")) credits = Field<int32_t>(inv, InvManager_Credits);
    auto& items = Field<TArray<uint8_t>>(data, StoreData_StoreItemArray);
    Log("StoreSync: " + eb.FullPath(data, 12) + ": " + std::to_string(items.Count) + " items; credits " + std::to_string(credits));
    for (int i = 0; items.Data && i < std::min(items.Count, 120); ++i) {
        const uint8_t* it = items.Data + static_cast<size_t>(i) * StoreItem_Stride;
        std::string why;
        const int price = Price(data, nullptr, it, why);
        Log("StoreSync:   type " + std::to_string(it[StoreItem_ItemType]) + " (" + TypeName(it[StoreItem_ItemType]) + ") " +
            FStr(it + StoreItem_ItemClassName) + ": base " + std::to_string(Field<int32_t>(it, StoreItem_BaseCost)) +
            (price >= 0 ? ", price " + std::to_string(price) : ", " + why));
    }
}

} // namespace ME3Coop
