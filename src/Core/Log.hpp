#pragma once
#include <string>
#include <vector>

namespace ME3Coop {

// Thread-safe logger. Writes to <Game>\Binaries\Win64\Logs\ME3LECoop.log with a thread tag
// (G = game thread, R = render/Present, N = network, W = window proc, ? = other).
// Every subsystem logs through this (v0.3.x printed network events to std::cout, which goes
// nowhere in a release ASI).
void Log(const std::string& msg);
void LogDebug(const std::string& msg);           // only when debug logging is enabled
void SetDebugLogging(bool enabled);
bool IsDebugLogging();

// v0.21.28 (ME2, automation item 3, docs/COORDINATOR/AUTOMATION_PLAN.md): a tap that sees every line's message (no time
// prefix) right after it is written, on the thread that logged it, outside the log lock. One tap; nullptr removes it. The tap
// must be cheap and thread-safe and may log (its own lines reach it again: it must ignore them). ProbeConsole's waitfor uses it.
using LogTapFn = void (*)(const std::string& msg);
void SetLogTap(LogTapFn fn);

// ME2 v0.21.28 (automation item 5): COOP_EXPECT(cond, "<row id>") writes `EXPECT FAIL <row> (<cond>) at <file>:<line>` when cond is
// false, so a fix stays checked in every run (QA's result files count these lines). The first 3 per row are logged, then every
// 100th with its count. Any thread. Since v0.21.46 a pass takes a short lock too: keep checks out of per-frame hot paths.
// v0.21.46 (me2-qa: "EXPECT FAIL 0" couldn't tell a row that passed from one never reached): passes are counted too, and the first
// pass of each row in a run logs `EXPECT PASS <row> (<cond>) at <file>:<line>`. The MSG detail is built only on a failure.
void ExpectFail(const char* row, const char* cond, const char* file, int line, const std::string& detail = std::string());
void ExpectPass(const char* row, const char* cond, const char* file, int line);
#define COOP_EXPECT(cond, row) do { if (!(cond)) ::ME3Coop::ExpectFail((row), #cond, __FILE__, __LINE__); \
                                    else ::ME3Coop::ExpectPass((row), #cond, __FILE__, __LINE__); } while (0)
#define COOP_EXPECT_MSG(cond, row, detail) do { if (!(cond)) ::ME3Coop::ExpectFail((row), #cond, __FILE__, __LINE__, (detail)); \
                                                else ::ME3Coop::ExpectPass((row), #cond, __FILE__, __LINE__); } while (0)

// Called once per thread role so log lines can be attributed.
void SetThreadTag(char tag);
void SetThreadTagIfUnset(char tag);   // v0.18.15 (L12.6): keeps a tag the thread already has (the game thread pumps window messages)

// Last N log lines for the overlay.
std::vector<std::string> GetRecentLogLines(size_t maxLines);

// <Game>\Binaries\Win64\Logs (no trailing slash); empty if unknown. v0.6.0: dumps and log bundles.
std::wstring LogDirectory();

// Multi-instance slot index (1 = primary/default, 2+ = secondary instance via -coopslot N or slot mutex).
int GetCoopSlot();
// File stem for logs/probes/stall files: "<Mod>" for slot 1, "<Mod>.slot<N>" for slot 2+.
std::wstring SlotFilePrefixW();
std::string SlotFilePrefix();
// Save directory for this game and slot:
// Slot 1:  <Documents>\BioWare\Mass Effect Legendary Edition\Save\ME<1|2|3>
// Slot 2+: <Documents>\BioWare\Mass Effect Legendary Edition\Save_Slot<N>\ME<1|2|3>
std::wstring SaveGameDirectoryW();

} // namespace ME3Coop
