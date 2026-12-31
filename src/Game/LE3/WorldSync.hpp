#pragma once
// WorldSync: host-authoritative world state that is not combat.
//
//   * Map transitions      host announces combat-mission maps; clients follow (debounced)
//   * Sub-level streaming  host sends the COMPLETE loaded/visible list on change; clients
//                          converge both ways (load AND unload) via LevelStreamingStatusChanged
//   * Doors                host polls every SFXDoor's ESFXDoorState and sends changes; clients
//                          apply them with SFXDoor.SetDoorState. No more proximity force-opening.
//   * Cinematic camera     host streams its camera POV while a cutscene/conversation camera is
//                          active; clients override their POV right after Camera.UpdateCamera
//   * Conversations        host sends the current subtitle and reply wheel; the overlay shows it

#include <cstdint>
#include <deque>
#include <string>
#include <unordered_map>
#include <unordered_set>
#include <vector>

#include "Network/PacketDefs.hpp"
#include "EngineBridge.hpp"

namespace ME3Coop {

class WorldSync {
public:
    bool StoodIn(UObject* level, double now) const;   // v0.18.21b (S5); public for the levels probe (v0.18.24)
    bool FarFromHostShepard(APawn* mine, float units) const;   // v0.21.70
    static WorldSync& Get();
    void Initialize();
    // v0.18.125 (GalaxyHelm): while we fly our own galaxy map, the host's hides and unloads of the galaxy map levels wait
    void SetKeepGalaxyLevels(bool on) { m_keepGalaxyLevels = on; }

    void Tick();                         // game thread
    void OnCameraUpdated();              // game thread, right after Camera.UpdateCamera
    void OnPlayerJoined(uint8_t slot);   // host: send full world state to the newcomer
    void OnHostMapAnnounced(const std::string& map);   // client
    void ResumeMapFollow() { if (!m_hostMap.empty()) FollowHostMap(m_hostMap); }   // v0.14.0 (F3): the intro gave up
    void OnSessionEnded();               // game thread: drop host state, release input/camera
    void SetHostDifficulty(uint8_t level);   // client, from the roster (v0.6.0; 0xFF = unknown)

