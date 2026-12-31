#pragma once
// v0.19.0 PortKismet (ME1/ME2): the core of ME3's KismetSync (protocols 403/407) on the port interface.
//   Host:   keeps a list of every live SequenceEvent (incremental GObjects scan) and watches TriggerCount. A rise is
//           sent to clients with the output links that fired (KismetEventFired). Uses that open a personal screen
//           (stores, benches, lockers, research, the galaxy map...) stay the host's.
//   Client: finds the same event by path and, if its own count is behind, fires it (CheckActivate on the same outputs;
//           after three refusals the linked ops are started directly). Its own Used events (what the squadmate it
//           controls used) go to the host as KismetUseRequest; the host fires them and they come back as host events.
//           Player-only touch triggers are off for our pawn while we control a squadmate (the host's Shepard fires them).
// Missions only (a world where the squad follows); on the Normandy everyone walks their own Shepard.

#include <cstdint>
#include <functional>
#include <string>
#include <unordered_map>
#include <unordered_set>
#include <vector>

#include "Network/PacketDefs.hpp"
#include "EngineBridge.hpp"
#include "GameState.hpp"

namespace ME3Coop {

// R1.6 (v0.19.1): a client's door press goes to the host as a KismetUseRequest with this path, the door's full path as
// the originator and the state the client's door moved to (0 closed, 1 open) as triggerCount. No wire change.
constexpr const char* kDoorUsePath = "#door";
// ME2 v0.21.250 (F4166-1): host -> client: a KismetEventFired whose path is a SeqAct_Gate and whose originator is this: that gate is shut on
// the host. No wire change.
constexpr const char* kGateShutMark = "#shut";

class PortKismet {
public:
    static PortKismet& Get();
    void Initialize();
    void Tick();
    void OnSessionEnded();
    void HostTellShutGates(uint8_t slot);   // ME2 v0.21.250: a player in a new world: the gates our story uses have shut so far
    void SetWatch(bool on) { m_watch = on; }
    bool HostSettling();                        // v0.21.370: host: an event ran and isn't sent yet
    bool EventWaitsFrom(double ms) const;       // v0.21.370: client: a host event that came by then (and within the last second) hasn't run yet
    void ProbeSettle(double ms) { m_settleMs = ms; }   // v0.21.312 (cooptest settle): how long the host waits before it sends a fired event
    void ProbeList(const std::string& filter);
    // One-PC test (sim client): the first event here whose path contains `filter` (not a Used event unless `uses`), as if
    // the host had fired it once more. False if none.
    bool ProbeHostFire(const std::string& filter, bool uses);
    int Sent() const { return m_sent; }
    int Applied() const { return m_applied; }
    // v0.19.12 (overnight Track 3 item 3, ME3's HubUses of v0.18.2 / WORKLIST_2026-10-19 P6 rules; PortKismetHub.cpp):
    // where no squad follows (InMission() false: ME2's Normandy, ME1's), a client's Used events are sorted by what their
    // Kismet chain can change: 1 local (runs in its own game), 2 story (plot, items, credits, conversations, squad,
    // anything unknown), 3 mission or travel. Groups 2-3 are off in the client's game; its Use press on one goes to the
    // host (KismetUseRequest kUseFlagHub), which asks the host player (F7 accept, F8 decline, 30 s) and fires it with its
    // own Shepard; the answer comes back as HubUseResult. Setting hubUseMode: 0 sorted (default), else every hub use local.
    void FillSnapshot(GameSnapshot& s) const;
    // v0.19.152 (PortHelm, the galaxy map's helm): the galaxy-map uses (the hub sorting's name rule: "galaxymap" / "galaxy_map" in
    // the event's path, its originator's name or tag, not "fake").
    //   GalaxyUseBlock (host): off (true) while a client holds the helm, or back on; returns how many.
    //   GalaxyUseOpen (client, on the grant): the use we pressed (its hash; 0 or unknown = the nearest) is ours for now: switched on
    //     and fired with our pawn, so our own map opens. False if none fired.
    //   GalaxyUseRestore (client): the galaxy-map uses are the host's again (the hub guard switches them off).
    int GalaxyUseBlock(bool on);
    bool GalaxyUseOpen(uint32_t useHash);
    void GalaxyUseRestore();
    // cooptest hub [list [filter] | press <filter> | req <filter> | answer yes|no]
    void ProbeHub(const std::string& args);
    // v0.20.2 (ME1 WORKLIST_2026-10-27b item 3): the actor a hub use matching <filter> (what it uses, else its path) is about,
    // for the probe's `goto hub:<filter>`; null if none here
    AActor* HubGotoTarget(const std::string& filter, std::string* how);
    // v0.20.5 (ME1 WORKLIST_2026-10-29 item 1): host: the player whose hub use the host accepted and fired within `withinMs`
    // (0 if none): the talk it starts goes to that player (PortScenes)
    uint8_t HubAcceptedFor(double withinMs) const;
    // v0.21.38 (ME1, the 17 Nov B5/B6/B8): a shop the host's run of our talk opened (HubUseResult OpenShop) opens here through the
    // game's hook (ME1: StoreLE1); a game without one only logs it
    using ShopOpener = bool (*)(const std::string& shopPath);
    static void RegisterShopOpener(ShopOpener fn);

private:
    PortKismet() = default;
    struct Entry {
        UObject* evt = nullptr;
        int32_t gobjIndex = -1;
        int32_t lastCount = 0;
        uint32_t hash = 0;
        std::string path;
        std::vector<int32_t> downstream;
        std::vector<int32_t> targetCounts;   // ME2 v0.21.194: the same ops' ActivateCounts one by one, in link order (-1 = no op, or one running then)
        double pendingSinceMs = 0;
        int32_t pendingCount = 0;
        uint32_t impulseMask = 0;
        double lastSentMs = 0;           // v0.20.68 (ME1 QA's 000868): a touch re-firing every frame or two is sent once a second
        uint32_t lastSentMask = 0;
        int repeatsHeld = 0;
        bool unjudgedSaid = false;   // v0.21.367
        double rateWindowMs = 0; int rateCount = 0; int32_t rateSeen = 0;   // v0.20.87: touch fires per second (HostPoll)
        float savedRetrigger = -1.0f;    // v0.20.87: our 1 s ReTriggerDelay replaced this (-1 = not touched)
        bool isUsed = false, isTouch = false;
        bool isActivate = false;         // the use is an NPC's OnPlayerActivate (no InteractDistance field)
        bool localOnly = false;          // fires on every machine by itself (level loaded, conversation nodes): never sent
        bool leaveWorld = false;         // ME2 v0.21.54: an SFXSeqEvt_LeaveWorld (the Exit box's event; COOP_EXPECT A6.exitbox on clients)
        int32_t leaveSeen = 0;           // v0.21.54: its count as the client's once-a-second check last saw it
        bool squadSpawned = false;       // ME2 v0.21.89: the squad setup's re_SpawnHenchmenFinished: ours is waited for before the host's
        int8_t savedWho = -1;            // client: WhoTriggers before we blocked a player-only touch
        mutable std::vector<const void*> touchIn;   // v0.21.371: who was in the zone at the last run TouchSide judged (compared, never read)
        mutable bool touchInKnown = false;
        int32_t touchSeen = -1;          // v0.21.370 (ME1): a touch's count as OwnTouchLog last saw it
        std::string personal;            // what personal screen the event opens ("" none; "?" not looked at yet)
        bool personalKnown = false;
        std::string poiStory;            // v0.21.24 (ME2): the story op a point of interest's chain starts ("" none)
        int8_t hubGroup = 0;             // v0.19.12: 0 not sorted yet, 1 local, 2 story, 3 mission/travel
        bool ambientKnown = false;       // v0.20.28: its conversation played here as ambient (HubKnownAmbient)
        bool hubBlocked = false;         // client: we switched it off here (bEnabled) because the host fires it
        bool lockerBlocked = false;      // v0.19.107 (ME2, O7-1): a client's weapon locker (SFXSeqAct_ChooseLoadout), switched off
        // v0.20.75 (census WORKLIST_2026-11-07 A): ownAsk = a client's own fire is asked of the host too (placeable uses, skill game
        // results, damage); hostOnly = a client's copy is switched off, only the host's fire runs it (input, physics, the host's view)
        bool ownAsk = false, hostOnly = false, hostOnlyBlocked = false;
#if ME_GAME == 2
        bool isDamage = false;           // v0.21.284: a SeqEvent_TakeDamage (OrderDamage)
#endif
#if ME_GAME == 1
        int8_t awayRow = -2;             // v0.21.385: the kAwayUses row of a use that waits for the host (-2 not looked at yet, -1 none)
        bool awayHeld = false;           // client: off now, the host is too far away
#endif
        bool elevKnown = false, isElevator = false;   // v0.20.88: a placeable use whose chain runs an elevator (host-only on clients)
        std::string hubWhy;              // the op that decided the group
        bool galaxyKnown = false, isGalaxy = false;   // v0.19.152: a galaxy-map use (IsGalaxyUse)
        bool galaxyBlocked = false;      // v0.19.152: host: switched off while a client holds the helm
        bool galaxyOpened = false;       // v0.19.152: client: ours while we hold the helm (hubGroup set to 1)
#if ME_GAME == 1
        // v0.21.300 (the 19 Dec session's #7): a placeable use that starts a timed bar its user can cancel (TimedBarOf)
        int8_t barState = 0;             // 0 not looked at yet, 1 none, 2 a bar
        UObject* barSeq = nullptr;
        UObject* barWon = nullptr; UObject* barOver = nullptr;   // its SeqAct_FinishSequence ops: "Succeeded", and its other output
        int32_t barWonCount = 0, barOverCount = 0;
        double barSinceMs = 0, barOverMs = 0;   // our own bar runs since; its other output came
        uint32_t barMask = 0;
        bool barDone = false;            // its success ran here in this world (ours, or another player's result)
#endif
    };
    struct PendingEvt { KismetEventPacket pkt; double firstMs, nextTryMs; int tries; bool waited = false;
                        int raisers = -1; std::string raiserPkg{}; double sceneMs = 0;
                        double activeMs = 0;   // ME1 v0.21.367: since when our copy of the event has been active
                        };   // ME1 v0.21.352 (SceneRaisesIt): -1 = not looked up yet
    struct BusyAsk { uint8_t slot; KismetUseRequestPacket pkt; double firstMs; };   // v0.21.367 (ME1)
    std::vector<BusyAsk> m_hostBusy;
    double m_busyFirstMs = 0;                                                        // set while one of them is asked again
    bool WaitWhileActive(uint8_t slot, const KismetUseRequestPacket& p, const Entry& e);
    void SayUnjudged(Entry& e, uint32_t mask);
    struct PendingAsk { uint8_t slot; KismetUseRequestPacket pkt; double visibleMs; double showUntilMs = 0; };   // showUntilMs: ME1 v0.21.382, we ask for the level until then   // v0.21.72: visibleMs 0 = level still hidden

