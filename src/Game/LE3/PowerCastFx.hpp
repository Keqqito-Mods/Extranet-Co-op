#pragma once
// PowerCastFx (v0.18.4, WORKLIST_2026-10-20b D1): other players' power casts and grenades, visible on every screen.
//
// ME3's single-player code keeps multiplayer's remote-cast path: on a pawn whose Actor.Role is ROLE_SimulatedProxy,
// BioPawn.StartPowerCustomAction plays the cast animation, the caster crust and the release effect, and at release
// SFXPowerCustomAction.ReleaseProjectilePower returns None (no projectile) while OnPowerDetonated plays the detonation
// effect but applies impacts only for ROLE_Authority. Target None keeps BioPawn.OnCastAt (Kismet BioSeqEvt_OnCastAt)
// from firing on the client; the aim location still places instant detonations. Impacts are not replayed through
// ClientDoCustomActionImpact (it runs DoPowerDetonatedForActor -> ImpactWithPower: real damage); a client plays
// PlayImpactEffects (the target crust) instead. Probe results (RUNT 000130-000134, TESTING.md "v0.18.4"):
//   - single player fills BioPawn.ReplicatedCustomActionInfo for real casts (TriggerCounter, action 132, power index);
//   - simulated-proxy casts play and release on Shepard and squadmates and change no health (Overload, Reave);
//   - the real projectile spawned with the caster at authority for that one call (ReleaseProjectilePower) flies and
//     explodes and hurts nobody while the caster is a simulated proxy (Warp, Throw, Lift Grenade); a real Warp kills;
//   - Singularity's field ticks (pull, damage, its timer) only for an authority caster: restoring the role while the field
//     is up made it hurt (000134), so lingering powers are switched off before the role comes back;
//   - drones, turrets, decoys and mines spawn only for an authority caster (their code), so copies spawn none;
//   - a grenade power's ReleasePower spends a grenade on the copy: the count is put back; so is the copy's cooldown.
//
// Host: watches ReplicatedCustomActionInfo.TriggerCounter on party pawns (Shepard and squadmates, its re-casts of
// clients' powers included) and sends PowerCastFx (caster, power, aim, target, projectile/grenade flags) to every client
// except the one whose own squadmate cast (it already played it).
// Client: plays it on its copy of the caster (never on the pawn it controls) as described above.
//
// Probes (one PC):
//   powerwatch [seconds] [all]  log every cast start/release on party pawns (all: every pawn): custom action, power,
//                               type, projectile class, aim, Role, and ReplicatedCustomActionInfo
//   castsim <tag> <power> [sim|proj|real] [aimtag]   cast on a pawn as a simulated proxy (proj: plus the projectile) or
//                               for real; reports health, cooldown, grenades and the release
//   impactfx <castertag> <power> <targettag> [reaction]   the power's impact crust + a reaction on the target
// Game thread only.

#include <string>
#include <unordered_map>
#include <vector>

#include "Network/PacketDefs.hpp"
#include "EngineBridge.hpp"

namespace ME3Coop {

struct GameSnapshot;

class PowerCastFx {
public:
    static PowerCastFx& Get();
    void Initialize();
    void Tick();
    void OnSessionEnded();
    void ProbeWatch(const std::string& args);
    void ProbeCast(APawn* caster, const std::string& power, const std::string& mode, APawn* aim);
    void ProbeImpact(APawn* caster, const std::string& power, APawn* target, int reaction);
    // v0.18.84 (6 Nov session, problem 3): a host cast is being replayed on this copy (until its release, 2.5 s at most);
    // PuppetFx keeps the copy out of cover meanwhile
    bool CastingOn(const APawn* pawn) const;

private:
    PowerCastFx() = default;
    // host
    void HostTick();
    // client
    void HandleCast(const PowerCastFxPacket& p);
    void ReplayTick(double now);
    void EndReplay(size_t i, const char* why);
    void EndAllReplays(const char* why);
    // probes
    void WatchTick(double now);
    void CheckTick(double now);
    void EndCheck(const char* why);
    std::string Describe(APawn* pawn, UObject* power) const;

