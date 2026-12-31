#pragma once
// v0.19.0 PortPlot (ME1/ME2): plot variables follow the host during a session (ME3's PlotSync, protocol 421, on the
// ports' plain arrays: BioGlobalVariableTable BoolVariables/IntVariables/FloatVariables at 0x60/0x70/0x80).
//   Host:   once a second, the arrays are compared with the last copy; changed bools, ints and floats go out as
//           PlotDelta. A client that asks (PlotResyncRequest, after each load) gets every bool word and every int and
//           float that isn't 0.
//   Client: sets each value through the table's own setters (SetBool/SetInt/SetFloat), so the game sees the change.

#include <cstdint>
#include <map>
#include <string>
#include <vector>

#include "Network/PacketDefs.hpp"
#include "EngineBridge.hpp"

namespace ME3Coop {

class PortPlot {
public:
    static PortPlot& Get();
    void Initialize();
    void Tick();
    void OnSessionEnded();
    void ProbeInfo(const std::string& args);
    // v0.20.104 (ME1, the 8 Nov session's E1): client, at the host's launch: the host's plot changes wait while our own launch
    // chain runs (it checks the values the host's chain set ~1 s before). Each held value is dropped once our game has it too;
    // the rest is applied 3 s after the host's cinematic ended (10 s at least, 120 s at most) or at a new world.
    void HoldForLaunch();
#if ME_GAME == 1
    // v0.21.300 (ME1, the 19 Dec session's #7: P3's "charges remaining" didn't match): client: our own Kismet is about to run a chain
    // that the host ran too, and such a chain may add 1 to a plot int (Eden Prime's nDemoCharges, int 59) that the host also sends
    // as its new value. Host ints taken in the last 1.5 s are put back, and the host's ints wait 1 s, so the chain counts from the
    // value it should; then the host's values are applied.
    void OwnChainRuns();
    // v0.21.302 (ME1, me1-qa 003615: a client never got its Eden Prime squad and kept a black screen): with no mission squad here yet,
    // a host plot bool that guards a run-once chain in a mission level of this world (3549 "Pro10Loaded" guards the landing's
    // FirstTimeOnLevel, which sets up the squad and lifts the black screen) starts the launch hold, so our own chain runs first.
    // v0.21.304 (003619: a black screen through the whole landing-bay briefing): on the ship too while a scene runs (3495
    // "VehicleBayTriggerDone" guards the flyover that lifts the black screen the scene before it left).
    void HoldForLanding(const PlotDeltaPacket& p);
    // v0.21.306 (me1-qa 003624, the landing bay's 916): the host's talk sets bools as it plays (its entry 0 sets 5123, which its own
    // start reads); our own chain started the same talk 0.8 s later, found 5123 on and began at the next start, entry 9: a dead end,
    // and our drop ran 17 s before the host's. In a hub the host's bools wait until our copy of its talk has begun (8 s after the
    // talk's start at most, 15 s while our own cutscene still plays).
    // v0.21.359 (E4053-1, me1-qa 004163, 004064, 004055: no Saren talk on a client at Virmire): in a mission too. That talk (778) sets
    // 4275 as it begins, and its first start (entry 0, a dead end) needs 4275: the host's 1 s plot poll fell between its start and
    // ours in exactly the 3 runs of 9 without the talk. In a mission 3 s at most, 8 s around a cutscene of ours.
    void TalkHoldTick(double now);
#endif
    bool WaitForOurTalk(double now) const;   // ME2 v0.21.316 too

private:
    void HoldTick(double now);
    bool ApplyOne(uint8_t kind, int32_t index, int32_t value, bool have, const std::vector<uint32_t>& b,
                  const std::vector<int32_t>& i, const std::vector<int32_t>& f);
    PortPlot() = default;
    bool Read(std::vector<uint32_t>& bools, std::vector<int32_t>& ints, std::vector<int32_t>& floats);
    void HostTick(double now);
    void SendAll(uint8_t slot);
    void ApplyDelta(const PlotDeltaPacket& p);
    void ApplyWords(const PlotBoolWordsPacket& p);
    void SendEntries(uint8_t kind, const std::vector<PlotEntry>& entries, int slot);

    std::vector<uint32_t> m_bools;
    std::vector<int32_t> m_ints, m_floats;
    bool m_baselined = false;
    uint64_t m_epoch = 0;
    double m_lastPollMs = 0;
    uint64_t m_resyncEpoch = 0;          // client: the world we asked a resync for
    int m_applied = 0, m_sent = 0;
    struct Behind { PlotDeltaPacket pkt; double ms, clearMs; };   // v0.21.370: host values waiting for events that came before them
    std::vector<Behind> m_behind;
    int m_behindLogs = 0;
    void TakeDelta(const PlotDeltaPacket& p);
    // v0.21.414 (E4627-1, RUNT 004627, Kaidan's talk 1176): the host's line 354 is chosen while int 15 is 0 and sets it to 1 as it plays. The host was 5 s ahead;
    // the 1 came while our copy still spoke the reply before, so 354's condition failed here and it went to 380, the goodbye line. While our copy of the
    // host's talk is behind, the host's values wait, in their order, until it reaches the line the host was at when they came (30 s at most)
    struct LineHeld { PlotDeltaPacket pkt; double ms; int64_t place; bool told; };
    std::vector<LineHeld> m_lineHeld;
    int m_lineLogs = 0;
    // ME2 v0.21.316 (E172-1): the same queue takes what comes before our copy has begun (ME1: m_talkHeld, bools only)
    void LineHoldTick(double now, bool all);
    double m_ownSceneMs = -1e12, m_ownSceneCheckMs = -1e12;   // v0.21.359: a cutscene of ours was playing here then
    double m_diffSinceMs = 0;   // ME2 v0.21.316, host: changed values were first seen then, outside a talk
    void TakeDeltaNow(const PlotDeltaPacket& p);
    void BehindTick(double now, bool all);
    // v0.20.104: the launch hold (client)
    bool m_holding = false;
    double m_holdSinceMs = 0, m_holdCineMs = 0, m_holdCheckMs = 0;
    uint64_t m_holdEpoch = 0;
    std::map<uint64_t, int32_t> m_held;   // (kind << 32 | index) -> the host's newest value
    int m_heldTotal = 0, m_heldOurs = 0;
    bool m_holdOwnScene = false;          // v0.21.304 (ME1): the hold waits for our own cutscene and black screen too
#if ME_GAME == 1
    struct TookInt { int32_t index, old, value; double ms; };   // v0.21.300: host ints we applied lately, with what was there
    std::vector<TookInt> m_tookInts;
    std::map<int32_t, int32_t> m_lateInts;
    double m_lateIntsUntilMs = 0;
    void LateIntsTick(double now);
    std::map<int32_t, int32_t> m_talkHeld;   // v0.21.306: bool index -> the host's newest value
    double m_talkHeldSinceMs = 0;
#endif
};

} // namespace ME3Coop
