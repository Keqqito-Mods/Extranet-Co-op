#include "Hooks.hpp"
#include "Core/GameInfo.hpp"
#include "Core/CrashDump.hpp"

#include <MinHook.h>
#include <d3d11.h>
#include <dxgi.h>
#include <dxgi1_2.h>
#include <atomic>
#include <chrono>
#include <mutex>
#include <thread>
#include <vector>

#include <imgui.h>
#include <imgui_impl_dx11.h>
#include <imgui_impl_win32.h>

#include "GameLayer.hpp"
#include "EngineBridge.hpp"
#include "GameState.hpp"
#include "Gamepad.hpp"
#include "Network/NetManager.hpp"
#include "UI/LobbyUI.hpp"
#include "UI/PictureCache.hpp"
#include "Util/KeyNames.hpp"

extern IMGUI_IMPL_API LRESULT ImGui_ImplWin32_WndProcHandler(HWND hWnd, UINT msg, WPARAM wParam, LPARAM lParam);

namespace ME3Coop {

typedef HRESULT(__stdcall* tPresent)(IDXGISwapChain*, UINT, UINT);
typedef HRESULT(__stdcall* tResizeBuffers)(IDXGISwapChain*, UINT, UINT, UINT, DXGI_FORMAT, UINT);
static tPresent oPresent = nullptr;
static tResizeBuffers oResizeBuffers = nullptr;
static void* g_presentTarget = nullptr;
static void* g_resizeTarget = nullptr;
// v0.18.33 (WORKLIST_2026-10-28c F1): Present comes from the game's own swap chain, caught at the factory's CreateSwapChain
typedef HRESULT(__stdcall* tCreateSwapChain)(void*, IUnknown*, DXGI_SWAP_CHAIN_DESC*, IDXGISwapChain**);
typedef HRESULT(__stdcall* tCreateSwapChainForHwnd)(void*, IUnknown*, HWND, const void*, const void*, void*, IDXGISwapChain**);
static tCreateSwapChain oCreateSwapChain = nullptr;
static tCreateSwapChainForHwnd oCreateSwapChainForHwnd = nullptr;
static void* g_createTarget = nullptr;
static void* g_createHwndTarget = nullptr;
static std::mutex g_hookMu;
static std::atomic<bool> g_presentHooked{false};
static thread_local bool t_ownDevice = false;   // our fallback device's swap chain isn't the game's

static ID3D11Device* g_device = nullptr;
static ID3D11DeviceContext* g_context = nullptr;
static ID3D11RenderTargetView* g_rtv = nullptr;
static HWND g_window = nullptr;
static WNDPROC g_origWndProc = nullptr;
static bool g_imguiReady = false;
static std::atomic<uint32_t> g_blockedKeyDown{0};   // v0.21.127 (ME1 G9): Hooks::SetBlockedKeyDown
static std::atomic<int> g_wheelDir{0};               // v0.21.143 (ME1 J4): Hooks::LastWheel
static std::atomic<unsigned long long> g_wheelMs{0};
static std::mutex g_renderTaskMu;                       // v0.18.10 (B5)
static std::vector<std::function<void()>> g_renderTasks;
static void* g_vtTexture = nullptr;
static void* g_vtView = nullptr;

// v0.18.10 (B5): the reference vtables, from a 4x4 texture and its view made and released here (the render thread)
static void TakeRefVtables() {
    if (!g_device) return;
    D3D11_TEXTURE2D_DESC td{};
    td.Width = td.Height = 4; td.MipLevels = td.ArraySize = 1; td.Format = DXGI_FORMAT_R8G8B8A8_UNORM;
    td.SampleDesc.Count = 1; td.Usage = D3D11_USAGE_DEFAULT; td.BindFlags = D3D11_BIND_SHADER_RESOURCE;
    ID3D11Texture2D* tex = nullptr;
    ID3D11ShaderResourceView* srv = nullptr;
    if (SUCCEEDED(g_device->CreateTexture2D(&td, nullptr, &tex)) && SUCCEEDED(g_device->CreateShaderResourceView(tex, nullptr, &srv))) {
        g_vtTexture = *reinterpret_cast<void**>(tex);
        g_vtView = *reinterpret_cast<void**>(srv);
    }
    if (srv) srv->Release();
    if (tex) tex->Release();
    Log(std::string("Hooks: D3D11 reference objects ") + (g_vtView ? "taken" : "NOT made") + " (render thread)");
}

static void RunRenderTasks() {
    std::vector<std::function<void()>> tasks;
    {
        std::lock_guard<std::mutex> lk(g_renderTaskMu);
        if (g_renderTasks.empty()) return;
        tasks.swap(g_renderTasks);
    }
    for (auto& t : tasks) t();
}

static void ToggleOverlay() {
    static auto last = std::chrono::steady_clock::now() - std::chrono::seconds(1);
    auto now = std::chrono::steady_clock::now();
    if (now - last < std::chrono::milliseconds(250)) return;
    last = now;
    LobbyUI::Get().ToggleVisibility();
    GameState::Get().overlayVisible.store(LobbyUI::Get().IsVisible());   // v0.6.0: ping key waits while open
}

// v0.6.0 (item 15): a WM_(SYS)KEYDOWN matches a binding when the key is the same and exactly the
// binding's modifiers are held (Alt arrives as WM_SYSKEYDOWN). Mouse-button bindings never match here.
static bool KeyMatches(uint32_t binding, UINT msg, WPARAM wParam) {
    if (msg != WM_KEYDOWN && msg != WM_SYSKEYDOWN) return false;
    const uint8_t vk = KeyVk(binding);
    if (!vk || vk < 0x08 || wParam != vk) return false;
    const bool alt = GetKeyState(VK_MENU) < 0, ctrl = GetKeyState(VK_CONTROL) < 0, shift = GetKeyState(VK_SHIFT) < 0;
    return alt == ((binding & kKeyAlt) != 0) && ctrl == ((binding & kKeyCtrl) != 0) && shift == ((binding & kKeyShift) != 0);
}

static LRESULT CALLBACK hkWndProc(HWND hWnd, UINT msg, WPARAM wParam, LPARAM lParam) {
    static bool tagged = false;
    // v0.18.15 (WORKLIST_2026-10-25 L12.6: Player 3's game-thread lines all read [W]): the game can run its window procedure
    // on the game thread, whose [G] stays
    if (!tagged) { SetThreadTagIfUnset('W'); tagged = true; }
    if (msg == WM_DESTROY) CrashDump::NoteExiting("its window closed");   // v0.18.6: the exit runs on without ticks
    CoopSettings& keys = GameState::Get().Settings();
    const bool repeat = (lParam & (1 << 30)) != 0;
    const bool capturing = LobbyUI::Get().CapturingKey();   // press-to-bind in Settings: mod hotkeys pause

    // Press-to-bind takes the key from the message itself (polling once a frame missed quick taps:
    // Cowork single-PC run, "the first key pressed after Change was ignored"). Modifier keys alone
    // don't finish a capture; the key pressed with them does.
    if (capturing) {
        uint32_t vk = 0;
        if ((msg == WM_KEYDOWN || msg == WM_SYSKEYDOWN) && !repeat && wParam != VK_SHIFT && wParam != VK_CONTROL && wParam != VK_MENU)
            vk = static_cast<uint32_t>(wParam);
        else if (msg == WM_MBUTTONDOWN) vk = VK_MBUTTON;
        else if (msg == WM_XBUTTONDOWN) vk = GET_XBUTTON_WPARAM(wParam) == XBUTTON1 ? VK_XBUTTON1 : VK_XBUTTON2;
        if (vk && vk < 0x100) {
            if (GetKeyState(VK_MENU) < 0) vk |= kKeyAlt;
            if (GetKeyState(VK_CONTROL) < 0) vk |= kKeyCtrl;
            if (GetKeyState(VK_SHIFT) < 0) vk |= kKeyShift;
            LobbyUI::Get().CaptureKey(vk);
            return 0;
        }
    }

    if (!capturing && (KeyMatches(keys.keyOverlay.load(), msg, wParam) || KeyMatches(keys.keyOverlay2.load(), msg, wParam))) {
        ToggleOverlay();
        return 0;
    }

#if ME_GAME == 3
    // v0.18.4 (WORKLIST_2026-10-20d S3.1): a client in a conversation the host runs: the wheel's select/interrupt mouse
    // buttons, the mouse itself (highlight) and Space (skip) don't reach the game; the host picks, votes use 1-6.
    if (GameState::Get().blockConversationInput.load() && !LobbyUI::Get().IsVisible()) {
        if (msg == WM_LBUTTONDOWN || msg == WM_LBUTTONUP || msg == WM_RBUTTONDOWN || msg == WM_RBUTTONUP || msg == WM_LBUTTONDBLCLK ||
            msg == WM_RBUTTONDBLCLK || (msg == WM_KEYDOWN && wParam == VK_SPACE))
            return 0;
        if (msg == WM_INPUT) return DefWindowProcW(hWnd, msg, wParam, lParam);
    }
#endif
    // v0.19.70 (ME2 Code; user decision 5 Nov ~10:20): every game has its squad menu window (ports: PortUI).
    // v0.18.5 (WORKLIST_2026-10-20c S1): the squad menu. Its key opens/closes it (co-op players only); Escape closes it.
    // While it is open the game gets no key-down, character, mouse or raw input (key-ups pass, so nothing sticks):
    // everything goes to ImGui. The game thread holds the squadmate still (SquadMenu::Tick).
    {
        std::atomic<bool>& menu = GameState::Get().squadMenuOpen;
        if (!capturing && !repeat && KeyMatches(keys.keySquadMenu.load(), msg, wParam) && (menu.load() || NetManager::Get().IsClient())) {
            menu.store(!menu.load());
            return 0;
        }
        static bool cursorLogged = false;
        if (!menu.load()) cursorLogged = false;
        if (menu.load() && g_imguiReady) {
            if (msg == WM_KEYDOWN && wParam == VK_ESCAPE && !LobbyUI::Get().CapturingKey()) { menu.store(false); return 0; }
            // 12 Nov (the user: the squad menu alone gave no usable mouse; with the overlay open as well it did): the game
            // answers WM_SETCURSOR by hiding the pointer. The overlay path below hands it to ImGui first (an arrow, and the
            // game never sees it); the squad menu now does the same. Logged once per opening with the pointer's state.
            if (msg == WM_SETCURSOR) {
                const bool shown = ImGui_ImplWin32_WndProcHandler(hWnd, msg, wParam, lParam) != 0;
                if (!cursorLogged) {
                    cursorLogged = true;
                    CURSORINFO ci{}; ci.cbSize = sizeof(ci);
                    RECT clip{}, client{};
                    GetCursorInfo(&ci);
                    GetClipCursor(&clip);
                    GetClientRect(hWnd, &client);
                    Log(std::string("Hooks: squad menu pointer: WM_SETCURSOR ") + (shown ? "answered by the menu (arrow)" : "passed to the game") +
                        ", cursor " + ((ci.flags & CURSOR_SHOWING) ? "showing" : "hidden") + " at " + std::to_string(ci.ptScreenPos.x) + "," +
                        std::to_string(ci.ptScreenPos.y) + ", clip " + std::to_string(clip.right - clip.left) + "x" + std::to_string(clip.bottom - clip.top) +
                        ", window " + std::to_string(client.right) + "x" + std::to_string(client.bottom));
                }
                if (shown) return 1;
            }
            if (msg == WM_KEYUP || msg == WM_SYSKEYUP) {
                ImGui_ImplWin32_WndProcHandler(hWnd, msg, wParam, lParam);
                return CallWindowProcW(g_origWndProc, hWnd, msg, wParam, lParam);
            }
            const bool input = msg == WM_KEYDOWN || msg == WM_SYSKEYDOWN || msg == WM_CHAR || msg == WM_SYSCHAR || msg == WM_INPUT ||
                               (msg >= WM_MOUSEFIRST && msg <= WM_MOUSELAST);
            if (input) {
                ImGui_ImplWin32_WndProcHandler(hWnd, msg, wParam, lParam);
                return msg == WM_INPUT ? DefWindowProcW(hWnd, msg, wParam, lParam) : 0;
            }
        }
    }

    // Real-time power hotkeys for clients: Alt+1..Alt+4 by default (WM_SYSKEYDOWN because of Alt).
    if (!capturing && !repeat && NetManager::Get().IsClient() && keys.powerHotkeys.load()) {
        for (int idx = 0; idx < 4; ++idx) {
            if (!KeyMatches(keys.keyPower[idx].load(), msg, wParam)) continue;
            EngineBridge::Get().QueueGameThreadTask([idx] { GameLayer::RequestPower(idx); });
            return 0;
        }
    }

    // v0.6.0 chat: Enter (by default) opens a one-line input while a session runs (overlay closed).
    // While it is open, ImGui gets the keyboard and the game gets no key-downs or characters
    // (key-ups always pass, so no key sticks). The render thread closes it on Enter (send) or Esc.
    if (g_imguiReady && !LobbyUI::Get().IsVisible()) {
        // v0.11.1 (automated run R7: Enter at the Normandy elevator console opened the chat instead of the
        // deck): only in normal play (game mode 0) or before the game mode is known; menus, wheels,
        // conversations and the galaxy map keep their Enter.
        const int gameMode = EngineBridge::Get().PublishedGameMode();
        if (!LobbyUI::Get().ChatOpen() && !repeat && KeyMatches(keys.keyChat.load(), msg, wParam) &&
            NetManager::Get().IsActive() && keys.chatEnabled.load() && (gameMode == 0 || gameMode == -1)) {
            LobbyUI::Get().OpenChat();
            return 0;
        }
        // v0.11.0 (two-PC: the chat box closed itself from the second opening on): key-ups go to ImGui even
        // with the chat closed; otherwise it still thought Enter was held and its key repeat "sent" the next line.
        if (!LobbyUI::Get().ChatOpen() && (msg == WM_KEYUP || msg == WM_SYSKEYUP)) ImGui_ImplWin32_WndProcHandler(hWnd, msg, wParam, lParam);
        if (LobbyUI::Get().ChatOpen()) {
            ImGui_ImplWin32_WndProcHandler(hWnd, msg, wParam, lParam);
            if (msg == WM_KEYDOWN || msg == WM_CHAR || msg == WM_SYSKEYDOWN || msg == WM_SYSCHAR) return 0;
        }
    }

    if (LobbyUI::Get().IsVisible() && g_imguiReady) {
        if (ImGui_ImplWin32_WndProcHandler(hWnd, msg, wParam, lParam)) return 1;
        ImGuiIO& io = ImGui::GetIO();
        if (io.WantCaptureMouse && msg >= WM_MOUSEFIRST && msg <= WM_MOUSELAST) return 1;
        // Swallow key-down/char while typing, but always let key-ups through so the game
        // never ends up with a stuck key.
        if (io.WantCaptureKeyboard && (msg == WM_KEYDOWN || msg == WM_CHAR || msg == WM_SYSKEYDOWN)) return 1;
    }
    if (msg == WM_MOUSEWHEEL) Hooks::NoteWheel(GET_WHEEL_DELTA_WPARAM(wParam) > 0 ? -1 : 1);   // v0.21.143 (ME1 J4); the game still gets it
    // v0.21.127 (ME1 G9): a blocked key's key-down never reaches the game (its key-up does, so nothing sticks)
    if ((msg == WM_KEYDOWN || msg == WM_SYSKEYDOWN) && wParam != 0 && static_cast<uint32_t>(wParam) == g_blockedKeyDown.load(std::memory_order_relaxed)) return 0;
    return CallWindowProcW(g_origWndProc, hWnd, msg, wParam, lParam);
}

void Hooks::SetBlockedKeyDown(uint32_t vk) { g_blockedKeyDown.store(vk, std::memory_order_relaxed); }
void Hooks::NoteWheel(int dir) { g_wheelMs.store(GetTickCount64(), std::memory_order_relaxed); g_wheelDir.store(dir, std::memory_order_relaxed); }
int Hooks::LastWheel(unsigned long long& ms) { ms = g_wheelMs.load(std::memory_order_relaxed); return g_wheelDir.load(std::memory_order_relaxed); }

static void CreateRenderTarget(IDXGISwapChain* sc) {
    ID3D11Texture2D* back = nullptr;
    if (SUCCEEDED(sc->GetBuffer(0, __uuidof(ID3D11Texture2D), reinterpret_cast<void**>(&back))) && back) {
        g_device->CreateRenderTargetView(back, nullptr, &g_rtv);
        back->Release();
    }
}

static void CleanupRenderTarget() {
    if (g_rtv) { g_rtv->Release(); g_rtv = nullptr; }
}

static HRESULT __stdcall hkPresent(IDXGISwapChain* sc, UINT syncInterval, UINT flags) {
    if (!g_imguiReady) {
        SetThreadTag('R');
        if (SUCCEEDED(sc->GetDevice(__uuidof(ID3D11Device), reinterpret_cast<void**>(&g_device)))) {
            g_device->GetImmediateContext(&g_context);
            DXGI_SWAP_CHAIN_DESC desc{};
            sc->GetDesc(&desc);
            g_window = desc.OutputWindow;
            g_origWndProc = reinterpret_cast<WNDPROC>(SetWindowLongPtrW(g_window, GWLP_WNDPROC, reinterpret_cast<LONG_PTR>(hkWndProc)));

            IMGUI_CHECKVERSION();
            ImGui::CreateContext();
            ImGui::GetIO().ConfigFlags |= ImGuiConfigFlags_NavEnableKeyboard;
            ImGui::GetIO().ConfigFlags |= ImGuiConfigFlags_NavEnableGamepad;   // v0.18.77 (user decision 6 Nov): the overlay and menus by pad
            ImGui::GetIO().IniFilename = nullptr;
            LobbyUI::InitStyle();   // v0.10.0 item 6.7: fonts; LobbyUI applies the theme on its first frame
            ImGui_ImplWin32_Init(g_window);
            ImGui_ImplDX11_Init(g_device, g_context);
            CreateRenderTarget(sc);
            g_imguiReady = true;
            Log("Hooks: ImGui overlay ready (render thread tid " + std::to_string(GetCurrentThreadId()) + ")");
            CrashDump::NoteThread("render");   // v0.18.6 (T1.3)
            TakeRefVtables();                  // v0.18.10 (B5)
        }
    }
    if (g_imguiReady) RunRenderTasks();        // v0.18.10 (B5): queued D3D11 work

    // v0.4.8: also draw while the downed screen is up (run 8: it never showed with the overlay hidden).
    bool gameMenu = false;
    gameMenu = GameState::Get().squadMenuOpen.load();   // v0.18.5: the squad menu draws with the overlay hidden
    if (g_imguiReady && (LobbyUI::Get().IsVisible() || LobbyUI::Get().WantsScreenOverlay() || gameMenu)) {
        ImGui_ImplDX11_NewFrame();
        ImGui_ImplWin32_NewFrame();
        {   // v0.18.79 (ME3 QA 000829): the probe's simulated pad buttons as ImGui gamepad keys (the backend reads only a real pad)
            static uint16_t s_simWas = 0;
            const uint16_t sim = Gamepad::Get().SimButtonsAnyThread();
            ImGuiIO& io = ImGui::GetIO();
            if (sim) io.BackendFlags |= ImGuiBackendFlags_HasGamepad;
            if (sim != s_simWas) {
                static const struct { uint16_t mask; ImGuiKey key; } kMap[] = {
                    { 0x0001, ImGuiKey_GamepadDpadUp }, { 0x0002, ImGuiKey_GamepadDpadDown }, { 0x0004, ImGuiKey_GamepadDpadLeft },
                    { 0x0008, ImGuiKey_GamepadDpadRight }, { 0x0010, ImGuiKey_GamepadStart }, { 0x0020, ImGuiKey_GamepadBack },
                    { 0x0100, ImGuiKey_GamepadL1 }, { 0x0200, ImGuiKey_GamepadR1 }, { 0x1000, ImGuiKey_GamepadFaceDown },
                    { 0x2000, ImGuiKey_GamepadFaceRight }, { 0x4000, ImGuiKey_GamepadFaceLeft }, { 0x8000, ImGuiKey_GamepadFaceUp },
                };
                for (const auto& m : kMap) if ((sim ^ s_simWas) & m.mask) io.AddKeyEvent(m.key, (sim & m.mask) != 0);
                s_simWas = sim;
            }
        }
        ImGui::NewFrame();
        LobbyUI::Get().Render();
        ImGui::Render();
        if (g_rtv) {
            g_context->OMSetRenderTargets(1, &g_rtv, nullptr);
            ImGui_ImplDX11_RenderDrawData(ImGui::GetDrawData());
        }
    }
    return oPresent(sc, syncInterval, flags);
}

static HRESULT __stdcall hkResizeBuffers(IDXGISwapChain* sc, UINT count, UINT w, UINT h, DXGI_FORMAT fmt, UINT flags) {
    CleanupRenderTarget();
    HRESULT hr = oResizeBuffers(sc, count, w, h, fmt, flags);
    if (g_device) CreateRenderTarget(sc);
    return hr;
}

Hooks& Hooks::Get() {
    static Hooks instance;
    return instance;
}

ID3D11Device* Hooks::Device() { return g_device; }

void Hooks::QueueRenderTask(std::function<void()> task) {
    std::lock_guard<std::mutex> lk(g_renderTaskMu);
    if (g_renderTasks.size() < 64) g_renderTasks.push_back(std::move(task));
}

void Hooks::RefVtables(void*& texture, void*& view) { texture = g_vtTexture; view = g_vtView; }

// Present and ResizeBuffers from a swap chain's vtable (every DXGI swap chain shares them). Once only; any thread.
static bool HookPresentFrom(IDXGISwapChain* swap, const char* how) {
    std::lock_guard<std::mutex> lk(g_hookMu);
    if (g_presentHooked.load()) return true;
    void** vt = *reinterpret_cast<void***>(swap);
    g_presentTarget = vt[8];
    g_resizeTarget = vt[13];
    const bool ok = MH_CreateHook(g_presentTarget, reinterpret_cast<void*>(&hkPresent), reinterpret_cast<void**>(&oPresent)) == MH_OK &&
                    MH_EnableHook(g_presentTarget) == MH_OK;
    if (MH_CreateHook(g_resizeTarget, reinterpret_cast<void*>(&hkResizeBuffers), reinterpret_cast<void**>(&oResizeBuffers)) == MH_OK)
        MH_EnableHook(g_resizeTarget);
    g_presentHooked.store(ok);
    Log(std::string(ok ? "Hooks: IDXGISwapChain::Present hooked (" : "Hooks: ERROR - could not hook Present (") + how +
        (ok ? ")" : "; no overlay)"));
    return ok;
}

static HRESULT __stdcall hkCreateSwapChain(void* factory, IUnknown* dev, DXGI_SWAP_CHAIN_DESC* desc, IDXGISwapChain** out) {
    const HRESULT hr = oCreateSwapChain(factory, dev, desc, out);
    if (SUCCEEDED(hr) && out && *out && !g_presentHooked.load() && !t_ownDevice) HookPresentFrom(*out, "from the game's own swap chain");
    return hr;
}

static HRESULT __stdcall hkCreateSwapChainForHwnd(void* factory, IUnknown* dev, HWND hwnd, const void* desc, const void* fs, void* output,
                                                  IDXGISwapChain** out) {
    const HRESULT hr = oCreateSwapChainForHwnd(factory, dev, hwnd, desc, fs, output, out);
    if (SUCCEEDED(hr) && out && *out && !g_presentHooked.load() && !t_ownDevice)
        HookPresentFrom(*out, "from the game's own swap chain, ForHwnd");
    return hr;
}

// The pre-v0.18.33 way, now only a fallback: a throwaway device + swap chain gives us the IDXGISwapChain vtable. Made and
// released just as the game made its own device, it most likely crashed the game in the NVIDIA driver (000440: the game
// thread, in D3D11CreateDevice, entered a zeroed lock 0.1 s after ours), so it runs only when the game's swap chain never came.
static bool HookPresentWithOwnDevice() {
    WNDCLASSEXW wc = { sizeof(WNDCLASSEXW), CS_CLASSDC, DefWindowProcW, 0, 0, GetModuleHandleW(nullptr),
                       nullptr, nullptr, nullptr, nullptr, GameInfo::kDummyWindowClass, nullptr };
    RegisterClassExW(&wc);
    HWND dummy = CreateWindowW(wc.lpszClassName, L"Dummy", WS_OVERLAPPEDWINDOW, 0, 0, 64, 64, nullptr, nullptr, wc.hInstance, nullptr);

    DXGI_SWAP_CHAIN_DESC sd{};
    sd.BufferCount = 1;
    sd.BufferDesc.Width = 64;
    sd.BufferDesc.Height = 64;
    sd.BufferDesc.Format = DXGI_FORMAT_R8G8B8A8_UNORM;
    sd.BufferUsage = DXGI_USAGE_RENDER_TARGET_OUTPUT;
    sd.OutputWindow = dummy;
    sd.SampleDesc.Count = 1;
    sd.Windowed = TRUE;
    sd.SwapEffect = DXGI_SWAP_EFFECT_DISCARD;
    const D3D_FEATURE_LEVEL levels[] = { D3D_FEATURE_LEVEL_11_0, D3D_FEATURE_LEVEL_10_0 };
    IDXGISwapChain* swap = nullptr; ID3D11Device* dev = nullptr; ID3D11DeviceContext* ctx = nullptr;
    D3D_FEATURE_LEVEL got;
    t_ownDevice = true;
    HRESULT hr = D3D11CreateDeviceAndSwapChain(nullptr, D3D_DRIVER_TYPE_HARDWARE, nullptr, 0, levels, 2, D3D11_SDK_VERSION, &sd, &swap, &dev, &got, &ctx);
    if (FAILED(hr)) hr = D3D11CreateDeviceAndSwapChain(nullptr, D3D_DRIVER_TYPE_WARP, nullptr, 0, levels, 2, D3D11_SDK_VERSION, &sd, &swap, &dev, &got, &ctx);
    t_ownDevice = false;

    bool ok = false;
    if (SUCCEEDED(hr) && swap) {
        ok = HookPresentFrom(swap, "from a device of our own");
        swap->Release(); dev->Release(); ctx->Release();
    } else {
        Log("Hooks: ERROR - could not make a device of our own to find Present (no overlay)");
    }
    DestroyWindow(dummy);
    UnregisterClassW(wc.lpszClassName, wc.hInstance);
    return ok;
}

bool Hooks::Initialize() {
    if (m_initialized) return true;
    m_initialized = true;

    // v0.18.33 (WORKLIST_2026-10-28c F1): hook the DXGI factory's CreateSwapChain(ForHwnd) and take Present from the game's own
    // swap chain when it makes it. A factory opens no device, so nothing here runs in the GPU driver beside the game's start.
    IDXGIFactory1* factory = nullptr;
    if (SUCCEEDED(CreateDXGIFactory1(__uuidof(IDXGIFactory1), reinterpret_cast<void**>(&factory))) && factory) {
        void** vt = *reinterpret_cast<void***>(factory);
        g_createTarget = vt[10];   // IDXGIFactory::CreateSwapChain
        if (MH_CreateHook(g_createTarget, reinterpret_cast<void*>(&hkCreateSwapChain), reinterpret_cast<void**>(&oCreateSwapChain)) != MH_OK ||
            MH_EnableHook(g_createTarget) != MH_OK)
            g_createTarget = nullptr;
        IDXGIFactory2* factory2 = nullptr;
        if (SUCCEEDED(factory->QueryInterface(__uuidof(IDXGIFactory2), reinterpret_cast<void**>(&factory2))) && factory2) {
            g_createHwndTarget = (*reinterpret_cast<void***>(factory2))[15];   // IDXGIFactory2::CreateSwapChainForHwnd
            if (MH_CreateHook(g_createHwndTarget, reinterpret_cast<void*>(&hkCreateSwapChainForHwnd),
                              reinterpret_cast<void**>(&oCreateSwapChainForHwnd)) != MH_OK ||
                MH_EnableHook(g_createHwndTarget) != MH_OK)
                g_createHwndTarget = nullptr;
            factory2->Release();
        }
        factory->Release();
    }
    if (!g_createTarget && !g_createHwndTarget) {
        Log("Hooks: could not hook the DXGI factory; finding Present with a device of our own");
        return HookPresentWithOwnDevice();
    }
    Log(std::string("Hooks: waiting for the game's swap chain (CreateSwapChain ") + (g_createTarget ? "hooked" : "NOT hooked") +
        ", ForHwnd " + (g_createHwndTarget ? "hooked" : "NOT hooked") + ")");
    // Made before our hooks, the game's swap chain would never be seen: after a minute (its device long made) our own device
    // finds Present instead.
    std::thread([] {
        for (int i = 0; i < 600 && !g_presentHooked.load(); ++i) Sleep(100);
        if (g_presentHooked.load()) return;
        Log("Hooks: no swap chain from the game in 60 s; finding Present with a device of our own");
        HookPresentWithOwnDevice();
    }).detach();
    return true;
}

void Hooks::Shutdown() {
    if (!m_initialized) return;
    PictureCache::Release();   // v0.18.11 (F6): the squad menu's picture textures
    if (g_window && g_origWndProc) SetWindowLongPtrW(g_window, GWLP_WNDPROC, reinterpret_cast<LONG_PTR>(g_origWndProc));
    if (g_createTarget) MH_DisableHook(g_createTarget);
    if (g_createHwndTarget) MH_DisableHook(g_createHwndTarget);
    if (g_presentTarget) MH_DisableHook(g_presentTarget);
    if (g_resizeTarget) MH_DisableHook(g_resizeTarget);
    m_initialized = false;
}

} // namespace ME3Coop
