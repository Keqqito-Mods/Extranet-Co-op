#pragma once
// v0.20.66 (user decision D1, 6 Nov ~16:10: "the gamepad in ME1 too", as ME3 v0.18.77's src/Game/LE3/PadCombos.hpp): the mod's own actions
// on a controller in the ports, as Back + a button, beside the keyboard keys (which stay). The game reads the pad itself too, so every
// combo starts with Back held.
//   Back + A/B/X/Y        votes 1-4          Back + D-pad Left/Right   votes 5-6
//   Back + D-pad Up/Down  the host's hub prompt: accept / decline
//   hold Back (0.7 s)     the co-op squad menu (clients; user decision 7 Nov, as ME3 v0.18.84: Back + Start opened the game's own menu too)
// Game thread (Gamepad::Poll runs once per tick, EngineBridge). A namespace of its own: LE3's PadCombo never shares a build with it.

#include <cstdint>

#include "Gamepad.hpp"

namespace ME3Coop {
namespace PortPad {

constexpr uint32_t kBack = 0x0020, kStart = 0x0010;
constexpr double kSquadMenuHoldMs = 700.0;
constexpr uint32_t kA = 0x1000, kB = 0x2000, kX = 0x4000, kY = 0x8000;
constexpr uint32_t kUp = 0x0001, kDown = 0x0002, kLeft = 0x0004, kRight = 0x0008;
constexpr uint32_t kVote[6] = { kA, kB, kX, kY, kLeft, kRight };
constexpr const char* kVoteName[6] = { "Back+A", "Back+B", "Back+X", "Back+Y", "Back+Left", "Back+Right" };

inline bool Down(uint32_t button) { return Gamepad::Get().Down(kBack | button); }
inline bool Pressed(uint32_t button) { return Gamepad::Get().Pressed(kBack | button); }
// Back held with no other button
inline bool OnlyBack() {
    if (!Gamepad::Get().Down(kBack)) return false;
    for (uint32_t b = 1; b <= 0x8000; b <<= 1)
        if (b != kBack && Gamepad::Get().Down(b)) return false;
    return true;
}
// v0.20.69 (ME2 QA's 000878: Back + D-pad Up answered the hub prompt and also pinged): a single pad binding of ours (ping, use) is
// held only while Back is up, unless the binding itself includes Back
inline bool Single(uint32_t binding) {
    return Gamepad::Get().Down(binding) && ((binding & kBack) || !Gamepad::Get().Down(kBack));
}

} // namespace PortPad
} // namespace ME3Coop
