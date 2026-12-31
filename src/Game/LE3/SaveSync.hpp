#pragma once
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
//        into Save\ME3_CoopBackups\, and never touches AutoSave/QuickSave of other careers.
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

class SaveSync {
public:
    static SaveSync& Get();
    HostSaveInfo NewestSave() { return NewestSaveOnDisk(); }   // v0.7.0 item 22 probe
    void Initialize();           // registers packet handlers
    void Tick();                 // game thread, every frame (polls at 1 Hz)

    // Host (game thread).
    HostSaveInfo GetHostSaveInfo();

    // Client (game thread).
    void RequestHostSave(bool loadAfterDownload = false);   // true: load it as soon as it is written
    void AwaitHostSave(const std::string& why);              // next host save: download + load (v0.4.4)
    bool AwaitingHostSave() const { return m_awaitingSave; }
    // v0.18.6 (WORKLIST_2026-10-21 T1.2): from the host's "loaded" until our own world has changed (the trip to the menu,
    // the load), or a trip to the menu or a load from it is pending: the host's streaming isn't ours to apply.
    bool HostWorldChanging() const;
    uint8_t HostWhere() const { return m_hostWhere; }   // v0.18.6 (T2): client: HostMenuWhere of the last HostMenuState
    void OnPlayerJoined(uint8_t slot);                  // v0.18.6 (T2): host: tell them where we are
    // Host (game thread): save as soon as the game allows it, so clients can load our state.
    void HostRequestSave(const std::string& why);
    void OnHostSaveAdvertised(const std::string& career, const std::string& file, uint32_t size, uint32_t ageSeconds);
    // Client (game thread), v0.6.0: the mod is about to change our world itself (load the host's save,
    // follow it, go to the menu). Any other load on a client is the player's own and gets resynced.
    void ExpectWorldChange(const std::string& why);
    const HostSaveStatus& ClientStatus() const { return m_client; }
    // v0.14.0 (stage 9 F3, mission intro). Client: download and load this host save (the chapter save).
    void LoadHostFile(const std::string& career, const std::string& file, const std::string& why);
    // Host: the last save announced to clients and when (NowMs).
    std::wstring LastAnnouncedPath() const { return m_lastAnnouncedPath; }
    double LastAnnouncedMs() const { return m_lastAnnounceMs; }
    // v0.21.188 (E4229-1/2). Client: the save the host just loaded is on its way in here, so the host's map comes with it. True once a load.
    bool TakeHostLoadUnderWay();

    void ProbeManualSave(int32_t index, bool force = false); // v0.21.64: a new Save_<index> in the current career, never over a file
    static std::wstring SaveRoot();      // ...\Documents\BioWare\Mass Effect Legendary Edition\Save\ME3
    // v0.6.0 (item 14): the folder a downloaded host save lives in here: "Coop_<career>" when the
    // setting "Keep co-op saves apart" is on, else the host's own career folder name.
    static std::string LocalCareer(const std::string& hostCareer);

private:
    SaveSync() = default;
    void HandleSaveRequest(uint8_t slot);
    void HandleSaveResponse(const uint8_t* data, size_t size);
    void HandleSaveChanged(const HostSaveChangedPacket& p);
    void HostTick();
    void ClientTick();
    bool AnnounceHostSave(bool allowFallback);
    bool AnnounceSave(const HostSaveInfo& info, uint8_t kind);   // kind: SaveChangeKind
    HostSaveInfo EngineSaveInfo();       // SFXEngine.CurrentSaveGame's file, else the newest on disk
    HostSaveInfo ResumedSaveInfo();      // v0.21.63 (R2431-1): the save the game resumes: the one it last loaded or wrote
    bool SaveFromDescriptor(const std::string& career, uint8_t type, int32_t index, HostSaveInfo& info, std::string& why);
    HostSaveInfo NewestSaveOnDisk();     // newest .pcsav across careers (fromEngine = false)
    bool LocalCopyMatches(const std::string& career, const std::string& file, uint32_t size, uint32_t crc);
    void FetchAndLoad(const std::string& career, const std::string& file, const std::string& why);
    void LoadNow(const std::string& career, const std::string& file, const std::string& why, int tries = 0);
    void HostSaveRequestTick(double now);
    // v0.18.17 (WORKLIST_2026-10-25b M5.1, 000295: a joiner in the talk after the Liara intro, where saving is off, loaded the
    // 6-day-old Save_0010 by the gatehouse elevator): where the host was when its save was made or loaded (map and visible
    // streaming levels). While a join waits on a save the game refuses and the last save is from elsewhere, the clients are
    // told CantSaveHere and the joiner keeps waiting (until the host saves, or gives up after its 10 minutes).
    struct SaveSpot { bool valid = false; std::wstring path; uint64_t writeTime = 0; std::string map, why; std::vector<std::string> levels;
                      bool haveAt = false; float atX = 0, atY = 0, atZ = 0; };   // v0.18.18 (N1): where Shepard stood
    SaveSpot m_spot;
    void RecordSpot(const HostSaveInfo& info, const char* why);
    bool LastSaveElsewhere(const HostSaveInfo& info, std::string& why);
    void SpotWorldTick(double now);
    uint64_t m_spotEpoch = 0;
    double m_spotSettledMs = 0;
    bool m_spotDone = true;
    const void* m_spotSaveObj = nullptr;
    std::string m_spotSaveName, m_spotLastMap;
    double m_sceneHoldMs = 0;            // v0.21.229 (E4496-2): since when a save for clients waits for our cutscene
    bool m_joinHold = false, m_joinHoldChecked = false;
    bool m_joinHoldNearLogged = false;   // v0.18.20 (Q1): "already waits, keeps waiting" said once per request
    // v0.18.18 (WORKLIST_2026-10-25c N1, 000313: "showed 8 of the 10 levels shown now" in the Liara talk, far from the
    // elevator save: Mars's levels that are always shown made up the count): the levels visible in every 5 s sample since
    // this world started are left out of the comparison; only the ones that came and went count
    std::vector<std::string> m_alwaysVisible;
    bool m_alwaysSampled = false;
    double m_alwaysSampleMs = 0;

