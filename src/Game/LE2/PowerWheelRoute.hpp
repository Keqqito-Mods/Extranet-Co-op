#pragma once
// v0.19.25 (docs/LE2/WORKLIST_2026-10-31 item 7; me2-qa's 000481): a client possessing its squadmate casts that squadmate's
// powers from the game's own power wheel and the number keys, as power requests to the host (the host casts from its copy,
// PortCombat::HandlePowerRequest; the client's world shows the result through the snapshots).
//
// 000481: the wheel opened on the client with every slot empty, and its handler asked the client's own Shepard's powers:
// SFXSFHandler_PowerWheel's pawns (m_pShepardPawn, m_pHench1Pawn/2Pawn) and icons are filled by the native
// SetupPlayerPowers, which the game runs from SFXPawn_Player.AutoMapPC (SFXGame.txt #27993) when Shepard is possessed, never
// for a possessed squadmate. With Shepard no longer controlled, CanIssueImmediateOrder/CanIssueQueuedOrder fail for him, so
// IsPawnBlocked hides his row.
//   * Wheel: after each possession (and each wheel opening while it still lists someone else) the client runs
//     SetupPlayerPowers again; if the handler still lists another pawn, it writes our pawn into m_pShepardPawn, clears
//     m_nProcessedSquadPopulation and runs it once more. Every step is logged with the handler's pawns and icons. After the
//     hand-back the wheel is set up again for Shepard.
//   * A pick: the wheel's selection is native (SelectCurrentPower), but ordering a power raises BioPawn.OnPowerOrdered
//     (an event, called natively, SFXGame.txt #8694). For our possessed pawn the client sends that power to the host and
//     cancels its own order (BioPlayerController.CancelLastOrderedPower -> ClearPlayerOrder), so the cast happens once,
//     in the host's world. A local cast that still runs (our pawn's OnPowerCast within 1.5 s) is logged.
//   * Keys 1-8: ME2's hotkeys run through the exec UseAbility -> the wheel's native doHotKey (no ProcessEvent), with
//     Shepard's hotkey table (BioPlayerController.m_aHotKeyDefines: pawn tag + power index). The client polls 1-8 itself
//     while it possesses its squadmate: key n asks the host for that squadmate's n-th power (the overlay's list order).

#include <cstdint>
#include <string>

#include "EngineBridge.hpp"

namespace ME3Coop {
namespace PowerWheelRoute {

void Tick();                                          // game thread (PortGame::ProbeTick)
void GuardWheelController(const char* when);         // v0.21.167: game thread; also right after the game's PlayerTick
void Probe(const std::string& args);                  // probe `powerwheel [dump|setup|bind|order <power>|keys on|off]`
// The detour (LE2 EngineBridgeGame.cpp): IsWatched before the call (cheap compares), OnAfter after it.
bool IsWatched(const Sdk::FNameRaw& fname);
void OnAfter(UObject* object, const Sdk::FNameRaw& fname, void* parms);
// v0.19.42 (PortGameLE2.cpp): a controller the port gave the host's Shepard's copy for its fake casts (our old Shepard)
bool IsCastController(const UObject* controller);
// v0.19.53 (PortGameLE2.cpp): the look of our own cast is about to play (its OnPowerCast is no stray local cast)
void NoteOwnLook();

} // namespace PowerWheelRoute
} // namespace ME3Coop
