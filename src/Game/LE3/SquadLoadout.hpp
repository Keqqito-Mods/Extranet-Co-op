#pragma once
// SquadLoadout (v0.13.0, stage 9 §3): a client picks its squadmate's weapons, through the host, like ranks.
//
// User (2026-10-16): squadmates aren't at the Normandy armoury locker; their weapons are only chosen on the
// pre-mission squad screen. The squad screen (SFXSeqAct_ChooseLoadoutBase) writes
// SFXEngine.HenchmanRecords[i].LoadoutWeapons[group] (the weapon's loadout name) and calls CreateWeapons on
// the squad's pawns; SFXPawn_Henchman.CreateWeapons reads those records for every group the squadmate may
// use (SFXPlayerSquadLoadoutData.CanHenchmanUseWeaponGroup) and swaps the group's weapon (ReplaceWeapon).
// A weapon counts as owned when SFXEngine.GetPlayerVariable(<class name>) != 0 (PrepareHenchmanLoadout's
// test); the first weapon of each group is the game's fallback and always allowed.
//
// Client: the overlay asks for the loadout (LoadoutRequest, group 0xFF) and for one weapon per group.
// Host: checks the claim, the group, that the weapon is on the group's list and owned and its class is
//       loaded here (otherwise CreateWeapons would put the group's default back into the record), writes the
//       record, calls CreateWeapons on its copy, and answers with LoadoutState (the loadout and the owned
//       weapons per allowed group). The next save carries it.
// Client, on a changed state: the same record write and CreateWeapons on its own copy, so the weapon it
//       holds is the one the host's copy gets (CompanionWeapon).
// Game thread only (the overlay queues its requests).

#include <string>
#include <unordered_map>
#include <vector>

#include "Network/PacketDefs.hpp"
#include "EngineBridge.hpp"
#include "GameState.hpp"

namespace ME3Coop {

class SquadLoadout {
public:
    static SquadLoadout& Get();
    void Initialize();
    void Tick();                                   // client: ask for the loadout when the claim or world changes
    void OnSessionEnded();
    void RequestState();                           // client (queued from the overlay)
    void RequestWeapon(int group, const std::string& weapon);   // client (queued from the overlay)
    void Fill(std::vector<LoadoutGroupRow>& rows, std::string& squad, std::string& status) const;   // snapshot
    void ProbeRecords(const std::string& tag);     // `loadout` probe: the live engine records and what is owned
    static std::string ShortWeaponName(const std::string& loadoutName);   // "Avenger" style label

private:
    friend class SquadMenu;                        // v0.18.5: the squad menu reads the groups, ownership and records
    friend class SquadUpgrade;                     // v0.21.131: power ranks in the record at the launch
    SquadLoadout() = default;
    UObject* LoadoutDefault();
    uint8_t* EngineRecord(const std::string& tag, int* index = nullptr);
    bool GroupAllowed(const Sdk::FNameRaw& tag, int group);
    std::vector<Sdk::FNameRaw> GroupWeapons(int group);           // the group's loadout names (config)
    bool FindInGroup(int group, const std::string& name, Sdk::FNameRaw& out);
    void RefreshOwned(bool force = false);
    bool Owned(const std::string& loadoutName, int group);
    UClass* WeaponClass(const Sdk::FNameRaw& name);
    bool Apply(APawn* pawn, const std::string& tag, int group, const Sdk::FNameRaw& weapon, std::string& why);
    void SendState(uint8_t slot, uint8_t result, const std::string& reason);
    void HandleRequest(uint8_t slot, const LoadoutRequestPacket& p);
    void HandleState(const LoadoutStatePacket& p);

    UObject* m_cdo = nullptr;
    std::unordered_map<std::string, int> m_owned;  // host: class name (lower) -> player variable value
    double m_ownedMs = -1e9;
    int m_ownedConfirmed = 0, m_ownedRead = 0;
    // Client view.
    bool m_haveState = false;
    LoadoutStatePacket m_state{};
    std::string m_status;
    SquadmateID m_askedFor = SquadmateID::None;
    uint64_t m_askedEpoch = 0;
    double m_askedMs = 0;
};

} // namespace ME3Coop
