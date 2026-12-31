#pragma once
// v0.19.0 PortTalk (ME1/ME2): conversations follow the host (ME3's DialogueChoice path, protocol 404/405).
//   Host:   polls the current conversation (BioWorldInfo.m_oCurrentConversation; neither game has a controller). When its
//           selected reply changes, the pick goes out as DialogueChoice (kind 0: the reply list index, with the
//           conversation's resref and entry).
//   Client: its own wheel picks are swallowed in the ProcessEvent detour (SFXGameModeConversation.SelectResponse,
//           PortHooks); when its copy of the conversation shows the same entry's wheel, it queues the host's pick with
//           BioConversation.QueueReply (RESEARCH_LE2 E3: it plays on like a pick).
// ME2's paragon/renegade interrupts: the host's bActivated going up is sent (kind 1); a client takes it with
// SelectInterruption() once its own window for that conversation opens. ME1 has no interrupts.
// Dialogue voting (ME3's v0.10.0 design, on by default as ME3's v0.18.2): while the host's wheel is up the host sends
// it (DialogueStateSync: each reply's wheel text, which ones can be picked, the seconds left); clients vote with 1-6
// while their game is in conversation mode (Ctrl+1..6 otherwise, or for a digit a mod key uses) (DialogueVote); after
// the vote seconds a strict majority is queued on the host's wheel (QueueReply), whose pick then goes out as above.
// The host can pick any time. The index is the wheel's reply index throughout (GetReplyParaphraseText/QueueReply).

#include <cstdint>
#include <deque>
#include <string>
#include <vector>

#include "Network/PacketDefs.hpp"
#include "EngineBridge.hpp"

