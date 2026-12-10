#pragma once
// StateReport (v0.21.23, automation plan item 1): ME3's provider for the shared state net (src/Game/Common/StateNet.hpp).
// In a mission it reports, round robin (a full pass about every 2 s, a few actors per tick):
//   * each player's body (name "player<slot>": the host's Shepard, each client's claimed squadmate, as SquadManager::PawnForSlot
//     gives it on this screen): location, health, crouch, cover, weapon, hidden;
//   * the unclaimed squadmates (name "squad.<tag>"): present, location, health, hidden;
//   * the host's enemies and NPCs (name "<class>#<CombatSync net id>"): present, location, health, hidden. A client leaves out
//     its own pawns the host doesn't have (CombatSync hides those; EnemyCensus reports the missing ones).
// v0.21.25 (automation item 2): it also tells StuckWatch (src/Game/Common/StuckWatch.hpp) every tick what keeps our player
// from playing: loading, down, a conversation (id = the conversation object's name, the same on every screen), a cinematic or
// scene, a menu/galaxy mode, the mod's own input lock, or move input off with none of those (OrphanInput).
// Game thread only; reads only live pawns (IsLiveObject), IsA BioPawn before BioPawn fields.

#include <cstdint>
#include <string>
#include <vector>
#include <unordered_map>

#include "EngineBridge.hpp"

namespace ME3Coop {

class StateReport {
public:
    static StateReport& Get();
    void Tick();                 // game thread, before StateNet::Tick
private:
    StateReport() = default;
    struct Target { APawn* pawn = nullptr; std::string name; int kind = 0; };   // kind 0 player, 1 squad, 2 enemy/NPC
    void Rebuild();
    void ReportOne(const Target& t);
    void ObserveStuck();
    std::vector<Target> m_targets;
    size_t m_next = 0;
    double m_cycleMs = 0;
    uint64_t m_epoch = ~0ull;
    struct LastAt { FVector at; double ms = 0; };
    std::unordered_map<std::string, LastAt> m_lastAt;   // v0.21.29: our previous sample per name (still or moving)
};

} // namespace ME3Coop
