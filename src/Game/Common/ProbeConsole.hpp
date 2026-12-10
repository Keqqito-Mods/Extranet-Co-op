#pragma once
#include <deque>
#include <string>
#include <vector>
// v0.16.0 (ME1/ME2 port, step 2): the automation command file, shared by every game. Every 500 ms the game
// thread looks for Logs\<Mod>.probe.txt (next to <Mod>.log), renames it to <Mod>.probe.done.txt, and hands each
// line (blank lines and # comments skipped) to the game layer's interpreter, GameLayer::RunProbeCommand.
// (Moved out of ME3's BodyProbe, which keeps the ME3 commands.)
// v0.18.22b (overnight Track 4.1: W20-3 needs two host loads a second or two apart, and each watcher step takes 6-9 s): a
// line `after <ms> <command>` runs <command> that many ms after the file was read (checked every tick, so to ~16 ms).
// v0.19.48 (ME2 QA, 000621): ` ;; ` separates several commands on one line, each run as if on its own line.
// v0.21.28 (ME2, automation item 3, docs/COORDINATOR/AUTOMATION_PLAN.md): the file's commands go through a queue, so a recipe
// can wait on events instead of watcher step times:
//   `waitfor log <text> <seconds 1-600> [orstop]`: the following commands wait until a log line containing <text> (case-sensitive,
//       quotes optional) is written, by any thread; lines from the command just before it count too. Logs
//       `WAITFOR OK <text> after <s> s: <line>` or `WAITFOR TIMEOUT <text> after <s> s`; on a timeout `orstop` drops the rest.
//   `wait <ms>`: the following commands wait that long (`after` doesn't hold the queue; `wait` does).
// Without either, every command of a file runs in the tick it is read, as before. A file read while the queue is waiting is
// added to its end. `ProbeConsole: queue done` is logged when a queue that waited has run out.

namespace ME3Coop {

class ProbeConsole {
public:
    static ProbeConsole& Get();
    void Tick();                                    // game thread

private:
    double m_nextPollMs = 0;
    struct Later { double atMs; std::string command; };
    std::vector<Later> m_later;
    // ME2 v0.21.28 (automation item 3)
    void Dispatch(const std::string& cmd, double now);
    void RunQueue(double now);
    std::deque<std::string> m_queue;
    enum class WaitKind { None, Log, Time };
    WaitKind m_wait = WaitKind::None;
    std::string m_waitText;
    double m_waitStartMs = 0, m_waitUntilMs = 0;
    bool m_waitOrStop = false, m_queueWaited = false;
    double m_lastReadMs = -1e12;           // when the last probe file was read
    unsigned long long m_lastCmdSeq = 0;   // the log tap's line count when the last command started
};

} // namespace ME3Coop
