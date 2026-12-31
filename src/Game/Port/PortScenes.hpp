#pragma once
// v0.19.1 PortScenes (ME1/ME2; WORKLIST_2026-10-20 R1.1, R1.2, R1.5): ME3's CutsceneWatch scene ops on the port interface.
//   Host:   watches the Kismet ops that change the world (SeqAct_Interp, SeqAct_Toggle, SeqAct_ToggleHidden,
//           SeqAct_ActorFactory and their subclasses) and the StartConversation ops. When one runs (the SequenceOp.Activated
//           hook, with the input that fired; else its ActivateCount rising) it goes out as KismetOpStart: a director
//           cutscene and a conversation op as Matinee/Conversation, a toggle or a matinee that moves or shows a world actor
//           as Op. A playing matinee's group actors go out as KismetOpBind.
//   Client: a host op its own Kismet didn't run within 1.5 s is started here on the same input (ForceActivateInput),
//           after filling the matinee's empty group variables with the host's actors (same path, else the nearest of the
//           class). A looping matinee of ours that takes the squadmate we control is stopped, and an attach of it to a
//           non-pawn is undone (director cutscenes and one-shots play: PortBorrow lends for the host's scenes).
// Missions: everything above. Hubs (v0.19.9, WORKLIST_2026-10-26d D1; the user's 19 Oct rule, ME3's v0.18.15 L12.1): each
// game keeps its own world, except a host conversation with a squadmate a player plays: its StartConversation op goes to
// that player only (the squadmate is one of the op's object variables, or the owner, speaker or listener of the
// conversation the op starts), however far it is; that player's game plays the same talk (the host's picks drive its
// wheel, PortTalk) while its squadmate is lent (PortBorrow), and an ME1 body player is put back where it stood after.
// v0.20.5 (ME1 WORKLIST_2026-10-29 item 1, the same rule's other half: "nearby players watch the host's hub conversations"):
// the op also goes to the player whose hub use the host accepted for it (PortKismet) and to every player whose latest
// transform is within kHubNearUnits (15 m) of the host's Shepard; the log names who got it and why, and who didn't. A
// client that controls its squadmate (ME2's hubs) lets it go for the talk (PortSquad) and takes it back after; Shepard is
// the talk's player. Other hub talks stay the host's. Game thread only.

#include "Game/Common/SlotWatch.hpp"
#include <cstdint>
#include <string>
#include <unordered_map>
#include <unordered_set>
#include <vector>

#include "Network/PacketDefs.hpp"
#include "EngineBridge.hpp"

