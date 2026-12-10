#pragma once
// SquadMenu (v0.18.5, WORKLIST_2026-10-20c): the co-op player's squad menu (gear, abilities, outfits).
//
// The menu (S1) is a large window of its own (SquadMenuUI in LobbyUIGame.cpp, render thread), opened by its key (K,
// rebindable) and closed by the key, Escape or its button; while it is open the game gets no input (Hooks.cpp) and the
// game thread holds the squadmate still (PlayerController.IgnoreMoveInput/IgnoreLookInput). Co-op players only; usable
// in hubs any time, in missions outside combat (SFXEngine.IsInCombatMode), never during a conversation, a cutscene or
// a lend to the story. The render thread reads the view this module publishes (View(), a copy under a lock); every
// change is a request queued to the game thread and decided by the host, as SquadLoadout / SquadUpgrade already do:
//   - Gear (S2): weapons through SquadLoadout (owned weapons per allowed group, from the host); the text, stats and
//     store picture path from the weapon class's defaults (SFXWeapon.GetPrettyName/GetShortDescription/
//     GetGeneralDescription). Mods: WeaponModRequest -> the host checks the claim, group, ownership, AllowableWeaponMods,
//     IsUnlocked, one per category, the weapon's maximum; writes HenchmanRecords[i].WeaponMods (names and engine memory
//     from BioCheatManager.ToggleWeaponMod on a dummy record of Shepard's, taken out again; probes 000137-000142) and
//     recreates the weapons (SFXPawn_Henchman.CreateWeapons -> CreateWeapon puts the record's mods on); the client does
//     the same on its own copy when the host says yes.
//   - Abilities (S3): the powers of the squadmate we control with the game's text (DisplayName, Description, the rank
//     track Ranks[] with both evolutions from rank 4), ranks through SquadUpgrade (RankRequest, auto level).
//   - Outfits (S4): SFXGUIData_TeamSelect.SelectAppearances for the squadmate (PlotUnlockCID through
//     BioWorldInfo.CheckConditional); OutfitRequest -> the host sets the plot int (ExSelectAppearance's way); a squadmate
//     already in the world shows it from its next spawn (probe 000138: the mesh doesn't change at once). A co-op player's
//     choice wins over the host's at the mission intro's squad screen (HostOutfitLocked).
// Images (S5): v0.18.11 (WORKLIST_2026-10-23b F6) draws the weapon and outfit pictures from the PNG cache made from the
// player's own install (UI/PictureCache.hpp, tools/TextureCache); without it, and for powers, a tile with initials.
// Probes (`menuprobe ...`, one PC): weapons, mods, modset, powers, outfits, outfitset, tex, addpower/removepower, cheat.
// Game thread only, except View() and the SquadMenuView types.

#include <mutex>
#include <set>
#include <string>
#include <unordered_map>
#include <vector>

#include "Network/PacketDefs.hpp"
#include "EngineBridge.hpp"

namespace ME3Coop {

struct MenuWeapon {
    std::string loadoutName, name, type, shortDesc, longDesc, image;
    float damage = 0, rateOfFire = 0, magSize = 0, weight = 0;
    bool current = false, loaded = true;
};
struct MenuMod {
    std::string path, name, desc;
    int category = 0, level = 0;
    bool unlocked = false;
};
struct MenuGroup {
    int group = 0;
    std::string groupName, current;            // current: loadout name
    std::vector<MenuWeapon> weapons;           // owned (from the host)
    std::vector<MenuMod> mods;                 // the current weapon's allowed mods
    std::string currentMods[2];                // class paths; "" none
    bool defaultMods = false;                  // no record yet: the game's own default mods
    int maxMods = 2;
};
struct MenuRank {
    std::string name, desc, evo1Name, evo1Desc, evo2Name, evo2Desc;
};
struct MenuPower {
    std::string power, name, desc;
    int rank = 0, nextCost = -1, icon = 0;
    int kind = 0;                              // tile colour: 0 combat, 1 biotic, 2 tech (by name; S5 has no icons yet)
    int evolved[6] = {};                       // the evolution picked at each rank (0 none, 1 A, 2 B)
    bool passive = false;
    bool extra = false;                        // v0.18.10 (B4): learned, not one of its own (classPath for Remove)
    std::string classPath;
    std::vector<MenuRank> ranks;
};
struct MenuLearn {                             // v0.18.10 (B4 / S6): a power the squadmate could learn
    std::string path, name, desc, why;         // why: "" = learnable, else why not
    int cost = -1;
    int icon = 0;                              // v0.18.16: its icon (frame of GUI_SF_PowerIcons.PowerIcons)
};
struct MenuOutfit {
    int id = 0, value = 0;
    std::string text, image;
    bool current = false, unlocked = true;
};
struct SquadMenuView {
    bool valid = false, shepard = false, usable = false;
    std::string squad, why;
    int level = 0, points = -1;
    std::vector<MenuGroup> groups;
    std::string gearStatus;
    int gearStatusGroup = -1;                         // H3.3: the weapon column the status is about (-1 = below the table)
    std::vector<MenuPower> powers;
    std::string powerStatus;
    std::vector<MenuLearn> learnable;                 // v0.18.10 (B4 / S6)
    bool learnAllowed = false;
    int learnMax = 0, extraCount = 0;
    std::string learnStatus;
    std::vector<MenuOutfit> outfits;
    std::string outfitStatus;
};

class SquadMenu {
public:
    static SquadMenu& Get();
    void Initialize();
    void Tick();
    void OnSessionEnded();
    SquadMenuView View() const;                // render thread: a copy

