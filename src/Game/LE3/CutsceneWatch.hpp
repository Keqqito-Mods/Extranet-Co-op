#pragma once
#include "Game/Common/SlotWatch.hpp"
// CutsceneWatch (v0.15.0, first 3-player session problem 3: "cutscenes missing items and effects for clients").
// The logs couldn't say why: clients don't log matinees. This logs, on the host and on clients, the same lines
// so the two logs can be compared:
//   * every matinee (SeqAct_Interp) that starts: its path, length of groups, and each group's actor, flagging
//     groups with no actor ("MISSING": the prop/character the scene animates isn't there) and empty variable links;
//   * during a cutscene or conversation (the host's, on clients), each Kismet action that spawns, attaches,
//     shows/hides or toggles actors (SeqAct_ActorFactory*, SeqAct_AttachToActor, SeqAct_ToggleHidden, SeqAct_Toggle,
//     SeqAct_Destroy, streaming changes), with the actors it targets.
// Logging only; nothing is changed. Runs in missions during a session, or with the probe `matineewatch on`.
// At most 300 lines per map. Game thread only.

#include <cstdint>
#include <string>
#include <unordered_map>
#include <unordered_set>
#include <vector>

#include "EngineBridge.hpp"

namespace ME3Coop {

class CutsceneWatch {
public:
    static CutsceneWatch& Get();
    void Tick();                               // game thread
    void SetForced(bool on);                   // probe `matineewatch on|off` (without a session)
    // v0.21.106 (me3-qa 003298): the host's mission-failed screen is up (host: ours; client: the host's word came)
    bool MissionFailedShown() const { return m_mfHostFailed || m_mfClientShown; }
    void ProbeList();                          // probe `matineewatch` alone: log the matinees playing now
    int PlayingCount(std::string* first = nullptr) const;   // v0.17.0: matinees playing now (ops scanned this world)
    int StopAllPlaying(bool direct = false);                  // v0.18.6 (T1.1): each playing matinee's Stop input; how many
                                                              // v0.18.105: direct = the native SeqAct_Interp.Stop() (S1)
    UObject* PlayingHolding(UObject* actor) const;           // v0.18.6 (T3): a playing matinee with a group on this actor
    // v0.21.96 (me3-qa 003200): client: KismetSync ran a host event here (fired, or its last resort); for a second the chain
    // wait counts it as a start here (StartedOpLeadingTo), so a host op start its chain leads to waits for that chain
    void NoteStartedHere(UObject* op, double now) { if (op) m_ourStartMs[op] = now; }
    // v0.21.172 (E3984-1, me3-qa 003984: Grunt's container fall 4.7 s late here): KismetSync found that a host event it fired here ran
    // none of its next ops. An output link has no delay of its own in ME3, so nothing of that firing can come any more: the host's
    // starts that wait for its chain stop waiting, unless another start of ours or a waiting event leads to them.
    void ChainWontRun(UObject* evt, double now);
    bool HostTalkStartWaits() const;                 // v0.21.247 (E172-1): client: the host's start of a conversation hasn't run here yet
    // v0.21.102 (me3-qa 003245): an op we started here in the last withinMs (a host op start applied) that root's chain leads to
    UObject* StartedHereFrom(UObject* root, double now, double withinMs);
    // v0.21.241 (E4562-1): the host's start of an op that `root` leads to, waiting or applied here at least minAgeMs ago; `seen` = ops looked at before
    UObject* HostStartBeyond(UObject* root, double now, double minAgeMs, std::vector<UObject*>& seen);
    // v0.21.201 (E4292-1): what the host's run of root's chain also started on its way to `ran`: the other targets of the output links on
    // that way (op, input), without those that ran or were started here already
    std::vector<std::pair<UObject*, int32_t>> RestOfChain(UObject* root, UObject* ran, double now);
    bool HostSceneBehind(UObject* root);   // v0.21.201: a cutscene start of the host's that root's chain leads to still waits here
    // v0.21.103 (me3-qa 003258/003263, Tuchanka wormsign radio): a host conversation op we started here in the last withinMs
    // that root's chain leads to (root itself not counted)
    UObject* HostTalkStartedFrom(UObject* root, double now, double withinMs);
    std::string SceneLoadLine() const;                       // v0.18.15 (L6.2): client HUD: a host scene waits for its level here
    void HostSendFlashlight(UObject* op, bool on);           // v0.18.15 (L9): host: the level's flashlight op ran
    void ProbeLateScene(const std::string& arg);             // v0.21.277 (E689-1): client: latescene <ms>|off
    void ProbeLateStart(const std::string& arg);             // v0.21.286 (E466-1): client: latestart <part of a SeqAct_Interp's path> [ms]|off
    void SendOpCatchUp(uint8_t slot);                        // v0.18.15 (L11): host: a client's world loaded; current op states
    // v0.18.6 (WORKLIST_2026-10-21 D-a): host: the time until the playing (not looping, not paused) matinees that use this
    // pawn are done with it, in ms ((InterpLength - Position) / PlayRate, or its group's last move key if earlier for a
    // non-cinematic one); -1 = none uses it. `which` names the longest.
    double LendRemainingMs(APawn* pawn, std::string* which) const;
    // client: every playing matinee lets go of this pawn (its group's actor None, the anim control ended); how many
    int ReleasePawn(APawn* pawn, std::string* names);
    static float GroupMoveEnd(UObject* group);               // the last key time of a group's movement tracks, -1 none
    // v0.18.6 (T4.4/T4.5): a playing non-cinematic matinee that moves this pawn and a vehicle (an InterpActor within 10 m,
    // or the mover it stands on) lets go of the pawn: it rides the vehicle under its player's control. How many.
    int UnbindRides(APawn* pawn);
    // v0.18.28 (WORKLIST_2026-10-27 A2): looping matinees with no cinematic camera (route loops) let go of a pawn a player
    // controls; how many.
    int ReleaseFromLoops(APawn* pawn, std::string* names);
    // v0.17.0 (protocol 430, P2.3/P2.4): the host starts a cutscene matinee or conversation op; we start the same op if
    // our own Kismet hasn't within kOpStartDelayMs.
    void HandleOpStart(const struct KismetOpStartPacket& p);
    // v0.21.77 (me3-qa 002839, E.3: Citadel II's BioD_Cat003_215Airlock door sends only host events, no op start): a host
    // door-use or Used event in an airlock or decontamination level arms the far-player pull too (client)
    void NoteHostEvent(const char* path);
    // v0.18.73 (QA, W34-9/H7: a client behind the host's talk): probe `oplag <s>` holds the host's next conversation op for s
    // seconds before it is applied (one-shot; a client only)
    std::string SetOpLag(double seconds);
    // v0.18.74 (QA 000797: the talk's host event started it here before the held op): while a lag holds, every host Kismet
    // packet (events, op starts, binds) waits too and is replayed in order; true = held (the caller drops it now)
    bool LagHold(const uint8_t* data, size_t size);
    // v0.18.0 (protocol 431, P2.1): a host matinee group's actor; filled into our empty group variable before the op runs.
    void HandleOpBind(const struct KismetOpBindPacket& p);
    // v0.18.0 (P2.2): SequenceOp.Activated seen by the ProcessEvent detour (host): which input fired. Game thread.
    void OnOpActivated(UObject* op);
    // v0.18.8b (WORKLIST_2026-10-22c S1): an attach op of our own Kismet that kept taking the squadmate we control (the
    // Mars power tutorial: 30 rounds in 12 s before Player 3's crash) is skipped on this client from then on
    bool BlocksAttach(UObject* op) const { return m_blockedAttach.count(op) != 0; }
    // v0.21.159: a SeqAct_SetObject whose Value link reads the target variable for one run
    struct SceneShepard {
        UObject* op = nullptr; UObject* var = nullptr; UObject* playerVar = nullptr; UObject* mine = nullptr; UObject* shep = nullptr;
        int link = 0; uint64_t epoch = 0;
    };
    std::vector<SceneShepard> m_sceneShepards;
    int m_sceneShepardLogs = 0;
    static int DisableInputs(UObject* op);   // v0.18.15 (L1): sets bDisabled on every input link; returns how many
    // v0.21.160 (E3932-1): client: viewTarget is the camera of our copy of a host cutscene that started late here and still plays
    bool LateSceneCamera(UObject* viewTarget);
    bool OwnSceneStillPlays() { return !LateSceneOver(); }   // v0.21.199: our late copy of a host cutscene
    bool AheadSceneHolds(UObject* pawn, double now);   // v0.21.170 (E3978-1): our scene ahead of the host's plays this body
    // v0.21.161 (E3934-1): client, mission: a cutscene of this level (a matinee with a director group, not looping) plays here or
    // ended in the last 1.5 s (the ops after it may still run); "" = of any level
    bool SceneOfLevelRuns(const std::string& level, double now) const;
    void StopLateSceneOf(const std::string& level);   // v0.21.229 (E4499-1)
    bool HostSceneJustPlayed(double now) const { return m_hostMatineeMs > 0 && now - m_hostMatineeMs < 1500.0; }   // v0.21.229 (E4496-2)
    double m_hostMatineeMs = 0;
    // v0.21.162 (E3934-1): client, mission: this level was just unloaded here. True = a cutscene of it played less than 0.7 s ago, so
    // the ops after that cutscene may never run; squadOff = one of its BioSeqAct_SetActive ops ran before (it hides the squad for
    // the scene). v0.21.163: gone = false: the level is put back at once; state = what its matinees say now (for the log)
    bool SceneCutByUnload(const std::string& level, double now, bool gone, bool& squadOff, std::string& state);
    void NoteSetActive(UObject* op);             // client, mission: before a BioSeqAct_SetActive's event
    void GiveSceneShepard(UObject* setObject);   // v0.21.159 (E3910-2)
    void SettleSceneShepard();                   // before the next op's event, and every tick
    static void LinkObjects(UObject* op, const char* desc, std::vector<UObject*>& out, bool& player);   // v0.18.15 (L1)
    void LightCheckTick(double now);                // v0.18.8b (22c M4): the weapon light of the squadmate we play, after the op
    // v0.18.1 (run 000060): SeqAct_Interp.InterpData is set when the matinee first plays; before that the data is the
    // InterpData variable on its "Data" link. Either, or nullptr.
    static UObject* InterpDataOf(UObject* interp);

