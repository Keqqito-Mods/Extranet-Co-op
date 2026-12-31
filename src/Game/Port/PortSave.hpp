#pragma once
// v0.19.0 PortSave (ME1/ME2): ME3's SaveSync (v0.4.0-v0.17.0) for the ports, without the ME3-only hooks (WorldSync's
// mission announcement, CutsceneWatch). Save folders: Save\ME2 / Save\ME1 (ME1 names saves <Career>_NN.pcsav).
//
// Save synchronization (host -> client), rewritten for v0.4.0.
//
// Host:  sends the save the host is actually playing (SFXEngine.CurrentSaveGame's file),
//        falling back to the newest save on disk only when that is unavailable, and reports
//        its age so clients can warn when it is stale. Since v0.4.1 it also watches
//        CurrentSaveGame and announces a change (HostSaveChanged) when it loads a save; since
//        v0.4.3 it watches the save folder for writes (new slot, overwrite, autosave), because
//        CurrentSaveGame does not follow in-game saves, and sends that newer file on request.
// Client: accepts the file only from the authenticated host, validates every name
//        (no path traversal), verifies CRC32 and size, backs up anything it would overwrite
//        into Save\ME<n>_CoopBackups\, and never touches AutoSave/QuickSave of other careers.
//        When the host loads a different save, the client downloads it (unless it already has
//        an identical copy) and the overlay asks the player to load it.

#include <cstdint>
#include <string>
#include <vector>

#include "Network/PacketDefs.hpp"

namespace ME3Coop {

struct HostSaveInfo {
    bool valid = false;
    std::string career;
    std::string file;
    std::wstring fullPath;
    uint32_t sizeBytes = 0;
    uint32_t ageSeconds = 0;
    uint64_t writeTime = 0;      // FILETIME of the file (detects in-place rewrites such as AutoSave)
    bool fromEngine = false;     // true: matched SFXEngine.CurrentSaveGame; false: newest-on-disk fallback
    bool lastKnown = false;      // v0.19.8 (E2): not the engine's (not on disk), but the last engine save that was
};

// Client view of the host's save, for the overlay.
struct HostSaveStatus {
    bool known = false;          // the host told us which save it is on
    std::string career;
    std::string file;
    uint32_t ageSeconds = 0;
    bool haveCopy = false;       // our copy of that file matches the host's (size + CRC)
    bool loadedHere = false;     // our engine's current save is that file
};

class PortSave {
public:
    static PortSave& Get();
    HostSaveInfo NewestSave() { return NewestSaveOnDisk(); }   // v0.7.0 item 22 probe
    void Initialize();           // registers packet handlers
    void Tick();                 // game thread, every frame (polls at 1 Hz)

    // Host (game thread).
    HostSaveInfo GetHostSaveInfo();

    // Client (game thread).
    void RequestHostSave(bool loadAfterDownload = false);   // true: load it as soon as it is written
    void AwaitHostSave(const std::string& why, bool fallBack = true);   // fallBack false (v0.21.203): never the host's last save instead
                                                             //            // next host save: download + load (v0.4.4)
    bool AwaitingHostSave() const { return m_awaitingSave; }
    // Host (game thread): save as soon as the game allows it, so clients can load our state.
    void HostRequestSave(const std::string& why);
    void OnAreaTransition(const std::string& area);   // v0.21.424 (ME1), host: the game itself is about to open this map
    bool HostSaveWaiting() const { return m_saveWanted; }   // v0.21.143: a save for clients is asked for and not made yet
    void OnHostSaveAdvertised(const std::string& career, const std::string& file, uint32_t size, uint32_t ageSeconds);
    // Client (game thread), v0.6.0: the mod is about to change our world itself (load the host's save,
    // follow it, go to the menu). Any other load on a client is the player's own and gets resynced.
    void ExpectWorldChange(const std::string& why);
    const HostSaveStatus& ClientStatus() const { return m_client; }
    // v0.19.9 (WORKLIST_2026-10-26d D2, ME3's v0.18.6 T2 + v0.18.17-v0.18.20): host: a player joined (it gets where we
    // are with the next tick); client: where the host is (HostMenuWhere of its last HostMenuState).
    void OnPlayerJoined(uint8_t slot);
    void OnPlayerLeft(uint8_t slot);       // v0.19.10: drops a save request for a joiner who left
    uint8_t HostWhere() const { return m_hostWhere; }
    bool JoinHold() const { return m_joinHold; }
    // Probes: `cooptest cantsave on|off` (host: a save for clients is refused as if the game said no), `cooptest spot`
    // (host: where our last save was made and whether a joiner would wait for our next one).
    void ProbeCantSave(bool on);
    void ProbeSpot();
#if ME_GAME == 1
    void ProbeOpening(bool on);   // v0.21.405: `cooptest opening off|on` (host): a new career's opening isn't saved for the players any more
#endif
    // v0.14.0 (stage 9 F3, mission intro). Client: download and load this host save (the chapter save).
    void LoadHostFile(const std::string& career, const std::string& file, const std::string& why);
    // Host: the last save announced to clients and when (NowMs).
    std::wstring LastAnnouncedPath() const { return m_lastAnnouncedPath; }
    double LastAnnouncedMs() const { return m_lastAnnounceMs; }

