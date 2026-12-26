#pragma once
// ME3LECoop.ini next to the ASI (v0.6.0, roadmap stage 1 item 15): key and gamepad bindings.
//
//   [Keys]     Overlay=F11  Overlay2=Insert  Revive=Space  Ping=G (ME1: B)  Chat=Enter  Power1=Alt+1 ... Power4=Alt+4
//   [Gamepad]  Enabled=1  Revive=A  Ping=DPadUp
//
// Names: Util/KeyNames.hpp. Read once at init (missing entries are written with their defaults);
// written again when a binding changes in the overlay. Any thread (no engine access).

#include <string>

namespace ME3Coop {
namespace Config {

void Load();                 // init thread: read the ini into CoopSettings, write defaults if missing
void Save();                 // write the current bindings
std::wstring Path();
// v0.18.2 (P7): bit i set when a mod key is bound to the plain digit i+1 (1-6); dialogue votes keep Ctrl for those.
unsigned PlainDigitClashes();
// v0.21.26 (automation plan item 6): [Net] SimLatencyMs / SimJitterMs / SimLossPct, network conditioning for tests. Read at Load,
// never written (absent = off, so players' inis don't grow the keys).
struct NetSim { unsigned latencyMs = 0, jitterMs = 0; float lossPct = 0; };
NetSim NetConditioning();
// ME3 v0.21.183: [Debug] FullHangDump=1: a game hung for ~40 s writes one file with all its memory (5-7 GB). Reads the ini at each call;
// never written (absent = off). Only while the game runs normally: the ini functions use the heap, which a hung game may hold.
bool FullHangDump();

} // namespace Config
} // namespace ME3Coop