    // host: last ReplicatedCustomActionInfo.TriggerCounter per party pawn
    std::unordered_map<APawn*, int32_t> m_triggers;
    // v0.18.6 (T7.2): host: each party pawn's buff (Tech Armor / Barrier / Fortification) as last sent, and when
    std::unordered_map<APawn*, std::string> m_buffs;
    double m_nextBuffMs = 0, m_buffResendMs = 0;
    int m_buffLogs = 0;
    struct BuffCheck { APawn* pawn = nullptr; std::string power; double atMs = 0; };   // v0.18.8b (22c C2)
    std::vector<BuffCheck> m_buffChecks;
    void BuffCheckTick(double now);
    static bool InMissionForBuffs();
    void HostBuffTick(double now);
    void HandleBuff(APawn* pawn, const PowerCastFxPacket& p, const std::string& name);
    bool ShowGlow(APawn* pawn, UObject* power, const std::string& name);   // v0.18.13 (J2)
    // v0.18.10 (B1): host: when a Tech Armor cast met a live armour (its detonation); client: the shells we draw
    std::unordered_map<APawn*, double> m_detonateMs;
    struct Glow { UObject* templ = nullptr; uint32_t guid[4] = {}; std::string power; };
    std::unordered_map<APawn*, Glow> m_glows;
    // v0.21.20 (ME3 demo 30 Nov, item 3: the host's Tech Armor shell hung in the air while its Shepard was hidden in a scene):
    // a shell whose pawn is hidden is taken off and put back when the pawn shows again (power, name)
    struct HiddenGlow { UObject* power = nullptr; std::string name; };
    std::unordered_map<APawn*, HiddenGlow> m_hiddenGlows;
    double m_copyArmourCheckMs = 0;   // v0.21.31: other players' hidden bodies with our game's own armour shell
    double m_shellCleanedMs[kMaxPlayers] = {};   // v0.21.46: when each slot's hidden body last lost our game's shell (V2120-3 check)
    void StopGlow(APawn* pawn, const char* why);
    void StopAllGlows(const char* why);
    void GlowTick();
    int m_sentLogs = 0, m_playedLogs = 0;
    int m_skipLogs = 0;                  // v0.18.15 (L8.2): the host's own actions not sent, logged with why
    // v0.21.20 (ME3 demo 30 Nov, item 5: the host couldn't cast near the end, cause unknown): host: why Shepard's powers are
    // refused, logged when a power-wheel close starts no cast, and when every power stays refused for 20 s outside scenes
    void HostPowerWatch(double now);
    std::string HostPowerState(APawn* me, int* usable, bool ask = true) const;   // ask: also call the game's CanUsePower and cooldowns
    double m_powerNextMs = 0, m_powerNoneSinceMs = 0, m_wheelCheckAtMs = 0;
    int m_lastMode = -1, m_powerLogs = 0, m_wheelTrigger = 0;
    bool m_wheelOpenSeen = false;   // v0.21.47: m_wheelTrigger holds the count at the wheel's opening
    bool m_powerNoneLogged = false;
    uint64_t m_powerLoadEpoch = 0;       // v0.21.38: the host's power state logged once per world, in game mode 0
    int m_powerLoadLogs = 0;
    uint64_t m_powerSettledEpoch = 0;    // v0.21.286 (E466-2)
    double m_powerSettledMs = 0;
    uint32_t m_sent = 0, m_played = 0;

    // client: a host cast playing on a copy
    struct Replay {
        APawn* pawn = nullptr;
        UObject* power = nullptr;
        uint8_t oldRole = 0;
        float cooldown = 0;
        int grenades = -1;
        bool projectile = false, released = false, crustPlayed = false;
        bool forced = false;            // v0.18.15 (L8.1): released by us (the copy's cast never got to its release)
        uint32_t targetNetID = 0;
        UObject* projectileObj = nullptr;
        double startMs = 0, crustAtMs = 0, endMs = 0;
        std::string name;
        // v0.18.86 (QA 000906: from cover the copy was out of cover after 1 ms and the game took the cast, yet it never released
        // and its custom action read 0 at 1.5 s): the first 1.5 s are traced, and a cast whose action is gone within 300 ms with
        // nothing released is started once more
        int idx = 0; float aim[3] = { 0, 0, 0 };
        bool fromCover = false, retried = false;
        int lastCa = -2, lastCover = -1, traces = 0;
    };
    std::vector<Replay> m_replays;
    // v0.18.85 (QA 000905: from cover the copy left cover but its cast never ran, custom action 0 at 1.5 s): a host cast on a
    // copy in cover waits until LeaveCover has finished (no cover link, no custom action; 0.8 s at most), then starts
    struct Deferred { PowerCastFxPacket p; APawn* pawn = nullptr; double sinceMs = 0; uint64_t epoch = 0; };
    std::vector<Deferred> m_deferred;
    bool m_noDefer = false;
    void DeferredTick(double now);
    uint64_t m_epoch = 0;

    // probes
    struct Seen { int action = -1, power = -1, trigger = -1; bool released = false; };
    std::unordered_map<APawn*, Seen> m_seen;
    double m_watchUntilMs = 0;
    bool m_watchAll = false;
    int m_watchLogs = 0;

    // a probe cast or impact under watch
    struct Check {
        bool active = false, impact = false, simulated = false, projectile = false, releasedSeen = false;
        int grenades = -1;
        APawn* caster = nullptr;
        APawn* other = nullptr;           // the aim pawn (cast) or the target (impact)
        UObject* power = nullptr;
        uint8_t oldRole = 0;
        double startMs = 0, untilMs = 0;
        float casterHealth = -1, casterShields = -1, otherHealth = -1, otherShields = -1, cooldown = -1;
        uint64_t epoch = 0;
        std::string label;
    } m_check;
};

} // namespace ME3Coop
