#pragma once
// v0.19.175 (the user, DECISIONS dd130618: other players' cover, lean and pop-up): ME2's PortGame::CoverSupport and probe `cover`.
// See CoverLE2.cpp.

#include <string>

#include "EngineBridge.hpp"

namespace ME3Coop {
namespace CoverLE2 {

void Probe(const std::string& arg, APawn* named);   // game thread (the Stage 1 probe; named = its second word as a pawn)
bool LeaveOwn(const char* why);       // game thread: our own pawn leaves cover the game's way (true: it was in cover)
void Tick();                          // game thread, every tick (PortGameLE2::ProbeTick)

} // namespace CoverLE2
} // namespace ME3Coop
