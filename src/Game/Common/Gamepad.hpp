#pragma once
// Polled input for mod actions (v0.6.0, roadmap stage 1 item 15). Game thread.
//
//   * Gamepad: XInput (xinput1_4.dll, else xinput1_3 / xinput9_1_0, through LoadLibrary: no new link
//     library). The first connected controller; a missing one is re-checked every 2 s (XInputGetState
//     on an empty slot is slow). Defaults: A = revive (the game's action button, like Space), D-pad up
//     = ping (free in gameplay; D-pad down is the game's own revive power).
//   * Keys: a binding from CoopSettings is down when its key and exactly its modifiers are held.
// Only while the game window has focus.

#include <atomic>
#include <cstdint>

namespace ME3Coop {

class Gamepad {
public:
    static Gamepad& Get();
    void Poll();                                   // once per game tick
    // v0.18.78 (ME3 QA: no controller on Runt): probe `padpress`: these buttons count as held until untilMs, ORed into the
    // polled state on the same path the real pad takes (focus not needed)
    void Simulate(uint16_t mask, double untilMs) { m_simMask = mask; m_simUntilMs = untilMs; }
    bool Down(uint32_t mask) const { return mask && (m_buttons & mask) == mask; }
    bool Pressed(uint32_t mask) const { return mask && (m_buttons & mask) == mask && (m_prev & mask) != mask; }
    bool Connected() const { return m_pad >= 0 || m_simMask != 0; }
    uint16_t ButtonsAnyThread() const { return m_published.load(); }   // for press-to-bind in the overlay
    uint16_t SimButtonsAnyThread() const { return m_simPublished.load(); }   // v0.18.79: padpress's held buttons (render thread: ImGui nav)
    static bool KeyDown(uint32_t binding);         // polled keyboard/mouse binding (modifiers must match)
    static bool GameFocused();

private:
    Gamepad() = default;
    using GetStateFn = unsigned long (__stdcall*)(unsigned long, void*);
    GetStateFn m_getState = nullptr;
    bool m_loadTried = false;
    int m_pad = -1;                                // controller index, -1 none
    double m_nextScanMs = 0;
    uint16_t m_buttons = 0, m_prev = 0;
    uint16_t m_simMask = 0;                        // v0.18.78: probe padpress
    double m_simUntilMs = 0;
    void PollPad();
    std::atomic<uint16_t> m_published{0};
    std::atomic<uint16_t> m_simPublished{0};      // v0.18.79
};

} // namespace ME3Coop