    double m_lastPollMs = 0;

    // Host: last CurrentSaveGame we saw. Baselined when hosting starts (clients get it in the handshake).
    bool m_baselined = false;
    const void* m_lastSaveObj = nullptr;
    std::string m_lastSaveName;
    int m_announceTries = 0;
    uint64_t m_lastWriteTime = 0;        // v0.4.3: newest save write already announced (or baselined)
    uint64_t m_settlingWriteTime = 0;    // seen once; announced when it is unchanged a poll later
    uint64_t m_seenEpoch = 0;            // v0.4.8: host world reloads (death / checkpoint)
    bool m_reloadPending = false, m_announcedSinceReload = false;
    std::string m_lastWorldMap;
    std::string m_holdMap;               // mission map whose saves wait for WorldSync's announcement
    double m_holdSinceMs = 0;
    HostSaveInfo m_diskSave;             // last save written (not loaded) by the host; sent on request
    std::wstring m_lastAnnouncedPath;    // last HostSaveChanged sent (dedupes engine vs disk watch)
    uint64_t m_lastAnnouncedWrite = 0;
    HostSaveInfo m_lastAnnounced;        // v0.18.84 (6 Nov session, problem 1): what a save request sends when it is newer
    double m_lastAnnounceMs = 0;         // v0.11.1: when it went out (a load right after it is the same event)
    uint64_t m_lastAnnounceFt = 0;       // v0.21.49 (002131): the same moment as a FILETIME (a save written before it is no newer)

    // Host: a save requested for clients (join, mission start).
    bool m_saveWanted = false;
    std::string m_saveWhy, m_saveReasonLogged;
    double m_saveWaitChatMs = 0;                  // v0.18.4 (S8): last "can't save for you yet" chat line
    std::string m_saveWaitChatCause;                // C8: the cause last told to the clients
    const char* m_menuWaitTold = nullptr;   // v0.15.0: what we told clients while the host is at a menu (main menu, character creation)
    double m_saveWantedSinceMs = 0, m_lastSaveAttemptMs = 0;
    uint64_t m_saveWantedWrite = 0;

