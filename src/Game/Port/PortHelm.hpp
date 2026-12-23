#pragma once
// v0.19.152 PortHelm (ME1/ME2; the user's decisions 11 Nov ~18:45 and ~20:05, agreed by me1-code, me2-code and me3-code): the
// galaxy map's helm, one pilot at a time. Every player flies their own map; only one is at it at a time.
//   * Host: holds the lock (HelmPacket, PacketDefs). The first to open a map gets it. The host's own map counts as slot 0.
//     A client's op Request is granted when nobody holds the helm, else refused (op State with kHelmRefused and the holder).
//     It frees on a Release, the pilot leaving, the pilot's map off for 3 s, or (a client's) no state for 8 s; a client pilot repeats
//     its state every second (v0.19.153, QA 001169), and gets 10 s to open its map after a grant. State goes to everyone on each
//     change and every 5 s.
//   * "The host waits": while a client holds the helm, the host's own galaxy-map uses are switched off (PortKismet::GalaxyUseBlock),
//     and its box says "Player N is at the galaxy map".
//   * A client pilot sends its own GalaxyState (PortGame::GalaxySupport, as the host does); the host relays it to the other clients
//     only when that connection's slot holds the helm.
//   * Client: a Use press on the galaxy-map console (switched off here as the host's, PortKismetHub) asks for the helm; on the grant
//     the use is switched on and fired with our pawn, so our own map opens (QA 001136/001140: a client's map opens and the host
//     stays where it is). Our map closed for 3 s: Release, and the use is the host's again.
// Game thread only.

#include <cstdint>
#include <string>

#include "Network/PacketDefs.hpp"
#include "GameState.hpp"

namespace ME3Coop {

class PortHelm {
public:
    static PortHelm& Get();
    void Initialize();
    void Tick();
    void OnSessionEnded();
    void OnPlayerLeft(uint8_t slot);
    // Client: our Use press on a galaxy-map use (its hash, PortKismet). True = handled here (asked for the helm, or told why not).
    bool ClientPress(uint32_t useHash, const std::string& what);
    // Host: a client's GalaxyState (PortWorld's handler); relayed when that slot holds the helm.
    void HostClientGalaxy(uint8_t slot, const GalaxyStatePacket& p);
    uint8_t Pilot() const { return m_pilot; }
    bool WeArePilot() const;
    // The galaxy box: title and line for this screen ("" = the old host box, or none)
    void FillSnapshot(GameSnapshot& s) const;
    // cooptest helm [state | ask | release]
    void Probe(const std::string& args);
    // ME1 v0.21.53 (the 23 Nov session's H4: a mass relay jump's scene closed the pilot's map for ~12 s and freed the helm, so the
    // map that came back after the jump was no longer the helm's and its Land press was refused): a client pilot's confirmed travel
    // (the game's TravelConfirm). For kTravelHoldMs after it, our map being off keeps the helm and its 1 s beat. ME2 never calls it.
    void NoteTravel();

private:
    PortHelm() = default;
    void HostTick(double now);
    void ClientTick(double now);
    void HostSetPilot(uint8_t slot, const char* why);
    void HostSendState(uint8_t toSlot, bool refused);
    void ClientRelease(const char* why);
    std::string PlayerName(uint8_t slot) const;

    uint8_t m_pilot = kHelmNobody;        // host: the lock; client: as the host last said
    // host
    double m_pilotOnMs = 0;               // the pilot's map last seen on (a client's: its GalaxyState; the host's: its own)
    double m_pilotOffMs = 0;              // v0.19.153: a client pilot's first "off" since it was last on (0 = none)
    double m_lastStateMs = 0;
    bool m_hostBlocked = false;
    // client
    bool m_asking = false;
    double m_askMs = 0;
    uint32_t m_askHash = 0;
    std::string m_askWhat;
    bool m_granted = false;
    double m_grantMs = 0;
    bool m_mapSeen = false;
    double m_mapOnMs = 0;
    double m_travelMs = 0;                // v0.21.53: our last confirmed travel (0 = none pending)
    bool m_travelHeld = false;
    GalaxyStatePacket m_pilotState{};     // v0.21.126 (the 15 Dec session, ME1 #3 / ME2 #1): host: the client pilot's last map state
    GalaxyStatePacket m_lastState{};      // v0.21.53: repeated as the beat while a travel scene holds our map off
    std::string m_sentKey;
    double m_sentMs = 0;
    double m_pollMs = 0;
};

} // namespace ME3Coop
