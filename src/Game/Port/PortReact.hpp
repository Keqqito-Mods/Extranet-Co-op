#pragma once
// v0.20.23 PortReact (ME1 first; ME1 QA's 000599): host enemies' hit reactions on the clients' copies.
//
// A client's copy of a host pawn is a puppet (AI off) whose health follows the host's; nothing hurts it there, so it
// never flinches. 000599's traces: on the host a hit runs BioPawn.TakeDamage -> (script) BioPawnBehavior.ProxyTakeDamage
// -> PlayDamageAnim, which raises m_bPlayDamageAnim with a direction and a size that the anim tree's
// BioAnimNodeBlendByDamage plays; on the client's copy none of it ran.
//
// Host:   the detour sees the game's hit event (ReactSupport::hitEvent, ME1 "TakeDamage") before and after it runs; if
//         the call raised the pawn's reaction flag (ReactSupport::pending was down before, `read` gives the reaction), a
//         host-authoritative pawn's reaction goes to every client as ME3's EnemyReaction {net id, code} (one per pawn per
//         200 ms). The code is the game layer's (ME1: the hit's direction in 32 steps and its size in 8).
// Client: the copy with that id (never the pawn we control) plays it (ReactSupport::play); half a second later the log
//         says whether its anim tree took it (the flag went down) or not.
// A game with no ReactSupport resolves no name and sends nothing.
// v0.19.73 ME2 (ReactSupport::pollHost): a reaction is SFXAI_Core.CurrentCustomAction (a damage reaction started by
//         BioPawn.PlayAnimatedReaction); the host polls its pawns for a new one and sends its index (EAICustomAction: the
//         same meaning in every class); the client's copy plays it through PlayAnimatedReaction.

#include <cstdint>
#include <string>
#include <vector>

#include "Network/PacketDefs.hpp"
#include "EngineBridge.hpp"

namespace ME3Coop {

namespace PortGame {
struct ReactSupport {
    const char* hitEvent;                                                    // the event the hit runs in ("TakeDamage")
    bool (*pending)(APawn* pawn);                                            // its reaction flag is up now
    bool (*read)(APawn* pawn, const void* hitParms, uint8_t& code, std::string& what);   // the reaction the hit started
    bool (*play)(APawn* copy, uint8_t code, std::string& what);             // play it on a copy
    // v0.20.24: start the game's own reaction to `damage` pushed along `momentum` (a client's reported hit on the host's
    // pawn); null: not supported
    bool (*apply)(APawn* pawn, float damage, const FVector& momentum, std::string& what) = nullptr;
    // v0.20.27 (000619): the hit event's damage and who caused it, for the client's line about hits on its copies; null: none
    void (*describe)(const void* hitParms, std::string& what) = nullptr;
    // v0.19.134 (the 8 Nov ME1 session's item 5: 95 "no drop" hits against 5 reports): the hit event's damage and the controller
    // (or pawn) that caused it. A client whose hit on a host copy moves no health or shields there reports that damage to the host
    // itself (PortReact::OnCopyHit). Null: hits are reported only by the drop they make (ME2).
    bool (*hitDamage)(const void* hitParms, float& damage, UObject*& instigator) = nullptr;
    // v0.19.73 (ME2, P6-8: its reactions are the AI's custom actions, started inside script calls): the host finds new
    // reactions by polling `pending`/`read` on its pawns every 50 ms instead of around the hit event (which then only counts)
    bool pollHost = false;
    // false: a played reaction isn't watched for its flag going down (ME2's flag is the action itself, up while it plays)
    bool watchTaken = true;
};
const ReactSupport* GetReactSupport();
void RegisterReactSupport(const ReactSupport* support);
}

class PortReact {
public:
    static PortReact& Get();
    void Initialize();
    void Tick();
    void OnSessionEnded();
    void OnHitBefore(UObject* object);                    // the detour (game thread)
    void OnHitAfter(UObject* object, const void* parms);  // the detour (game thread)
    // v0.20.24 (host): a client's damage report hit `victim` (not lethal): its reaction here, and to every other client
    void OnReportedHit(APawn* victim, APawn* from, float damage, uint8_t reporterSlot);
    void Probe(const std::string& args);                  // cooptest react [<pawn> [code]]
    struct Stats { uint32_t polled = 0, hits = 0, reported = 0, sent = 0, played = 0, refused = 0, taken = 0, notTaken = 0, replaced = 0,
                   copyHits = 0, copyHitsDropped = 0, copyHitsReported = 0; };
    Stats GetStats() const { return m_stats; }

private:
    PortReact() = default;
    void Handle(const EnemyReactionPacket& p);
    void Send(APawn* pawn, uint8_t code, const std::string& what, uint8_t except);
    void Play(APawn* copy, uint8_t code, const char* why);
    struct Before;
    void OnCopyHit(APawn* pawn, const Before& before, const void* parms);   // v0.20.27 (client)

    bool m_resolved = false;
    double m_nextResolveMs = 0;
    uint64_t m_epoch = 0;
    struct Before { UObject* pawn; bool pending; float health; float shields; };   // health/shields: client only
    std::vector<Before> m_before;                          // nested hit events (the detour can re-enter)
    struct LastSent { APawn* pawn; double ms; };
    std::vector<LastSent> m_lastSent;
    struct Polled { APawn* pawn; uint8_t code; bool seen; };
    std::vector<Polled> m_polled;                          // host, pollHost: each pawn's reaction at the last poll
    double m_nextPollMs = 0;
    void PollTick(const PortGame::ReactSupport* rs, double now);
    struct Watch { APawn* copy; double atMs; uint8_t code; };
    std::vector<Watch> m_watch;                            // client: did the copy's anim tree take it?
    int m_logged = 0;
    Stats m_stats;
};

} // namespace ME3Coop
