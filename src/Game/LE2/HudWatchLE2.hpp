#pragma once
// ME2 v0.21.84: logs what hides the weapon and ammo readout (see HudWatchLE2.cpp). Log only.

namespace ME3Coop {
namespace HudWatchLE2 {

void Tick();    // game thread (PortGame::ProbeTick)
void Probe();   // probe `hudweapon`: the state now

} // namespace HudWatchLE2
} // namespace ME3Coop
