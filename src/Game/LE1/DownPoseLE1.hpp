#pragma once
// v0.21.224 (KNOWN_ISSUES: "A downed host stays standing"; "Shepard doesn't visibly go down on the other screens"): the host's
// downed Shepard lies down (the game's own FeignDeath ragdoll) on the host and on every co-op screen, and gets up when revived.
// v0.21.334: a client's own squadmate too, on its own screen. See DownPoseLE1.cpp.

#include "EngineBridge.hpp"

namespace ME3Coop {
namespace DownPoseLE1 {

void Tick();                        // game thread (PortGame::ProbeTick)
bool HoldsTransforms(const APawn* p);   // client: our copy of the host's Shepard lies down: the host's transforms wait

} // namespace DownPoseLE1
} // namespace ME3Coop
