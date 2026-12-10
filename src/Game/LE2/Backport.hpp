#pragma once
// v0.19.67 (docs/LE2/BACKPORT_ME3_2026-11-05.md): probes for the ME3 back-ports in PortGameLE2.cpp.
#include <string>

namespace ME3Coop {
namespace BackportLE2 {
// probe `physics [<n>]`: logs our pawn's physics and collision; with n, sets it (Actor.SetPhysics), e.g. 7 = PHYS_Interpolating,
// which the hand-back physics watch puts back to walking after 3 s on a client playing a squadmate.
void ProbePhysics(const std::string& arg);
// probe `camstate [break|fade|all]`: logs our view target, black screen and camera fade; break moves the view target to our
// camera actor, fade fades the camera to black, all does both; each arms the after-scene check (clients: 1.5 s to 12 s), as if a
// host scene had just ended. The black screen: `cooptest blackscreen show` first.
void ProbeCamState(const std::string& arg);
// v0.19.68: probe `endgame`: a client calls SFXGame.SignalEndGame as BioSeqAct_EndGame does; the guard should skip it (row P68-2).
// On the host (or with no session) it is refused unless `endgame force`, which really ends the game.
void ProbeEndGame(const std::string& arg);
// v0.19.68: probe `briefings`: every streaming level here, marked where IsBriefingLevel says yes (loaded / visible) (row P68-1).
void ProbeBriefings();
} // namespace BackportLE2
} // namespace ME3Coop
