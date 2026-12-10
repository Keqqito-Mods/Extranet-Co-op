#pragma once
// v0.16.0 (ME1/ME2 port, step 2): the shared half of the ProcessEvent hook. EngineBridge (Common) installs the
// detour and owns the trampoline, the PlayerTick gate and the probe switches; the detour itself,
// EngineHook::GameDetour, is the game layer's (src/Game/<game>/EngineBridgeGame.cpp), because what each game
// intercepts (conversation wheel, squad orders, store buys...) differs.

#include <atomic>
#include <cstdint>
#include <cstring>

#include "EngineBridge.hpp"

namespace ME3Coop {
namespace EngineHook {

typedef void (*tProcessEvent)(UObject* object, UFunction* function, void* parms, void* result);
extern tProcessEvent g_origProcessEvent;
extern std::atomic<uint32_t> g_playerTickName;   // FName index of "PlayerTick" once seen; 0xFFFFFFFF until then
extern std::atomic<bool> g_peWatch;              // probe convwatch
extern std::atomic<bool> g_funcTrace;            // v0.13.0 probe functrace

// The game layer's detour (defined per game).
void GameDetour(UObject* object, UFunction* function, void* parms, void* result);

// Hot path: no IsBadReadPtr here, the engine only ever passes live UFunctions.
inline const char* FastNameOf(const UObject* fn, uintptr_t moduleBase) {
    const Sdk::FNameRaw n = Field<Sdk::FNameRaw>(fn, Sdk::Object_Name);
    const uint32_t chunk = n.Index >> 29;
    const uint32_t offset = n.Index & 0x1FFFFFFFu;
    if (chunk >= 8) return "";
    auto** pools = reinterpret_cast<uint8_t**>(moduleBase + Sdk::RVA_GNames);
    uint8_t* base = pools[chunk];
    if (!base) return "";
    return reinterpret_cast<const char*>(base + offset + 12);
}

// Is this call the per-frame PlayerTick (any state's override)? Compares the name string until it has been seen
// once, then only the FName index.
inline bool IsPlayerTick(const UFunction* function, const Sdk::FNameRaw& fname) {
    const uint32_t tickName = g_playerTickName.load(std::memory_order_relaxed);
    if (tickName != 0xFFFFFFFFu) return fname.Index == tickName && fname.Number == 0;
    static const uintptr_t base = reinterpret_cast<uintptr_t>(GetModuleHandleW(nullptr));
    if (strcmp(FastNameOf(function, base), "PlayerTick") == 0) {
        g_playerTickName.store(fname.Index);
        return true;
    }
    return false;
}

// The probes that watch every call (convwatch, functrace), shared by every game's detour.
inline void ObserveForProbes(UObject* object, UFunction* function) {
    if (g_peWatch.load(std::memory_order_relaxed)) EngineBridge::Get().OnPeWatch(object, function);
    if (g_funcTrace.load(std::memory_order_relaxed)) EngineBridge::Get().OnFuncTrace(object, function);
}

} // namespace EngineHook
} // namespace ME3Coop