namespace ME3Coop {

class PortScenes {
public:
    static PortScenes& Get();
    void ProbeLateScene(double ms, const std::string& filter);   // ME1 v0.21.345 (cooptest latescene)
#if ME_GAME == 1
    bool LateSceneDrives(double now) const { return m_lateOp != nullptr || now < m_lateDriveMs; }   // v0.21.346: the lent squadmate is driven all the same
#endif
    void ProbeLateTalk(double ms) { m_lateTalkMs = ms; }   // ME1 v0.21.412 (cooptest latetalk): the host's talks start here this much later
    void ProbeHoldLate(double ms) { m_holdLateMs = ms; }   // v0.21.312 (cooptest holdlate): a talk found from now on is held this much later
    // v0.20.29 (ME1 QA's 000636): a conversation op this game has seen play as ambient (kept local) since the world loaded
    bool KnownAmbientOp(UObject* op) const { return m_ambientLogged.count(op) != 0; }
    // v0.20.31 (ME1 WORKLIST_2026-11-03 F4), v0.20.32 (000646: a far talk is decided only after 8 s, the wheel came at 0.14 s):
    // host, in a hub: the newest hub talk (last 5 minutes) is 1 sent to a player, 0 decided for nobody (its 8 s are over), -1 not
    // decided yet, -2 none known
    int HostHubTalkState(double now) const;
    // v0.21.293 (ME1, me1-qa 003570): host: a client told us it is in a new world (its plot table ask after every load); a player whose
    // squadmate the story borrowed sends no transforms, so this counts as "in our world" for a running talk or cutscene
    void NoteClientWorld(uint8_t slot);
    void Initialize();
    void Tick();
    void OnSessionEnded();
    void OnOpActivated(UObject* op);          // from the detour (PortHooks), before the op runs
    void ProbeInfo();
#if ME_GAME == 2
    // v0.21.269 (F4308-1): starts a spawner here as if the host's start of it had come now; false (why) while that can't be or one is under way
    bool CatchUpSpawner(UObject* op, std::string& why);
    void HandleScenePace(const KismetOpSeekPacket& p);   // v0.21.270 (S1): where a cutscene of the host's is
#endif
    std::vector<UObject*> FactoryOps() const;   // live SeqAct_ActorFactory ops of this world (R1.4 spawner ids)
    void SetForced(bool on) { m_forced = on; }
    // v0.19.11: a client watching the host's hub scene; v0.20.5: or about to (we let our squadmate go first)
    bool HubWatching() const { return m_hubWatch.active || m_hubHoldMs > 0; }
#if ME_GAME == 2
    bool DebriefHereLE2() const { return m_debriefHere || !m_debriefPkg.empty(); }   // v0.21.310: the debriefing after the Collector attack is shown here for the host's
#endif
    // One-PC tests: list watched ops matching `filter`; host: run one on `input` (ForceActivateInput: the Activated hook
    // sends it); sim client: inject the host's start of one of ours (as KismetOpStart from the host).
    void ProbeList(const std::string& filter);
    void ProbeFire(const std::string& filter, int input);
    void ProbeChain(const std::string& filter);   // v0.19.128 (O1): an op's sequence chain and the root's nested sequences (ME2)
    void ProbeLoops(const std::string& args);   // v0.19.80: "[release <pawn name>]": playing looping matinees and their actors
    // v0.19.83 (000785): a director cutscene of our own Kismet playing here (our copy of the host's scene runs on our chain)
    bool OurCinematicPlaying(std::string* name);
#if ME_GAME == 1
    // v0.21.381 (G13): the host's lift ride whose use was fired here; when the host's ride let its squad out, for a client that stood by him then
    void NoteLiftRide(UObject* evt, const std::string& path);
    double LiftOutMs() const { return m_lift.withHost ? m_lift.outMs : 0; }
    void LiftDone() { m_lift.outMs = 0; }
    bool OurSceneNearEnd(const std::string& pkg, float withinS, std::string* name);   // v0.21.352 (E4053-1)
    // v0.21.376 (me1-qa 004371): a cutscene of ours was seen playing in the last 0.6 s (its end's events may still be to come); which one plays
    // now; whether that one still does
    bool OurCinematicJustNow() const;
    UObject* OurCinematicOp() { for (auto& o : m_ops) if (PlaysCinematic(o)) return o.op; return nullptr; }
    bool StillPlays(UObject* op) { Op* o = op ? FindOp(op) : nullptr; return o && PlaysCinematic(*o); }
#endif
    // v0.21.214 (ME2 client, me2-qa 003896): a cutscene of ours plays in the sequence whose scene or film ran here by itself before the
    // host's: the host's camera belongs to another moment of it. position: the matinee's own time
    bool OurSceneLeads(std::string* name, float* position);
#if ME_GAME == 2
    // v0.21.273 (F4378-1, client): a cutscene of ours that plays now was at some moment not level with the host's copy of it
    bool OurSceneApart(std::string* name = nullptr, float* position = nullptr);
#endif
    bool OurCinematicAt(std::string* name, float* position);   // any director cutscene playing here, with its time (log)
    // v0.19.137 (ME2): a matinee of ours still playing here whose output leads to `op`'s input (the host's op waits for it)
    bool OurPlayingMatineeFeeds(UObject* op, uint8_t input, std::string& name);
    void ProbeInjectStart(const std::string& filter, int input);

private:
    PortScenes() = default;
    struct Op {
        UObject* op = nullptr;
        int32_t gobjIndex = -1;
        int32_t lastCount = 0;
        int32_t sendBase = 0;          // v0.21.153 (host, ME2 respawn factories): ActivateCount when found; runs since it minus runsSent = unsent
        int32_t runsSent = 0;
        bool interp = false, conv = false, attach = false, toggle = false;
        bool factory = false;          // SeqAct_ActorFactory (and subclasses)
        bool movie = false;            // v0.19.84: BioSeqAct_MovieBink (ME2's arrival cutscenes alternate Bink movies and matinees)
        bool modify = false;           // v0.21.294: ME2, a BioSeqAct_ModifyPropertyPawn of one of the Collector attack's cutscenes
        bool prefab = false;           // in a prefab sequence: weapon/grenade VFX, crates (run 000107: sent several times a second)
        int8_t cinematic = -1;
        double lastRunMs = 0;
        bool held = false;             // v0.21.99 (ME2, F2697): a spawner whose input links we disabled on a client (heldMask: which)
        uint32_t heldMask = 0;
        bool holdLogged = false;
        bool activeLogged = false;   // v0.21.279 (ME1 ConvHoldTick)
        int playClears = 0;          // v0.21.280 (ME1 ConvHoldTick)
        double seenMs = 0;             // v0.21.231 (ME2): when our scan first saw it, and a spawner's runs before that not yet taken for a host's
        int32_t unseenRuns = 0;
        bool followHost = false;       // v0.21.264 (ME2, F4273-1): we had to start the host's run of it: held from then on (SpawnHoldTick)
        double firstHeldMs = 0;        // v0.21.267 (ME2): since when; a run before it was our own chain's
        bool everHeld = false;         // v0.21.156 (ME2): held on this client at some point: its runs here are the host's we started
        double hostStartMs = 0;        // v0.21.158 (ME2): when we last started a host run of this factory here
        int32_t leadTaken = 0;         // v0.21.217 (ME2): a toggle's ActivateCount already taken as a host run, while our scene leads
        double holdSeenMs = 0;       // v0.21.312 (cooptest holdlate): when ConvHoldTick first saw this talk
        double releaseUntilMs = 0;     // v0.21.99: the host's run is being started here: not held until then
        int32_t releaseCount = -1;     // v0.21.146: its ActivateCount when released; held again as soon as one run went by
    };
    struct PendingStart { std::string path; uint32_t hash = 0; uint8_t kind = 0; uint8_t input = 0xFF; double arrivedMs = 0;
                          UObject* op = nullptr; int32_t countAtArrival = -1; bool ranJustBefore = false;
                          bool waitLogged = false; bool feederLogged = false;   // waitLogged: v0.19.91 (a host movie waiting for our chain)
                          bool lendWaitLogged = false;   // ME1 v0.21.205
                          bool spawnWaitLogged = false;  // ME2 v0.21.195
                          double roomAskMs = 0; bool roomWaited = false;   // E330-1
                          double levelAskMs = 0;         // ME1 v0.21.289: when we last asked its level shown
                          double otherTalkMs = 0;        // ME1 v0.21.395: when another talk last ran here while this one waited
                          double filmMs = 0; };          // ME1 v0.21.405: when a film of ours last played while the opening's talk waited
    struct Watched { UObject* op = nullptr; uint32_t hash = 0; std::string path; double arrivedMs = 0, startMs = 0; bool placed = false, ended = false, held = false; };   // v0.21.298 (ME2)
    std::vector<Watched> m_watched;
    void WatchedTick(double now);
    struct Bind { std::string group, actorPath, actorClass; FVector pos; bool applied = false; bool hostShown = false; uint8_t squadId = 0; double atMs = 0; };   // atMs: v0.21.351, when it came; hostShown: v0.19.82; squadId: ME1 v0.21.294

