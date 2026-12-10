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
    // v0.20.104: the launch hold (client)
    bool m_holding = false;
    double m_holdSinceMs = 0, m_holdCineMs = 0, m_holdCheckMs = 0;
    uint64_t m_holdEpoch = 0;
    std::map<uint64_t, int32_t> m_held;   // (kind << 32 | index) -> the host's newest value
    int m_heldTotal = 0, m_heldOurs = 0;
};

} // namespace ME3Coop
