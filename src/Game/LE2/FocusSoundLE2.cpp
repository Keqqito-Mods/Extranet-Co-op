// v0.21.268: see FocusSound.hpp
#include "FocusSound.hpp"

#include <windows.h>

#include <atomic>
#include <cstring>

#include <MinHook.h>

#include "Core/Log.hpp"
#include "EngineBridge.hpp"
#include "SdkLayout.hpp"

using namespace ME3Coop;
using namespace ME3Coop::Sdk;

namespace FocusSound {
namespace {
using DeviceFn = void (*)(void*);
DeviceFn s_mute = nullptr;                  // the game's own, through the hook
bool s_tried = false;
bool s_unfocused = false;                   // the last tick's view
int s_running = -1;
std::atomic<bool> s_gameMutes{false};
std::atomic<bool> s_muted{false};           // a mute went through
std::atomic<double> s_keepUntilMs{0};       // set every tick, so a session's end or a stopped tick gives the mute back to the game
std::atomic<int> s_stopped{0};

uintptr_t Exe() { static const uintptr_t b = reinterpret_cast<uintptr_t>(GetModuleHandleW(nullptr)); return b; }

void MuteDetour(void* device) {   // from the window procedure: no engine work here
    if (!s_gameMutes.load() && EngineBridge::NowMs() < s_keepUntilMs.load()) { ++s_stopped; return; }
    s_muted = true;
    s_mute(device);
}

uint8_t* Device() {
    uint8_t* engine = *reinterpret_cast<uint8_t**>(Exe() + RVA_GEngine);
    uint8_t* client = engine ? *reinterpret_cast<uint8_t**>(engine + Engine_Client) : nullptr;
    if (!client) return nullptr;
    auto get = *reinterpret_cast<uint8_t* (**)(void*)>(*reinterpret_cast<uint8_t**>(client) + Client_SlotGetAudioDevice);
    uint8_t* dev = get(client);
    return dev && *reinterpret_cast<uintptr_t*>(dev) == Exe() + RVA_WwiseDeviceVtable ? dev : nullptr;
}

void TryHook() {
    s_tried = true;
    const uintptr_t vt = Exe() + RVA_WwiseDeviceVtable, target = Exe() + RVA_WwiseGameMute;
    if (*reinterpret_cast<uintptr_t*>(vt + WwiseDevice_SlotMute) != target || *reinterpret_cast<uintptr_t*>(vt + WwiseDevice_SlotUnMute) != Exe() + RVA_WwiseGameUnMute) {
        Log("FocusSound: the sound device's table isn't the expected one: the game mutes itself without the focus, as before");
        return;
    }
    void* t = reinterpret_cast<void*>(target);
    MH_STATUS st = MH_CreateHook(t, reinterpret_cast<void*>(&MuteDetour), reinterpret_cast<void**>(&s_mute));
    if (st == MH_OK) st = MH_EnableHook(t);
    Log(std::string("FocusSound: hook of the sound device's Game_Mute: ") + (st == MH_OK ? "in place" : "FAILED"));
    if (st != MH_OK) s_mute = nullptr;
}
} // namespace

void Tick() {
    if (!s_tried) {
        TryHook();
        s_muted = *reinterpret_cast<int32_t*>(Exe() + RVA_AppActive) == 0;   // unfocused before the hook: the mute is on already
    }
    if (!s_mute) return;
    s_keepUntilMs = EngineBridge::NowMs() + 10000.0;   // a long load stops the ticks; a mute after that is undone below
    const bool unfocused = *reinterpret_cast<int32_t*>(Exe() + RVA_AppActive) == 0;
    if (!unfocused) s_muted = false;                    // the game's own Game_UnMute has run
    uint8_t* dev = unfocused ? Device() : nullptr;
    if (dev && s_muted && !s_gameMutes) {
        s_muted = false;
        (*reinterpret_cast<DeviceFn*>(*reinterpret_cast<uint8_t**>(dev) + WwiseDevice_SlotUnMute))(dev);
        Log("FocusSound: the sound was muted for the lost focus already: on again (co-op)");
    }
    const int running = dev ? static_cast<int>(*reinterpret_cast<uint32_t*>(dev + WwiseDevice_Flags330) & 1u) : -1;
    static int s_logs = 0;
    if ((unfocused != s_unfocused || (unfocused && running != s_running)) && s_logs < 40) {
        ++s_logs;
        Log(std::string("FocusSound: ") + (unfocused ? "without the focus" : "the focus is back") + "; " + Describe());
    }
    s_unfocused = unfocused;
    s_running = running;
}

void SetGameMutes(bool on) { s_gameMutes = on; }

std::string Describe() {
    uint8_t* dev = Device();
    return std::string(s_gameMutes ? "1 (the game mutes itself, as up to v0.21.267)" : "0 (the sound stays on in co-op)") + ", hook " + (s_mute ? "in place" : "none") +
           ", mutes stopped " + std::to_string(s_stopped.load()) + ", muted " + (s_muted ? "yes" : "no") + ", sound device " +
           (!dev ? "none" : (*reinterpret_cast<uint32_t*>(dev + WwiseDevice_Flags330) & 1u) ? "running" : "paused");
}
} // namespace FocusSound