namespace ME3Coop {

namespace PortGame { struct ConvState; }

class PortTalk {
public:
    static PortTalk& Get();
    void Initialize();
    void Tick();
    void OnSessionEnded();
    void ProbeInfo();
    // v0.21.53: `cooptalk endstale`: end the conversation running here now the way a stale copy is ended (ME1 QA: Runt's copies keep pace)
    void ProbeEndStale();
    void FillSnapshot(struct GameSnapshot& s) const;
    // v0.19.134 (ME1 session 8 Nov, item 3; ME3 v0.18.82): our copy of the host's conversation still runs after the host's ended
    // (it waits for picks that never come). PortSquad doesn't take our squadmate back meanwhile (re-possessing with it open crashed
    // ME1, +0xc856f6); EndStaleCopyTick ends it.
    bool StaleHostTalkHere() const { return m_staleSinceMs > 0; }
    // v0.21.230 (ME1; me1-qa 002720): the conversation the host's state names (client): our copy of it plays when resRef matches
    bool HostTalkIs(int32_t resRef) const { return resRef != 0 && m_state.active && m_state.conversationResRef == resRef; }
    bool HostTalkActive() const { return m_state.active != 0; }   // v0.21.289 (client)
    std::string PrimeStartLE2(void* startConversationOp, double now);   // v0.21.308 (ME2, client)
    // v0.21.414 (E4627-1; ME2 v0.21.316): client: does our copy of the host's running talk run here; the host's place in it now; is our copy short of that place?
    bool TalkCopyRuns();
    int64_t HostTalkPlace() const { return m_trailBase + static_cast<int64_t>(m_hostTrail.size()) - 1; }
    bool CopyShortOf(int64_t place);
    double HostTalkForMs(double now) const { return m_state.active && m_hostTalkSinceMs > 0 ? now - m_hostTalkSinceMs : -1.0; }   // v0.21.306 (client)
    // v0.21.289 (ME1, DECISIONS bc8cb9c4): host: our picks in the running talk `resRef` sent again to one player whose copy starts
    // late (PortScenes::HostLiveTalkTick); returns how many
    int ResendTalkTo(uint8_t slot, int32_t resRef);
    // v0.21.292 (me1-qa 003565): host: a player that came back into our talk while our wheel waits after a vote that closed with no
    // result gets that vote opened again, once per wheel; returns whether it was
    bool ReopenVoteFor(uint8_t slot, int32_t resRef, double now);
    void HandleVote(uint8_t slot, const DialogueVotePacket& p);   // host (also the probe's injected votes)
    bool OpenVote(int32_t& resRef, int32_t& entry) const;          // host: the wheel being voted on now
    // v0.20.8 (ME1 WORKLIST_2026-10-31 item 1, a test tool): a real client votes for reply n (1-based) on the host's open
    // vote, as its key would; with arm, at the next vote that opens instead (once). Returns what it did, for the probe.
    std::string ClientProbeVote(int reply, bool arm);
    void OnConvHandlerUpdated(UObject* handler);   // v0.20.57 (ME1 review O4): after the wheel's Update; game thread

private:
    PortTalk() = default;
    void HostTick();
    void ClientTick(double now);
    bool VotingOn() const;
    unsigned PlainVoteDigits() const;
    void HostVoteTick(const PortGame::ConvState* c, double now);
    void ClientVoteTick();
    bool SendMyVote(int index, const char* how);   // client: index 0-based, on m_state's open vote
    struct Pending { DialogueChoicePacket p; double atMs; bool seen = false; };   // seen: that conversation plays here
    std::deque<Pending> m_pending;
    std::vector<DialogueChoicePacket> m_history;   // v0.21.287: the host's picks in its current talk (catch-up for a wheel left waiting)
    int32_t m_historyResRef = 0, m_wheelWaitResRef = 0, m_wheelWaitEntry = -1;
    double m_wheelWaitMs = 0;
    // v0.21.289 (ME1, DECISIONS bc8cb9c4): host: the picks sent in our running talk; client: our copy of the host's talk that started
    // late (its lines before the host's are skipped, its wheels answered from the host's picks) and since when the host's talk runs
    std::vector<DialogueChoicePacket> m_hostPicks;
    int32_t m_hostPicksResRef = 0;
    UObject* m_lateConv = nullptr; UObject* m_lateSeenConv = nullptr;
    int32_t m_lateSeenRes = 0, m_lateWheelEntry = -1, m_hostTalkSinceRes = 0;
    int m_lateSkips = 0, m_lateWheels = 0;
    // v0.21.300 (ME1): the newest host pick we had when the host came to its current entry; an older pick for that entry is of an earlier
    // visit (DropOldPicks)
    int32_t m_seqSeen = -1, m_seqAtHostEntry = -1;
    void DropOldPicks(int32_t resRef, int32_t entry);
public:
    // ME1 v0.21.301: before our copy of the host's talk is started by `op`: it begins at the host's line (what was done, or empty)
    std::string PrimeStart(UObject* op, double now);
private:
    struct StartPrime { UObject* conv = nullptr; int32_t resRef = 0, entry = -1, oldStart = -1, oldFunc = -1, oldParam = -1; uint32_t oldFire = 0; void* startData = nullptr; void* entryData = nullptr; double atMs = 0; };
    StartPrime m_prime;
    void PrimeRestore(const char* why);
    void PrimeTick(double now);
    int32_t m_lateLoggedEntry = -1;   // v0.21.299: the wheel entry last logged by LateCopyTick
    double m_lateNextMs = 0, m_lateWheelMs = 0, m_lateSinceMs = 0, m_hostTalkSinceMs = 0;
    void LateCopyTick(double now);
    UObject* m_quickConv = nullptr;   // v0.21.295 (ME1): our copy of the host's talk that just started, read again if it ends within 3 s
    double m_quickSinceMs = 0;
    std::string m_quickStart;
    double m_dropPicksUntilMs = 0;   // v0.20.51: after our squadmate was given back, the host's late picks aren't played
public:
    void DropHostPicks(const char* why);   // client (v0.20.51): our squadmate is ours again: no host pick answers our wheel for 5 s
private:
    int32_t m_notHereResRef = 0;              // v0.19.8 (E3.3): the last host conversation logged as not playing here
    // host
    const void* m_lastConv = nullptr;
    int32_t m_lastEntry = -1, m_lastSelected = -1;
    bool m_lastActivated = false;             // ME2: the interrupt was taken (bActivated) at the last look
    uint16_t m_seq = 0;
    // client
    uint32_t m_swallowedSeen = 0;
    // v0.20.57 (ME1): the wheel we decided on (hid or kept) since the game last filled it; the conversation last logged
    const void* m_wheelDecidedOn = nullptr;
    UObject* m_wheelHiddenOn = nullptr;   // v0.21.287 (ME1): the handler whose filled wheel we hid, until our wheel is ours again
    int32_t m_wheelLoggedResRef = 0;
    double m_swallowLogMs = 0;
    int m_applied = 0;
    // voting. Host: the open wheel, its lines (read once per wheel) and each player's vote; the last state sent.
    // Client: the host's last state and our vote on it.
    DialogueStatePacket m_state{};
    double m_stateMs = 0;
    // v0.19.68b (ME2; ME3 v0.18.8 R2 / v0.18.22 S7 / v0.18.34 H7 back-port): the host's path through its conversation (one entry per
    // state change) and our catch-up when our copy of the talk runs 3 or more of its lines behind
    std::vector<int32_t> m_hostTrail;
    // v0.21.414 (ME2 v0.21.316): places in the host's trail counted over all its talks (m_trailBase + the index), and the one our copy has reached
    int64_t m_trailBase = 0, m_copyAt = -1;
    void* m_copyConv = nullptr;
    int32_t m_copyEntry = -1;
    bool m_copyFound = false;
    int32_t m_trailResRef = 0;
    void EndStaleCopyTick(double now);       // v0.19.134
    bool OwnTalkHere(double now);            // ME1 v0.21.6: a hub conversation of ours the host isn't in (our own picks)
    int32_t m_ownTalkResRef = 0;
    double m_ownTalkSinceMs = 0;
    int32_t m_lastHostResRef = 0;
    double m_lastHostTalkMs = 0, m_staleSinceMs = 0;
    bool m_hostTalkSeen = false;   // v0.21.34: the host's talk state was active last tick
    void OrphanTalkTick(double now);
    bool PrevHostCopyTick(double now);
    void DisplacedCopyTick(double now);
    void LeftoverTick(double now, bool hostTalk);   // v0.21.39 (ME2, me2-qa 001964)
    double m_leftoverFromMs = 0, m_leftoverQuietMs = 0;   // v0.21.41: when no conversation ran here any more
    void ExpectNoLeftoverTick(double now, bool hostTalk);   // ME2 v0.21.54: COOP_EXPECT V234.staletalk
    double m_expectEndMs = 0;    // v0.21.54: when the host's last conversation ended (0: not armed)
    int32_t m_expectResRef = 0;  // v0.21.54: that conversation
    int m_leftoverTries = 0;
    void OpenWheelTick(const PortGame::ConvState* c, double now);   // ME2 v0.21.60: COOP_EXPECT V260.hostwheel (host)
    UObject* m_openWheelConv = nullptr;
    int32_t m_openWheelEntry = -1;
    double m_openWheelSinceMs = 0;
    bool m_openWheelFlagged = false;
    double m_lastMenuMs = 0;              // v0.21.56 (me2-qa 002099): our game mode was a GUI screen last at
    bool m_leftoverOursLogged = false;    // v0.21.56: the "left alone, a cinematic of ours" line, once per host talk
    bool LeftoverWindowOver(double now, double fromMs) const;   // v0.21.56: 60 s from the later of fromMs and m_lastMenuMs (10 min cap)
    int m_staleDiag = 0;                  // v0.21.38: stale-check lines after this host talk's end
    double m_staleDiagMs = 0, m_staleWheelSinceMs = 0;   // v0.21.37 (ME2, me2-qa 001945)
    UObject* m_hostCopyConv = nullptr;
    int32_t m_hostCopyResRef = 0;
    uint64_t m_hostCopyEpoch = 0;
    double m_hostCopyLeftMs = 0;   // v0.21.36 (ME2 and ME1, me2-qa 001940)
    bool m_hostCopyHeldLogged = false;   // ME2 v0.21.135 (003190): held while a cutscene plays
    int32_t m_hostCurResRef = 0, m_hostPrevResRef = 0;
    double m_hostPrevEndMs = 0;   // v0.21.34 (ME2, me2-qa 001925/001932)
    UObject* m_orphanConv = nullptr;
    int32_t m_orphanEntry = -1;
    double m_orphanSinceMs = 0, m_hostQuietSinceMs = 0;
    bool m_otherLogged = false;   // v0.21.33 (me2-qa 001925): EndStaleCopyTick's "another conversation runs here" line, once per host talk
    int m_staleLogs = 0;
    // ME1 v0.21.52 (23 Nov session, B8 crash / B1 / A7): the copy's progress while it outlives the host's talk; forced only
    // once it has stood still (same entry, same pick) for kStaleStillMs.
    int32_t m_staleEntry = -2, m_staleSelected = -2;
    double m_staleMovedMs = 0;
    UObject* m_staleSkipConv = nullptr;   // v0.21.180 (ME2): the stale copy SkipNode was tried on, and how often
    int m_staleSkips = 0;
    UObject* m_catchConv = nullptr;
    int32_t m_catchEntry = -1;   // ME1 v0.21.397: the line of ours m_catchSkips counts for
    int m_catchSkips = 0;
    double m_catchNextMs = 0, m_catchSinceMs = 0;
    bool m_catchLongLogged = false;
    std::string m_catchLastHow;
    void CatchUpTick(double now);
    // ME2 v0.21.133 (me2-qa 003169: Jack's loyalty, the host played Jacob's variant of a line, the client Miranda's): a line of our
    // copy of the host's conversation that never shows in the host's path is logged (COOP_EXPECT N3169.talkline), at most 5 a talk
    void EntryCompareTick(double now);
    UObject* m_cmpConv = nullptr;
    int32_t m_cmpEntry = -1;
    double m_cmpSinceMs = 0;
    bool m_cmpChecked = false;
    std::string m_cmpSpeaker;
    int m_cmpLogs = 0;
#if ME_GAME == 1
    struct EarlyLine { int32_t resRef = 0, entry = -1; std::string speaker; double sinceMs = 0; };
    std::vector<EarlyLine> m_cmpEarly;   // v0.21.406: lines of ours that ended within 4 s: judged once the host has had those 4 s
#endif
    int32_t m_voteResRef = 0, m_voteEntry = -1;
    double m_voteStartMs = 0;
    uint8_t m_voteWaitMask = 0;      // host, v0.21.280: the vote is open and has no votes: the players in the scene (bit = slot)
    double m_voteLevelMs = -1e9;     // host, v0.21.280: when the wheel last changed only its level (ME1's Investigate submenu)
    double m_levelSeenMs = -1e9;     // client: when we saw it
    double m_voteLateStartMs = -1;   // v0.21.278: the m_voteStartMs of the vote whose "stays open" line is written
    double m_voteGraceMs = -1;       // v0.21.278: the time was up and a vote was in, since then (-1: not yet)
    bool m_voteDone = false;
    bool m_voteNoResult = false; int32_t m_voteReopenRes = 0, m_voteReopenEntry = -1;   // v0.21.292
    UObject* m_wheelSeenConv = nullptr; int32_t m_wheelSeenEntry = -1; double m_wheelSeenMs = 0;   // v0.21.384: the same without waiting for a pick
    UObject* m_wheelUpConv = nullptr; int32_t m_wheelUpEntry = -1; double m_wheelUpMs = 0;   // v0.21.293: when our wheel came up
    bool m_voteUnwatched = false;   // v0.20.31 (ME1): this wheel's hub talk went to no player: no vote
    bool m_voteDeciding = false;    // v0.20.32 (ME1): a hub wheel waits for PortScenes to decide who watches
    std::string m_voteLines;        // v0.20.32: the wheel's lines for the late open line
    uint8_t m_voteCount = 0;
    uint16_t m_voteMask = 0;          // protocol 502: up to 16 replies (bit i = reply i)
    char m_voteText[kMaxDialogueReplies][80] = {};
    int m_votes[kMaxPlayers] = {};
    int m_myVote = -1;
    int32_t m_myVoteResRef = 0, m_myVoteEntry = -1;
    uint16_t m_myVoteMask = 0;                // ME1 v0.21.204 (E2447-1): the wheel level our vote was for
    uint32_t m_voteKeysDown = 0;
    int m_armedVote = -1;                     // v0.20.8: the probe's armed vote (0-based), sent at the next open vote
    // v0.20.134 (ME1, 8 Nov session B1): the host's wheel handler, for its Investigate submenu state; the vote follows the wheel's level
    int m_voteSub = -1;                       // the wheel level the vote was built for: 0 top, 1 ME1's Investigate submenu
    UObject* m_hostConvHandler = nullptr;
    int32_t m_hostConvHandlerIdx = -1;
    double m_handlerScanMs = 0;
    bool m_handlerMissLogged = false;
    int m_handlerMisses = 0;              // v0.20.136: scans in a row that found no handler
    double m_handlerMissCountMs = 0;
    UObject* HostConvHandler(double now);
    int m_voteInvEntry = -1;              // v0.21.12 (A6): the reply index shown as the box's "Investigate" entry (top level, 2+ questions)
    int m_voteReturnEntry = -1;           // v0.21.32 (17 Nov A6/B1): the box's "Return" entry in the submenu (after the replies)
    std::string LeaveInvestigateSubMenu(double now);
    std::string OpenInvestigateSubMenu(double now);
};

} // namespace ME3Coop
