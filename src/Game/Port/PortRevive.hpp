#pragma once
// v0.19.1 PortRevive (ME1/ME2; WORKLIST_2026-10-20 R5, user decision 2026-10-20: a co-op revive of the host's Shepard,
// which neither game has). ME3's host-downed path (v0.4.9-v0.8.1) on the port interface, with a revive made for the
// ports: no squadmate of theirs has Unity.
//   Host:   while players are connected in a mission, Shepard can't drop below 1 health (min-1 flags). A hit that would
//           have killed him downs him instead: input locked, health held at 1 (no regeneration), a bleed-out clock
//           (setting, 45 s in the ports). A client's ReviveRequest (method 1, medi-gel) spends 1 of the squad's medi-gel
//           and gets him up at 50% health. He dies the game's way (a game over, everyone reloads) when the clock runs
//           out, the squad has no medi-gel, every co-op player is down too, or the last player leaves.
//   Client: while the host is down, holding the co-op Use key (or the pad's A) for 2 s with our squadmate within
//           300 units of the host's Shepard asks for the revive; the overlay's button asks from anywhere.
// Unchanged: squadmates go down and up as in the base game; outside a session Shepard dies normally.
// Game thread only.

#include <cstdint>
#include <string>

#include "Network/PacketDefs.hpp"
#include "EngineBridge.hpp"

namespace ME3Coop {

struct GameSnapshot;

class PortRevive {
public:
    static PortRevive& Get();
    void Initialize();
    void Tick();
    void OnSessionEnded();
    bool HostDowned() const { return m_downed; }
    // ME1 v0.21.224 (DownPoseLE1): client: the host's vitals say he is down; his last down ended in his death (health 0)
    bool HostDownSeen() const { return m_hostDowned; }
    bool HostDiedSeen() const { return m_hostDiedSeen; }
    bool DiedHere(const APawn* p) const { return p && p == m_diedPawn; }   // v0.21.65: host: this Shepard died by the co-op revive's Die
    // Host: what the vitals carry. Client: what they brought (PortSquad::ApplyVitals).
    int MedigelForVitals() const;
    uint16_t BleedTenths() const;
    void OnHostVitals(bool downed, int16_t medigel, uint16_t bleedTenths, float health = -1.0f);   // health: the host's number (v0.21.64)
    // ME1 v0.21.204 (one medi-gel pool): client: the host's medi-gel from its vitals; -1 unknown or older than 3 s
    int HostMedigelSeen(double nowMs) const { return nowMs - m_hostVitalsMs < 3000.0 ? m_hostMedigel : -1; }
    void RequestRevive(const char* how);      // client (game thread)
    void FillSnapshot(GameSnapshot& s) const;
    void ProbeDown();                          // host / sim host: down our Shepard as a lethal hit would
    void ProbeGameOver();                      // v0.19.33: host: the co-op death (Die) at once, as when every player is down

private:
    PortRevive() = default;
    void HostTick(double now);
    void ClientTick(double now);
    void HandleRequest(uint8_t slot, const ReviveRequestPacket& p);
    void GoDown(const char* why);
    void GetUp(const std::string& why);
    void Die(const char* why);
    void SetFloor(bool on);
    bool AnyHelperUp() const;
    double LeftMs(double now) const;           // host, down: ms until he dies, -1 = no limit

    // host
    bool m_floor = false, m_downed = false;
    double m_downSinceMs = 0, m_deadlineMs = 0, m_noMedigelSinceMs = 0;
    float m_lastHealth = -1.0f;
    APawn* m_diedPawn = nullptr;               // compared only, never dereferenced
    // client
    bool m_hostDowned = false, m_hostDiedSeen = false;
    int16_t m_hostMedigel = -1;
    uint16_t m_hostBleedTenths = 0;
    double m_hostVitalsMs = 0, m_holdSinceMs = 0, m_lastAskMs = 0;
    bool m_farLogged = false, m_waitRelease = false;
};

} // namespace ME3Coop