    bool Alive(const Op& o) const;
    void ScanSlice();
    Op* FindOp(UObject* op);
    static UObject* InterpDataOf(UObject* interp);
    bool IsCinematic(Op& o);
#if ME_GAME == 2
    // v0.21.270 (S1): the cutscenes playing here now, and (client) where the host's are
    struct Pace { UObject* op = nullptr; uint32_t hash = 0; std::string path; float rateWas = 1.0f, rateSet = 0; bool left = false, seen = false; double atMs = 0; bool apart = false; };
    struct HostPace { float pos = 0, rate = 1; double atMs = 0; };
    std::vector<Pace> m_paces;
    std::unordered_map<uint32_t, HostPace> m_hostPace;
    uint64_t m_paceEpoch = 0;
    double m_paceSendMs = 0;
    void ScenePaceTick(double now);
    void ScenePaceStop();
    void AdoptBriefingLE2(double now);     // v0.21.307 (E203-1): host: a briefing's talk that ran before its level's ops were listed
    void DebriefTickLE2(double now);       // v0.21.307 (E203-1): client: the debriefing's level goes again after its talk
    int32_t m_briefRes = 0;
    double m_briefTriedMs = 0, m_debriefSeenMs = 0;
    uint64_t m_debriefEpoch = 0;
    std::vector<std::string> m_debriefMates;   // v0.21.308: levels of squadmates shown here for the debriefing
    bool DebriefWaitsLE2(void* op, double age, double now);
    void DebriefStartedLE2(void* op, double now);   // v0.21.309
    void DebriefRetryLE2(double now);
    // v0.21.338 (E357-1): client on another deck: the levels of a talk the host sent us, as the host shows them, and our own deck kept meanwhile
    bool FarTalkWaitsLE2(PendingStart& ps, double now);
    void FarTalkTickLE2(double now);
    std::vector<std::string> m_farRoom, m_farOwn;   // shown here for the talk; shown here before it
    FVector m_farSpot{};
    double m_farSeenMs = 0, m_farKeepMs = 0;
    uint64_t m_farEpoch = 0;
    std::string m_debriefPkg;
    bool m_debriefHere = false;   // v0.21.311: the host's debriefing came for us, whoever shows its level
#endif
    void ScenePosTick(double now);   // S1, log only
    bool PlaysCinematic(Op& o);      // v0.21.376
    void PlayedTick(double now);
    std::vector<std::pair<UObject*, double>> m_played;   // v0.21.376: our cutscenes and when each was last seen playing
    struct ScenePos { UObject* op = nullptr; std::string path; float pos = 0; };
    std::vector<ScenePos> m_scenePos;
    uint64_t m_scenePosEpoch = 0;
    double m_scenePosMs = 0;
    int m_scenePosLogs = 0;
    bool MovesWorldActors(UObject* interp) const;
    static int InputByName(UObject* op, const char* name);
    void Report(Op& o);
    void SpawnHoldTick(bool on, double now);   // v0.21.99 (ME2, F2697): a client's spawners follow the host's runs
    void ReleaseHold(Op& o);
    void ConvHoldTick(bool on, double now);    // v0.21.277 (ME1, me1-qa 003366): a client's story talks wait for the host's while it is in the Mako
    void HostSendOp(UObject* op, uint8_t kind, uint8_t input, double now, bool force = false);   // force: v0.21.153 (a spawner's unsent run)
    // v0.19.9 (D1) hubs. Host: conversation ops started here, waiting up to 8 s to see whose squadmate they use.
    // v0.20.5: askedBy = the player whose accepted hub use started it (0 none)
    struct HubTalk { UObject* op = nullptr; uint8_t input = 0xFF; double atMs = 0; uint8_t sentMask = 0; uint8_t askedBy = 0; };
#if ME_GAME == 1
    void AdoptRunningTalk(double now);   // v0.21.294 (me1-qa 003580): our talk began before any player joined
    int32_t m_adoptTriedRes = 0;
    double m_adoptTriedMs = 0;
#endif
    std::vector<HubTalk> m_hubTalks;
    double m_lastHubTalkMs = 0; uint8_t m_lastHubTalkSent = 0;   // v0.20.31: the newest host hub talk and who got it
    void HostHubTalkTick(double now);
    uint8_t HubTalkSlots(UObject* op, std::string* why) const;                    // why: per slot (kMaxPlayers)
    uint8_t HubNearSlots(const HubTalk& t, std::string* why, std::string* notWhy) const;   // v0.20.5
    void HostSendHubOp(UObject* op, uint8_t input, uint8_t slot);
    // v0.21.289 (ME1, DECISIONS bc8cb9c4: a player joins a running scene partway): host: the conversation op whose talk runs now, and
    // which players have it; a player that comes (back) into our world while it runs (a join, a reload) is sent it and the picks so far
    struct LiveTalk { UObject* op = nullptr; uint8_t input = 0xFF; uint8_t forMask = 0, gotMask = 0; double atMs = 0;
                      double absentMs[kMaxPlayers] = {}, presentMs[kMaxPlayers] = {};
                      // v0.21.291 (me1-qa 003561): a hub talk is for whoever its rules pick when they arrive too (its squadmate is in
                      // it, it asked, or it is near); checked once a second per player not yet in forMask
                      bool hub = false; uint8_t askedBy = 0; double evalMs[kMaxPlayers] = {}; };
    LiveTalk m_liveTalk;
public:
    // v0.21.278, for the vote: is the talk running here now for this player? ME1's hub talks go to some players only; true when not known
    bool LiveTalkIsFor(uint8_t slot) const { return ME_GAME != 1 || !m_liveTalk.op || !m_liveTalk.hub || (m_liveTalk.forMask & (1u << slot)) != 0; }
private:
    void NoteLiveTalk(UObject* op, uint8_t input, uint8_t forMask, uint8_t gotMask, double now);
    void HostLiveTalkTick(double now);
#if ME_GAME == 1
    // v0.21.290 (ME1, DECISIONS bc8cb9c4, the cutscene half): host: the cinematic matinee playing now and who has it; a player that
    // comes (back) into our world while it plays is sent its start, its bindings and where it is (KismetOpSeek). Client: the host's
    // positions by matinee, and our late starts' ForceStartPosition, put back once the matinee plays
    struct LiveScene { UObject* op = nullptr; double atMs = 0; uint8_t gotMask = 0; double absentMs[kMaxPlayers] = {}, presentMs[kMaxPlayers] = {}; };
    LiveScene m_liveScene;
    struct LiftRide { UObject* seq = nullptr; std::string prefix; uint64_t epoch = 0; double atMs = 0, outMs = 0; bool withHost = false;
                      std::vector<std::pair<UObject*, int32_t>> runs; };   // its matinees and their run counts as the ride began
    LiftRide m_lift;
    double m_chunkSinceMs = 0, m_chunkScanMs = 0;   // v0.21.381 (G10)
    std::unordered_map<UObject*, int32_t> m_chunkCounts;
    void ChunkWaitTick(double now);
    bool LiftKeeps(PendingStart& ps, double now, bool& drop);
    double m_inWorldMs[kMaxPlayers] = {};       // v0.21.381: host: since when a player is in our world without a break, talk or not
    void LiveTalkPresence(double now);
    double m_clientWorldMs[kMaxPlayers] = {};   // v0.21.293
    bool InOurWorld(uint8_t slot, double now, double& sinceMs);   // v0.21.293: transforms, or a new-world note not yet answered
    struct Seek { float pos = 0, rate = 1; double atMs = 0; };
    std::unordered_map<uint32_t, Seek> m_seeks;
    struct SeekWatch { UObject* op = nullptr; float want = 0; double startMs = 0; uint32_t forceFlagWas = 0; float forceWas = 0;
                       bool restored = false, checked = false; std::string path; };
    std::vector<SeekWatch> m_seekWatch;
    // v0.21.357 (E4083-1): a host cutscene started here 0.8-4 s late plays faster until it is level with the host's
    struct CatchUp { UObject* op = nullptr; std::string path; float lateS = 0, rateWas = 1.0f, rateSet = 0; double startMs = 0, lastMs = 0; };
    std::vector<CatchUp> m_catchUps;
    void CatchUpTick(double now);
    void CatchUpsStop();
    void HostLiveSceneTick(double now);
    void SeekWatchTick(double now);
    // v0.21.326 (E3838-1): a player that comes into a world the host has been in for a while (a join, a reload) is told which cutscenes
    // are over there (KismetOpSeek at kSeekOver); when its own chain starts one of them and the host doesn't, it runs through fast
    static constexpr float kSeekOver = 3600.0f;
    double m_worldSinceMs = 0;
    double m_overAskedMs[kMaxPlayers] = {};
    std::unordered_set<uint32_t> m_overSent[kMaxPlayers];
    std::unordered_set<uint32_t> m_overAtHost;
    struct FastScene { UObject* op = nullptr; double seenMs = 0; float rateWas = 1.0f; bool fast = false; };
    std::vector<FastScene> m_fastScenes;
    void HostScenesOverTick(double now);
    void ClientScenesOverTick(double now);
    // v0.21.329 (E3838-1/E3854-1): the world's SeqAct_Gates; such a player is told once which of ours are shut, too (then hash 0: all told)
    struct GateOp { int32_t gobjIndex = -1; uint32_t hash = 0; };
    std::unordered_map<UObject*, GateOp> m_gates;
    bool m_gatesTold[kMaxPlayers] = {};
    int m_scanPasses = 0;
    double m_gatesMs = 0, m_gateHoldMs = 0;   // client: when hash 0 came; since when a damage event waits for it
    bool m_gatesDone = false;
    std::unordered_set<uint32_t> m_gatesWanted;   // client: the host's shut gates not found here yet (for the log only)
    void ResetGates();
    bool GateAlive(UObject* op, const GateOp& g) const;
public:
    bool HostGatesKnown(double now);   // client: the host's shut gates are shut here too (or 6 s went by)
private:
#endif
    // Client: the host's talk with our squadmate plays here; where our (ME1 body mode) Shepard stood goes back after it.
    struct HubWatch { bool active = false; double startMs = 0, quietSinceMs = 0; APawn* shepard = nullptr; FVector pos; int32_t yaw = 0; uint64_t epoch = 0; };
    HubWatch m_hubWatch;
    double m_hubHoldMs = 0;   // v0.20.5: client: since when we hold our squadmate back for the host's hub talk (0 none)
    double m_possessedSeenMs = -1e12;   // ME1 v0.21.205 (E2442-1): client: when we last played our squadmate, while a talk waited
    UObject* m_leadSequence = nullptr;   // v0.21.214: compared only, never read
    uint64_t m_leadEpoch = 0;
    double m_leadMs = 0;
    double m_oursSceneMs = 0;          // v0.19.93 (ME2 client): when our own chain last had a movie or a cutscene playing
    std::string m_oursSceneName;
    void ClientHubWatchTick(double now);
    void HostSendBindings(UObject* interp);
    bool StartWatched(PendingStart& ps, double now);   // ME2 v0.21.291: a scene or switch of the levels we only watch; true: ask again
    void HostWatchedOp(Op& o, uint8_t input, double now);   // ME2 v0.21.291
    void HostHeldTick(Op& o, double now);                   // ME2 v0.21.304
    std::unordered_map<const void*, double> m_hostHeld;     // ME2 v0.21.304: scenes our level holds (paused) -> when the clients last heard of it
    void HandleOpStart(const KismetOpStartPacket& p);
    void HandleOpBind(const KismetOpBindPacket& p);
    void ClientApplyOpStarts(double now);
    UObject* ResolveActor(const Bind& b, const std::vector<UObject*>& used, float* dist = nullptr) const;
    int ApplyBindings(UObject* op, std::vector<Bind>& binds);
    void GuardPossessed(Op& o);
#if ME_GAME == 1
    struct CastWatch { UObject* op = nullptr; int32_t idx = -1; uint64_t epoch = 0; uint32_t hash = 0; double startMs = 0; APawn* mine = nullptr;
                       bool done = false; bool shepIn = false; int physics = 0; };
    std::vector<CastWatch> m_castWatch;   // v0.21.351 (E4055-1): client: our playing cutscenes, their parts checked against the host's
    int m_castLogs = 0;
    void CastFixTick(double now);
    void CastHoldTick(APawn* shep);   // v0.21.353 (E4057-1): Shepard's copy keeps what a playing scene gave him when an earlier one ends
#endif
#if ME_GAME == 2
    bool ReadsPlayer(UObject* op, const std::string& group);   // v0.21.215: that group's variable is the player's
    bool GivePlayerGroupToShepard(Op& o, APawn* mine);
    void PlayerGroupTick();
    struct PlayerGroup { UObject* op = nullptr; int32_t idx = -1; UObject* inst = nullptr; uint64_t epoch = 0; int fixes = 0; };
    PlayerGroup m_playerGroup;
    void ScenePivotTick();   // v0.21.222
    bool m_copyInScene = false;       // v0.21.216: Shepard's copy got the player's part; until that scene's levels are no longer kept
    uint64_t m_copyInSceneEpoch = 0;
#endif
public:
#if ME_GAME == 2
    bool ShepardCopyInOurScene() const;   // v0.21.216: his stream-trigger events are the scene's, not a player's walk (LevelKeep)
#endif
    bool GuardPlayerOp(UObject* object, const void* parms);   // v0.19.118 (census N2), PortHooks
    void OnSkippedOp(UObject* op);                            // v0.19.118 (census N4), PortHooks
private:
    void PlayerGuardTick();
    bool m_guardNamesResolved = false;
    int m_playerGuardLogs = 0;
    int m_skippedOpLogs = 0;
    int ReleaseFromLoops(APawn* pawn, std::string* names);   // v0.19.80 (ME2): unbind a played pawn from looping matinees
    void LoopHoldTick(double now);
    double m_loopNextMs = 0;
    int m_loopLogs = 0;
    // v0.19.82 (ME2; ME3 v0.18.22 S6, v0.18.24 O1, v0.18.25 e16): the host re-sends a playing matinee's group actors 1 s and
    // 3 s in; a client shows the ones the host shows for 8 s after it starts the host's matinee; starts de-duplicated per input
    struct Rebind { UObject* op = nullptr; double atMs = 0; int left = 0; };
    struct ShowWatch { UObject* op = nullptr; uint32_t hash = 0; double untilMs = 0; };
    void RebindTick(double now);
    int ShowHostShownGroups(UObject* interp, const std::vector<Bind>& binds, std::string& names);
    std::vector<Rebind> m_rebinds;                              // host
    std::vector<ShowWatch> m_showWatch;                         // client
    // v0.19.86 (000793: the host's second movie started here 'OK' but never turned on game mode 8): each host movie we start
    // is checked at 1 s (retried once if it neither ran nor runs) and at 3 s
    struct MovieWatch { UObject* op = nullptr; int32_t countBefore = 0; bool activeBefore = false; double startMs = 0; int stage = 0; std::string path; };
    std::vector<MovieWatch> m_movieWatch;                       // client
    // v0.19.129 (O1, 000970: the arrival level's Main_Sequence left the root's nested list on both copies before the client's
    // late start of the host's movie): a sequence that holds a host op we started but that nothing ticks any more is ticked by us
    struct Driven { UObject* op = nullptr; UObject* seq = nullptr; int32_t countBefore = 0; double startMs = 0, lastMs = 0; uint64_t epoch = 0;
                    bool ran = false; std::string path; };
    std::vector<Driven> m_driven;                               // client (ME2)
    void DriveTick(double now);
    void DriveIfOrphaned(UObject* op, const std::string& path, double now);
    // v0.19.130 (000971-000973: the arrival's part4 cutscene was due here, waiting for our own movie, when the host's streaming took
    // its level BioD_ShpCr2_110Opening out from under us): a level that holds a host scene still due here, or a host scene we started
    // that still plays, is asked back while that lasts (PortSquad::ShowLevel); started ones up to 120 s
    struct KeptScene { UObject* op = nullptr; std::string pkg, path; double untilMs = 0; uint64_t epoch = 0; };
    std::vector<KeptScene> m_keptScenes;                        // client: host scenes we started, still playing
    void SceneLevelKeepTick(double now);
    // v0.19.131 (000975/000976: part4's start reached us after our 110Opening had begun to go, so a keep from the pending start
    // came too late): the level of a cutscene or movie of our own that plays here is kept too (up to 120 s each)
    std::unordered_map<UObject*, double> m_ownScenesSince;      // client: our own playing scene op -> when first seen playing
    std::vector<std::pair<std::string, std::string>> m_ownSceneLevels;   // package, the op's path (rebuilt every 250 ms)
    double m_ownScenesScanMs = 0;
    // v0.19.132 (000980: our movie in 110Opening ended ~1 s before the host's part4 start came, and the level went in that gap): a
    // level kept for a scene stays kept 10 s after its last reason ends
    struct LevelLinger { double untilMs = 0; std::string why; };
    std::unordered_map<std::string, LevelLinger> m_levelLinger;
    std::string m_keptSetLogged;   // v0.19.135: the kept levels and their reasons, logged on change
    // v0.21.131 (me2-qa 003154, Haestrom: BioD_SunTlA_401CDArrival, which our game was taking out, was shown again for a host
    // ToggleHidden still due there, and stayed shown 8 min after the keep ended, host 0,0,0 / client 3,1,0): the levels a keep
    // showed against our game's own streaming; once no reason holds one, it takes the host's streaming state (StateNet's stream.*)
    // where the host has it hidden
    std::unordered_map<std::string, uint64_t> m_sceneReShown;   // package -> world epoch
    void HandSceneLevelsBack(const std::vector<std::string>& kept);
public:
    bool KeepingSceneLevels() const { return !m_levelLinger.empty(); }   // v0.19.133: client, a level kept for a scene
private:
    int m_sceneKeepLogs = 0;
    void MovieWatchTick(double now);
    // v0.19.87 (000796/000799): every live object of this op's class and path, with its GObjects slot, parent sequence and count
    std::vector<UObject*> SamePathOps(UObject* op, std::string* report);
    std::unordered_map<UObject*, uint8_t> m_lastSentInput;      // host: the input of m_lastSentMs' start
    int m_showLogs = 0;

