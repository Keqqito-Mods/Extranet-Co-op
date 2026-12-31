#pragma once
// v0.19.0 PortWorld (ME1/ME2): the world rules of ME3's WorldSync that the core loop needs.
//   * No pause in co-op (RESEARCH_LE2/LE1 F1-F2): every pause source writes bPlayersOnly or the focus-loss flag from
//     script, so host and clients clear both every tick while a session runs (setting noPauseInCoop).
//   * The host's map: announced on every change (LevelStreamRequest); a client on another map waits for the host's
//     next save there and loads it (PortSave), which is how clients follow the host into missions.
//   * The host's cutscenes: CutsceneStateSync while the host is in a cinematic mode; clients don't take control then.
//   * Doors: the host sends each door's state when it changes (DoorStateSync); clients set theirs.
//   * v0.19.11 (overnight Track 3 item 8, ME3's WorldSync): during the host's cutscene its camera goes out 20 times a
//     second with whether its black screen is up; a client on the host's map (in a mission, or watching the host's hub
//     scene) shows the host's camera (setting cinematicMirror), and lifts its own black screen when it stays up 1.5 s
//     of the host's scene while the host's isn't (once a scene).
//   * v0.19.118 (census N1, ME3 v0.18.34/35): the host's BioWorldInfo streaming state names that are on (WorldStreamStates);
//     a client in a settled mission on the host's map sets the same (no retouch), so its BioTriggerStreams pick what the
//     host's would. Each screen still runs its own SetStreamingState ops; a client that missed one (a chain only the host
//     ran, or one it hasn't reached) had other names, so its triggers streamed other levels (ME3's Eva chase crash).

#include <cstdint>
#include <deque>
#include <string>
#include <unordered_map>
#include <unordered_set>
#include <vector>

#include "Network/PacketDefs.hpp"
#include "EngineBridge.hpp"

namespace ME3Coop {

class PortWorld {
public:
    static PortWorld& Get();
    void Initialize();
    void Tick();
    void OnSessionEnded();
    void OnPlayerJoined(uint8_t slot);
    void OnHostMapAnnounced(const std::string& map);    // client (handshake or packet)
    const std::string& HostMap() const { return m_hostMap; }
    bool HostStreamStateOn(const char* name) const;   // v0.21.204: client: a streaming state name the host has on, on our map
    // v0.21.166 (me2-qa 003398): host: this world's map has been announced to the clients (its transforms may go out)
    bool HostAnnouncedThisWorld() const;
    bool SameMapAsHost() const;
    bool HostInCinematic() const { return m_hostCinematic; }
    bool LocalCinematic() const;
    bool HostOnGalaxyMap() const { return m_hostGalaxy; }   // client (ME3's GalaxyView line, without the names)
    // v0.19.147 (the user 11 Nov ~16:25): client: "Orbiting <planet>" / "Scanning <planet>" / "Flying through <place>" from the
    // host's GalaxyState; "" when the host sent no detail (kGalaxyOn) or isn't on the map
    std::string HostGalaxyLine() const;
    // v0.21.126: the same line for any galaxy state (PortHelm: the host's line for a client pilot)
    static std::string GalaxyLine(uint8_t state, const std::string& cluster, const std::string& system, const std::string& planet);
    // R1.3: the first part of a host object path names a streaming level of this world that isn't loaded and visible yet
    // (logs once per level while `stillWaiting`; when the wait is over, says so and returns false).
    bool LevelStillLoading(const std::string& objectPath, bool stillWaiting);
    // R1.6: host: a client pressed a door (its door moved to `wanted` in its game); the host's door does the same.
    void HostDoorRequest(uint8_t slot, const std::string& doorPath, int wanted);
    void ProbeDoors();
    // v0.19.9 (WORKLIST_2026-10-26d D2, ME3's WorldSync::VisibleLevelList): the streaming levels shown here now.
    std::vector<std::string> VisibleLevelList() const;
    // v0.19.11 (Track 3 item 8)
    void OnCameraUpdated();             // game thread, after our camera's UpdateCamera (PortHooks::After)
    void OnViewPoint(void* parms);      // v0.19.13 (Q3): game thread, after our PC's GetPlayerViewPoint (PortHooks::After)
    bool MirroringCamera() const { return m_mirror; }
    void ProbeCamera();                 // cooptest camera
    void ProbeBlackScreen(const std::string& how);   // cooptest blackscreen [show|hide]

    // ME1 v0.21.147 (automation item 2, PortStateNet): public for StuckWatch's orphan-fade check
    bool BlackScreenUp(float* alpha = nullptr, int* mode = nullptr);
private:
    PortWorld() = default;
    void PauseTick();
    void HostTick(double now);
    void ClientTick(double now);
    void SendDoors(bool all);
    void ApplyDoors();
    // v0.19.118 (census N1)
    void SendStreamStates(bool force);
    void ApplyStreamStates(const WorldStreamStatesPacket& p);
    WorldStreamStatesPacket m_hostStates{};   // v0.21.204: client: the host's last word, taken over here or not
    double m_hostStatesMs = 0;
    uint64_t m_hostStatesEpoch = 0;
    bool StateNameFromTriggers(const std::string& name, Sdk::FNameRaw& out, std::string& from);
    uint32_t m_streamStatesHash = 0, m_streamStatesRecvHash = 0;
    double m_streamStatesSendMs = 0, m_streamStatesFullMs = 0;
    uint64_t m_streamStatesEpoch = 0;
    int m_streamStateLogs = 0;
    std::unordered_set<std::string> m_streamStateMissing;   // client: names logged as missing in this world

