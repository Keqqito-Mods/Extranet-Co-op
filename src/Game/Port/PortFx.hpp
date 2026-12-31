#pragma once
// v0.19.0 PortFx (ME1/ME2): what other machines' guns look like here (ME3's PuppetFx shots, protocol 417, and enemy fire,
// protocol 430). Cosmetic only: damage stays with the host's model.
//   Players: the shooter's game counts its own pawn's shots (Pawn.ShotCount, which Pawn.WeaponFired raises and
//            WeaponStoppedFiring resets) and sends them with the last hit location (Pawn.FlashLocation) at most every 50 ms
//            (ShotFired; the host relays a client's to the others). The others replay them on that player's character
//            here with Pawn.FlashLocationUpdated(weapon, hit, TRUE): the weapon's own muzzle flash, sound, tracer, impact.
//   Enemies: puppets on clients never fire, so the host sends each of its enemies' shots since the last check (EnemyFire,
//            10 a second) and clients replay them on their copy.

#include <cstdint>
#include <string>
#include <unordered_map>

#include "Network/PacketDefs.hpp"
#include "EngineBridge.hpp"

namespace ME3Coop {

// v0.19.115 (O6, ME3's HitFlash for ME2): a client's own squadmate is hit on the host only, so its game plays none of a
// player's hit feedback. A game that can play it registers this; `from` is the enemy whose replayed shot last landed
// near us (1.5 s), or null. Optional (ME1 registers none).
namespace PortGame {
struct HitFeelSupport {
    bool (*play)(APawn* own, APawn* from, std::string* what) = nullptr;   // true = played; `what` names what it did
};
const HitFeelSupport* GetHitFeelSupport();
void RegisterHitFeelSupport(const HitFeelSupport* support);
// v0.21.12 (ME1 D1/D8, the 13-14 Nov session: nobody saw another player fire): a game whose weapons don't count their shots in
// Pawn.ShotCount / FlashLocation, and whose Pawn.FlashLocationUpdated draws nothing, registers its own shot source and replay.
//   count: the shots so far of the weapon `pawn` holds (*weapon = that weapon); -1 = none counted. A drop is a new count from 0.
//   aim:   where a shot of `pawn` goes (own = our own player's pawn: the camera's line); false = unknown (2000 ahead).
//   play:  shows `shots` shots on a copy, cosmetic only (no damage); `what` says what it did. stop: its firing effects off.
// ME2 registers none (Pawn.ShotCount and FlashLocationUpdated, as before).
struct ShotSupport {
    int32_t (*count)(APawn* pawn, UObject** weapon) = nullptr;
    bool (*aim)(APawn* pawn, bool own, FVector& hit) = nullptr;
    bool (*play)(APawn* pawn, int shots, const FVector& hit, std::string* what) = nullptr;
    void (*stop)(APawn* pawn) = nullptr;
};
const ShotSupport* GetShotSupport();
void RegisterShotSupport(const ShotSupport* support);
}

class PortFx {
public:
    static PortFx& Get();
    void Initialize();
    void Tick();
    void OnSessionEnded();
    // v0.19.115 (O6): the host's vitals show our squadmate lost `drop` (health + shields): its hit feedback here
    void OnOwnHit(APawn* own, float drop);
    double LastEnemyFireMs() const { return m_enemyFireMs; }   // client: the host's last word of an enemy's shot (PortRejoin)
    double LastOwnShotMs() const { return m_lastSendMs; }

private:
    PortFx() = default;
    void SendOwnShots(double now);
    void HostEnemyFire(double now);
    // v0.21.287: the 60 s enemy-fire counts line; v0.21.298: idle = a client's tick, which also logs the counts once 10 s pass
    // with no packet (003603: the fight's packets stopped within the minute, so the client never logged its counts)
    void EnemyFireCountTick(bool host, bool idle = false);
    void Replay(APawn* pawn, int shots, const FVector& hit, bool vehicle = false);   // vehicle: v0.19.182, no replayable check
    void StopIdle(double now);

    APawn* m_ownPawn = nullptr;
    UObject* m_ownWeapon = nullptr;   // v0.21.12: the weapon a ShotSupport counted
    int32_t m_ownLastCount = 0;
    int m_ownPending = 0;
    FVector m_ownHit;
    void NoteOwnTarget(APawn* shooter);   // C2 (ME1 528, ME2 522)
    uint32_t m_ownTargetId = 0;           // who that hit landed at (net id, 0 = nobody)
    FVector m_ownRel{};                   // and where, relative to it
    double m_enemyFireMs = 0;
    double m_lastSendMs = 0, m_lastEnemyMs = 0;
    uint64_t m_epoch = 0;
    std::unordered_map<uint32_t, int32_t> m_enemyCounts;   // host: enemy id -> ShotCount at the last check
    std::unordered_map<uint32_t, UObject*> m_enemyWeapons; // v0.21.12: host, with a ShotSupport: enemy id -> the weapon counted
    std::unordered_map<APawn*, double> m_firingUntil;      // pawns we replayed shots on -> when to stop their effects
    int m_replayLogs = 0, m_sendLogs = 0;
    APawn* m_lastShooter = nullptr;   // v0.19.115: the enemy whose replayed shot last landed near our squadmate
    double m_lastShotAtUsMs = 0, m_lastHitFeelMs = 0;
    int m_hitFeelLogs = 0;
};

} // namespace ME3Coop