    // v0.18.2 (P6.4, user decisions 2026-10-19 17:45/17:51: nearby players watch the host's hub scenes; the player whose
    // squadmate is in one always watches). Host: on a hub map (walkaround bodies on) the conversation and cutscene starts
    // go only to those players, and every client gets a HubScene packet (watching or a banner) when the scene starts and
    // ends. Client: a watching client's Shepard goes back to where it stood after the scene; others see the banner.
    void HandleHubScene(const struct HubScenePacket& p);   // client
    std::string HubSceneBanner() const;                    // client: "Host is talking to Traynor" (not watching), else ""
    bool HubSceneNotWatching() const { return m_hubScene.active && !m_hubScene.watching; }   // client: votes stay off
    bool HubWatching() const { return m_hubScene.active && m_hubScene.watching; }            // client: the host's camera too
    uint8_t HubSceneMask() const;                          // bit = slot: players in the hub scene (bodies hidden), 0 if none
    bool HubSceneWatchedHere() const;                      // v0.18.53: host: a hub scene runs; client: we watch the host's
    // Our own game plays a conversation or cutscene now (conversation, cinematic mode, or the camera on something else).
    static bool LocalSceneRunning();
    static constexpr float kHubWatchUnits = 1500.0f;       // ~15 m (P6: "same room")
    static constexpr float kAmbientListenerUnits = 1500.0f; // v0.18.34 (H6): an ambient line's default listener counts this close
    void AddPendingWatcher(uint8_t slot);                  // host: this player watches the next hub scene (its accepted use)
    // v0.18.31 (WORKLIST_2026-10-28 D1): host: our Shepard used `target` (the probe's `use`, or the Use key in a hub)
    void NoteHostUse(UObject* target);

private:
    CutsceneWatch() = default;
    struct Op {
        UObject* op = nullptr;
        int32_t gobjIndex = -1;
        int32_t lastCount = 0;
        bool interp = false;
        bool conv = false;             // v0.17.0: a StartConversation op (not ambient)
        bool attach = false;           // v0.17.0: SeqAct_AttachToActor
        int8_t cinematic = -1;         // v0.17.0: matinee with a director group (-1 not checked yet)
        bool toggle = false;           // v0.18.0: SeqAct_Toggle, SeqAct_ToggleHidden or SeqAct_ActorFactory (and subclasses)
        double seenMs = 0;             // v0.21.228: when the scan first met it (a run before that isn't counted)
        double lastRunMs = 0;          // v0.18.0: when its ActivateCount last rose here
        bool dummyFire = false;        // v0.18.6 (T9): SFXSeqAct_DummyWeaponFire (scripted shots)
        bool flashlight = false;       // v0.18.8b (22c M4): SFXSeqAct_AttachWeaponFlashlight
        uint32_t pathHash = 0;         // v0.21.202: Fnv1a32 of its path when last made (0 = never), only to look host starts up
        double pathHashMs = 0;
    };
    static constexpr double kPathHashMs = 5000.0;       // v0.21.202: a kept hash is made anew after this long, while starts wait
    void FindWaitingStarts(double now);                 // v0.21.202 (E4307-1): the ops of all starts that have none yet, in one pass
    // v0.21.160: our latest copy of a host cutscene that started at least kLateSceneMs after the host's start came
    struct LateScene { UObject* op = nullptr; uint32_t hash = 0; uint64_t epoch = 0; double lagMs = 0, otherSinceMs = 0; bool used = false, talk = false, hold = false, levelGone = false; };
    LateScene m_late;
    double m_hostTalkMs = 0;                 // v0.21.231: when the host's last conversation start came
    void StopLateScene();
    // v0.21.228 (E4492-1): the host's word on how long ago a scene began that ran while we loaded
    struct SceneAge { uint32_t hash = 0; double hostStartMs = 0, arrivedMs = 0; };
    std::vector<SceneAge> m_sceneAges;
    void SceneAgeTick(double now);
    bool LateSceneHolds(UObject* pawn);
    int m_lateHoldLogs = 0;
    static constexpr double kLateHoldMs = 2000.0;      // behind by this much, the host's places are those of other shots
    static constexpr double kSceneAgeMaxMs = 60000.0;
    // v0.21.168 (E3969-1): client: runs of a mission cutscene here and starts of it from the host in this world, by path hash. They
    // outlive the op: a level dropped and put back gives new ops with ActivateCount 0
    struct SceneRuns { int here = 0, host = 0; double lastHereMs = 0; };
    std::unordered_map<uint32_t, SceneRuns> m_sceneRuns;
    static constexpr double kSceneRunsMs = 60000.0;     // older runs here don't speak for the host's start
    // v0.21.169 (E3969-1): client: our copy of a cutscene the host hasn't started in this world yet (we are ahead of it)
    struct AheadScene { UObject* op = nullptr; uint32_t hash = 0; uint64_t epoch = 0; double startMs = 0, holdUntilMs = 0; bool used = false; };
    AheadScene m_ahead;
    int m_aheadLogs = 0;
    static constexpr double kAheadHoldMs = 600.0;       // between two shots (Report polls every 200 ms)
    static constexpr double kAheadMaxMs = 60000.0;
    void NoteAheadScene(Op& o, double now);
    void EndAheadScene(const char* why, double now);
    bool AheadSceneCamera(UObject* vt);
    static bool SceneHasActor(UObject* interp, UObject* actor);
    std::unordered_map<UObject*, double> m_aheadBodyUntilMs;   // v0.21.170: bodies such a scene plays, held a moment longer
    int m_aheadBodyLogs = 0;
    void NoteScenePlaying(Op& o, double now);   // v0.21.161
    std::unordered_map<std::string, double> m_sceneLevelMs;   // v0.21.161: level (lower case) -> when a cutscene of it last played here
    std::unordered_map<std::string, double> m_levelGoneMs;    // v0.21.162: its ops stay "playing" until they are collected
    std::unordered_map<std::string, double> m_setActiveMs;    // v0.21.162: level -> its last BioSeqAct_SetActive
    int m_lateLogs = 0;
    int m_lateTalkLogs = 0;                                   // v0.21.162: conversation lines, counted apart (they used up the 40)
    bool LateLog(bool talk) { return talk ? m_lateTalkLogs++ < 10 : m_lateLogs++ < 40; }
    static constexpr double kLateSceneMs = 400.0;       // Report polls every 200 ms, so a smaller lag isn't measurable
    static constexpr double kLateSceneMaxMs = 10000.0;  // older: the start of an earlier run
    void NoteLateScene(Op& o, double now);
    void EndLateScene(const char* why);
    bool LateSceneOver();                               // v0.21.167
    void ScanSlice();
    bool Alive(const Op& o) const;
    void Report(Op& o, bool inScene);
    std::string DescribeInterp(UObject* interp) const;
    std::string DescribeTargets(UObject* op) const;