    void ResetWorld();
#if ME_GAME == 1
    bool SceneRaisesIt(Entry& e, PendingEvt& pd, double now, const std::vector<std::string>& waiting);   // v0.21.352 (E4053-1), v0.21.363
#endif
    bool Alive(const Entry& e) const;
    void ScanSlice();
    void Snapshot(Entry& e) const;
    uint32_t FiredOutputs(const Entry& e) const;
    uint32_t UnfiredOutputs(const Entry& e, const Entry& now) const;   // ME2 v0.21.194: outputs that surely did not fire (ME1 v0.21.310)
    uint32_t SilentOutput(const Entry& e) const;                       // ME2 v0.21.194: the unlinked output that fired, if it can only be one of those
    uint32_t TouchSide(const Entry& e, uint32_t mask) const;   // v0.21.281 (ME1): Touched or UnTouched when both feed one op
    uint32_t ImpulseMask(const Entry& e) const;
    const std::string& PersonalOf(Entry& e);
    void LeaveWorldCheck();          // ME2 v0.21.54: COOP_EXPECT A6.exitbox (client)
    bool PoiStartsStory(Entry& e);   // v0.21.24 (ME2): a point-of-interest use that shows no message but starts the level's story
    void HostPoll(double now, bool hubJustBegan = false);
    void ClientReportUses(double now);
    void LockerBlockTick(bool on);   // v0.19.107 (ME2, O7-1)
#if ME_GAME == 1
    int AwayRow(Entry& e);             // v0.21.385 (E4441-1)
    static bool AwayPathDue(const std::string& path);
    bool AwayUseWaits(Entry& e, bool havePos, const FVector& hostAt);
    void AwayUseTick(bool on);
    bool AwayUsePress(UObject* target);
#endif
    void HostOnlyBlockTick(bool on);   // v0.20.75 (census A2)
    bool IsElevatorUse(Entry& e);       // v0.20.88 (the 8 Nov session's Port Hanshan elevator)
    std::vector<std::string> m_elevOpPaths;   // v0.20.89: this world's op paths that name an elevator (lower case)
    uint64_t m_elevEpoch = 0;
    void AskHostOwnFire(Entry& e, uint32_t mask);                          // v0.20.75 (census A1): client
    void HostOwnFire(uint8_t slot, const KismetUseRequestPacket& p);       // v0.20.75 (census A1): host
#if ME_GAME == 1
    bool SeqHasBar(UObject* seq);           // v0.21.300: a sub-sequence that runs a minigame-mode progress bar
    bool TimedBarOf(Entry& e);
    void BarStart(Entry& e, uint32_t mask, double now);
    void BarTick(double now);               // our own bar: sent once it succeeds, never when cancelled
    bool BarApply(Entry& e, const char* who);   // another player's success: its result only, no bar here
    void BroadcastFire(Entry& e, uint32_t mask, const std::string& originator);
#endif
    void HostRetryAsks(double now);   // ME2 v0.21.72 (me2-qa 002308): clients' damage events whose level is hidden here
    int m_hostOnlyBlocked = 0;
    int m_ownAskLogs = 0;
    int m_lockerBlocked = 0;
    void ClientApplyPending(double now, bool touchesOnly = false);
#if ME_GAME == 1
    void ClientNoSquadTick(double now);   // v0.21.302
#endif
    void TouchBlock(bool on);
    void HandleUseRequest(uint8_t slot, const KismetUseRequestPacket& p);
    Entry* Find(uint32_t hash, const std::string& path);
    // v0.21.27 (ME2, the 26 Nov session's D2): Find, then for an "attach to event" copy (..._AttachDup_<n>, numbered in creation
    // order, so the number differs between screens) our copy of the same event on the same originator (ME3 KismetSync v0.11.0)
    Entry* FindOrDup(uint32_t hash, const std::string& path, const std::string& originatorPath);
    int m_dupLogs = 0;
    std::unordered_set<std::string> m_dupSaid;              // v0.21.258: attached copies whose match is logged already
    std::vector<std::pair<std::string, double>> m_answers;  // ME1 v0.21.377: levels whose waiting event ran here, and when: their answer is still to come
    std::unordered_set<std::string> m_dupRan;               // v0.21.258: attached copies that ran here ("path up to the number|originator")
    static std::string DupKey(const std::string& path, const std::string& originator);   // "" = no attached copy
    bool Activate(Entry& e, uint32_t mask, const std::string& originatorPath, APawn* user, const char* why);
    void ForceOutputs(Entry& e, uint32_t mask, int32_t count);
    UObject* ObjectByPath(const std::string& path);
    UObject* ScanForPath(const std::string& path);
    std::unordered_map<std::string, UObject*> m_pathMemo;   // v0.21.254: this tick's ObjectByPath answers, nullptr = not here
    // v0.19.12 hub uses (PortKismetHub.cpp)
    bool HubActive() const;
    void HubTick(double now);
    // v0.20.28 (ME1 QA's 000632, Port Hanshan): talksOnly = in an ME1 mission only NPC talks (OnPlayerActivate, story) are sorted:
    // off here, a Use press asks the host, as in hubs; other uses keep the mission path (ClientReportUses)
    void HubClientTick(double now, bool talksOnly = false);
    bool HubKnownAmbient(Entry& e);
public:
    void NoteWheelConversation(UObject* conv);   // v0.20.51: PortTalk: this conversation showed a reply wheel here
    // v0.20.125 (ME1 galaxy-map control: a client pilot's landing asks the host): the host's own prompt ("Player N wants to <what>",
    // the accept/decline keys, 30 s) for something that isn't a Used event. False = busy (a prompt is open, or a scene plays):
    // `answer` isn't called. Else `answer(accepted, how)` runs once on the game thread (the keys, the time out, the player left).
    bool AskHostPlayer(uint8_t slot, const std::string& what, std::function<void(bool, const char*)> answer);
private:
    std::unordered_set<UObject*> m_wheelConvs;
    uint64_t m_wheelConvEpoch = 0;
    std::string HubConvSummary(Entry& e);   // v0.20.29: its chain's conversation ops and what we know of each   // v0.20.28: its chain starts a conversation this game has played as ambient
    void HubHostTick(double now);
    int HubGroupOf(Entry& e);
    void HubChainNext(UObject* op, std::vector<UObject*>& out);   // v0.19.15: an op's successors, into sub-sequences and remote events
    // v0.19.20 (ME2 WORKLIST_2026-10-29 item 2): a squadmate is named by the squad table ("talk to Jacob"); withTag adds its
    // tag for filter matching ("talk to Jacob hench_leading")
    std::string HubWhat(Entry& e, bool withTag = false) const;
    // v0.20.2: the live actor in our world the use is about; v0.20.4: allowHidden also takes one whose level is loaded, not shown
    AActor* HubTarget(const Entry& e, std::string* how = nullptr, bool allowHidden = false) const;
public:
    AActor* HubActorByTag(const std::string& tag, bool allowHidden = false) const;   // v0.20.3: the nearest live actor of our world with that tag
private:
    bool HubEventShown(const Entry& e, std::string* why) const;           // v0.20.4: false while the event's streaming level isn't shown
    void HubPawnCensus(const std::string& filter);                        // v0.20.4: `cooptest hub pawns`
    std::string m_hubCensusMap;                                           // v0.20.4: the census runs once per map at `hub list`
    double m_hubFiredMs = 0;                                              // v0.20.4: host: an accepted use fired; watch for its talk
    std::string m_hubFiredWhat;
    int m_hubFiredMode = -1;
    uint8_t m_hubAcceptedSlot = 0;                                        // v0.20.5: whose accepted use fired, and when
    double m_hubAcceptedMs = 0;
    mutable std::unordered_map<std::string, std::pair<AActor*, double>> m_hubTagActors;   // tag -> (actor or none, when looked up)
    void HubHostRequest(uint8_t slot, const KismetUseRequestPacket& p);
    void HubSendResult(uint8_t slot, uint8_t result, uint8_t group, uint32_t hash, const std::string& what);
    void HubHandleResult(const HubUseResultPacket& p);
    void HubRestore(const char* why);
    bool HubPress(Entry& e, const char* how);
    bool IsGalaxyUse(Entry& e);   // v0.19.152
    void HubAnswer(bool accept, const char* how);
    struct HubPromptState {
        bool open = false;
        uint8_t slot = 0;
        uint32_t hash = 0;
        std::string path, originator, what;
        double startMs = 0;
        double holdMs = 0;               // v0.19.15: how long it waits (30 s; `cooptest hub req ... hold <s>` for slow recipes)
        std::function<void(bool, const char*)> custom;   // v0.20.125: AskHostPlayer's answer (no Used event behind it)
    };
    HubPromptState m_hubPrompt;
    double m_hubPromptHoldMs = 0;        // v0.20.3: host: real requests' prompt length (`cooptest hub prompt <s>`; 0 = 30 s)
    double m_hubWaitMs = 0;              // v0.19.15: client: how long a request waits (35 s; longer for `cooptest hub press ... hold <s>`)
    bool m_hubAcceptDown = false, m_hubDeclineDown = false, m_hubUseDown = false;
    double m_hubUseDownMs = 0.0;   // v0.20.31: ME1 counts a tap (released within 0.35 s)
    int m_hubPressLogs = 0;        // v0.20.31: Use presses not sent, logged (capped per world)
    double m_hubNextSortMs = 0, m_hubNextGuardMs = 0;
    double m_hubWaitSinceMs = 0, m_hubAnswerUntilMs = 0;
    uint32_t m_hubWaitHash = 0;
    std::string m_hubWaitLine;
    bool m_hubWaiting = false;
    bool m_galaxyLocal = false;   // v0.20.119 (galaxy-map control R2): `cooptest hub galaxylocal on`: the galaxy map's uses are ours
    int m_hubBlockedCount = 0, m_hubLogs = 0;

