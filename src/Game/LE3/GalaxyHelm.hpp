#pragma once
// GalaxyHelm (v0.18.125, docs/LE3/DESIGN_galaxy_map_2026-11-12.md step 1; the user's decisions 11 Nov ~18:45 and ~20:05):
// one pilot at a time at the galaxy map, held by the host (the shared Helm packet, 5576e8c7).
//
// Client: a Use on the galaxy map console (a hub use KismetSync sorts as "the galaxy map", group 3) asks the host for the helm
// (Helm Request) instead of the host's prompt. Granted, it fires that use in its own game: its own map opens and flies here.
// Its map closed for 3 s (game modes 11 Galaxy, 12 Orbital, 13 MultiLand), it gives the helm back (Release).
// Host: grants the helm when nobody holds it and its own map is closed, else refuses (the holder's slot). While a client holds it
// the host's own galaxy map uses are off and an open host map is closed ("Player N is at the galaxy map": the host waits).
// A pilot that disconnects or sends nothing for a while loses the helm. Game thread only.

#include <cstdint>
#include <string>
#include <unordered_map>
#include <vector>

#include "Network/PacketDefs.hpp"
#include "EngineBridge.hpp"

namespace ME3Coop {

class GalaxyHelm {
public:
    static GalaxyHelm& Get();
    void Initialize();
    void Tick();
    void OnSessionEnded();

    // client: the Use press on a galaxy map use (KismetSync's entry hash and the thing used); returns whether a request went out
    bool ClientRequest(uint32_t useHash, const std::string& originatorPath);
    bool WePilot() const { return m_wePilot; }        // client: our own map is ours to fly
    uint8_t Pilot() const { return m_pilot; }          // the slot at the map (0 the host), 0xFF nobody (both sides)
    double LandedMs() const { return m_landedMs; }     // v0.21.44 host: when our last landing went under way (0 never)
    // v0.18.129 (step 5): the galaxy map screens' input, pre-call (game thread); false = swallowed (a pilot's landing asks the host)
    bool OnMapInput(UObject* gui, void* parms);
    // v0.21.4 (people session 13 Nov G1): BioSFHandler_GalaxyMap.SelectGalaxyItem, pre-call (the pad's or the screen button's
    // planet action, when the game calls it through ProcessEvent); in orbit (camera state 4) it lands: false = asked the host
    bool OnSelectGalaxyItem(UObject* gui);
    // v0.21.2 (design rule 8, R1): SFXSystem.ReaperCaughtPlayer (the chase's game-over timer), pre-call; false = swallowed (a
    // client pilot's map closes instead of the game over, and the host keeps the alert)
    bool OnReaperCaught(UObject* system);

private:
    GalaxyHelm() = default;
    void HostTick(double now);
    void ClientTick(double now);
    void HostSetPilot(uint8_t slot, const char* why);
    // v0.21.2: the host's (a client flies) or a caught pilot's; v0.21.15: exitMode 1/2 = ExitGalaxyMap (forced 2) for a landing
    bool CloseOwnMap(const char* why, int exitMode = 0);
    void ClientWatchFinds(double now);                                  // v0.18.127: step 3
    void HostAction(uint8_t slot, const GalaxyActionPacket& p);
    // v0.21.2 (story finds ask the host, DECISIONS 2683d765): while we pilot, the war-asset features of our current system that run a
    // plot transition when found have it held (FeatureTransition -1 here); the host runs the find, with its own transition, on F7
    void HoldStoryFinds(UObject* system);
    void RestoreStoryFinds();
    void ClientWatchAlert(UObject* system, double now);                 // v0.21.2: the Reaper alert to the host (op Other, a = 0)
    void HostStoryFind(uint8_t slot, const GalaxyActionPacket& p);
    // v0.21.3 (QA 001332: the host's own map read Utopia's kept alert 0 and Zion "scanned no" when it opened): what a client's
    // helm left in the host's game is kept here and set again on the host's open map (the game's own path saves it from there)
    struct Kept { std::string path, who; bool planet = false; float level = 0; int logs = 0; };
    void HostKeep(const std::string& path, const std::string& who, bool planet, float level);
    void HostReapplyKept();
    bool OrbitLandInput(UObject* gui, uint8_t ev);                     // v0.21.4 (G1): a mission planet's Land from its orbit
    // v0.21.4: false (the landing stopped here); v0.21.14: noticeMap = the held notice's map name (its EventParameter)
    bool AskLand(UObject* target, UObject* planet, const std::string& how, const std::string& noticeMap = std::string());
    // v0.21.7 (QA 001365: a watcher click on Utukku's Land read primary action 0; people session 21:51: a real click landed): the
    // orbit's Land button is a Flash button whose call never reaches ProcessEvent, but every landing comes out as the CIC's Kismet
    // notice PlanetLanding. While we fly, its outputs are off here and a rise in its count asks the host
    void HoldLanding(double now);
    void RestoreLanding();
    // v0.21.14 (G1, the user 18 Nov ~09:20: a landing lands by itself on the host's yes, as ME1's H4(a)): the host asks itself
    // (F7/F8); on yes the pilot's map closes and gives the helm back, then the host runs the landing as the game's own does
    // (SFXGameModeMultiLand.AttemptLand: the site's PerformTransition, then the CIC's PlanetLanding notice with the map's name)
    void HostAskLand(uint8_t slot, const GalaxyActionPacket& p);
    void HostLandTick(double now);
    bool HostLandNow(std::string& how);
    struct PendingLand { bool on = false; uint8_t slot = 0, requestId = 0; std::string target, map, where; int32_t transition = -1, param = 0;
                         double sinceMs = 0; bool fired = false; double firedMs = 0; uint64_t epoch = 0;
                         int modeAtFire = -1;               // v0.21.15: our game mode just before the notice fired
                         double preloadMs = 0; };           // v0.21.43: when we ran the map's war-room preload (0 = not yet)
    bool HostPreloadWarRoom(std::string& how);   // v0.21.43
    static int PendingStreamingLoads();          // v0.21.43: streaming levels asked to load and not loaded yet
    void HostLandFailed(const std::string& how);
    void ClientLandAnswer(const GalaxyActionResultPacket& r);
    PendingLand m_pendingLand;                // host: an accepted landing waiting for the helm
    double m_landedMs = 0;                    // v0.21.44: when a landing (ours for a pilot) went under way
    void HostLandWatch(double now);           // v0.21.45: any landing (the host's own map too) sets m_landedMs
    UObject* m_landWatchEvt = nullptr;
    int32_t m_landWatchCount = 0;
    uint64_t m_landWatchEpoch = 0;
    double m_landWatchFindMs = 0;
    double m_landWatchRiseMs = 0;             // v0.21.46: when the watch last saw the notice's count rise
    bool m_landAnswerWait = false;            // client: our landing request is with the host
    double m_landAnswerMs = 0;
    std::string m_landWhere;                  // client: the planet we asked to land on
    bool m_closeForLand = false;              // client: the host accepted; our map closes for its landing
    double m_closeForLandMs = 0;
    int m_closeTries = 0;