    bool HostInCinematic() const { return m_remoteCinematic; }
    const std::string& HostMap() const { return m_hostMap; }
    // v0.4.3: client waiting in the main menu for the host's first save inside a mission.
    std::string AwaitingMissionSave() const { return m_awaitingMissionSave; }
    void ClearAwaitingMissionSave() { m_awaitingMissionSave.clear(); }
    // Host: has the map transition for `map` gone out? SaveSync holds mission saves until it has.
    bool HostAnnouncedMap(const std::string& map) const;
    bool LocalCinematic() const { return m_localCinematic; }
    // v0.18.15 (WORKLIST_2026-10-25 L6): client: for a host scene, load and show what it needs here (never unloads anything).
    // StreamInLevel: one level by package name (a host op's own level); 1 = asked now, 0 = loaded already, -1 = not in our
    // streaming list. ShowHostVisibleLevels: every level the host shows that we don't; returns how many were asked for.
    int StreamInLevel(const std::string& package, const char* why);
    int ShowHostVisibleLevels(const char* why);
    std::string VisibleLevelsHere() const;      // for the logs
    std::vector<std::string> VisibleLevelList() const;   // v0.18.17 (M5.1): the streaming levels visible now
    bool LocalConversationRunning() { return LocalFullConversation() != nullptr; }   // v0.17.0 (CutsceneWatch)
    UObject* LocalTalk() { return LocalFullConversation(); }                       // v0.18.81: KismetSync's hub talk guard
    // v0.21.274 (N5), client: does our copy of the host's running talk run here; the host's place in it now; is our copy short of that place?
    bool TalkCopyRuns();
    int64_t HostTalkPlace() const { return m_trailBase + static_cast<int64_t>(m_hostTrail.size()) - 1; }
    bool CopyShortOf(int64_t place) { return TalkCopyRuns() && m_copyFound && m_copyAt < place; }
    UObject* LocalConversationData();           // v0.18.38: the running full conversation's BioConversation (or nullptr)
    // v0.18.28 (WORKLIST_2026-10-27 A1): probe `camstate`: our camera's state in one line (view target, camera mode, fade,
    // black screen, cinematic flags, the host's scene)
    void ProbeCamState();
    // v0.18.31 (WORKLIST_2026-10-28 D2): probe `camstate break|black|fade|all`: leave our camera the way a host scene can
    // (view target on `cam`, the game's black screen up, the camera faded out), then run the after-scene check as if the
    // host's scene had ended now
    void ProbeCamBreak(UObject* cam, bool black, bool fade, bool hold = false);   // v0.21.37: hold = no after-scene check
    int32_t LocalConversationResRef();          // v0.18.18 (N2): our full conversation's resref, 0 = none
    // v0.21.2 (WORKLIST_2026-11-10 S7, 9 Nov 21:15: "Clients get conversation early and see dialogue wheel"): CutsceneWatch started
    // the host's conversation op here; the conversation that starts is the host's, its wheel hidden in hubs too
    void NoteHostConversationStarted() { m_hostConvStartMs = EngineBridge::NowMs(); m_hostConvResRef = 0; }
    // v0.17.0 (protocol 430, P4.5): fractured meshes (glass) break on clients where they broke on the host.
    void HostFractureHit(UObject* actor, const FVector& hit, const FVector& momentum);
    void ClientFractureHit(UObject* actor, const FVector& hit, const FVector& momentum, UObject* instigator);   // v0.18.73 (O3)
    void HandleFractureHit(const FractureHitPacket& p, uint8_t fromSlot = 0);
    // v0.18.90 (6 Nov session report 11: the Grunt mission's webs and rachni eggs, destroyed on one screen only): an SFXPlaceable
    // destroyed on the host is destroyed on clients (as a simulated proxy: its effects, no area damage or swarmer); one a
    // client destroyed is destroyed on the host the game's way, which sends it on. Probe `placeable list|kill|apply [filter]`.
    void HandlePlaceable(const FractureHitPacket& p, uint8_t fromSlot);
    void ProbePlaceable(const std::string& args);
    const DialogueStatePacket& RemoteDialogue() const { return m_remoteDialogue; }
    // v0.4.5: conversation wheel input (BioSFHandler_Conversation.SelectEntry/SelectInterrupt),
    // seen before it runs. Host: report the choice. Client: false = swallow it (the host chooses).
    bool OnLocalConversationInput(UObject* handler, bool interrupt, void* parms);
    // v0.6.0: the wheel was just filled; a client in the host's conversation hides it (AS_HideWheel).
    void OnConversationOptionsUpdated(UObject* handler);
    void SetProbeHideWheel(bool on) { m_probeHideWheel = on; }
    bool ProbeHideWheel() const { return m_probeHideWheel; }
    // Single-PC probes (BodyProbe commands nopause / pausestate / convwatch / convreply).
    void SetForceKeepRunning(bool on) { m_forceKeepRunning = on; }
    bool ForceKeepRunning() const { return m_forceKeepRunning; }
    void SetConvWatch(bool on) { m_convWatch = on; }
    bool ConvWatch() const { return m_convWatch; }
    void LogPauseState();
    void ProbeConvClick(const std::string& what);   // v0.21.220: the host's click on its dialogue wheel
    void ProbeVoteRaw(const std::string& args);     // v0.21.220: a client's vote past its own checks
    void LogConversationState();
    void ProbeReply(int reply);
    void ProbeConvAuto(const std::string& args);     // v0.21.223: a recipe's host answers its wheels by itself
    void ProbeVote(int line);                        // v0.21.51: client: "vote <n>" = Ctrl+n (the n-th line of the vote box)

    void ResolveTlk(int32_t strRef, std::string& out);   // TLK string (SFXGame.GetSimpleString), cached; public since v0.8.0
    // v0.10.0 (stage 6): dialogue voting (setting dialogueVoting, off by default).
    void VoteTick(double now);
    void FillVote(struct GameSnapshot& s) const;
    bool VotingOn() const;                       // v0.11.0: the host's setting decides (clients: from its dialogue state)
    unsigned PlainVoteDigits() const;            // v0.18.2 (P7): bit i: plain i+1 votes now (our game in conversation mode)
    void HandleVote(uint8_t slot, const DialogueVotePacket& p);
    // v0.21.58 (me3-qa 002221): lifts the game's black screen (Hide with a fade) if it is up; true if it was up
    bool LiftBlackScreen(bool* lifted = nullptr);
    bool BlackScreenShown() { return BlackScreenUp(); }   // v0.21.66 (R2524-1): the overlay hides under it
private:
    friend class StateReport;   // v0.21.36: StuckWatch's OrphanFade reads BlackScreenUp
    WorldSync() = default;

