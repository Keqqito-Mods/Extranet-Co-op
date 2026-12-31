#pragma once
// CoopRegen (v0.18.6, WORKLIST_2026-10-21 D-b, the user: "keep the regeneration style, but slow the client regen speed
// dramatically").
// Squadmates heal through SFXModule_DamageParty: every hit restarts a HealthRegenDelay timer (3 s by default) whose
// RegenFullHealth sets health straight to max. For the squadmates co-op players control, the host raises that pawn's own
// module's HealthRegenDelay (host setting, default 12 s; AI squadmates keep the game's) and, when RegenFullHealth fires,
// swallows it in the ProcessEvent hook (timers call through ProcessEvent) and raises health from where it is to max over
// the refill time instead (default 10 s); damage during the ramp stops it, and the game's next hit restarts its timer.
// The host sends both values (SquadRegenRules); a client applies the same to the squadmate it controls, so its bar agrees
// with the host's. Shields keep the game's own regen. The delay goes back to the module's value when the player releases
// the squadmate, the world changes or the session ends (it is a config value: saves don't store it). Game thread only.

#include <cstdint>
#include <vector>

#include "EngineBridge.hpp"
#include "Network/PacketDefs.hpp"

namespace ME3Coop {

class CoopRegen {
public:
    static CoopRegen& Get();
    void Initialize();
    void Tick();
    void OnSessionEnded();
    // ProcessEvent hook, before SFXModule_DamageParty.RegenFullHealth runs: false = we ramp instead (swallowed)
    bool OnRegenFullHealth(UObject* module);
    void ProbeRegen(const std::string& args);   // `regen [watch <s> | hurt <amount>]`: the targets, delay, health, shields; hurt <amount> off the health

private:
    CoopRegen() = default;
    std::vector<APawn*> Targets();
    UObject* DamageModuleOf(APawn* pawn);
    void RestoreAll(const char* why);
    void StartMissingTimer(APawn* pawn, UObject* module);   // v0.21.279 (E4727-1), host
    bool OwnModule(APawn* pawn, const UObject* module);   // v0.21.181: the pawn is in this world and the module is still its own
    void HandleRules(const SquadRegenRulesPacket& p);

    struct Applied { APawn* pawn; UObject* module; float origDelay; };
    std::vector<Applied> m_applied;
    int m_goneLogs = 0;
    struct Ramp { APawn* pawn; UObject* module; float from; double startMs; double durMs; float lastSet; };
    std::vector<Ramp> m_ramps;
    int m_delaySec = 0, m_refillSec = 0;          // in effect (host: its settings; client: the host's)
    int m_sentDelay = -1, m_sentRefill = -1;
    double m_sentMs = 0;
    uint64_t m_epoch = 0;
    int m_logs = 0;
    int m_timerLogs = 0;
    double m_timerLookMs = 0;
    double m_watchUntilMs = 0, m_watchNextMs = 0; // probe `regen watch <s>`: health every second
};

} // namespace ME3Coop
