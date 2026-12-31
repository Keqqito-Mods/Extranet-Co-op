#pragma once
#include "Game/Common/SlotWatch.hpp"
// KismetSync (v0.4.4, protocol 403): mirrors the host's Kismet events to clients.
//
// Stage 3 run 2: after loading the host's mission save, the client's world never ran the host's
// scripted events. The host used a console, its cutscene played and enemies spawned; on the client
// nothing happened (no enemies, no animated scene), because each game runs its own Kismet and the
// client's Shepard is a collision-less mirror that touches and uses nothing.
//
// Host: keeps a list of every live SequenceEvent (incremental GObjects scan) and watches its
//       TriggerCount. When it rises, the event's object path, new count and the output links that
//       fired are sent to clients (KismetEventPacket).
// Client: finds the same event by path (both machines loaded the same level packages) and, if its
//       own TriggerCount is behind, activates it with SequenceEvent.CheckActivate on the same
//       output links. The rest of the sequence (matinees, spawners, streaming) then runs locally.
//
// Game thread only. Mission maps only (the Normandy has its own walkaround plan).

#include <cstdint>
#include <functional>
#include <string>
#include <unordered_map>
#include <unordered_set>
#include <vector>

#include "EngineBridge.hpp"
#include "Network/PacketDefs.hpp"

namespace ME3Coop {

class KismetSync {
public:
    static KismetSync& Get();
    struct LiftSpot { std::string path; UObject* platform = nullptr; FVector lo, hi; bool box = false; };   // v0.21.280: a one-way lift loaded here
    void LiftSpotsHere(std::vector<LiftSpot>& out);
    void ProbeAwardUse();              // v0.18.0 (X16b, sim host): fire a Used event that awards items as a client award request
    void Initialize();                  // registers packet handlers
    void Tick();                        // game thread, every frame

    // Diagnostics / single-PC probe (game thread).
    void SetWatch(bool on) { m_watch = on; }   // log every event that fires locally
    bool Watching() const { return m_watch; }
    void List(const std::string& filter);       // log events whose path contains filter (with counts)
    void FireLocal(const std::string& filter);  // activate the first matching event as a client would
    int EventCount() const { return static_cast<int>(m_events.size()); }
    int AppliedCount() const { return m_applied; }
    int SentCount() const { return m_sent; }

    // v0.13.0 (stage 9 §1, story borrows a squadmate): the first running Kismet op (a sequence's
    // ActiveSequenceOps: latent actions, matinees, conversations) with one of `objs` in a variable link,
    // nullptr if none. Walks the sequences of the events the scan found. Game thread.
    // v0.15.0: `accept` (optional) filters the ops (voice lines, banter and idle matinees don't count).
    UObject* FindActiveOpUsing(const std::vector<UObject*>& objs, const std::function<bool(UObject*)>& accept = {});
    // v0.15.0 (3-player session fixes 6/7): the screen a use leads to, from the Kismet actions after the event
    // (inside sequence references too): "store", "weapon bench", "message" (datapads), "character record";
    // "" for a world use. Static: also used on the host for its own events.
    static std::string ScreenUseOf(UObject* evt);
    void SetScanWithoutSession(bool on) { m_scanAlways = on; }   // storywatch probe: scan with no session
    // v0.21.95 (me3-qa 003191, Tuchanka's CineCrash): client: the host events found here that still wait to run (a retry, or
    // the refusals before ForceOutputs); their chains will run here. CutsceneWatch waits for them before starting a host op
    // they lead to. Refreshed every tick; game thread.
    const std::vector<UObject*>& WaitingHostEvents() const { return m_waitingEvts; }

