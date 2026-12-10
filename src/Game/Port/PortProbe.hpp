#pragma once
// v0.19.0 PortProbe (ME1/ME2): the co-op commands of the command file (Logs\<Mod>.probe.txt), as ME3's BodyProbe has
// them: host, join, leave, netstatus, sim, inject, claim, chat, ping, getsave, coop (every module's state). Any other
// command goes to the game's Stage 1 probes (src/Game/<game>/Stage1Probe.cpp, "help").

#include <cstdint>
#include <string>

namespace ME3Coop {

class PortProbe {
public:
    static PortProbe& Get();
    void Run(const std::string& line);
    void Tick();                             // cooptest feed / hostdown: the simulated host's packets over time

private:
    PortProbe() = default;
    void RunTest(const std::string& arg);   // cooptest ...
    void InjectSnapshot(float pct, bool quiet);
    void InjectHostVitals(bool downed, double secondsLeft);
    double m_hostDownUntilMs = 0, m_hostDownNextMs = 0;   // cooptest hostdown (R5): the host's vitals, downed, 1 a second
    double m_feedUntilMs = 0, m_feedNextMs = 0;
    float m_feedPct = 100.0f;
    // cooptest ghost (R1.4): a host enemy that doesn't exist here, added to the feed's snapshots
    uint32_t m_ghostId = 0;
    float m_ghostPos[3] = {};
    int32_t m_ghostYaw = 0;
    // cooptest spot mark / goto mark (v0.19.11, Cowork's v0.19.9 note 3 for P4-7): a spot of Shepard's to come back to
    bool m_markSet = false;
    float m_markPos[3] = {};
    int32_t m_markYaw = 0;
    std::string m_markMap;
    // cooptest hostscene (v0.19.11, Track 3 item 8; sim client): the host's cutscene camera, 20 a second
    double m_sceneUntilMs = 0, m_sceneNextMs = 0;
    float m_scenePos[3] = {};
    int32_t m_scenePitch = 0, m_sceneYaw = 0;
    float m_sceneFov = 70.0f;
    bool m_sceneBlack = false;
    void InjectHostScene(bool on);
};

} // namespace ME3Coop
