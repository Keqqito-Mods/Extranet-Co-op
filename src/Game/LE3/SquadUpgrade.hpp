#pragma once
// SquadUpgrade: clients manage their own squadmate (v0.8.0, roadmap stage 3 item 25, first part).
//
// The client's overlay shows its squadmate's powers, ranks and unspent talent points (read from its
// own copy, which came from the host's save). "Spend points" asks the host to run the game's own
// BioLevelUpSystem.AutoLevelUpPowers(pawn) on its copy (static; called on the class default object);
// when the host confirms, the client runs it on its copy too, so both games agree until the next save
// load. Choosing ranks and evolutions by hand, and weapon/armour loadouts, stay on the host's squad
// screen for now: they write power ranks that end up in the host's save, and the game's checks
// (unlocks, rank costs, evolutions) would have to be rebuilt outside the game's own screen.
// Game thread only (the overlay queues the request).

#include <string>
#include <vector>

#include "GameState.hpp"

#include "Network/PacketDefs.hpp"
#include "EngineBridge.hpp"

namespace ME3Coop {

class SquadUpgrade {
public:
    static SquadUpgrade& Get();
    void Initialize();
    void RequestAutoLevel();                       // client (queued from the overlay)
    void Fill(std::vector<SquadPowerRow>& powers, int& points, std::string& status);   // snapshot (game thread)
    void RequestRank(const std::string& power, int evo);   // client (queued from the overlay); evo 1/2 from rank 4
    void ProbeAutoLevel(APawn* pawn);              // autolevel <tag>: run the game's auto level-up here (single PC)
    void ProbeRankUp(const std::string& args);    // rankup <tag> <power> [evo 1|2]: buy one rank here (single PC)
    void ProbeLoadout(const std::string& tag);     // loadout <tag>: save record loadout + live inventory (groundwork)

    // A power on the pawn by name: "ConcussiveShot", "SFXPower_ConcussiveShot" or "SFXPowerCustomAction_..." (v0.10.1).
    UObject* FindPower(APawn* pawn, const std::string& power);
    // v0.10.0: one rank the way SFXGUI_SquadRecord.PurchasePowerRank does it (IncreaseRank + EvolvePower); public since
    // v0.18.10 (ExtraPowers buys rank 1 of a learned power with it)
    bool RankUp(APawn* pawn, const std::string& power, int evo, std::string& why);
    // v0.21.131 (me3-qa 003537: the launch's squad menu listed no powers): with no squadmate pawn in this area (the Normandy's
    // squad selection) the squadmate's FHenchmanSaveRecord in SFXEngine.HenchmanRecords holds its powers and points, as
    // SFXGUI_Store.TalentResetHelper edits them; the costs are SFXPowerCustomAction's default RankCosts, as there
    static uint8_t* RecordOf(SquadmateID id);
    bool RecordRankUp(uint8_t* rec, const std::string& power, int evo, std::string& why);
    static void RecordEvolved(uint8_t* rec, const std::string& power, int evolved[6]);   // 0 none, 1 A, 2 B at each rank
private:
    SquadUpgrade() = default;
    bool AutoLevel(APawn* pawn, int& before, int& after, std::string& why);
    void HandleRequest(uint8_t slot, const SquadUpgradeRequestPacket& p);
    void HandleResult(const SquadUpgradeResultPacket& p);
    void HandleRankRequest(uint8_t slot, const SquadRankRequestPacket& p);
    void HandleRankResult(const SquadRankResultPacket& p);
    UObject* LevelUpSystemDefault();

    UObject* m_cdo = nullptr;
    int DefaultRankCost(int cur);
    UObject* m_powerCdo = nullptr;
    std::string m_status;
};

} // namespace ME3Coop
