#pragma once
// v0.19.13 PortIntro (overnight Track 3 item 4, ME3's MissionIntro hard hold of v0.18.2 on the port interface): the
// host's squad selection waits for the co-op players, and the players' screens are covered while the host picks.
//
// Both games open squad selection as the GUI panel 'PartySelect' with a BioSFHandler_PartySelection (ME1's PC subclass
// BioSFHandler_PCPartySelection adds no fields). The dumps' script (docs: SdkLayout.hpp of each game): the screen's
// HandleEvent(2) stores the pick (m_nPartyMember1/2) and opens the confirm box; the box's native input delegate calls
// FinalizeParty(bAPressed, ...): true sets the InParty plot bools and closes the screen (the mission goes on from the
// Kismet that opened it), false is the game's own Cancel.
//   * Host (in a session, setting introCoop): the screen is found by the game's own test (MassEffectGuiManager
//     GetPanelByTag('PartySelect'), every second). IntroState SquadScreen goes to every client (again every 5 s). A
//     confirm (FinalizeParty true) while a connected client hasn't said it is ready is turned into the game's Cancel
//     and held; it is replayed (FinalizeParty(true) with the held pick) when every client is ready, or when the host
//     picks "Start without them" (offered after 30 s, overlay -> Squad). When the screen closes after a launch,
//     IntroState Launch carries the two squadmates' tags; closed without one: IntroState Off.
//   * Client: IntroState SquadScreen covers its screen ("The host is choosing the squad") and it reports IntroReady:
//     AtSquadScreen once it is in the host's map and not loading a save, Loading before that. Its own squad screen (if
//     its Kismet opened one) can't be confirmed while the host picks; at the host's Launch it gets the host's squad and
//     is confirmed with it. The cover lifts on the next world (the mission) or 30 s after the launch.
// ME3's chapter-save step (clients play the intro from their own Normandy) is not ported: the ports' clients follow the
// mission by the host's next save, as before.

#include <cstdint>
#include <string>

#include "Network/PacketDefs.hpp"
#include "EngineBridge.hpp"

namespace ME3Coop {

struct GameSnapshot;

class PortIntro {
public:
    static PortIntro& Get();
    void Initialize();
    void Tick();
    void OnSessionEnded();
    void FillSnapshot(GameSnapshot& s) const;
    // v0.21.124 (ME2 host body, me2-qa 003012): a client covered while the host chooses the squad (IntroState SquadScreen)
    bool ClientWaitingForSquad() const { return m_client == ClientState::Watching; }
    double OwnScreenClosedMs() const { return m_ownScreenClosedMs; }   // v0.21.394: client: our own squad screen closed and the map goes on
    void StartWithout();                                   // host: launch without the players not ready yet
    // The ProcessEvent hooks (game thread): the confirm box's answer and the screen's Flash commands.
    void OnFinalizeParty(UObject* handler, void* parms);
    void OnHandleEvent(UObject* handler, uint8_t command);
    // cooptest intro [state | open [nostream] | hold | ready <0|1|2> | without | confirm | cancel | screen | launch <tag> [tag] |
    // off | notready <s>]
    void Probe(const std::string& args);

private:
    PortIntro() = default;
    double m_ownScreenClosedMs = -1e9;
    enum class HostState { Idle, Holding, Launched };
    enum class ClientState { Idle, Watching, Launched };
    bool ResolveHooks();
    UObject* GuiManager();
    UObject* OpenScreen();                                 // the open squad screen's handler, or null
    void ProbeShow(const char* why);                       // cooptest intro open: ShowPartySelect, a check 2 s later
    std::string DescribeScreen();                          // what GetPanelByTag('PartySelect') finds, for the probe
    std::string MemberTag(UObject* handler, int index);
    bool EveryoneReady(std::string* who) const;
    void HostTick(double now);
    void ClientTick(double now);
    void HostBegin(UObject* handler, const char* why);
    void ReleaseHeld(const char* why);
    void Confirm(UObject* handler, bool aPressed, const char* why);   // FinalizeParty, let through by our hook
    void HandleState(const IntroStatePacket& p);
    void HandleReady(uint8_t slot, const IntroReadyPacket& p);
    void SendProgress(uint8_t progress);
    void ClientLaunch();
    void ConfirmOwn(UObject* own, const char* why);   // v0.21.115: the host's squad on our own screen, confirmed
    void LateScreenTick(double now);   // v0.19.53 (E2)

