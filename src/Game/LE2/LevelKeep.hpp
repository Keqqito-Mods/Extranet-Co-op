#pragma once
// v0.19.59 (QA 000662): the level of the squadmate a client plays is asked back from inside the game's
// BioTriggerStream.Touch/UnTouch of that pawn (PortGameLE2.cpp, KeepPossessedLevel). LE2 only.
#include <atomic>

#include "EngineBridge.hpp"

namespace ME3Coop {
namespace LevelKeepLE2 {
extern std::atomic<uint32_t> g_touchName, g_untouchName;
inline bool IsWatched(const Sdk::FNameRaw& fname) {
    return fname.Number == 0 && (fname.Index == g_touchName.load(std::memory_order_relaxed) ||
                                 fname.Index == g_untouchName.load(std::memory_order_relaxed));
}
void AfterEvent(UObject* object, const Sdk::FNameRaw& fname, void* parms);
// v0.19.133 (000980, 000985: our played squadmate leaving a BioTriggerStream unloaded the level of a scene still due here, at once,
// inside the UnTouch): while a level is kept for a scene (PortScenes), our pawn's stream-trigger Touch/UnTouch are held back
// (true = swallow it) and run once the keep is over (ReplayTick).
bool HoldTriggerEvent(UObject* object, const Sdk::FNameRaw& fname, void* parms);
void ReplayTick();
// v0.21.75 (me2-qa 002337): run what is held now and hold nothing for 15 s (our pawn fell out of the level meanwhile)
void StopHolding(const char* why);
// v0.21.220 (me2-qa 003935): the stream triggers our played pawn stands in are touched by it again, as the game's own
// BioPlayerController.Possess does (SFXGame.txt #14080); the names of those touched
std::string TouchTriggersAround(APawn* me);
} // namespace LevelKeepLE2
} // namespace ME3Coop
