#pragma once
// MissionIntro: the client plays the mission intro (roadmap item 22, stage 9 §5/F3).
//
// Research (v0.7.0 probes, data 2026-10-16): squad selection is SFXGUI_TeamSelect on BioP_Nor (game mode 9);
// the game writes ChapterSave.pcsav as it opens; FinalizeParty only sets each henchman's
// MemberInPartyPlotLabel plot bool and calls ExitScreen(), so `teamselect pick` does the same; after the confirm
// the screen closes (game mode 8) and the mission world arrives ~40 s later (holdtest, S2.22c).
//
// v0.18.2 (P8, user request 2026-10-19 17:51): on by default, with a hard hold. The functrace check (runs 000064-000067,
// squad screen opened by streaming BioH_SelectGUI) showed Flash's ExSelectParty and the confirm box's FinalizeParty (a
// delegate) both reach the ProcessEvent hook. The host's Accept (FinalizeParty(true)) is held: the hook turns it into
// the game's own Cancel and remembers the pick; it is replayed (FinalizeParty(true) from our tick) once every client is
// at squad selection or has given up, or when the host presses "Start without them" (offered after 30 s). The launch
// carries the host's outfits. Clients' squad screens are covered and their own Accept / outfit changes are refused.
// v0.14.0 network side, a soft hold (user decision 2026-10-17; nothing can block the host's Flash screen):
// Host (setting introCoop, off by default): when its squad screen opens and SaveSync has announced the chapter
//   save, IntroState{SquadScreen, save} goes to clients; the host's HUD shows each client's progress
//   (IntroReady) and says when everyone is at squad selection. When the screen closes in game mode 8 (confirmed)
//   the squad's tags go out (IntroState{Launch}); any other close is a back-out (IntroState{Off}).
// Client: loads the chapter save (SaveSync, through the main menu), waits for its own squad screen, then picks
//   the host's squad the way `teamselect pick` does and launches; WorldSync doesn't send it to the main menu for
//   the host's mission meanwhile, and the host's cutscene camera isn't mirrored. If its squad screen doesn't come
//   (or a step times out) it gives up and follows after the intro as before.
// Game thread only.

#include <string>
#include <vector>

#include "Network/PacketDefs.hpp"
#include "EngineBridge.hpp"

namespace ME3Coop {

class MissionIntro {
public:
    static MissionIntro& Get();
    void Initialize();                             // v0.14.0: packet handlers
    void OnSessionEnded();
    void Tick();                                   // watcher, a GObjects check every 2 s; intro states every frame
    void ProbeTeamSelect(const std::string& args); // teamselect | teamselect pick <squad1> [squad2] | holdtest | hold | loadout
    bool ClientIntroBusy() const { return m_client != ClientState::Idle; }
    bool SquadScreenUp() { return FindTeamSelect() != nullptr; }   // v0.18.76: our own squad screen is open (a GObjects scan)   // v0.14.0: client on its way in through the intro
    std::string IntroLine() const { return m_line; }                          // v0.14.0: HUD line (host or client)
    // v0.18.2 (P8, hard hold): the screen's calls, from the ProcessEvent hook (game thread). False = swallow.
    // Host: an Accept while the hold is on is turned into the game's Cancel (the screen stays usable) and remembered;
    // it is replayed when every client is at squad selection, or when the host presses "Start without them".
    // Client in the intro: its own Accept is turned into Cancel and its outfit changes are dropped (the host's apply).
    bool OnFinalizeParty(UObject* gui, Sdk::Parms::FinalizeParty& p);
    bool OnSelectAppearance(UObject* gui, const Sdk::Parms::ExSelectAppearance& p);
    void StartWithout();                           // host, game thread (overlay button task): launch the held squad now
    bool CanStartWithout() const { return m_canStartWithout; }   // host: the button is offered (held, 30 s passed)
    // v0.21.79 (me3-qa, B.7 by recipe): probe "intro status" (the hold and each slot's progress) and "intro startwithout
    // [force]" (the overlay's "Start without them" button; only while the button is offered unless forced)
    void ProbeIntro(const std::string& args);
    bool CoverScreen() const { return m_cover; }   // client: our squad screen is covered by the wait panel
    bool InMapSelection() const { return m_inMap != InMap::None; }   // v0.21.252: client: a squad selection inside this map, up to its last screen
    // v0.21.20 (ME3 demo 30 Nov, item 2): host: that player launched the mission through its own intro (it doesn't wait for
    // the mission's save for clients)
    bool SlotLaunchedWithIntro(uint8_t slot) const { return slot < kMaxPlayers && m_reported[slot] && m_progress[slot] == IntroProgress::Launched; }

private:
    MissionIntro() = default;
    UObject* FindTeamSelect();
    void Describe(UObject* gui);
    bool Pick(UObject* gui, const std::string& a, const std::string& b);
    UObject* PlotTable();

    UObject* m_seenGui = nullptr;                  // the screen we already logged
    // holdtest: how long from the squad confirm (screen closes) to the mission world (room for a hold)?
    bool m_holdArmed = false;
    UObject* m_holdGui = nullptr;
    double m_holdClosedMs = 0;
    void HoldTick(double now);
    std::string m_holdMap;
    uint64_t m_holdEpoch = 0;
    uint64_t m_epoch = 0;
    double m_nextCheckMs = 0;

