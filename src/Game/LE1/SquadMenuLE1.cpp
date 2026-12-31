// v0.20.49 (user decision 5 Nov ~10:20: each game its own squad menu): ME1's Gear and Mods for the co-op squad menu
// (PortGame::SquadMenuSupport; PortRanks carries the requests through the host, PortUI draws the tabs).
//
// ME1 keeps every party item in one BioInventory (m_aItem); a squadmate's equipment is its BioEquipment: weapons in the four
// quick slots (by ranged type: 0 pistol, 1 shotgun, 2 assault rifle, 3 sniper rifle) as ABioWeapon actors holding their item,
// armour, omni-tool and bio-amp in m_aEquipped. Upgrades and ammo are BioItemXMods in an item's m_slotSpecs (one spec per slot
// type, its m_xMods holds the slots). The game's inventory screen equips through BioPawnItemInterface.Equip / SetQuickSlot
// (inventory indices) and installs with BioItemXModdable.InstallXMod / UninstallXMod (SFXGame script in the ME1 dump; the
// natives themselves have no script).
//
// Items have no class of their own: they are named "<key>|<shown name>", key = i<ID>.m<manufacturer>.l<level>. Inventories are
// filled at random per game, so a client's copy may lack the host's item: setGear/setMod there apply what they find and log.
//
// Gear groups (the shared 6): 0 assault rifle, 1 shotgun, 2 sniper rifle, 3 armour, 4 pistol, 5 bio-amp / omni-tool.

#include <algorithm>
#include <cstdio>
#include <cstdlib>
#include <map>
#include <unordered_map>
#include <string>
#include <vector>

#include "Core/Log.hpp"
#include "Network/NetManager.hpp"
#include "Util/Validation.hpp"
#include "PortSquad.hpp"
#include "PortBorrow.hpp"
#include <cstring>
#include "EngineBridge.hpp"
#include "PortGame.hpp"
#include "SdkLayout.hpp"

namespace ME3Coop { void StanceTraceTick(); }   // v0.21.195 (StanceTraceLE1.cpp)