    std::vector<Entry> m_events;
#if ME_GAME == 2
    static void OrderDamage(std::vector<Entry>& events);
#endif
    std::unordered_map<UObject*, size_t> m_byPtr;
    std::unordered_multimap<uint32_t, size_t> m_byHash;
    std::vector<PendingEvt> m_pending;
    std::vector<PendingAsk> m_hostAsks;   // v0.21.72
#if ME_GAME == 1
    struct HeldUse { std::string pkg, why; double startMs, untilMs; };
    std::vector<HeldUse> m_heldUses;      // v0.21.383: host: levels of players' uses, shown until their talk is over
#endif
    double m_hostAskNextMs = 0;
    UClass* m_seqEventClass = nullptr;
    uint64_t m_epoch = 0;
    int m_cursor = 0;
    double m_settleMs = 60.0;   // kOutputSettleMs, unless a probe changed it
    bool m_fullPass = false;
    bool m_watch = false;
    int m_sent = 0, m_applied = 0, m_logged = 0, m_problemLogs = 0;
    int m_touchBlocked = 0;
    double m_touchNextMs = 0;
    const void* m_touchPawn = nullptr;   // v0.21.370: the squadmate the player-only touches were last looked at for (compared, never read)
    int m_ownTouchLogs = 0;              // v0.21.370
    bool TouchesOff() const;
    void OwnTouchLog();
#if ME_GAME == 1
    double m_lastMissionMs = 0;   // v0.21.311 (ME1): the last tick this world counted as a mission
    double m_noSquadSinceMs = 0;   // v0.21.302: since when the host's mission events wait here while we have no mission squad
    int m_noSquadStage = 0;        // 1 = its touches applied, 2 = all of them
#endif
    std::unordered_map<std::string, double> m_lastPress;
    // v0.19.38 (me2-qa 000539): client: what our own personal use ran here (its linked ops, a conversation), 1.5 s and 6 s on
    struct OwnUseCheck { std::string path, ops; uint32_t mask = 0; double firedMs = 0; int step = 0; };
    OwnUseCheck m_ownUse;
    void OwnUseTick(double now);
    static std::string FiredOps(const Entry& e, uint32_t mask);
#if ME_GAME == 2
    struct ShutGate { std::string path; double firstMs = 0, nextTryMs = 0; };
    std::vector<ShutGate> m_shutGates;   // v0.21.250: client: the host's shut gates not found here yet
    void HostSendShutGates(const Entry& e, uint32_t mask, uint8_t slot);
    void ClientShutGates(double now);
#endif
};

} // namespace ME3Coop
