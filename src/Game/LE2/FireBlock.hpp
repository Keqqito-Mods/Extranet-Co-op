#pragma once
// v0.19.67 (ME3 v0.18.47 back-port, docs/LE2/BACKPORT_ME3_2026-11-05.md): BioPawn.Tick (SFXGame.txt 47771) starts a pawn's
// weapon while it is human-controlled and its Controller's bFire is set. On a client that plays a squadmate, the host's Shepard
// copy still names our PlayerController in its Controller field (PlayerController.Possess unpossesses only the new pawn's old
// controller; the field is needed for the hand-back, and the v0.19.42 cast controller replaces it only after a host cast), so
// our fire input also fired the copy's weapon. BioPawn.Tick does nothing else that a copy needs (the sniper flag, the ragdoll
// threshold), so the detour drops it for that pawn while we play our squadmate.
#include <atomic>

#include "EngineBridge.hpp"

namespace ME3Coop {
namespace FireBlockLE2 {
inline std::atomic<UFunction*> g_bioPawnTick{ nullptr };   // BioPawn.Tick
inline std::atomic<UObject*> g_pawn{ nullptr };            // the pawn whose BioPawn.Tick is dropped (nullptr: none)
inline std::atomic<UObject*> g_down{ nullptr };            // v0.21.330 (ME3 v0.21.165): our own squadmate while it is down
inline bool Drop(const UObject* object, const UFunction* function) {
    const UObject* p = g_pawn.load(std::memory_order_relaxed);
    const UObject* d = g_down.load(std::memory_order_relaxed);
    return object && (object == p || object == d) && function == g_bioPawnTick.load(std::memory_order_relaxed);
}
void Tick();   // PortGameLE2 (game thread): decides the pawn every tick
} // namespace FireBlockLE2
} // namespace ME3Coop

namespace ME3Coop {
// v0.19.67 (ME3 v0.18.21 S2 back-port): a client's own game never ends a mission; the host's decides (its game over reaches the
// clients through its reload, PortRevive). On a client the detour drops BioSeqAct_EndGame.Activated (its script calls
// SFXGame.SignalEndGame), SignalEndGame itself when it comes through ProcessEvent, and the game-over screen's timer
// SFXGame.SpawnGameOverGUI. g_on: we are a client in a session (PortGameLE2 sets it every tick).
namespace ClientEndGameLE2 {
inline std::atomic<bool> g_on{ false };
inline std::atomic<UFunction*> g_endGameActivated{ nullptr }, g_signalEndGame{ nullptr }, g_spawnGameOver{ nullptr };
inline std::atomic<bool> g_gameOverHere{ false };   // v0.21.101 (ME2 519): SpawnGameOverGUI ran here while we aren't a client (Tick sends it)
void OnDropped(UObject* object, UFunction* function);   // PortGameLE2 (game thread): logs it
inline bool Drop(UObject* object, UFunction* function) {
    if (!g_on.load(std::memory_order_relaxed)) {
        if (function && function == g_spawnGameOver.load(std::memory_order_relaxed)) g_gameOverHere.store(true, std::memory_order_relaxed);
        return false;
    }
    if (function != g_endGameActivated.load(std::memory_order_relaxed) && function != g_signalEndGame.load(std::memory_order_relaxed) &&
        function != g_spawnGameOver.load(std::memory_order_relaxed)) return false;
    OnDropped(object, function);
    return true;
}
void Tick();   // PortGameLE2: resolves the functions, sets g_on
void MissionFailTick();   // v0.21.101 (ME2 519): the host's mission-failed word, sent (host) / shown (client)
} // namespace ClientEndGameLE2
} // namespace ME3Coop