namespace ME3Coop {
namespace PortGame {

using namespace Sdk;

namespace {

constexpr int kGearPerGroup = 6;    // 6 groups x 6 < LoadoutStatePacket's 40 options
constexpr int kModsPerSlot = 10;

const char* const kGroupNamesLE1[6] = { "Assault rifle", "Shotgun", "Sniper rifle", "Armour", "Pistol", "Bio-amp / omni-tool" };

int RangedTypeOfGroup(uint8_t g) { return g == 0 ? 2 : g == 1 ? 1 : g == 2 ? 3 : g == 4 ? 0 : -1; }
int GroupOfRangedType(int t) { return t == 2 ? 0 : t == 1 ? 1 : t == 3 ? 2 : t == 0 ? 4 : -1; }

UObject* Behavior(APawn* pawn) {
    EngineBridge& eb = EngineBridge::Get();
    if (!pawn || !eb.IsLiveObject(pawn) || eb.IsPendingKill(pawn) || !eb.IsA(pawn, "BioPawn")) return nullptr;
    UObject* beh = Field<UObject*>(pawn, BioPawn_Behavior);
    return beh && eb.IsA(beh, "BioPawnBehavior") ? beh : nullptr;
}

UObject* Inventory(APawn* pawn) {
    EngineBridge& eb = EngineBridge::Get();
    UObject* beh = Behavior(pawn);
    if (!beh) return nullptr;
    Parms::ObjectReturn get{ nullptr };
    eb.Call(beh, "GetInventory", "BioPawnBehavior", &get);
    UObject* inv = static_cast<UObject*>(get.ReturnValue);
    return inv && eb.IsA(inv, "BioInventory") ? inv : nullptr;
}

TArray<UObject*>& Items(UObject* inv) { return Field<TArray<UObject*>>(inv, Inventory_Items); }

std::string StrRef(int32_t id) {
    EngineBridge& eb = EngineBridge::Get();
    UObject* wi = eb.WorldInfo();
    UObject* game = wi ? Field<UObject*>(wi, WorldInfo_Game) : nullptr;
    Parms::GetSimpleString p{ id, 0, { nullptr, 0, 0 } };
    if (id > 0 && game && eb.IsA(game, "BioSPGame") && eb.Call(game, "GetSimpleString", "BioSPGame", &p)) return EngineBridge::FStringToUtf8(p.ReturnValue);
    return std::string();
}

std::string ItemKey(UObject* item) {
    char b[48];
    snprintf(b, sizeof b, "i%d.m%d.l%u", Field<int32_t>(item, Item_ID), Field<int32_t>(item, ItemSoph_Manufacturer), Field<uint8_t>(item, ItemSoph_Level));
    return b;
}

// the engine allocates each GenerateName string (never freed here), so one call per key and class
std::string ItemName(UObject* item) {
    EngineBridge& eb = EngineBridge::Get();
    static std::map<std::string, std::string> s_names;
    const std::string cacheKey = ItemKey(item) + eb.Name(eb.ClassOf(item));
    auto c = s_names.find(cacheKey);
    if (c != s_names.end()) return c->second;
    Parms::GenerateName n{ { nullptr, 0, 0 } };
    std::string name;
    if (eb.Call(item, "GenerateName", "BioItem", &n)) name = EngineBridge::FStringToUtf8(n.sName);
    // v0.21.93 (me1-qa 001693: the game's own Equipment screen calls Garrus's i52.m327.l1 'Reaper II / Elkoss Combine', our
    // GenerateName gave 'Avenger I'): both names are logged (first 40 keys) to see which source the game's screen follows
    std::string attrName;
    if (UObject* attr = Field<UObject*>(item, Item_Attributes); attr && eb.IsLiveObject(attr)) attrName = StrRef(Field<int32_t>(attr, ItemAttr_Name));
    static int s_nameLogs = 0;
    if (s_nameLogs < 40 && ++s_nameLogs)
        Log("SquadMenuLE1: item " + ItemKey(item) + " (" + eb.Name(eb.ClassOf(item)) + ", " + eb.NameWithNumber(item) + "): GenerateName '" + name +
            "', attributes name '" + attrName + "'");
    if (name.empty()) name = attrName;
    if (name.empty()) name = eb.NameWithNumber(item);
    if (s_names.size() < 4000) s_names[cacheKey] = name;
    return name;
}

// "<key>|<shown>", at most 63 characters (LoadoutOptionWire)
std::string Label(UObject* item) {
    std::string s = ItemKey(item) + "|" + ItemName(item);
    if (s.size() > 63) s.resize(63);
    return s;
}
std::string KeyOf(const std::string& label) { return label.substr(0, label.find('|')); }
std::string ShownOf(const std::string& label) { const size_t b = label.find('|'); return b == std::string::npos ? label : label.substr(b + 1); }

// -1: no gear group (grenade, xmod, plot item)
int GroupOfItem(UObject* item) {
    EngineBridge& eb = EngineBridge::Get();
    if (!eb.IsA(item, "BioItemEquippable")) return -1;
    if (eb.IsA(item, "BioItemWeaponRanged")) return GroupOfRangedType(Field<uint8_t>(item, ItemWeaponRanged_Type));
    switch (Field<uint8_t>(item, ItemEquip_Type)) {
        case 1: return 3;           // armour
        case 2: case 4: return 5;   // omni-tool, bio-amp
        default: return -1;
    }
}

uint32_t EquipFlags(APawn* pawn) {
    EngineBridge& eb = EngineBridge::Get();
    UObject* beh = Behavior(pawn);
    UObject* attr = beh ? Field<UObject*>(beh, PawnBehavior_PawnAttributes) : nullptr;
    return attr && eb.IsA(attr, "BioAttributesPawn") ? Field<uint32_t>(attr, AttrPawn_EquipFlags) : 0;
}

int PawnRace(APawn* pawn) {
    EngineBridge& eb = EngineBridge::Get();
    UObject* beh = Behavior(pawn);
    UObject* type = beh ? Field<UObject*>(beh, BioActorBehavior_ActorType) : nullptr;
    if (!type || !eb.IsA(type, "BioPawnType")) return -1;
    UObject* appr = Field<UObject*>(type, PawnType_Appearance);
    return appr && eb.IsLiveObject(appr) ? Field<uint8_t>(appr, ApprCharacter_ItemRaceType) : -1;
}

// the game's own tests for its equipment screen (BioInventoryGuiInterface.HasEquipSlot, BuildEquippableItemList)
bool CanUse(APawn* pawn, UObject* item, uint32_t flags, int race) {
    EngineBridge& eb = EngineBridge::Get();
    UObject* attr = Field<UObject*>(item, Item_Attributes);
    const int itemRace = attr && eb.IsLiveObject(attr) ? Field<uint8_t>(attr, ItemAttr_RaceType) : 0;
    if (itemRace != 0 && race >= 0 && itemRace != race) return false;
    if (eb.IsA(item, "BioItemWeaponRanged")) {
        static const uint32_t kBits[4] = { Equip_Pistol, Equip_Shotgun, Equip_Assault, Equip_Sniper };
        const uint8_t t = Field<uint8_t>(item, ItemWeaponRanged_Type);
        return t < 4 && (flags & kBits[t]);
    }
    switch (Field<uint8_t>(item, ItemEquip_Type)) {
        case 1: {
            const uint8_t a = eb.IsA(item, "BioItemArmor") ? Field<uint8_t>(item, ItemArmor_Type) : 0;
            return (a == 2 && (flags & (Equip_ArmorLight | Equip_ArmorMedium | Equip_ArmorHeavy))) ||
                   (a == 3 && (flags & (Equip_ArmorMedium | Equip_ArmorHeavy))) || (a == 4 && (flags & Equip_ArmorHeavy));
        }
        case 2: return (flags & Equip_OmniTool) != 0;
        case 4: return (flags & Equip_BioAmp) != 0;
        default: return false;
    }
    (void)pawn;
}

UObject* Equipment(APawn* pawn) {
    UObject* beh = Behavior(pawn);
    UObject* e = beh ? Field<UObject*>(beh, PawnBehavior_Equipment) : nullptr;
    return e && EngineBridge::Get().IsA(e, "BioEquipment") ? e : nullptr;
}

// what is in a group now (group 5 can hold two: the bio-amp and the omni-tool)
void EquippedIn(APawn* pawn, uint8_t group, std::vector<UObject*>& out) {
    out.clear();
    EngineBridge& eb = EngineBridge::Get();
    UObject* e = Equipment(pawn);
    if (!e) return;
    const int rt = RangedTypeOfGroup(group);
    if (rt >= 0) {
        UObject* w = Field<UObject*>(e, Equipment_QuickSlots + 8 * rt);
        UObject* item = w && eb.IsLiveObject(w) ? Field<UObject*>(w, BioWeapon_Item) : nullptr;
        if (!item || !eb.IsLiveObject(item)) return;
        // v0.21.92 (me1-qa 001687: Garrus's Sniper rifle column showed 'Avenger I (equipped)', an assault rifle in quick slot 3): a
        // column shows only a weapon of its own type; a mismatch is logged once per pawn and item, to find where it came from
        if (GroupOfItem(item) != group) {
            static std::unordered_map<UObject*, UObject*> s_logged;
            if (s_logged.size() > 64) s_logged.clear();
            if (s_logged[pawn] != item) {
                s_logged[pawn] = item;
                Log("SquadMenuLE1: " + eb.NameWithNumber(pawn) + "'s quick slot " + std::to_string(rt) + " holds " + ShownOf(Label(item)) +
                    " (gear group " + std::to_string(GroupOfItem(item)) + "), not a weapon of its own group " + std::to_string(group) + ": not shown there");
            }
            return;
        }
        out.push_back(item);
        return;
    }
    auto slot = [&](int i) { UObject* it = Field<UObject*>(e, Equipment_Equipped + 8 * i); if (it && eb.IsLiveObject(it)) out.push_back(it); };
    if (group == 3) slot(1);
    else if (group == 5) { slot(4); slot(3); }
}

// v0.20.51 (the 5 Nov people session: two client crashes at MassEffect1.exe+0xbd82a5 after K-window weapon and mod changes on
// Tali, whose held gun no longer matched her equipment): after a weapon change the pawn takes its current quick slot again,
// as the game's own load code does (BioPawnBehaviorSaveObject: ChangeToQuickSlot(current), then ActivateCurrentQuickSlot if
// it was out), so the weapon in hand is the slot's weapon actor, not the one ReattachAllWeapons replaced.
void RefreshHeldWeapon(APawn* pawn, const char* why) {
    EngineBridge& eb = EngineBridge::Get();
    UObject* beh = Behavior(pawn);
    UObject* e = Equipment(pawn);
    UObject* ii = beh ? Field<UObject*>(beh, PawnBehavior_ItemInterface) : nullptr;
    if (!e || !ii || !eb.IsA(ii, "BioPawnItemInterface")) return;
    const uint8_t cur = Field<uint8_t>(e, Equipment_QuickSlotCurrent);
    const bool active = (Field<uint32_t>(e, Equipment_Flags) & Equipment_bQuickSlotActive) != 0;
    if (cur >= 4 || !Field<UObject*>(e, Equipment_QuickSlots + 8 * cur)) {
        Log("PortGame (ME1): " + eb.NameWithNumber(pawn) + " after " + why + ": quick slot " + std::to_string(cur) + " is empty; nothing to take in hand");
        return;
    }
    Parms::ChangeQuickSlot c{ cur };
    const bool changed = eb.Call(ii, "ChangeToQuickSlot", "BioPawnItemInterface", &c);
    bool activated = false;
    if (active) activated = eb.Call(ii, "ActivateCurrentQuickSlot", "BioPawnItemInterface", nullptr);
    Log("PortGame (ME1): " + eb.NameWithNumber(pawn) + " after " + why + ": takes quick slot " + std::to_string(cur) + " again (" +
        (changed ? "ChangeToQuickSlot ok" : "ChangeToQuickSlot FAILED") + (active ? (activated ? ", drawn again" : ", ActivateCurrentQuickSlot FAILED") : ", holstered") + ")");
}

int FindInInventory(UObject* inv, const std::string& key, bool xmod, int xmodType) {
    EngineBridge& eb = EngineBridge::Get();
    TArray<UObject*>& items = Items(inv);
    for (int i = 0; items.Data && i < items.Count && i < 2000; ++i) {
        UObject* it = items.Data[i];
        if (!it || !eb.IsLiveObject(it)) continue;
        if (xmod != eb.IsA(it, "BioItemXMod")) continue;
        if (xmod && xmodType >= 0 && Field<int32_t>(it, ItemXMod_Type) != xmodType) continue;
        if (ItemKey(it) == key) return i;
    }
    return -1;
}

// Gear (host): the groups this squadmate may use, what it has in each and the inventory's items it could take (the highest
// levels first, one per key, kGearPerGroup a group)
bool GearStateLE1(APawn* pawn, uint8_t& mask, std::string current[6], std::vector<std::pair<uint8_t, std::string>>& options) {
    EngineBridge& eb = EngineBridge::Get();
    UObject* inv = Inventory(pawn);
    if (!inv || !Equipment(pawn)) return false;
    const uint32_t f = EquipFlags(pawn);
    const int race = PawnRace(pawn);
    mask = 0;
    if (f & Equip_Assault) mask |= 1u << 0;
    if (f & Equip_Shotgun) mask |= 1u << 1;
    if (f & Equip_Sniper) mask |= 1u << 2;
    if (f & (Equip_ArmorLight | Equip_ArmorMedium | Equip_ArmorHeavy)) mask |= 1u << 3;
    if (f & Equip_Pistol) mask |= 1u << 4;
    if (f & (Equip_BioAmp | Equip_OmniTool)) mask |= 1u << 5;
    std::vector<UObject*> eq;
    for (uint8_t g = 0; g < 6; ++g) {
        EquippedIn(pawn, g, eq);
        std::string c;
        for (UObject* it : eq) c += (c.empty() ? Label(it) : " + " + ShownOf(Label(it)));
        if (c.size() > 63) c.resize(63);
        current[g] = c;
    }
    struct Opt { int level; std::string label; };
    std::map<int, std::vector<Opt>> byGroup;
    std::map<int, std::vector<std::string>> keys;
    TArray<UObject*>& items = Items(inv);
    for (int i = 0; items.Data && i < items.Count && i < 2000; ++i) {
        UObject* it = items.Data[i];
        if (!it || !eb.IsLiveObject(it)) continue;
        const int g = GroupOfItem(it);
        if (g < 0 || !(mask & (1u << g)) || !CanUse(pawn, it, f, race)) continue;
        const std::string k = ItemKey(it);
        std::vector<std::string>& seen = keys[g];
        if (std::find(seen.begin(), seen.end(), k) != seen.end()) continue;
        seen.push_back(k);
        byGroup[g].push_back({ Field<uint8_t>(it, ItemSoph_Level), Label(it) });
    }
    int cut = 0;
    for (auto& kv : byGroup) {
        std::stable_sort(kv.second.begin(), kv.second.end(), [](const Opt& a, const Opt& b) { return a.level > b.level; });
        for (size_t i = 0; i < kv.second.size(); ++i) {
            if (static_cast<int>(i) >= kGearPerGroup) { ++cut; continue; }
            options.push_back({ static_cast<uint8_t>(kv.first), kv.second[i].label });
        }
    }
    static int s_logs = 0;
    if (s_logs < 20) {
        ++s_logs;
        char b[200];
        snprintf(b, sizeof b, ": groups 0x%02x, %d items in the inventory, %zu offered%s", mask, items.Count, options.size(),
                 cut ? (" (" + std::to_string(cut) + " lower-level ones left out: " + std::to_string(kGearPerGroup) + " a group)").c_str() : "");
        Log("PortGame (ME1): gear of " + eb.NameWithNumber(pawn) + b);
    }
    return true;
}

// Gear (host; a client's copy after an OK): equip the inventory's item with that key, as the inventory screen does
std::string SetGearLE1(APawn* pawn, uint8_t group, const std::string& label) {
    EngineBridge& eb = EngineBridge::Get();
    UObject* beh = Behavior(pawn);
    UObject* inv = Inventory(pawn);
    UObject* e = Equipment(pawn);
    UObject* ii = beh ? Field<UObject*>(beh, PawnBehavior_ItemInterface) : nullptr;
    if (!inv || !e || !ii || !eb.IsA(ii, "BioPawnItemInterface")) return "no inventory or equipment here";
    if (group >= 6) return "no such group";
    const std::string key = KeyOf(label);
    std::vector<UObject*> eq;
    EquippedIn(pawn, group, eq);
    for (UObject* it : eq) if (ItemKey(it) == key) return "";   // it has it already
    int idx = -1;
    TArray<UObject*>& items = Items(inv);
    const uint32_t f = EquipFlags(pawn);
    const int race = PawnRace(pawn);
    for (int i = 0; items.Data && i < items.Count && i < 2000; ++i) {
        UObject* it = items.Data[i];
        if (it && eb.IsLiveObject(it) && GroupOfItem(it) == group && ItemKey(it) == key) {
            if (!CanUse(pawn, it, f, race)) return "it can't use " + ShownOf(label);
            idx = i;
            break;
        }
    }
    if (idx < 0) return "the squad's inventory here has no " + ShownOf(label);
    UObject* item = items.Data[idx];
    int ret = 0;
    bool called = false;
    if (eb.IsA(item, "BioItemWeaponRanged")) {
        Parms::ItemQuickSlot q{ Field<uint8_t>(item, ItemWeaponRanged_Type), {}, idx, 0 };
        called = eb.Call(ii, "SetQuickSlot", "BioPawnItemInterface", &q);
        ret = q.ReturnValue;
    } else {
        Parms::ItemEquip q{ idx, 0 };
        called = eb.Call(ii, "Equip", "BioPawnItemInterface", &q);
        ret = q.ReturnValue;
    }
    Parms::ReattachWeapons r{ pawn, 0 };
    eb.Call(e, "ReattachAllWeapons", "BioEquipment", &r);
    if (eb.IsA(item, "BioItemWeaponRanged")) RefreshHeldWeapon(pawn, "a weapon change");
    EquippedIn(pawn, group, eq);
    bool now = false;
    for (UObject* it : eq) now = now || ItemKey(it) == key;
    Log("PortGame (ME1): gear of " + eb.NameWithNumber(pawn) + ": group " + std::to_string(group) + " <- " + label + " (inventory " +
        std::to_string(idx) + "; " + (called ? "returned " + std::to_string(ret) : std::string("call FAILED")) + "; " +
        (now ? "equipped" : "NOT equipped") + ", the inventory holds " + std::to_string(Items(inv).Count) + ")");
    return now ? "" : "the game didn't equip " + ShownOf(label);
}

const char* SlotLabel(int type) { return type == 0 || type == 6 ? "Ammo" : type == 2 ? "Emitter" : "Upgrade"; }

// the (spec, index in it) of an item's flat slot n
bool SlotAt(UObject* item, int n, int& type, int& index, UObject*& installed) {
    EngineBridge& eb = EngineBridge::Get();
    if (!eb.IsA(item, "BioItemXModdable")) return false;
    TArray<uint8_t>& specs = Field<TArray<uint8_t>>(item, ItemXModdable_SlotSpecs);
    int flat = 0;
    for (int s = 0; specs.Data && s < specs.Count && s < 16; ++s) {
        uint8_t* spec = specs.Data + s * SlotSpec_Stride;
        TArray<UObject*>& mods = *reinterpret_cast<TArray<UObject*>*>(spec);
        for (int i = 0; mods.Data && i < mods.Count && i < 16; ++i, ++flat) {
            if (flat != n) continue;
            type = *reinterpret_cast<int32_t*>(spec + SlotSpec_Type);
            index = i;
            installed = mods.Data[i] && eb.IsLiveObject(mods.Data[i]) ? mods.Data[i] : nullptr;
            return true;
        }
    }
    return false;
}

// Mods (client, from its own copy): a row per upgrade slot of the items in its groups
bool ModRowsLE1(APawn* pawn, std::vector<ModRow>& rows) {
    rows.clear();
    EngineBridge& eb = EngineBridge::Get();
    UObject* inv = Inventory(pawn);
    if (!inv || !Equipment(pawn)) return false;
    std::vector<UObject*> eq;
    TArray<UObject*>& items = Items(inv);
    for (uint8_t g = 0; g < 6; ++g) {
        EquippedIn(pawn, g, eq);
        for (UObject* item : eq) {
            int type = 0, index = 0;
            UObject* installed = nullptr;
            for (int n = 0; n < 16 && SlotAt(item, n, type, index, installed); ++n) {
                ModRow r;
                r.group = g;
                r.item = Label(item);
                r.slot = n;
                r.slotLabel = SlotLabel(type);
                r.current = installed ? Label(installed) : std::string();
                struct Opt { int level; std::string label; };
                std::vector<Opt> opts;
                std::vector<std::string> seen;
                for (int i = 0; items.Data && i < items.Count && i < 2000; ++i) {
                    UObject* x = items.Data[i];
                    if (!x || !eb.IsLiveObject(x) || !eb.IsA(x, "BioItemXMod") || Field<int32_t>(x, ItemXMod_Type) != type) continue;
                    const std::string k = ItemKey(x);
                    if (std::find(seen.begin(), seen.end(), k) != seen.end()) continue;
                    seen.push_back(k);
                    opts.push_back({ Field<uint8_t>(x, ItemSoph_Level), Label(x) });
                }
                std::stable_sort(opts.begin(), opts.end(), [](const Opt& a, const Opt& b) { return a.level > b.level; });
                for (size_t i = 0; i < opts.size() && static_cast<int>(i) < kModsPerSlot; ++i) r.options.push_back(opts[i].label);
                rows.push_back(std::move(r));
            }
        }
    }
    return true;
}

// Mods (host; a client's copy after an OK): the item in `group` named by `itemLabel` gets `xmodLabel` in flat slot `slot`
// ("" = taken out, back to the inventory), as the inventory screen's XMods panel does (uninstall, then install)
std::string SetModLE1(APawn* pawn, uint8_t group, const std::string& itemLabel, int slot, const std::string& xmodLabel) {
    EngineBridge& eb = EngineBridge::Get();
    UObject* inv = Inventory(pawn);
    if (!inv || !Equipment(pawn)) return "no inventory or equipment here";
    std::vector<UObject*> eq;
    EquippedIn(pawn, group, eq);
    UObject* item = nullptr;
    const std::string itemKey = KeyOf(itemLabel);
    for (UObject* it : eq) if (ItemKey(it) == itemKey) item = it;
    if (!item) return "it has no " + ShownOf(itemLabel) + " equipped here";
    int type = 0, index = 0;
    UObject* installed = nullptr;
    if (!SlotAt(item, slot, type, index, installed)) return "no such upgrade slot";
    const std::string want = KeyOf(xmodLabel);
    if (installed && ItemKey(installed) == want) return "";
    if (!installed && want.empty()) return "";
    // the new one first, so a missing mod changes nothing
    int from = -1;
    if (!want.empty()) {
        from = FindInInventory(inv, want, true, type);
        if (from < 0) return "the squad's inventory here has no " + ShownOf(xmodLabel);
    }
    std::string out;
    if (installed) {
        Parms::UninstallXMod u{ type, index, nullptr };
        eb.Call(item, "UninstallXMod", "BioItemXModdable", &u);
        if (u.ReturnValue) {
            Parms::InventoryAdd a{ u.ReturnValue, -1 };
            eb.Call(inv, "Add", "BioInventory", &a);
            out += "took out " + ShownOf(Label(installed)) + " (back in the inventory at " + std::to_string(a.ReturnValue) + ")";
        } else {
            out += "UninstallXMod gave nothing back";
        }
        if (!want.empty()) from = FindInInventory(inv, want, true, type);   // the indices moved
    }
    if (!want.empty()) {
        if (from < 0) return out + "; the new one went missing";
        Parms::InventoryRemove rm{ from, nullptr };
        eb.Call(inv, "Remove", "BioInventory", &rm);
        UObject* x = static_cast<UObject*>(rm.ReturnValue);
        if (!x) return out + (out.empty() ? "" : "; ") + "the inventory didn't give " + ShownOf(xmodLabel) + " up";
        Parms::InstallXMod in{ x, index, 0 };
        eb.Call(item, "InstallXMod", "BioItemXModdable", &in);
        int t2 = 0, i2 = 0;
        UObject* now = nullptr;
        const bool took = SlotAt(item, slot, t2, i2, now) && now == x;
        if (!took) { Parms::InventoryAdd a{ x, -1 }; eb.Call(inv, "Add", "BioInventory", &a); }
        else if (eb.IsA(item, "BioItemWeaponRanged")) {   // v0.20.51: a modded weapon attached and taken in hand again
            Parms::ReattachWeapons ra{ pawn, 0 };
            if (UObject* eqp = Equipment(pawn)) eb.Call(eqp, "ReattachAllWeapons", "BioEquipment", &ra);
            RefreshHeldWeapon(pawn, "a weapon upgrade");
        }
        out += std::string(out.empty() ? "" : "; ") + (took ? "put in " : "the game didn't take ") + ShownOf(xmodLabel) +
               " (InstallXMod returned " + std::to_string(in.ReturnValue) + ")";
        Log("PortGame (ME1): mods of " + eb.NameWithNumber(pawn) + ": " + ShownOf(itemLabel) + " slot " + std::to_string(slot) + " (" +
            SlotLabel(type) + ", type " + std::to_string(type) + "): " + out);
        return took ? "" : "the game didn't take " + ShownOf(xmodLabel);
    }
    Log("PortGame (ME1): mods of " + eb.NameWithNumber(pawn) + ": " + ShownOf(itemLabel) + " slot " + std::to_string(slot) + ": " + out);
    return "";
}

// v0.21.139 (J5, DECISIONS b40fbc57: ME3-style weapon mods with pictures): the picture cache keys of an item, as ME1's own
// inventory movie (GUI_SF_Inventory.PCInventory) draws it: gotoAndStop(n) on its category icon (ComputeCategoryDisplayInfo's
// categoryGuiIcon), its maker's logo (GetManufacturerInfo's nIcon) and, for an upgrade or ammo, its property icon
// (GetItemPropertyInfo(0).nIconIndex); 0 = none. Picture tool 2.2.0 writes them as "...PCInventory#cat<n>", "#maker<n>", "#mod<n>".
// Returns "<main key>\t<maker key>" (main: the mod icon for an XMod, else the category icon); one lookup per item key and class.
std::string PicturesOfItem(UObject* item) {
    EngineBridge& eb = EngineBridge::Get();
    static std::map<std::string, std::string> s_pics;
    const std::string cacheKey = ItemKey(item) + eb.Name(eb.ClassOf(item));
    auto c = s_pics.find(cacheKey);
    if (c != s_pics.end()) return c->second;
    static const std::string kPrefix = "GUI_SF_Inventory.PCInventory#";
    std::string main, maker;
    int cat = 0, mod = 0, mk = 0;
    if (eb.IsA(item, "BioItemXMod")) {
        Parms::ItemPropertyInfo p{};
        if (eb.Call(item, "GetItemPropertyInfo", "BioItem", &p) && p.ReturnValue && p.nIconIndex > 0) mod = p.nIconIndex;
    }
    Parms::CategoryDisplayInfo ci{};
    if (eb.Call(item, "ComputeCategoryDisplayInfo", "BioItem", &ci) && ci.categoryGuiIcon > 0) cat = ci.categoryGuiIcon;
    if (eb.IsA(item, "BioItemSophisticated")) {
        Parms::ManufacturerInfo m{};
        if (eb.Call(item, "GetManufacturerInfo", "BioItemSophisticated", &m) && m.nIcon > 0) mk = m.nIcon;
    }
    // v0.21.141 (me1-qa 001829: the categoryGuiIcon numbers aren't the movie's frames: armour 1, AR 2, omni-tool 3, pistol 4,
    // shotgun 5, sniper 6, and the inventory handler never sends them to the movie): the category picture is the frame the
    // sprite's own labels give the item's type (Pistols 1, Shotguns 2, Rifles 3, Sniper 4, Implants 5, Armour 6, TechTool 7)
    int frame = 0;
    if (eb.IsA(item, "BioItemWeaponRanged")) {
        const uint8_t t = Field<uint8_t>(item, ItemWeaponRanged_Type);
        frame = t < 4 ? t + 1 : 0;
    } else if (eb.IsA(item, "BioItemEquippable") && !eb.IsA(item, "BioItemXMod")) {
        switch (Field<uint8_t>(item, ItemEquip_Type)) { case 1: frame = 6; break; case 2: frame = 7; break; case 4: frame = 5; break; case 5: frame = 15; break; default: break; }
    }
    if (mod > 0) main = kPrefix + "mod" + std::to_string(mod);
    else if (frame > 0) main = kPrefix + "cat" + std::to_string(frame);
    if (mk > 0) maker = kPrefix + "maker" + std::to_string(mk);
    static int s_logs = 0;
    if (s_logs < 60 && ++s_logs)
        Log("SquadMenuLE1: pictures of " + ItemKey(item) + " (" + eb.Name(eb.ClassOf(item)) + "): category " + std::to_string(cat) + " (picture frame " + std::to_string(frame) + ")" +
            ", maker " + std::to_string(mk) + ", mod " + std::to_string(mod));
    std::string out = main + "\t" + maker;
    if (s_pics.size() < 4000) s_pics[cacheKey] = out;
    return out;
}

// the pictures of "<key>|<shown>" (an equipped item, an installed mod or one in the squad's inventory); "" = not found here
std::string ItemPicturesLE1(APawn* pawn, const std::string& label) {
    EngineBridge& eb = EngineBridge::Get();
    const std::string key = KeyOf(label);
    if (key.empty()) return std::string();
    static std::map<std::string, std::string> s_byKey;   // the key names the item's ID, maker and level: its pictures never change
    auto c = s_byKey.find(key);
    if (c != s_byKey.end()) return c->second;
    UObject* found = nullptr;
    std::vector<UObject*> eq;
    for (uint8_t g = 0; g < 6 && !found; ++g) {
        EquippedIn(pawn, g, eq);
        for (UObject* it : eq) {
            if (ItemKey(it) == key) { found = it; break; }
            int type = 0, index = 0;
            UObject* installed = nullptr;
            for (int n = 0; n < 16 && !found && SlotAt(it, n, type, index, installed); ++n)
                if (installed && ItemKey(installed) == key) found = installed;
            if (found) break;
        }
    }
    if (!found)
        if (UObject* inv = Inventory(pawn)) {
            TArray<UObject*>& items = Items(inv);
            for (int i = 0; items.Data && i < items.Count && i < 2000 && !found; ++i)
                if (UObject* x = items.Data[i]; x && eb.IsLiveObject(x) && ItemKey(x) == key) found = x;
        }
    if (!found) return std::string();
    const std::string out = PicturesOfItem(found);
    if (s_byKey.size() < 4000) s_byKey[key] = out;
    return out;
}

SquadMenuSupport MakeMenuSupportLE1() {
    SquadMenuSupport s;
    s.gearState = &GearStateLE1;
    s.setGear = &SetGearLE1;
    s.gearGroupNames = kGroupNamesLE1;
    s.modRows = &ModRowsLE1;
    s.setMod = &SetModLE1;
    s.itemPictures = &ItemPicturesLE1;
    s.modNote = "Upgrades and ammo come from your own game's inventory list; the host's game checks its own and may refuse one it lacks.";
    return s;
}
const SquadMenuSupport kMenuSupportLE1 = MakeMenuSupportLE1();
const bool s_menuRegistered = (RegisterSquadMenuSupport(&kMenuSupportLE1), true);

// v0.20.57 (ME1 review O2): the weapon in hand is the equipment's current quick slot (the weapon wheel and NextWeapon change it
// through BioEquipment.ChangeToQuickSlot; SFXGame script in the ME1 dump), so that is what goes to the other screens. A copy
// takes it as RefreshHeldWeapon does: ChangeToQuickSlot through its item interface, drawn again if its weapon was out.
// v0.20.134 (the 8 Nov session, 18:59: Player 2's weapon was out on the host's screen while holstered on Player 2's): the text also
// says whether the weapon is away ("slot:N away"), and a copy follows it.
// v0.20.136 (ME1 QA 001267: the behavior's action state read 0 with the pistol out, so every copy counted as holstered and was
// drawn again every second): "drawn" is the equipment's m_bIsQuickSlotActive (the weapon of the current quick slot in hand).
static bool WeaponDrawn(UObject* equipment) {
    return !equipment || (Field<uint32_t>(equipment, Equipment_Flags) & Equipment_bQuickSlotActive) != 0;
}
// v0.20.136: three tries for one wanted state, then left alone until its player's state changes (001267: 17 draws in a row)
// v0.21.99: at namespace scope, so CopyHolsterTick (below) sees the copies whose player's gun is away
struct Tries { std::string want; int n = 0; double lastMs = 0; bool hidden = false; bool loggedHeld = false; int heldTries = 0; double heldMs = 0;
               uint64_t epoch = 0; double busySinceMs = 0; int busyLogs = 0; int rounds = 0; bool gaveUpLogged = false;   // v0.21.124: rounds
               bool undrawLogged = false; double drawnSeenMs = 0; double lastAskMs = 0;
               double winStartMs = 0; int winTries = 0;
               int rearms = 0; double rearmMs = 0;   // v0.21.194/197: cancelled draws in a row under 5 s apart (0-2), and the last one
               int redrawLogs = 0; double awaySeenMs = 0; };   // v0.21.170/171: what draws a put-away copy's gun again (CopyHolsterTick)   // v0.21.166: tries in the current minute (K3's check; never reset by a new wanted state)   // v0.21.126: lastAskMs   // v0.21.125: what undid a draw (CopyHolsterTick)
// v0.21.124 (the 25 Nov session's K3/J3 holster/draw loop: P3's copy on P2's screen drew "slot:0" three times every 5 s for minutes,
// and the client copies' switches to slot 0 were turned to slot 2/3 every 4 s, P3's log 22:42): slot 0 held no ranged weapon on the
// copy. A slot counts only when it holds a live ranged weapon.
bool RangedSlot(UObject* equipment, int slot) {
    if (!equipment || slot < 0 || slot >= 4) return false;
    EngineBridge& eb = EngineBridge::Get();
    UObject* w = Field<UObject*>(equipment, Equipment_QuickSlots + 8 * static_cast<size_t>(slot));
    return w && eb.IsLiveObject(w) && !eb.IsPendingKill(w) && eb.IsA(w, "BioWeaponRanged");
}
std::unordered_map<APawn*, Tries> s_tries;
// v0.21.99 (001715): the game's own TryHolster (SFXGame.txt #26514) skips while the pawn switches weapons or is in an animated
// transition; a copy's put-away tried then (0.2 s after a draw try) never took
// v0.21.101 (me1-qa 001719: every retry left action state 1 with "switching weapons yes" throughout: a BioActiveSelectWeapon stayed
// the copy's modal active, and SetActionState(0) doesn't override it): such an active is cancelled first (BioPawnBehavior.CancelActive,
// SFXGame.txt #5325, as the game's TryHolster #26514 does for a grenade); logged with its target slot
bool s_drawnGuard = true;   // v0.21.179: probe `copydraw guard|noguard`
bool s_squadTickHold = true;   // v0.21.196: probe `copydraw nosquadtick|squadtick`
bool s_awayGuard = true;    // v0.21.185: probe `copydraw awayguard|noawayguard`
bool s_copyDrawNoReady = false;   // v0.21.178: probe `copydraw ready|noready`
bool s_gameHolster = true;    // v0.21.173: probe `holstermode game|ours`; v0.21.175: game by default (me1-qa 002154: no drawn DIVERGE, no redraw loop)
void CancelStuckSwitch(APawn* pawn, UObject* beh, const char* where) {
    EngineBridge& eb = EngineBridge::Get();
    UObject* act = Field<UObject*>(beh, Behavior_CurrentModalActive);
    if (!act || !eb.IsLiveObject(act) || !eb.IsA(act, "BioActiveSelectWeapon")) return;
    const int to = Field<uint8_t>(act, ActiveSelectWeapon_SwitchTo);
    const std::string name = eb.NameWithNumber(act);
    Parms::ObjectReturn r{ nullptr };
    const bool ok = eb.Call(beh, "CancelActive", "BioPawnBehavior", &r);
    UObject* after = Field<UObject*>(beh, Behavior_CurrentModalActive);
    static int s_logs = 0;
    if (s_logs < 30 && ++s_logs)
        Log("PortGame (ME1): " + eb.NameWithNumber(pawn) + "'s put-away (" + where + "): its weapon switch " + name + " (to slot " + std::to_string(to) +
            ") " + (ok ? "cancelled" : "NOT cancelled (call failed)") + ", modal active now " + (after && eb.IsLiveObject(after) ? eb.NameWithNumber(after) : std::string("none")));
}

// v0.21.100 (me1-qa 001717: after one 'not taken yet' no try of either kind ran again for ~17 s): a copy can stay "busy", so the wait
// is capped at 1.5 s (then the try runs anyway), and which flag held it is logged (twice per holster)
bool BusyForHolster(APawn* pawn, struct Tries& t, double nowMs, const char* where) {
    EngineBridge& eb = EngineBridge::Get();
    Parms::BoolReturn sw{ 0 }, tr{ 0 };
    const bool a = eb.Call(pawn, "IsSwitchingWeapons", "BioPawn", &sw) && sw.ReturnValue != 0;
    const bool c = eb.Call(pawn, "IsInAnimatedTransition", "BioPawn", &tr) && tr.ReturnValue != 0;
    if (!a && !c) { t.busySinceMs = 0; return false; }
    if (t.busySinceMs <= 0) t.busySinceMs = nowMs;
    const bool waited = nowMs - t.busySinceMs >= 1500.0;
    if ((waited || t.busyLogs == 0) && t.busyLogs < 2) {
        ++t.busyLogs;
        Log("PortGame (ME1): " + eb.NameWithNumber(pawn) + "'s put-away (" + where + ") " + (waited ? "runs anyway after 1.5 s" : "waits") +
            ": switching weapons " + (a ? "yes" : "no") + ", animated transition " + (c ? "yes" : "no"));
    }
    if (waited) { t.busySinceMs = 0; return false; }
    return true;
}
std::string HeldLE1(APawn* pawn) {
    UObject* e = Equipment(pawn);
    if (!e) return {};
    uint8_t cur = Field<uint8_t>(e, Equipment_QuickSlotCurrent);
    if (cur >= 4 || !Field<UObject*>(e, Equipment_QuickSlots + 8 * cur)) return {};
    // v0.21.124 (K3): a current slot with no ranged weapon is reported as the slot of the gun in hand (else the first ranged slot), so
    // no screen chases a slot its copy can't hold
    if (!RangedSlot(e, cur)) {
        UObject* inHand = Field<UObject*>(pawn, Pawn_Weapon);
        int pick = -1;
        for (int k = 0; k < 4 && pick < 0 && inHand; ++k) if (RangedSlot(e, k) && Field<UObject*>(e, Equipment_QuickSlots + 8 * static_cast<size_t>(k)) == inHand) pick = k;
        for (int k = 0; k < 4 && pick < 0; ++k) if (RangedSlot(e, k)) pick = k;
        if (pick >= 0) cur = static_cast<uint8_t>(pick);
    }
    // v0.21.86 (J3, me1-qa 001673/001675: the client's holster left its slot active, the pistol on the hip, so the host's wanted
    // state never changed): our own pawn's drawn/away is the game's action state (IsCombatActionState), which its holster changes
    EngineBridge& eb = EngineBridge::Get();
    bool drawn = WeaponDrawn(e);
    if (pawn == eb.PlayerPawn()) {
        if (UObject* beh = Behavior(pawn)) {
            Parms::IsCombatActionState st{};
            st.EActionState = Field<uint8_t>(beh, PawnBehavior_ActionState);
            if (eb.Call(pawn, "IsCombatActionState", "BioPawn", &st)) drawn = st.ReturnValue != 0;
        }
    }
    return "slot:" + std::to_string(cur) + (drawn ? "" : " away");
}
// "slot:N" = slot N, drawn; "slot:N away" = slot N, put away (v0.20.134). The swap key's own call (PortGameLE1) passes "slot:N".
bool TakeLE1(APawn* pawn, const std::string& weapon) {
    EngineBridge& eb = EngineBridge::Get();
    const bool away = weapon.size() == 11 && weapon.compare(6, 5, " away") == 0;
    if ((weapon.size() != 6 && !away) || weapon.compare(0, 5, "slot:") != 0 || weapon[5] < '0' || weapon[5] > '3') return false;
    const uint8_t want = static_cast<uint8_t>(weapon[5] - '0');
    UObject* beh = Behavior(pawn);
    UObject* e = Equipment(pawn);
    UObject* ii = beh ? Field<UObject*>(beh, PawnBehavior_ItemInterface) : nullptr;
    if (!e || !ii || !eb.IsA(ii, "BioPawnItemInterface") || !Field<UObject*>(e, Equipment_QuickSlots + 8 * want)) return false;
    // v0.21.124 (K3): a wanted slot that holds no ranged weapon here isn't switched to (the game turned each such switch to another
    // slot, and the next check asked again): only drawn/away is followed then
    const bool slotOk = RangedSlot(e, want) || !RangedSlot(e, Field<uint8_t>(e, Equipment_QuickSlotCurrent));
    if (slotOk && Field<uint8_t>(e, Equipment_QuickSlotCurrent) != want) {
        const bool active = (Field<uint32_t>(e, Equipment_Flags) & Equipment_bQuickSlotActive) != 0;
        Parms::ChangeQuickSlot c{ want };
        if (!eb.Call(ii, "ChangeToQuickSlot", "BioPawnItemInterface", &c)) return false;
        if (active && !away && RangedSlot(e, want)) eb.Call(ii, "ActivateCurrentQuickSlot", "BioPawnItemInterface", nullptr);   // v0.21.126: never on an empty slot
        if (Field<uint8_t>(e, Equipment_QuickSlotCurrent) != want) return false;
    }
    // v0.21.84 (J3; 001665: the slot flag said away while the copy held its pistol; 001667: SetActionState(0) alone moved nothing):
    // the client's own holster key, which works (PortGameLE1, 23 Nov), checks 'out' with BioPawn.IsCombatActionState and releases
    // the pawn's current modal active before SetActionState(0). The copy's take does the same.
    // v0.21.85 (me1-qa 001671: our own pawn's holster works the game's way, its action state 1 -> 0 about 0.85 s later, after the
    // animation; a copy's SetActionState(0) never takes, and v0.20.136 saw a copy's action state read 0 with its pistol out): a
    // copy is judged by its slot flag and also gets its gun hidden (DeactivateCurrentQuickSlot, as v0.21.81, which hid it on the
    // host); our own pawn holsters the game's way only, and its state shows after the animation (no retry counted against it)
    const bool copy = pawn != eb.PlayerPawn();
    auto combatState = [&]() {
        if (!beh) return false;
        Parms::IsCombatActionState st{};
        st.EActionState = Field<uint8_t>(beh, PawnBehavior_ActionState);
        return eb.Call(pawn, "IsCombatActionState", "BioPawn", &st) && st.ReturnValue != 0;
    };
    // v0.21.88 (me1-qa 001679: the copy's slot flag read 'away' since the session start's hide while its gun was back in hand in
    // combat action state, so every later holster returned 'already away'): for a holster a copy counts as out while its slot is
    // active OR its action state is combat; a draw still goes by the slot flag (v0.20.136's draw loop)
    auto drawnNow = [&]() {
        if (!beh) return WeaponDrawn(e);
        if (copy) return away ? (WeaponDrawn(e) || combatState()) : WeaponDrawn(e);
        Parms::IsCombatActionState st{};
        st.EActionState = Field<uint8_t>(beh, PawnBehavior_ActionState);
        return eb.Call(pawn, "IsCombatActionState", "BioPawn", &st) ? st.ReturnValue != 0 : WeaponDrawn(e);
    };
    const bool drawn = drawnNow();
    if (s_tries.size() > 32) s_tries.clear();
    Tries& t = s_tries[pawn];
    // v0.21.87 (me1-qa 001677: the client's later holsters reached the host, but no new try ran): a wanted state the pawn already
    // had returned before this reset, so after a draw the count stayed at 3 for the next 'away'. The wanted state is noted first.
    // v0.21.125 (me1-qa 001775: a holster that found the copy already away never got here, so the next draw went on with 'try 3'): a
    // budget with no try for 8 s is fresh again
    // v0.21.126 (me1-qa 001777: the 8 s rule restarted the tries after every give-up, an endless loop): fresh only after a gap in the
    // asks (a mismatch is asked every second; a gap over 3 s means the states matched in between)
    {
        const double nowAsk = EngineBridge::NowMs();
        if (t.want == weapon && t.n > 0 && t.lastAskMs > 0 && nowAsk - t.lastAskMs > 3000.0) { t.n = 0; t.rounds = 0; t.gaveUpLogged = false; t.undrawLogged = false; }
        t.lastAskMs = nowAsk;
    }
    if (t.want != weapon || t.epoch != eb.WorldEpoch()) { t.want = weapon; t.n = 0; t.hidden = false; t.loggedHeld = false; t.heldTries = 0; t.heldMs = 0; t.epoch = eb.WorldEpoch(); t.busySinceMs = 0; t.busyLogs = 0; t.rounds = 0; t.gaveUpLogged = false; t.undrawLogged = false; t.drawnSeenMs = 0; t.redrawLogs = 0; t.awaySeenMs = 0; t.rearms = 0; t.rearmMs = 0; }
    if (drawn == !away) return true;
    // v0.21.90 (me1-qa 001683: the try hid the copy's gun, but its action state went back to combat 0.6 s later, so every 5 s
    // budget would play the holster again: B3's repeated holster): once a try has hidden the gun for this wanted state, the copy
    // is left as it is while the gun stays hidden
    if (copy && away && t.hidden && !WeaponDrawn(e)) {
        // v0.21.98 (001711: after the one try the copy kept action state 1, so its tree's CombatMode stayed Combat: the standing
        // combat idle the host saw as crouched): what holds it there, once per holster, 2 s after the try
        static int s_heldLogs = 0;
        if (!t.loggedHeld && beh && combatState() && EngineBridge::NowMs() - t.lastMs > 2000.0 && s_heldLogs < 20 && ++s_heldLogs) {
            t.loggedHeld = true;
            UObject* act = Field<UObject*>(beh, Behavior_CurrentModalActive);
            AController* c = eb.ControllerOf(pawn);
            Parms::NameReturn sn{};
            const bool st = c && eb.IsLiveObject(c) && eb.Call(c, "GetStateName", "Object", &sn);
            Log("PortGame (ME1): " + eb.NameWithNumber(pawn) + "'s gun is away but its action state is still " +
                std::to_string(Field<uint8_t>(beh, PawnBehavior_ActionState)) + " (combat) 2 s after the try: modal active " +
                (act && eb.IsLiveObject(act) ? eb.NameWithNumber(act) : std::string("none")) + ", controller " +
                (c && eb.IsLiveObject(c) ? eb.NameWithNumber(c) : std::string("none")) + (st ? " in state " + eb.FNameToString(sn.ReturnValue) : std::string()));
        }
        return true;
    }
    // v0.21.89 (me1-qa 001681: all three tries fell inside the start's ambush cutscene, and the client's later holsters were
    // away -> away, so the count never reset): no try while a matinee holds the pawn, and a fresh budget 5 s after the last try
    // while the mismatch lasts (3 tries per 5 s at most)
    if (beh && (Field<uint8_t>(beh, PawnBehavior_MatineeFlags) & PawnBehavior_bInMatinee)) return true;
    const double nowMs = EngineBridge::NowMs();
    if (copy && away && t.n < 3 && BusyForHolster(pawn, t, nowMs, "take")) return true;   // v0.21.99: as TryHolster; asked again in 1 s
    // v0.21.124 (K3/J3: the fresh budget every 5 s played the holster/draw again and again while the copy's state kept flipping
    // back): two rounds of 3 tries per wanted state, then the copy is left as it is until its player's state changes
    if (t.n >= 3 && nowMs - t.lastMs > 5000.0 && t.rounds < 1) { t.n = 0; ++t.rounds; }
    if (t.n >= 3) {
        if (t.rounds >= 1 && !t.gaveUpLogged) {
            t.gaveUpLogged = true;
            static int s_gaveUpLogs = 0;
            if (s_gaveUpLogs < 20 && ++s_gaveUpLogs)
                Log("PortGame (ME1): " + eb.NameWithNumber(pawn) + " didn't keep '" + weapon + "' after 6 tries; left as it is until its player's weapon state changes");
        }
        return true;   // reported as taken: the game keeps it its way (logged at the third try)
    }
    ++t.n;
    t.lastMs = nowMs;
    // v0.21.166 (automation item 5, the v0.21.124-126 K3/J3 fixes): no holster/draw loop on a copy, whatever restarts it: at most 18 tries a
    // minute (the 25 Nov loop ran 3 every 5 s, 36 a minute, for minutes)
    if (nowMs - t.winStartMs > 60000.0) { t.winStartMs = nowMs; t.winTries = 0; }
    ++t.winTries;
    COOP_EXPECT_MSG(t.winTries <= 18, "K3.holsterloop", eb.NameWithNumber(pawn) + ": " + std::to_string(t.winTries) + " holster/draw tries within a minute (now '" + weapon + "')");
    static int s_drawLogs = 0;
    // v0.21.81 (J3, the 23 Nov session: on the host the client's squadmate put its gun away but kept the gun-holding stance): the
    // tree's combat stance also follows the controller's own mode, which the squad sets with BioAiController.ExploreMode / ReadyMode
    // (SFXGame.txt #3530/#3527, BioPlayerSquad.SquadExitCombatMode); a copy's frozen controller never got it
    AController* ctl = eb.ControllerOf(pawn);
    const bool aiCtl = ctl && eb.IsLiveObject(ctl) && eb.IsA(ctl, "BioAiController");
    // v0.21.86 (put-away) / v0.21.177 (draw too: me1-qa 002161, 8 times a minute a drawn copy's gun went away 1.6-4.9 s after our draw,
    // a holster select started by the scene's leftover BioSeqAct_Movement state, whose Begin loops steering movement forever on a copy
    // whose AI is off): a copy's BioAI_Inactive goes back to its own state
    auto backToInactive = [&](const char* where) {
        static FNameRaw s_inactive{};
        static bool s_haveInactive = false;
        if (!s_haveInactive) s_haveInactive = eb.FindName("BioAI_Inactive", s_inactive);
        Parms::NameReturn sn{};
        if (s_haveInactive && eb.IsA(ctl, "BioAI_Inactive") && eb.Call(ctl, "GetStateName", "Object", &sn) && sn.ReturnValue.Index != s_inactive.Index) {
            static int s_logs = 0;
            if (s_logs < 20 && ++s_logs)
                Log("PortGame (ME1): " + eb.NameWithNumber(pawn) + "'s controller " + eb.NameWithNumber(ctl) + " left state " + eb.FNameToString(sn.ReturnValue) +
                    " for BioAI_Inactive (" + where + ")");
            Parms::GotoState g{ s_inactive, {}, 0u, 0u };
            eb.Call(ctl, "GotoState", "Object", &g);
        }
    };
    if (away) {
        if (beh) {
            if (copy) CancelStuckSwitch(pawn, beh, "take");   // v0.21.101
            UObject* active = Field<UObject*>(beh, Behavior_CurrentModalActive);
            if (active && eb.IsLiveObject(active)) { Parms::BoolReturn rel{ 0 }; eb.Call(beh, "ReleaseActive", "BioActorBehavior", &rel); }
            Parms::SetActionState s{ 0, {}, 0.0f, 0, {} };
            eb.Call(beh, "SetActionState", "BioPawnBehavior", &s);
        }
        // v0.21.173 (me1-qa 002141/002144: a copy's gun came out again ~300 ms after our put-away, every time with the select our own
        // SetActionState(0) had just started (BioActiveSelectWeapon, holster yes, switch to the slot in hand): our DeactivateCurrentQuickSlot
        // hid the gun before the select's holster step, which then brought it back). Probe `holstermode game` leaves a started holster select
        // to the game (no deactivate of ours); `holstermode ours` is the old way. v0.21.175: game is the default (002154).
        bool leftToGame = false;
        if (copy && beh && s_gameHolster) {
            UObject* act = Field<UObject*>(beh, Behavior_CurrentModalActive);
            leftToGame = act && eb.IsLiveObject(act) && eb.IsA(act, "BioActiveSelectWeapon") &&
                         (Field<uint32_t>(act, ActiveSelectWeapon_Flags) & ActiveSelectWeapon_bHolsterCurrent);
            static int s_leftLogs = 0;
            if (s_leftLogs < 20 && ++s_leftLogs)
                Log("PortGame (ME1): " + eb.NameWithNumber(pawn) + "'s put-away (holstermode game): " +
                    (leftToGame ? "the game's holster select " + eb.NameWithNumber(act) + " does it" : std::string("no holster select started; ours does it")));
        }
        if (!beh || (copy && !leftToGame)) eb.Call(ii, "DeactivateCurrentQuickSlot", "BioPawnItemInterface", nullptr);
        if (aiCtl) {
            // v0.21.86 (001675: the copy's BioAI_Inactive sat in state BioSeqAct_Movement, CombatMode Combat, action state 1): back
            // to its own state first (as v0.21.75 for casts), then ExploreMode
            backToInactive("put-away");
            Parms::AiModeDelay m{ 0.0f, 0u };
            eb.Call(ctl, "ExploreMode", "BioAiController", &m);
            if (beh) { Parms::SetActionState s{ 0, {}, 0.0f, 0, {} }; eb.Call(beh, "SetActionState", "BioPawnBehavior", &s); }
        }
    } else {
        // v0.21.126 (me1-qa 001777: 4 of 4 times the drawn copy's gun went away 1.5-2.8 s after our draw, its modal active a
        // BioActiveSelectWeapon with m_bHolsterCurrentWeapon set, switch to the slot in hand): a copy's pending holster switch is
        // cancelled before our draw and again right after it (the draw's own swap holsters first and its draw half never comes on a
        // copy), so the gun stays out
        auto cancelHolster = [&](const char* where) {
            if (!copy || !beh) return;
            UObject* act = Field<UObject*>(beh, Behavior_CurrentModalActive);
            if (act && eb.IsLiveObject(act) && eb.IsA(act, "BioActiveSelectWeapon") &&
                (Field<uint32_t>(act, ActiveSelectWeapon_Flags) & ActiveSelectWeapon_bHolsterCurrent))
                CancelStuckSwitch(pawn, beh, where);
        };
        cancelHolster("draw, before");
        eb.Call(pawn, "DrawPrimaryWeapon", "BioPawn", nullptr);
        // ActivateCurrentQuickSlot calls the current slot's weapon with no null check (+0x9e6e36): only on a slot that holds one
        const bool curRanged = RangedSlot(e, Field<uint8_t>(e, Equipment_QuickSlotCurrent));
        if (!WeaponDrawn(e) && curRanged) eb.Call(ii, "ActivateCurrentQuickSlot", "BioPawnItemInterface", nullptr);
        cancelHolster("draw, after");
        if (copy && !WeaponDrawn(e) && curRanged) eb.Call(ii, "ActivateCurrentQuickSlot", "BioPawnItemInterface", nullptr);
        if (aiCtl) {
            if (copy) backToInactive("draw");
            // v0.21.178 (me1-qa 002170: leaving the state once wasn't enough; BioPlayerSquad.SquadExitCombatMode (SFXGame #16786) runs
            // ExploreMode(FRand()) + PushFollowSquadLeader on every member again every 2-5 s): probe `copydraw noready` leaves out a copy's
            // ReadyMode, in case ours is what keeps pulling the squad back out of combat. An experiment; `copydraw ready` is the default.
            if (!copy || !s_copyDrawNoReady) {
                Parms::AiModeDelay m{ 0.0f, 0u };
                eb.Call(ctl, "ReadyMode", "BioAiController", &m);
            }
        }
    }
    const bool now = drawnNow();
    if (copy && away && !WeaponDrawn(e)) t.hidden = true;   // v0.21.90: the gun is hidden, whatever its action state does next
    if (!copy) t.n = 0;   // our own pawn: the game's animation finishes it (~0.85 s); not a failed try
    if (s_drawLogs < 40 && ++s_drawLogs)
        Log("PortGame (ME1): " + eb.NameWithNumber(pawn) + (away ? " puts its weapon away (its player's is away)" : " draws its weapon (its player's is out)") +
            ": " + (now == !away ? "done" : !copy ? "asked (the game's animation finishes it)" : "not taken yet") + " (try " + std::to_string(t.n) + (t.n >= 3 && now != !away ? ", the last until its player's changes)" : ")"));
    return true;
}
// v0.21.99 (me1-qa 001715: cycle 1 stuck in combat 18 s, the copy's gun hidden, its action state 1; it left combat only when the
// game's own holster animation came, FadeOutHolsterAnim being that animation's notify): TakeLE1 is asked only while the copy's held
// state differs from its player's, and a hidden gun reads 'away', so nothing tried again. Each tick, a copy whose player's gun is away,
// whose gun we hid and whose action state is still combat gets SetActionState(0) (the game's TryHolster, #26514) and ExploreMode
// again: 2 s after the last try at the soonest, then every 3 s, 3 times per holster, never while it switches weapons, is in an
// animated transition or in a matinee.
// v0.21.196 (me1-qa 002325/002334/002339; `stancetrace` named the caller): what starts the selects the guards below cancel.
// BioSquadPlayer.Tick (SFXStrategicAI.txt #1325) counts m_fSquadTickTimer to 2.0 s and then goes through the squad's AI controllers,
// leaving out every BioAI_Henchman (that class does the same for itself): PushFollowSquadLeader, ReadyMode / ExploreMode until the member's
// action state equals Shepard's, DoBestAction. So it only reaches members whose AI we swapped for BioAI_Inactive: the copy of a squadmate a
// player plays followed Shepard's stance, not its player's (002339's still: Kaidan aiming with empty hands). While the squad holds such a
// copy the timer is kept at 0; the rest of the squad's tick runs. A copy nobody plays, with no AI of its own (a client's), keeps the check:
// it is what draws and holsters that one with Shepard (no three-player squad has both kinds).
void HoldSquadTick() {
    EngineBridge& eb = EngineBridge::Get();
    static uint64_t s_loggedEpoch = 0;
    static int s_logs = 0;
    if (!s_squadTickHold) return;
    PortSquad& sq = PortSquad::Get();
    auto inactive = [&](APawn* p) {
        AController* c = eb.ControllerOf(p);
        return c && eb.IsLiveObject(c) && eb.IsA(c, "BioAI_Inactive");
    };
    std::vector<APawn*> played;
    for (uint8_t slot = 1; slot < kMaxPlayers; ++slot) {
        if (!sq.ClaimOf(slot)) continue;
        APawn* p = sq.PawnForSlot(slot);
        if (p && p != eb.PlayerPawn() && sq.IsPuppet(p) && eb.IsLiveObject(p) && !eb.IsPendingKill(p) && eb.IsA(p, "BioPawn") && inactive(p)) played.push_back(p);
    }
    if (played.empty()) return;
    UObject* beh = Behavior(played[0]);
    UObject* squad = beh ? Field<UObject*>(beh, EpicBehavior_Squad) : nullptr;
    if (!squad || !eb.IsLiveObject(squad) || !eb.IsA(squad, "BioSquadPlayer")) return;
    for (APawn* m : PortGame::SquadMembers())
        if (m != eb.PlayerPawn() && std::find(played.begin(), played.end(), m) == played.end() && inactive(m)) return;
    Field<float>(squad, SquadPlayer_TickTimer) = 0.0f;
    if (s_loggedEpoch != eb.WorldEpoch() + 1 && s_logs < 20) {
        s_loggedEpoch = eb.WorldEpoch() + 1;
        ++s_logs;
        Log("PortGame (ME1): the squad's 2 s stance check (" + eb.NameWithNumber(squad) + ") is held while a player plays " + eb.NameWithNumber(played[0]));
    }
}

void CopyHolsterTickImpl() {
    EngineBridge& eb = EngineBridge::Get();
    HoldSquadTick();   // v0.21.196
    // v0.21.331 (E3874-1, me1-qa 003874: Tali, given back in a fight with her gun away, had every draw of her own AI cancelled for 40 s
    // and more): what a copy's player holds counts only while a player plays it; a squadmate back with its AI is left alone at once
    for (auto it = s_tries.begin(); it != s_tries.end();) {
        APawn* p = it->first;
        const bool live = p && eb.IsLiveObject(p) && !eb.IsPendingKill(p);
        if (live && PortSquad::Get().IsPlayerPawn(p)) { ++it; continue; }
        static int s_dropLogs = 0;
        if (live && it->second.epoch == eb.WorldEpoch() && s_dropLogs < 20 && ++s_dropLogs)
            Log("PortGame (ME1): " + eb.NameWithNumber(p) + " has no player any more: its weapon ('" + it->second.want + "') is its own AI's again");
        it = s_tries.erase(it);
    }
    if (s_tries.empty()) return;
    const double nowMs = EngineBridge::NowMs();
    static int s_logs = 0;
    for (auto& [pawn, t] : s_tries) {
        // v0.21.179 (me1-qa 002161/002170/002178: a drawn copy's gun went away 1.6-5 s after our draw by a BioActiveSelectWeapon with its
        // holster bit set, every few seconds; leaving its controller's BioSeqAct_Movement state and leaving our ReadyMode out changed
        // nothing, and the squad call that starts it never reaches ProcessEvent): while a copy's player holds its gun out and the copy's
        // gun is out, a holster select that starts on it is cancelled at once, before it puts the gun away
        if (s_drawnGuard && t.n > 0 && t.epoch == eb.WorldEpoch() && t.want.size() == 6 && pawn && eb.IsLiveObject(pawn) && !eb.IsPendingKill(pawn) &&
            pawn != eb.PlayerPawn() && eb.IsA(pawn, "BioPawn")) {
            UObject* e = Equipment(pawn);
            UObject* beh = Behavior(pawn);
            // v0.21.180 (me1-qa 002186: the guard saw the select only in the tick its holster had already hidden the gun (action state 0),
            // and our next draw came ~1 s later): the gun need not still be out; after the cancel, the guard draws it again in that tick
            if (e && beh && eb.IsLiveObject(beh)) {
                UObject* act = Field<UObject*>(beh, Behavior_CurrentModalActive);
                if (act && eb.IsLiveObject(act) && eb.IsA(act, "BioActiveSelectWeapon") &&
                    (Field<uint32_t>(act, ActiveSelectWeapon_Flags) & ActiveSelectWeapon_bHolsterCurrent)) {
                    static int s_guards = 0;
                    ++s_guards;
                    CancelStuckSwitch(pawn, beh, ("drawn guard, " + std::to_string(s_guards) + " so far").c_str());
                    if (!WeaponDrawn(e)) {
                        UObject* ii = Field<UObject*>(beh, PawnBehavior_ItemInterface);
                        eb.Call(pawn, "DrawPrimaryWeapon", "BioPawn", nullptr);
                        const bool curRanged = RangedSlot(e, Field<uint8_t>(e, Equipment_QuickSlotCurrent));
                        if (!WeaponDrawn(e) && curRanged && ii && eb.IsLiveObject(ii)) eb.Call(ii, "ActivateCurrentQuickSlot", "BioPawnItemInterface", nullptr);
                        UObject* after = Field<UObject*>(beh, Behavior_CurrentModalActive);
                        if (after && eb.IsLiveObject(after) && eb.IsA(after, "BioActiveSelectWeapon") &&
                            (Field<uint32_t>(after, ActiveSelectWeapon_Flags) & ActiveSelectWeapon_bHolsterCurrent))
                            CancelStuckSwitch(pawn, beh, "drawn guard, after its redraw");
                        if (!WeaponDrawn(e) && curRanged && ii && eb.IsLiveObject(ii)) eb.Call(ii, "ActivateCurrentQuickSlot", "BioPawnItemInterface", nullptr);
                        t.drawnSeenMs = WeaponDrawn(e) ? nowMs : t.drawnSeenMs;
                        static int s_redraws = 0;
                        if (s_redraws < 30 && ++s_redraws)
                            Log("PortGame (ME1): " + eb.NameWithNumber(pawn) + "'s drawn guard drew it again at once: " + (WeaponDrawn(e) ? "out" : "still away") +
                                ", action state " + std::to_string(Field<uint8_t>(beh, PawnBehavior_ActionState)));
                    }
                }
            }
        }
        // v0.21.185 (me1-qa 002219: the host's copy of Kaidan, its player's gun away, was drawn again by a BioActiveSelectWeapon with its
        // holster bit clear (a draw) every ~4 s for a minute, 34 put-aways; 'DIVERGE player2 anim'): the away side of v0.21.179/180's
        // guard. While a copy's player holds its gun away, a draw select that starts on the copy is cancelled at once and, if the gun is
        // already out, the copy's quick slot is put away in that tick (no holster select runs then to bring it back)
        if (s_awayGuard && t.n > 0 && t.epoch == eb.WorldEpoch() && t.want.size() == 11 && t.want.compare(6, 5, " away") == 0 && pawn &&
            eb.IsLiveObject(pawn) && !eb.IsPendingKill(pawn) && pawn != eb.PlayerPawn() && eb.IsA(pawn, "BioPawn")) {
            UObject* e = Equipment(pawn);
            UObject* beh = Behavior(pawn);
            if (e && beh && eb.IsLiveObject(beh)) {
                UObject* act = Field<UObject*>(beh, Behavior_CurrentModalActive);
                if (act && eb.IsLiveObject(act) && eb.IsA(act, "BioActiveSelectWeapon") &&
                    !(Field<uint32_t>(act, ActiveSelectWeapon_Flags) & ActiveSelectWeapon_bHolsterCurrent)) {
                    static int s_awayGuards = 0;
                    ++s_awayGuards;
                    CancelStuckSwitch(pawn, beh, ("away guard, " + std::to_string(s_awayGuards) + " so far").c_str());
                    if (WeaponDrawn(e)) {
                        UObject* ii = Field<UObject*>(beh, PawnBehavior_ItemInterface);
                        if (ii && eb.IsLiveObject(ii)) eb.Call(ii, "DeactivateCurrentQuickSlot", "BioPawnItemInterface", nullptr);
                        static int s_awayHides = 0;
                        if (s_awayHides < 30 && ++s_awayHides)
                            Log("PortGame (ME1): " + eb.NameWithNumber(pawn) + "'s away guard put it away again at once: " + (WeaponDrawn(e) ? "still out" : "away") +
                                ", action state " + std::to_string(Field<uint8_t>(beh, PawnBehavior_ActionState)));
                    }
                    // v0.21.194 (002325): the retries below end for good once the copy is seen out of combat, and this draw came 0.13 s
                    // later: its stance gets them back
                    // v0.21.197 (me1-qa 002344: each time the host draws, SquadPlayer.OnPlayerSwitchStance -> SquadEnterCombatMode runs
                    // ReadyMode on the copy once; it then aimed with empty hands for 3 s): the retry comes 0.3 s after the cancel. Every
                    // cancelled draw gets one (me1-qa: v0.21.194's cap of 3 would have left the copy in combat after a 4th, and with the state
                    // already combat nothing draws, so nothing would bring it back). Draws under 5 s apart (an enemy near: ReadyMode every
                    // ~0.5 s) wait 3 s, then 5 s, so the copy doesn't flip all through a fight
                    if (t.heldTries >= 3) {
                        t.rearms = nowMs - t.rearmMs < 5000.0 ? std::min(t.rearms + 1, 2) : 0;
                        t.rearmMs = nowMs;
                        t.heldTries = 0;
                        t.heldMs = nowMs - 3000.0 + (t.rearms == 0 ? 300.0 : t.rearms == 1 ? 3000.0 : 5000.0);
                    }
                }
            }
        }
        // v0.21.125 (me1-qa 001775: the host's copy of Kaidan drew, 'done', and was away again ~3 s later, every time, while its player
        // held the pistol out): once per wanted draw, what the copy holds when its drawn gun goes away by itself
        if (t.n > 0 && !t.undrawLogged && t.epoch == eb.WorldEpoch() && t.want.size() == 6 && pawn && eb.IsLiveObject(pawn) && !eb.IsPendingKill(pawn) &&
            pawn != eb.PlayerPawn() && eb.IsA(pawn, "BioPawn")) {
            UObject* e = Equipment(pawn);
            UObject* beh = Behavior(pawn);
            if (e && beh && eb.IsLiveObject(beh)) {
                if (WeaponDrawn(e)) t.drawnSeenMs = nowMs;
                else if (t.drawnSeenMs > 0) {
                    t.undrawLogged = true;
                    UObject* act = Field<UObject*>(beh, Behavior_CurrentModalActive);
                    const bool sel = act && eb.IsLiveObject(act) && eb.IsA(act, "BioActiveSelectWeapon");
                    AController* c = eb.ControllerOf(pawn);
                    Parms::NameReturn sn{};
                    const bool st = c && eb.IsLiveObject(c) && eb.Call(c, "GetStateName", "Object", &sn);
                    char b[160];
                    snprintf(b, sizeof b, "; action state %u, current slot %u", Field<uint8_t>(beh, PawnBehavior_ActionState), Field<uint8_t>(e, Equipment_QuickSlotCurrent));
                    Log("PortGame (ME1): " + eb.NameWithNumber(pawn) + "'s drawn gun went away by itself " + std::to_string(static_cast<int>(nowMs - t.lastMs)) +
                        " ms after our draw (its player's is out): modal active " + (act && eb.IsLiveObject(act) ? eb.NameWithNumber(act) : std::string("none")) +
                        (sel ? std::string(" (holster ") + ((Field<uint32_t>(act, ActiveSelectWeapon_Flags) & ActiveSelectWeapon_bHolsterCurrent) ? "yes" : "no") + ", switch to " + std::to_string(Field<uint8_t>(act, ActiveSelectWeapon_SwitchTo)) + ")" : std::string()) +
                        b + ", controller " + (c && eb.IsLiveObject(c) ? eb.NameWithNumber(c) : std::string("none")) + (st ? " in state " + eb.FNameToString(sn.ReturnValue) : std::string()));
                }
            }
        }
        // v0.21.170 (me1-qa 002126: the host's copy of Kaidan, its player's gun away, drew again every 2-4 s in a fight, before and after
        // the casts; after the 6 tries it stayed drawn, 'DIVERGE drawn.player2'): once per wanted put-away, what the copy holds when its
        // put-away gun comes out again by itself
        // v0.21.171 (me1-qa 002135: the one line came while a story scene had Kaidan lent, and the fight's redraw 2 min later had none):
        // up to 3 per wanted put-away, each saying whether a story lend is on
        if (t.n > 0 && t.redrawLogs < 3 && t.epoch == eb.WorldEpoch() && t.want.size() == 11 && t.want.compare(6, 5, " away") == 0 && pawn &&
            eb.IsLiveObject(pawn) && !eb.IsPendingKill(pawn) && pawn != eb.PlayerPawn() && eb.IsA(pawn, "BioPawn")) {
            UObject* e = Equipment(pawn);
            UObject* beh = Behavior(pawn);
            if (e && beh && eb.IsLiveObject(beh)) {
                if (!WeaponDrawn(e)) t.awaySeenMs = nowMs;
                else if (t.awaySeenMs > 0) {
                    ++t.redrawLogs;
                    bool lend = false;
                    for (uint8_t s = 1; s < kMaxPlayers; ++s) lend = lend || PortBorrow::Get().IsLent(s);
                    UObject* act = Field<UObject*>(beh, Behavior_CurrentModalActive);
                    AController* c = eb.ControllerOf(pawn);
                    Parms::NameReturn sn{};
                    const bool st = c && eb.IsLiveObject(c) && eb.Call(c, "GetStateName", "Object", &sn);
                    char b[160];
                    snprintf(b, sizeof b, "; action state %u, current slot %u, last try %d ms ago", Field<uint8_t>(beh, PawnBehavior_ActionState),
                             Field<uint8_t>(e, Equipment_QuickSlotCurrent), static_cast<int>(nowMs - t.lastMs));
                    // v0.21.172 (me1-qa 002137: with the AI off, modal active a BioActiveSelectWeapon): that select's holster bit and slot
                    const bool sel = act && eb.IsLiveObject(act) && eb.IsA(act, "BioActiveSelectWeapon");
                    const std::string selHow = sel ? std::string(" (holster ") + ((Field<uint32_t>(act, ActiveSelectWeapon_Flags) & ActiveSelectWeapon_bHolsterCurrent) ? "yes" : "no") +
                                                     ", switch to " + std::to_string(Field<uint8_t>(act, ActiveSelectWeapon_SwitchTo)) + ")" : std::string();
                    Log("PortGame (ME1): " + eb.NameWithNumber(pawn) + "'s put-away gun came out again by itself " + std::to_string(static_cast<int>(nowMs - t.awaySeenMs)) +
                        " ms after it was last seen away (its player's is away): modal active " + (act && eb.IsLiveObject(act) ? eb.NameWithNumber(act) + " (" + eb.Name(eb.ClassOf(act)) + ")" + selHow : std::string("none")) +
                        b + ", controller " + (c && eb.IsLiveObject(c) ? eb.NameWithNumber(c) : std::string("none")) + (st ? " in state " + eb.FNameToString(sn.ReturnValue) : std::string()) +
                        (lend ? "; a story lend is on" : ""));
                    t.awaySeenMs = 0;   // the next one counts from the next time it is seen away
                }
            }
        }
        if (t.n == 0 || t.heldTries >= 3 || t.epoch != eb.WorldEpoch()) continue;   // v0.21.100: after any put-away try (hidden or not)
        if (t.want.size() != 11 || t.want.compare(6, 5, " away") != 0) continue;
        if (nowMs - t.lastMs < 2000.0 || (t.heldMs > 0 && nowMs - t.heldMs < 3000.0)) continue;
        if (!pawn || !eb.IsLiveObject(pawn) || eb.IsPendingKill(pawn) || !eb.IsA(pawn, "BioPawn") || pawn == eb.PlayerPawn()) continue;
        UObject* beh = Behavior(pawn);
        if (!beh || !eb.IsLiveObject(beh)) continue;
        if (Field<uint8_t>(beh, PawnBehavior_MatineeFlags) & PawnBehavior_bInMatinee) continue;
        Parms::IsCombatActionState st{};
        st.EActionState = Field<uint8_t>(beh, PawnBehavior_ActionState);
        if (!(eb.Call(pawn, "IsCombatActionState", "BioPawn", &st) && st.ReturnValue != 0)) { t.heldTries = 3; continue; }   // it left combat
        if (BusyForHolster(pawn, t, nowMs, "retry")) continue;
        ++t.heldTries;
        t.heldMs = nowMs;
        const uint8_t before = Field<uint8_t>(beh, PawnBehavior_ActionState);
        CancelStuckSwitch(pawn, beh, "retry");   // v0.21.101
        Parms::SetActionState s{ 0, {}, 0.0f, 0, {} };
        eb.Call(beh, "SetActionState", "BioPawnBehavior", &s);
        AController* ctl = eb.ControllerOf(pawn);
        if (ctl && eb.IsLiveObject(ctl) && eb.IsA(ctl, "BioAiController")) { Parms::AiModeDelay m{ 0.0f, 0u }; eb.Call(ctl, "ExploreMode", "BioAiController", &m); }
        if (s_logs < 40 && ++s_logs)
            Log("PortGame (ME1): " + eb.NameWithNumber(pawn) + "'s gun is away but it stayed in combat (action state " + std::to_string(before) +
                "): the game's holster again (try " + std::to_string(t.heldTries) + " of 3), action state now " + std::to_string(Field<uint8_t>(beh, PawnBehavior_ActionState)));
    }
}
const WeaponSupport kWeaponSupportLE1{ &HeldLE1, &TakeLE1 };
const bool s_weaponRegistered = (RegisterWeaponSupport(&kWeaponSupportLE1), true);

} // namespace

// v0.21.142 (me1-qa 001831: Avenger i52.m327 draws maker 7, the game's screen an Elkoss shield; Hurricane m412's 40 matches): probe
// `itempics [pawn]` logs every equipped item's and installed mod's numbers and keys, to set against the game's own inventory screen
// v0.21.178: probe `copydraw ready|noready` (TakeLE1: a copy's draw with or without ReadyMode)
void SetCopyAwayGuardLE1(bool on) {   // v0.21.185
    s_awayGuard = on;
    Log(std::string("Probe: copydraw ") + (on ? "awayguard: a draw select on a copy whose player's gun is away is cancelled (default)" : "noawayguard: it isn't"));
}
void SetCopySquadTickLE1(bool run) {   // v0.21.196
    s_squadTickHold = !run;
    Log(std::string("Probe: copydraw ") + (run ? "squadtick: the squad's 2 s stance check runs on played copies (as before v0.21.196)" : "nosquadtick: it is held while a player plays a squadmate (default)"));
}
void SetCopyDrawGuardLE1(bool on) {   // v0.21.179
    s_drawnGuard = on;
    Log(std::string("Probe: copydraw ") + (on ? "guard: a holster select on a drawn copy whose player's gun is out is cancelled (default)" : "noguard: it isn't"));
}
void SetCopyDrawModeLE1(bool noReady) {
    s_copyDrawNoReady = noReady;
    Log(std::string("Probe: copydraw ") + (noReady ? "noready: a copy's draw leaves its AI's ReadyMode out" : "ready: a copy's draw sets its AI's ReadyMode (default)"));
}
// v0.21.173: probe `holstermode game|ours` (TakeLE1: a copy's put-away left to the game's holster select, or ours as before)
void SetCopyHolsterModeLE1(bool game) {
    s_gameHolster = game;
    Log(std::string("Probe: holstermode ") + (game ? "game: a copy's put-away leaves a started holster select to the game (default)" : "ours: a copy's put-away hides the gun itself"));
}
void ItemPicturesProbeLE1(APawn* pawn) {
    EngineBridge& eb = EngineBridge::Get();
    if (!pawn || !eb.IsLiveObject(pawn)) { Log("Probe: itempics: no such pawn"); return; }
    std::vector<UObject*> eq;
    int n = 0;
    for (uint8_t g = 0; g < 6; ++g) {
        EquippedIn(pawn, g, eq);
        for (UObject* it : eq) {
            Parms::ManufacturerInfo m{};
            const bool got = eb.IsA(it, "BioItemSophisticated") && eb.Call(it, "GetManufacturerInfo", "BioItemSophisticated", &m);
            Log("Probe: itempics " + eb.NameWithNumber(pawn) + " group " + std::to_string(g) + ": " + Label(it) + " maker id " +
                std::to_string(Field<int32_t>(it, ItemSoph_Manufacturer)) + " -> nIcon " + (got ? std::to_string(m.nIcon) : std::string("?")) +
                " name '" + (got ? StrRef(m.srName) : std::string()) + "'; keys '" + PicturesOfItem(it) + "'");
            ++n;
            int type = 0, index = 0;
            UObject* installed = nullptr;
            for (int k = 0; k < 16 && SlotAt(it, k, type, index, installed); ++k)
                if (installed) { Log("Probe: itempics   slot " + std::to_string(k) + ": " + Label(installed) + " keys '" + PicturesOfItem(installed) + "'"); ++n; }
        }
    }
    Log("Probe: itempics " + eb.NameWithNumber(pawn) + ": " + std::to_string(n) + " item(s)");
}

// v0.21.3 (the user's fix list 2683d765 item 3: the host's Shepard on a client didn't follow armour or helmet changes): the host
// sends its Shepard's armour (item key) and helmet preference (ShepardLook, ME1 511) when they change and every 5 s. A client puts
// them on its copy of the host's Shepard: in missions our own Shepard while it mirrors the host's (PortSquad::ShepardMirror), in
// the hubs the host's body (HostBody; v0.21.5: no longer, it wears the crew outfit as the host does there). The armour is equipped the squad menu's way (SetGearLE1); an item our inventory lacks is
// made first the save loader's way (BioItemImporter.LoadGameItem, as StoreLE1 does for the host). The helmet: the pawn's
// BioPawn.SetHeadGearVisiblePreference (SFXGame.txt #5728, the character record's ToggleHelmet calls it).
namespace {
std::string s_lookSentArmor;
bool s_lookSentCrew = false;
bool s_lookCrew = true;           // client: the host's Shepard wears the crew outfit (v0.21.307)
int s_lookSentHelmet = -1;
double s_lookSentMs = 0, s_lookCheckMs = 0;
std::string s_lookArmor;          // client: the host's last look
int s_lookHelmet = -1;
bool s_lookHave = false;
double s_lookApplyMs = 0;
std::unordered_map<APawn*, std::string> s_lookDone;   // client: pawn -> the look last put on it ("<armor>|<helmet>")
std::unordered_map<APawn*, std::pair<std::string, int>> s_lookTries;   // client: pawn -> (look, failed tries): 3, then left until it changes
std::unordered_map<std::string, int> s_lookFails;     // client: why an apply failed, counted (logged the first 3 times)
bool s_lookRegistered = false;

UObject* LookImporter() {
    EngineBridge& eb = EngineBridge::Get();
    UClass* cls = eb.FindClass("BioItemImporter");
    return cls ? eb.FindDefaultObject(cls) : nullptr;
}

std::string ArmorKeyOf(APawn* pawn) {
    std::vector<UObject*> eq;
    EquippedIn(pawn, 3, eq);
    return eq.empty() ? std::string() : ItemKey(eq.front());
}

// v0.21.307 (me1-qa 003666, Virmire's camp: a hub where Shepard wears armour): the crew outfit is Kismet's "Armor Override" on the pawn
// (BioPawnBehavior.ForceArmorOverride, SFXGame.txt #5049; BIOA_NOR10_01_DSG FlyInCutscene "Put the player back in his armor"), read by
// IsArmorOverridden (#5047). 1 / 0, -1 unknown
int CrewOutfitOf(APawn* pawn) {
    UObject* beh = Behavior(pawn);
    Parms::BoolReturn r{ 0 };
    return beh && EngineBridge::Get().Call(beh, "IsArmorOverridden", "BioPawnBehavior", &r) ? (r.ReturnValue ? 1 : 0) : -1;
}

int HelmetOf(APawn* pawn) {
    Parms::BoolReturn r{ 0 };
    return EngineBridge::Get().Call(pawn, "GetHeadGearVisiblePreference", "BioPawn", &r) ? (r.ReturnValue ? 1 : 0) : -1;
}

void LookNote(const std::string& why) {
    if (s_lookFails[why]++ < 3) Log("PortGame (ME1): the host's look: " + why);
}

// our inventory holds an armour with that key, made if missing (the client's inventory is the host's save's; the next host save load
// replaces it)
bool EnsureArmor(APawn* pawn, const std::string& key, const char* what = "armour") {
    EngineBridge& eb = EngineBridge::Get();
    UObject* inv = Inventory(pawn);
    if (!inv) return false;
    TArray<UObject*>& items = Items(inv);
    for (int i = 0; items.Data && i < items.Count && i < 2000; ++i)
        if (items.Data[i] && eb.IsLiveObject(items.Data[i]) && ItemKey(items.Data[i]) == key) return true;
    int id = 0, manu = -1; unsigned level = 0;
    if (sscanf(key.c_str(), "i%d.m%d.l%u", &id, &manu, &level) != 3) return false;
    UObject* imp = LookImporter();
    Parms::LoadGameItem m{};
    m.nID = id;
    m.sophistication = static_cast<uint8_t>(level);
    m.nmPackage = FNameRaw{ 0, 0 };
    m.InOuter = inv;
    m.manuID = manu;
    if (!imp || !eb.Call(imp, "LoadGameItem", "BioItemImporter", &m) || !m.ReturnValue) return false;
    Parms::InventoryAdd a{ m.ReturnValue, -1 };
    eb.Call(inv, "Add", "BioInventory", &a);
    Log(std::string("PortGame (ME1): the host's look: made ") + what + " " + key + " in our inventory (it had none)");
    return true;
}

// v0.21.307: the hub body lacks equip flags its character has ("it can't use <key>", 001337; v0.21.308, me1-qa 003684: some, not all):
// it takes our own Shepard's too, the same character
void ReadyHubBody(APawn* body, APawn* shepard) {
    EngineBridge& eb = EngineBridge::Get();
    if (CrewOutfitOf(body) == 1) {
        Parms::BoolParm off{ 0u };
        const bool ok = eb.Call(Behavior(body), "ForceArmorOverride", "BioPawnBehavior", &off);
        Log("PortGame (ME1): the host's body " + eb.NameWithNumber(body) + " out of the crew outfit, as the host's Shepard" + (ok ? "" : " (call FAILED)") +
            ", now " + std::to_string(CrewOutfitOf(body)));
    }
    const uint32_t had = EquipFlags(body), f = shepard && shepard != body ? EquipFlags(shepard) : 0;
    char seen[160];
    snprintf(seen, sizeof seen, ": equip flags 0x%x, race %d; our Shepard's 0x%x, race %d", had, PawnRace(body), f, shepard ? PawnRace(shepard) : -1);
    Log("PortGame (ME1): the host's body " + eb.NameWithNumber(body) + seen);
    if ((f & ~had) || (!had && !f)) {
        UObject* beh = Behavior(body);
        UObject* attr = beh ? Field<UObject*>(beh, PawnBehavior_PawnAttributes) : nullptr;
        if (f && attr && eb.IsLiveObject(attr) && eb.IsA(attr, "BioAttributesPawn")) {
            Field<uint32_t>(attr, AttrPawn_EquipFlags) = had | f;
            char b[80];
            snprintf(b, sizeof b, " takes our Shepard's equip flags too, now 0x%x", EquipFlags(body));
            Log("PortGame (ME1): the host's body " + eb.NameWithNumber(body) + b);
        } else {
            LookNote("the host's body lacks equip flags, and " + std::string(f ? "no attributes to put ours in" : "our Shepard has none either"));
        }
    }
}

// v0.21.408 (me1-qa RUNT 004577): the host's body is made without weapons. It gets copies of what our own Shepard carries (the host's save's), in
// its own inventory, holstered; hidden while the crew outfit is on. Once per body: a weapon the host swaps later isn't followed
void BodyWeapons(APawn* body, APawn* shepard) {
    EngineBridge& eb = EngineBridge::Get();
    if (!body || !shepard || body == shepard || !eb.IsLiveObject(body) || !eb.IsLiveObject(shepard)) return;
    UObject* inv = Inventory(body);
    if (!inv || inv == Inventory(shepard)) { LookNote("the host's body has no inventory of its own; no weapons for it"); return; }
    std::string done;
    for (uint8_t g : { uint8_t{4}, uint8_t{0}, uint8_t{1}, uint8_t{2} }) {
        std::vector<UObject*> eq;
        EquippedIn(shepard, g, eq);
        if (eq.empty()) continue;
        const std::string key = ItemKey(eq.front());
        const std::string why = EnsureArmor(body, key, "weapon") ? SetGearLE1(body, g, key) : std::string("couldn't be made");
        done += (done.empty() ? "" : ", ") + key + (why.empty() ? "" : " NOT (" + why + ")");
    }
    Log("PortGame (ME1): the host's body " + eb.NameWithNumber(body) + " carries our Shepard's weapons: " + (done.empty() ? std::string("none") : done));
}
void HideBodyWeapons(APawn* body, bool hide) {
    UObject* e = Equipment(body);
    Parms::BoolParm h{ hide ? 1u : 0u };
    if (e) EngineBridge::Get().Call(e, "SetHiddenForAllWeapons", "BioEquipment", &h);
}

void ApplyLook(APawn* pawn, const char* what) {
    EngineBridge& eb = EngineBridge::Get();
    if (!pawn || !eb.IsLiveObject(pawn) || eb.IsPendingKill(pawn) || !eb.IsA(pawn, "BioPawn")) return;
    const std::string want = s_lookArmor + "|" + std::to_string(s_lookHelmet);
    auto it = s_lookDone.find(pawn);
    if (it != s_lookDone.end() && it->second == want) return;
    auto& tries = s_lookTries[pawn];
    if (tries.first != want) tries = { want, 0 };
    if (tries.second >= 3) return;
    std::string out;
    bool armorOk = true;
    if (!s_lookArmor.empty() && ArmorKeyOf(pawn) != s_lookArmor) {
        std::string why;
        if (!EnsureArmor(pawn, s_lookArmor)) why = "no inventory to make it in, or the game couldn't make it";
        else why = SetGearLE1(pawn, 3, s_lookArmor);
        armorOk = why.empty() && ArmorKeyOf(pawn) == s_lookArmor;
        out += armorOk ? "armour " + s_lookArmor + " put on" : "armour " + s_lookArmor + " NOT put on (" + (why.empty() ? std::string("still another") : why) + ")";
    }
    if (s_lookHelmet >= 0 && HelmetOf(pawn) != s_lookHelmet) {
        Parms::BoolParm h{ s_lookHelmet ? 1u : 0u };
        const bool ok = eb.Call(pawn, "SetHeadGearVisiblePreference", "BioPawn", &h);
        out += std::string(out.empty() ? "" : "; ") + "helmet " + (s_lookHelmet ? "shown" : "hidden") + (ok ? "" : " (call FAILED)") +
               ", now " + std::to_string(HelmetOf(pawn));
    }
    if (armorOk) s_lookDone[pawn] = want;
    else if (++tries.second >= 3) LookNote(std::string(what) + " " + eb.NameWithNumber(pawn) + ": gave up after 3 tries; " + out);
    else LookNote(std::string(what) + " " + eb.NameWithNumber(pawn) + ": " + out);
    if (!out.empty() && armorOk) Log("PortGame (ME1): the host's look on " + std::string(what) + " " + eb.NameWithNumber(pawn) + ": " + out);
}
} // namespace

void CopyHolsterTick() { StanceTraceTick(); CopyHolsterTickImpl(); }   // v0.21.99 (PortGameLE1's ProbeTick)

void ShepLookTick() {
    NetManager& net = NetManager::Get();
    if (!s_lookRegistered) {
        s_lookRegistered = true;
        net.RegisterHandler(PacketType::ShepardLook, [](uint8_t, const uint8_t* d, size_t n) {
            if (!NetManager::Get().IsClient() || n != sizeof(ShepardLookPacket)) return;
            ShepardLookPacket p;
            memcpy(&p, d, sizeof(p));
            const std::string armor = SafeString(p.armor);
            const int helmet = (p.flags & kShepLookHelmet) ? 1 : 0;
            const bool crew = (p.flags & kShepLookCrew) != 0;
            if (!s_lookHave || armor != s_lookArmor || helmet != s_lookHelmet || crew != s_lookCrew)
                Log("PortGame (ME1): the host's Shepard wears " + (armor.empty() ? std::string("no armour") : armor) + ", helmet " + (helmet ? "shown" : "hidden") +
                    (crew ? ", the crew outfit over it" : ""));
            s_lookCrew = crew;
            s_lookArmor = armor;
            s_lookHelmet = helmet;
            s_lookHave = true;
            s_lookApplyMs = 0;   // at the next tick
        });
    }
    EngineBridge& eb = EngineBridge::Get();
    const double now = EngineBridge::NowMs();
    if (!net.IsActive() || !eb.InGame()) { s_lookHave = false; s_lookDone.clear(); s_lookTries.clear(); s_lookSentArmor.clear(); s_lookSentHelmet = -1; return; }
    if (net.IsHost()) {
        if (net.ConnectedClientCount() == 0 || now - s_lookCheckMs < 1000.0) return;
        s_lookCheckMs = now;
        APawn* shep = eb.PlayerPawn();
        if (!shep || !eb.IsA(shep, "SFXPawn_Player")) return;   // the Mako, a load
        const std::string armor = ArmorKeyOf(shep);
        const int helmet = HelmetOf(shep);
        if (helmet < 0) return;
        const bool crew = CrewOutfitOf(shep) == 1;
        if (armor == s_lookSentArmor && helmet == s_lookSentHelmet && crew == s_lookSentCrew && now - s_lookSentMs < 5000.0) return;
        if (armor != s_lookSentArmor || helmet != s_lookSentHelmet || crew != s_lookSentCrew)
            Log("PortGame (ME1): our Shepard wears " + (armor.empty() ? std::string("no armour") : armor) + ", helmet " + (helmet ? "shown" : "hidden") +
                (crew ? ", the crew outfit over it" : "") + "; sent to the clients");
        s_lookSentArmor = armor;
        s_lookSentHelmet = helmet;
        s_lookSentCrew = crew;
        s_lookSentMs = now;
        ShepardLookPacket p{};
        CopyToField(p.armor, armor);
        if (helmet) p.flags |= kShepLookHelmet;
        if (crew) p.flags |= kShepLookCrew;
        net.Broadcast(CH_WORLD, p, true);
        return;
    }
    if (!net.IsClient() || !s_lookHave || now - s_lookApplyMs < 1000.0) return;
    s_lookApplyMs = now;
    static uint64_t s_lookEpoch = 0;   // a pawn at an old pawn's address after a load is a new pawn
    if (s_lookDone.size() > 32 || eb.WorldEpoch() != s_lookEpoch) { s_lookEpoch = eb.WorldEpoch(); s_lookDone.clear(); s_lookTries.clear(); }
    if (APawn* m = PortSquad::Get().ShepardMirror()) ApplyLook(m, "our copy of the host's Shepard");
    // v0.21.5 (me1-qa 001337 E213-2: "it can't use <key>" on the host's body): on the Normandy Shepard wears the crew outfit whatever
    // the armour, so the hub body keeps its look there. v0.21.307 (me1-qa 003666): in a hub where the host's Shepard shows its armour
    // (Virmire's camp) the body takes it. A body that took armour goes back under the crew outfit when the host's does.
    // v0.21.309 (me1-qa 003690, the Citadel: the client's own Shepard, seen when it has no squadmate and in the host's talks, stood in
    // armour while the host's wore the crew outfit): our own Shepard's override follows the host's
    if (APawn* own = PortSquad::Get().LocalShepard(); own && eb.WorldSettled()) {
        static uint64_t s_ownEpoch = 0;
        static int s_ownTries = 0;
        if (s_ownEpoch != eb.WorldEpoch()) { s_ownEpoch = eb.WorldEpoch(); s_ownTries = 0; }
        const int has = CrewOutfitOf(own);
        if (has >= 0 && (has == 1) != s_lookCrew && s_ownTries < 20) {
            ++s_ownTries;
            Parms::BoolParm on{ s_lookCrew ? 1u : 0u };
            HideBodyWeapons(own, s_lookCrew);   // v0.21.409: the game hides the weapons with the outfit and shows them with the armour (BioSeqAct_HideAllWeapons)
            const bool ok = eb.Call(Behavior(own), "ForceArmorOverride", "BioPawnBehavior", &on);
            Log("PortGame (ME1): our own Shepard " + eb.NameWithNumber(own) + (s_lookCrew ? " into" : " out of") + " the crew outfit, as the host's" +
                (ok ? "" : " (call FAILED)") + ", now " + std::to_string(CrewOutfitOf(own)));
        }
    }
    if (APawn* hb = PortGame::HostBody()) {
        static APawn* s_armoured = nullptr;
        static uint64_t s_armouredEpoch = 0;
        static APawn* s_armed = nullptr;   // v0.21.408
        if (s_armouredEpoch != eb.WorldEpoch()) { s_armouredEpoch = eb.WorldEpoch(); s_armoured = nullptr; s_armed = nullptr; }
        if (!s_lookCrew) {
            if (s_armoured != hb) { ReadyHubBody(hb, PortSquad::Get().LocalShepard()); s_armoured = hb; if (s_armed == hb) HideBodyWeapons(hb, false); }
            ApplyLook(hb, "the host's body");
            if (s_armed != hb && eb.WorldSettled() && PortSquad::Get().LocalShepard()) {
                s_armed = hb;
                BodyWeapons(hb, PortSquad::Get().LocalShepard());
                HideBodyWeapons(hb, false);
            }
        } else if (s_armoured == hb) {
            s_armoured = nullptr;
            s_lookDone.erase(hb);
            HideBodyWeapons(hb, true);
            Parms::BoolParm on{ 1u };
            const bool ok = Behavior(hb) && eb.Call(Behavior(hb), "ForceArmorOverride", "BioPawnBehavior", &on);
            Log("PortGame (ME1): the host's body " + eb.NameWithNumber(hb) + " back in the crew outfit, as the host's Shepard" + (ok ? "" : " (call FAILED)"));
        }
    }
}

// probes (Stage1Probe `gear`, `mods`)
void ProbeGearLE1(APawn* pawn, const std::string& args) {
    EngineBridge& eb = EngineBridge::Get();
    const std::string who = eb.NameWithNumber(pawn);
    if (args == "outfit crew" || args == "outfit armour") {   // v0.21.409: what the levels do on the way into and out of the Normandy: the weapons, then the outfit
        const bool crew = args == "outfit crew";
        HideBodyWeapons(pawn, crew);
        Parms::BoolParm on{ crew ? 1u : 0u };
        const bool ok = Behavior(pawn) && eb.Call(Behavior(pawn), "ForceArmorOverride", "BioPawnBehavior", &on);
        Log("Probe: gear " + who + " " + args + (ok ? "" : ": the call FAILED") + ", crew outfit now " + std::to_string(CrewOutfitOf(pawn)));
        return;
    }
    if (args.rfind("set ", 0) == 0) {
        const std::string rest = args.substr(4);
        const size_t sp = rest.find(' ');
        if (sp == std::string::npos) { Log("Probe: gear <pawn> set <group 0-5> <key>"); return; }
        const int g = std::atoi(rest.substr(0, sp).c_str());
        const std::string why = SetGearLE1(pawn, static_cast<uint8_t>(g), rest.substr(sp + 1));
        Log("Probe: gear " + who + " set " + rest + ": " + (why.empty() ? "done" : why));
        return;
    }
    uint8_t mask = 0;
    std::string cur[6];
    std::vector<std::pair<uint8_t, std::string>> opts;
    if (!GearStateLE1(pawn, mask, cur, opts)) { Log("Probe: gear " + who + ": no inventory or equipment"); return; }
    char b[96];
    snprintf(b, sizeof b, ": equip flags 0x%x, race %d, groups 0x%02x", EquipFlags(pawn), PawnRace(pawn), mask);
    Log("Probe: gear " + who + b);
    for (int g = 0; g < 6; ++g) {
        std::string line = std::string("Probe: gear   ") + kGroupNamesLE1[g] + ": " + (cur[g].empty() ? "(none)" : cur[g]) + "; options";
        for (const auto& o : opts) if (o.first == g) line += " [" + o.second + "]";
        Log(line);
    }
}

void ProbeModsLE1(APawn* pawn, const std::string& args) {
    EngineBridge& eb = EngineBridge::Get();
    const std::string who = eb.NameWithNumber(pawn);
    if (args.rfind("set ", 0) == 0) {
        // set <group> <slot> <xmod key|none>: the item is the group's first
        int g = -1, n = -1;
        char key[64] = {};
        if (sscanf(args.c_str() + 4, "%d %d %63s", &g, &n, key) < 3 || g < 0 || g > 5) { Log("Probe: mods <pawn> set <group> <slot> <key|none>"); return; }
        std::vector<UObject*> eq;
        EquippedIn(pawn, static_cast<uint8_t>(g), eq);
        if (eq.empty()) { Log("Probe: mods " + who + ": nothing in group " + std::to_string(g)); return; }
        const std::string why = SetModLE1(pawn, static_cast<uint8_t>(g), Label(eq[0]), n, std::string(key) == "none" ? std::string() : std::string(key));
        Log("Probe: mods " + who + " " + args + ": " + (why.empty() ? "done" : why));
        return;
    }
    std::vector<ModRow> rows;
    if (!ModRowsLE1(pawn, rows)) { Log("Probe: mods " + who + ": no inventory or equipment"); return; }
    Log("Probe: mods " + who + ": " + std::to_string(rows.size()) + " slots");
    for (const ModRow& r : rows) {
        int type = -1, index = 0;
        UObject* inst = nullptr;
        std::vector<UObject*> eq;
        EquippedIn(pawn, r.group, eq);
        for (UObject* it : eq) if (Label(it) == r.item) SlotAt(it, r.slot, type, index, inst);
        std::string line = "Probe: mods   group " + std::to_string(r.group) + " " + r.item + " slot " + std::to_string(r.slot) + " (" + r.slotLabel +
                           ", type " + std::to_string(type) + "): " + (r.current.empty() ? "(empty)" : r.current) + "; options";
        for (const std::string& o : r.options) line += " [" + o + "]";
        Log(line);
    }
    // xmod types in the inventory, to check they match the slot types
    std::map<int, int> types;
    if (UObject* inv = Inventory(pawn)) {
        TArray<UObject*>& items = Items(inv);
        for (int i = 0; items.Data && i < items.Count && i < 2000; ++i)
            if (items.Data[i] && eb.IsLiveObject(items.Data[i]) && eb.IsA(items.Data[i], "BioItemXMod")) ++types[Field<int32_t>(items.Data[i], ItemXMod_Type)];
    }
    std::string t = "Probe: mods   inventory xmods by type:";
    for (const auto& kv : types) t += " " + std::to_string(kv.first) + "x" + std::to_string(kv.second);
    Log(t);
}

} // namespace PortGame
} // namespace ME3Coop
