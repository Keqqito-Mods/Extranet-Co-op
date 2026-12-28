#pragma once
#include <cstdint>
#include <deque>
#include <string>
#include <vector>

namespace ME3Coop {

// v0.21.205 (S3, the user's list of 26 Dec, first step: it only logs, nothing here changes what the game does). The host's world
// messages (Kismet events, op starts, check results, plot values) all go on CH_WORLD, reliable, so they arrive in the order they were
// sent. The order can still go wrong at both ends: the host sends an event only when its outputs are read (150 ms after it fired), and a
// client lets an event wait 500 ms and a start up to 1.5 s for its own Kismet, while a plot value counts at once (004331:
// Grunt's bool reached the client's check before the event that led to it ran). Game thread only.
class WorldOrder {
public:
    enum Kind : uint8_t { Event = 0, Start, Result, Plot, KindCount };
    static WorldOrder& Get();

    // Host: a message goes out for something that happened at happenedMs.
    void Sent(Kind kind, const std::string& name, double happenedMs);
    // Client: the message's number here. Applied: it changed our game now. Settle: those of this kind that no longer wait and weren't
    // applied (our own game had done it, or it was dropped) leave the list.
    uint32_t Arrived(Kind kind, const std::string& name);
    void Applied(uint32_t number);
    void Settle(Kind kind, const std::vector<uint32_t>& stillWaiting);
    void Tick(double now);     // the summary, once a minute

private:
    struct Msg { uint32_t number = 0; Kind kind = Event; std::string name; double ms = 0; int overtaken = 0; std::string by; };
    struct Out { Kind kind = Event; std::string name; double happenedMs = 0; };
    struct Stat { int count = 0, late = 0; double sumMs = 0, worstMs = 0; };
    void NewWorld();
    uint32_t m_next = 1;
    uint64_t m_epoch = 0;
    std::vector<Msg> m_waiting;       // client: arrived, not applied yet
    std::deque<Out> m_out;            // host: the last ones sent
    Stat m_in[KindCount], m_sent[KindCount];
    double m_summaryMs = 0;
    int m_logs = 0;                   // lines in this world
};

} // namespace ME3Coop
