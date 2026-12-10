#pragma once
// v0.19.164 (ME2; the user's decision 12 Nov, DECISIONS 48da736d): a co-op player whose own character really dies on their own
// screen (lava, a fall: the client's own world, not the host's) gets up again beside the host's Shepard after a few seconds.
// The game's own death path there is script to script (BioPlayerSquad.Died -> SFXGame.OnPlayerSquadDeath -> SignalEndGame, dump
// SFXGame.txt #14675/#21446/#21442): it never reaches ProcessEvent, so the client's game-over skip (ClientEndGameLE2) catches only
// its timer, BioSPGame.SpawnGameOverGUI (v0.19.162). SignalEndGame has turned on game mode 7 (GameMode_GUI) by then, with no panel
// in it: no control (QA 001224). So on a client, a dead pawn of ours is noticed by ticks and, after kGetUpMs:
//   BioPawn.Resurrect(1.0, true) (#8670; SFXPawn_Henchman's #27726), our PC on it again if it isn't, placed beside the host's
//   Shepard copy, and mode 7 off (SFXGameModeManager.DisableMode, #20101) when no menu of ours is open.
// The host's game isn't touched: the host's copy of our squadmate never died there. Game thread only (PortGameLE2's ProbeTick).

#include <string>

namespace ME3Coop {
namespace ClientDeathLE2 {
void Tick();
void ProbeSelfDie(const std::string& arg);   // `selfdie` (client): our pawn dies as in the lava, the recovery test
}
}
