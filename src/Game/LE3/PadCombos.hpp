#pragma once
// v0.18.77 (user decision 6 Nov ~14:40, gamepad support): the mod's own actions on a controller, as Back + a button, beside
// the keyboard keys (which stay). The game reads the pad itself too, so every combo starts with Back held.
//   Back + A/B/X/Y        votes 1-4          Back + D-pad Left/Right   votes 5-6
//   Back + D-pad Up/Down  the host's hub prompt: accept / decline
//   hold Back (0.7 s)     the co-op squad menu (clients; v0.18.84, user decision 7 Nov ~00:50: Back + Start opened the game's
//                         pause menu, Console_Menu, in the 6 Nov session (problem 5), and LB is the game's quick power 1 /
//                         weapon wheel; Back alone is the game's quick save, which does nothing for a client)
// Game thread (Gamepad::Poll runs once per tick).

#include <cstdint>

#include "Gamepad.hpp"

namespace ME3Coop {
namespace PadCombo {

constexpr uint32_t kBack = 0x0020, kStart = 0x0010;
constexpr double kSquadMenuHoldMs = 700.0;
constexpr uint32_t kA = 0x1000, kB = 0x2000, kX = 0x4000, kY = 0x8000;
constexpr uint32_t kUp = 0x0001, kDown = 0x0002, kLeft = 0x0004, kRight = 0x0008;
constexpr uint32_t kVote[6] = { kA, kB, kX, kY, kLeft, kRight };
constexpr const char* kVoteName[6] = { "Back+A", "Back+B", "Back+X", "Back+Y", "Back+Left", "Back+Right" };

inline bool Down(uint32_t button) { return Gamepad::Get().Down(kBack | button); }
inline bool Pressed(uint32_t button) { return Gamepad::Get().Pressed(kBack | button); }
// v0.18.83 (ME2 QA 000878, ME1 Code): a single pad binding (ping, padUse) counts only while Back is up, so Back + D-pad Up (the
// host prompt) doesn't also ping and Back + A (vote 1) doesn't also loot or use; a binding that itself holds Back is left as it is.
// v0.18.84: Back held with no other button
inline bool OnlyBack() {
    if (!Gamepad::Get().Down(kBack)) return false;
    for (uint32_t b = 1; b <= 0x8000; b <<= 1)
        if (b != kBack && Gamepad::Get().Down(b)) return false;
    return true;
}
inline bool Single(uint32_t button) {
    return button && Gamepad::Get().Down(button) && ((button & kBack) || !Gamepad::Get().Down(kBack));
}

} // namespace PadCombo
} // namespace ME3Coop
