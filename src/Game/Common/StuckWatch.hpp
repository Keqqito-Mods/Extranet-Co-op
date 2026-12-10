#pragma once
// StuckWatch (automation plan item 2, docs/COORDINATOR/AUTOMATION_PLAN.md; DECISIONS 054549c3): the stuck-player watchdog, shared
// by every game. Each screen watches its OWN player. The game layer tells it, every tick, what (if anything) keeps the player from
// playing (Observe). When that lasts kStuckMs and the host isn't in the same state, it logs once:
//     StuckWatch: STUCK <reason> for <s> s (<detail>; host: <host's mode>)
// then every kRepeatMs while it lasts, and `StuckWatch: UNSTUCK after <s> s (<reason>)` when control comes back.
// Diagnostic only: nothing acts on it. Game thread only; no engine reads here (the game layer reads the engine).
//
// "The host's matching state" comes through StateNet (item 1): each screen reports its own player's mode as
//     "mode.player<n>"   Field::Mode, a = the Kind below, b = a game-defined id of the scene/conversation (0 = none)
// (only that screen reports that name, so StateNet never compares it); a client looks up the host's "mode.player1" with
// StateNet::PeerValue. A client whose kind and id match the host's (both in the same conversation, cinematic or load) isn't stuck.
// The host compares with nobody: it logs STUCK only for kinds that are never a shared state (Orphan*).

#include <cstdint>
#include <string>

namespace ME3Coop {
namespace StuckWatch {

// Why the player has no control (wire values in StateNet's Mode field: append only).
enum class Kind : uint8_t {
    None         = 0,   // the player can play
    Conversation = 1,   // a conversation/dialogue wheel open here
    Cinematic    = 2,   // a matinee/cinematic mode or a scene holding the player
    Loading      = 3,   // a load or streaming wait the game shows
    Menu         = 4,   // a game menu/GUI the player opened (not stuck: never logged)
    InputOff     = 5,   // input/movement disabled with none of the above
    OrphanFade   = 6,   // a camera fade or black screen left on with no scene running
    OrphanInput  = 7,   // input off with no scene, conversation, load or menu anywhere (the host logs it too)
    Dead         = 8,   // down/dead/bleeding out (not stuck: the revive rules handle it; never logged)
    Other        = 9,   // a game-specific hold (detail says which)
};

constexpr double kStuckMs = 20000.0;    // no control this long before STUCK
constexpr double kRepeatMs = 60000.0;   // the line again while it lasts
constexpr double kGraceMs = 5000.0;     // the host's state may lag ours this long (StateNet's 1 s digests plus a load)

// Game thread, every tick, from the game layer (after its own module ticks): our player's state now. `id` names the scene or
// conversation (game-defined, the same on every screen for the same scene, else 0); `detail` is free text for the log line.
void Observe(Kind kind, uint32_t id, const std::string& detail);
// Game thread, after Observe and before StateNet::Tick: reports our mode to StateNet and decides STUCK/UNSTUCK.
void Tick();
// Game thread: the session ended or a new world: forget the current run.
void Reset();

// `stuck [status]`: the reply line (also logged).
std::string Probe(const std::string& args);
const char* KindName(Kind k);

} // namespace StuckWatch
} // namespace ME3Coop
