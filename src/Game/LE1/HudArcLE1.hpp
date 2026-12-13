#pragma once
// v0.21.220 (KNOWN_ISSUES: a co-op player's big health arc showed the hidden copy of the host's Shepard, so it read full):
// on a client that plays a squadmate, the HUD's big arc shows that squadmate. See HudArcLE1.cpp.

namespace ME3Coop {
namespace HudArcLE1 {

void Tick();                 // game thread (PortGame::ProbeTick)
void SetEnabled(bool on);    // probe `shepcopy hudswap on|off` (default on)
void OnCommandMenuFill();    // game thread: BioSFHandler_HUD/PCHUD.HandleEvent(18) is about to run (CommandMenuLE1::AllowHudEvent)
void OnHudEvent(int command); // game thread: any HandleEvent of the HUD (v0.21.223: logged, capped; 18 -> OnCommandMenuFill)
bool Enabled();

} // namespace HudArcLE1
} // namespace ME3Coop
