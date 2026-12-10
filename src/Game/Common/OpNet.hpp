#pragma once
// OpNet (census step #4, docs/research/DESIGN_level_data_and_op_net.md): the runtime op net, shared by every game.
// Every screen counts the Kismet ops that ran (SequenceOp.Activated through ProcessEvent) in its current world; every 2 s the
// host sends its counts to the clients and each client sends its own to the host (OpNetDigest). Both sides compare and log,
// once an op has been quiet for 8 s, the ops that ran a different number of times on the two screens (grep "OpNet:").
// Diagnostic only: nothing acts on it. Game thread only.
//
// A game wires it with three calls: Initialize() once (registers the packet handler), Note(op, skippedHere) in its detour's
// SequenceOp.Activated branch, Tick() in its layer's tick. Only ops whose Activated reaches ProcessEvent are counted.

#include <cstdint>
#include <string>

namespace ME3Coop {
struct UObject;

namespace OpNet {
void Initialize();                               // registers OpNetDigest (game layer's init)
void Note(UObject* op, bool skippedHere);        // game thread: an op's Activated; skippedHere = our mod skipped its script here
void Tick();                                     // game thread: digests out every 2 s, comparisons every 2 s, summaries every 60 s
std::string Probe(const std::string& args);      // `opnet [on|off|status|dump <filter>]`: the reply line (also logged)
// v0.18.98 (QA 000945: the client "ran" the power tutorial's objective ops twice as often as the host): the mod is about to activate
// this op again itself (e.g. putting it back to the host's state); its next Activated within 2 s isn't a run of the game's.
void ModRun(UObject* op);
} // namespace OpNet
} // namespace ME3Coop
