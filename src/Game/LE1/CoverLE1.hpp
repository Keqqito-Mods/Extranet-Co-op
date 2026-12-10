#pragma once
// v0.20.61 (ME1 review O3): probe `cover` for other players' cover in ME1. See CoverLE1.cpp.

#include <string>

namespace ME3Coop {
namespace CoverLE1 {

void Probe(const std::string& arg);   // game thread (the Stage 1 probe)
void Tick();                          // game thread, every tick (Stage1Probe::Tick)
void AfterPlayerTick();               // v0.21.118: game thread, right after our PC's PlayerTick (EngineBridgeGame's detour)

} // namespace CoverLE1
} // namespace ME3Coop
