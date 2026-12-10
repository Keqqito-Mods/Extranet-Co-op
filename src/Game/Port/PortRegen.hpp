#pragma once
// v0.19.10 PortRegen (ME1/ME2; overnight Track 3 item 7, the user's 21 Oct decision D-b, as ME3's CoopRegen of v0.18.6):
// a squadmate a co-op player controls gets its health back slower than the game's AI squadmates, by host settings
// (CoopSettings squadRegenDelaySec / squadRegenRefillSec, sent to clients as ME3's SquadRegenRules 0x5C every 5 s).
//
// ME2: SFXModule_DamageParty.Regen adds MaxHealth * HealthRegenRate per second (0.5: a full bar in 2 s) while
// bHealthRegenerates and no shield waits to recharge. On the host's copy of each player's squadmate and on the client's
// possessed one (the same rule on both screens, so the client's bar doesn't jump at the host's vitals):
//   * a hit (health dropped, or TimeLastHurt moved) switches bHealthRegenerates off for `delay` seconds;
//   * then the rate is set so the health climbs from where it stands to full over `refill` seconds (0 = the game's rate);
//   * a squadmate no player controls any more gets the game's values back.
// ME1: PortGame::ReadRegen says no (no health regen of that kind); the module logs it once and does nothing.

#include <cstdint>
#include <string>
#include <vector>

#include "Network/PacketDefs.hpp"
#include "EngineBridge.hpp"

namespace ME3Coop {

class PortRegen {
public:
    static PortRegen& Get();
    void Initialize();
    void Tick();
    void OnSessionEnded();
    // cooptest regen [watch <s> | hurt <n> [watch <s>] | set <delay> <refill>]: state of each target; hurt takes n health off the first
    // target as a hit does; set changes the host's settings.
    void Probe(const std::string& args);
    int DelaySec() const { return m_delaySec; }
    int RefillSec() const { return m_refillSec; }

private:
    PortRegen() = default;
    struct Applied {
        APawn* pawn = nullptr;
        UObject* module = nullptr;
        float origRate = 0.5f;
        bool origRegen = true;
        float lastHealth = -1.0f;
        float lastHurtTime = 0;      // the module's TimeLastHurt as last seen
        double hurtMs = 0;           // our clock at the last hit (0: none seen)
        bool waiting = false;        // inside the delay after a hit
        float rampRate = -1.0f;      // the rate of the refill under way (-1: the game's)
        bool effectHeld = false;     // v0.19.13 (Q1): its regen game effect held at 0 (PortGame::HoldEffectRegen)
        bool down = false;           // v0.19.33 (000519): down: no regen, no refill until it is up again
        float lastMax = -1.0f;       // ME2 v0.21.54: its maximum health as last seen (a passive that raises it keeps the share)
    };
    std::vector<APawn*> Targets();
    void Restore(Applied& a, const char* why);
    void RestoreAll(const char* why);
    void HandleRules(const SquadRegenRulesPacket& p);

    std::vector<Applied> m_applied;
    uint64_t m_epoch = 0;
    int m_delaySec = 0, m_refillSec = 0;    // 0 = the game's own
    int m_sentDelay = -1, m_sentRefill = -1;
    double m_sentMs = 0;
    double m_watchUntilMs = 0, m_watchNextMs = 0;
    int m_logs = 0;
    bool m_loggedUnsupported = false;
    bool m_gotRules = false;                // client: the host's SquadRegenRules came this session
};

} // namespace ME3Coop
