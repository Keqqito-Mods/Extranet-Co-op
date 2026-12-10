#pragma once
// LobbyUI: the in-game ImGui overlay (F11 / Insert).
//
// Runs on the render thread inside IDXGISwapChain::Present. It never touches engine memory:
// it renders GameState's published snapshot and sends user actions to the game thread with
// EngineBridge::QueueGameThreadTask (or straight to NetManager, which is thread-safe).

#include <atomic>
#include <string>

#include "Network/Channels.hpp"

namespace ME3Coop {

struct GameSnapshot;

class LobbyUI {
public:
    static LobbyUI& Get();

    void Render();
    bool IsVisible() const { return m_visible; }
    bool WantsScreenOverlay() const;            // downed screen: draw even with the window hidden
    // v0.6.0 chat line (window thread opens it on Enter; render thread draws and closes it).
    void OpenChat();
    void CloseChat();
    bool ChatOpen() const { return m_chatOpen.load(); }
    // v0.6.0 (item 15): press-to-bind in Settings is waiting for a key; mod hotkeys pause meanwhile.
    bool CapturingKey() const { return m_captureTarget.load() >= 0; }
    void CaptureKey(uint32_t binding) { m_capturedKey.store(binding | 0x80000000u); }   // window thread
    void ToggleVisibility() { m_visible = !m_visible; m_userToggled.store(true); }
    // v0.18.10 (WORKLIST_2026-10-23 B7.2): the overlay is open from launch and, while open, takes Shift and Escape. The
    // game thread asks once, when the first load from the main menu has settled, to close it; that happens only if the
    // player never opened or closed it themselves (any thread; the render thread closes it).
    void RequestAutoHide() { if (!m_userToggled.load()) m_autoHide.store(true); }
    void SetVisible(bool v) { m_visible = v; }
    // v0.10.0 item 6.7: fonts (render thread, before the first frame) and the overlay theme.
    static void InitStyle();
    // v0.16.8 (worklist 1.4, row Q10 on one PC): cap the styled boxes' width as if the window were this wide
    // (0 = off). Probe `panelwidth <px>`; any thread.
    static void SetPanelWidthCap(float px);

private:
    LobbyUI() = default;
    void RenderConnection(const GameSnapshot& s);
    void RenderSquad(const GameSnapshot& s);
    void RenderCombat(const GameSnapshot& s);
    bool WantsCombat(const GameSnapshot& s) const;   // 12 Nov (menu tidy): per game, false = no Combat header
    void RenderDialogue(const GameSnapshot& s);
    void RenderSettings(const GameSnapshot& s, bool diagnostics);   // v0.10.3: grouped; 12 Nov: true = the Diagnostics part
    void RenderDiagnostics(const GameSnapshot& s);
    void RenderDownedScreen(const GameSnapshot& s);
    void RenderPlayerHud(const GameSnapshot& s);     // v0.6.0: name tags + health rows
    void RenderPings(const GameSnapshot& s);         // v0.6.0 item 9
    void RenderChat(const GameSnapshot& s);          // v0.6.0 item 10
    void RenderNetStats(const GameSnapshot& s);      // v0.6.0 item 12
    void ApplyTheme(bool me3);                       // v0.10.0 item 6.7
    void RenderMenuHint(const GameSnapshot& s);
    void RenderGameWindows(const GameSnapshot& s);   // v0.18.5: per game (LobbyUIGame.cpp / PortUI.cpp); drawn with the overlay hidden too
    int m_themeApplied = -1;

    bool m_visible = true;
    std::atomic<bool> m_userToggled{ false }, m_autoHide{ false };
    char m_ip[64] = "127.0.0.1";
    char m_name[32] = "Co-op Player";
    bool m_nameDefaulted = false;
    std::atomic<bool> m_chatOpen{false};
    bool m_chatFocusPending = false;
    double m_chatOpenedAt = 0;                   // v0.11.0: ImGui time the line got focus
    char m_chatBuf[128] = {0};
    std::atomic<int> m_captureTarget{-1};       // binding row waiting for a key, -1 none
    bool m_captureArmed = false;                 // all keys released since the click
    std::atomic<uint32_t> m_capturedKey{0};      // bit 31 set: a key arrived from WndProc
    void RenderKeys();
    char m_password[32] = "";
    char m_steamId[24] = "";                     // v0.12.0: "Join by Steam ID"
    int m_port = DEFAULT_COOP_PORT;   // v0.16.0: per game (Channels.hpp)
};

} // namespace ME3Coop
