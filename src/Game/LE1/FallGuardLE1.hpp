#pragma once
// v0.20.133 (ME1 QA 001237; the user's decision 48da736d): a client's own squadmate that loses the ground.
//   * OutOfVehicle (from PortGame::BeforePossess): our copy of a squadmate the host's Mako just unloaded still has its in-vehicle state
//     here (our Mako is a mirror, so the game's own BioVehicleBehaviorBase.SquadExit never runs on a client): attached to the vehicle,
//     hidden, no world collision or no physics. Possessing it as it was dropped it through Luna's ground (001237). In a mission, such a
//     pawn gets its world state back and is put on the floor beside the host's Shepard first.
//   * Tick (client): our controlled pawn below the level's KillZ (ME1's Pawn.FellOutOfWorld doesn't kill it: 001237, it falls on), or
//     falling and 2500+ units below the host's Shepard for 3 s: it is put back beside the host's Shepard.
// Game thread only.

#include "EngineBridge.hpp"

namespace ME3Coop {
namespace FallGuardLE1 {

void OutOfVehicle(APawn* pawn);   // before we possess `pawn` (client, in a mission)
void Tick();
// v0.21.254: client: our PC's pawn is our copy of the host's Mako while the host is out of it: the host's Shepard samples (now the
// host walking) must not move it
bool HoldsHostSamples(const APawn* p);

// v0.21.400 (E4541-1): before the host's talk starts here: 0 = our PC isn't in our copy of the Mako he left (or is out of it now), 1 = wait
int OutOfHostMakoForTalk();
} // namespace FallGuardLE1
} // namespace ME3Coop
