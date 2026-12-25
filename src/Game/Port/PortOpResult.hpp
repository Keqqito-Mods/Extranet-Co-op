#pragma once
// v0.19.121 (ME2 Code; census C for the ports, ME3 v0.18.92/93 KismetSync C2): random picks follow the host in missions.
// The op net (QA 000944) showed SeqAct_RandomSwitch running on each screen with its own numbers. ME2's census walk (8 Nov):
// of 246 RandomSwitch / BioSeqAct_SwitchWeighted ops most pick ambient matinees, but some pick combat (the gunships' hover
// matinees, factory respawns, spawn variations), the squad (Archangel's AddToParty), the varren fight's winner and a few
// conversations. The host sends the outputs each such op fired (KismetOpResult 0x62); a client's own copy of the op (same
// normalized path) takes them:
//   * BioSeqAct_SwitchWeighted picks in its script Activated: skipped here, given the host's outputs;
//   * SeqAct_RandomSwitch picks natively among its enabled links: for one run only the host's links stay enabled.
// Only classes whose policy in this game's level data (LevelData::PolicyOf) is send_result take part: ME1 has RandomSwitch so since
// v0.21.342 (Saren's reinforcements) and leaves BioSeqAct_SwitchWeighted local (gestures and ambients).
// v0.21.343 (ME1, 004011: 7 of 10 picks ran before the host's came, in a loop that draws again every 0.4 s): a client's switch with no
// host result yet fires nothing and waits; it is run again when the result comes, or decides for itself after kHoldMs.

#include <cstdint>
#include <string>
#include <unordered_map>
#include <unordered_set>
#include <vector>

#include "Network/PacketDefs.hpp"
#include "EngineBridge.hpp"

namespace ME3Coop {

class PortOpResult {
public:
    static PortOpResult& Get();
    void Initialize();                  // registers KismetOpResult
    void Tick();                        // game thread: restores RandomSwitch links disabled for one run
    void OnSessionEnded();
    bool OnActivating(UObject* op);     // client, before SequenceOp.Activated (PortHooks): false = skip it (the host's outputs set)
    void OnActivated(UObject* op);      // host, after SequenceOp.Activated (PortHooks::After): send the outputs it fired

private:
    PortOpResult() = default;
    int KindOf(UObject* op);            // 0 none, 1 script pick (skip, set outputs), 2 native pick (disable the other links)
    void OnResult(const KismetOpResultPacket& p);

    struct HostResult { uint32_t mask = 0; double ms = 0; };
    std::unordered_map<uint32_t, std::vector<HostResult>> m_results;   // normalized path hash -> host results, oldest first
    std::unordered_map<uint32_t, std::vector<double>> m_ownRuns;       // our runs that had no host result yet
    struct Restore { UObject* op = nullptr; uint64_t epoch = 0; std::vector<int> links; };
    std::vector<Restore> m_restore;
    void RestoreLinks();
#if ME_GAME == 1
    struct Held { UObject* op = nullptr; uint32_t hash = 0; uint64_t epoch = 0; double sinceMs = 0, releasedMs = 0; bool own = false; std::string path; };
    std::vector<Held> m_held;           // our runs that wait for the host's pick, oldest first
    std::unordered_set<uint32_t> m_hostSends;   // v0.21.345: client: the switches the host has sent a result for in this world
    int m_holdLogs = 0;
    void Hold(UObject* op, uint32_t hash, const std::string& path, double now);
    void HeldTick(double now);          // runs a held switch again: its result is here, or it waited long enough
#endif
    uint64_t m_epoch = 0;
    int m_sendLogs = 0, m_takeLogs = 0, m_missLogs = 0, m_recvLogs = 0;
    int m_sent = 0, m_taken = 0, m_missed = 0;
};

} // namespace ME3Coop
