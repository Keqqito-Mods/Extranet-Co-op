#include "HeavyLE2.hpp"

#include <windows.h>

#include <algorithm>
#include <cstring>
#include <string>
#include <unordered_map>
#include <vector>

#include "Core/Log.hpp"
#include "Gamepad.hpp"
#include "Util/KeyNames.hpp"
#include "Network/NetManager.hpp"
#include "PortGame.hpp"
#include "PortSquad.hpp"
#include "SdkLayout.hpp"

namespace ME3Coop {
namespace HeavyLE2 {

using namespace Sdk;

namespace {
constexpr double kCheckMs = 1000.0;
double s_nextMs = 0;
APawn* s_gaveTo = nullptr;          // the pawn we last checked (a new pawn, e.g. after a level load, is checked again)
UObject* s_gaveWeapon = nullptr;    // the heavy weapon it carries
UObject* s_gaveInv = nullptr;       // v0.21.230: the inventory it was in
bool s_loggedNoClass = false, s_loggedBody = false;
// the share of each heavy class's magazine used, kept across level loads (a respawned squadmate's new weapon starts full)
std::unordered_map<std::string, float>& UsedShare() { static std::unordered_map<std::string, float> s; return s; }

template <typename F> void ForInventory(const APawn* pawn, F f) {
    EngineBridge& eb = EngineBridge::Get();
    UObject* inv = Field<UObject*>(pawn, Pawn_InvManager);
    UObject* it = inv && eb.IsLiveObject(inv) && !eb.IsPendingKill(inv) ? Field<UObject*>(inv, InvManager_InventoryChain) : nullptr;
    for (int i = 0; it && eb.IsLiveObject(it) && i < 32; ++i, it = Field<UObject*>(it, Inventory_Next))
        if (!eb.IsPendingKill(it) && f(it)) return;
}

UObject* HeavyOf(const APawn* pawn) {
    UObject* found = nullptr;
    ForInventory(pawn, [&](UObject* it) { if (EngineBridge::Get().IsA(it, "SFXHeavyWeapon")) { found = it; return true; } return false; });
    return found;
}

// the weapon class of that name if it is a heavy weapon class loaded here
UClass* LoadedHeavyClass(const std::string& name) {
    EngineBridge& eb = EngineBridge::Get();
    UClass* c = eb.FindClass(name.c_str());
    UObject* def = c ? eb.FindDefaultObject(c) : nullptr;
    return def && eb.IsA(def, "SFXHeavyWeapon") ? c : nullptr;
}

// v0.19.143 (me3-code's ME3 notes, 10 Nov: SFXInventoryManager.RemoveHeavyWeapons once no player plays the pawn; ME2's
// SFXInventoryManager has none, E:\ME LE 2 Dump\SFXGame.txt): a pawn we gave a heavy weapon gives it back when no player plays it any
// more (a hand-back, another claim, the session's end), so the game's AI never carries one (its ammo counts only for a player).
// The weapon is put away first if held, then InventoryManager.RemoveFromInventory and Actor.Destroy.
std::vector<APawn*>& Given() { static std::vector<APawn*> s; return s; }

bool StillPlayed(const APawn* pawn) {
    NetManager& net = NetManager::Get();
    if (!net.IsActive()) return false;
    PortSquad& sq = PortSquad::Get();
    if (pawn == sq.PossessedPawn()) return true;
    for (uint8_t s = 1; s < kMaxPlayers; ++s)
        if (sq.ClaimOf(s) && sq.PawnForSlot(s) == pawn) return true;
    return false;
}

// Takes heavy weapon w out of pawn's inventory: switched away from at once if held, RemoveFromInventory, Destroy. Returns whether it was held.
bool RemoveHeavy(APawn* pawn, UObject* w, bool& removed, bool& destroyed) {
    EngineBridge& eb = EngineBridge::Get();
    const bool held = Field<UObject*>(pawn, Pawn_Weapon) == w;
    if (held) {   // put it away: the first other weapon it carries
        // v0.19.144 (001062: SetCurrentWeapon's put-away was still running when the weapon went, so the pawn held none): the instant switch
        UClass* otherCls = nullptr;
        ForInventory(pawn, [&](UObject* it) { if (it != w && eb.IsA(it, "SFXWeapon")) { otherCls = eb.ClassOf(it); return true; } return false; });
        Parms::SetWeaponImmediately s{};
        s.cWeapon = otherCls;   // none: put away
        eb.Call(pawn, "SetWeaponImmediately", "BioPawn", &s);
    }
    UObject* inv = Field<UObject*>(pawn, Pawn_InvManager);
    Parms::RemoveFromInventory r{ w };
    removed = inv && eb.IsLiveObject(inv) && eb.Call(inv, "RemoveFromInventory", "InventoryManager", &r);
    Parms::BoolReturn d{};
    destroyed = eb.Call(w, "Destroy", "Actor", &d);
    return held;
}

void TakeBack(APawn* pawn) {
    EngineBridge& eb = EngineBridge::Get();
    UObject* w = HeavyOf(pawn);
    if (!w) return;
    const std::string cls = eb.Name(eb.ClassOf(w));
    bool removed = false, destroyed = false;
    RemoveHeavy(pawn, w, removed, destroyed);
    Log("HeavyLE2: " + eb.NameWithNumber(pawn) + " gives back its " + cls + " (no player plays it now): RemoveFromInventory " +
        (removed ? "OK" : "FAILED") + ", Destroy " + (destroyed ? "OK" : "FAILED") + "; holds " + eb.WeaponClassName(pawn));
}

void CleanupTick() {
    EngineBridge& eb = EngineBridge::Get();
    auto& g = Given();
    for (auto it = g.begin(); it != g.end();) {
        APawn* p = *it;
        if (!p || !eb.IsLiveObject(p) || eb.IsPendingKill(p)) { it = g.erase(it); continue; }
        if (StillPlayed(p)) { ++it; continue; }
        TakeBack(p);
        it = g.erase(it);
    }
}

bool Give(APawn* pawn, UClass* cls) {
    Parms::BioPawnCreateWeapon p{};
    p.WeaponClass = cls;
    p.bEquipWeapon = 0;
    const bool ok = EngineBridge::Get().Call(pawn, "CreateWeapon", "BioPawn", &p);
    if (ok && std::find(Given().begin(), Given().end(), pawn) == Given().end() && Given().size() < 16) Given().push_back(pawn);   // v0.19.143
    return ok;
}

bool WeGave(const APawn* pawn) { return std::find(Given().begin(), Given().end(), pawn) != Given().end(); }

// v0.19.145 (heavy-weapon item 1, the user 10 Nov ~19:21: a heavy weapon found in a level): SFXSeqAct_GivePlotWeapon runs on every screen
// and gives Shepard the new one (BioPawn.CreateWeapon -> ReplaceWeapon swaps the weapon of the same group; E:\ME LE 2 Dump\SFXGame.txt
// #29444, #8142). A pawn holding a heavy weapon we gave swaps it for `cls` too: the old one goes (RemoveHeavy), the new one is made with
// the ammo share its class had, and taken in hand if the old one was.
UObject* SwapHeavy(APawn* pawn, UClass* cls, const char* why) {
    EngineBridge& eb = EngineBridge::Get();
    UObject* old = HeavyOf(pawn);
    const std::string was = old ? eb.Name(eb.ClassOf(old)) : std::string("none");
    if (old) {   // its ammo share stays with its class
        const float mag = Field<float>(old, SFXWeapon_MagSizeValue);
        if (mag > 0.0f) UsedShare()[was] = Field<float>(old, SFXWeapon_AmmoUsedCount) / mag;
    }
    bool removed = false, destroyed = false;
    const bool held = old && RemoveHeavy(pawn, old, removed, destroyed);
    const bool made = Give(pawn, cls);
    UObject* w = made ? HeavyOf(pawn) : nullptr;
    std::string ammo;
    if (w) {
        const float mag = Field<float>(w, SFXWeapon_MagSizeValue);
        auto it = UsedShare().find(eb.Name(cls));
        if (it != UsedShare().end() && mag > 0.0f) Field<float>(w, SFXWeapon_AmmoUsedCount) = it->second * mag;
        ammo = ", ammo " + std::to_string(static_cast<int>(mag - Field<float>(w, SFXWeapon_AmmoUsedCount))) + "/" + std::to_string(static_cast<int>(mag));
        if (held) eb.EquipWeaponByClass(pawn, eb.Name(cls));
    }
    Log("HeavyLE2: " + eb.NameWithNumber(pawn) + " swaps its " + was + " for " + eb.Name(cls) + " (" + why + "): old one removed " +
        (removed ? "OK" : "FAILED") + "/" + (destroyed ? "destroyed" : "NOT destroyed") + ", CreateWeapon " + (w ? "OK" : "FAILED") + ammo +
        (held ? ", in hand" : "") + "; holds " + eb.WeaponClassName(pawn));
    return w;
}

// v0.19.145 (item 3): the heavy weapon chosen in the squad menu's Gear tab, per squadmate tag (this game run; the host and the client
// both keep it: the client applies what the host accepted). Path names as the loadout lists hold them
// ("SFXGameContentDLC_PRE_Terminus.SFXHeavyWeapon_Blackstorm").
std::unordered_map<std::string, std::string>& Choices() { static std::unordered_map<std::string, std::string> s; return s; }
std::string TagName(const APawn* pawn) {
    EngineBridge& eb = EngineBridge::Get();
    return pawn ? eb.FNameToString(eb.TagOf(const_cast<APawn*>(pawn))) : std::string();
}

UObject* LoadoutDefault() {
    EngineBridge& eb = EngineBridge::Get();
    UClass* c = eb.FindClass("SFXPlayerSquadLoadoutData");
    return c ? eb.FindDefaultObject(c) : nullptr;
}

// the class of that path name if it is a heavy weapon class (SFXPlayerSquadLoadoutData.FindWeaponClass loads it)
UClass* HeavyClassOfPath(const std::string& path) {
    EngineBridge& eb = EngineBridge::Get();
    if (path.empty()) return nullptr;
    const size_t dot = path.rfind('.');
    if (UClass* c = LoadedHeavyClass(dot == std::string::npos ? path : path.substr(dot + 1))) return c;
    UObject* def = LoadoutDefault();
    FNameRaw n{};
    if (!def || !eb.FindName(path.c_str(), n)) return nullptr;
    Parms::FindWeaponClass f{};
    f.WeaponClassName = n;
    if (!eb.Call(def, "FindWeaponClass", "SFXPlayerSquadLoadoutData", &f) || !f.ReturnValue) return nullptr;
    UClass* c = static_cast<UClass*>(f.ReturnValue);
    UObject* cd = eb.FindDefaultObject(c);
    return cd && eb.IsA(cd, "SFXHeavyWeapon") ? c : nullptr;
}

// SFXPlayerSquadLoadoutData.HeavyWeapons (group 5) entries the party has unlocked: UnlockPlotId None, or that plot int set
// (as SFXSeqAct_ChooseLoadoutBase.GetWeaponClassUnlockedCount, E:\ME LE 2 Dump\SFXGame.txt #29204)
std::vector<std::string> UnlockedHeavyPaths() {
    EngineBridge& eb = EngineBridge::Get();
    std::vector<std::string> out;
    UObject* def = LoadoutDefault();
    UObject* wi = eb.WorldInfo();
    UObject* table = (wi && eb.IsA(wi, "BioWorldInfo")) ? Field<UObject*>(wi, BioWorldInfo_GlobalVariables) : nullptr;
    if (!def || !table) return out;
    auto& list = Field<TArrayRaw>(def, SquadLoadout_Groups + 5 * SquadLoadout_GroupStride);
    const uint8_t* data = static_cast<const uint8_t*>(list.Data);
    for (int i = 0; data && i < list.Count && i < 32; ++i) {
        const uint8_t* e = data + static_cast<size_t>(i) * LoadoutWeaponInfo_Stride;
        const FNameRaw cls = *reinterpret_cast<const FNameRaw*>(e + LoadoutWeaponInfo_ClassName);
        const FNameRaw plot = *reinterpret_cast<const FNameRaw*>(e + LoadoutWeaponInfo_UnlockPlotId);
        if (!cls.Index) continue;
        bool unlocked = !plot.Index || eb.FNameToString(plot) == "None";
        if (!unlocked) {
            Parms::PlotGetIntByName g{ plot, 0 };
            unlocked = eb.Call(table, "GetIntByName", "BioGlobalVariableTable", &g) && g.ReturnValue != 0;
        }
        if (unlocked) out.push_back(eb.FNameToString(cls));
    }
    return out;
}

// ME2's WeaponSupport for PortSquad's weapon sync: our copy of another player's squadmate takes the weapon that player holds; a heavy
// weapon it doesn't carry yet is made first (the host's copy had none: QA 001033 "has no SFXHeavyWeapon_FlameThrower in its inventory")
// v0.21.1 (the user's fix queue, DECISIONS 2683d765; QA 001298/001308: the client's copy of the host's Shepard showed a rifle while
// the host held a pistol, though the copy's Pawn.Weapon was the HandCannon: its shots replayed as HandCannon). A weapon set by
// InventoryManager.SetCurrentWeapon on a copy with no live AI can stay Inactive (not attached; the mesh shows the old one). What a
// pawn holds is a weapon past that state; a copy is switched with BioPawn.SetWeaponImmediately (SFXGame.txt: detach, attach to the
// hand socket, GotoState Active), as the heavy weapons already are.
std::string StateOfWeapon(UObject* w) {
    EngineBridge& eb = EngineBridge::Get();
    Parms::NameReturn r{};
    return w && eb.IsLiveObject(w) && eb.Call(w, "GetStateName", "Object", &r) ? eb.FNameToString(r.ReturnValue) : std::string();
}
std::string Held(APawn* pawn) {
    EngineBridge& eb = EngineBridge::Get();
    UObject* w = pawn ? Field<UObject*>(pawn, Pawn_Weapon) : nullptr;
    if (w && StateOfWeapon(w) == "Inactive") return std::string();   // in Pawn.Weapon but not in hand
    return eb.WeaponClassName(pawn);
}
bool Take(APawn* pawn, const std::string& weapon) {
    EngineBridge& eb = EngineBridge::Get();
    // v0.19.172 (QA 001254: the host's Hammerhead launcher was pushed onto our Shepard copy every second): a vehicle's weapon isn't a pawn's
    if (weapon.find("Vehicle") != std::string::npos) return false;
    {   // v0.21.1: at once, attached (see Held)
        UClass* cls = nullptr;
        ForInventory(pawn, [&](UObject* it) { if (eb.IsA(it, "SFXWeapon") && eb.Name(eb.ClassOf(it)) == weapon) { cls = eb.ClassOf(it); return true; } return false; });
        if (cls) {
            UObject* before = Field<UObject*>(pawn, Pawn_Weapon);
            const std::string beforeState = StateOfWeapon(before);
            Parms::SetWeaponImmediately s{};
            s.cWeapon = cls;
            const bool ok = eb.Call(pawn, "SetWeaponImmediately", "BioPawn", &s) && s.ReturnValue;
            static int s_logs = 0;
            if (s_logs < 20 && ++s_logs)
                Log("HeavyLE2: " + eb.NameWithNumber(pawn) + " takes " + weapon + " at once (it held " + (before ? eb.Name(eb.ClassOf(before)) : "none") +
                    (beforeState.empty() ? std::string() : ", " + beforeState) + "): " + (ok ? "ok, " + StateOfWeapon(Field<UObject*>(pawn, Pawn_Weapon)) : std::string("refused")));
            if (ok) return true;
        }
    }
    if (eb.EquipWeaponByClass(pawn, weapon)) return true;
    UClass* c = LoadedHeavyClass(weapon);
    if (!c || !BodyTakesHeavy(pawn)) return false;
    if (HeavyOf(pawn)) {   // one heavy weapon per pawn, as Shepard's: v0.19.145 a new one its player took instead of ours
        if (!WeGave(pawn)) return false;
        return SwapHeavy(pawn, c, "its player switched to it") && eb.EquipWeaponByClass(pawn, weapon);
    }
    const bool made = Give(pawn, c);
    Log("HeavyLE2: our copy " + eb.NameWithNumber(pawn) + " is given " + weapon + " (its player switched to it): CreateWeapon " + (made ? "called" : "FAILED"));
    return made && eb.EquipWeaponByClass(pawn, weapon);
}
// v0.19.140 (001039) kept heavy shots off the copies, on a guess that the replay fired a real projectile. v0.19.145 (item 2, the user
// 10 Nov ~19:21: the host sees the shot, without its damage): the replay is Pawn.FlashLocationUpdated -> WeaponFired ->
// SFXWeapon.PlayFireEffects = the muzzle flash, a pooled SFXTracer_Bullet and the sound (Engine.txt #17750, SFXGame.txt #25845,
// #25875); no ME2 heavy weapon overrides those to spawn its projectile or deal damage (SFXHeavyWeapon_*.txt: only the beam weapons'
// PlayMuzzleFlashEffect). Their projectiles come from FireAmmunition, which the replay never calls. 001052's "extra damage" was the
// report log's throttle (v0.19.142). So heavy shots replay again, the effects only.
bool Replayable(UObject*) { return true; }
const PortGame::WeaponSupport kWeaponSupport{ &Held, &Take, &Replayable };
const bool s_registered = (PortGame::RegisterWeaponSupport(&kWeaponSupport), true);

// v0.19.140 (ME2 QA 001039: X, the game's PC_SwapWeapon, did nothing for the client's Miranda): SFXGameModeDefault.TrySwapWeapon
// (SFXGame.txt #22823) acts only for an SFXPawn_Player. Exec functions never reach ProcessEvent, so the keys bound to PC_SwapWeapon in
// the Default game mode's bindings are polled (as ME1's v0.20.59): a press while we play a squadmate in Default mode takes the next
// weapon in its inventory, its heavy weapon included (InventoryManager.SetCurrentWeapon: the game's put-away and draw).
bool ReadAliasKeys(const char* alias, std::vector<uint32_t>& keys, std::string& names) {
    EngineBridge& eb = EngineBridge::Get();
    keys.clear();
    names.clear();
    if (!eb.WorldSettled()) return false;
    UObject* pc = eb.PC();
    UObject* mgr = (pc && eb.IsA(pc, "BioPlayerController")) ? Field<UObject*>(pc, BioPC_GameModeManager2) : nullptr;
    if (!mgr) return false;
    auto& modes = Field<TArray<UObject*>>(mgr, GameModeManager_GameModes);
    UObject* mode = (modes.Data && modes.Count > 0) ? modes.Data[0] : nullptr;
    if (!mode) return false;
    auto& binds = Field<TArray<uint8_t>>(mode, GameModeBase_Bindings);
    if (!binds.Data || binds.Count <= 0 || binds.Count > 2000) return false;
    for (int i = 0; i < binds.Count; ++i) {
        const uint8_t* e = binds.Data + static_cast<size_t>(i) * KeyBind_PackedStride;
        const FStringRaw& c = *reinterpret_cast<const FStringRaw*>(e);
        if (c.Count <= 0 || c.Count > 64 || !c.Data) continue;
        std::string cmd = EngineBridge::FStringToUtf8(c);
        while (!cmd.empty() && cmd.back() == ' ') cmd.pop_back();
        while (!cmd.empty() && cmd.front() == ' ') cmd.erase(cmd.begin());
        if (_stricmp(cmd.c_str(), alias) != 0) continue;
        const std::string name = eb.FNameToString(*reinterpret_cast<const FNameRaw*>(e + KeyBind_Name));
        uint8_t vk = 0;
        if (!Ue3KeyToVk(name, vk)) continue;   // a gamepad or unknown key
        const uint32_t flags = *reinterpret_cast<const uint32_t*>(e + KeyBind_Flags);
        uint32_t key = vk;
        if (flags & KeyBind_bControl) key |= kKeyCtrl;
        if (flags & KeyBind_bShift) key |= kKeyShift;
        if (flags & KeyBind_bAlt) key |= kKeyAlt;
        if (std::find(keys.begin(), keys.end(), key) != keys.end()) continue;
        keys.push_back(key);
        names += (names.empty() ? "" : ", ") + name;
    }
    return true;
}

void SwapTick() {
    static std::vector<uint32_t> s_keys;
    static std::string s_names;
    static double s_readMs = -1e12;
    static bool s_wasDown = false;
    static int s_logs = 0;
    EngineBridge& eb = EngineBridge::Get();
    APawn* pawn = NetManager::Get().IsClient() ? PortSquad::Get().PossessedPawn() : nullptr;
    if (!pawn || !eb.IsLiveObject(pawn) || eb.IsPendingKill(pawn) || eb.IsA(pawn, "SFXPawn_Player")) { s_wasDown = false; return; }
    const double now = EngineBridge::NowMs();
    if (now - s_readMs > 5000.0) {
        std::vector<uint32_t> keys;
        std::string names;
        if (ReadAliasKeys("PC_SwapWeapon", keys, names)) {
            s_readMs = now;
            if (!keys.empty() && names != s_names) Log("HeavyLE2: the game's weapon swap key (PC_SwapWeapon) is " + names + "; the squadmate we play takes its next weapon on it");
            if (!keys.empty()) { s_keys = keys; s_names = names; }
        }
    }
    bool down = false;
    for (uint32_t k : s_keys) if (Gamepad::KeyDown(k)) down = true;   // only with our window in focus, modifiers as bound
    const bool pressed = down && !s_wasDown;
    s_wasDown = down;
    if (!pressed) return;
    auto note = [&](const std::string& what) { if (s_logs < 40 && ++s_logs) Log("HeavyLE2: swap key with " + eb.NameWithNumber(pawn) + ": " + what); };
    const char* mode = PortGame::ModeName(static_cast<int>(eb.CurrentGameMode()));
    if (std::string(mode) != "Default") { note(std::string("game mode ") + mode + ", nothing (Default mode only)"); return; }
    Parms::IsSwitchingWeapons sw{ 0, 0 };
    if (eb.Call(pawn, "IsSwitchingWeapons", "BioPawn", &sw) && sw.ReturnValue) { note("already switching; nothing"); return; }
    std::vector<UObject*> weapons;
    ForInventory(pawn, [&](UObject* it) { if (eb.IsA(it, "SFXWeapon")) weapons.push_back(it); return false; });
    UObject* cur = Field<UObject*>(pawn, Pawn_Weapon);
    size_t at = weapons.size();
    for (size_t i = 0; i < weapons.size(); ++i) if (weapons[i] == cur) at = i;
    if (weapons.size() < 2 && at < weapons.size()) { note("no other weapon (holds " + eb.WeaponClassName(pawn) + ")"); return; }
    if (weapons.empty()) { note("no weapon in its inventory"); return; }
    UObject* next = weapons[at < weapons.size() ? (at + 1) % weapons.size() : 0];
    const std::string was = eb.WeaponClassName(pawn), to = eb.Name(eb.ClassOf(next));
    const bool ok = eb.EquipWeaponByClass(pawn, to);
    note((was.empty() ? std::string("none") : was) + " -> " + to + (ok ? "" : ": FAILED"));
}
} // namespace

// v0.19.151: for PortGameLE2's DefaultUseKey (PC_Action)
bool ReadBindKeys(const char* alias, std::vector<uint32_t>& keys, std::string& names) { return ReadAliasKeys(alias, keys, names); }

bool BodyTakesHeavy(const APawn* pawn) {
    EngineBridge& eb = EngineBridge::Get();
    return pawn && !eb.IsA(pawn, "SFXPawn_Grunt") && !eb.IsA(pawn, "SFXPawn_Legion");
}

UClass* PartyHeavyClass() {
    EngineBridge& eb = EngineBridge::Get();
    // v0.19.145: SFXSeqAct_GivePlotWeapon writes SFXEngine.PlayerLoadoutWeapons[group] on every screen (a heavy weapon found in the
    // level, E:\ME LE 2 Dump\SFXGame.txt #29444); once that changes in this game run it names the party's heavy weapon (Shepard's copy here may not be in
    // the op's squad, so its inventory can keep the old one)
    static std::string s_seen;
    static bool s_changed = false;
    std::string loadout;
    if (UObject* engine = eb.SfxEngine()) {
        const FNameRaw n = *reinterpret_cast<const FNameRaw*>(reinterpret_cast<const uint8_t*>(engine) + SFXEngine_PlayerLoadoutWeapons + 5 * sizeof(FNameRaw));
        if (n.Index) loadout = eb.FNameToString(n);
        if (loadout == "None") loadout.clear();
        if (!s_seen.empty() && !loadout.empty() && loadout != s_seen) {
            Log("HeavyLE2: Shepard's loadout heavy weapon changed here: " + s_seen + " -> " + loadout);
            s_changed = true;
        }
        if (!loadout.empty()) s_seen = loadout;
    }
    if (s_changed)
        if (UClass* c = HeavyClassOfPath(loadout)) return c;
    for (APawn* p : eb.CollectPawns()) {
        if (!eb.IsA(p, "SFXPawn_Player")) continue;
        if (UObject* w = HeavyOf(p)) return eb.ClassOf(w);
    }
    return nullptr;
}

bool HeavyOptions(const APawn* pawn, std::vector<std::string>& paths) {
    paths.clear();
    if (!pawn || !BodyTakesHeavy(pawn)) return false;
    paths = UnlockedHeavyPaths();
    return !paths.empty();
}

// the path name in the loadout lists of a heavy class (its package . its name)
static std::string ListedPath(UClass* cls) {
    EngineBridge& eb = EngineBridge::Get();
    if (!cls) return std::string();
    const std::string name = eb.Name(cls);
    for (const std::string& p : UnlockedHeavyPaths())
        if (p.size() > name.size() && p.compare(p.size() - name.size(), name.size(), name) == 0 && p[p.size() - name.size() - 1] == '.') return p;
    return name;
}

std::string CurrentHeavyPath(const APawn* pawn) {
    EngineBridge& eb = EngineBridge::Get();
    auto it = Choices().find(TagName(pawn));
    if (it != Choices().end()) return it->second;
    if (UObject* w = pawn ? HeavyOf(pawn) : nullptr) return ListedPath(eb.ClassOf(w));
    return ListedPath(PartyHeavyClass());
}

UClass* LoadHeavyClass(const std::string& path) { return HeavyClassOfPath(path); }

UClass* HeavyClassFor(const APawn* pawn) {
    auto it = Choices().find(TagName(pawn));
    if (it != Choices().end())
        if (UClass* c = HeavyClassOfPath(it->second)) return c;
    return PartyHeavyClass();
}

std::string ChooseHeavy(APawn* pawn, const std::string& weapon) {
    EngineBridge& eb = EngineBridge::Get();
    if (!pawn || !BodyTakesHeavy(pawn)) return "this squadmate can't carry a heavy weapon";
    if (!NetManager::Get().IsClient()) {   // the host checks; a client applies what the host accepted
        const auto unlocked = UnlockedHeavyPaths();
        if (std::find(unlocked.begin(), unlocked.end(), weapon) == unlocked.end()) return weapon.substr(weapon.rfind('.') + 1) + " isn't unlocked";
    }
    UClass* cls = HeavyClassOfPath(weapon);
    if (!cls) return "the game couldn't load " + weapon.substr(weapon.rfind('.') + 1);
    const std::string tag = TagName(pawn);
    const std::string was = CurrentHeavyPath(pawn);
    if (Choices().size() < 32 || Choices().count(tag)) Choices()[tag] = weapon;
    std::string now = "carries none now (it gets it in a mission while a player plays it)";
    UObject* have = HeavyOf(pawn);
    if (have && eb.ClassOf(have) == cls) now = "already carries it";
    else if (have && WeGave(pawn)) now = SwapHeavy(pawn, cls, "chosen in the squad menu") ? "swapped" : "the swap FAILED";
    else if (have) now = "carries the game's own " + std::string(eb.Name(eb.ClassOf(have))) + " (left alone)";
    Log("HeavyLE2: the squad menu's heavy weapon for " + eb.NameWithNumber(pawn) + " (" + tag + "): " + was + " -> " + weapon + "; " + now);
    return "";
}

// Client in a mission: the squadmate we play carries the party's heavy weapon (Shepard's class), with the ammo it had before a
// level load. Grunt and Legion carry none (their bodies have no heavy animations). Switching to it is the game's own (the weapon
// wheel, the next/previous weapon keys).
void Tick() {
    SwapTick();   // v0.19.140: every tick (a key press)
    NetManager& net = NetManager::Get();
    EngineBridge& eb = EngineBridge::Get();
    const double now = EngineBridge::NowMs();
    if (now < s_nextMs) return;
    s_nextMs = now + kCheckMs;
    CleanupTick();   // v0.19.143: host and client, in and out of a session
    APawn* pawn = net.IsClient() && eb.InMission() ? PortSquad::Get().PossessedPawn() : nullptr;
    if (!pawn || !eb.IsLiveObject(pawn) || eb.IsPendingKill(pawn)) { s_gaveTo = nullptr; s_gaveWeapon = nullptr; return; }
    // v0.21.230 (me2-qa 003993: after each get-up from its own death Jacob had his shotgun and pistol, no heavy weapon): the get-up makes
    // the same pawn a new inventory from its loadout (ClientDeathLE2::RestoreInventory). Looked at again once that one holds a weapon.
    UObject* inv = Field<UObject*>(pawn, Pawn_InvManager);
    if (pawn == s_gaveTo && s_gaveWeapon && inv != s_gaveInv) {
        bool armed = false;
        ForInventory(pawn, [&](UObject* it) { return armed = eb.IsA(it, "SFXWeapon"); });
        if (!armed || eb.IsDownOrDead(pawn)) return;
        Log("HeavyLE2: " + eb.NameWithNumber(pawn) + " has a new inventory" + (HeavyOf(pawn) ? "" : " without its heavy weapon"));
        s_gaveTo = nullptr;
    }
    if (pawn == s_gaveTo) {   // keep its ammo share for the next level
        if (UObject* cur = HeavyOf(pawn)) s_gaveWeapon = cur;   // v0.19.145: a swap (the squad menu's choice) made a new one
        if (s_gaveWeapon && eb.IsLiveObject(s_gaveWeapon) && !eb.IsPendingKill(s_gaveWeapon)) {
            const float mag = Field<float>(s_gaveWeapon, SFXWeapon_MagSizeValue);
            if (mag > 0.0f) UsedShare()[eb.Name(eb.ClassOf(s_gaveWeapon))] = Field<float>(s_gaveWeapon, SFXWeapon_AmmoUsedCount) / mag;
            // v0.19.145: Shepard was given another heavy weapon (one found in the level): ours follows
            UClass* party = HeavyClassFor(pawn);
            if (party && party != eb.ClassOf(s_gaveWeapon) && WeGave(pawn)) {
                UObject* w = SwapHeavy(pawn, party, Choices().count(TagName(pawn)) ? "the one chosen in the squad menu" : "the party's heavy weapon changed");
                if (w) s_gaveWeapon = w;
            }
        }
        return;
    }
    s_gaveTo = pawn;
    s_gaveWeapon = nullptr;
    s_gaveInv = inv;
    if (!BodyTakesHeavy(pawn)) {
        if (!s_loggedBody) { s_loggedBody = true; Log("HeavyLE2: " + eb.NameWithNumber(pawn) + " carries no heavy weapon (its body has no heavy-weapon animations)"); }
        return;
    }
    if (UObject* have = HeavyOf(pawn)) { s_gaveWeapon = have; return; }
    UClass* cls = HeavyClassFor(pawn);
    if (!cls) {
        if (!s_loggedNoClass) { s_loggedNoClass = true; Log("HeavyLE2: no Shepard here carries a heavy weapon; " + eb.NameWithNumber(pawn) + " gets none"); }
        s_gaveTo = nullptr;   // look again next second (Shepard's inventory is made a moment after a load)
        return;
    }
    const bool made = Give(pawn, cls);
    UObject* w = made ? HeavyOf(pawn) : nullptr;
    std::string ammo;
    if (w) {
        s_gaveWeapon = w;
        const float mag = Field<float>(w, SFXWeapon_MagSizeValue);
        auto it = UsedShare().find(eb.Name(cls));
        if (it != UsedShare().end() && mag > 0.0f) Field<float>(w, SFXWeapon_AmmoUsedCount) = it->second * mag;
        ammo = ", ammo " + std::to_string(static_cast<int>(mag - Field<float>(w, SFXWeapon_AmmoUsedCount))) + "/" + std::to_string(static_cast<int>(mag));
    }
    Log("HeavyLE2: " + eb.NameWithNumber(pawn) + " carries the party's " + eb.Name(cls) + " (CreateWeapon " + (made ? (w ? "OK" : "called, none in its inventory after") : std::string("FAILED")) + ammo + ")");
}

} // namespace HeavyLE2
} // namespace ME3Coop