    // Host
    void HostTick(double now);
    void SendMapTransition(uint8_t toSlot);
    void CollectStreaming(std::vector<SubLevelEntry>& out);
    void SendStreaming(uint8_t toSlot, bool force);
    void ScanDoors();
    void SendDoors(uint8_t toSlot, bool full);
    bool DetectCinematic();
    void SendCinematic(double now);
    // v0.21.19 (DECISIONS 4f541bed): client: the host's "hide helmet in cinematics" option goes into our PRI (the game reads it
    // at each cinematic's start) and, in a cinematic already running here, onto our copy of the host's Shepard
    void ApplyHostHelmetOption(bool hide);
    int m_helmetLogs = 0;
    // v0.21.19 (DECISIONS 4f541bed, "Vote for Investigate"): host: the conversation wheel's handler (from
    // UpdateConversationOptions); the vote lists what the wheel shows, and its Investigate slot is one more line at index
    // m_voteInvestigate (-1 none); a majority for it opens the wheel's sub-menu and a new round votes on its replies
    UObject* m_convHandler = nullptr;
    int32_t m_convHandlerResRef = 0, m_convHandlerEntry = -1;
    bool VoterHere(uint8_t slot) const;          // v0.21.221: the vote waits for this player (Voter::Here)
    int m_voteInvestigate = -1;
    int m_voteLevel = -1;                        // v0.21.220: the wheel's level in this round: 0 top, 1 the Investigate sub-menu, -1 not known yet
    int m_voteReturn = -1;                       // v0.21.53 (DECISIONS 088492eb): the sub-menu's Return line, as one more vote line
    void VoteListSlotsCheck();                                          // v0.21.56: V2119-2 when a vote ends on the fallback list
    bool HostWheelSlots(UObject* ctrl, uint16_t& mask, int& investigateWheelPos, int* returnWheelPos = nullptr) const;
    UObject* m_helmetForcedOn = nullptr;   // the Shepard copy whose cinematic helmet we forced off (once per scene)
    void PollDialogue(double now);

    // Client
    void ClientTick(double now);
    void DifficultyTick();
    bool m_probeHideWheel = false;      // probe: hide our wheel in single player too
    int32_t m_hiddenWheelLoggedFor = -1; // conversation resref we logged a hide for
    int32_t m_shownWheelLoggedFor = -1;  // v0.21.57 (E.1): conversation resref we logged a shown (own) wheel for
    int32_t m_shownWheelResRef = 0;      // v0.21.57 (E.1): that wheel, watched until the host names it or it ends
    double m_hostConvStartMs = 0;        // v0.21.2 (S7): when we started the host's conversation op (0 = none pending)
    int32_t m_hostConvResRef = 0;        // v0.21.2 (S7): the conversation that op started here (the host's), 0 = none
    int m_hostDifficulty = -1;          // client: host's level, -1 unknown
    int m_ownDifficulty = -1;           // client: our level in this world before we changed it
    uint64_t m_diffEpoch = 0;
    void FollowHostMap(const std::string& map);
    void ApplyStreaming(const uint8_t* data, size_t size);
    void ApplyDoors(const uint8_t* data, size_t size);

    uint64_t m_epoch = 0;
    double m_lastStreamMs = 0, m_lastDoorPollMs = 0, m_lastDoorScanMs = -1e9, m_lastCineMs = 0, m_lastDialogueMs = 0;

    // Host state
    std::string m_lastAnnouncedMap;
    std::string m_announcedHere;                 // v0.21.224 (E4469-1): the mission map announced in this world, also when InMission goes off
    uint64_t m_announcedHereEpoch = 0;
    uint32_t m_streamingHash = 0;
    struct DoorRef { UObject* door; uint32_t id; uint8_t lastState; };
    std::vector<DoorRef> m_doors;
    bool DropDeadDoors();                       // v0.18.0: true if any tracked door left the world
    bool m_localCinematic = false;
    DialogueStatePacket m_lastDialogue{};
    std::unordered_map<int32_t, std::string> m_tlkCache;

