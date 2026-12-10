#pragma once
// D3D11 Present / ResizeBuffers hooks (ImGui overlay) and the game window's WndProc.
// Neither touches engine memory: Present only draws the overlay, WndProc only handles the
// overlay toggle, power hotkeys and ImGui input capture.

#include <Windows.h>
#include <cstdint>
#include <functional>
#include "Log.hpp"

struct ID3D11Device;   // d3d11.h, for Hooks::Device()

namespace ME3Coop {

class Hooks {
public:
    static Hooks& Get();
    bool Initialize();        // requires MH_Initialize() to have succeeded
    void Shutdown();
    // v0.18.8 (C9 probe): the game's D3D11 device once Present has run (nullptr before). Creating resources on it is
    // free-threaded; the immediate context is the render thread's only.
    static ::ID3D11Device* Device();
    // v0.18.10 (WORKLIST_2026-10-23 B5: `menuprobe tex` crashed the game in the NVIDIA driver when it made D3D11 objects on
    // the game thread, RUNT 000220): D3D11 work runs on the render thread only. A task queued here runs at the next
    // Present, before the overlay draws (also while it is hidden). Any thread may queue.
    static void QueueRenderTask(std::function<void()> task);
    // the runtime's ID3D11Texture2D / ID3D11ShaderResourceView vtables, taken once on the render thread right after
    // ImGui's own device objects (nullptr before): a pointer whose first word is one of them is that kind of object
    static void RefVtables(void*& texture, void*& view);
    // v0.21.127 (ME1 G9, the 25 Nov session: "if clients get out with Q instead, the game becomes extremely buggy: block it"): a virtual
    // key whose key-down (WM_KEYDOWN / WM_SYSKEYDOWN) the game's window doesn't get while set; key-ups always pass. 0 = none. Any thread.
    static void SetBlockedKeyDown(uint32_t vk);
    // v0.21.143 (ME1 J4): the game window's last mouse-wheel step: -1 up (towards the user), +1 down, 0 none yet; `ms` = GetTickCount64
    // then. NoteWheel records one (WndProc, or a probe standing in for the wheel). Any thread.
    static int LastWheel(unsigned long long& ms);
    static void NoteWheel(int dir);

private:
    Hooks() = default;
    bool m_initialized = false;
};

} // namespace ME3Coop