    static std::wstring SaveRoot();      // ...\Documents\BioWare\Mass Effect Legendary Edition\Save\ME2 (ME1)
    // v0.6.0 (item 14): the folder a downloaded host save lives in here: "Coop_<career>" when the
    // setting "Keep co-op saves apart" is on, else the host's own career folder name.
    static std::string LocalCareer(const std::string& hostCareer);

private:
    PortSave() = default;
    void HandleSaveRequest(uint8_t slot);
    void HandleSaveResponse(const uint8_t* data, size_t size);
    void HandleSaveChanged(const HostSaveChangedPacket& p);
    void HostTick();
    void ClientTick();
    bool AnnounceHostSave(bool allowFallback);
    bool AnnounceSave(const HostSaveInfo& info, uint8_t kind);   // kind: SaveChangeKind
    HostSaveInfo EngineSaveInfo();       // SFXEngine.CurrentSaveGame's file, else the newest on disk
    HostSaveInfo NewestSaveOnDisk();     // newest .pcsav across careers (fromEngine = false)
    HostSaveInfo ReloadedSave();         // v0.21.82 (ME2): the save the game went back to (PortGame::ReloadedSave), else the newest on disk
    bool LocalCopyMatches(const std::string& career, const std::string& file, uint32_t size, uint32_t crc);
    void FetchAndLoad(const std::string& career, const std::string& file, const std::string& why);
    void LoadNow(const std::string& career, const std::string& file, const std::string& why, int tries = 0);
    void HostSaveRequestTick(double now);
    // v0.19.9 (WORKLIST_2026-10-26d D2; ME3's SaveSync v0.18.17 M5.1, v0.18.18 N1, v0.18.19 P1, v0.18.20 Q1): where the
    // host was when its save was made or loaded (map, visible streaming levels, Shepard's spot). While a save for a join is
    // refused by the game and the last save is from elsewhere, the clients are told CantSaveHere and the joiner keeps
    // waiting (until the host saves, or gives up after its 10 minutes). Sticky per save request.
    struct SaveSpot { bool valid = false; std::wstring path; uint64_t writeTime = 0; std::string map, why; std::vector<std::string> levels;
                      bool haveAt = false; float atX = 0, atY = 0, atZ = 0; };
    SaveSpot m_spot;
    void RecordSpot(const HostSaveInfo& info, const char* why);
    bool LastSaveElsewhere(const HostSaveInfo& info, std::string& why);
    void SpotWorldTick(double now);
    uint64_t m_spotEpoch = 0;
    void LeftCareerTick();                // v0.21.422 (ME1)
    uint64_t m_leftEpoch = 0;
    double m_spotSettledMs = 0;
    bool m_spotDone = true;
    const void* m_spotSaveObj = nullptr;
    std::string m_spotSaveName, m_spotLastMap;
    // v0.21.294 (ME1, me1-qa 003580): before hosting, a save the game writes in this world is where it was made
    uint64_t m_soloWatchEpoch = 0, m_soloWrite = 0, m_soloSettling = 0;
    double m_soloPollMs = 0;
    bool m_soloBaselined = false;
    bool m_joinHold = false, m_joinHoldChecked = false;
    bool m_joinHoldNearLogged = false;   // "already waits, keeps waiting" said once per request
    bool m_joinTookLast = false;         // v0.21.192: the joiner took our last save (its fallback); no join hold after that
    // the levels visible in every 5 s sample since this world started are left out of the comparison (ME3 v0.18.18 N1)
    std::vector<std::string> m_alwaysVisible;
    bool m_alwaysSampled = false;
    double m_alwaysSampleMs = 0;
    bool m_probeCantSave = false;        // `cooptest cantsave on`
    // HostMenuState (ME3 v0.18.6 T2). Host: what it last sent; client: what it got.
    uint8_t m_hostWhere = 0;
    uint8_t m_sentWhere = 0xFF;
    double m_whereSentMs = 0;
    void HostMenuStateTick(double now);