    // v0.18.2 (P6, user decisions 2026-10-19 17:45/17:51; HubUses.cpp): a co-op player's uses in hubs, sorted by effect.
    // Group 1 (nothing lasting: ambient lines, repeatable chats, models, codex, datapads) runs in the client's own game,
    // guarded by a plot snapshot (a change is set back and the use goes to group 2 for the session). Group 2 (story) and
    // group 3 (mission or travel) go to the host, who must be near and is asked first (F7 / F8, 30 s). No self-talk.
    std::string HostPromptLine() const;          // host HUD: the open request, "" if none
    std::string ClientRequestLine() const;
    std::string HostPromptWhat(float& frac, std::string& accept, std::string& decline) const;   // v0.18.16: the HUD box's parts
    bool ClientRequestOpen() const;              // v0.18.16: our request waits for the host's answer       // v0.18.15: client HUD: "Waiting for the host..." while ours is open, then the answer (5 s)
    void AnswerHubPrompt(bool accept);           // host, game thread (overlay buttons; F7/F8 are polled in the tick)
    void ProbeHubSort(const std::string& filter);   // hubsort [filter]: every Used event here with its group and reason
    void ProbeHubGuard(const std::string& args);    // hubguard start|end: the safety net by hand (one PC)
    // v0.18.28 (WORKLIST_2026-10-27 A4): `use <actor>`: what our Use key does on that actor. A client sends its request through
    // the host (hub or mission), as a press would; every copy then runs the game's own BioPlayerController.TryUse on it.
    void ProbeUse(UObject* target);
    // v0.18.30 (WORKLIST_2026-10-27c C1: relay key presses land 10-25 s apart, too late for a 30 s prompt): host, `hubanswer
    // accept|decline` answers the open hub prompt as F7/F8 do; `hold <s>` keeps the next prompt (and an open one) open that long
    void ProbeHubAnswer(const std::string& args);
    void OnSessionEnded();                       // forgets the session's demoted uses, the open prompt
    void HandleEvent(const KismetEventPacket& p);   // client: a host event (public since v0.18.74: oplag replays held ones)
    // v0.18.92 (docs/LE3/WORKLIST_2026-11-07_census.md C2, protocol 455): in a mission the host's checks and random picks
    // (CheckIfInVolume, IsVolumeEmpty, ConeCheck, SwitchWeighted, RandomSwitch) decide for every screen.
    static int ResultKind(UObject* op);           // 0 not one of them, 1 a script op, 2 SeqAct_RandomSwitch (native pick)
    // v0.21.104 (me3-qa 003278): a BioSeqAct_PMCheckState one of our mirrored events fires directly (its result follows the
    // host's too, as a native pick: ResultOpKind gives 2 for it)
    // v0.21.204 (me3-qa 004331, 004333: Grunt's scene 1.7 and 2.0 s late here): 6, was 4. BioD_KroGru_100Landing's RemoteEvent_0 reaches
    // PMCheckState_1 (bool 18531, only False is linked) in 5 ops; the host's 18531 was on here before our own chain came to it
    static constexpr int kFedCheckHops = 6;
    bool EventFedCheck(UObject* op);
    int ResultOpKind(UObject* op);
    bool OnResultOpActivating(UObject* op);       // client, before SequenceOp.Activated: false = skip it (host outputs set)
    void OnResultOpActivated(UObject* op);        // host, after SequenceOp.Activated: send the outputs it fired
    // v0.18.92 (C4, user decision 7 Nov ~18:35, option a): a client's teleport of "the player" doesn't move the squadmate it
    // plays (its Shepard copy follows the host's); the scene's own henchman teleports still do. False = skip this handler.
    bool OnTeleportHandler(UObject* target, void* parms);
    // v0.18.99 (QA 000949: Liara_Introduction's chain ran twice here, the host's mirrored remote events and our own): client, from
    // SequenceOp.Activated: an event the host mirrors whose count goes past the host's is logged (diagnostic for the double runs)
    void OnEventActivated(UObject* evt);
    // v0.18.100 (QA 000950: the line came between the host's two sends of the same touch): a candidate is logged only if the host's
    // count still hasn't caught up 3 s later
    struct OverRun { UObject* evt = nullptr; size_t index = 0; int32_t local = 0; uint32_t mask = 0; double atMs = 0; };
    std::vector<OverRun> m_overRuns;
    void OverRunTick(double now);

private:
    KismetSync() = default;