    // v0.17.0 (P2.3/P2.4)
    bool IsCinematic(Op& o);
    void HostSendStart(Op& o);   // v0.17.0 path (ActivateCount rose; input unknown)
    void ClientApplyOpStarts(double now);
    double m_opLagMs = 0;                       // v0.18.73: the next conversation op's hold (0 = none armed)
    std::vector<std::vector<uint8_t>> m_laggedOps;   // v0.18.74: every held host Kismet packet, in order
    double m_laggedDueMs = 0;
    bool m_lagReleasing = false;
    // v0.17.0 (P2.5, two-PC 22:52/23:03: our own looping Liara_Right_Route matinee and SeqAct_AttachToActor (player)
    // drove the squadmate we control): local matinees and attaches that take it are stopped/undone (outside a lend).
    void GuardPossessed(Op& o);
    // v0.21.225 (E4477-1): the host's running cutscene, for a player who loaded during it
    void SendRunningScenes(uint8_t slot);
    // v0.21.234 (E4519-1): looping matinees that run on the host's enemies, for a client that has just joined
    struct EnemyLoop { uint32_t hash = 0; std::string path; double arrivedMs = 0; uint64_t epoch = 0; };
    std::vector<EnemyLoop> m_enemyLoops;
    double m_enemyLoopNextMs = 0;
    static APawn* EnemyOf(UObject* interp);
    void SendEnemyLoops(uint8_t slot);
    void EnemyLoopTick(double now);
    void SeekTick(double now);
    // v0.21.275 (F1-19): client: our copies that play a little faster until they are level with the host's
    struct CatchUp { UObject* op = nullptr; uint64_t epoch = 0; std::string path; float lateS = 0, rateWas = 1.0f, rateSet = 0; double startMs = 0, movedMs = 0; float lastPos = 0; double holdUntilMs = 0; };
    double m_lateProbeMs = 0;                       // v0.21.277: latescene
    void LateStartTick(double now);                 // v0.21.286: latestart; all empty unless the probe is called
    void LateStartRelease(const char* why);
    std::string m_lateStartPart;
    UObject* m_lateStartOp = nullptr;
    std::vector<int> m_lateStartLinks;              // its inputs we switched off
    uint64_t m_lateStartEpoch = 0;
    double m_lateStartMs = 0, m_lateStartMaxMs = 0, m_lateStartLookMs = 0;
    std::vector<CatchUp> m_catchUps;
    void CatchUpTick(double now);
    void CatchUpsStop();
    struct Seek { UObject* op = nullptr; uint64_t epoch = 0; std::string path; double startMs = 0; float want = 0; };
    std::vector<Seek> m_seeks;                         // client: our copies started late, to be put at the host's position
    static constexpr float kLateSceneLeftS = 4.0f;     // a scene with less than this left isn't started late
    struct PendingStart { std::string path; uint32_t hash = 0; uint8_t kind = 0; uint8_t input = 0xFF; double arrivedMs = 0; UObject* op = nullptr;
                          uint32_t opPathHash = 0;        // v0.21.244 (E4567-2): op's own path when it was found; another object can take its address
                          int32_t countAtArrival = -1; bool ranJustBefore = false;
                          float latePos = 0;              // v0.21.225: the host's position when it was sent (0 = a start from the beginning)
                          int32_t hostCount = 0;          // v0.18.101: the host's ActivateCount with this start
                          bool ranAsOften = false;        // v0.18.101: our own runs already reach the host's count
                          uint32_t order = 0;             // v0.21.205: its number in WorldOrder
                          double streamAskedMs = 0;      // v0.18.15 (L6): we asked for its level (0 = not yet)
                          bool byPathTried = false;      // v0.18.15 (L9): looked up by its path once
                          double chainWaitUntilMs = 0;   // v0.21.90: an op we just started here leads to it; its chain gets this long
                          UObject* chainFrom = nullptr;   // v0.21.172: that op (null after a matinee's wait); compared only
                          double streamHeldMs = 0;            // v0.21.240: a streaming step of its level last waited here then
        bool matineeWaited = false;     // v0.21.98: a matinee playing here that leads to it was waited for
                          bool talkWaited = false;        // v0.21.105: its conversation runs here; we waited for its own node
                          bool gateTried = false;         // v0.21.262: the dream's own gate was run for it (E233-1)
                          bool chainDead = false; };      // v0.21.199: the event whose chain would run it started nothing here
    // v0.21.98 (me3-qa 003207, CineCrash: Convoy_pt1.SeqAct_Toggle_0 is SeqAct_Interp_1's Completed -> SetWeaponVisibility_0
    // -> Toggle_0; our matinee ended ~1.9 s after the host's start came, so we started Toggle_0 and the matinee's chain ran it
    // again 0.2 s later): a matinee playing here (not looping, not paused) whose output links lead to op, or null
    UObject* PlayingMatineeLeadingTo(UObject* op);
    static constexpr double kMatineeWaitMs = 20000.0;   // the longest a start waits for such a matinee (from its arrival)
    // v0.21.90 (me3-qa 003167, Tuchanka CineCrash): an op we started here in the last second whose output links lead to op
    // (the op it leads from, or null)
    // v0.21.95 (me3-qa 003191): also a host event KismetSync still waits to run here (KismetSync::WaitingHostEvents); *fromEvent
    // says which kind it was
    UObject* StartedOpLeadingTo(UObject* op, double now, bool* fromEvent = nullptr);
    bool ChainReaches(UObject* root, UObject* op, bool throughRefs = false);   // throughRefs (v0.21.242): out of a SequenceReference too
      // v0.21.95: root's output links (through sub-sequences) lead to op
    int m_chainWaitLogs = 0;
    bool RunsInOwnLoop(UObject* op, double now);     // v0.21.183: a matinee our own Kismet runs over and over
    static constexpr double kOwnLoopMs = 30000.0;    // its last turn is at most this old
    int m_ownLoopLogs = 0;
    void AskLevelFor(PendingStart& ps, const char* kind, double now);   // v0.18.15 (L6.2/L6.3)
    // v0.21.69 (the user's two-PC run, 12 Dec: the client's own shuttle-in talk ran on and the Grunt talk never started there):
    // the host's conversation op meets another conversation of ours that the host isn't in: ours ends, the host's starts
    bool EndOurOtherTalkFor(const PendingStart& ps);
    // v0.18.0 (P2.1/P2.2)
    struct Bind { std::string group, actorPath, actorClass; FVector pos; bool applied = false; bool hostShown = false; };   // v0.18.22 (S6): hostShown
    int ShowHostShownGroups(UObject* interp, const std::vector<Bind>& binds, std::string& names);
    // v0.18.24 (overnight O1: the Liara intro's guards stayed hidden; the host's binds went out at the matinee's activation,
    // before its first frame showed them): the host sends a playing matinee's binds again 1 s and 3 s in; a client re-checks
    // a host matinee it started for 8 s
    struct Rebind { UObject* op; double atMs; int left; };
    std::vector<Rebind> m_rebinds;
    struct ShowWatch { UObject* op; uint32_t hash; double untilMs; };
    std::vector<ShowWatch> m_showWatch;
    void RebindTick(double now);
    int m_showLogs = 0;
    std::unordered_map<uint32_t, std::vector<Bind>> m_binds;          // client: op path hash -> the host's group actors
    std::vector<std::pair<UObject*, uint8_t>> m_activated;            // host: ops activated since the last poll, and the input
    std::unordered_map<UObject*, double> m_lastSentMs;                // host: when an op start was last sent
    std::unordered_map<UObject*, uint8_t> m_lastSentInput;            // v0.18.25 (e16): and on which input
    bool m_sawActivated = false;
    bool m_sawAnyActivated = false;            // v0.18.0 (X5)
    // v0.18.0 (P5.1, a critical mission failure at ~21:16 with no mod line): the host's last Kismet ops, and game over.
    struct Recent { UObject* op = nullptr; double ms = 0; };
    Recent m_recent[64];
    int m_recentHead = 0;
    int m_failLogs = 0;
    int m_lastMode = -1;
    int m_screenLogs = 0;   // v0.18.21 (S2)
    double m_mode9SinceMs = 0;
    int m_mode9Was = -1;
    bool m_clientGameOverDone = false;
    void GameOverWatch(double now);
    // v0.21.82 (me3-qa 003009; ME2's HostMissionFailed, protocol 519, back-ported, ME3 protocol 461): the host tells its clients
    // when its game-over screen is up and when its world changes after it; a client shows a notice (its own game never fails)
    bool m_mfRegistered = false;
    bool m_mfHostFailed = false;               // host: our game-over screen came up (until our world changes)
    uint64_t m_mfHostEpoch = 0;
    uint16_t m_mfSerial = 0;
    double m_mfResendMs = 0;
    bool m_mfClientShown = false;              // client: the host's word came
    uint64_t m_mfClientEpoch = 0;
    uint16_t m_mfClientSerial = 0;
    void MissionFailTick();
    // v0.21.83 (15 Dec people session, Sur'Kesh: both clients stayed in GameMode_Movie, unable to move, for 8 minutes after the
    // arrival movie's level left with the host's streaming): a client whose movie mode has no movie behind it turns it off
    double m_mmNextMs = 0;
    double m_mmOrphanSinceMs = 0;
    double m_mmSceneMs = 0, m_mmWaitMs = 5000.0;   // v0.21.253: last seen under a scene; how long the leftover must last
    uint64_t m_mmEpoch = 0;
    int m_mmFixes = 0;
    void MovieModeTick(double now);
    void MissionFailSend(bool failed);
    Op* FindOp(UObject* op);
    bool MovesWorldActors(UObject* interp) const;
    void HostSendBindings(UObject* interp);
    void HostSendOp(UObject* op, uint8_t kind, uint8_t input, double now, bool countUnknown = false);
    // v0.21.12 (17 Nov A1; ME3 QA 001498: the Grunt talk ran from biod_krogru_100landing...SFXSeqAct_StartConversation_6 (count 1)
    // but a 200 s functrace saw no Activated on it, so neither the hook nor the count poll sent it, and no client ran the talk):
    // host, in a mission: a full conversation that has run 1 s here with no sent op of ours starting it gets its op found by
    // the conversation and sent on input 0, with the count "unknown" (0) so a client that preloaded the op still starts it
    void HostConvFallbackTick(double now);
    UObject* m_fbConv = nullptr;
    double m_fbSinceMs = 0;
    bool m_fbDone = false;
    int m_fbLogs = 0;
    int ApplyBindings(UObject* op, std::vector<Bind>& binds);
    UObject* ResolveActor(const Bind& b) const;
    static int InputByName(UObject* op, const char* name);
    // v0.18.2 (P6.4): hub scenes.
    static bool InHub();                       // a hub map with walkaround bodies on (not a mission)
    // v0.18.30 (WORKLIST_2026-10-27c C2, 000426: the host's own talk with Traynor ran natively, with no Kismet conversation op,
    // so only its non-cinematic Node_Data_Sequence matinees ran and none was sent): host, in a hub, while our own game is in a
    // conversation: its matinees start a hub scene like a cutscene's
    // v0.18.31 (WORKLIST_2026-10-28 D1, 000435: the host's own Traynor talk, nor_comm_a_D, is an ambient conversation, so
    // the v0.18.30 check never saw it): also a line matinee of a conversation (its Node_Data_Sequence) that the host's own
    // use started (a use 5 s before) or that our Shepard speaks or listens in; later lines of the scene's own conversation
    // follow it. Each decision is logged with its inputs.
    bool HubTalkMatinee(UObject* op);
    // v0.21.78: spoke = our Shepard speaks (or spoke last) in it; heardAmbient = only as an ambient line's default listener nearby
    struct TalkInfo { std::string text, owner; bool matched = false, ours = false, spoke = false, heardAmbient = false; float ownerUnits = -1.0f; };
    TalkInfo AmbientTalkInputs(UObject* op, const std::string& root);   // the conversations that run this line; are we in it
    // v0.21.105 (me3-qa 003285): a conversation that runs this line (its Node_Data_Sequence, or its package) runs here, not ended
    bool TalkRunsLine(UObject* op, const std::string& root);
    static constexpr double kTalkLineWaitMs = 8000.0;   // the longest a host's line start waits for our own conversation's node
    void HostUseKeyTick(double now);                          // host in a hub: the Use key's press (the game's own use)
    uint8_t HubRecipients(UObject* op);        // host: the client slots that get this op (starts the scene if needed)
    bool SendOpPacket(const struct KismetOpStartPacket& p, UObject* op);   // missions: everyone; hubs: the scene's watchers (false: nobody)
    void HostHubSceneTick(double now);
    void ClientHubTick(double now);
    // v0.21.55 (me3-qa 002157/002164: the watching client's Liara faced away, 162 deg off the host's, where the host's conversation
    // turns her to Shepard): client: while we watch the host's hub scene and run no conversation ourselves, the speaker's stunt
    // actor faces the host's Shepard copy; its own yaw goes back after the scene
    void FaceSpeakerTick(double now);
    UObject* m_faceActor = nullptr;
    uint64_t m_faceEpoch = 0;
    int32_t m_faceSavedYaw = 0;
    bool m_faceTurned = false;
    double m_faceLookupMs = 0;
    std::string m_faceSpeaker;
    // v0.21.2 (the user's decision, DECISIONS 2683d765; WORKLIST_2026-11-10 S1/L3: "Host activates airlock while coop players are
    // too far away and they are locked inside"): the host's airlock or decontamination use pulls every far-away player through
    void ClientPullTick(double now);
    double m_pullArmMs = 0;                 // client: the host's last airlock/decontamination op start (0 = none)
    std::string m_pullPath;
    void ArmPull(const std::string& path, double now, bool fromEvent);   // v0.21.77
    double m_pullDoneMs = 0;
    double m_pullSceneMs = 0;               // v0.21.3: the last tick a scene ran here while armed (the arm waits through scenes)
    static constexpr float kPullUnits = 1000.0f;   // v0.21.2: farther from the host than this after its airlock: pulled through
    struct HostHub { bool active = false; uint8_t watchers = 0, mask = 0; std::string speaker; double startMs = 0, quietSinceMs = 0;
                     std::string talkRoot; std::vector<UObject*> talkOps;   // v0.18.31 (D1): the talk's conversation and its line matinees
                     uint8_t involved = 0; bool ambient = false; };  // v0.18.34 (H6): an ambient talk hides only the bodies whose squadmate is in it
    double m_hostUseMs = 0;                    // v0.18.31 (D1): the host's last use and what it used
    std::string m_hostUseWhat;
    bool m_hostUseWasDown = false;
    std::unordered_map<UObject*, std::pair<int32_t, bool>> m_talkDecided;   // op -> (activate count, decision): one check per run
    int m_talkLogs = 0;
    HostHub m_hostHub;
    uint8_t m_pendingWatchers = 0;
    double m_pendingWatchersMs = 0;
    struct ClientHub { bool active = false, watching = false; uint8_t mask = 0; std::string speaker; };
    ClientHub m_hubScene;
    bool m_savedValid = false, m_restorePending = false;
    // v0.21.229 (E4494-1): our world settled while the host was in a scene, and that scene still runs
    uint64_t m_loadSceneEpoch = 0;
    bool m_loadedIntoScene = false, m_savedIntoScene = false;
    double m_hostSceneSeenMs = 0;
    FVector m_savedLoc;
    uint64_t m_savedEpoch = 0;                 // v0.18.15 (L7): the world the spot was saved in
    static constexpr float kBackMaxFromHostUnits = 3000.0f;   // v0.18.15 (L7): farther from the host: next to the host instead
    FRotator m_savedRot;
    double m_restoreDeadlineMs = 0;
    double m_hubFightDropped = 0;       // v0.21.178 (E4117-1), as in KismetSync
    std::vector<PendingStart> m_starts;
    // v0.18.4 (WORKLIST_2026-10-20d S3.3): client: when the host's start of an op arrived (path hash) and when we
    // started one ourselves; a cinematic that plays a second time here gets checked against them after 3 s.
    std::unordered_map<uint32_t, double> m_hostStartMs;
    std::unordered_map<UObject*, double> m_ourStartMs;
    std::unordered_map<UObject*, double> m_hostTalkStartMs;   // v0.21.103: host conversation ops started here (ForceActivateInput)
    std::unordered_map<UObject*, int32_t> m_putBacks;   // v0.18.101: our put-backs per op (ActivateCounts that are no run of the game's)
    int m_asOftenLogs = 0;
    struct ReplayCheck { UObject* op = nullptr; uint32_t hash = 0; double atMs = 0; int count = 0; };
    std::vector<ReplayCheck> m_replayChecks;
    void ReplayTick(double now);
    // v0.18.4 (S3.4): host: a toggle the host's Kismet runs in a fast loop (the decontamination sweep) is not sent op by
    // op (it arrived 1.6 s late and ran out of step); its final state goes once the loop has been quiet for 3 s.
    struct Loop { std::vector<double> times; bool looping = false; uint8_t lastInput = 0; double lastMs = 0; };
    std::unordered_map<UObject*, Loop> m_loops;
    // v0.18.6 (WORKLIST_2026-10-21 T8.3, the decontamination room kept running for a client after the host's sweep
    // stopped): client: the host's last input of each world op it sent (by path hash); our own Kismet's runs of such an
    // op are put back to the host's state.
    struct HostOpState { uint8_t input = 0; double ms = 0; int32_t hostCount = 0; };   // v0.21.100: hostCount, the host's ActivateCount with it
    int m_sameRunLogs = 0;                     // v0.21.100
    std::unordered_map<uint32_t, HostOpState> m_hostOpInput;
    struct RideCheck { APawn* pawn = nullptr; UObject* car = nullptr; FVector carAt, pawnAt; double atMs = 0; bool retried = false; };
    std::vector<RideCheck> m_rideChecks;                     // v0.18.15 (L10)
    void RideCheckTick(double now);
    struct OpState { uint8_t kind = 0, input = 0; double ms = 0; };
    std::unordered_map<UObject*, OpState> m_opStates;        // v0.18.15 (L9, L11): host: last input sent for state ops
    UObject* m_lastConvOp = nullptr;                         // v0.18.38 (000516): host: the last conversation op sent
    uint8_t m_lastConvInput = 0;
    double m_lastConvMs = 0;
    int m_revertLogs = 0;
    void RevertOwnToggle(Op& o, double now);
    // v0.21.91 (me3-qa 003167/003173): a put-back runs the op with its output links off, so it doesn't run the chain after it again
    struct PutBackMute { UObject* op = nullptr; std::vector<int> links; int32_t count = 0; uint32_t epoch = 0; double untilMs = 0; };
    std::vector<PutBackMute> m_putBackMutes;
    int m_muteLogs = 0;
    void PutBackMuteTick(double now);
    bool LoopGate(UObject* op, uint8_t input, double now);   // false: part of a loop, don't send
    void LoopTick(double now);
    static constexpr double kOpStartDelayMs = 1500.0;
    static constexpr double kChainWaitMs = 3000.0;     // v0.21.90 (003167)
    static constexpr double kFoundTalkWaitMs = 500.0;  // v0.21.199 (004277)
    static constexpr double kConvStartDelayMs = 250.0;   // v0.18.6 (T8.1; T9 scripted shots too)
    static constexpr double kOpStartTtlMs = 12000.0;
    static constexpr double kStreamStartTtlMs = 25000.0;   // v0.18.15 (L6): a start whose level we asked for waits this long
    int m_sceneLevelLogs = 0;
    int m_guardLogs = 0;
    std::unordered_map<UObject*, std::vector<double>> m_attachFights;   // S1: when our guard detached, per attach op
    std::unordered_set<UObject*> m_blockedAttach;
    double m_lightCheckAtMs = 0;
    int m_lightLogs = 0;
    void ScenePosTick();             // v0.21.197 (S1, log only)
    struct ScenePos { UObject* op = nullptr; int32_t index = -1; int32_t run = 0; std::string path; float pos = 0; };
    std::vector<ScenePos> m_scenePos;
    uint64_t m_scenePosEpoch = 0, m_scenePosSecond = 0;
    int m_scenePosLogs = 0;
    std::vector<Op> m_ops;
    std::unordered_map<UObject*, size_t> m_byPtr;
    uint64_t m_epoch = 0;
    SlotWatch m_slots;               // v0.21.189
    int32_t m_scanCursor = 0;
    double m_nextPollMs = 0;
    int m_logs = 0;
    bool m_forced = false;
    bool m_quietLogged = false;
};

} // namespace ME3Coop
