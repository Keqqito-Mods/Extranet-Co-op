#pragma once
// v0.19.161 (ME2; the user's idea 11 Nov ~16:25 and decisions 12 Nov, DECISIONS 36ee848c): a Hammerhead for each player.
// Stage 1, the client's own world (the host doesn't show it yet):
//   * when the host enters its Hammerhead (PortSquad's special section, game mode 4) a client leaves its copy of the host's vehicle
//     (the level's Kismet puts the client's PC in it, QA 001211), spawns its own beside it (the level's class and archetype, owned
//     by the level's vehicle: QA 001217/001221) and drives it with its pawn (the host's Shepard copy);
//   * the copy of the host's vehicle keeps following the host (PortGame::HostVehicleCopy for PortSquad's mirror); ours is skipped
//     (PortGame::IsOwnVehicle, v0.19.160);
//   * ours destroyed: a new one after kRespawnMs (the user: "gets a new one after a few seconds");
//   * the section over (or the session): we leave ours and it is destroyed.
// The story's checks stay on the host's Hammerhead (the user, 36ee848c): ours is never the level's Kismet variable.
// Game thread only (PortGameLE2's ProbeTick).

#include "EngineBridge.hpp"   // UObject, APawn (an alias)

namespace ME3Coop {
namespace HammerLE2 {
void Tick();
void NoteProbeVehicle(UObject* v);   // Stage1Probe `hammer spawn`: also ours (the mirror skips it)
void HostProbe(const std::string& args);   // Stage1Probe `hammer hurt|kill <player> [n]` (host, v0.19.180)
void KillOwnForTest();               // Stage1Probe `hammer killown`: destroys ours (the respawn test)
void ListNodes();                   // v0.21.5: Stage1Probe `hammer nodes`
void GotoForTest(const std::string& args);   // v0.21.5: Stage1Probe `hammer goto <actor|x y z> [height]`
void ChaseForTest(double seconds);   // v0.21.202: Stage1Probe `hammer chase [s]`: the Shadow Broker car chase's target on this copy, once a second
void MineForTest(double seconds);    // v0.21.3: Stage1Probe `hammer mine <s>`: our PC's bMine held (the relay has no right mouse button)
void SplitProbe(const std::string& args);    // v0.21.108: Stage1Probe `hammer split on|off|show` (host): A4 split fire
void TargetProbe(const std::string& args);   // v0.21.102: Stage1Probe `hammer target <player> [add]` (host): can the enemies target that player's Hammerhead copy?
bool RefillHostVehicle(double now);   // v0.21.100: Stage1Probe `invulnerable on` (host): the host's own Hammerhead held at full health
APawn* OwnDriven();                  // v0.21.203: our own vehicle while we drive it (else nullptr)
bool MoveBeside(APawn* vehicle, APawn* other, float side);   // v0.21.203: a vehicle put beside another, its rigid body too, at rest
APawn* HostCopy();                   // v0.19.165: our copy of the host's Hammerhead while the section runs (else nullptr)
void PlaceBeside(APawn* pawn, APawn* vehicle, float side);   // v0.19.165: on foot, beside a vehicle
}
}