    struct Entry {
        UObject* evt = nullptr;
        int32_t gobjIndex = -1;         // its slot in GObjects: re-checked before every read
        int32_t lastCount = 0;
        uint32_t hash = 0;
        std::string path;
        // Output links whose downstream ops' ActivateCount we snapshot to tell which output fired.
        std::vector<int32_t> downstreamCounts;
        double pendingSinceMs = 0;      // > 0: count rose, waiting one beat to read the outputs
        int32_t pendingCount = 0;
        uint32_t impulseMask = 0;
        bool isUsed = false;            // SeqEvent_Used: clients report their own (v0.4.8)
        bool blockedByUs = false;       // v0.9.0 (5.5): disabled on a client walking the Normandy
        bool isTouch = false;           // v0.11.0: SeqEvent_Touch (and SFXSeqEvt_Touch)
        bool isDamage = false;          // v0.18.74 (QA review O3): SeqEvent_TakeDamage (Kismet glass): clients report their own
        bool isDoor = false;            // v0.18.0 (P2.4): SFXSeqEvt_SFXDoorInteraction (fired by SFXDoor.OnUse / state changes)
        int32_t hostCount = 0;          // v0.18.99 (QA 000949): client: the host's latest TriggerCount for it (0 = never mirrored)
        bool firedForHost = false;      // v0.18.99: client: we fired it for the host at least once
        int32_t overLogged = 0;         // v0.18.99: client: the highest own count past the host's we logged
        int8_t savedWho = -1;           // v0.11.0: original WhoTriggers while a client blocks its player-only touches
        int8_t screenChecked = 0;       // v0.15.0 (was v0.14.0 opensStore): 1 once `screen` is known
        std::string screen;             // v0.15.0: the screen this use opens (ScreenUseOf), "" for a world use
        bool arenaEndBlocked = false;   // v0.21.222: the arena's end event, off on a client
        bool benchBlocked = false;      // v0.15.0: a client's weapon bench use, off while in a session
        bool useGated = false;          // v0.17.0 (P2.1): off while a client controls a squadmate; a Use press goes to the host
        int8_t hubGroup = 0;            // v0.18.2 (P6): 0 not sorted yet, 1 local, 2 story, 3 mission; -1 movement / personal (on)
        bool hubGated = false;          // v0.18.2: off here; a Use press asks the host
        bool galaxyMap = false;         // v0.18.125: the galaxy map's use (a press asks for the helm, GalaxyHelm)
        bool helmLocal = false;         // v0.18.125: client: ours while we hold the helm (not gated again)
        bool hostGalaxyGated = false;   // v0.18.125: host: off while a client holds the helm
        bool selfTalk = false;          // v0.18.2: its originator is the squadmate we play (off, never sent)
        std::string hubWhy, hubWhat;    // the sorting reason; "talk to Traynor" / "use the terminal"
    };

