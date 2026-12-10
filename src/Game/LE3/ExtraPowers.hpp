#pragma once
// ExtraPowers (v0.18.10, WORKLIST_2026-10-23 B4 / WORKLIST_2026-10-20c S6): powers beyond a squadmate's own, from the
// game's existing power classes.
//
// Persistence (every PC, with or without a session): SFXPowerManager.SavePowers writes every power a squadmate has into
// its HenchmanSaveRecord.Powers, but SFXPowerManager.LoadPowers adds a missing class only for SFXPawn_Player (and only a
// bonus power): a henchman's added power was dropped on every load while its spent points stayed spent (RUNT 000218).
// LoadPowers is a script call from script (LoadPawnPowers <- InitializePowerList), which never reaches ProcessEvent, so a
// tick does it after the game: once per henchman pawn per world, each record of the loaded save whose class the pawn
// lacks is added back (SFXPowerManager.AddPower, the class through SFXEngine.GetSeekFreeObject) and given the record's
// rank, wheel slot and evolutions as LoadPowers would. A class that doesn't load is logged and its ranks' points are
// refunded (1 + 2 + ... + rank, the squadmates' rank costs). Clients load the host's save, so they do the same.
//
// Learning (S6; host setting "extraPowers", on since 12 Nov; at most "extraPowerMax" per squadmate, 0-3): the co-op squad menu's
// "Learn a power" list is the pool below minus what the squadmate has, its own power ids and passives. A request goes to
// the host (LearnPowerRequest), which checks the setting, the pool, the limit and the points, adds the power on its copy
// (AddPower), buys rank 1 the way a rank is bought (SquadUpgrade::RankUp: the rank-1 cost is spent) and answers
// (LearnPowerResult); the client then does the same on its copy and takes the host's point count. Remove refunds what the
// power's ranks cost (RankCosts) and runs RemovePower; "remove all" does that for every extra power. "Extra" = a power
// whose class isn't in the pawn's archetype's PowerCustomActionClasses. The host also sends its rules (allowed, max) every
// 5 s with action kLearnRules, so the menu can say why the list is greyed.
// Probes: `extrapowers [tag]` (records vs the pawn, the pool, the rules), `learn <tag> <class|name>`,
// `unlearn <tag> <class|name|all>` (host / single player, no packets).
// Game thread only, except Request (queues to the game thread).

#include <string>
#include <unordered_map>
#include <unordered_set>
#include <vector>

#include "Network/PacketDefs.hpp"
#include "EngineBridge.hpp"

namespace ME3Coop {

struct SquadMenuView;

class ExtraPowers {
public:
    static ExtraPowers& Get();
    void Initialize();
    void Tick();
    void OnSessionEnded();

    // client (from the menu, any thread): learn / remove one / remove all for the squadmate we play
    void Request(uint8_t action, const std::string& powerClass);
    // the squad menu's Abilities tab: marks extra powers, fills the learnable list and the status
    void FillView(APawn* pawn, SquadMenuView& v);
    void Probe(const std::string& cmd, const std::string& args);

    struct PoolEntry { const char* path; const char* label; };

private:
    ExtraPowers() = default;
    void PersistTick();
    void ReAddFromRecord(APawn* pawn, const uint8_t* rec);   // logs each power it re-adds, leaves out or refunds
    // host
    void HandleRequest(uint8_t slot, const LearnPowerRequestPacket& p);
    void SendRules(double now);
    // client
    void HandleResult(const LearnPowerResultPacket& p);
    // both: the change itself on a pawn (host: with the checks; client: as the host did it)
    bool Learn(APawn* pawn, const std::string& path, bool check, std::string& why);
    bool Unlearn(APawn* pawn, const std::string& path, std::string& why, int* refunded);
    int UnlearnAll(APawn* pawn, std::string& why);

    UClass* LoadPowerClass(const std::string& path);
    // v0.18.12 (G1): classes compare by name, so a class loaded again after an in-game reload is still the same power
    bool IsOwnPower(APawn* pawn, const std::string& className);   // in the archetype's (or class default's) PowerCustomActionClasses
    bool IsOwnPower(APawn* pawn, UObject* powerClass);
    std::vector<UObject*> ExtrasOf(APawn* pawn);           // the pawn's extra power objects
    UObject* PowerOfClass(APawn* pawn, const std::string& className);   // "SFXPowerCustomAction_Warp" or a full path
    UObject* PowerOfClass(APawn* pawn, UObject* powerClass);
    static std::string ResolvePath(const std::string& nameOrPath);   // "Warp" -> "SFXGameContent.SFXPowerCustomAction_Warp"
    int MaxExtra() const;
    std::string LabelOf(const std::string& path) const;   // "SFXGameContent.SFXPowerCustomAction_Warp" -> "Warp"
    std::string RulesText() const;

    uint64_t m_epoch = 0;
    std::unordered_set<APawn*> m_persisted;               // henchmen handled in this world
    std::unordered_map<APawn*, double> m_firstSeen;       // v0.18.11 (F1): when a henchman was first seen in this world
    double m_persistMs = 0, m_rulesMs = 0;
    // v0.18.13 (WORKLIST_2026-10-24 J5): host: the party's extras to every client every 10 s; client: added where missing
    double m_syncMs = 0, m_settledSinceMs = 0;
    int m_syncLogs = 0;
    void SendSync(double now);
    void HandleSync(const LearnPowerResultPacket& p);
    int m_persistLogs = 0;
    void PersistLog(const std::string& line);              // "ExtraPowers: " + line, 60 a session
    // client: the host's rules and the last answer
    bool m_allowed = false, m_haveRules = false;
    int m_max = 0;
    std::string m_status;
    // the pool's text (filled once: loading the classes touches seek-free packages)
    struct PoolText { std::string path, name, desc; int cost = -1; int32_t id = 0; int32_t icon = 0; bool loaded = false, tried = false; };
    std::vector<PoolText> m_pool;
    void HandleSyncEnd(const LearnPowerResultPacket& p);   // v0.18.16 (protocol 442)
    std::unordered_map<uint8_t, std::vector<std::string>> m_syncListed;   // client: the host's current list per squadmate (lower case)
    size_t m_poolNext = 0;
};

} // namespace ME3Coop
