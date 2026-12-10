#pragma once
// v0.20.94 (ME1 QA's 001025, the power-wheel research E99-1): a client's pick of its own squadmate's power in ME1's command
// HUD (the LeftShift menu) is asked of the host, as Alt+1..4 are. See CommandMenuLE1.cpp.

#include <cstdint>

#include "EngineBridge.hpp"

namespace ME3Coop {
namespace CommandMenuLE1 {

// The detour, before BioSFHandler_HUD.HandleEvent (or the PC subclass's) runs (game thread): false = swallow it. `g_hudClass` is BioSFHandler_HUD,
// resolved by RefreshGameHooks.
bool AllowHudEvent(UObject* handler, const void* parms);
extern const void* g_hudClass;
// v0.20.95 (ME1 QA's 001029): BioSFHandler_PCHUD, the HUD the PC game uses. Its HandleEvent (SFXGame.txt #22146) handles 18
// and 14 and passes every other command to Super.HandleEvent script-to-script, so only this class's call reaches ProcessEvent.
extern const void* g_pcHudClass;

} // namespace CommandMenuLE1
} // namespace ME3Coop