    bool Alive(const Entry& e) const;
    // v0.18.92 (C2)
    struct HostOpResult { uint32_t mask = 0; double ms = 0; uint32_t order = 0; };   // order: WorldOrder (v0.21.205)
    std::unordered_map<uint32_t, std::vector<HostOpResult>> m_opResults;   // normalized path hash -> host results, oldest first
    std::unordered_map<uint32_t, std::vector<double>> m_ownRuns;            // v0.18.93: our runs that had no host result yet
    std::unordered_set<UObject*> m_fedChecks;   // v0.21.104: EventFedCheck's set, rebuilt per world, event count or 5 s
    uint64_t m_fedChecksEpoch = 0;
    size_t m_fedChecksFor = 0;
    double m_fedChecksMs = 0;
    struct SwitchRestore { UObject* op = nullptr; uint64_t epoch = 0; std::vector<int> links; };
    std::vector<SwitchRestore> m_switchRestore;   // RandomSwitch outputs we disabled for one run (restored next tick)
    void RestoreSwitchOutputs();
    // v0.21.99 (me3-qa 003229, Tuchanka: the host's Objectives.RemoteEvent_21 and Combat.RemoteEvent_0 were applied here, then the
    // wormsign chain we started fired them again, so their chains ran twice here; QA 000949 saw the same in Liara_Introduction):
    // client: a remote event we already fired for the host, fired again here past the host's count, has its output links off for
    // that run (restored next tick) and its count put back to the host's, so the host's own next fire of it still runs here
    struct HeldEvent { UObject* evt = nullptr; uint64_t epoch = 0; std::vector<int> links; };
    std::vector<HeldEvent> m_heldEvents;
    int m_heldLogs = 0;
    void RestoreHeldEvents();
    void OnOpResult(const KismetOpResultPacket& p);
    int m_resultLogs = 0, m_resultMissLogs = 0, m_resultSendLogs = 0, m_teleportLogs = 0;
    uint32_t m_resultsSent = 0, m_resultsTaken = 0, m_resultsMissed = 0;
    void ScanSlice();                   // incremental GObjects scan for SequenceEvents
    void ResetWorld();
    // v0.21.97 (me3-qa 003205/003196: host touches logged "-> fired" here, but the event's Activated and its next ops never
    // ran here; 87 of 102 SFXSeqEvt_Touch firings since 003126). After a host event fired here, its next ops' ActivateCounts
    // are checked for 1.5 s; a player-only touch we block keeps the host's WhoTriggers until then. If neither the event nor a
    // next op ran, its outputs are started directly (ForceOutputs) and the line says what the event looked like.
    struct FiredCheck { uint32_t hash = 0; std::string path; UObject* evt = nullptr; uint64_t epoch = 0; double untilMs = 0;
                        uint32_t mask = 0; int32_t hostCount = 0; int32_t evtCount = 0; bool reblock = false;
                        double waitMs = 1500.0;   // v0.21.102: 400 ms for a player-only touch we block
                        double lendUntilMs = 0;   // v0.21.201: its scene waits until then for our squadmate's lend
                        std::vector<std::pair<UObject*, int32_t>> next; };
    std::vector<FiredCheck> m_firedChecks;
    int m_firedCheckLogs = 0;
    void NoteHostFired(Entry& e, uint32_t outputMask, int32_t hostCount, double now);
    void FiredCheckTick(double now);
    void SnapshotDownstream(Entry& e) const;
    uint32_t FiredOutputs(const Entry& e) const;   // compares downstream counts with the snapshot
    uint32_t ImpulseMask(const Entry& e) const;
    void HostPoll(double now);
    void ShipUseBlock(bool on);         // v0.9.0 (5.5): client uses on the Normandy (walkaround phase 3)
    // v0.15.0 (3-player session fix 6, user decision: co-op players change weapons only in Squad -> Loadout):
    // a client's weapon bench uses are off while it is in a session; near one, the status line says why.
    void BenchBlock(bool on, double now);
    const std::string& ScreenOf(Entry& e);   // cached ScreenUseOf
    int m_benchBlocked = 0;
    void ArenaEndBlock(bool on);        // v0.21.222 (E41-1): our own arena end events off while we are a client in a session
    int m_arenaEndBlocked = 0;
    double m_benchNoteMs = 0, m_benchNextMs = 0;
    int m_problemLogs = 0;              // v0.15.0: refused/dropped lines have their own cap (they hid data in the 3-player logs)
    bool m_quietLogged = false;
    int m_blockedUses = 0;
    // v0.11.0 (two-PC: the client walked ahead and fired Shepard-only story triggers, because the squadmate
    // it controls counts as "the player"): its player-only touch events go to WT_TagList while it controls a
    // squadmate; the host's mirrored events still fire them (Activate restores WhoTriggers for that call).
    void PlayerTouchBlock(bool on);
    Entry* FindAttachDup(const std::string& path, const std::string& originatorPath);   // v0.11.0
    Entry* FindEvent(uint32_t hash, const std::string& path, const std::string& originator, int32_t hostCount);   // v0.21.234 (E4519-2)
    void IndexNormalized();
    static std::string OriginatorName(const std::string& path, UObject* orig);
    std::unordered_set<std::string> m_dupNotOurs;   // v0.21.234: host events whose number is another pawn's copy here, said once
    int m_touchBlocked = 0;
    double m_touchBlockNextMs = 0;
    // v0.17.0 (P2.1, two-PC 22:04 airlock and 22:52 door cutscene ran on the client first): a client's non-personal
    // Used events stay off while it controls a squadmate in a mission; a Use-key press on the game's selection target
    // asks the host to fire them (KismetUseRequest with kUseFlagPress); the host's mirrored event runs them here.
    // v0.17.0 (P3.2, two-PC 23:04: the cable car's Ride_Tram_To_CoreFacility / Gondola_Troopers.SequenceReference_N.
    // REF_MoverCover.*_AttachDup_* events were "not found here"): runtime copies of sequences (SequenceReference_N,
    // PrefabSequence_N, PrefabInstance_N, *_AttachDup_N) are numbered in creation order, which differs between machines.
    // Paths are matched with those numbers removed, the originator (same rule) deciding between copies.
    static std::string NormalizePath(const std::string& path);
    Entry* FindNormalized(const std::string& path, const std::string& originatorPath, int32_t hostCount);
    std::unordered_multimap<std::string, size_t> m_byNorm;
    size_t m_byNormFor = static_cast<size_t>(-1);
    // v0.17.0 (P5.3, two-PC 23:11: the client opened the Normandy elevator screen, picked a deck, nothing happened, and
    // neither log said anything): a client's own elevator use on the ship is logged and starts a 30 s functrace
    // filtered on "elev", so the next session shows the deck-change chain and where it stops.
    void ShipElevatorWatch(double now);
    double m_elevTraceUntilMs = 0;
    void UseGate(bool on);
    int ClientUsePress(double now, UObject* forced = nullptr);   // v0.18.28: requests sent
    int m_useGated = 0;
    bool m_useWasDown = false;
    double m_lastPressMs = 0, m_useGateNextMs = 0;
    bool LiftWaitsForShepard(uint8_t slot, const std::string& path);   // v0.21.275 (E657-1), host
    double m_liftToldMs[kMaxPlayers] = {};
    std::unordered_map<std::string, double> m_lastPressFrom;   // host: "slot|path" -> time (one fire per press)
    bool m_shipBlockLogged = false;
    void ClientApplyPending(double now);
    void ForceOutputs(Entry& e, uint32_t outputMask, int32_t hostCount, const char* why = nullptr);   // v0.15.0: last resort for a refused host event
    // v0.4.8 (stage 3 run 8): a client using something started the scene only in its own game.
    void ClientReportUses(double now);                                  // client: our Used events -> host
    void HandleUseRequest(uint8_t slot, const KismetUseRequestPacket& p);  // host: fire it here
    // user (v0.11.0): the client's own character for a client's use, tried after Shepard as the instigator.
    bool Activate(Entry& e, uint32_t outputMask, const char* why, const std::string& originatorPath = std::string(), APawn* user = nullptr);
    // SequenceEvent.Originator is None until an event first fires, and CheckActivate refuses a
    // Used event without one (probe, 2026-10-13). Resolve it from the host's path, else from the
    // actor whose GeneratedEvents list holds the event. Both cached per event.
    UObject* ResolveOriginator(Entry& e, const std::string& originatorPath);
    UObject* FindObjectByPath(const std::string& path);
    UObject* FindOwnerActor(UObject* evt);
    std::unordered_map<UObject*, UObject*> m_ownerCache;
    Entry* FindByHash(uint32_t hash, const std::string& path);