    // Host
    HostState m_host = HostState::Idle;
    UObject* m_handler = nullptr;
    uint64_t m_hostEpoch = 0;
    double m_hostSinceMs = 0, m_nextResendMs = 0, m_heldSinceMs = 0;
    uint8_t m_progress[kMaxPlayers] = {};
    bool m_reported[kMaxPlayers] = {};
    bool m_held = false, m_startWithout = false, m_canStartWithout = false, m_launchSeen = false, m_forcedHold = false;
    int m_heldMembers[2] = { -1, -1 };
    std::string m_launchTags[2];
    // v0.19.19 (WORKLIST_2026-10-28 item 3): the screen the launch was confirmed on and when; a second screen left open no
    // longer keeps the host "holding" (the launch counts once that screen is gone or 3 s after the confirm)
    UObject* m_launchHandler = nullptr;
    double m_launchSeenMs = 0;
    // Client
    ClientState m_client = ClientState::Idle;
    uint64_t m_clientEpoch = 0;
    double m_clientSinceMs = 0, m_lastStateMs = 0;
    std::string m_watchHostMap;                            // v0.19.19: the host's map when the cover went up
    double m_notReadyUntilMs = 0;                          // cooptest intro notready <s>: report "loading" until then
    uint8_t m_sentProgress = 0xFF;
    std::string m_party[2];
    bool m_haveParty = false;
    // v0.20.104 (ME1, the 8 Nov session's E1, X57): our own squad screen was confirmed at the host's launch; ME1's mission goes on
    // in the same map, so the cover lifts once that screen has closed (not 30 s on: it hid the launch movie)
    bool m_ownConfirmed = false;
    // v0.21.115 (ME2, me2-qa 002902, Horizon: the host's launch reached us 3 ms before our own squad screen's HandleEvent(1) and
    // 7 s before our world settled; the confirm was lost and our squad kept Shepard alone): the screen that last opened, and
    // a confirm waiting for our screen to open and our world to settle (at most kConfirmWaitMs)
    UObject* m_openedHandler = nullptr;
    uint64_t m_openedEpoch = 0;
    bool m_confirmPending = false;
    // v0.21.116 (ME2, me2-qa 002905/002902, Horizon: our screen opened, or opened again, after our confirm, and stayed up;
    // our squad kept Shepard alone): when the last screen opened, our last confirm and the host's last launch, and how many
    // screens have been confirmed again since that launch
    double m_openedMs = 0, m_ownConfirmMs = 0, m_hostLaunchMs = 0;
    int m_reconfirms = 0;
    void ReopenTick(double now);
    double m_confirmPendingSinceMs = 0;
    bool m_leftBehindChecked = false;   // v0.21.64 (ME1 H5, the Normandy's airlock): a launch with no map change, checked once
    // v0.19.53 (ME2, the 3 Nov session's E2): a squad screen of ours that opens after the host launched (a reload of a save made
    // at squad selection) is confirmed with the host's squad; once per screen
    UObject* m_lateScreen = nullptr;
    double m_lateCheckMs = 0;
    // Both
    bool m_releasing = false;                              // our own FinalizeParty call: the hook lets it through
    double m_nextCheckMs = 0, m_nextResolveMs = 0, m_refuseNoteMs = 0;
    Sdk::FNameRaw m_panelTag{};
    bool m_haveTag = false, m_loggedNoMgr = false;
    // v0.19.17: cooptest intro open waits for the squad screen's streaming level (ME2's BioH_SelectGUI) to show
    bool m_openWaiting = false;
    double m_openSinceMs = 0, m_openCheckMs = 0;
    double m_openVisibleMs = 0;                            // v0.19.19: when the level turned visible (it may open its own screen)
    std::string m_line;
    bool m_cover = false;
};

} // namespace ME3Coop