    std::vector<Op> m_ops;
    std::unordered_map<UObject*, size_t> m_byPtr;
    std::vector<std::pair<UObject*, uint8_t>> m_activated;   // host: ops activated since the last poll, and the input
    std::unordered_map<UObject*, double> m_lastSentMs;
    std::unordered_set<UObject*> m_ambientLogged;            // host: ambient conversation ops kept local (logged once)
    std::vector<PendingStart> m_starts;                       // client
    std::unordered_map<uint32_t, std::vector<Bind>> m_binds;  // client: op path hash -> the host's group actors
    uint64_t m_epoch = 0;
    int32_t m_scanCursor = 0;
    SlotWatch m_slots;               // v0.21.257
    double m_nextPollMs = 0;
    int m_logs = 0, m_guardLogs = 0;
    int m_holdLogs = 0, m_heldCount = 0;   // v0.21.99
    bool m_holdOn = false;
    bool m_missionWorld = false;   // ME2 v0.21.144: this world was a mission once (stays one while the game stores the squad)
    bool m_missionHubLogged = false;
    double m_holdPollMs = 0;
    bool m_convHoldOn = false;     // v0.21.277 (ME1)
    double m_convHoldPollMs = 0;
    double m_holdLateMs = 0;   // v0.21.312 (cooptest holdlate)
    double m_lateTalkMs = 0;   // v0.21.412 (cooptest latetalk)
#if ME_GAME == 1
    // v0.21.345 (E4014-1, me1-qa: the crash needs the lend before our own scene): the next host cutscene matching the filter starts here so
    // much after its word; our own chain can't start it meanwhile (its input links off). Once per arming.
    void LateSceneTick(double now);
    void LateSceneEnd(const char* why);
    double m_lateMs = 0;
    std::string m_lateFilter;
    UObject* m_lateOp = nullptr;
    double m_lateDriveMs = 0;   // v0.21.346: until then after the scene was let go
#endif
    double m_soloWheelMs = 0;   // v0.21.311 (ME1): since when a held talk of ours waits on its wheel without the host
    int m_soloEnds = 0;
#if ME_GAME == 1
    struct SoloMuted { UObject* op = nullptr; int32_t gobjIndex = -1; double untilMs = 0; int n = 0; int32_t count[8] = {}; };
    SoloMuted m_soloMute;       // v0.21.314: the ended talk's op, its outputs' link counts
    void SoloMute(UObject* op, double now);
    void SoloMuteTick(double now);
#endif
    int m_sent = 0, m_started = 0;
    bool m_sawActivated = false, m_forced = false;
};

#if ME_GAME == 2
int32_t PropertyOffsetLE2(EngineBridge& eb, UClass* cls, const char* name);   // v0.21.245: PortCombat too; -1: not found
#endif

} // namespace ME3Coop