    // v0.14.0 (stage 9 F3): soft hold.
    enum class HostState { Idle, WaitSave, Holding, Launched };
    HostState m_host = HostState::Idle;
    double m_hostSinceMs = 0;
    UObject* m_hostGui = nullptr;
    uint64_t m_hostEpoch = 0;
    struct Ident { Sdk::FNameRaw tag; Sdk::FNameRaw inParty; Sdk::FNameRaw appearance; int32_t id = -1; bool hasAppearance = false; };
    std::vector<Ident> m_idents;                   // host: the screen's henchmen (plot labels read after it closes)
    uint8_t m_progress[kMaxPlayers] = {};
    bool m_reported[kMaxPlayers] = {};             // v0.18.2: an IntroReady came from that slot since the screen opened
    // v0.18.2 (P8): the hard hold.
    bool m_held = false, m_startWithout = false, m_canStartWithout = false;
    int32_t m_heldIds[2] = { -1, -1 };
    double m_heldSinceMs = 0;
    bool EveryoneReady(std::string* who) const;
    void ReleaseHeld(const char* why);
    std::string IdentName(int32_t id) const;
    static std::vector<Ident> ReadIdents(UObject* gui);
    bool m_cover = false;                          // client: our squad screen is open during the intro (covered)
    double m_refuseNoteMs = 0;
    // v0.18.3 (P9, Cowork 2026-10-19 20:35): "gear" also meant the pre-mission weapon loadout screen. A client in the intro
    // covers it and closes it through its own Exit() once its data is loaded (the loadout stays as it was); the host's is
    // unchanged. Watched from our launch until a few minutes after we arrive in the mission.
    int32_t m_loadoutCursor = 0;      // v0.21.196: where the look for the loadout screen goes on
    double m_loadoutWatchUntilMs = 0, m_nextLoadoutScanMs = 0, m_loadoutNextTryMs = 0, m_loadoutClosedMs = 0;
    double m_loadoutOpenMs = 0;            // v0.18.84 (6 Nov session, problem 9): the Exit waits for the host's launch
    bool m_loadoutHostWaitLogged = false;
    UObject* m_loadoutGui = nullptr;
    UObject* m_loadoutOp = nullptr;                // the SFXSeqAct_LaunchWeaponSelection that opened it (latent op check)
    uint64_t m_loadoutEpoch = 0;                   // v0.18.34 (H2): the world m_loadoutGui/m_loadoutOp belong to
    int m_loadoutTries = 0;
    // v0.18.4 (WORKLIST_2026-10-20d S7, Z12c: both clients picked the squad, closed the weapon screen and never loaded the
    // mission). After the weapon screen the Normandy's launch chain opens the squad record when any squad member can spend
    // talent points (SFXSeqCond_CanSpendTallentPoints -> SFXSeqAct_ShowCharacterRecordGUI, a latent op that waits for the
    // screen). Squad auto-levelling is a per-PC option, so a client can get it when the host doesn't; it sat under our
    // cover panel. Now it closes through its own ExShutdownRecord (ranks go through the host), and a launch that stalls
    // logs the Kismet ops still waiting.
    double m_nextRecordCheckMs = 0;
    bool m_launchStallLogged = false;
    void LaunchTick(double now);
    void LogWaitingOps(const char* why);
    void LoadoutTick(double now);
    // v0.21.250 (E188-1): a squad selection inside a map (London, after the speech): client: covered while the host picks, closed after his
    enum class InMap : uint8_t { None, Selection, After };
    InMap m_inMap = InMap::None;
    uint64_t m_inMapEpoch = 0;
    double m_inMapSinceMs = 0, m_inMapNextMs = 0, m_inMapTryMs = 0, m_hostMenuMs = -1.0e9;
    bool m_inMapHostOn = false, m_inMapLeft = false;   // the host's selection was seen on; left to the player (it didn't close)
    int m_inMapTries = 0;
    UObject* m_inMapGui = nullptr;                     // the selection, then the loadout or the record that is open here
    double m_inMapGuiMs = 0;
    void InMapTick(double now);
    void EndInMap(const char* why);
    void InMapMovieTick(double now);                   // v0.21.252
    double m_inMapMovieMs = 0, m_inMapMovieNextMs = 0;
    int m_inMapMovieTries = 0;
    bool m_inMapPastLoad = false;                      // our own loadout or record has opened: the squad is loaded
    UObject* FindOpenScreen(const char* cls, const char* cls2 = nullptr);
    void ArmLoadoutWatch(double now, double forMs, const char* why);
    void OnHostSquadScreen(UObject* gui);
    void HostIntroTick(double now);
    void HandleReady(uint8_t slot, const IntroReadyPacket& p);
    // v0.21.203 (S4; 004277, 004281, 004292, 004296: the client's world came 1.7 to 2.4 s after the host's, and every scene up to the first
    // reply ran that far behind): the host's level script waits at its first frame until the players who launched with it are in the
    // mission too. WorldInfo.bPlayersOnly, as BioWorldInfo.PauseGame sets it: the world tick (0x599dfd) then runs no level sequence
    static constexpr double kArrivalHoldMs = 5000.0;   // never longer (user decision 26 Dec: short and limited)
    double m_arrivalSinceMs = 0;                       // 0 = not holding
    uint64_t m_arrivalEpoch = 0;
    std::string ArrivalWaitsFor() const;               // the launched players who aren't in the mission yet
    void BeginArrivalHold(double now);
    void ArrivalHoldTick(double now);

    enum class ClientState { Idle, Loading, AtScreen, Launching };
    ClientState m_client = ClientState::Idle;
    double m_clientSinceMs = 0, m_nextScreenCheckMs = 0, m_settledOnShipSinceMs = 0;
    uint64_t m_clientEpoch = 0;
    std::string m_party[2];
    int32_t m_partyApp[2] = { -1, -1 };            // v0.18.2: the host's outfit values for m_party
    bool m_haveParty = false;
    void ApplyHostOutfits(UObject* gui);
    void ClientIntroTick(double now);
    void HandleState(const IntroStatePacket& p);
    void SendProgress(uint8_t progress);
    void ClientGiveUp(const std::string& why);
    std::string m_line;
};

} // namespace ME3Coop
