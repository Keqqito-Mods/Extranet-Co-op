#pragma once
// PortStateNet (automation plan item 1, docs/COORDINATOR/AUTOMATION_PLAN.md; DECISIONS 054549c3): the ports' provider for the shared
// cross-screen state diff (src/Game/Common/StateNet.hpp, me3-code). Each tick it reports a few values round robin, so every value
// is refreshed well inside StateNet::kRefreshMs:
//   * host-authoritative pawns (PortCombat's ids: the object path or the spawner key, the same on every screen; a client's copy
//     carries the host's id once matched) as "pawn#<id hex>": Hidden, Location, Health (dead = 0);
//   * each player's representation here (PortSquad::PawnForSlot) as "player<n>" (n = slot + 1): Location, Hidden, Weapon, Health.
// It also tells StuckWatch (automation item 2, src/Game/Common/StuckWatch.hpp) what keeps our player from playing (conversation,
// cinematic, menu, down, a black screen left up) and ticks it.
// Diagnostic only. Game thread only; nothing in the ProcessEvent hot path. ME1 and ME2 share it; game-only fields go behind
// PortGame.

#include <cstdint>
#include <string>

#include "StuckWatch.hpp"

namespace ME3Coop {
namespace PortStateNet {
void Tick();   // game thread, from PortLayer's tick (before StateNet::Tick)

// A game's own additions (registered once from its own folder, e.g. at static init; ME1/ME2 only):
// * Extra: called every tick after the shared reports (once the new world has settled), to Report its own names and fields with
//   the StateNet rules (same names on every screen, refreshed within StateNet::kRefreshMs, cheap: round robin).
// * Hold: asked every tick before the shared checks; true = our player is held by something game-specific (kind, id, detail
//   filled in; e.g. ME2's Hammerhead section on a client), which then goes to StuckWatch instead of the shared observation.
using ExtraFn = void (*)();
using HoldFn = bool (*)(StuckWatch::Kind& kind, uint32_t& id, std::string& detail);
void RegisterExtra(ExtraFn fn);   // v0.21.47: up to four (ME2: HammerLE2 and CoverLE2)
void RegisterHold(HoldFn fn);
// v0.21.47: true while a cinematic or conversation plays on this screen (or, on a client, the host's): extras skip
// positions and poses then, as the shared reports do
bool SceneHere();
} // namespace PortStateNet
} // namespace ME3Coop