    // Client
    HostSaveStatus m_client;
    bool m_awaitingSave = false;         // the host's next save is our way in (join)
    // v0.11.0 (two-PC crash 19:55: loading the host's save inside the running world): the load waits for
    // the main menu, the path every later reload took without trouble.
    // v0.18.20 (WORKLIST_2026-10-26b Q2): the 2 s on the menu count per menu world (`menuEpoch`); `tries` = loads the game
    // dropped so far
    struct MenuLoad { bool pending = false; std::string career, file, why; double sinceMs = 0, menuSinceMs = 0; uint64_t menuEpoch = 0; int tries = 0; };
    MenuLoad m_menuLoad;
    void MenuLoadTick(double now);
    // v0.18.20 (Q2, 000330: a load sent 2 s into a main menu world that the game replaced 0.6 s later never ran, and the
    // client sat in the main menu): after a load from the menu, a new main menu world or no new world in 20 s means the
    // game dropped it; it is sent again on the menu now up (3 tries)
    struct LoadCheck { bool active = false; std::string career, file, why; uint64_t epoch = 0; double atMs = 0; int tries = 0; };
    LoadCheck m_loadCheck;
    void LoadCheckTick(double now);
    std::string m_playing;       // v0.21.224 (E4469-1): "<career>/<file>" of the host's copy our last load took, until that file is written again
    bool PlayingCopy(const std::string& what, const std::string& waitMap);
    std::string m_loadingFile;   // v0.18.20 (Q2.3): the save the last load came from, for "Playing the host's save (...)"
    // v0.17.0 (P1.3, two-PC crash 22:22:25 during `open EntryMenu` after the host loaded AutoSave): the trip to the main
    // menu waits until the world is idle: settled, no level mid-load, no matinee playing, no possession change in the
    // last second (10 s at most).
    struct LeaveMenu { bool pending = false; std::string why; bool force = false; double sinceMs = 0; std::string waitingFor; double stoppedMs = 0; double restopMs = 0; };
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
    double m_fellBackMs = 0;               // v0.18.4 (S2.7): when the join fell back to the host's last save
    static constexpr double kAwaitFallbackMs = 15000.0;
    // v0.18.21 (S3): the wait is for the host's save after it travelled (its last save is on another map: never fall back)
    // v0.18.21 (S4): host: the game's Load menu starts a load (SFXEngine.LoadSaveFromCallback); announced now, not after the
    // new world settles (8 s later at 21:40 on 26 Oct)
public:
    void OnLoadStarting(const std::string& career, uint8_t type, int32_t index);
private:
    std::wstring m_earlyLoadPath;
    double m_earlyLoadMs = 0;
    // v0.21.188 (E4229-1): host: from a load's start until its world is up, a save written in the old world is no news
    void LoadStartTick();
    double m_loadStartMs = 0;
    uint64_t m_loadStartEpoch = 0;
    bool m_loadStartTold = false;          // clients were told which save it is (and it isn't the chapter save)
    uint64_t m_toldLoadEpoch = 0;          // the world that load made: the clients load the same save (E4229-2)
    // client: our map isn't the host's though nothing is under way: asked once per map of the host's
    void WrongMapTick(double now);
    double m_wrongMapSinceMs = 0;
    std::string m_wrongMapAsked;
    bool m_hostLoadMapDue = false;
    bool EarlyLoadAnnounced(const HostSaveInfo& engine);
    bool AwaitingTravelSave() const { return m_awaitWhy.rfind("the host went to ", 0) == 0; }
    bool m_loadAfterDownload = false;
    // v0.18.6 (WORKLIST_2026-10-21 T1.4, the host loaded 0004, 0005 and 0009 within 25 s): only the newest host load is
    // followed; a download asked for before a newer "host loaded" is written but not loaded.
    double m_requestMs = 0;
    double m_hostLoadMs = 0;
    uint64_t m_hostLoadEpoch = 0;          // our world when the host's load was announced
    // v0.18.6 (WORKLIST_2026-10-21 T2): where the host is (HostMenuState). Host: what it last sent; client: what it got.
    uint8_t m_hostWhere = 0;
    uint8_t m_sentWhere = 0xFF;
    double m_whereSentMs = 0;
    void HostMenuStateTick(double now);
    uint32_t m_advertCrc = 0;            // 0 = unknown (handshake adverts carry no CRC)
    uint32_t m_advertSize = 0;

    // Client, v0.6.0: no saving while connected (BioPlayerController.bKismetNoSave) ...
    void ClientNoSaveTick();
    void RestoreNoSave();
    void* m_noSavePC = nullptr;          // UObject*: controller we forced; its original flag and reason
    bool m_noSaveOrig = false;
    int32_t m_noSaveOrigReason = 0;
    bool m_noSaveLogged = false;
    // ... and a load the mod didn't start is resynced with the host.
    void ClientWorldWatch(double now);
    uint64_t m_watchEpoch = 0;
    bool m_watchBaselined = false, m_watchSettledThisEpoch = false;
    std::string m_watchMap, m_watchSave;
    double m_expectUntilMs = 0;
    std::string m_expectWhy;
};

} // namespace ME3Coop