    // Client state
    std::string m_hostMap;
    std::string m_pendingTransition;
    std::string m_awaitingMissionSave;
    double m_lastTransitionMs = -1e9;
    bool m_remoteCinematic = false;
    bool m_keepGalaxyLevels = false;     // v0.18.125
    void SceneCameraLog(double now);            // v0.18.8b (22c S2): a client's camera during a host scene, once a second
    double m_sceneCamLogMs = 0;
    std::string m_sceneCamLast;
    // v0.18.18 (WORKLIST_2026-10-25c N3, the Liara intro black on the client with fade 0.00 and its cameras followed): the
    // game's own black screen. The host flags its state in CutsceneStateSync; a client whose black screen stays up 1.5 s
    // while the host's is down lifts it. The first 5 s of every host scene are logged every 0.5 s.
    UObject* BlackScreen();                     // the live BioSFHandler_BlackScreen (cached), or null
    bool BlackScreenUp(float* alpha = nullptr, int* mode = nullptr);
    void BlackScreenTick(double now);
    UObject* m_blackScreen = nullptr;
    double m_blackScanMs = 0;
    bool m_hostNoSceneCam = false;       // v0.21.158 (E3910-1): the host's scene has no camera of its own right now (a movie plays)
    double m_ownSceneCamMs = 0;          // since when our own scene's camera stands in for it
    int m_ownSceneCamLogs = 0;
    // v0.21.161 (E3934-1): the host's unload of a level whose cutscene still plays here waits, kSceneLevelHoldMs at most
    struct SceneHold { double sinceMs = 0, lastMs = 0; };
    std::unordered_map<std::string, SceneHold> m_sceneHolds;
    static constexpr double kSceneLevelHoldMs = 10000.0;
    double m_leftCineMs = 0;             // since when our cinematic mode is on with no scene left on any screen
    // v0.21.166 (E3956-1): client: the streaming state names the host has had on in this world, and when its first list came
    std::unordered_set<std::string> m_hostNamedStates;
    uint64_t m_hostNamedEpoch = 0;
    double m_hostNamedSinceMs = 0;
    static constexpr double kHostBehindMs = 30000.0;
    // v0.21.162 (E3934-1): a level went while its cutscene still played here: what the scene would have undone at its end is undone
    // by us once the host's scene is over (cinematic mode off, the squad active again)
    void NoteLevelUnloaded(const std::string& level, const char* who, bool gone = true);
    int ShowSquadAfterCut();             // how many were still hidden
    double m_sceneCutMs = 0;
    bool m_sceneCutSquad = false;
    std::string m_sceneCutLevel;
    static constexpr double kSceneCutKeepMs = 20000.0;    // after the host's scene ended (v0.21.163; it was: after the unload)
    static constexpr double kSceneCutMaxMs = 180000.0;    // v0.21.163: after the unload
    bool m_hostBlack = false;
    // v0.21.15 (A1 hardening): a mission scene of the host's that isn't running here, only mirrored by its camera: our combat
    // HUD and our own Shepard are hidden, and given back when the mirror ends (only what we changed)
    void MirrorCosmeticsTick();
    void MirrorCosmeticsRestore(bool pawnToo, const char* why);
    double m_mirrorOnlySinceMs = 0;
    uint64_t m_mirrorEpoch = 0;
    UObject* m_mirrorWI = nullptr;            // the BioWorldInfo whose bKismetShowHUD we cleared
    UObject* m_mirrorHud = nullptr;           // the HUD whose bShowHUD we cleared
    UObject* m_mirrorPawn = nullptr;          // our Shepard we hid
    bool m_mirrorLogged = false;
    double m_cineSinceMs = 0, m_blackSinceMs = 0, m_sceneStartLogMs = 0;
    int m_blackLifts = 0;
    int m_sceneCamLogs = 0;
    // v0.18.28 (WORKLIST_2026-10-27 A1, 000394: a client that joined during the host's door scene kept a black screen with only
    // the HUD for 8 minutes; its last line had the view target on the scene's CameraActor_6): from 1.5 s to 12 s after the
    // host's scene ends, every second, our camera is checked: the view target back on our pawn, our black screen lifted,
    // the camera fade off, each once per scene end and logged.
    std::string CameraState();
    static std::string FadeFields(UObject* cam);   // v0.18.32 (E1): FadeAmount, fading on/off, alpha, time, time left
    void SceneEndTick(double now);
    double m_sceneEndMs = 0, m_sceneEndNextMs = 0;
    int m_sceneEndFixes = 0, m_sceneEndLogs = 0;
    bool m_sceneEndViewFixed = false, m_sceneEndBlackFixed = false, m_sceneEndFadeFixed = false;
    FVector m_camLoc; FRotator m_camRot; float m_camFov = 70.0f;
    DialogueStatePacket m_remoteDialogue{};
    double m_remoteDialogueMs = 0;              // v0.15.1: when m_remoteDialogue arrived (client vote countdown)
    int m_streamingLogsThisWorld = 0;
    uint64_t m_streamDropLogEpoch = 0;   // v0.18.6 (T1.2)
    static uint8_t StreamState(bool loaded, bool visible) { return static_cast<uint8_t>((loaded ? 1 : 0) | (visible ? 2 : 0)); }
    void LogLocalStreamingChanges();
    bool RestoreHostLevel(const std::string& name, uint8_t hostState);   // v0.18.4 (S1.2)
    static constexpr int kCatchUpLines = 3;   // v0.18.34 (H7): a conversation this many of the host's lines behind skips a line
    // v0.18.34 (WORKLIST_2026-10-31 H1, the Eva chase crash): the host's BioWorldInfo streaming state names on clients
    void SendStreamStates(uint8_t toSlot, bool force);
    void ApplyStreamStates(const WorldStreamStatesPacket& p);
public:
    // v0.21.240 (E4544-1): a skipped SetMultipleStreamingStates turns on a state the host hasn't had on yet: its output waits (client)
    bool HoldStreamStateOp(UObject* op);
    bool StreamHoldIn(const std::string& opPath) const;   // an op waits so in this op's level
private:
    struct StreamHold { UObject* op; std::string path; std::vector<std::string> names; double sinceMs; uint64_t epoch; std::vector<UObject*> seen; };
    std::vector<StreamHold> m_streamStateHolds;
    bool HostHadStates(const std::vector<std::string>& names) const;
public:
    bool HostSetStreamStates(const std::vector<std::string>& names, bool on, std::string& how);   // v0.21.256: as BioSeqAct_SetStreamingState does
    int DropFromLoadOnly(const char* state, const std::vector<std::string>& levels);   // v0.21.259 (E591-1): entries taken out
    bool StreamStateOn(const char* name) const;      // v0.21.250 (E188-1): on in our world now (a client's follow the host's)
private:
    void ReleaseStreamStateHolds(double now);
    uint32_t m_streamStatesHash = 0;
    double m_streamStatesFullMs = 0;
    int m_streamStateLogs = 0;
    // v0.18.35 (WORKLIST_2026-10-31c K2/K3)
    bool StateNameFromTriggers(const std::string& name, Sdk::FNameRaw& out, std::string& from);
    std::unordered_set<std::string> m_streamStateMissing;   // per world: names neither FindName nor a trigger knows
    uint32_t m_streamStatesRecvHash = 0;
    // v0.17.0 (P1.2, two-PC crashes 22:26:35 and in the first session: the client walked into 310Cafeteria while it was
    // still loading): while we control a squadmate and our game streams a level, movement input is held (look stays
    // free) until nothing is mid-load here and the host has that level visible; 20 s at most (soft hold).
    void BoundaryHoldTick(double now);
    void ReleaseBoundaryHold(const char* why);
    std::unordered_map<std::string, uint8_t> m_hostLevelState;
    std::unordered_set<std::string> m_hubPutBack;            // v0.21.262 (E233-2): levels put back in a hub while we watched the host's scene
    std::unordered_map<std::string, double> m_holdEndedMs;   // v0.18.8b (22c M1): last hold per level (5 s debounce)
    std::unordered_map<std::string, bool> m_holdSkipLogged;
    // v0.17.0 (P5.1, two-PC 23:15: the host docked at the Citadel from the galaxy map; the client stayed on BioP_Nor):
    // every host map change is announced; travel to a map outside missions asks for a fresh save clients load.
    std::string m_lastHostAnyMap;
    std::unordered_map<UObject*, double> m_fractureSentMs;      // host: rate limit per actor
    struct PlaceRef { UObject* pl; int32_t index; bool destroyed; bool applied; };   // v0.18.90
    std::vector<PlaceRef> m_placeables;
    double m_placeScanMs = -1e9, m_placeTickMs = 0;
    int m_placeLogs = 0;
    void PlaceableTick(double now);
    void ScanPlaceables();
    bool PlaceableDestroyedNow(const UObject* pl) const;
    bool DestroyPlaceableHere(UObject* pl, bool authority);
    std::string m_placeHudPath;        // v0.21.67 (V2165-1): checked again 1.5 s after a placeable is destroyed on another's word
    double m_placeHudAtMs = 0;
    PlaceRef* PlaceRefOf(UObject* pl);
    std::unordered_map<uint32_t, UObject*> m_fractureCache;     // client: path hash -> our actor
    bool m_applyingFracture = false;   // v0.18.73 (O3): the host breaks a client's glass (not sent again by HostFractureHit)
    int m_fractureLogs = 0;   // from the host's last streaming packet
    std::string m_holdLevel;
    double m_holdSinceMs = 0;
    UObject* m_holdPc = nullptr;
    std::string m_holdStatus;
    // v0.4.4 (stage 3 run 3): the client's own copy of a mirrored conversation showed the reply
    // wheel too. v0.4.5 (run 4: it never followed): the host reports each choice as it is made
    // (DialogueChoicePacket); the client answers its own wheel with it when it reaches that entry.
    void ApplyDialogueChoices(double now);
    void CatchUpConversation(double now);       // v0.18.8 (R2, T8.1): a late copy skips to the host's line
    void RetryAnswerSkip(UObject* ctrl, double now);   // v0.21.255 (E205-1)
    UObject* m_reskipCtrl = nullptr;     // client: the choice is queued, the skip of the entry's line was refused (compared only)
    void* m_reskipMatinee = nullptr;     // that line's matinee (compared only)
    int32_t m_reskipEntry = -1, m_reskipReply = -1;
    float m_reskipTimer = 0.0f;
    double m_reskipSinceMs = 0, m_reskipNextMs = 0;
    int m_reskipTries = 0;
    int32_t m_trailResRef = 0;                  // the host's conversation and the entries it passed through, in order
    std::vector<int32_t> m_hostTrail;
    // v0.21.274: places in the host's trail counted over all its talks (m_trailBase + the index), and the one our copy has reached
    int64_t m_trailBase = 0, m_copyAt = -1;
    void* m_copyCtrl = nullptr;
    int32_t m_copyEntry = -1;
    bool m_copyFound = false;
    std::vector<double> m_hostTrailMs;          // v0.21.109: when each trail entry came (our clock)
    std::vector<double> m_hostTrailLeftMs;      // v0.21.110: when the host left it (to a reply line, entry -1, or the next entry); -1 = not yet
    std::vector<double> m_hostTrailLineEndMs;   // v0.21.112: when the host's subtitle first changed on it (its own line ended); -1 = not yet
    std::string m_hostLineText;                 // v0.21.112: the subtitle of the host's newest trail entry (its own line)
    int32_t m_lagEntry = -1;                    // v0.21.109: our current entry and since when; the entry we skipped for lag
    double m_lagEntryMs = 0;
    int32_t m_lagSkipped = -1;
    int m_lagLogs = 0;                          // v0.21.111: per-line timing lines (diagnostic), per conversation
    std::string m_lagLineText;                  // v0.21.112: our entry's own line (subtitle), when it ended, whether we skipped it
    double m_lagLineEndMs = -1.0;
    bool m_lagLineSkipped = false;
    static constexpr double kLineLagSlackMs = 1500.0;
    static constexpr double kOwnLineSlackMs = 500.0;    // v0.21.112: an entry's own line we have played longer than the host did;
                                                        // v0.21.113 (003336: each skip left us the whole 1 s behind; unskipped lines match within 0.1 s): 0.5 s
    static constexpr double kLineTextSettleMs = 400.0;  // the subtitle seen in an entry's first 0.4 s is its own line
    int LinesAhead(UObject* ctrl, int32_t from, int32_t to);   // v0.21.227: how many lines after ours the host's lies (0 = not after it)
    const UObject* m_aheadConv = nullptr;                       // its last answer; compared only
    int32_t m_aheadFrom = -1, m_aheadTo = -1;
    int m_aheadLines = 0;
    UObject* m_catchCtrl = nullptr;
    int m_catchSkips = 0;
    double m_catchNextMs = 0;
    double m_catchSinceMs = 0;           // v0.18.22 (S7)
    bool m_catchLongLogged = false;
    std::string m_catchLastHow;
    UObject* LocalFullConversation();
    bool m_voteLocalConv = false;                // v0.18.53: our own game runs a conversation (the vote box shows in a hub scene we were told to skip)
    struct PendingChoice { DialogueChoicePacket pkt; double recvMs; double nextTryMs; int tries; bool waitLogged = false; };   // v0.18.17 (M2): waitLogged
    std::deque<PendingChoice> m_choices;
    // v0.10.0 voting. Host: the open wheel and each player's vote; client: our vote for the host's wheel.
    int32_t m_voteResRef = 0, m_voteEntry = -1;
    double m_voteStartMs = 0;
    double m_voteGraceMs = -1;                   // v0.21.218: the time is up and a vote is in, since then (-1: not yet): kVoteGraceMs more
    double m_voteLateStartMs = -1;               // v0.21.218: the m_voteStartMs of the vote whose "stays open" line is written
    std::string m_myVoteText;                    // v0.21.218: client: the line we voted for
    bool m_voteDone = false;
    int m_votes[kMaxPlayers] = { -1, -1, -1 };
    int m_myVote = -1;
    int32_t m_myVoteResRef = 0, m_myVoteEntry = -1;
    double m_myVoteSeenMs = 0;                   // v0.21.49 (002130): the box line waits 250 ms for the host's scene decision
    int m_myVoteLoggedCount = -1;                // the box's reply count we last logged (-1: none yet for this entry)
    bool m_myVoteNoBoxLogged = false;
    int32_t m_voteListLoggedResRef = 0, m_voteListLoggedEntry = -1;   // host: the vote list's source, logged once per wheel
    double m_voteListLoggedStartMs = -1;
    bool m_voteListFellBack = false;                                    // v0.21.56: the list sent is the fallback; slots checked on
    uint32_t m_voteKeysDown = 0;
    uint32_t m_voteDeadKeysDown = 0, m_voteDeadLogged = 0;   // v0.18.17 (M3): keys 1-6 with no reply on the host's wheel
    int32_t m_voteDeadResRef = 0, m_voteDeadEntry = -1;
    static int VoteOrder(const DialogueStatePacket& d, int* order);   // v0.18.17 (M3)
    UObject* m_appliedCtrl = nullptr;            // don't answer the same wheel twice (hub entries repeat)
    int32_t m_appliedResRef = 0, m_appliedEntry = -1;
    double m_appliedMs = 0;
    uint16_t m_choiceSeq = 0;                    // host
    void PollHostReplies();                      // host: detect the chosen reply from the conversation
    UObject* m_hostPollCtrl = nullptr;
    int32_t m_hostWheelEntry = -1, m_hostLastReply = -1;
    int32_t m_hostAnsweredEntry = -1;            // v0.18.17 (M4): the wheel entry whose pick went out; not armed again until the entry changes
    bool m_hostInterruptShown = false, m_hostInterruptTaken = false;   // v0.8.0 item 23
    bool m_loggedHostWheelInput = false;
    double m_lastBlockedNoticeMs = 0;            // client
    // v0.4.5: no single-player pauses while connected (SFXGRI.bPauseForCommand, as ME3 MP).
    void KeepWorldRunning(bool connected);
    UObject* m_pauseFlagGri = nullptr;           // the GRI whose bPauseForCommand we cleared
    bool m_loggedPauser = false;
    bool m_forceKeepRunning = false;             // probe: as if players were connected
    void ConvAutoTick(double now);               // v0.21.223
    double m_convAutoMs = -1;                    // the delay; < 0 = off
    int m_convAutoPos = 0;
    double m_convAutoOpenMs = 0;
    int32_t m_convAutoConv = 0, m_convAutoEntry = -1;
    std::unordered_map<int32_t, int> m_convAutoSeen;   // entry -> answers given in this conversation
    bool m_convWatch = false;                    // probe: log wheel input without a session
    std::string m_lastConvState;
    // Safety net: look/move input left ignored after a cutscene with no cutscene running.
    void InputWatchdog(double now);
    double m_inputStuckSinceMs = 0;
    std::unordered_map<std::string, uint8_t> m_localStreaming;   // last known state per level (ours + applied)
    bool m_localStreamingBaselined = false;
    // v0.11.0 (two-PC crashes 20:32/20:48): when our own game loaded or showed a level, and why a host
    // unload/hide was held back (logged once per level and reason).
    std::unordered_map<std::string, double> m_ownStreamLoadMs;
    // v0.18.21b (WORKLIST_2026-10-27 S5): the levels our character stood on (its floor's level) in the last 15 s; the host's
    // streaming never hides or unloads them. A spawned squadmate's Outer is the persistent level, so the old "in it" test
    // never held for the squadmate a client plays.
    std::unordered_map<UObject*, double> m_standLevels;
    int m_standKeepLogs = 0;            // v0.18.73 (O1)
    double m_standCheckMs = 0;
    void StandLevelTick(double now);
    // v0.18.79 (the user's special-section rule, 6 Nov ~16:15; no Runt save reaches a gun or an Atlas): every machine logs its
    // own vehicles (mounted guns, Atlases): who drives each, and while driven its aim and spot every 5 s, so a people session's
    // logs show what each screen saw before mirroring is built
    void VehicleWatchTick(double now);
    struct WatchedVehicle { UObject* v = nullptr; UObject* driver = nullptr; double nextSpotMs = 0; bool promptOff = false; double nextOffMs = 0; };
    void HostsGunTick(WatchedVehicle& w, double now);   // v0.21.265 (E643-1)
    std::vector<WatchedVehicle> m_vehicles;
    uint64_t m_vehicleEpoch = 0;
    double m_vehicleScanMs = 0, m_vehicleTickMs = 0;
    int m_vehicleLogs = 0;
    // v0.18.22b (WORKLIST_2026-10-27 S2, the Eva chase crash at MassEffect3.exe+0x8bddd1: the engine's level AddToWorld (its
    // strings "routing BeginPlay on actors", "fixing up cross-level paths") was called from the per-frame streaming update for
    // a streaming level that isn't visible and whose LoadedLevel was null): a client looks for streaming levels asked to be
    // visible with no level loaded and no load coming, logs them, and takes the visibility back.
    void StreamingSanityTick(double now);
    double m_sanityMs = 0;
    std::unordered_map<UObject*, double> m_noLevelSince;
    int m_sanityLogs = 0;
    std::unordered_map<std::string, std::string> m_streamHoldWhy;
    std::unordered_set<std::string> m_streamUnknownLogged;   // v0.18.26: host levels not in this world, logged once
    int m_localStreamLogsThisWorld = 0;
    double m_lastLocalStreamScanMs = 0;
    std::vector<uint8_t> m_pendingStreaming;   // applied once our map matches the host's
    // v0.17.0 (P1.1, two-PC crash 22:09:25 after a streaming flip-flop): host changes wait while any level here is
    // mid-load, and a level our own game changed in the last kOwnChangeHoldMs belongs to our game for that long.
    std::unordered_map<std::string, double> m_localChangeMs;   // when our game (not the host) last changed a level
    std::unordered_map<std::string, std::string> m_deferWhy;  // logged once per level and reason
    double m_deferSinceMs = 0;                                 // first deferral of the current host packet
    double m_pendingRetryMs = 0;
    static constexpr double kOwnChangeHoldMs = 3000.0;
    static constexpr double kMaxWholeDeferMs = 15000.0;
};

} // namespace ME3Coop
