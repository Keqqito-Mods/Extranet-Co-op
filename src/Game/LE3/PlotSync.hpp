#pragma once
// PlotSync: plot variables follow the host during a session (v0.9.0, HANDOFF_v081_and_beyond stage 5.3).
//
// Before, plot state only reached clients through the host's saves, so client-side Kismet that checks
// plot state (conversation branches, doors, squad presence) could take other branches mid-mission.
// The plot table (BioWorldInfo.GetGlobalVariables -> BioGlobalVariableTable) changes inside native
// code, so the host polls it twice a second: BoolVariables is a bit array of ints (diffed word by
// word); Int/FloatVariables are TMaps whose element array is read as {key, value} pairs and every
// changed pair confirmed with GetInt/GetFloat (free slots hold junk). Changes go out as PlotDelta;
// clients apply them with SetBool/SetInt/SetFloat (no achievements, no additional processing: the host
// already did that). A client that has just loaded a save asks for the whole table (PlotResyncRequest:
// bool words + every confirmed int/float). Game thread only.

#include <string>
#include <unordered_map>
#include <unordered_set>
#include <vector>

#include "Network/PacketDefs.hpp"
#include "EngineBridge.hpp"

namespace ME3Coop {

class PlotSync {
public:
    static PlotSync& Get();
    void Initialize();
    void Tick();
    void ProbeGateHold(const std::string& args);   // v0.21.151: gatehold [on|off]
    void ReleaseGates(const std::string& opPath);  // v0.21.150: this op's level: its held bools go in now (its gates close)
    void OnSessionEnded();
    void ProbeStatus();                            // plotsync: table sizes, sent/applied counts
    void ProbeSet(const std::string& args);        // plotset bool|int|float <index> <value>: change our own table (host test)
    void ProbeWatch(const std::string& args);      // plotwatch [seconds]: log every local plot change (shop research)
    // v0.18.2 (P6.2, safety net for a client's local hub use): BeginGuard snapshots our table; EndGuard sets back every
    // value our own game changed since (values the host changed meanwhile are left alone) and describes them.
    void BeginGuard();
    bool Guarding() const { return m_guard; }
    std::vector<std::string> EndGuard();
    UObject* PlotTable() { return Table(); }       // v0.18.128 (GalaxyHelm: the ship's place on the galaxy map, ints/floats)

private:
    PlotSync() = default;
    UObject* Table();
    void HostPoll(bool force);
    void SendFull(uint8_t slot);
    void ReadMap(UObject* table, size_t offset, std::unordered_map<int32_t, int32_t>& out);
    bool Confirm(UObject* table, uint8_t kind, int32_t index, int32_t value);
    void Flush(uint8_t kind, std::vector<PlotEntry>& entries, uint8_t toSlot);
    // v0.21.249 (E172-1): host: changes found, not sent yet, so that the events and op starts that led to them go out first
    struct OutChange { uint8_t kind; std::vector<PlotEntry> entries; double foundMs; };
    std::vector<OutChange> m_outChanges;
    void SendChanges(double now, bool all);
    void Apply(const PlotDeltaPacket& p);
    // v0.21.274 (N5): the host's values that wait for our copy of its talk; place: the host's line when they came (-1: not taken yet)
    struct LineHeld { PlotDeltaPacket pkt; double ms; int64_t place; bool told; };
    std::vector<LineHeld> m_lineHeld;
    uint64_t m_lineEpoch = 0;
    int m_lineLogs = 0;
    void LineHoldTick(double now, bool all);
    void ApplyNow(const PlotDeltaPacket& p);
    void ApplyWords(const PlotBoolWordsPacket& p);

    // v0.21.150 (me3-qa 003805, Leviathan's dive): the host's run-once gate (REF_Save_Actions) sets its plot bool as it runs; when that
    // bool reached us before our own copy of the gate asked, ours answered "has run before" and its chain (our Atlas, the fade back
    // from black) never ran. Such a bool waits until our own gate has set it, 5 s after its level shows here at most (15 s in all).
    struct GateHeld { int32_t index; std::string level, target; double sinceMs, shownMs; uint32_t order = 0; };   // order: WorldOrder (v0.21.206)
    std::vector<GateHeld> m_gateHeld;
    bool m_gateHoldOn = true;                      // v0.21.151: PlotSync.cpp kGateHoldDefault
    uint64_t m_gateEpoch = 0;
    bool HoldForGate(int32_t index);
    // v0.21.247 (E172-1): host bools that came while the host's start of a talk still waited here, in their order
    struct TalkHeld { int32_t index; int32_t value; double sinceMs; };
    std::vector<TalkHeld> m_talkHeld;
    double m_talkWaitSeenMs = 0;                   // such a start last waited then
    uint64_t m_talkEpoch = 0;
    int m_talkHoldLogs = 0;
    bool HoldForTalk(int32_t index, int32_t value);
    void TalkTick(double now);
    void GateTick(double now);

    // Host baseline (re-taken on every new world).
    std::vector<uint32_t> m_words;
    std::unordered_map<int32_t, int32_t> m_ints, m_floats;
    bool m_haveBaseline = false;
    uint64_t m_epoch = 0;
    double m_nextPollMs = 0;
    // Client: one resync per world, once it has settled.
    uint64_t m_resyncEpoch = 0;
    double m_settledSinceMs = 0;
    uint32_t m_sent = 0, m_applied = 0, m_rejected = 0;
    double m_watchUntilMs = 0, m_watchNextMs = 0;   // plotwatch
    std::vector<uint32_t> m_watchWords;
    std::unordered_map<int32_t, int32_t> m_watchInts, m_watchFloats;
    void WatchTick(double now);
    bool m_guard = false;                          // v0.18.2
    std::vector<uint32_t> m_guardWords;
    std::unordered_map<int32_t, int32_t> m_guardInts, m_guardFloats;
    std::unordered_set<int64_t> m_guardHost;       // (kind << 32) | index the host changed while guarding (bool words: kind 9)
};

} // namespace ME3Coop