    double m_lastPollMs = 0;
#if ME_GAME == 1
    // v0.21.405 (DECISIONS 29 Dec ~08:27): a new career's opening with players waiting. Host: the film has begun, so the game saves (never in a career
    // that has a save), every player gets that file, we load it too, and all begin the film together. Any step that fails: as before (the
    // players wait for the level's own AutoSave after Joker's talk).
    enum class OpeningStep : uint8_t { None, Saving, Sending, Loading };
    struct Opening {
        OpeningStep step = OpeningStep::None;
        uint64_t doneEpoch = 0, epoch = 0;       // doneEpoch: the world this was tried or refused in
        uint64_t idEpoch = 0;                    // v0.21.420: the world whose career id was looked at
        double checkMs = 0, filmMs = 0, sinceMs = 0, sentMs = 0;
        std::string career;
        std::wstring path;
        uint32_t size = 0; uint64_t writeTime = 0;
        bool resync = false;                     // the players loaded it and we didn't: our next save is announced as loaded, so they come to us
    };
    Opening m_opening;
    bool m_openingOff = false;
    void OpeningTick(double now);
    void OpeningFail(const std::string& why);
#endif

    // Host: last CurrentSaveGame we saw. Baselined when hosting starts (clients get it in the handshake).
    bool m_baselined = false;
    const void* m_lastSaveObj = nullptr;
    std::string m_lastSaveName;
    int m_announceTries = 0;
    uint64_t m_lastWriteTime = 0;        // v0.4.3: newest save write already announced (or baselined)
    uint64_t m_settlingWriteTime = 0;    // seen once; announced when it is unchanged a poll later
    uint64_t m_seenEpoch = 0;            // v0.4.8: host world reloads (death / checkpoint)
    // E318-2: host: the last save announced as loaded with no new world pending: a load names its save just before its new world
    std::string m_loadedAheadPath;
    double m_loadedAheadMs = 0;
    bool m_loadTold = false;
    bool m_reloadPending = false, m_announcedSinceReload = false;
    uint64_t m_areaEpoch = 0, m_travelEpoch = 0;   // v0.21.424 (ME1): the world an area transition began in; the one it opened on the same map
    uint64_t m_travelOpenedFt = 0;                 // when that one opened (FILETIME): a save written before is not from there
#if ME_GAME == 2
    // v0.21.341 (E4747-1): host: when the present world opened (a file time), and whether the game wrote its AutoSave in it
    uint64_t m_worldOpenedFt = 0;
    bool m_autoSavedHere = false;
#endif
    std::string m_lastWorldMap;
    HostSaveInfo m_diskSave;             // last save written (not loaded) by the host; sent on request
    // v0.19.8 (WORKLIST_2026-10-26c E2): the last engine save found on disk (what the host plays from), sent when the
    // engine names a file that isn't there; the engine name last logged as missing or folderless.
    HostSaveInfo m_playingFrom;
    std::string m_engineNameLogged;
    std::wstring m_lastAnnouncedPath;    // last HostSaveChanged sent (dedupes engine vs disk watch)
    uint64_t m_lastAnnouncedWrite = 0;
    double m_lastAnnounceMs = 0;         // v0.11.1: when it went out (a load right after it is the same event)

    // Host: a save requested for clients (join, mission start).
    bool m_saveWanted = false;
    std::string m_saveWhy, m_saveReasonLogged;
    bool m_followWaitTold = false;   // v0.21.142: clients told that a map follow waits past 10 min
    // v0.21.145 (me2-qa 003297): our last save announced as made (kind Saved), and in which world and map
    HostSaveInfo m_savedInfo;
    uint64_t m_savedEpoch = 0;
    std::string m_savedMap;
    const char* m_menuWaitTold = nullptr;   // v0.15.0: what we told clients while the host is at a menu (main menu, character creation)
    double m_saveWantedSinceMs = 0, m_lastSaveAttemptMs = 0;
    uint64_t m_saveWantedWrite = 0;
    double m_quickSaveMs = 0;            // v0.19.8 (E2): our QuickSave for clients went out then (0 = none waiting)

