#pragma once
// v0.21.268 (me2-qa F4284-1, n133/004290): without the window's focus ME2 mutes itself (Wwise event 'Game_Mute'), and a muted voice line counts as
// finished at once, so the scene behind it moves on: on the host for everybody. In single player the focus-loss pause hides that; co-op
// keeps that pause off (PortWorld::PauseTick), so the mute has to stay off with it.
#include <string>

namespace FocusSound {
void Tick();                      // game thread, every tick of a session that keeps the pause off
void SetGameMutes(bool on);       // probe focusmute
std::string Describe();
}