    // v0.18.2 (P6, HubUses.cpp)
    int HubGroupOf(UObject* evt, std::string& why, std::string& what, UObject* orig = nullptr);   // 1..3 from the Kismet chain
    UObject* HubOriginator(const Entry& e);
    std::unordered_map<UObject*, UObject*> m_hubOwners;          // event -> its actor (GeneratedEvents), built once per world
    uint64_t m_hubOwnersEpoch = 0;
    double m_hubOwnersMs = 0;
    int OpGroup(UObject* op, std::string& why, int depth);
    int ConversationGroup(UObject* conv, std::string& why, int depth);
    int ChainGroup(UObject* start, std::string& why, int depth);
    void SortHubUse(Entry& e);
    void HubClientTick(double now);
    void HubGate(bool on);
public:
    // v0.18.125 (GalaxyHelm, docs/LE3/DESIGN_galaxy_map_2026-11-12.md step 1)
    void SetHelmLocal(bool on);                                          // client: the galaxy map uses are ours (on) or the host's again
    // v0.21.2 (the user's 11 Nov rule, DECISIONS 2683d765: what starts a mission or changes the story asks the host): the host's
    // F7/F8 prompt for something other than a hub use (a pilot's story find). False if another prompt is open or a scene runs;
    // else onAnswer(true/false) runs once on the game thread (false also on the timeout or when the player leaves).
    // v0.21.14 (G1): group Mission ends the line "(starts a mission)" (a landing), else "(changes the story)"
    bool AskHostPrompt(uint8_t slot, const std::string& what, std::function<void(bool)> onAnswer, uint8_t group = HubUseGroup::Story);
    bool FireGalaxyUse(uint32_t hash, const std::string& originatorPath);   // client: fire that galaxy map use here
    void GateHostGalaxyUses(bool on);                                    // host: our own galaxy map uses off while a client flies
private:
    // v0.18.81 (QA 000836/000845: after the host's talk the game's own use started Aria's conversation natively, past every gated
    // Kismet event): a local talk with a host-gated hub character is ended and asked of the host
    void LocalTalkGuard(double now);
    UObject* m_lastUseTarget = nullptr;
    double m_lastUseMs = 0, m_localTalkSinceMs = 0;
    bool m_talkGuardIgnoreMode = false;
    int32_t m_hostTalkResRef = 0;   // v0.18.82: the host's last conversation (resref) and when it was last seen running
    double m_hostTalkSeenMs = 0;
    double m_talkEndedMs = 0;      // v0.21.65: when LocalTalkGuard ended a talk here (the HUD check 3 s later); 0 = none
    void TalkEndHudCheck(double now);
    int m_regateLogs = 0;          // v0.18.79
    double m_hubWhyMs = 0;         // v0.18.79: the last 'no request' reason line
    bool HubClientUsePress(double now, UObject* forced = nullptr);
    static bool OwnSquadmateUse(const std::string& path, UObject* orig);   // v0.21.264: this use is the squadmate we play
    void HubGuardTick(double now);
    void HostHubTick(double now);
    void HandleHubUse(uint8_t slot, const KismetUseRequestPacket& p);
    void HandleHubUseResult(const HubUseResultPacket& p);
    void SendHubResult(uint8_t slot, uint8_t result, uint8_t group, uint32_t hash, const std::string& what);
    struct HubPrompt { bool open = false; uint8_t slot = 0; uint8_t group = 2; uint32_t hash = 0; double sinceMs = 0;
                       std::string path, originator, what; bool door = false;   // v0.18.6 (T4.1): door = a mission story door
                       double lengthMs = 30000.0;                                // v0.18.30 (C1): hubanswer hold <s>
                       std::function<void(bool)> onAnswer; };                    // v0.21.2: AskHostPrompt's (no event fired)
    void ApplyPromptHold();                                     // v0.18.30 (C1): the probe's hold for this prompt, once
    double m_promptHoldMs = 0;
    bool OpenDoorForClient(uint8_t slot, UObject* door, const std::string& who);   // v0.18.6: SFXDoor.OnUse here
    HubPrompt m_prompt;
    bool m_chainTalks = false;                                  // the last HubGroupOf walk met a StartConversation
    bool m_acceptWasDown = false, m_declineWasDown = false, m_hubUseWasDown = false;
    double m_hubPressMs = 0, m_hubSortNextMs = 0;
    int m_hubSeqMatchLogs = 0;   // v0.18.22 (S9)
    int m_hubGated = 0, m_hubSortLogs = 0;
    std::unordered_map<std::string, std::string> m_hubDemoted;   // session: path -> why (a local run changed the plot)
    std::unordered_map<uint32_t, std::string> m_hubAsked;        // client: request hash -> what (for the answer)
    std::unordered_map<uint32_t, double> m_hubAskedMs;           // v0.18.4 (S4.4): when it was asked (one open request)
    double m_waitSinceMs = 0;                                    // v0.18.15: client: our request is open since (0 = none)
    std::string m_waitWhat;
    std::string m_answerLine;                                    // v0.18.15: client: the host's last answer, shown until m_answerUntilMs
    double m_answerUntilMs = 0;
    std::string m_guardPath;                                    // client: the group-1 use the plot guard watches
public:
    bool LocalHubUseRunning() const { return !m_guardPath.empty(); }   // v0.18.108: a group-1 (local) hub use of ours runs
private:
    double m_guardStartMs = 0;
    bool m_guardSawScene = false;
    std::vector<Entry> m_events;
    std::unordered_map<UObject*, size_t> m_byPtr;
    std::unordered_multimap<uint32_t, size_t> m_byHash;
    SlotWatch m_slots;               // v0.21.189
    int32_t m_scanCursor = 0;
    bool m_fullPassDone = false;
    uint64_t m_epoch = 0;
    UClass* m_seqEventClass = nullptr;

    struct Pending { KismetEventPacket pkt; double firstMs; double nextTryMs; int tries; bool waitLogged = false; double activeSinceMs = 0; uint32_t ourHash = 0; std::string ourPath; uint32_t order = 0; };
    double m_hubFightDropped = 0;       // v0.21.178 (E4117-1): client: the hub fight whose held events were dropped
    std::vector<Pending> m_pending;     // client: events not found / world not ready yet
    std::vector<UObject*> m_waitingEvts;   // v0.21.95: found here, still waiting to run (not touches); see WaitingHostEvents

    bool m_watch = false;
    bool m_scanAlways = false;          // v0.13.0 storywatch
    bool m_activateFired = false;       // v0.21.195: the last Activate really fired its event
    int m_sent = 0, m_applied = 0, m_logged = 0;
};

} // namespace ME3Coop
