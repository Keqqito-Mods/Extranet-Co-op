#pragma once
// GameStyle (v0.18.10, WORKLIST_2026-10-23 L1, "menus closer to the game's style"): one palette for the overlay, the
// squad menu, the lend banner, the vote box and the chat, sampled from ME3's own Mission Computer pause menu and squad
// screen at 1920x1080 (RUNT 000219: p_pause_*.png, p_squadscreen_*.png). Square corners, hairline rims; headings in a
// wide geometric face (Bahnschrift, a Windows font, stands in for the game's GFx lettering), body text in Segoe UI.
// Render thread only (ImGui).

#include <imgui.h>

namespace ME3Coop {
namespace GameStyle {

inline ImVec4 Hex(unsigned rgb, float a = 1.0f) {
    return ImVec4(((rgb >> 16) & 0xFF) / 255.0f, ((rgb >> 8) & 0xFF) / 255.0f, (rgb & 0xFF) / 255.0f, a);
}
inline ImU32 Col(unsigned rgb, int a = 255) {
    return IM_COL32((rgb >> 16) & 0xFF, (rgb >> 8) & 0xFF, rgb & 0xFF, a);
}

#if ME_GAME == 2
// v0.19.30 (the user, 1 Nov, docs/COORDINATOR/DECISIONS.md: "ME2 is primarily orange, not ME3's blue"): ME2's HUD and menus,
// read from RUNT 000503's screenshots (p232_wheel_shepard_*.png): amber rims and icons on near-black brown panels, cream text,
// names highlighted cyan. Same roles as ME3's table below; the selection is a deep orange with an amber rim and white text.
constexpr unsigned kBgEdge = 0x1e1006, kBgMid = 0x0a0502;
constexpr unsigned kPanel = 0x140a03, kPanelLow = 0x2a1a0c;
constexpr unsigned kRimDim = 0x6b3d12, kRim = 0xe08a2c;
constexpr unsigned kButton = 0x2a1406, kButtonRim = 0xf29a32, kButtonRimDim = 0x9a5a1c;
constexpr unsigned kHover = 0x4a2608;
constexpr unsigned kText = 0xffe6c0, kTextSmall = 0xffc070;
constexpr unsigned kSelFill = 0x6a3006, kSelFillList = 0x4a2208, kSelRim = 0xffb040, kSelText = 0xffffff;
constexpr unsigned kDisabledFill = 0x2a2018, kDisabledText = 0x6e6458;
constexpr unsigned kList = 0x5ad8ff;                               // names, cyan as ME2's target names
constexpr unsigned kRankEmpty = 0x2e1a08, kRankBought = 0xe08a2c, kRankNext = 0x5ad8ff;
constexpr unsigned kTitle = 0xfff2dc, kLabel = 0xa89880;
constexpr unsigned kBar = 0xb0601a, kBarBg = 0x22160c;
#else
// the worklist's table (hex as sampled)
constexpr unsigned kHover = 0x0a3a60;                              // hovered buttons, tabs, active frames
constexpr unsigned kBgEdge = 0x0f1932, kBgMid = 0x040719;          // pause screen gradient
constexpr unsigned kPanel = 0x051831, kPanelLow = 0x1d263d;        // squad screen panels
constexpr unsigned kRimDim = 0x2d515b, kRim = 0x5ea9bd;            // panel rims
constexpr unsigned kButton = 0x042541, kButtonRim = 0x0499d1, kButtonRimDim = 0x03678b;
constexpr unsigned kText = 0xdef5fe, kTextSmall = 0x89e7ff;        // button text / small bottom buttons
constexpr unsigned kSelFill = 0x460715, kSelFillList = 0x33070a, kSelRim = 0x930308, kSelText = 0xffca65;
constexpr unsigned kDisabledFill = 0x1f293c, kDisabledText = 0x666666;
constexpr unsigned kList = 0x64edff;                               // list names (power names)
constexpr unsigned kRankEmpty = 0x02224a, kRankBought = 0x0f94c1, kRankNext = 0xcd1313;
constexpr unsigned kTitle = 0xffffff, kLabel = 0x999999;
constexpr unsigned kBar = 0x023a74, kBarBg = 0x171e32;
#endif

// the heading face (nullptr: the default font); set by LobbyUI::InitStyle
ImFont* HeadingFont();

} // namespace GameStyle
} // namespace ME3Coop
