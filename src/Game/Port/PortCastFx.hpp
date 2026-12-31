#pragma once
// v0.19.16 PortCastFx (ME1/ME2; overnight Track 3 item 5, as ME3's PowerCastFx of v0.18.4/5): other players' power
// casts on every screen.
//
// Host:   BioPawn.OnPowerCast(SFXPower) on its Shepard or a squadmate (its own, an AI one, or its copy of a co-op player's,
//         which it casts for that player) -> ME3's PowerCastFx packet {caster 0 = Shepard / squadmate id, power name,
//         target net id, aim} to every client except the one that controls that squadmate. Gated by `powerSync`, a
//         mission, connected clients; one per caster per 300 ms.
// Client: the copy of that caster (a puppet: never the squadmate we control, never our own player pawn) plays the cast
//         without its damage or effects (PortGame::CastSupport::fakeCast: the game's own fake-cast flag, then the
//         Disabled AI's UsePowerOnTarget). While a fake lasts (75 s from its last cast: buffs end with EffectUnapply) the
//         power script's OnImpact / EffectUnapply events are swallowed in the detour, so nothing is hurt, pushed or buffed
//         here even if a native path ignores the flag; the log counts them. A copy we come to control drops its fakes.
//         Not played: our Shepard copy of the host's (it has no AI while we control a squadmate), and powers that spawn or
//         spend something (drones, medi-gel, ammo).
// ME1 (v0.20.6): CastSupport through BioPowerScript.StartPhase and AddUsePower / SquadOrderUsePower (PortGameLE1.cpp).
//         v0.20.12: a fake's OnImpact on its own copy (a buff) is let through, so buff glows show on other screens.

#include <cstdint>
#include <string>
#include <unordered_map>
#include <vector>

#include "Network/PacketDefs.hpp"
#include "EngineBridge.hpp"

namespace ME3Coop {

class PortCastFx {
public:
    static PortCastFx& Get();
    void Initialize();
    void Tick();
    void OnSessionEnded();
    void OnPowerCast(UObject* pawn, void* parms);          // the detour (game thread)
    bool SwallowFakeImpact(UObject* script, bool unapply, const void* parms); // the detour (game thread)
    // cooptest castfx <tag|me> <power> [nearest|<tag>] [real|noflag|noswallow] | list | end: a fake cast on that pawn here
    // (its AI is switched off for it when it isn't a puppet, and back on 8 s later), with the target's health and shields
    // before and 3 s after and the swallowed impacts. real: a plain cast (no flag, nothing swallowed), for comparison.
    void Probe(const std::string& args);
    // v0.19.45 (me2-qa 000593: a client's fake of the host's Warp hurt its target here, 0 impacts swallowed, and the client
    // reported the drop, so the host counted the Warp twice): true while a fake of someone else's cast may still be hurting
    // `victim` here (its target, or within 800 units of it, for 6 s from the play). PortCombat sends no damage report for
    // such a drop (the caster's game already counted it); `why` names the fake.
    bool FakeMayHurt(const APawn* victim, std::string* why) const;
    // v0.19.53 (ME2, the 3 Nov session's C3): a client that asked the host for its squadmate's power plays the look of that
    // cast on its own pawn (CastSupport::ownCast; no damage, impacts swallowed; the report guard lasts 2.5 s, not 6).
    void PlayOwn(APawn* me, const std::string& power, AActor* target);
    // v0.21.237 (ME2): the death power (the mech's explosion) our copy of a host enemy is about to cast as it dies: its impacts are
    // swallowed as any fake's. `power` is the BioPower; the caller sets its no-damage flag, the fake's end takes it off.
    void TrackDeathPower(APawn* copy, UObject* script, UObject* power, const std::string& name, bool swallow) { Track(copy, script, power, name, nullptr, swallow); }
    // v0.21.335 (ME2): a co-op player's melee shown on a copy here: the swing only, its impact swallowed
    bool PlayMelee(APawn* copy, const std::string& power, AActor* target, const std::string& who) { return Play(copy, power, target, false, true, who); }
    struct Stats { uint32_t sent = 0, played = 0, refused = 0, impactsSwallowed = 0, unappliesSwallowed = 0; };
    Stats GetStats() const { return m_stats; }

private:
    PortCastFx() = default;
    bool Resolve();
    void HandleCast(const PowerCastFxPacket& p);
    void HandleEnemyCast(const EnemyCastFxPacket& p);   // v0.21.144 (ME1 G3)
    void SendEnemyCast(APawn* pawn, const std::string& power, AActor* target, const FVector& aim);   // host (ME1 G3)
    bool Play(APawn* copy, const std::string& power, AActor* target, bool noFlag, bool swallow, const std::string& why);
    void EndFake(size_t index, const char* why);
    void EndAll(const char* why);

    // v0.19.117 (O6): pets our fakes spawned, AI switched off
    void TamePets(double now);
    std::vector<APawn*> m_tamed;
    double m_tameNextMs = 0;
    struct Fake {
        APawn* copy = nullptr;
        UObject* script = nullptr;
        UObject* power = nullptr;         // what the flag is on (ME2: the BioPower)
        std::string name;                 // the power's name, for the log
        bool swallow = true;
        double startMs = 0, untilMs = 0;
        uint32_t impacts = 0, unapplies = 0;
        uint32_t selfLet = 0;             // v0.20.12 (ME1): impacts on the copy itself let through (a buff's look)
        bool loggedImpact = false;        // v0.20.12: the first impact's caster and impacted actor logged
        bool ran = false;                 // v0.20.13 (ME1 000510): the copy's own cast event (StartPhase) seen here
        bool reported = false;            // the 3 s line
        AActor* target = nullptr;         // probe: health before / after
        float targetH = -1, targetS = -1;
        bool own = false;                 // v0.19.53: the look of our own squadmate's cast (its copy is our pawn)
        double guardMs = 6000.0;          // v0.19.53: how long FakeMayHurt covers its target (own casts 2500)
    };
    Fake* Track(APawn* copy, UObject* script, UObject* pw, const std::string& power, AActor* target, bool swallow);
    std::vector<Fake> m_fakes;
    int m_unmatchedLogs = 0;              // v0.19.45: OnImpact/EffectUnapply in a new fake's first 6 s on a script no fake names (12 per fake)
    uint64_t m_epoch = 0;
    bool m_resolved = false, m_loggedUnsupported = false;
    double m_nextResolveMs = 0;
    struct LastSent { APawn* pawn; double ms; };
    std::vector<LastSent> m_lastSent;
    // probe: a pawn whose AI we switched off for a test cast, back on at that time
    APawn* m_probeWoke = nullptr;
    double m_probeWakeMs = 0;
    // v0.20.11 (ME1 000497: Shepard's Barrier left no client line; one cap of 60 for every power had been used by Tali's
    // casts): each power name has its own count, so a new power always logs its first lines.
    std::unordered_map<std::string, int> m_logsBy;
    // v0.20.18 (ME1 000547): counted per caster and power (Tali's EMPs used up the EMP lines before Shepard's came)
    bool LogFor(const std::string& who, const std::string& power) { int& n = m_logsBy[who + "|" + power]; ++n; return n <= 12 || n % 25 == 0; }
    int m_beaconLogs = 0;
    Stats m_stats;
};

} // namespace ME3Coop
