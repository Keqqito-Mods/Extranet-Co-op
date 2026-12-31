#pragma once
// v0.21.285 (ME2; the user, DECISIONS 28 Dec ~14:46; docs/LE2/PLAN_joker_spectate.md step 1): a client watches the host play Joker in the
// Collectors' attack on the Normandy. A probe, off unless `jokerwatch on` was given on that client.
// While the host plays Joker and we play no squadmate (it is lent):
//   * the Normandy's levels follow the host's one by one (StateNet stream.<package>): loaded hidden, every Kismet event in them switched
//     off, and only then shown; what the host hides is hidden, but stays loaded;
//   * our own pawn (Shepard's copy) goes where the host's Joker is: hidden, without collision (no touches, no stream triggers), held still;
//   * placed pawns of the attack's levels have their AI off.
// v0.21.286 (me2-qa RUNT2 000113): the levels load as soon as the host's section begins, and we go there once they are in; the level of the
// squadmate we lent is held meanwhile (E113-1: our pawn's lost collision made the game let go of it); step 2: in play our view turns as the
// host's and the placed Joker goes where the host's is; in the host's scenes our screen shows the host's camera (PortWorld::MirrorTick).
// Our game gets no new world when the section ends, so everything is put back by us. Game thread only (PortGameLE2's ProbeTick).

#include <cstdint>
#include <string>

namespace ME3Coop {
namespace JokerWatchLE2 {
void Tick();
void Probe(const std::string& arg);          // `jokerwatch on|off|status`
bool Active();                               // from the first level asked until all is put back
void EffectsAt(double when);   // v0.21.299 (E166-1): when to log what the attack's placed effects do (host and client)
void EffectsTick(double now);
bool Watching();                             // our pawn is with the host's Joker
bool NoStreaming();                          // v0.21.309: the host's scene moves our pawn: its stream triggers don't count
bool FightHere();                            // v0.21.302: the attack's enemies are kept level: the host plays Joker, or we watch it
bool OthersPawn(void* pawn);                 // v0.21.302: not an enemy to keep level there: outside the attack's levels, Joker, or in a scene here
std::string FaceThere(void* pawn, int32_t yaw);   // v0.21.315: the yaw a pawn's physics and its locomotion turn it to; what they were
void PutThere(void* pawn, float x, float y, float z);   // v0.21.303: a copy left behind goes to the host's place without the collision check
bool HoldsMate();                            // v0.21.287: the level of the squadmate we lent is held by us (the galaxy map's code leaves it)
bool MatesShown();                                   // v0.21.293: the squadmates' levels the host shows are shown here (or 3 s are up)
bool LevelInWorld(const std::string& objectPath);    // v0.21.292: its level is shown here, not only loaded: an actor of one that isn't has no WorldInfo
bool InAttackLevel(const std::string& objectPath);   // v0.21.291: BioD_Nor_CR3*, on the host too
bool ActorsBusy(void* interp, double waitedMs);   // v0.21.295: a scene that still runs here holds actors of this one (stopped after 0.5 s; false after 1.5 s)
void OutputsOff(void* sequenceOp);           // v0.21.291: this op runs alone while we watch: none of its output links leads on
bool Holds(const std::string& objectPath);   // an object of a level we brought in for watching: its Kismet doesn't run here
}
}