    std::string m_hostMap;
    std::string m_announcedMap;          // host: last map sent
    uint64_t m_announcedEpoch = 0;
    bool m_hostCinematic = false;
    bool m_sentCinematic = false;
    double m_lastCinematicSendMs = 0, m_lastDoorMs = 0, m_lastDoorFullMs = 0, m_lastApplyMs = 0;
    std::string m_pauseLogged;
    int m_pauseClears = 0;
    double m_pauseLogMs = 0;
    double m_focusClearMs = -1e9;      // H2.3: last focus-loss clear (one log line per unfocused stretch)
    std::unordered_map<uint32_t, uint8_t> m_sentDoors;      // host: door id -> state sent
    std::unordered_map<uint32_t, uint8_t> m_hostDoors;      // client: door id -> the host's state
    std::unordered_map<uint32_t, std::pair<uint8_t, double>> m_appliedDoors;   // client: last state we set, when
    uint64_t m_doorEpoch = 0;
    bool m_wheelBlockLogged = false;
    bool m_hostGalaxy = false, m_sentGalaxy = false;
    uint8_t m_hostGalaxyState = 0;                                          // v0.19.147: client: the host's GalaxyStatePacket
    std::string m_hostGalaxyCluster, m_hostGalaxySystem, m_hostGalaxyPlanet;
    std::string m_sentGalaxyKey;                                            // host: what it last sent
    double m_galaxyPollMs = 0;
    // R1.3 / R1.6
    std::unordered_map<std::string, int> m_loadWaitLogged;                  // level -> 1 waiting logged, 2 gave up logged
    std::unordered_map<uint32_t, double> m_lendDoors;                       // client, ME1: a door our lent squadmate stands at -> when it was last open
    std::unordered_map<uint32_t, double> m_localShut;                       // client, ME1: a door -> when ours was last seen to have shut
    std::unordered_map<uint32_t, uint8_t> m_localDoors;                     // client: door id -> its state last tick
    std::unordered_map<uint32_t, double> m_doorPressUntil;                  // client: our press of a door, waiting for the host
    double m_galaxySendMs = 0;
    // v0.19.11 (Track 3 item 8): the host's cutscene camera and black screen
    void MirrorTick(double now);
    void BlackScreenTick(double now);
    void PlayBlackScreenTick(double now);   // v0.21.53 (ME1 H5)
    double m_playBlackSinceMs = 0;
    uint64_t m_playBlackEpoch = 0;
    int m_playBlackLifts = 0;
    double m_playBlackLiftMs = 0;   // ME2 v0.21.54: when PlayBlackScreenTick last lifted ours (COOP_EXPECT V232.blackplay)
    UObject* BlackScreen();
    FVector m_camLoc;
    FRotator m_camRot;
    float m_camFov = 70.0f;
    double m_camMs = 0;                 // client: when the host's camera last came
    double m_lastCamSendMs = 0;         // host
    bool m_mirror = false;              // client: the host's camera is written over ours this frame
    bool m_ownLeads = false;            // v0.21.214 (ME2 client): our own copy of the scene runs ahead: our own camera
    FVector m_ownCamLoc;                // our own camera before the host's is written over it (log)
#if ME_GAME == 1
    // v0.21.375 (E4352-1): client: the host's camera of the last 4.5 s, and whether our own cutscene's camera is the picture
    struct CamSample { FVector loc; FRotator rot; double ms = 0; };
    std::deque<CamSample> m_camHist;
    std::string m_ownScene;             // our own cutscene playing here (looked up 10 times a second)
    double m_ownSceneMs = 0, m_ownHitMs = 0;
    UObject* m_ownCamOp = nullptr;      // v0.21.376: the cutscene our camera belongs to while it is the picture (compared and looked up only)
    int m_ownHits = 0;
    bool m_ownCam = false;
    FVector m_wroteLoc; bool m_wrote = false;   // the host's place we last wrote into our camera
    bool OwnCameraFits(const FVector& loc, const FRotator& rot, double now);
    void OwnCameraOff(const char* why);
#endif
    void SceneTimeLog(double now);      // v0.21.214 (ME2): the playing cutscene's time, camera and actors on this screen
    double m_timeLogMs = 0;
    bool m_sceneHere = false;           // client: the host's scene counts here (its map, mission or hub watch)
    bool m_hostBlack = false;
    double m_cineSinceMs = 0, m_blackSinceMs = 0, m_sceneLogMs = 0;
    double m_hostCineOffMs = -1e9;     // client: when the host's scene last ended (late unreliable packets)
    bool m_liftedThisScene = false;
    int m_blackLifts = 0, m_mirrorFrames = 0;
    int m_viewFrames = 0;               // v0.19.13 (Q3)
    double m_nextViewNameMs = 0;
    UObject* m_blackScreen = nullptr;
    double m_blackScanMs = -1e9;
};

} // namespace ME3Coop
