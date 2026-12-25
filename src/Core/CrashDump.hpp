#pragma once
// Crash dumps (v0.6.0, roadmap stage 1 item 13).
//
// An unhandled-exception filter writes Logs\ME3LECoop_<date>_<time>.dmp (MiniDumpNormal) and a
// .crash.txt (exception code, address as module+offset) next to the log, then chains to the filter
// that was installed before ours, so the game's / Windows' own crash handling still runs.
// dbghelp.dll is loaded with LoadLibrary (no new link library). Install from the init thread.

#include <cstdio>
#include <functional>
#include <string>

namespace ME3Coop {
namespace CrashDump {

void Install();
// v0.18.33 (WORKLIST_2026-10-28c F1): the game installs its own unhandled-exception filter after ours, so no co-op dump was
// ever written. Puts ours back in front (chaining to the replacement) and logs each replacement once. The stall watch's
// thread calls it once a second, from the start of the game on.
void KeepInFront();
std::wstring NewestDump();   // full path of the newest ME3LECoop_*.dmp, or empty
// v0.18.4 (WORKLIST_2026-10-20d S1.3, Player 2's game stopped at 21:18:33 with no dump): a thread of its own checks the
// game thread's heartbeat once a second; when it hasn't ticked for 10 s while `armed` (a settled world), it writes
// <Mod>_<time>.stall.dmp (every thread's stack) and a line in the log. One per stall, at most 3 per run. The callbacks
// run on that thread: they may only read atomics.
void StartStallWatch(std::function<double()> msSinceTick, std::function<bool()> armed);
// v0.18.6 (WORKLIST_2026-10-21 T1.3; the host's own stall dump at 17:57:47 stayed 0 bytes: its game thread was stuck
// inside the process heap, and MiniDumpWriteDump needs that heap): the threads named here get their stacks unwound
// without the heap (RtlVirtualUnwind) into <Mod>.stall.txt first, before any dump is attempted. Call on the thread itself.
void NoteThread(const char* tag);
// v0.18.6 (one-PC runs 000149/000151: every quit wrote a stall dump, the game's exit runs 10+ s without a tick): the
// stall watch stops for good. Called when the game window is destroyed and when we send an exit/quit console command.
void NoteExiting(const char* why);
// v0.20.52 (ME1 QA's 000757: a crash in game script under our detour, reproducible): a game layer may add lines to the
// .crash.txt (ME1: the ProcessEvent calls in progress). Called inside the crash filter: it must not lock or allocate much.
void SetReportExtra(void (*fn)(std::FILE* f));
// v0.21.179 (ME3 E4117-4: two crashes whose dumps lacked the memory they worked on): test switch, off at every start: a crash also
// writes <Mod>_<time>.full.dmp with all memory (about 6 GB, ~30 s) after the usual files, then <Mod>_<time>.full.crash.txt.
// Returns whether it is on now: refused under 16 GB free on the logs' disk.
bool SetFullCrashDump(bool on);

} // namespace CrashDump
} // namespace ME3Coop