    // client requests (queued from the menu)
    void RequestMods(int group, const std::string& weapon, const std::string& mod1, const std::string& mod2);
    void RequestOutfit(int id);
    // host: the outfit plot value a co-op player chose for this squadmate tag ("hench_garrus"); the mission intro keeps it
    // over the host's own squad-screen pick (WORKLIST_2026-10-20c S4).
    bool HostOutfitFor(const std::string& memberTag, int& value, std::string& who) const;

    void Probe(const std::string& args);

    // the game's own text for one weapon class (class default), and its stats
    struct WeaponText {
        std::string name, type, shortDesc, longDesc, image;
        float damage = 0, rateOfFire = 0, magSize = 0, weight = 0;
        int maxMods = 0;
        std::vector<std::string> mods;          // AllowableWeaponMods (class paths)
    };
    bool WeaponTextOf(UClass* weaponClass, int level, WeaponText& out);

    struct ModText {
        std::string path, name, desc;
        int level = 0, maxRank = 0, category = 0;
        bool unlocked = false;
        UClass* cls = nullptr;
    };
    bool ModTextOf(const std::string& path, ModText& out);

private:
    SquadMenu() = default;
    // the menu
    void Refresh(const std::string& why);
    std::string Unusable(bool* hardClose);     // why the menu can't be used now ("" = it can)
    std::string MyTag() const;                 // the claimed squadmate's actor tag ("" = none)
    const WeaponText* CachedWeapon(UClass* cls);
    const ModText* CachedMod(const std::string& path);
    // mods: the record write (host and client) and the host's checks
    bool WriteModRecord(uint8_t* rec, UClass* weaponClass, const std::vector<std::string>& mods, std::string& why);
    bool RecordMods(uint8_t* rec, UClass* weaponClass, std::string out[2], bool* hasRecord);
    void HandleModRequest(uint8_t slot, const WeaponModRequestPacket& p);
    void HandleModResult(const WeaponModResultPacket& p);
    void HandleOutfitRequest(uint8_t slot, const OutfitRequestPacket& p);
    void ShowOutfitNow(const std::string& memberTag, int value, int slot);   // v0.18.76 (O7.1)
    double m_squadScreenCheckMs = 0; bool m_squadScreenUp = false;          // v0.18.76
    double m_backSinceMs = 0; bool m_backSpoiled = false;   // v0.18.84: hold Back to open/close
    void HandleOutfitResult(const OutfitResultPacket& p);
    const uint8_t* FindAppearance(int id, std::string* memberTag);
    bool SetOutfit(const uint8_t* appearance);
    // probes
    void ProbeWeapons(const std::string& tag);
    void ProbeMods(const std::string& tag, const std::string& weapon);
    void ProbeModSet(const std::string& tag, const std::string& weapon, const std::string& mod1, const std::string& mod2);
    void ProbePowers(const std::string& tag);
    void ProbeOutfits(const std::string& tag);
    void ProbeOutfitSet(const std::string& tag, int id);
    void ProbeTexture(const std::string& path);
    void ProbeAddPower(const std::string& tag, const std::string& cls, bool remove);
    void ProbePowerRecord(const std::string& tag);   // v0.18.8 (C5)
    void ProbeTextureResource(UObject* tex);         // v0.18.8 (C9): the D3D11 objects behind a texture
    void ProbeCheat(const std::string& args);   // v0.18.6: "drop" takes the controller's cheat manager away

    APawn* PawnOf(const std::string& tag);
    std::string ResolveWeapon(const std::string& tag, const std::string& weapon);   // "current": first allowed group's weapon
    UClass* ClassOfLoadoutName(const std::string& weapon, int* group, Sdk::FNameRaw* name);
    // names (and engine memory) for a mod record, via BioCheatManager.ToggleWeaponMod on a dummy weapon of Shepard's
    bool CheatNameArray(const std::vector<std::string>& names, Sdk::TArrayRaw& out, std::string& how);

    mutable std::mutex m_viewMu;
    SquadMenuView m_view;
    bool m_wasOpen = false, m_locked = false;
    double m_nextRefreshMs = 0;
    uint64_t m_cacheEpoch = 0;
    std::unordered_map<UClass*, WeaponText> m_weaponCache;
    std::unordered_map<std::string, ModText> m_modCache;
    // a power's text, filled once per rank / evolution state (GetParsedString's strings are engine-allocated)
    struct PowerText { int rank = -1; int evo[6] = {}; std::string name, desc; std::vector<MenuRank> ranks; };
    std::unordered_map<UObject*, PowerText> m_powerCache;
    std::set<std::string> m_missingText;              // H2.4: rank strings with no text, logged once
    std::string Parsed(UObject* power, int32_t ref, int rankIndex);
    std::string m_gearStatus, m_outfitStatus;
    int m_gearStatusGroup = -1;
    struct ChosenOutfit { int value = 0; std::string who; };
    std::unordered_map<std::string, ChosenOutfit> m_clientOutfits;   // host: member tag (lower) -> what its player chose
};

} // namespace ME3Coop
