#pragma once
// v0.19.0 PortRanks (ME2; ME1 answers "not ported"): a player buys ranks for the squadmate it controls, through the host
// (ME3's v0.10.0 rank buying: SquadRankRequest/Result 0x18/0x19, the same overlay rows).
//   Client: shows its squadmate's wheel powers, ranks and points from its own copy (PortGame::RankRows, every 2 s while
//           it controls one); a rank button sends SquadRankRequest {power, evo}. When the host answers OK, the same rank
//           is bought on our copy too, so it shows what the host's has.
//   Host:   buys it on its copy of that player's squadmate the squad screen's way (PortGame::BuyRank: the level-up helper's
//           IncreaseRank, EvolvePower for rank 4, ApplyChanges; the squadmate's own points) and answers with the points left.
// v0.19.14 (overnight Track 3 item 10, ME3's SquadMenu in a modest form): the overlay's "Squad menu" section. Client: the
//   ranks above plus the weapons in our squadmate's inventory ("Use" switches our copy; PortSquad's CompanionWeapon takes it
//   to the host, whose copy switches only to a weapon its own inventory has). Host: a read-only view of its squad (each
//   squadmate's points, ranks, weapon), refreshed on a button (the level-up helper is the game's own: never polled there).
// Game thread only.

#include <cstdint>
#include <string>
#include <vector>

#include "PortGame.hpp"

namespace ME3Coop {

struct GameSnapshot;

class PortRanks {
public:
    static PortRanks& Get();
    void Initialize();
    void Tick();
    void OnSessionEnded();
    void RequestRank(const std::string& power, int evo);   // client
    void UseWeapon(const std::string& weaponClass);        // client (v0.19.14): our squadmate switches; the host's copy follows
    void RequestOutfit(int id);                            // client (v0.19.71): asks the host to put this outfit on our squadmate
    void RefreshHostView(const char* why);                 // host (v0.19.14): its squad's points, ranks and weapons
    void Probe(const std::string& args);                   // cooptest squadmenu
    static void ListWeapons(APawn* pawn, std::vector<std::string>& out);   // weapon classes in the pawn's inventory
    void FillSnapshot(GameSnapshot& s) const;
    void ProbeInfo();

private:
    PortRanks() = default;
    std::vector<PortGame::RankRow> m_rows;      // client: our squadmate's powers (from our copy)
    int m_points = -1;                          // -1: not controlling a squadmate (or ranks not supported)
    double m_refreshMs = 0;
    std::string m_status;
    bool m_waiting = false;
    // v0.19.14: the squad menu
    std::vector<std::string> m_weapons;         // client: our squadmate's weapons (classes)
    std::string m_weapon;                       // client: the one it holds
    std::string m_squadName;                    // client: our squadmate's name
    std::vector<PortGame::OutfitRow> m_outfits; // client (v0.19.71): our squadmate's outfits (PortGame::SquadMenuSupport)
    int m_outfit = -1;                          // the one it wears now
    // client (v0.19.72): our squadmate's loadout as the host sent it (LoadoutState), our pending change, when we last asked
    struct GearGroup { uint8_t group = 0; std::string current; std::vector<std::string> options; };
    std::vector<GearGroup> m_gear;
    uint8_t m_gearPendingGroup = 0xFF;
    std::string m_gearPendingWeapon;
    double m_gearAskMs = 0;
    void AskGearState();
public:
    void RequestGear(uint8_t group, const std::string& weapon);   // client (v0.19.72): this weapon in that group of our squadmate's loadout
    // client (v0.20.49, ME1's Mods): `xmod` ("" = take it out) in slot `slot` of `item` in `group` (ME3's WeaponModRequest)
    void RequestMod(uint8_t group, const std::string& item, int slot, const std::string& xmod);
private:
    std::vector<PortGame::ModRow> m_mods;       // client (v0.20.49): our squadmate's upgrade slots, from our copy
    std::vector<std::pair<std::string, std::string>> m_pictures;   // client (v0.21.139, ME1 J5): {Gear/Mods item string, its picture keys}
    struct HostRow {
        std::string name, weapon;
        uint8_t claimedBy = 0xFF;                // the player who controls it (0xFF: the host's AI)
        int points = -1;                         // -1: ranks not supported here
        std::vector<PortGame::RankRow> rows;
        std::vector<std::string> weapons;
    };
    std::vector<HostRow> m_hostView;
    std::string m_hostViewWhen;
};

} // namespace ME3Coop