    uint8_t m_pilot = 0xFF;
    // client
    bool m_wePilot = false;
    bool m_asked = false;
    double m_askedMs = 0;
    uint32_t m_useHash = 0;
    std::string m_useOriginator;
    double m_grantedMs = 0, m_lastMapMs = 0;
    bool m_mapSeen = false;
    // host
    double m_pilotSinceMs = 0;
    double m_hostCloseMs = 0;
    bool m_hostGated = false;
    // v0.18.127 (step 3): the pilot's snapshot of its current system's planets (scanned) and war assets (unlocked)
    UObject* m_findsSystem = nullptr;
    std::unordered_map<UObject*, bool> m_scanned, m_unlocked;
    double m_findsNextMs = 0;
    uint8_t m_requestId = 0;
    double m_landAskedMs = 0;                 // v0.18.129
    int m_inputLogs = 0;                      // v0.18.131: the pilot's map input events logged this helm
    int m_orbitClickLogs = 0;                 // v0.21.4: clicks in orbit that weren't a landing, logged this helm
    UObject* m_landEvt = nullptr;             // v0.21.7: the CIC's PlanetLanding event (held), its world, its count when held
    uint64_t m_landEpoch = 0;
    int32_t m_landCount = 0;
    std::vector<int> m_landLinks;             // v0.21.7: its output links we turned off
    double m_landFindMs = 0;
    bool m_landMissLogged = false;
    UObject* m_orbitPlanet = nullptr;         // v0.21.7: the planet we last orbited (camera state 4) this helm
    int32_t m_creditsAtGrant = -1;            // v0.18.128 (step 4): the pilot's credits when it got the helm
    std::unordered_map<UObject*, int32_t> m_heldTransitions;   // v0.21.2: feature -> its own FeatureTransition (held at -1 here)
    UObject* m_alertSystem = nullptr;         // v0.21.2: the system whose alert we last sent, and the level sent (-1 none)
    float m_alertSent = -1.0f;
    double m_alertNextMs = 0;
    UObject* m_caughtSystem = nullptr;        // v0.21.2 (rule 8): caught by the Reapers; the chase ends and the map closes next tick
    std::vector<Kept> m_kept;                 // v0.21.3: host
    bool m_hostMapOpen = false;
    // v0.21.58 (me3-qa 002221): an accepted story find run here with our map closed: its galaxy-map Kismet (e.g.
    // Exp_Pack1_Scan_Events: black on, CloseGalaxyMap opens a gate, "Map Closed" shows the message) waits for a map close that never
    // comes; the gates it opened are closed again and its black screen lifted
    std::vector<std::pair<UObject*, int32_t>> m_findGates;   // galaxy-map gates closed before the find (object, GObjects slot)
    double m_findFixUntilMs = 0;
    std::string m_findFixWhat;
    bool m_findBlackLogged = false;
    int m_findGatesClosed = 0;
    void HostFindKismetSnapshot();
    void HostFindKismetTick(double now);
    double m_hostMapLastMs = 0, m_keptNextMs = 0;
};

} // namespace ME3Coop
