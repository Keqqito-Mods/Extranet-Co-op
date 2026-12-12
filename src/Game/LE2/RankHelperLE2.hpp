#pragma once
// v0.21.81 (me2-qa 002404): the level's level-up helper stays after the pre-mission Powers screen. See RankHelperLE2.cpp.
#include "EngineBridge.hpp"

namespace ME3Coop {
namespace RankHelperLE2 {

// The ProcessEvent detour: true = skip this event (SFXSeqAct_CanSpendTallentPoints.Deactivated).
bool HoldDeactivated(UObject* object, const Sdk::FNameRaw& fname);
void OnLooked(bool found);   // game thread: PortGameLE2's LevelUpHelper() has just searched the objects
void Tick();                 // game thread (PortGame::ProbeTick), host and client

} // namespace RankHelperLE2
} // namespace ME3Coop
