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
    UObject* m_catchConv = nullptr;
    int m_catchSkips = 0;
    double m_catchNextMs = 0, m_catchSinceMs = 0;
    bool m_catchLongLogged = false;
    std::string m_catchLastHow;
    void CatchUpTick(double now);
    int32_t m_voteResRef = 0, m_voteEntry = -1;
    double m_voteStartMs = 0;
    bool m_voteDone = false;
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
