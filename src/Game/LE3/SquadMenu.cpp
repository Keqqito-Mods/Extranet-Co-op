#include <d3d11.h>
#include "SquadMenu.hpp"

#include <algorithm>
#include <cstdio>
#include <cstring>
#include <sstream>

#include "Core/Log.hpp"
#include "Network/NetManager.hpp"
#include "Util/Validation.hpp"
#include "GameState.hpp"
#include "SquadLoadout.hpp"
#include "Core/Hooks.hpp"
#include "SquadManager.hpp"
#include "PadCombos.hpp"
#include "BodyProbe.hpp"
#include "MissionIntro.hpp"
#include "SquadUpgrade.hpp"
#include "ExtraPowers.hpp"
#include "WorldSync.hpp"

namespace ME3Coop {

using namespace Sdk;

namespace {
// An FString the game reads (ProcessEvent copies it into the call's frame); Count includes the terminator, as UE3's do.
struct FStr {
    std::wstring w;
    FStringRaw raw{};
    explicit FStr(const std::string& s) : w(s.begin(), s.end()) {
        w.push_back(L'\0');
        raw = { w.data(), static_cast<int32_t>(w.size()), static_cast<int32_t>(w.size()) };
    }
};
std::string Tlk(int32_t ref) {
    std::string s;
    WorldSync::Get().ResolveTlk(ref, s);
    return s;
}
// v0.18.17 (WORKLIST_2026-10-25b M7: Reave rank 4 B's string 339489, Overload 5 B, Cryo Blast 4 B had no text from
// GetParsedString or GetSimpleString): the game's own squad screen names rank options with SFXGUIMovie.GetUIString
// (SFXGUI_SquadRecord); a static native, called on the class default.
std::string UiString(int32_t ref) {
    if (ref <= 0) return {};
    EngineBridge& eb = EngineBridge::Get();
    UClass* cls = eb.FindClass("SFXGUIMovie");
    UObject* def = cls ? eb.FindDefaultObject(cls) : nullptr;
    if (!def) return {};
    Parms::GetUIString p{ ref, 0u, {} };
    if (!eb.Call(def, "GetUIString", "SFXGUIMovie", &p)) return {};
    std::string out = EngineBridge::FStringToUtf8(p.ReturnValue);   // engine string not freed, as GetSimpleString's
    if (!out.empty() && out[0] == '$') out.clear();
    return out;
}
std::string Clip(std::string s, size_t n = 160) {
    for (char& c : s) if (c == '\n' || c == '\r') c = ' ';
    if (s.size() > n) s = s.substr(0, n) + "...";
    return s;
}
std::string Lower(std::string s) {
    for (char& c : s) c = static_cast<char>(tolower(static_cast<unsigned char>(c)));
    return s;
}
// a loadout or class name without its package ("SFXGameContent.SFXWeapon_X" -> "sfxweapon_x"), lower case
std::string Bare(const std::string& s) {
    const size_t dot = s.rfind('.');
    return Lower(dot == std::string::npos ? s : s.substr(dot + 1));
}
float Scaled(UObject* o, size_t field) { return Field<float>(o, field + ScaledFloat_X); }
const char* kGroups[] = { "Assault rifle", "Shotgun", "Sniper rifle", "SMG", "Pistol", "Heavy weapon" };
}

SquadMenu& SquadMenu::Get() {
    static SquadMenu instance;
    return instance;
}

APawn* SquadMenu::PawnOf(const std::string& tag) {
    EngineBridge& eb = EngineBridge::Get();
    if (tag.empty() || tag == "player") return eb.PlayerPawn();
    for (APawn* p : eb.CollectPawns())
        if (Lower(eb.FNameToString(eb.TagOf(p))) == Lower(tag)) return p;
    return nullptr;
}

// A weapon by its loadout name ("SFXWeapon_AssaultRifle_Avenger" or the short "Avenger"): its group and class.
UClass* SquadMenu::ClassOfLoadoutName(const std::string& weapon, int* group, FNameRaw* name) {
    SquadLoadout& sl = SquadLoadout::Get();
    EngineBridge& eb = EngineBridge::Get();
    for (int g = 0; g < kLoadoutGroups; ++g)
        for (const FNameRaw& n : sl.GroupWeapons(g)) {
            const std::string s = eb.FNameToString(n);
            if (Bare(s) != Bare(weapon) && Lower(SquadLoadout::ShortWeaponName(s)) != Lower(weapon)) continue;
            if (group) *group = g;
            if (name) *name = n;
            return sl.WeaponClass(n);
        }
    return nullptr;
}

bool SquadMenu::WeaponTextOf(UClass* cls, int level, WeaponText& out) {
    EngineBridge& eb = EngineBridge::Get();
    UObject* cdo = cls ? eb.FindDefaultObject(cls) : nullptr;
    if (!cdo) return false;
    Parms::WeaponPrettyName pn{ std::max(1, level), {}, {} };
    if (eb.Call(cdo, "GetPrettyName", "SFXWeapon", &pn)) out.name = EngineBridge::FStringToUtf8(pn.ReturnValue);
    Parms::StringReturn sd{};
    if (eb.Call(cdo, "GetShortDescription", "SFXWeapon", &sd)) out.shortDesc = EngineBridge::FStringToUtf8(sd.ReturnValue);
    Parms::StringReturn gd{};
    if (eb.Call(cdo, "GetGeneralDescription", "SFXWeapon", &gd)) out.longDesc = EngineBridge::FStringToUtf8(gd.ReturnValue);
    out.type = Tlk(Field<int32_t>(cdo, Weapon_GUIClassName));
    out.image = EngineBridge::FStringToUtf8(Field<FStringRaw>(cdo, Weapon_GUIImage));
    out.damage = Scaled(cdo, Weapon_Damage);
    out.rateOfFire = Scaled(cdo, Weapon_RateOfFire);
    out.magSize = Scaled(cdo, Weapon_MagSize);
    out.weight = Scaled(cdo, Weapon_EncumbranceWeight);
    out.maxMods = Field<int32_t>(cdo, Weapon_MaxWeaponMods);
    auto& mods = Field<TArray<FStringRaw>>(cdo, Weapon_AllowableWeaponMods);
    for (int i = 0; mods.Data && i < std::min(mods.Count, 64); ++i) out.mods.push_back(EngineBridge::FStringToUtf8(mods.Data[i]));
    return true;
}

bool SquadMenu::ModTextOf(const std::string& path, ModText& out) {
    EngineBridge& eb = EngineBridge::Get();
    out.path = path;
    UObject* modCdo = eb.FindDefaultObject(eb.FindClass("SFXWeaponMod"));
    if (!modCdo) return false;
    FStr name(path);
    Parms::LoadModClass lc{ name.raw, nullptr };
    if (!eb.Call(modCdo, "LoadModClass", "SFXWeaponMod", &lc) || !lc.ReturnValue) return false;
    out.cls = static_cast<UClass*>(lc.ReturnValue);
    UObject* cdo = eb.FindDefaultObject(out.cls);
    if (!cdo) return false;
    Parms::ModIsUnlocked u{};
    if (eb.Call(cdo, "IsUnlocked", "SFXWeaponMod", &u)) { out.unlocked = u.ReturnValue != 0; out.level = u.nUnlockLevel; }
    Parms::IntResult mr{};
    if (eb.Call(cdo, "GetMaxRank", "SFXWeaponMod", &mr)) out.maxRank = mr.ReturnValue;
    const int lvl = std::max(1, out.level);
    Parms::ModName mn{ lvl, 0u, {}, {} };
    if (eb.Call(cdo, "GetModName", "SFXWeaponMod", &mn)) out.name = EngineBridge::FStringToUtf8(mn.ReturnValue);
    Parms::ModDescription md{ lvl, {}, {} };
    if (eb.Call(cdo, "GetModDescription", "SFXWeaponMod", &md)) out.desc = EngineBridge::FStringToUtf8(md.ReturnValue);
    out.category = Field<uint8_t>(cdo, WeaponMod_Category);
    return true;
}

// ---------------------------------------------------------------------------------------------------------------
void SquadMenu::Probe(const std::string& args) {
    std::istringstream in(args);
    std::string what, a, b, c, d;
    in >> what >> a >> b >> c >> d;
    if (what == "weapons") ProbeWeapons(a);
    else if (what == "mods") ProbeMods(a, b);
    else if (what == "modset") ProbeModSet(a, b, c, d);
    else if (what == "powers") ProbePowers(a);
    else if (what == "outfits") ProbeOutfits(a);
    else if (what == "outfitset") ProbeOutfitSet(a, atoi(b.c_str()));
    else if (what == "outfit") RequestOutfit(atoi(a.c_str()));   // v0.18.76: the Outfits tab's own request (client), for V76-1
    else if (what == "tex") ProbeTexture(a);
    else if (what == "addpower" || what == "removepower") ProbeAddPower(a, b, what == "removepower");
    else if (what == "cheat") ProbeCheat(a);              // v0.18.6: "drop" takes it away (mods without one)
    else if (what == "powerrecord") ProbePowerRecord(a);  // v0.18.8 (C5): what the save records hold for the squadmate's powers
    else if (what == "open" || what == "close") {          // v0.18.5: open [gear|abilities|outfits] / close (one-PC tests)
        GameState& gs = GameState::Get();
        if (what == "close") { gs.squadMenuOpen.store(false); return; }
        gs.squadMenuTabRequest.store(a == "abilities" ? 1 : a == "outfits" ? 2 : 0);
        gs.squadMenuOpen.store(true);
    }
    else if (what == "view") {
        const SquadMenuView v = View();
        std::string g;
        for (const MenuGroup& x : v.groups) {
            g += " [" + x.groupName + ": " + std::to_string(x.weapons.size()) + " weapons, current " + x.current + ", " + std::to_string(x.mods.size()) + " mods, chosen " +
                 (x.currentMods[0].empty() ? "-" : x.currentMods[0]) + " / " + (x.currentMods[1].empty() ? "-" : x.currentMods[1]) + (x.defaultMods ? " (defaults)" : "") + "]";
            for (const MenuWeapon& w : x.weapons) g += " {" + w.name + (w.current ? " equipped" : "") + ": " + Clip(w.shortDesc, 60) + "}";
        }
        std::string pw;
        for (const MenuPower& x : v.powers) pw += " " + x.name + " r" + std::to_string(x.rank) + (x.nextCost >= 0 ? " next " + std::to_string(x.nextCost) : "") + " (" +
                                                  std::to_string(x.ranks.size()) + " ranks" + (x.ranks.size() > 3 && !x.ranks[3].evo1Name.empty() ? ", 4A " + x.ranks[3].evo1Name : "") + ")";
        if (!v.powers.empty()) {                            // the first power's rank track, as the menu shows it
            std::string track;
            for (size_t r = 0; r < v.powers[0].ranks.size(); ++r) {
                const MenuRank& mr = v.powers[0].ranks[r];
                track += " | " + std::to_string(r + 1) + (r < 3 ? " '" + mr.name + "': " + Clip(mr.desc, 50)
                                                                : " A '" + mr.evo1Name + "': " + Clip(mr.evo1Desc, 40) + " / B '" + mr.evo2Name + "': " + Clip(mr.evo2Desc, 40));
            }
            Log("SquadMenu: view: " + v.powers[0].name + ": " + Clip(v.powers[0].desc, 80) + track);
        }
        std::string of;
        for (const MenuOutfit& x : v.outfits) {
            const size_t nl = x.text.find('\n');
            of += " " + std::to_string(x.id) + "'" + (nl == std::string::npos ? x.text : x.text.substr(nl + 1)) + "'" + (x.current ? "*" : "") +
                  (x.unlocked ? "" : "(locked)");
        }
        Log("SquadMenu: view: " + std::string(v.valid ? "" : "NOT VALID ") + v.squad + " level " + std::to_string(v.level) + ", points " + std::to_string(v.points) +
            (v.usable ? ", usable" : ", greyed: " + v.why) + "; gear:" + (g.empty() ? " none" : g) + " (" + v.gearStatus + "); powers:" + (pw.empty() ? " none" : pw) +
            "; outfits:" + (of.empty() ? " none" : of) + (v.outfitStatus.empty() ? "" : " (" + v.outfitStatus + ")"));
    }
    // v0.21.130 (me3-qa 003531): the Gear and Abilities tabs' own client requests, by the rows `menuprobe picks` lists
    else if (what == "picks") {
        const SquadMenuView v = View();
        for (const MenuGroup& x : v.groups) {
            std::string s = "SquadMenu: picks group " + std::to_string(x.group) + " (" + x.groupName + "), current " + x.current + ":";
            for (size_t i = 0; i < x.weapons.size(); ++i)
                s += " w" + std::to_string(i) + "=" + x.weapons[i].loadoutName + (x.weapons[i].current ? "*" : "") + (x.weapons[i].loaded ? "" : "(not loaded)");
            for (size_t i = 0; i < x.mods.size(); ++i) s += " m" + std::to_string(i) + "=" + x.mods[i].path + (x.mods[i].unlocked ? "" : "(locked)");
            s += std::string("; mods now ") + (x.currentMods[0].empty() ? "-" : x.currentMods[0]) + " / " + (x.currentMods[1].empty() ? "-" : x.currentMods[1]);
            Log(s);
        }
        std::vector<SquadPowerRow> rows;
        int pts = 0;
        std::string st;
        SquadUpgrade::Get().Fill(rows, pts, st);
        std::string s = "SquadMenu: picks powers (" + std::to_string(pts) + " talent points):";
        for (size_t i = 0; i < rows.size(); ++i)
            s += " p" + std::to_string(i) + "=" + rows[i].power + " r" + std::to_string(rows[i].rank) + (rows[i].nextCost >= 0 ? " next " + std::to_string(rows[i].nextCost) : "");
        Log(s + (v.groups.empty() ? " (no gear rows: not a client playing a squadmate, or the host has sent none yet)" : ""));
    }
    else if (what == "equip" || what == "modreq") {   // equip <group> w<N> | modreq <group> m<N>|none [m<N>]
        const SquadMenuView v = View();
        const int group = atoi(a.c_str());
        const MenuGroup* g = nullptr;
        for (const MenuGroup& x : v.groups) if (x.group == group) g = &x;
        auto index = [](const std::string& s, char k) { return s.size() > 1 && s[0] == k ? atoi(s.c_str() + 1) : -1; };
        if (!g) { Log("SquadMenu: menuprobe " + what + ": no gear group " + a + " here (menuprobe picks)"); return; }
        if (what == "equip") {
            const int n = index(b, 'w');
            if (n < 0 || n >= static_cast<int>(g->weapons.size())) { Log("SquadMenu: menuprobe equip: no weapon " + b + " in group " + a); return; }
            SquadLoadout::Get().RequestWeapon(group, g->weapons[n].loadoutName);
            Log("SquadMenu: menuprobe equip: asked the host for " + g->weapons[n].loadoutName + " in group " + a + " (" + g->groupName + ")");
        } else {
            std::string m[2];
            const std::string pick[2] = { b, c };
            for (int k = 0; k < 2; ++k) {
                if (pick[k].empty() || pick[k] == "none") continue;
                const int n = index(pick[k], 'm');
                if (n < 0 || n >= static_cast<int>(g->mods.size())) { Log("SquadMenu: menuprobe modreq: no mod " + pick[k] + " for group " + a); return; }
                m[k] = g->mods[n].path;
            }
            RequestMods(group, g->current, m[0], m[1]);
        }
    }
    else if (what == "rank") {                          // rank p<N> [evolution 0|1|2]
        std::vector<SquadPowerRow> rows;
        int pts = 0;
        std::string st;
        SquadUpgrade::Get().Fill(rows, pts, st);
        const int n = a.size() > 1 && a[0] == 'p' ? atoi(a.c_str() + 1) : -1;
        if (n < 0 || n >= static_cast<int>(rows.size())) { Log("SquadMenu: menuprobe rank: no power " + a + " (menuprobe picks)"); return; }
        SquadUpgrade::Get().RequestRank(rows[n].power, b.empty() ? 0 : atoi(b.c_str()));
    }
    else Log("SquadMenu: menuprobe weapons <tag> | mods <tag> <weapon> | modset <tag> <weapon> <mod1|none> [mod2] | powers <tag> | "
             "outfits <tag> | outfitset <tag> <id> | tex <path> | addpower|removepower <tag> <class path> | powerrecord <tag> | cheat | open [gear|abilities|outfits] | close | view | "
             "picks | equip <group> w<N> | modreq <group> m<N>|none [m<N>] | rank p<N> [evolution] | outfit <id>");
}

void SquadMenu::ProbeWeapons(const std::string& tag) {
    EngineBridge& eb = EngineBridge::Get();
    SquadLoadout& sl = SquadLoadout::Get();
    uint8_t* rec = sl.EngineRecord(tag);
    if (!rec) { Log("SquadMenu: weapons: no engine record for '" + tag + "'"); return; }
    const FNameRaw recTag = Field<FNameRaw>(rec, HenchmanRecord_Tag);
    sl.RefreshOwned(true);
    for (int g = 0; g < kLoadoutGroups; ++g) {
        if (!sl.GroupAllowed(recTag, g)) continue;
        const std::string cur = eb.FNameToString(Field<FNameRaw>(rec, HenchmanRecord_LoadoutWeapons + static_cast<size_t>(g) * sizeof(FNameRaw)));
        Log("SquadMenu: " + tag + " " + kGroups[g] + " (current " + cur + "):");
        for (const FNameRaw& n : sl.GroupWeapons(g)) {
            const std::string name = eb.FNameToString(n);
            if (!sl.Owned(name, g)) continue;
            UClass* cls = sl.WeaponClass(n);
            WeaponText t;
            const bool ok = cls && WeaponTextOf(cls, 1, t);
            char stats[160];
            snprintf(stats, sizeof(stats), "damage %.1f, rof %.1f, clip %.0f, weight %.2f, mods %d of %zu allowed", t.damage, t.rateOfFire, t.magSize,
                     t.weight, t.maxMods, t.mods.size());
            Log("SquadMenu:   " + name + (cls ? "" : " (class not loaded here)") +
                (ok ? ": '" + t.name + "' [" + t.type + "] " + stats + "; image " + t.image + "; short: " + Clip(t.shortDesc, 120) + "; long: " + Clip(t.longDesc, 120)
                    : std::string()));
        }
    }
}

// "current": the squadmate's weapon in its first allowed group (from its record)
std::string SquadMenu::ResolveWeapon(const std::string& tag, const std::string& weapon) {
    if (weapon != "current") return weapon;
    EngineBridge& eb = EngineBridge::Get();
    SquadLoadout& sl = SquadLoadout::Get();
    uint8_t* rec = sl.EngineRecord(tag);
    if (!rec) return weapon;
    for (int g = 0; g < kLoadoutGroups; ++g) {
        if (!sl.GroupAllowed(Field<FNameRaw>(rec, HenchmanRecord_Tag), g)) continue;
        std::string cur = eb.FNameToString(Field<FNameRaw>(rec, HenchmanRecord_LoadoutWeapons + static_cast<size_t>(g) * sizeof(FNameRaw)));
        if (cur.empty() || Lower(cur) == "none") { auto list = sl.GroupWeapons(g); if (!list.empty()) cur = eb.FNameToString(list[0]); }
        return cur;
    }
    return weapon;
}

void SquadMenu::ProbeMods(const std::string& tag, const std::string& weaponArg) {
    EngineBridge& eb = EngineBridge::Get();
    const std::string weapon = ResolveWeapon(tag, weaponArg);
    int group = -1;
    UClass* cls = ClassOfLoadoutName(weapon, &group, nullptr);
    WeaponText t;
    if (!cls || !WeaponTextOf(cls, 1, t)) { Log("SquadMenu: mods: no loaded weapon '" + weapon + "'"); return; }
    const std::string path = eb.FullPath(cls);
    FNameRaw pathName{};
    Log("SquadMenu: mods of " + t.name + " (" + path + ", FName " + (eb.FindName(path.c_str(), pathName) ? "exists" : "MISSING") + "), up to " +
        std::to_string(t.maxMods) + ":");
    for (const std::string& m : t.mods) {
        ModText mt;
        FNameRaw fn{};
        const bool named = eb.FindName(m.c_str(), fn);
        if (!ModTextOf(m, mt)) { Log("SquadMenu:   " + m + ": class didn't load"); continue; }
        Log("SquadMenu:   " + m + (named ? "" : " (no FName yet)") + ": '" + mt.name + "' category " + std::to_string(mt.category) + ", " +
            (mt.unlocked ? "unlocked at level " + std::to_string(mt.level) : std::string("locked")) + " of " + std::to_string(mt.maxRank) + ": " + Clip(mt.desc, 120));
    }
    // the squadmate's mod records
    uint8_t* rec = SquadLoadout::Get().EngineRecord(tag);
    if (!rec) return;
    auto& wm = Field<TArrayRaw>(rec, HenchmanRecord_WeaponMods);
    Log("SquadMenu: " + tag + " has " + std::to_string(wm.Count) + " weapon mod record(s) (capacity " + std::to_string(wm.Max) + ")");
    for (int i = 0; wm.Data && i < std::min(wm.Count, 32); ++i) {
        uint8_t* r = static_cast<uint8_t*>(wm.Data) + static_cast<size_t>(i) * WeaponModRecord_Stride;
        auto& names = Field<TArrayRaw>(r, WeaponModRecord_Names);
        std::string list;
        for (int k = 0; names.Data && k < std::min(names.Count, 8); ++k) list += " " + eb.FNameToString(static_cast<FNameRaw*>(names.Data)[k]);
        Log("SquadMenu:   record " + eb.FNameToString(Field<FNameRaw>(r, WeaponModRecord_WeaponClass)) + ":" + list + " (capacity " + std::to_string(names.Max) + ")");
    }
}

// Names and engine memory for a mod record, from BioCheatManager.ToggleWeaponMod (WORKLIST_2026-10-20c S2; 000137/000138):
// called on a dummy weapon name it adds a record to Shepard's SFXEngine.PlayerWeaponMods whose name array holds Name(mod)
// (the FName the game makes from the string) in memory the engine allocated, with UE3's slack (about 17 names). The
// array is taken and the dummy record removed from Shepard's list again; Shepard's own records and weapons are unchanged
// (ToggleWeaponMod re-applies only records that match a weapon he carries, and the dummy matches none).
// v0.18.6 (WORKLIST_2026-10-20c, Cowork review 2026-10-21: "weapon mods shouldn't need the cheat manager"): a PC without
// one (the console off) gets one for this call only, through the game's own PlayerController.AddCheats (single player
// allows it), and the controller's reference is dropped again right after, so nothing stays enabled.
namespace {
struct TempCheatManager {
    UObject* pc = nullptr;
    bool ours = false;
    ~TempCheatManager() { if (ours && pc && EngineBridge::Get().IsLiveObject(pc)) Field<UObject*>(pc, PC_CheatManager) = nullptr; }
};
}

bool SquadMenu::CheatNameArray(const std::vector<std::string>& names, TArrayRaw& out, std::string& how) {
    EngineBridge& eb = EngineBridge::Get();
    out = { nullptr, 0, 0 };
    UObject* pc = eb.PC();
    UObject* cheat = pc ? Field<UObject*>(pc, PC_CheatManager) : nullptr;
    UObject* engine = eb.SfxEngine();
    TempCheatManager temp;
    if (!cheat && pc && eb.IsA(pc, "PlayerController")) {
        Parms::NoParms np{};
        eb.Call(pc, "AddCheats", "PlayerController", &np);
        cheat = Field<UObject*>(pc, PC_CheatManager);
        temp.pc = pc;
        temp.ours = cheat != nullptr;
        static int s_logs = 0;
        if (s_logs++ < 3) Log(std::string("SquadMenu: no cheat manager here; one for this record only (PlayerController.AddCheats): ") + (cheat ? "made" : "refused"));
    }
    if (!cheat || !eb.IsA(cheat, "BioCheatManager") || !engine) { how = "no cheat manager (AddCheats refused)"; return false; }
    static int s_dummy = 0;
    const std::string dummy = "CoopModRecord" + std::to_string(++s_dummy);   // a fresh record every time
    auto& pm = Field<TArrayRaw>(engine, SFXEngine_PlayerWeaponMods);
    const int before = pm.Count;
    for (const std::string& n : names) {
        FStr weapon(dummy), mod(n);
        Parms::ToggleWeaponMod t{ weapon.raw, mod.raw, {} };
        if (!eb.Call(cheat, "ToggleWeaponMod", "BioCheatManager", &t)) { how = "ToggleWeaponMod failed"; return false; }
    }
    for (int i = pm.Count - 1; pm.Data && i >= 0 && i >= before - 1; --i) {
        uint8_t* r = static_cast<uint8_t*>(pm.Data) + static_cast<size_t>(i) * WeaponModRecord_Stride;
        if (Lower(eb.FNameToString(Field<FNameRaw>(r, WeaponModRecord_WeaponClass))) != Lower(dummy)) continue;
        out = Field<TArrayRaw>(r, WeaponModRecord_Names);
        memmove(r, r + WeaponModRecord_Stride, static_cast<size_t>(pm.Count - i - 1) * WeaponModRecord_Stride);
        --pm.Count;
        break;
    }
    if (!out.Data || out.Count != static_cast<int32_t>(names.size())) {
        how = "no dummy record (Shepard's mod records " + std::to_string(before) + " -> " + std::to_string(pm.Count) + ")";
        return false;
    }
    for (int k = 0; k < out.Count; ++k)
        if (Lower(eb.FNameToString(static_cast<FNameRaw*>(out.Data)[k])) != Lower(names[static_cast<size_t>(k)])) { how = "unexpected name in the record"; return false; }
    how = std::to_string(out.Count) + " name(s), room for " + std::to_string(out.Max) + "; Shepard's mod records " + std::to_string(before) + " -> " + std::to_string(pm.Count);
    return true;
}

void SquadMenu::ProbeModSet(const std::string& tag, const std::string& weaponArg, const std::string& mod1, const std::string& mod2) {
    EngineBridge& eb = EngineBridge::Get();
    const std::string weapon = ResolveWeapon(tag, weaponArg);
    SquadLoadout& sl = SquadLoadout::Get();
    uint8_t* rec = sl.EngineRecord(tag);
    APawn* pawn = PawnOf(tag);
    UClass* cls = ClassOfLoadoutName(weapon, nullptr, nullptr);
    if (!rec || !cls) { Log("SquadMenu: modset: no record for " + tag + " or no loaded weapon " + weapon); return; }
    // the record's key is Name(PathName(weapon class)); CreateWeapon made that FName already
    FNameRaw weaponName{};
    if (!eb.FindName(eb.FullPath(cls).c_str(), weaponName)) { Log("SquadMenu: modset: no FName " + eb.FullPath(cls) + " yet"); return; }
    std::vector<std::string> mods;
    for (const std::string& m : { mod1, mod2 }) if (!m.empty() && Lower(m) != "none") mods.push_back(m);
    std::string how;
    TArrayRaw names{ nullptr, 0, 0 };
    if (!mods.empty() && !CheatNameArray(mods, names, how)) { Log("SquadMenu: modset: mod names: " + how); return; }
    if (!mods.empty()) Log("SquadMenu: modset: mod names " + how);
    auto& wm = Field<TArrayRaw>(rec, HenchmanRecord_WeaponMods);
    uint8_t* entry = nullptr;
    for (int i = 0; wm.Data && i < wm.Count; ++i) {
        uint8_t* r = static_cast<uint8_t*>(wm.Data) + static_cast<size_t>(i) * WeaponModRecord_Stride;
        if (memcmp(&Field<FNameRaw>(r, WeaponModRecord_WeaponClass), &weaponName, sizeof(FNameRaw)) == 0) { entry = r; break; }
    }
    if (!entry) {
        if (wm.Count >= wm.Max) {
            // room for one more record: another dummy array as raw engine memory (a few names = enough bytes)
            TArrayRaw mem{ nullptr, 0, 0 };
            // distinct names (the weapon's own allowed mods), 3 per record: UE3 gives one name room for 1, two for 6
            WeaponText wt;
            WeaponTextOf(cls, 1, wt);
            std::vector<std::string> any;
            for (const std::string& m : wt.mods)
                if (any.size() < static_cast<size_t>(3 * (wm.Count + 1))) any.push_back(m);
            if (!CheatNameArray(any, mem, how) || static_cast<size_t>(mem.Max) * sizeof(FNameRaw) < static_cast<size_t>(wm.Count + 1) * WeaponModRecord_Stride) {
                Log("SquadMenu: modset: no engine memory for the record (" + how + ")");
                return;
            }
            if (wm.Data && wm.Count) memcpy(mem.Data, wm.Data, static_cast<size_t>(wm.Count) * WeaponModRecord_Stride);
            wm.Data = mem.Data;
            wm.Max = static_cast<int32_t>((static_cast<size_t>(mem.Max) * sizeof(FNameRaw)) / WeaponModRecord_Stride);
            Log("SquadMenu: modset: the record array moved to engine memory (room for " + std::to_string(wm.Max) + ")");
        }
        entry = static_cast<uint8_t*>(wm.Data) + static_cast<size_t>(wm.Count) * WeaponModRecord_Stride;
        memset(entry, 0, WeaponModRecord_Stride);
        Field<FNameRaw>(entry, WeaponModRecord_WeaponClass) = weaponName;
        ++wm.Count;
    }
    // the record's names: the dummy's array (its old one stays allocated: a few bytes)
    auto& slot = Field<TArrayRaw>(entry, WeaponModRecord_Names);
    if (mods.empty()) slot.Count = 0;
    else slot = names;
    Log("SquadMenu: modset: " + tag + "'s record for " + eb.FullPath(cls) + " now has " + std::to_string(slot.Count) + " mod(s)");
    if (!pawn || !eb.IsA(pawn, "SFXPawn_Henchman")) return;
    Parms::CreateWeapons cw{ nullptr, 0u };
    const bool ok = eb.Call(pawn, "CreateWeapons", "SFXPawn_Henchman", &cw);
    // every weapon it carries, with the mods on it
    std::string live;
    UObject* inv = Field<UObject*>(pawn, Pawn_InvManager);
    UObject* item = inv ? Field<UObject*>(inv, InvManager_InventoryChain) : nullptr;
    for (int guard = 0; item && guard < 16; ++guard, item = Field<UObject*>(item, Inventory_Next)) {
        if (!eb.IsA(item, "SFXWeapon")) continue;
        live += " " + std::string(eb.Name(eb.ClassOf(item))) + "[";
        auto& modules = Field<TArray<UObject*>>(item, Actor_Modules);
        for (int i = 0; modules.Data && i < modules.Count; ++i) {
            UObject* m = modules.Data[i];
            if (!m || !eb.IsA(m, "SFXModule_WeaponModManager")) continue;
            auto& list = Field<TArray<UObject*>>(m, ModManager_WeaponMods);
            for (int k = 0; list.Data && k < list.Count; ++k)
                if (list.Data[k]) live += " " + std::string(eb.Name(eb.ClassOf(list.Data[k]))) + "(L" + std::to_string(Field<int32_t>(list.Data[k], WeaponMod_Level)) + ")";
        }
        live += " ]";
    }
    Log("SquadMenu: modset: CreateWeapons " + std::string(ok ? "called" : "FAILED") + "; weapons:" + live);
}

void SquadMenu::ProbePowers(const std::string& tag) {
    EngineBridge& eb = EngineBridge::Get();
    APawn* pawn = PawnOf(tag);
    UObject* pm = pawn ? Field<UObject*>(pawn, BioPawn_PowerManager) : nullptr;
    if (!pm) { Log("SquadMenu: powers: no pawn/power manager for '" + tag + "'"); return; }
    auto& list = Field<TArray<UObject*>>(pm, PowerManager_Powers);
    for (int i = 0; list.Data && i < std::min(list.Count, 32); ++i) {
        UObject* pw = list.Data[i];
        if (!pw || !eb.IsA(pw, "SFXPowerCustomActionBase")) continue;
        const int rank = static_cast<int>(Field<float>(pw, PowerAction_Rank));
        auto& costs = Field<TArray<int32_t>>(pw, PowerAction_RankCosts);
        std::string costList;
        for (int k = 0; costs.Data && k < std::min(costs.Count, 8); ++k) costList += " " + std::to_string(costs.Data[k]);
        const int32_t* evo = reinterpret_cast<const int32_t*>(reinterpret_cast<const uint8_t*>(pw) + PowerAction_EvolvedChoices);
        Log("SquadMenu: " + tag + " power '" + Tlk(Field<int32_t>(pw, PowerAction_DisplayName)) + "' (" + eb.Name(eb.ClassOf(pw)) + ") rank " + std::to_string(rank) +
            ", costs" + costList + ", evolutions [" + std::to_string(evo[0]) + std::to_string(evo[1]) + std::to_string(evo[2]) + std::to_string(evo[3]) +
            std::to_string(evo[4]) + std::to_string(evo[5]) + "], icon " + std::to_string(Field<int32_t>(pw, PowerAction_Icon)) + " in " +
            (Field<UObject*>(pw, PowerAction_IconResource) ? eb.FullPath(Field<UObject*>(pw, PowerAction_IconResource)) : std::string("None")) +
            "; desc: " + Clip(Parsed(pw, Field<int32_t>(pw, PowerAction_Description), std::max(0, rank - 1)), 140));
        // v0.18.10 (WORKLIST_2026-10-23 B7.1): the filled text the Abilities tab shows (GetParsedString per rank, as
        // SFXGUI_SquadRecord.PrepEvoDetails does), not the raw string refs and {tokens}
        auto& ranks = Field<TArrayRaw>(pw, PowerAction_Ranks);
        for (int r = 0; ranks.Data && r < std::min(ranks.Count, 8); ++r) {
            const uint8_t* ri = static_cast<const uint8_t*>(ranks.Data) + static_cast<size_t>(r) * RankInfo_Stride;
            auto ref = [&](size_t o) { return *reinterpret_cast<const int32_t*>(ri + o); };
            std::string line = "SquadMenu:   rank " + std::to_string(r + 1);
            if (r < 3) {
                const int32_t n = ref(RankInfo_Evolved1Name) > 0 ? ref(RankInfo_Evolved1Name) : ref(RankInfo_Name);
                const int32_t d = ref(RankInfo_Evolved1Description) > 0 ? ref(RankInfo_Evolved1Description) : ref(RankInfo_Description);
                line += " '" + Parsed(pw, n, r) + "': " + Clip(Parsed(pw, d, r), 110);
            } else {
                line += " | A '" + Parsed(pw, ref(RankInfo_Evolved1Name), r) + "': " + Clip(Parsed(pw, ref(RankInfo_Evolved1Description), r), 90) + " | B '" +
                        Parsed(pw, ref(RankInfo_Evolved2Name), r) + "': " + Clip(Parsed(pw, ref(RankInfo_Evolved2Description), r), 90);
            }
            Log(line);
        }
        Parms::PowerDescription pd{ std::max(0, rank - 1), {}, 0u };
        if (eb.Call(pw, "GetDescription", "SFXPowerCustomActionBase", &pd))
            Log("SquadMenu:   GetDescription(" + std::to_string(pd.nRankIndex) + ") -> " + (pd.ReturnValue ? "" : "(false) ") + Clip(EngineBridge::FStringToUtf8(pd.sDescription), 160));
    }
}

void SquadMenu::ProbeOutfits(const std::string& tag) {
    EngineBridge& eb = EngineBridge::Get();
    UObject* cdo = eb.FindDefaultObject(eb.FindClass("SFXGUIData_TeamSelect"));
    if (!cdo) { Log("SquadMenu: outfits: no SFXGUIData_TeamSelect default"); return; }
    UObject* wi = eb.WorldInfo();
    Parms::ObjectReturn gv{};
    UObject* table = (wi && eb.Call(wi, "GetGlobalVariables", "BioWorldInfo", &gv)) ? static_cast<UObject*>(gv.ReturnValue) : nullptr;
    auto& sets = Field<TArrayRaw>(cdo, TeamSelectData_SelectAppearances);
    int shown = 0;
    for (int i = 0; sets.Data && i < std::min(sets.Count, 256); ++i) {
        const uint8_t* a = static_cast<const uint8_t*>(sets.Data) + static_cast<size_t>(i) * AppearanceSet_Stride;
        const std::string member = eb.FNameToString(*reinterpret_cast<const FNameRaw*>(a + AppearanceSet_MemberTag));
        if (!tag.empty() && Lower(member).find(Lower(tag)) == std::string::npos) continue;
        const FNameRaw label = *reinterpret_cast<const FNameRaw*>(a + AppearanceSet_PlotLabel);
        const int32_t cid = *reinterpret_cast<const int32_t*>(a + AppearanceSet_PlotUnlockCID);
        Parms::CheckConditional cc{ cid, 0, 0u };
        const bool condOk = cid == 0 || (wi && eb.Call(wi, "CheckConditional", "BioWorldInfo", &cc));
        Parms::PlotGetIntByName gi{ label, -1 };
        if (table) eb.Call(table, "GetIntByName", "BioGlobalVariableTable", &gi);
        const auto& desc = *reinterpret_cast<const TArrayRaw*>(a + AppearanceSet_DescriptionText);
        const std::string text = (desc.Data && desc.Count > 0) ? Tlk(*static_cast<const int32_t*>(desc.Data)) : std::string();
        Log("SquadMenu: outfit " + member + " id " + std::to_string(*reinterpret_cast<const int32_t*>(a + AppearanceSet_AppearanceId)) + ": " + eb.FNameToString(label) + " = " +
            std::to_string(*reinterpret_cast<const int32_t*>(a + AppearanceSet_Value)) + " (now " + std::to_string(gi.ReturnValue) + "), unlock CID " + std::to_string(cid) +
            (cid == 0 ? " (none)" : condOk ? (cc.ReturnValue ? " TRUE" : " false") : " (call failed)") + ", image " +
            EngineBridge::FStringToUtf8(*reinterpret_cast<const FStringRaw*>(a + AppearanceSet_AvailableImage)) + ": " + Clip(text, 100));
        ++shown;
    }
    APawn* pawn = PawnOf(tag);
    UObject* mesh = pawn ? Field<UObject*>(pawn, Pawn_Mesh) : nullptr;
    UObject* skel = mesh ? Field<UObject*>(mesh, SkelComp_SkeletalMesh) : nullptr;
    Log("SquadMenu: outfits: " + std::to_string(shown) + " of " + std::to_string(sets.Count) + " appearance sets shown; " +
        (pawn ? eb.NameWithNumber(pawn) + " wears " + (skel ? eb.FullPath(skel) : std::string("?")) : std::string("no pawn")));
}

void SquadMenu::ProbeOutfitSet(const std::string& tag, int id) {
    EngineBridge& eb = EngineBridge::Get();
    UObject* cdo = eb.FindDefaultObject(eb.FindClass("SFXGUIData_TeamSelect"));
    UObject* wi = eb.WorldInfo();
    Parms::ObjectReturn gv{};
    UObject* table = (wi && eb.Call(wi, "GetGlobalVariables", "BioWorldInfo", &gv)) ? static_cast<UObject*>(gv.ReturnValue) : nullptr;
    if (!cdo || !table) { Log("SquadMenu: outfitset: no team select data or plot table"); return; }
    auto& sets = Field<TArrayRaw>(cdo, TeamSelectData_SelectAppearances);
    for (int i = 0; sets.Data && i < sets.Count; ++i) {
        const uint8_t* a = static_cast<const uint8_t*>(sets.Data) + static_cast<size_t>(i) * AppearanceSet_Stride;
        if (*reinterpret_cast<const int32_t*>(a + AppearanceSet_AppearanceId) != id) continue;
        const std::string member = eb.FNameToString(*reinterpret_cast<const FNameRaw*>(a + AppearanceSet_MemberTag));
        if (!tag.empty() && Lower(member).find(Lower(tag)) == std::string::npos) continue;
        Parms::PlotSetIntByName si{ *reinterpret_cast<const FNameRaw*>(a + AppearanceSet_PlotLabel), *reinterpret_cast<const int32_t*>(a + AppearanceSet_Value) };
        const bool ok = eb.Call(table, "SetIntByName", "BioGlobalVariableTable", &si);
        Log("SquadMenu: outfitset " + member + " id " + std::to_string(id) + ": " + eb.FNameToString(si.nmLabel) + " = " + std::to_string(si.nValue) + " " +
            (ok ? "set" : "FAILED") + "; watch the squadmate (a spawned one may only change at its next spawn)");
        return;
    }
    Log("SquadMenu: outfitset: no appearance id " + std::to_string(id) + " for " + tag);
}

void SquadMenu::ProbeTexture(const std::string& path) {
    EngineBridge& eb = EngineBridge::Get();
    UObject* engine = eb.SfxEngine();
    FStr name(path);
    Parms::GetSeekFreeObject g{ name.raw, eb.FindClass("Texture2D"), nullptr };
    const bool ok = engine && eb.Call(engine, "GetSeekFreeObject", "SFXEngine", &g);
    UObject* tex = static_cast<UObject*>(g.ReturnValue);
    Log("SquadMenu: tex " + path + ": " + (!ok ? std::string("call failed") : tex ? eb.FullPath(tex) + " (" + eb.Name(eb.ClassOf(tex)) + ")" : std::string("not found")));
    if (tex && eb.IsA(tex, "Texture2D")) ProbeTextureResource(tex);
}

// v0.18.8 (WORKLIST_2026-10-22b C9, route 1: live textures): where the engine keeps a texture's D3D11 objects. The
// runtime's vtables (Hooks::RefVtables) let the texture's FTextureResource (and one pointer further) be searched for
// objects of those kinds, so nothing unknown is ever called. The answer (offsets, size, format, mips) pins the layout for
// drawing game images in the squad menu with ImGui::Image.
// v0.18.10 (WORKLIST_2026-10-23 B5): the game thread only finds the texture and reads its resource pointer; the search
// and every D3D11 call run on the render thread (000220: making the reference objects here crashed the NVIDIA driver).
void SquadMenu::ProbeTextureResource(UObject* tex) {
    EngineBridge& eb = EngineBridge::Get();
    if (!Hooks::Device()) { Log("SquadMenu: texres: no D3D11 device yet (the overlay hasn't drawn)"); return; }
    uint8_t* res = Field<uint8_t*>(tex, Texture_Resource);
    char head[200];
    snprintf(head, sizeof(head), "SquadMenu: texres %s: %dx%d, resource %p (searched on the render thread)", eb.NameWithNumber(tex).c_str(),
             Field<int32_t>(tex, Texture2D_SizeX), Field<int32_t>(tex, Texture2D_SizeY), static_cast<void*>(res));
    Log(head);
    if (!res || !IsValidReadPtr(res, 0x100)) { Log("SquadMenu: texres: no readable resource (not streamed in? try again in a menu that shows it)"); return; }
    Hooks::QueueRenderTask([res]() {
        void* vtTex = nullptr;
        void* vtSrv = nullptr;
        Hooks::RefVtables(vtTex, vtSrv);
        if (!vtTex || !vtSrv) { Log("SquadMenu: texres: the render thread has no reference objects"); return; }
        if (!IsValidReadPtr(res, 0x100)) { Log("SquadMenu: texres: the resource went away before the render thread looked"); return; }
        auto describe = [&](void* obj, const std::string& where) {
            char line[260];
            if (*reinterpret_cast<void**>(obj) == vtSrv) {
                auto* srv = static_cast<ID3D11ShaderResourceView*>(obj);
                D3D11_SHADER_RESOURCE_VIEW_DESC sd{};
                srv->GetDesc(&sd);
                ID3D11Resource* r = nullptr;
                srv->GetResource(&r);
                D3D11_TEXTURE2D_DESC d{};
                ID3D11Texture2D* t = nullptr;
                if (r && SUCCEEDED(r->QueryInterface(__uuidof(ID3D11Texture2D), reinterpret_cast<void**>(&t)))) { t->GetDesc(&d); t->Release(); }
                if (r) r->Release();
                snprintf(line, sizeof(line), "SquadMenu: texres: SRV at %s (format %d, dimension %d, mips %u from %u; texture %ux%u, %u mips)", where.c_str(),
                         static_cast<int>(sd.Format), static_cast<int>(sd.ViewDimension), sd.Texture2D.MipLevels, sd.Texture2D.MostDetailedMip, d.Width, d.Height, d.MipLevels);
            } else {
                D3D11_TEXTURE2D_DESC d{};
                static_cast<ID3D11Texture2D*>(obj)->GetDesc(&d);
                snprintf(line, sizeof(line), "SquadMenu: texres: Texture2D at %s (%ux%u, %u mips, format %d, bind 0x%X)", where.c_str(), d.Width, d.Height,
                         d.MipLevels, static_cast<int>(d.Format), d.BindFlags);
            }
            Log(line);
        };
        auto isD3D = [&](void* p) { return p && IsValidReadPtr(p, 8) && (*reinterpret_cast<void**>(p) == vtTex || *reinterpret_cast<void**>(p) == vtSrv); };
        int found = 0;
        for (size_t off = 0; off < 0x100 && found < 8; off += 8) {
            void* p = *reinterpret_cast<void**>(res + off);
            char where[64];
            if (isD3D(p)) { snprintf(where, sizeof(where), "resource+0x%zX", off); describe(p, where); ++found; continue; }
            if (!p || !IsValidReadPtr(p, 0x100)) continue;
            for (size_t off2 = 0; off2 < 0x100 && found < 8; off2 += 8) {
                void* q = *reinterpret_cast<void**>(static_cast<uint8_t*>(p) + off2);
                if (!isD3D(q)) continue;
                snprintf(where, sizeof(where), "resource+0x%zX -> +0x%zX", off, off2);
                describe(q, where);
                ++found;
            }
        }
        if (!found) Log("SquadMenu: texres: no D3D11 texture or view within two pointers of the resource (route 2, the PNG cache, then)");
    });
}

void SquadMenu::ProbeAddPower(const std::string& tag, const std::string& path, bool remove) {
    EngineBridge& eb = EngineBridge::Get();
    APawn* pawn = PawnOf(tag);
    UObject* pm = pawn ? Field<UObject*>(pawn, BioPawn_PowerManager) : nullptr;
    UObject* engine = eb.SfxEngine();
    if (!pm || !engine) { Log("SquadMenu: addpower: no pawn/power manager for '" + tag + "'"); return; }
    FStr name(path);
    Parms::GetSeekFreeObject g{ name.raw, eb.FindClass("Class"), nullptr };
    eb.Call(engine, "GetSeekFreeObject", "SFXEngine", &g);
    UObject* cls = static_cast<UObject*>(g.ReturnValue);
    if (!cls) { Log("SquadMenu: addpower: class " + path + " didn't load (missing class or package)"); return; }
    if (remove) {
        Parms::RemovePower r{ cls, 0u };
        const bool ok = eb.Call(pm, "RemovePower", "SFXPowerManager", &r);
        Log("SquadMenu: removepower " + path + " from " + eb.NameWithNumber(pawn) + ": " + (ok ? (r.ReturnValue ? "removed" : "not there") : "call FAILED"));
    } else {
        Parms::AddPower a{ cls, nullptr, {} };
        const bool ok = eb.Call(pm, "AddPower", "SFXPowerManager", &a);
        UObject* pw = static_cast<UObject*>(a.ReturnValue);
        Log("SquadMenu: addpower " + path + " to " + eb.NameWithNumber(pawn) + ": " + (!ok ? std::string("call FAILED") : pw ? "added " + eb.NameWithNumber(pw) +
            " '" + Tlk(Field<int32_t>(pw, PowerAction_DisplayName)) + "' id " + std::to_string(Field<int32_t>(pw, PowerAction_PowerCustomActionID)) +
            ", rank " + std::to_string(static_cast<int>(Field<float>(pw, PowerAction_Rank))) : std::string("refused (None: already there, or id 0)")));
    }
    auto& list = Field<TArray<UObject*>>(pm, PowerManager_Powers);
    std::string names;
    for (int i = 0; list.Data && i < std::min(list.Count, 32); ++i)
        if (list.Data[i]) names += " " + eb.FNameToString(Field<FNameRaw>(list.Data[i], PowerAction_PowerName));
    Log("SquadMenu: " + eb.NameWithNumber(pawn) + " powers now:" + names);
}

// v0.18.8 (WORKLIST_2026-10-22b C5, probe 6 failed: powers added with addpower were gone after a reload, the points
// spent on them not): FHenchmanSaveRecord.Powers in the engine's records (what the next save writes) and in the current
// save object (what the last load read). Run it after addpower, after a QuickSave, and after the reload.
void SquadMenu::ProbePowerRecord(const std::string& tag) {
    EngineBridge& eb = EngineBridge::Get();
    auto dump = [&](const char* where, uint8_t* rec) {
        if (!rec) { Log(std::string("SquadMenu: powerrecord ") + tag + " (" + where + "): no record"); return; }
        const auto& pw = *reinterpret_cast<const TArrayRaw*>(rec + HenchmanRecord_Powers);
        std::string list;
        for (int i = 0; pw.Data && i < std::min(pw.Count, 24); ++i) {
            const uint8_t* e = static_cast<const uint8_t*>(pw.Data) + static_cast<size_t>(i) * PowerRecord_Stride;
            char rank[16];
            snprintf(rank, sizeof(rank), "%.0f", *reinterpret_cast<const float*>(e + PowerRecord_Rank));
            list += " " + eb.FNameToString(*reinterpret_cast<const FNameRaw*>(e + PowerRecord_Name)) + "=" +
                    eb.FNameToString(*reinterpret_cast<const FNameRaw*>(e + PowerRecord_ClassName)) + "@" + rank;
        }
        Log(std::string("SquadMenu: powerrecord ") + tag + " (" + where + "): " + std::to_string(pw.Data ? pw.Count : 0) + " powers," + list +
            "; points " + std::to_string(Field<int32_t>(rec, HenchmanRecord_TalentPoints)));
    };
    dump("engine records", SquadLoadout::Get().EngineRecord(tag));
    uint8_t* saved = nullptr;
    if (UObject* save = eb.CurrentSaveGame()) {
        auto& recs = Field<TArray<uint8_t>>(save, SaveGame_HenchmanRecords);
        for (int i = 0; recs.Data && i < std::min(recs.Count, 32) && !saved; ++i) {
            uint8_t* r = recs.Data + static_cast<size_t>(i) * HenchmanRecord_Stride;
            if (Lower(eb.FNameToString(Field<FNameRaw>(r, HenchmanRecord_Tag))) == Lower(tag)) saved = r;
        }
    }
    dump("the current save object", saved);
}

void SquadMenu::ProbeCheat(const std::string& args) {
    EngineBridge& eb = EngineBridge::Get();
    UObject* pc = eb.PC();
    // v0.18.6: `menuprobe cheat drop` takes the controller's cheat manager away (row M4b: mods without one)
    if (args == "drop" && pc) { Field<UObject*>(pc, PC_CheatManager) = nullptr; Log("SquadMenu: cheat manager dropped (until the next world or the console's EnableCheats)"); }
    UObject* cheat = pc ? Field<UObject*>(pc, PC_CheatManager) : nullptr;
    Log("SquadMenu: cheat manager: " + (cheat ? eb.FullPath(cheat) + " (" + eb.Name(eb.ClassOf(cheat)) + ")" : std::string("None")));
}

// ===============================================================================================================
// v0.18.5 (WORKLIST_2026-10-20c S1-S4): the menu itself. Tick (game thread) holds the squadmate still while the menu is
// open, closes it when it can't be used, and refreshes the view twice a second; the render thread draws View().
// ===============================================================================================================
namespace {
const char* kBiotic[] = { "Warp", "Throw", "Lift", "Singularity", "Pull", "Shockwave", "Reave", "Stasis", "Barrier", "Charge", "Nova",
                          "Dominate", "Slam", "Flare", "Annihilation", "Dark" };
const char* kTech[] = { "Overload", "Incinerate", "Cryo", "Sabotage", "Drone", "Turret", "Hacking", "Decoy", "TechArmor", "EnergyDrain",
                        "DefenseMatrix", "ProximityMine", "Defense", "Siphon", "Blade" };
int PowerKind(const std::string& power) {
    for (const char* k : kBiotic) if (power.find(k) != std::string::npos) return 1;
    for (const char* k : kTech) if (power.find(k) != std::string::npos) return 2;
    return 0;
}
}

void SquadMenu::Initialize() {
    NetManager& net = NetManager::Get();
    net.RegisterHandler(PacketType::WeaponModRequest, [this](uint8_t slot, const uint8_t* d, size_t) {
        if (!NetManager::Get().IsHost()) return;
        WeaponModRequestPacket p; memcpy(&p, d, sizeof(p));
        HandleModRequest(slot, p);
    });
    net.RegisterHandler(PacketType::WeaponModResult, [this](uint8_t, const uint8_t* d, size_t) {
        if (!NetManager::Get().IsClient()) return;
        WeaponModResultPacket p; memcpy(&p, d, sizeof(p));
        HandleModResult(p);
    });
    net.RegisterHandler(PacketType::OutfitRequest, [this](uint8_t slot, const uint8_t* d, size_t) {
        if (!NetManager::Get().IsHost()) return;
        OutfitRequestPacket p; memcpy(&p, d, sizeof(p));
        HandleOutfitRequest(slot, p);
    });
    net.RegisterHandler(PacketType::OutfitResult, [this](uint8_t, const uint8_t* d, size_t) {
        if (!NetManager::Get().IsClient()) return;
        OutfitResultPacket p; memcpy(&p, d, sizeof(p));
        HandleOutfitResult(p);
    });
}

void SquadMenu::OnSessionEnded() {
    GameState::Get().squadMenuOpen.store(false);
    if (m_locked) { EngineBridge::Get().SetInputLocked(false); m_locked = false; }
    m_wasOpen = false;
    m_clientOutfits.clear();
    m_gearStatus.clear();
    m_gearStatusGroup = -1;
    m_outfitStatus.clear();
    std::lock_guard<std::mutex> lk(m_viewMu);
    m_view = SquadMenuView{};
}

SquadMenuView SquadMenu::View() const {
    std::lock_guard<std::mutex> lk(m_viewMu);
    return m_view;
}

std::string SquadMenu::MyTag() const {
    const SquadmateInfo* info = GetSquadmateInfo(SquadManager::Get().ClaimOf(NetManager::Get().MySlot()));
    return info && info->tags[0] ? info->tags[0] : "";
}

// "" when the menu can be used; hardClose: it closes (a scene, a conversation, a lend, no session).
std::string SquadMenu::Unusable(bool* hardClose) {
    EngineBridge& eb = EngineBridge::Get();
    NetManager& net = NetManager::Get();
    *hardClose = false;
    if (!net.IsClient() || !net.IsHandshaken()) { *hardClose = true; return "the menu is for co-op players in a session"; }
    if (!eb.InGame() || !eb.WorldSettled()) { *hardClose = true; return "loading"; }
    if (SquadManager::Get().ClientLent()) { *hardClose = true; return "the story is using your squadmate"; }
    if (WorldSync::Get().HostInCinematic() || WorldSync::Get().RemoteDialogue().active) { *hardClose = true; return "not during a cutscene or conversation"; }
    const int mode = eb.CurrentGameMode();
    // v0.18.74 (user decision 6 Nov, QA review O7): at the mission launch our own squad screen is up (covered) while the host
    // picks; the menu stays usable there, so a co-op player can spend its squadmate's talent points through the host
    bool launch = MissionIntro::Get().ClientIntroBusy();
    // v0.18.76 (QA 000810: our own game opened squad selection when it followed the host's level, with no co-op intro): our own
    // squad screen being up counts too (checked once a second: a GObjects scan)
    if (mode != 0 && !launch) {
        const double now = EngineBridge::NowMs();
        if (now - m_squadScreenCheckMs > 1000.0) { m_squadScreenCheckMs = now; m_squadScreenUp = MissionIntro::Get().SquadScreenUp(); }
        launch = m_squadScreenUp;
    }
    if (mode != 0 && !launch) { *hardClose = true; return "not while another screen, a conversation or a cutscene is up"; }
    if (eb.InMission()) {
        UObject* gri = eb.WorldInfo() ? Field<UObject*>(eb.WorldInfo(), WorldInfo_GRI) : nullptr;
        Parms::BoolReturn c{};
        if (gri && eb.IsLiveObject(gri) && eb.IsA(gri, "SFXGRI") && eb.Call(gri, "InCombat", "SFXGRI", &c) && c.ReturnValue)
            return "not during combat (in missions, the menu works outside fights)";
    }
    return "";
}

void SquadMenu::Tick() {
    EngineBridge& eb = EngineBridge::Get();
    GameState& gs = GameState::Get();
    const double now = EngineBridge::NowMs();
    if (eb.WorldEpoch() != m_cacheEpoch) { m_cacheEpoch = eb.WorldEpoch(); m_weaponCache.clear(); m_modCache.clear(); m_powerCache.clear(); }
    // v0.18.77 (user decision 6 Nov: gamepad): the pad opens and closes the menu on a client, as its key does. v0.18.84 (user
    // decision 7 Nov: Back + Start opened the game's pause menu in the 6 Nov session): Back held 0.7 s with no other button,
    // toggled when it is let go (ME3 QA: players hold Back while they read the replies, then vote); a hold that takes another
    // button at any point (Back + A..Y votes, Back + D-pad) doesn't count
    if (Gamepad::Get().Down(PadCombo::kBack)) {
        if (m_backSinceMs <= 0) { m_backSinceMs = now; m_backSpoiled = false; }
        if (!PadCombo::OnlyBack()) m_backSpoiled = true;
    } else if (m_backSinceMs > 0) {
        const double held = now - m_backSinceMs;
        m_backSinceMs = 0;
        if (!m_backSpoiled && held >= PadCombo::kSquadMenuHoldMs && NetManager::Get().IsClient()) {
            gs.squadMenuOpen.store(!gs.squadMenuOpen.load());
            Log("SquadMenu: Back held " + std::to_string(static_cast<int>(held)) + " ms alone and let go: the menu " + (gs.squadMenuOpen.load() ? "opens" : "closes"));
        }
    }
    const bool open = gs.squadMenuOpen.load();
    if (open != m_wasOpen) {
        m_wasOpen = open;
        if (open) {
            m_nextRefreshMs = 0;
            if (!eb.InputLockedByUs()) { eb.SetInputLocked(true); m_locked = true; }
            SquadLoadout::Get().RequestState();
            Log("SquadMenu: opened (tab " + std::to_string(gs.squadMenuTab.load()) + ")");
            gs.SetStatus("Your squadmate is standing still while the menu is open.");
        } else {
            if (m_locked) { eb.SetInputLocked(false); m_locked = false; }
            Log("SquadMenu: closed");
        }
    }
    if (!open) return;
    if (m_locked && !eb.InputLockedByUs()) eb.SetInputLocked(true);   // a new controller (world change): hold it again
    bool hard = false;
    const std::string why = Unusable(&hard);
    if (hard) {
        gs.squadMenuOpen.store(false);
        gs.SetStatus("Squad menu closed: " + why + ".");
        return;
    }
    if (now < m_nextRefreshMs) return;
    m_nextRefreshMs = now + 500.0;
    Refresh(why);
}

const SquadMenu::WeaponText* SquadMenu::CachedWeapon(UClass* cls) {
    if (!cls) return nullptr;
    auto it = m_weaponCache.find(cls);
    if (it != m_weaponCache.end()) return &it->second;
    WeaponText t;
    if (!WeaponTextOf(cls, 1, t)) return nullptr;
    return &m_weaponCache.emplace(cls, std::move(t)).first->second;
}

const SquadMenu::ModText* SquadMenu::CachedMod(const std::string& path) {
    auto it = m_modCache.find(Lower(path));
    if (it != m_modCache.end()) return &it->second;
    ModText t;
    if (!ModTextOf(path, t)) return nullptr;
    return &m_modCache.emplace(Lower(path), std::move(t)).first->second;
}

void SquadMenu::Refresh(const std::string& why) {
    EngineBridge& eb = EngineBridge::Get();
    SquadManager& sm = SquadManager::Get();
    SquadMenuView v;
    v.valid = true;
    v.why = why;
    const SquadmateID claim = sm.ClaimOf(NetManager::Get().MySlot());
    const SquadmateInfo* info = GetSquadmateInfo(claim);
    const std::string tag = MyTag();
    v.shepard = !info || tag.empty();
    v.squad = info ? info->name : "Shepard";
    v.usable = why.empty() && !v.shepard;
    if (v.shepard && why.empty()) v.why = "claim a squadmate first (overlay -> Squad): you play the fallback Shepard";
    uint8_t* rec = v.shepard ? nullptr : SquadLoadout::Get().EngineRecord(tag);
    if (rec) v.level = Field<int32_t>(rec, HenchmanRecord_CharacterLevel);
    APawn* pawn = sm.PossessedPawn();
    if (!pawn && !v.shepard) pawn = sm.FindCompanion(claim);
    if (pawn && eb.IsLiveObject(pawn) && eb.IsA(pawn, "BioPawn")) v.points = Field<int32_t>(pawn, BioPawn_TalentPoints);
    else if (rec) v.points = Field<int32_t>(rec, HenchmanRecord_TalentPoints);

    // S2 gear: the host's loadout state (owned weapons per allowed group) + the classes' own text, and the current mods
    std::vector<LoadoutGroupRow> rows;
    std::string squad, status;
    SquadLoadout::Get().Fill(rows, squad, status);
    v.gearStatus = !m_gearStatus.empty() ? m_gearStatus : status;
    v.gearStatusGroup = !m_gearStatus.empty() ? m_gearStatusGroup : -1;
    for (const LoadoutGroupRow& r : rows) {
        MenuGroup g;
        g.group = r.group;
        g.groupName = r.group >= 0 && r.group < kLoadoutGroups ? kGroups[r.group] : "?";
        g.current = r.current;
        if (g.current.empty() && rec) {
            const std::string cur = eb.FNameToString(Field<FNameRaw>(rec, HenchmanRecord_LoadoutWeapons + static_cast<size_t>(r.group) * sizeof(FNameRaw)));
            if (!cur.empty() && Lower(cur) != "none") g.current = cur;
        }
        std::vector<std::string> names;
        if (!g.current.empty()) names.push_back(g.current);
        for (const std::string& o : r.options)   // the same weapon may come with or without its package
            if (std::none_of(names.begin(), names.end(), [&](const std::string& n) { return Bare(n) == Bare(o); })) names.push_back(o);
        UClass* curCls = nullptr;
        for (const std::string& n : names) {
            MenuWeapon w;
            w.loadoutName = n;
            w.current = Bare(n) == Bare(g.current);
            UClass* cls = ClassOfLoadoutName(n, nullptr, nullptr);
            const WeaponText* t = CachedWeapon(cls);
            w.loaded = t != nullptr;
            w.name = t && !t->name.empty() ? t->name : SquadLoadout::ShortWeaponName(n);
            if (t) { w.type = t->type; w.shortDesc = t->shortDesc; w.longDesc = t->longDesc; w.image = t->image;
                     w.damage = t->damage; w.rateOfFire = t->rateOfFire; w.magSize = t->magSize; w.weight = t->weight; }
            if (w.current) curCls = cls;
            g.weapons.push_back(std::move(w));
        }
        if (const WeaponText* t = CachedWeapon(curCls)) {
            g.maxMods = std::max(0, std::min(2, t->maxMods > 0 ? t->maxMods : 2));
            for (const std::string& path : t->mods) {
                const ModText* mt = CachedMod(path);
                if (!mt) continue;
                MenuMod m;
                m.path = path; m.name = mt->name.empty() ? path : mt->name; m.desc = mt->desc;
                m.category = mt->category; m.level = mt->level; m.unlocked = mt->unlocked;
                g.mods.push_back(std::move(m));
            }
            bool hasRecord = false;
            if (rec) RecordMods(rec, curCls, g.currentMods, &hasRecord);
            g.defaultMods = !hasRecord;
            // no record yet: the mods the game put on the weapon itself (ApplyAppropriateModsIfNoneExist)
            UObject* inv = !hasRecord && pawn && eb.IsLiveObject(pawn) ? Field<UObject*>(pawn, Pawn_InvManager) : nullptr;
            UObject* item = inv ? Field<UObject*>(inv, InvManager_InventoryChain) : nullptr;
            for (int guard = 0; item && guard < 16; ++guard, item = Field<UObject*>(item, Inventory_Next)) {
                if (eb.ClassOf(item) != curCls) continue;
                auto& modules = Field<TArray<UObject*>>(item, Actor_Modules);
                int k = 0;
                for (int i = 0; modules.Data && i < modules.Count; ++i) {
                    UObject* m = modules.Data[i];
                    if (!m || !eb.IsA(m, "SFXModule_WeaponModManager")) continue;
                    auto& mods = Field<TArray<UObject*>>(m, ModManager_WeaponMods);
                    for (int j = 0; mods.Data && j < mods.Count && k < 2; ++j)
                        if (mods.Data[j]) g.currentMods[k++] = eb.FullPath(eb.ClassOf(mods.Data[j]));
                }
                break;
            }
        }
        v.groups.push_back(std::move(g));
    }

    // S3 abilities: our squadmate's powers with the game's text and rank track; costs from SquadUpgrade
    std::vector<SquadPowerRow> powerRows;
    int points = -1;
    std::string upStatus;
    SquadUpgrade::Get().Fill(powerRows, points, upStatus);
    v.powerStatus = upStatus;
    UObject* pm = pawn && eb.IsLiveObject(pawn) ? Field<UObject*>(pawn, BioPawn_PowerManager) : nullptr;
    TArray<UObject*>* list = pm ? &Field<TArray<UObject*>>(pm, PowerManager_Powers) : nullptr;
    for (int i = 0; list && list->Data && i < std::min(list->Count, 32); ++i) {
        UObject* pw = list->Data[i];
        if (!pw || !eb.IsLiveObject(pw) || !eb.IsA(pw, "SFXPowerCustomActionBase")) continue;
        MenuPower mp;
        mp.power = eb.FNameToString(Field<FNameRaw>(pw, PowerAction_PowerName));
        mp.rank = static_cast<int>(Field<float>(pw, PowerAction_Rank));
        mp.icon = Field<int32_t>(pw, PowerAction_Icon);
        mp.kind = PowerKind(mp.power);
        mp.passive = mp.power.find("Passive") != std::string::npos;
        const int32_t* evo = reinterpret_cast<const int32_t*>(reinterpret_cast<const uint8_t*>(pw) + PowerAction_EvolvedChoices);
        for (int k = 0; k < 6; ++k) mp.evolved[k] = evo[k];
        for (const SquadPowerRow& r : powerRows) if (r.power == mp.power) { mp.nextCost = r.nextCost; break; }
        // the text: the game's own, with its {tokens} filled for each rank (GetParsedString), once per rank state.
        // LE keeps a rank's text in the Evolved1 pair of RankInfo2 (Name/Description are empty); ranks 4-6 add the
        // Evolved2 pair (000140 powers probe).
        PowerText& pt = m_powerCache[pw];
        if (pt.rank != mp.rank || memcmp(pt.evo, mp.evolved, sizeof(pt.evo)) != 0) {
            pt.rank = mp.rank;
            memcpy(pt.evo, mp.evolved, sizeof(pt.evo));
            pt.name = Tlk(Field<int32_t>(pw, PowerAction_DisplayName));
            pt.desc = Parsed(pw, Field<int32_t>(pw, PowerAction_Description), std::max(0, mp.rank - 1));
            pt.ranks.clear();
            auto& ranks = Field<TArrayRaw>(pw, PowerAction_Ranks);
            for (int r = 0; ranks.Data && r < std::min(ranks.Count, 6); ++r) {
                const uint8_t* ri = static_cast<const uint8_t*>(ranks.Data) + static_cast<size_t>(r) * RankInfo_Stride;
                auto ref = [&](size_t o) { return *reinterpret_cast<const int32_t*>(ri + o); };
                MenuRank mr;
                if (r < 3) {
                    mr.name = Parsed(pw, ref(RankInfo_Evolved1Name) > 0 ? ref(RankInfo_Evolved1Name) : ref(RankInfo_Name), r);
                    mr.desc = Parsed(pw, ref(RankInfo_Evolved1Description) > 0 ? ref(RankInfo_Evolved1Description) : ref(RankInfo_Description), r);
                } else {
                    mr.evo1Name = Parsed(pw, ref(RankInfo_Evolved1Name), r);
                    mr.evo1Desc = Parsed(pw, ref(RankInfo_Evolved1Description), r);
                    mr.evo2Name = Parsed(pw, ref(RankInfo_Evolved2Name), r);
                    mr.evo2Desc = Parsed(pw, ref(RankInfo_Evolved2Description), r);
                    // H2.4 (WORKLIST_2026-10-22b): Concussive Shot's rank 4 B has string 190917, which resolved to nothing
                    // on Runt: name the option from its own text rather than "Evolution B", and log the string once.
                    auto fallback = [&](std::string& name, const std::string& desc, size_t field, const char* letter) {
                        if (!name.empty()) return;
                        name = UiString(ref(field));   // v0.18.17 (M7): the squad screen's own lookup
                        if (!name.empty()) {
                            if (m_missingText.insert(std::to_string(ref(field))).second)
                                Log("SquadMenu: " + mp.power + " rank " + std::to_string(r + 1) + " option " + letter + ": string " +
                                    std::to_string(ref(field)) + " came from GetUIString only: '" + Clip(name, 60) + "'");
                            return;
                        }
                        size_t cut = desc.find_first_of(".:\n");
                        name = desc.substr(0, std::min<size_t>(cut == std::string::npos ? desc.size() : cut, 40));
                        if (name.empty()) name = std::string("Evolution ") + letter;
                        // v0.18.18 (WORKLIST_2026-10-25c N5.1): say what the button shows instead
                        if (m_missingText.insert(std::to_string(ref(field))).second)
                            Log("SquadMenu: " + mp.power + " rank " + std::to_string(r + 1) + " option " + letter + ": string " +
                                std::to_string(ref(field)) + " has no text here (GetParsedString, the TLK and GetUIString all empty); the button shows " +
                                (desc.empty() ? "'" + name + "'" : "its description's first words: '" + name + "'"));
                    };
                    fallback(mr.evo1Name, mr.evo1Desc, RankInfo_Evolved1Name, "A");
                    fallback(mr.evo2Name, mr.evo2Desc, RankInfo_Evolved2Name, "B");
                }
                pt.ranks.push_back(std::move(mr));
            }
        }
        mp.name = !pt.name.empty() ? pt.name : (mp.power.rfind("SFXPower_", 0) == 0 ? mp.power.substr(9) : mp.power);
        mp.desc = pt.desc;
        mp.ranks = pt.ranks;
        v.powers.push_back(std::move(mp));
    }
    // v0.21.131 (me3-qa 003537): no pawn here (the launch's squad selection): the rows SquadUpgrade read from its save record
    if (!pm && !v.shepard && !powerRows.empty()) {
        for (const SquadPowerRow& r : powerRows) {
            MenuPower mp;
            mp.power = r.power;
            mp.name = r.label;
            mp.rank = r.rank;
            mp.nextCost = r.nextCost;
            mp.passive = r.passive;
            SquadUpgrade::RecordEvolved(rec, r.power, mp.evolved);
            for (int k = 0; k < 6; ++k) {
                MenuRank mr;
                if (k >= 3) { mr.evo1Name = "Rank " + std::to_string(k + 1) + " A"; mr.evo2Name = "Rank " + std::to_string(k + 1) + " B"; }
                mp.ranks.push_back(mr);
            }
            v.powers.push_back(std::move(mp));
        }
        if (v.powerStatus.empty()) v.powerStatus = "your squadmate's saved ranks (its full rank text shows in a mission)";
    }
    else if (!pm && !v.shepard) v.powerStatus = "your squadmate isn't in this area (its powers show where it is)";
    if (!v.shepard) ExtraPowers::Get().FillView(pawn, v);   // v0.18.10 (B4 / S6)

    // S4 outfits: the game's appearance sets for our squadmate; unlocked through the plot conditional (our plot mirrors the host's)
    v.outfitStatus = m_outfitStatus;
    UObject* cdo = v.shepard ? nullptr : eb.FindDefaultObject(eb.FindClass("SFXGUIData_TeamSelect"));
    UObject* wi = eb.WorldInfo();
    Parms::ObjectReturn gv{};
    UObject* table = (wi && eb.Call(wi, "GetGlobalVariables", "BioWorldInfo", &gv)) ? static_cast<UObject*>(gv.ReturnValue) : nullptr;
    TArrayRaw* sets = cdo ? &Field<TArrayRaw>(cdo, TeamSelectData_SelectAppearances) : nullptr;
    for (int i = 0; sets && sets->Data && i < std::min(sets->Count, 256); ++i) {
        const uint8_t* a = static_cast<const uint8_t*>(sets->Data) + static_cast<size_t>(i) * AppearanceSet_Stride;
        if (Lower(eb.FNameToString(*reinterpret_cast<const FNameRaw*>(a + AppearanceSet_MemberTag))) != Lower(tag)) continue;
        MenuOutfit o;
        o.id = *reinterpret_cast<const int32_t*>(a + AppearanceSet_AppearanceId);
        o.value = *reinterpret_cast<const int32_t*>(a + AppearanceSet_Value);
        const auto& desc = *reinterpret_cast<const TArrayRaw*>(a + AppearanceSet_DescriptionText);
        const auto& tok0 = *reinterpret_cast<const TArrayRaw*>(a + AppearanceSet_CustomToken0);
        // the bonus lines carry <CUSTOMn> tokens; the game's screen (SFXGUI_TeamSelect.GetAppearanceBonus) fills <CUSTOM0>
        // from CustomToken0[line] ("+25% Shields"). Other tokens are dropped with their sign and percent.
        std::string bonus;
        for (int k = 0; desc.Data && k < std::min(desc.Count, 4); ++k) {
            std::string t = Tlk(static_cast<const int32_t*>(desc.Data)[k]);
            const bool haveTok = tok0.Data && k < tok0.Count;
            const std::string tok = haveTok ? std::to_string(static_cast<const int32_t*>(tok0.Data)[k]) : std::string();
            for (size_t at; (at = t.find("<CUSTOM")) != std::string::npos;) {
                const size_t end = t.find('>', at);
                size_t from = at, to = end == std::string::npos ? t.size() : end + 1;
                if (haveTok && t.compare(at, 9, "<CUSTOM0>") == 0) { t.replace(at, to - at, tok); continue; }
                if (from > 0 && t[from - 1] == '+') --from;
                if (to < t.size() && t[to] == '%') ++to;
                t.erase(from, to - from);
            }
            while (!t.empty() && (t.back() == ' ' || t.back() == ':')) t.pop_back();
            if (!t.empty() && t[0] != '$') bonus += (bonus.empty() ? "" : ", ") + t;
        }
        // H2.4: the game's screen names none (picture and bonus only): value 0 is the default look
        o.text = (o.value == 0 ? std::string("Default") : "Alternate " + std::to_string(o.value)) + (bonus.empty() ? "" : "\n" + bonus);
        o.image = EngineBridge::FStringToUtf8(*reinterpret_cast<const FStringRaw*>(a + AppearanceSet_AvailableImage));
        Parms::PlotGetIntByName gi{ *reinterpret_cast<const FNameRaw*>(a + AppearanceSet_PlotLabel), -1 };
        if (table) eb.Call(table, "GetIntByName", "BioGlobalVariableTable", &gi);
        o.current = gi.ReturnValue == o.value;
        const int32_t cid = *reinterpret_cast<const int32_t*>(a + AppearanceSet_PlotUnlockCID);
        Parms::CheckConditional cc{ cid, 0, 0u };
        o.unlocked = cid == 0 || (wi && eb.Call(wi, "CheckConditional", "BioWorldInfo", &cc) && cc.ReturnValue);
        v.outfits.push_back(std::move(o));
    }
    std::lock_guard<std::mutex> lk(m_viewMu);
    m_view = std::move(v);
}

// ---------------------------------------------------------------------------------------------------------------
// S2 mods: the record (host and client) and the request path
// ---------------------------------------------------------------------------------------------------------------
// The squadmate's mod record for that weapon class (HenchmanRecords[i].WeaponMods): its two mods, if it has one.
bool SquadMenu::RecordMods(uint8_t* rec, UClass* weaponClass, std::string out[2], bool* hasRecord) {
    EngineBridge& eb = EngineBridge::Get();
    out[0].clear(); out[1].clear();
    if (hasRecord) *hasRecord = false;
    if (!rec || !weaponClass) return false;
    const std::string want = Lower(eb.FullPath(weaponClass));
    auto& wm = Field<TArrayRaw>(rec, HenchmanRecord_WeaponMods);
    for (int i = 0; wm.Data && i < std::min(wm.Count, 64); ++i) {
        uint8_t* r = static_cast<uint8_t*>(wm.Data) + static_cast<size_t>(i) * WeaponModRecord_Stride;
        if (Lower(eb.FNameToString(Field<FNameRaw>(r, WeaponModRecord_WeaponClass))) != want) continue;
        if (hasRecord) *hasRecord = true;
        auto& names = Field<TArrayRaw>(r, WeaponModRecord_Names);
        for (int k = 0; names.Data && k < std::min(names.Count, 2); ++k) out[k] = eb.FNameToString(static_cast<FNameRaw*>(names.Data)[k]);
        return true;
    }
    return false;
}

// What SFXGUIExt_WeaponMods.SaveWeaponMods writes, with names (and engine memory) from the cheat manager's ToggleWeaponMod
// on a dummy record (probes 000137-000142); the old name array stays allocated (a few bytes).
bool SquadMenu::WriteModRecord(uint8_t* rec, UClass* weaponClass, const std::vector<std::string>& mods, std::string& why) {
    EngineBridge& eb = EngineBridge::Get();
    FNameRaw weaponName{};
    if (!rec || !weaponClass) { why = "no record or weapon"; return false; }
    if (!eb.FindName(eb.FullPath(weaponClass).c_str(), weaponName)) { why = "the weapon's name isn't known here yet"; return false; }
    TArrayRaw names{ nullptr, 0, 0 };
    std::string how;
    if (!mods.empty() && !CheatNameArray(mods, names, how)) { why = "mod names: " + how; return false; }
    auto& wm = Field<TArrayRaw>(rec, HenchmanRecord_WeaponMods);
    uint8_t* entry = nullptr;
    for (int i = 0; wm.Data && i < wm.Count; ++i) {
        uint8_t* r = static_cast<uint8_t*>(wm.Data) + static_cast<size_t>(i) * WeaponModRecord_Stride;
        if (memcmp(&Field<FNameRaw>(r, WeaponModRecord_WeaponClass), &weaponName, sizeof(FNameRaw)) == 0) { entry = r; break; }
    }
    if (!entry) {
        if (wm.Count >= wm.Max) {
            WeaponText wt;
            WeaponTextOf(weaponClass, 1, wt);
            std::vector<std::string> any;
            for (const std::string& m : wt.mods) if (any.size() < static_cast<size_t>(3 * (wm.Count + 1))) any.push_back(m);
            TArrayRaw mem{ nullptr, 0, 0 };
            if (any.size() < static_cast<size_t>(3 * (wm.Count + 1)) || !CheatNameArray(any, mem, how) ||
                static_cast<size_t>(mem.Max) * sizeof(FNameRaw) < static_cast<size_t>(wm.Count + 1) * WeaponModRecord_Stride) {
                why = "no room for a new mod record (" + how + ")";
                return false;
            }
            if (wm.Data && wm.Count) memcpy(mem.Data, wm.Data, static_cast<size_t>(wm.Count) * WeaponModRecord_Stride);
            wm.Data = mem.Data;
            wm.Max = static_cast<int32_t>((static_cast<size_t>(mem.Max) * sizeof(FNameRaw)) / WeaponModRecord_Stride);
        }
        entry = static_cast<uint8_t*>(wm.Data) + static_cast<size_t>(wm.Count) * WeaponModRecord_Stride;
        memset(entry, 0, WeaponModRecord_Stride);
        Field<FNameRaw>(entry, WeaponModRecord_WeaponClass) = weaponName;
        ++wm.Count;
    }
    auto& slot = Field<TArrayRaw>(entry, WeaponModRecord_Names);
    if (mods.empty()) slot.Count = 0;
    else slot = names;
    return true;
}

void SquadMenu::RequestMods(int group, const std::string& weapon, const std::string& mod1, const std::string& mod2) {
    NetManager& net = NetManager::Get();
    if (!net.IsClient()) return;
    WeaponModRequestPacket p{};
    p.group = static_cast<uint8_t>(std::max(0, std::min(group, kLoadoutGroups - 1)));
    CopyToField(p.weapon, weapon);
    CopyToField(p.mod[0], mod1);
    CopyToField(p.mod[1], mod2);
    net.SendToHost(CH_LOBBY, p, true);
    m_gearStatus = "Asked the host for those mods...";
    m_gearStatusGroup = p.group;
    Log("SquadMenu: asked the host for mods on " + weapon + ": " + (mod1.empty() ? "none" : mod1) + (mod2.empty() ? "" : ", " + mod2));
}

void SquadMenu::HandleModRequest(uint8_t slot, const WeaponModRequestPacket& in) {
    EngineBridge& eb = EngineBridge::Get();
    SquadManager& sm = SquadManager::Get();
    SquadLoadout& sl = SquadLoadout::Get();
    if (slot == 0 || slot >= kMaxPlayers) return;
    WeaponModResultPacket r{};
    r.squadmate = sm.ClaimOf(slot);
    r.group = in.group;
    memcpy(r.weapon, in.weapon, sizeof(r.weapon));
    r.weapon[sizeof(r.weapon) - 1] = 0;
    std::string why;
    const std::string weapon = SafeString(in.weapon);
    std::vector<std::string> mods;
    for (int k = 0; k < 2; ++k) { const std::string m = SafeString(in.mod[k]); if (!m.empty()) mods.push_back(m); }
    const SquadmateInfo* info = GetSquadmateInfo(r.squadmate);
    uint8_t* rec = info ? sl.EngineRecord(info->tags[0]) : nullptr;
    int group = -1;
    FNameRaw loadoutName{};
    UClass* cls = ClassOfLoadoutName(weapon, &group, &loadoutName);
    const WeaponText* t = CachedWeapon(cls);
    sl.RefreshOwned();
    if (!info || !rec) why = "no squadmate claimed";
    else if (in.group >= kLoadoutGroups || !sl.GroupAllowed(Field<FNameRaw>(rec, HenchmanRecord_Tag), in.group)) why = "your squadmate can't use that kind of weapon";
    else if (!cls || !t || group != in.group) why = "that weapon isn't loaded in this area";
    else if (!sl.Owned(eb.FNameToString(loadoutName), in.group)) why = "Shepard doesn't own that weapon";
    else if (static_cast<int>(mods.size()) > std::max(0, std::min(2, t->maxMods > 0 ? t->maxMods : 2))) why = "too many mods for that weapon";
    std::vector<int> categories;
    for (const std::string& m : mods) {
        if (!why.empty()) break;
        const bool allowed = std::any_of(t->mods.begin(), t->mods.end(), [&](const std::string& a) { return Lower(a) == Lower(m); });
        const ModText* mt = allowed ? CachedMod(m) : nullptr;
        if (!allowed) why = "that mod doesn't fit this weapon";
        else if (!mt || !mt->unlocked) why = "that mod isn't unlocked yet";
        else if (std::find(categories.begin(), categories.end(), mt->category) != categories.end()) why = "one mod of each kind";
        else categories.push_back(mt->category);
    }
    if (why.empty() && !WriteModRecord(rec, cls, mods, why)) {}
    if (why.empty()) {
        APawn* pawn = sm.FindCompanion(r.squadmate);
        if (pawn && eb.IsA(pawn, "SFXPawn_Henchman")) {
            Parms::CreateWeapons cw{ nullptr, 0u };
            eb.Call(pawn, "CreateWeapons", "SFXPawn_Henchman", &cw);
        }
        for (int k = 0; k < 2; ++k) memcpy(r.mod[k], in.mod[k], sizeof(r.mod[k])), r.mod[k][sizeof(r.mod[k]) - 1] = 0;
    }
    r.result = why.empty() ? kMenuResultOk : kMenuResultRefused;
    CopyToField(r.reason, why);
    NetManager::Get().SendToSlot(slot, CH_LOBBY, r, true);
    Log("SquadMenu: " + sm.PlayerName(slot) + " asked for mods on " + weapon + " (" + std::to_string(mods.size()) + "): " + (why.empty() ? "done" : "refused: " + why));
}

void SquadMenu::HandleModResult(const WeaponModResultPacket& in) {
    EngineBridge& eb = EngineBridge::Get();
    SquadManager& sm = SquadManager::Get();
    if (in.result != kMenuResultOk) { m_gearStatus = "The host refused: " + SafeString(in.reason) + "."; m_nextRefreshMs = 0; return; }
    if (in.squadmate != sm.ClaimOf(NetManager::Get().MySlot())) return;
    const std::string weapon = SafeString(in.weapon);
    std::vector<std::string> mods;
    for (int k = 0; k < 2; ++k) { const std::string m = SafeString(in.mod[k]); if (!m.empty()) mods.push_back(m); }
    std::string why;
    uint8_t* rec = SquadLoadout::Get().EngineRecord(MyTag());
    UClass* cls = ClassOfLoadoutName(weapon, nullptr, nullptr);
    const bool ok = WriteModRecord(rec, cls, mods, why);
    APawn* pawn = sm.PossessedPawn();
    if (!pawn) pawn = sm.FindCompanion(in.squadmate);
    if (ok && pawn && eb.IsA(pawn, "SFXPawn_Henchman")) {
        Parms::CreateWeapons cw{ nullptr, 0u };
        eb.Call(pawn, "CreateWeapons", "SFXPawn_Henchman", &cw);
    }
    m_gearStatus = ok ? "Mods set (the host's game and yours)." : "The host set the mods; here: " + why + " (they come with the next save).";
    m_nextRefreshMs = 0;
    Log("SquadMenu: the host set the mods on " + weapon + "; here: " + (ok ? "done" : why));
}

// ---------------------------------------------------------------------------------------------------------------
// S4 outfits
// ---------------------------------------------------------------------------------------------------------------
const uint8_t* SquadMenu::FindAppearance(int id, std::string* memberTag) {
    EngineBridge& eb = EngineBridge::Get();
    UObject* cdo = eb.FindDefaultObject(eb.FindClass("SFXGUIData_TeamSelect"));
    if (!cdo) return nullptr;
    auto& sets = Field<TArrayRaw>(cdo, TeamSelectData_SelectAppearances);
    for (int i = 0; sets.Data && i < std::min(sets.Count, 256); ++i) {
        const uint8_t* a = static_cast<const uint8_t*>(sets.Data) + static_cast<size_t>(i) * AppearanceSet_Stride;
        if (*reinterpret_cast<const int32_t*>(a + AppearanceSet_AppearanceId) != id) continue;
        if (memberTag) *memberTag = eb.FNameToString(*reinterpret_cast<const FNameRaw*>(a + AppearanceSet_MemberTag));
        return a;
    }
    return nullptr;
}

// SFXGUI_TeamSelect.ExSelectAppearance's way: the set's plot int = its value (the pawn shows it from its next spawn).
bool SquadMenu::SetOutfit(const uint8_t* a) {
    EngineBridge& eb = EngineBridge::Get();
    UObject* wi = eb.WorldInfo();
    Parms::ObjectReturn gv{};
    UObject* table = (wi && eb.Call(wi, "GetGlobalVariables", "BioWorldInfo", &gv)) ? static_cast<UObject*>(gv.ReturnValue) : nullptr;
    if (!table || !a) return false;
    Parms::PlotSetIntByName si{ *reinterpret_cast<const FNameRaw*>(a + AppearanceSet_PlotLabel), *reinterpret_cast<const int32_t*>(a + AppearanceSet_Value) };
    return eb.Call(table, "SetIntByName", "BioGlobalVariableTable", &si);
}

// v0.18.76 (user decision 6 Nov, O7.1; the way QA's 000810 proved with the outfitlive probe): our copy of that squadmate takes the
// outfit's look now; where it can't (no such level in this area), it shows from the next area as before
void SquadMenu::ShowOutfitNow(const std::string& memberTag, int value, int slot) {
    UObject* target = OutfitTargetFor(memberTag, slot);
    std::string why;
    const bool ok = target && OutfitLiveStart(memberTag, value, target, why);
    Log("SquadMenu: outfit at once for " + memberTag + " (value " + std::to_string(value) + "): " +
        (!target ? std::string("no copy of it here") : ok ? (why.empty() ? std::string("loading its look") : why) : why));
}

void SquadMenu::RequestOutfit(int id) {
    NetManager& net = NetManager::Get();
    if (!net.IsClient()) return;
    OutfitRequestPacket p{};
    p.appearanceId = id;
    net.SendToHost(CH_LOBBY, p, true);
    m_outfitStatus = "Asked the host for that outfit...";
    Log("SquadMenu: asked the host for outfit " + std::to_string(id));
}

void SquadMenu::HandleOutfitRequest(uint8_t slot, const OutfitRequestPacket& in) {
    EngineBridge& eb = EngineBridge::Get();
    SquadManager& sm = SquadManager::Get();
    if (slot == 0 || slot >= kMaxPlayers) return;
    OutfitResultPacket r{};
    r.squadmate = sm.ClaimOf(slot);
    r.appearanceId = in.appearanceId;
    const SquadmateInfo* info = GetSquadmateInfo(r.squadmate);
    std::string member, why;
    const uint8_t* a = FindAppearance(in.appearanceId, &member);
    if (!info || !info->tags[0]) why = "no squadmate claimed";
    else if (!a || Lower(member) != Lower(info->tags[0])) why = "that outfit isn't your squadmate's";
    else {
        const int32_t cid = *reinterpret_cast<const int32_t*>(a + AppearanceSet_PlotUnlockCID);
        Parms::CheckConditional cc{ cid, 0, 0u };
        if (cid != 0 && !(eb.WorldInfo() && eb.Call(eb.WorldInfo(), "CheckConditional", "BioWorldInfo", &cc) && cc.ReturnValue)) why = "that outfit isn't unlocked yet";
        else if (!SetOutfit(a)) why = "the plot table refused it";
    }
    if (why.empty()) m_clientOutfits[Lower(member)] = ChosenOutfit{ *reinterpret_cast<const int32_t*>(a + AppearanceSet_Value), sm.PlayerName(slot) };
    r.result = why.empty() ? kMenuResultOk : kMenuResultRefused;
    CopyToField(r.reason, why);
    NetManager::Get().SendToSlot(slot, CH_LOBBY, r, true);
    if (why.empty()) {
        // v0.18.76 (user decision 6 Nov, O7.1): the outfit shows at once: on our copy here, and the other players are told to
        ShowOutfitNow(member, *reinterpret_cast<const int32_t*>(a + AppearanceSet_Value), slot);
        OutfitResultPacket shown = r;
        shown.result = kMenuResultShown;
        NetManager::Get().Broadcast(CH_LOBBY, shown, true, slot);
    }
    Log("SquadMenu: " + sm.PlayerName(slot) + " asked for outfit " + std::to_string(in.appearanceId) + " (" + member + "): " + (why.empty() ? "set (shown at once where this area has the outfit loaded, v0.18.76)" : "refused: " + why));
}

void SquadMenu::HandleOutfitResult(const OutfitResultPacket& in) {
    if (in.result == kMenuResultShown) {   // v0.18.76 (O7.1): another player's squadmate changed outfit
        std::string member;
        const uint8_t* a = FindAppearance(in.appearanceId, &member);
        if (!a) { Log("SquadMenu: another player's outfit " + std::to_string(in.appearanceId) + " isn't known here"); return; }
        SetOutfit(a);
        int slot = -1;
        for (uint8_t s = 0; s < kMaxPlayers; ++s) if (SquadManager::Get().ClaimOf(s) == in.squadmate) slot = s;
        ShowOutfitNow(member, *reinterpret_cast<const int32_t*>(a + AppearanceSet_Value), slot);
        return;
    }
    if (in.result != kMenuResultOk) { m_outfitStatus = "The host refused: " + SafeString(in.reason) + "."; m_nextRefreshMs = 0; return; }
    std::string member;
    const uint8_t* a = FindAppearance(in.appearanceId, &member);
    const bool ok = SetOutfit(a);
    if (ok) ShowOutfitNow(member, *reinterpret_cast<const int32_t*>(a + AppearanceSet_Value), NetManager::Get().MySlot());   // v0.18.76
    m_outfitStatus = ok ? "Outfit changed." : "The host set it; it comes with the next save here.";
    m_nextRefreshMs = 0;
    Log("SquadMenu: the host set outfit " + std::to_string(in.appearanceId) + "; here: " + (ok ? "set" : "not found"));
}

// a stringref with the power's {tokens} filled for that rank (the game's own parser); "" when the game has no text for it
std::string SquadMenu::Parsed(UObject* power, int32_t ref, int rankIndex) {
    if (ref <= 0) return {};
    Parms::ParsedString p{ ref, rankIndex, {}, 0u };
    std::string out;
    if (EngineBridge::Get().Call(power, "GetParsedString", "SFXPowerCustomActionBase", &p) && p.ReturnValue) out = EngineBridge::FStringToUtf8(p.sOutput);
    if (out.empty() || out[0] == '$') out = Tlk(ref);
    if (!out.empty() && out[0] == '$') out.clear();          // "$123": no such string in this game's text
    return out;
}

bool SquadMenu::HostOutfitFor(const std::string& memberTag, int& value, std::string& who) const {
    auto it = m_clientOutfits.find(Lower(memberTag));
    if (it == m_clientOutfits.end()) return false;
    value = it->second.value;
    who = it->second.who;
    return true;
}

} // namespace ME3Coop