    // Client
    HostSaveStatus m_client;
    bool m_awaitingSave = false;         // the host's next save is our way in (join)
    // v0.11.0 (two-PC crash 19:55: loading the host's save inside the running world): the load waits for
    // the main menu, the path every later reload took without trouble.
    // v0.19.9 (ME3 v0.18.20 Q2): another main menu world restarts the 2 s (menuEpoch); a load the game dropped (a new
    // main menu world after it, or the same one 30 s later) is sent again, 3 loads at most (LoadCheck).
    struct MenuLoad { bool pending = false; std::string career, file, why; double sinceMs = 0, menuSinceMs = 0; uint64_t menuEpoch = 0; int tries = 0; };
    MenuLoad m_menuLoad;
    uint64_t m_menuUpEpoch = 0; double m_menuUpMs = 0;   // v0.21.429 (ME1): the main menu world now up, and since when our tick has seen it
    void MenuLoadTick(double now);
    struct LoadCheck { bool active = false; std::string career, file, why; uint64_t epoch = 0; double atMs = 0; int tries = 0; };
    LoadCheck m_loadCheck;
    std::string m_sentKey[kMaxPlayers];   // host (v0.20.51): the save last sent to each player, and when
    double m_sentMs[kMaxPlayers] = {};
    void LoadCheckTick(double now);
#if ME_GAME == 1
    std::string m_lastLoadKey;   // v0.21.305: career/file|CRC of the host's save we last took to load
#endif
    std::string m_loadingFile;   // the save the last load came from, for "Playing the host's save (...)"
    // v0.17.0 (P1.3, two-PC crash 22:22:25 during `open EntryMenu` after the host loaded AutoSave): the trip to the main
    // menu waits until the world is idle: settled, no level mid-load, no matinee playing, no possession change in the
    // last second (10 s at most).
    struct LeaveMenu { bool pending = false; std::string why; bool force = false; double sinceMs = 0; std::string waitingFor; };
    LeaveMenu m_leave;
    void LeaveTick(double now);
public:
    void LeaveForMenu(const std::string& why, bool force);
private:
    std::string m_awaitWhy;
    // v0.17.0 (P5.2, two-PC 22:53: a rejoin waited on "Waiting for the host to save (joining)" until the host reloaded,
    // because the host couldn't save mid-mission): after kAwaitFallbackMs the client fetches the host's last save
    // (what Diagnostics > Get host save does); squad position and plot follow after the load as usual.
    double m_awaitSinceMs = 0;
    bool m_awaitFellBack = false;
    static constexpr double kAwaitFallbackMs = 15000.0;
    bool m_loadAfterDownload = false;
    uint32_t m_advertCrc = 0;            // 0 = unknown (handshake adverts carry no CRC)
    uint32_t m_advertSize = 0;

    // Client, v0.6.0: no saving while connected (BioPlayerController.bKismetNoSave) ...
    void ClientNoSaveTick();
    void RestoreNoSave();
    bool m_noSaveOn = false;             // v0.19.0: PortGame::ClientSaveBlock holds the game's own values
    bool m_noSaveLogged = false;
public:
    // v0.19.0: PortWorld's mission follow (the host's map changed; its next save is our way there).
    void AwaitMissionSave(const std::string& map) { m_missionWait = map; m_inPlayMs = 0; }
    const std::string& AwaitingMissionSave() const { return m_missionWait; }
    void ClearAwaitingMissionSave() { m_missionWait.clear(); }
private:
    std::string m_missionWait;
    // v0.21.208 (me2-qa 003844): when and in which world we began to play the host's save, on its map (JoinWaitTick)
    void JoinWaitTick(double now);
#if ME_GAME == 2
    void JokerTick(double now);       // v0.21.281 (E-CR3-3)
    bool StayOutOfJoker() const;
    double m_jokerCheckMs = 0, m_jokerLeftMs = 0;
    uint64_t m_jokerAskedEpoch = 0;
#endif
    double m_inPlayMs = 0;
    uint64_t m_inPlayEpoch = 0;
    static constexpr double kJoinWaitEndsMs = 60000.0;
    // ... and a load the mod didn't start is resynced with the host.
    void ClientWorldWatch(double now);
    uint64_t m_watchEpoch = 0;
    bool m_watchBaselined = false, m_watchSettledThisEpoch = false;
    std::string m_watchMap, m_watchSave;
    double m_expectUntilMs = 0;
    std::string m_expectWhy;
};

} // namespace ME3Coop
