#pragma once
// ComboSync: cross-player power combos (v0.8.0, roadmap stage 3 item 24).
//
// With item 20 every power that matters lands in the host's game (clients' casts are re-cast there),
// so primers and detonators from different players already combine natively on the host. What was
// missing is the explosion on the clients. ME3's multiplayer code does exactly this:
// SFXPowerCustomAction.DoPowerCombo -> ReplicatePowerCombo fills the detonator's
// BioPawn.ReplicatedPowerComboInfo and bumps its TriggerCounter (it runs in single player too: the
// pawn is ROLE_Authority), and on remote machines BioPawn.PowerComboInfoUpdated replays it through
// ClientDoPowerCombo. The host watches the counter on party pawns and sends PowerComboFx; clients fill
// the same struct on their copy of the detonator and call PowerComboInfoUpdated. The replayed
// explosion's damage on a client's copy is dropped from its damage reports (the host already dealt it).
// The client whose own squadmate detonated already saw its local combo and is skipped. Game thread only.

#include <unordered_map>

#include "Network/PacketDefs.hpp"
#include "EngineBridge.hpp"

namespace ME3Coop {

class ComboSync {
public:
    static ComboSync& Get();
    void Initialize();
    void Tick();

private:
    ComboSync() = default;
    void HostTick();
    void HandleCombo(const PowerComboFxPacket& p);
    uint8_t WhoOf(APawn* pawn, uint32_t* enemyId);
    APawn* PawnOfWho(uint8_t who, uint32_t enemyId);

    std::unordered_map<APawn*, uint8_t> m_counters;   // host: last TriggerCounter per party pawn
    uint64_t m_epoch = 0;
    int m_logs = 0;
};

} // namespace ME3Coop
