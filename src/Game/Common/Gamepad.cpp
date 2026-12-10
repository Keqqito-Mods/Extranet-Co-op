#include "Gamepad.hpp"

#include <windows.h>
#include <xinput.h>

#include "Core/Log.hpp"
#include "Util/KeyNames.hpp"
#include "EngineBridge.hpp"
#include "GameState.hpp"

namespace ME3Coop {

Gamepad& Gamepad::Get() {
    static Gamepad instance;
    return instance;
}

bool Gamepad::GameFocused() {
    HWND fg = GetForegroundWindow();
    if (!fg) return false;
    DWORD pid = 0;
    GetWindowThreadProcessId(fg, &pid);
    return pid == GetCurrentProcessId();
}

bool Gamepad::KeyDown(uint32_t binding) {
    const uint8_t vk = KeyVk(binding);
    if (!vk || !GameFocused() || (GetAsyncKeyState(vk) & 0x8000) == 0) return false;
    const bool alt = (GetAsyncKeyState(VK_MENU) & 0x8000) != 0, ctrl = (GetAsyncKeyState(VK_CONTROL) & 0x8000) != 0,
               shift = (GetAsyncKeyState(VK_SHIFT) & 0x8000) != 0;
    // v0.11.1: a modifier key bound on its own (the game's action on Left Shift) holds its own modifier down.
    const bool isAlt = vk == VK_MENU || vk == VK_LMENU || vk == VK_RMENU;
    const bool isCtrl = vk == VK_CONTROL || vk == VK_LCONTROL || vk == VK_RCONTROL;
    const bool isShift = vk == VK_SHIFT || vk == VK_LSHIFT || vk == VK_RSHIFT;
    return (isAlt || alt == ((binding & kKeyAlt) != 0)) && (isCtrl || ctrl == ((binding & kKeyCtrl) != 0)) &&
           (isShift || shift == ((binding & kKeyShift) != 0));
}

void Gamepad::Poll() {
    PollPad();
    if (m_simMask) {   // v0.18.78 (probe padpress): a simulated hold on top of the real pad
        if (EngineBridge::NowMs() < m_simUntilMs) { m_buttons |= m_simMask; m_published.store(m_buttons); }
        else m_simMask = 0;
    }
    m_simPublished.store(m_simMask);   // v0.18.79: ImGui's pad navigation reads XInput itself; Hooks feeds it these
}

void Gamepad::PollPad() {
    m_prev = m_buttons;
    m_buttons = 0;
    m_published.store(0);
    if (!GameState::Get().Settings().padEnabled.load()) { m_pad = -1; return; }
    if (!m_loadTried) {
        m_loadTried = true;
        for (const wchar_t* dll : { L"xinput1_4.dll", L"xinput1_3.dll", L"xinput9_1_0.dll" }) {
            if (HMODULE h = LoadLibraryW(dll)) {
                m_getState = reinterpret_cast<GetStateFn>(reinterpret_cast<void*>(GetProcAddress(h, "XInputGetState")));
                if (m_getState) {
                    char name[64];
                    WideCharToMultiByte(CP_UTF8, 0, dll, -1, name, sizeof(name), nullptr, nullptr);
                    Log(std::string("Gamepad: XInput from ") + name);
                    break;
                }
            }
        }
        if (!m_getState) Log("Gamepad: no XInput DLL; controller actions off");
    }
    if (!m_getState) return;
    const double now = EngineBridge::NowMs();
    XINPUT_STATE st{};
    if (m_pad >= 0) {
        if (m_getState(static_cast<unsigned long>(m_pad), &st) != ERROR_SUCCESS) {
            Log("Gamepad: controller " + std::to_string(m_pad) + " disconnected");
            m_pad = -1;
            m_nextScanMs = now + 2000.0;
            return;
        }
    } else {
        if (now < m_nextScanMs) return;
        m_nextScanMs = now + 2000.0;
        for (int i = 0; i < 4; ++i) {
            if (m_getState(static_cast<unsigned long>(i), &st) == ERROR_SUCCESS) {
                m_pad = i;
                Log("Gamepad: controller " + std::to_string(i) + " connected");
                break;
            }
        }
        if (m_pad < 0) return;
    }
    if (GameFocused()) m_buttons = st.Gamepad.wButtons;
    m_published.store(m_buttons);
}

} // namespace ME3Coop
