#include "LobbyUI.hpp"
#include "Core/GameInfo.hpp"
#include "Network/Channels.hpp"

#include <windows.h>

#include <imgui.h>

#include <algorithm>
#include <atomic>
#include <cfloat>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <functional>
#include <vector>

#include "Core/Log.hpp"
#include "Gamepad.hpp"
#include "Core/Config.hpp"
#include "Util/KeyNames.hpp"
#include "EngineBridge.hpp"
#include "GameLayer.hpp"
#include "GameState.hpp"
#include "UI/GamePopup.hpp"
#include "UI/GameStyle.hpp"
#include "UI/PictureCache.hpp"
#include "Network/NetManager.hpp"
#include "Network/SteamService.hpp"

namespace ME3Coop {

namespace {
const ImVec4 kGreen(0.30f, 0.95f, 0.45f, 1.0f);
const ImVec4 kBlue = GameStyle::Hex(GameStyle::kList);   // v0.18.10 (L1): the game's cyan list text (was 0.35/0.75/1.0)
const ImVec4 kAmber(1.00f, 0.75f, 0.25f, 1.0f);
const ImVec4 kRed(1.00f, 0.35f, 0.35f, 1.0f);

void Queue(std::function<void()> f) { EngineBridge::Get().QueueGameThreadTask(std::move(f)); }
}

LobbyUI& LobbyUI::Get() {
    static LobbyUI instance;
    return instance;
}

// ---------------------------------------------------------------------------
// v0.6.0 player HUD (roadmap stage 1 item 8): name tags over other players' characters, and a
// compact health/shield row per player at the top right. Drawn even with the overlay closed.
// ---------------------------------------------------------------------------
static bool WantsTags(const GameSnapshot& s) {
    // C6 (WORKLIST_2026-10-22b): not over the game's full-screen screens (the elevator console showed them)
    if (!GameState::Get().Settings().showNameTags.load() || !s.camValid || s.inCinematic || s.fullScreenGui) return false;
    for (const HudPlayer& p : s.hudPlayers) if (p.hasHead) return true;
    return false;
}

static bool WantsSelfBar(const GameSnapshot& s) {   // v0.19.113 (ME2, C6): a client's own squadmate bar
    return s.selfBar && !s.inCinematic && !s.fullScreenGui;
}

static bool WantsRows(const GameSnapshot& s) {
    return GameState::Get().Settings().showHealthRows.load() && s.hudPlayers.size() > 1 && !s.inCinematic && !s.fullScreenGui;
}

// UE3 camera: rotator in units of 65536 = 360 degrees, FOV horizontal in degrees. Axes as in
// FRotationMatrix: X forward, Y right, Z up. Returns false behind the camera.
static bool ProjectToScreen(const GameSnapshot& s, float wx, float wy, float wz, ImVec2& out) {
    const double k = 6.283185307179586 / 65536.0;
    const double P = s.camPitch * k, Y = s.camYaw * k, R = s.camRoll * k;
    const double SP = std::sin(P), CP = std::cos(P), SY = std::sin(Y), CY = std::cos(Y), SR = std::sin(R), CR = std::cos(R);
    const double fx = CP * CY, fy = CP * SY, fz = SP;
    const double rx = SR * SP * CY - CR * SY, ry = SR * SP * SY + CR * CY, rz = -SR * CP;
    const double ux = -(CR * SP * CY + SR * SY), uy = CY * SR - CR * SP * SY, uz = CR * CP;
    const double dx = wx - s.camX, dy = wy - s.camY, dz = wz - s.camZ;
    const double depth = dx * fx + dy * fy + dz * fz;
    if (depth < 10.0) return false;
    const double side = dx * rx + dy * ry + dz * rz;
    const double up = dx * ux + dy * uy + dz * uz;
    const ImVec2 size = ImGui::GetIO().DisplaySize;
    const double cx = size.x * 0.5, cy = size.y * 0.5;
    const double scale = cx / std::tan(s.camFov * 0.5 * 3.141592653589793 / 180.0);
    out = ImVec2(static_cast<float>(cx + side / depth * scale), static_cast<float>(cy - up / depth * scale));
    return out.x > -200 && out.x < size.x + 200 && out.y > -200 && out.y < size.y + 200;
}

static void Bar(ImDrawList* dl, ImVec2 at, float w, float h, float frac, ImU32 col) {
    dl->AddRectFilled(at, ImVec2(at.x + w, at.y + h), IM_COL32(0, 0, 0, 140));
    frac = frac < 0.0f ? 0.0f : (frac > 1.0f ? 1.0f : frac);
    if (frac > 0.0f) dl->AddRectFilled(at, ImVec2(at.x + w * frac, at.y + h), col);
}

void LobbyUI::RenderPlayerHud(const GameSnapshot& s) {
    ImDrawList* dl = ImGui::GetBackgroundDrawList();
    ImFont* font = ImGui::GetFont();
    const ImVec2 size = ImGui::GetIO().DisplaySize;
    const float px = std::max(15.0f, size.y * 0.018f);
    if (WantsTags(s)) {
        for (const HudPlayer& p : s.hudPlayers) {
            if (!p.hasHead) continue;
            ImVec2 at;
            if (!ProjectToScreen(s, p.headX, p.headY, p.headZ, at)) continue;
            const std::string label = p.name + " \xC2\xB7 " + p.squad;   // middle dot
            const ImVec2 ts = font->CalcTextSizeA(px, FLT_MAX, 0.0f, label.c_str());
            const ImVec2 pos(at.x - ts.x * 0.5f, at.y - ts.y);
            dl->AddRectFilled(ImVec2(pos.x - 4, pos.y - 2), ImVec2(pos.x + ts.x + 4, pos.y + ts.y + 2), IM_COL32(0, 0, 0, 110), 3.0f);
            dl->AddText(font, px, pos, p.downed ? IM_COL32(255, 90, 90, 255) : IM_COL32(150, 220, 255, 255), label.c_str());
        }
    }
    if (WantsSelfBar(s)) {   // v0.19.113 (ME2, C6): bottom left, the squadmate's name over its shields and health
        const PlayerVitalsEntry& v = s.myVitals;
        const float w = std::max(240.0f, size.x * 0.20f), barH = std::max(7.0f, px * 0.5f);
        const float x = size.x * 0.03f, yBase = size.y * 0.84f;
        std::string who = s.loadoutSquad;
        for (const HudPlayer& p : s.hudPlayers) if (p.me && who.empty()) who = p.squad;
        const std::string label = (who.empty() ? std::string("Your squadmate") : who) +
                                  (s.myDowned ? std::string("  (down)") : std::string());
        dl->AddRectFilled(ImVec2(x - 6, yBase - px - 6), ImVec2(x + w + 6, yBase + barH * 2 + 8), IM_COL32(0, 0, 0, 120), 3.0f);
        dl->AddText(font, px, ImVec2(x, yBase - px - 2), s.myDowned ? IM_COL32(255, 90, 90, 255) : IM_COL32(230, 230, 230, 235), label.c_str());
        Bar(dl, ImVec2(x, yBase), w, barH, v.shieldsMax > 0 ? std::max(0.0f, v.shields) / v.shieldsMax : 0.0f, IM_COL32(90, 170, 255, 235));
        Bar(dl, ImVec2(x, yBase + barH + 2), w, barH, v.healthMax > 0 ? std::max(0.0f, v.health) / v.healthMax : 0.0f,
            s.myDowned ? IM_COL32(255, 60, 60, 235) : IM_COL32(230, 80, 60, 235));
    }
    if (WantsRows(s)) {
        const float w = std::min(size.x * 0.3f, std::max(220.0f, size.x * 0.14f)), barH = std::max(4.0f, px * 0.28f);
        float y = size.y * 0.06f;
        const float x = size.x - w - size.x * 0.015f;
        for (const HudPlayer& p : s.hudPlayers) {
            // Cowork single-PC run: long labels ran off the right edge. Cut to the row width with "...".
            std::string label = p.name + " \xC2\xB7 " + p.squad + (p.me ? " (you)" : "");
            const float tpx = px * 0.9f;
            if (font->CalcTextSizeA(tpx, FLT_MAX, 0.0f, label.c_str()).x > w) {
                while (label.size() > 1 && font->CalcTextSizeA(tpx, FLT_MAX, 0.0f, (label + "...").c_str()).x > w) {
                    label.pop_back();
                    while (!label.empty() && (static_cast<unsigned char>(label.back()) & 0xC0) == 0x80) label.pop_back();   // whole UTF-8 chars
                    if (!label.empty() && static_cast<unsigned char>(label.back()) >= 0xC0) label.pop_back();
                }
                label += "...";
            }
            dl->AddText(font, tpx, ImVec2(x, y), p.downed ? IM_COL32(255, 90, 90, 255) : IM_COL32(230, 230, 230, 230), label.c_str());
            y += px * 0.95f;
            if (p.hasVitals) {
                Bar(dl, ImVec2(x, y), w, barH, p.shieldsMax > 0 ? p.shields / p.shieldsMax : 0.0f, IM_COL32(90, 170, 255, 230));
                y += barH + 1.0f;
                Bar(dl, ImVec2(x, y), w, barH, p.healthMax > 0 ? p.health / p.healthMax : 0.0f,
                    p.downed ? IM_COL32(255, 60, 60, 230) : IM_COL32(230, 80, 60, 230));
                y += barH;
            }
            y += px * 0.5f;
        }
    }
}

// ---------------------------------------------------------------------------
// v0.6.0 pings (item 9) and chat (item 10)
// ---------------------------------------------------------------------------
static constexpr float kChatFadeStart = 8.0f, kChatFadeEnd = 10.0f;

static bool ChatLinesVisible(const GameSnapshot& s) {
    for (const HudChatLine& l : s.chat) if (l.ageSeconds < kChatFadeEnd) return true;
    return false;
}

void LobbyUI::RenderPings(const GameSnapshot& s) {
    if (s.pings.empty() || !s.camValid || s.inCinematic || s.fullScreenGui) return;
    ImDrawList* dl = ImGui::GetBackgroundDrawList();
    ImFont* font = ImGui::GetFont();
    const ImVec2 size = ImGui::GetIO().DisplaySize;
    const float px = std::max(15.0f, size.y * 0.018f), r = std::max(8.0f, size.y * 0.012f);
    for (const HudPing& p : s.pings) {
        const float alpha = p.ageSeconds > 4.0f ? std::max(0.0f, 5.0f - p.ageSeconds) : 1.0f;
        const ImU32 col = p.kind == PingKind::Enemy ? IM_COL32(255, 80, 60, static_cast<int>(255 * alpha))
                                                    : IM_COL32(255, 210, 70, static_cast<int>(255 * alpha));
        const float dist = std::sqrt((p.x - s.camX) * (p.x - s.camX) + (p.y - s.camY) * (p.y - s.camY) + (p.z - s.camZ) * (p.z - s.camZ));
        char label[96];
        snprintf(label, sizeof(label), "%s  %.0f m", p.who.c_str(), dist / 100.0f);
        ImVec2 at;
        const bool onScreen = ProjectToScreen(s, p.x, p.y, p.z, at) && at.x >= 0 && at.y >= 0 && at.x <= size.x && at.y <= size.y;
        if (onScreen) {
            dl->AddQuadFilled(ImVec2(at.x, at.y - r), ImVec2(at.x + r, at.y), ImVec2(at.x, at.y + r), ImVec2(at.x - r, at.y), col);
            dl->AddQuad(ImVec2(at.x, at.y - r), ImVec2(at.x + r, at.y), ImVec2(at.x, at.y + r), ImVec2(at.x - r, at.y),
                        IM_COL32(0, 0, 0, static_cast<int>(200 * alpha)), 2.0f);
            const ImVec2 ts = font->CalcTextSizeA(px, FLT_MAX, 0.0f, label);
            dl->AddText(font, px, ImVec2(at.x - ts.x * 0.5f, at.y - r - ts.y - 2), col, label);
            continue;
        }
        // Off screen (or behind): an arrow at the screen edge pointing toward it.
        const double k = 6.283185307179586 / 65536.0;
        const double P = s.camPitch * k, Y = s.camYaw * k, R = s.camRoll * k;
        const double SP = std::sin(P), CP = std::cos(P), SY = std::sin(Y), CY = std::cos(Y), SR = std::sin(R), CR = std::cos(R);
        const double dx = p.x - s.camX, dy = p.y - s.camY, dz = p.z - s.camZ;
        const double side = dx * (SR * SP * CY - CR * SY) + dy * (SR * SP * SY + CR * CY) + dz * (-SR * CP);
        const double up = dx * (-(CR * SP * CY + SR * SY)) + dy * (CY * SR - CR * SP * SY) + dz * (CR * CP);
        double ang = std::atan2(-up, side);
        const float cx = size.x * 0.5f, cy = size.y * 0.5f;
        const float ex = cx + static_cast<float>(std::cos(ang)) * (cx - 3 * r), ey = cy + static_cast<float>(std::sin(ang)) * (cy - 3 * r);
        const float ca = static_cast<float>(std::cos(ang)), sa = static_cast<float>(std::sin(ang));
        dl->AddTriangleFilled(ImVec2(ex + ca * 2 * r, ey + sa * 2 * r), ImVec2(ex - sa * r, ey + ca * r), ImVec2(ex + sa * r, ey - ca * r), col);
        dl->AddText(font, px * 0.85f, ImVec2(ex - ca * 4 * r - 20, ey - sa * 4 * r - px * 0.5f), col, label);
    }
}

void LobbyUI::RenderChat(const GameSnapshot& s) {
    ImDrawList* dl = ImGui::GetBackgroundDrawList();
    ImFont* font = ImGui::GetFont();
    const ImVec2 size = ImGui::GetIO().DisplaySize;
    const float px = std::max(15.0f, size.y * 0.019f);
    const float x = size.x * 0.015f;
    float y = size.y * 0.62f;
    const bool open = m_chatOpen.load();
    for (const HudChatLine& l : s.chat) {
        float alpha = 1.0f;
        if (!open && l.ageSeconds >= kChatFadeEnd) continue;
        if (!open && l.ageSeconds > kChatFadeStart) alpha = (kChatFadeEnd - l.ageSeconds) / (kChatFadeEnd - kChatFadeStart);
        const std::string who = l.who.empty() ? std::string() : l.who + ": ";
        const ImVec2 ws = font->CalcTextSizeA(px, FLT_MAX, 0.0f, who.c_str());
        float wrap = size.x * 0.4f;
#if ME_GAME != 3
        if (KeyNamesDetail::SameNoCase(s.mapName, "EntryMenu")) wrap = std::max(size.x * 0.15f, size.x * 0.38f - x - ws.x);   // v0.21.410: PRESS ANY KEY begins at 40 %
#endif
        const ImVec2 ts = font->CalcTextSizeA(px, wrap, wrap, l.text.c_str());
        // v0.18.10 (L1); v0.18.16: the game's row look, a gradient and a cyan stripe at the left
        const ImVec2 r0(x - 6, y - 1), r1(x + ws.x + ts.x + 6, y + std::max(ws.y, ts.y) + 1);
        dl->AddRectFilledMultiColor(r0, r1, GameStyle::Col(GameStyle::kBgEdge, static_cast<int>(190 * alpha)), GameStyle::Col(GameStyle::kBgMid, static_cast<int>(120 * alpha)),
                                    GameStyle::Col(GameStyle::kBgMid, static_cast<int>(120 * alpha)), GameStyle::Col(GameStyle::kBgEdge, static_cast<int>(190 * alpha)));
        dl->AddRectFilled(r0, ImVec2(r0.x + 2.0f, r1.y), GameStyle::Col(GameStyle::kButtonRim, static_cast<int>(220 * alpha)));
        dl->AddText(font, px, ImVec2(x, y), GameStyle::Col(GameStyle::kList, static_cast<int>(255 * alpha)), who.c_str());
        dl->AddText(font, px, ImVec2(x + ws.x, y), GameStyle::Col(GameStyle::kText, static_cast<int>(255 * alpha)), l.text.c_str(), nullptr, wrap);
        y += std::max(ws.y, ts.y) + 3.0f;
    }
    if (!open) return;
    ImGui::SetNextWindowPos(ImVec2(x - 4, y + 4));
    ImGui::SetNextWindowSize(ImVec2(size.x * 0.32f, 0));
    ImGui::SetNextWindowBgAlpha(0.65f);
    if (ImGui::Begin("##coopchat", nullptr, ImGuiWindowFlags_NoDecoration | ImGuiWindowFlags_NoSavedSettings | ImGuiWindowFlags_NoMove)) {
        // v0.11.0 (two-PC: from the second time on, the box closed a few ms after opening): the Enter press that
        // opened it reached the freshly focused line, which "sent" it empty. Enter counts only after 0.25 s.
        if (m_chatFocusPending) { ImGui::SetKeyboardFocusHere(); m_chatFocusPending = false; m_chatOpenedAt = ImGui::GetTime(); }
        ImGui::SetNextItemWidth(-1);
        const bool send = ImGui::InputTextWithHint("##chatline", "Say something (Enter to send, Esc to cancel)", m_chatBuf, sizeof(m_chatBuf),
                                                   ImGuiInputTextFlags_EnterReturnsTrue);
        const bool settled = ImGui::GetTime() - m_chatOpenedAt > 0.25;
        if (send && !settled) {
            m_chatFocusPending = true;   // keep the line open and focused
        } else if (send) {
            const std::string text = m_chatBuf;
            if (!text.empty()) Queue([text] { GameLayer::SendChat(text); });
            CloseChat();
        } else if (ImGui::IsKeyPressed(ImGuiKey_Escape)) {
            CloseChat();
        }
    }
    ImGui::End();
}

// v0.6.0 (item 12): the host's per-player table; on a client also what we receive.
void LobbyUI::RenderNetStats(const GameSnapshot& s) {
    if (s.netStats.empty()) { ImGui::TextDisabled("Waiting for the host's numbers (sent once a second)..."); return; }
    if (ImGui::BeginTable("##netstats", 5, ImGuiTableFlags_RowBg | ImGuiTableFlags_SizingFixedFit)) {
        ImGui::TableSetupColumn("Player");
        ImGui::TableSetupColumn("Ping");
        ImGui::TableSetupColumn("Loss");
        ImGui::TableSetupColumn("Snapshots/s");
        ImGui::TableSetupColumn("Moves/s");
        ImGui::TableHeadersRow();
        for (const HudNetStat& n : s.netStats) {
            ImGui::TableNextRow();
            ImGui::TableNextColumn(); ImGui::Text("%s%s", n.name.c_str(), n.slot == 0 ? " (host)" : "");
            ImGui::TableNextColumn(); if (n.slot == 0) ImGui::TextDisabled("-"); else ImGui::Text("%d ms", n.rttMs);
            ImGui::TableNextColumn(); if (n.slot == 0) ImGui::TextDisabled("-");
                                      else ImGui::TextColored(n.lossPct >= 5.0f ? kRed : n.lossPct >= 1.0f ? kAmber : kGreen, "%.1f%%", n.lossPct);
            ImGui::TableNextColumn(); ImGui::Text("%d", n.snapshotsPerSec);
            ImGui::TableNextColumn(); if (n.slot == 0) ImGui::TextDisabled("-"); else ImGui::Text("%d", n.transformsPerSec);
        }
        ImGui::EndTable();
    }
    if (static_cast<NetRole>(s.role) == NetRole::Client) ImGui::TextDisabled("Received here: %d snapshot chunks/s", s.rxSnapshotsPerSec);
    ImGui::TextDisabled("Snapshots/s: enemy updates the host sends (combat only). Moves/s: that player's movement updates.");
}

static bool WantsNetLine(const GameSnapshot& s) {
    return GameState::Get().Settings().showNetStatsHud.load() && !s.netStats.empty() && !s.inCinematic;
}

static void RenderNetLine(const GameSnapshot& s) {
    ImDrawList* dl = ImGui::GetBackgroundDrawList();
    const ImVec2 size = ImGui::GetIO().DisplaySize;
    const float px = std::max(13.0f, size.y * 0.015f);
    std::string line;
    for (const HudNetStat& n : s.netStats) {
        if (n.slot == 0) continue;
        char part[96];
        snprintf(part, sizeof(part), "%s%s %d ms %.1f%%", line.empty() ? "" : "   ", n.name.c_str(), n.rttMs, n.lossPct);
        line += part;
    }
    if (line.empty()) return;
    const ImVec2 ts = ImGui::GetFont()->CalcTextSizeA(px, FLT_MAX, 0.0f, line.c_str());
    dl->AddText(ImGui::GetFont(), px, ImVec2(size.x - ts.x - size.x * 0.01f, size.y - ts.y - size.y * 0.01f), IM_COL32(200, 200, 200, 200), line.c_str());
}

// v0.6.0 (item 15): press-to-bind. Rows are keyboard/mouse bindings, then controller buttons (Row::pad).
// Capture polls the keyboard (and the controller state the game thread publishes) on the render
// thread; the first key pressed after everything was released wins, with Alt/Ctrl/Shift as held.
// Esc cancels. The result goes into CoopSettings and ME3LECoop.ini at once.
void LobbyUI::RenderKeys() {
    CoopSettings& c = GameState::Get().Settings();
    struct Row { const char* label; std::atomic<uint32_t>* value; bool pad; };
    const Row rows[] = {
        { "Overlay", &c.keyOverlay, false }, { "Overlay (2nd key)", &c.keyOverlay2, false },
        { "Use: loot pickups (client)", &c.keyUse, false }, { "Ping", &c.keyPing, false }, { "Chat", &c.keyChat, false },
        { "Power 1 (client)", &c.keyPower[0], false }, { "Power 2 (client)", &c.keyPower[1], false },
        { "Power 3 (client)", &c.keyPower[2], false }, { "Power 4 (client)", &c.keyPower[3], false },
        { "Accept a player's hub use (host)", &c.keyHubAccept, false }, { "Decline it (host)", &c.keyHubDecline, false },   // v0.18.2
#if ME_GAME == 3
        { "Squad menu (client)", &c.keySquadMenu, false },                                                                 // v0.18.5
#endif
        { "Controller: loot pickups", &c.padUse, true }, { "Controller: ping", &c.padPing, true },
    };
    const int n = static_cast<int>(sizeof(rows) / sizeof(rows[0]));
    int target = m_captureTarget.load();

    // Capture in progress. Keys and mouse buttons arrive from WndProc (CaptureKey: every key-down
    // message, so a quick tap can't slip between two frames); controller buttons are polled.
    if (target >= 0 && target < n) {
        const bool pad = rows[target].pad;
        const uint32_t got = m_capturedKey.exchange(0);
        const uint16_t buttons = Gamepad::Get().ButtonsAnyThread();
        if (got && KeyVk(got) == VK_ESCAPE) {
            m_captureTarget.store(-1);
        } else if (!pad && got) {
            rows[target].value->store(got & 0x7FFFFFFFu);
            m_captureTarget.store(-1);
            Config::Save();
        } else if (pad) {
            if (!m_captureArmed) {
                if (buttons == 0) m_captureArmed = true;           // wait until no button is held
            } else if (buttons != 0) {
                rows[target].value->store(buttons & (~buttons + 1u));   // lowest pressed button
                m_captureTarget.store(-1);
                Config::Save();
            }
        }
        target = m_captureTarget.load();
    }

    ImGui::TextDisabled("Saved in %s", ME_COOP_MOD_NAME ".ini next to the ASI. Esc cancels a change.");
    if (ImGui::BeginTable("##keys", 3, ImGuiTableFlags_SizingFixedFit)) {
        for (int i = 0; i < n; ++i) {
            ImGui::PushID(i);
            ImGui::TableNextRow();
            ImGui::TableNextColumn(); ImGui::TextUnformatted(rows[i].label);
            ImGui::TableNextColumn();
            const uint32_t v = rows[i].value->load();
            std::string name = rows[i].pad ? PadButtonName(static_cast<uint16_t>(v)) : KeyName(v);
            if (!rows[i].pad && v == kKeyFollowGame) name = "Game (" + KeyName(c.gameActionKey.load()) + ")";   // v0.11.1
            if (target == i) ImGui::TextColored(kAmber, rows[i].pad ? "press a controller button..." : "press a key...");
            else ImGui::TextUnformatted(name.c_str());
            ImGui::TableNextColumn();
            if (target < 0 && ImGui::SmallButton("Change")) { m_captureArmed = false; m_capturedKey.store(0); m_captureTarget.store(i); }
            ImGui::SameLine();
            if (target < 0 && ImGui::SmallButton("Clear")) { rows[i].value->store(0); Config::Save(); }
            if (rows[i].value == &c.keyUse && target < 0) {                 // v0.11.1: back to the game's action key
                ImGui::SameLine();
                if (ImGui::SmallButton("Game")) { c.keyUse.store(kKeyFollowGame); Config::Save(); }
                if (ImGui::IsItemHovered()) ImGui::SetTooltip("Follow the key the game uses for its action (Use) command.");
            }
            ImGui::PopID();
        }
        ImGui::EndTable();
    }
    bool padOn = c.padEnabled.load();
    if (ImGui::Checkbox("Use a controller (XInput)", &padOn)) { c.padEnabled.store(padOn); Config::Save(); }
    if (ImGui::IsItemHovered()) ImGui::SetTooltip("Defaults: A revives Shepard when you are in reach (the game's action button), D-pad up pings.");
    if (ImGui::SmallButton("Reset all to defaults")) {
        c.keyOverlay.store(0x7A); c.keyOverlay2.store(0x2D); c.keyUse.store(kKeyFollowGame); c.keyPing.store(kDefaultPingKey); c.keyChat.store(0x0D);
        for (int i = 0; i < 4; ++i) c.keyPower[i].store(static_cast<uint32_t>('1' + i) | kKeyAlt);
        c.keyHubAccept.store(0x76); c.keyHubDecline.store(0x77);   // v0.18.2: F7 / F8
#if ME_GAME == 3
        c.keySquadMenu.store('K');                                  // v0.18.5
#endif
        c.padUse.store(0x1000); c.padPing.store(0x0001); c.padEnabled.store(true);
        Config::Save();
    }
}

void LobbyUI::OpenChat() {
    if (m_chatOpen.load()) return;
    m_chatBuf[0] = 0;
    // v0.11.0: release the keys that close it, so ImGui never holds Enter down into the next opening.
    if (ImGui::GetCurrentContext()) {
        ImGuiIO& io = ImGui::GetIO();
        io.AddKeyEvent(ImGuiKey_Enter, false);
        io.AddKeyEvent(ImGuiKey_KeypadEnter, false);
        io.AddKeyEvent(ImGuiKey_Escape, false);
    }
    m_chatFocusPending = true;
    m_chatOpen.store(true);
    GameState::Get().chatOpen.store(true);
}

void LobbyUI::CloseChat() {
    m_chatOpen.store(false);
    GameState::Get().chatOpen.store(false);
    m_chatBuf[0] = 0;
    // v0.11.0: release the keys that close it, so ImGui never holds Enter down into the next opening.
    if (ImGui::GetCurrentContext()) {
        ImGuiIO& io = ImGui::GetIO();
        io.AddKeyEvent(ImGuiKey_Enter, false);
        io.AddKeyEvent(ImGuiKey_KeypadEnter, false);
        io.AddKeyEvent(ImGuiKey_Escape, false);
    }
}

// ---------------------------------------------------------------------------
// v0.10.0 item 6.7: ME3-styled overlay. The game's own menus are Scaleform (Flash) movies cooked into
// packages; authoring new ones isn't possible from the mod, so the ImGui overlay takes the game's look
// instead: near-black panels, square corners, thin pale-blue rules, white text and Segoe UI (closest
// system font to the game's menu face) when Windows has it.
// ---------------------------------------------------------------------------
static ImFont* g_fontDefault = nullptr;
static ImFont* g_fontMe3 = nullptr;
static ImFont* g_fontHeading = nullptr;   // v0.18.10 (L1): Bahnschrift for headings
ImFont* GameStyle::HeadingFont() { return g_fontHeading; }

void LobbyUI::InitStyle() {
    ImGuiIO& io = ImGui::GetIO();
    g_fontDefault = io.Fonts->AddFontDefault();
    char windir[MAX_PATH] = {0};
    if (GetWindowsDirectoryA(windir, sizeof(windir))) {
        const std::string path = std::string(windir) + "\\Fonts\\segoeui.ttf";
        if (GetFileAttributesA(path.c_str()) != INVALID_FILE_ATTRIBUTES) g_fontMe3 = io.Fonts->AddFontFromFileTTF(path.c_str(), 17.0f);
        const std::string head = std::string(windir) + "\\Fonts\\bahnschrift.ttf";   // v0.18.10 (L1): Windows 10 and later
        if (GetFileAttributesA(head.c_str()) != INVALID_FILE_ATTRIBUTES) g_fontHeading = io.Fonts->AddFontFromFileTTF(head.c_str(), 24.0f);
    }
    Log(std::string("LobbyUI: overlay fonts ready (") + (g_fontMe3 ? "Segoe UI" : "Segoe UI not found; default font") +
        (g_fontHeading ? ", headings Bahnschrift" : ", no Bahnschrift: headings in the body font") + ")");
}

// v0.18.11 (WORKLIST_2026-10-23b F5.3): in the game's colours a collapsing header used the selected-row red (ImGuiCol_Header)
// whether open or not; the game keeps red for the selected item, so a closed section is drawn in the button fill and only
// the open or hovered one in red
static bool g_me3Theme = false;
static bool SectionHeader(const char* label, ImGuiTreeNodeFlags flags = 0) {
    if (!g_me3Theme) return ImGui::CollapsingHeader(label, flags);
    using namespace GameStyle;
    const bool open = ImGui::GetStateStorage()->GetInt(ImGui::GetID(label), (flags & ImGuiTreeNodeFlags_DefaultOpen) ? 1 : 0) != 0;
    ImGui::PushStyleColor(ImGuiCol_Header, open ? Hex(kSelFillList, 0.95f) : Hex(kButton));
    ImGui::PushStyleColor(ImGuiCol_HeaderHovered, Hex(kSelFill));
    ImGui::PushStyleColor(ImGuiCol_HeaderActive, Hex(kSelFill));
    const bool r = ImGui::CollapsingHeader(label, flags);
    ImGui::PopStyleColor(3);
    return r;
}

void LobbyUI::ApplyTheme(bool me3) {
    g_me3Theme = me3;
    ImGuiStyle& st = ImGui::GetStyle();
    st = ImGuiStyle();
    ImGui::StyleColorsDark(&st);
    ImVec4* c = st.Colors;
    ImGui::GetIO().FontDefault = me3 && g_fontMe3 ? g_fontMe3 : g_fontDefault;
    if (!me3) {                                   // v0.4-v0.9 theme
        c[ImGuiCol_WindowBg]      = ImVec4(0.05f, 0.07f, 0.11f, 0.94f);
        c[ImGuiCol_Header]        = ImVec4(0.12f, 0.28f, 0.48f, 0.80f);
        c[ImGuiCol_HeaderHovered] = ImVec4(0.18f, 0.38f, 0.62f, 0.80f);
        c[ImGuiCol_HeaderActive]  = ImVec4(0.24f, 0.48f, 0.76f, 1.00f);
        c[ImGuiCol_Button]        = ImVec4(0.14f, 0.32f, 0.54f, 0.80f);
        c[ImGuiCol_ButtonHovered] = ImVec4(0.20f, 0.42f, 0.68f, 1.00f);
        c[ImGuiCol_ButtonActive]  = ImVec4(0.26f, 0.52f, 0.82f, 1.00f);
        c[ImGuiCol_FrameBg]       = ImVec4(0.10f, 0.14f, 0.20f, 0.80f);
        c[ImGuiCol_TitleBgActive] = ImVec4(0.10f, 0.22f, 0.40f, 1.00f);
        return;
    }
    // v0.18.10 (WORKLIST_2026-10-23 L1): the colours of the game's own menus (GameStyle.hpp): navy panels, cyan hairline
    // rims, near-white blue text, the selected row dark red with a red rim, square corners
    using namespace GameStyle;
    st.WindowRounding = st.ChildRounding = st.FrameRounding = st.PopupRounding = 0.0f;
    st.ScrollbarRounding = st.GrabRounding = st.TabRounding = 0.0f;
    st.WindowBorderSize = 1.0f;
    st.ChildBorderSize = 1.0f;
    st.FrameBorderSize = 1.0f;
    st.TabBorderSize = 1.0f;
    // v0.18.16 (the user: "look and feel"): the game's menus breathe more than ImGui's defaults
    st.WindowPadding = ImVec2(14.0f, 12.0f);
    st.FramePadding = ImVec2(10.0f, 5.0f);
    st.ItemSpacing = ImVec2(9.0f, 7.0f);
    st.ItemInnerSpacing = ImVec2(7.0f, 5.0f);
    st.ScrollbarSize = 11.0f;
    st.GrabMinSize = 12.0f;
    st.WindowTitleAlign = ImVec2(0.0f, 0.5f);
    st.WindowPadding = ImVec2(14, 12);
    st.FramePadding = ImVec2(9, 5);
    st.ItemSpacing = ImVec2(10, 7);
    st.WindowTitleAlign = ImVec2(0.0f, 0.5f);
    c[ImGuiCol_Text]                 = Hex(kText);
    c[ImGuiCol_TextDisabled]         = Hex(kLabel);
    c[ImGuiCol_WindowBg]             = Hex(kPanel, 0.94f);
    c[ImGuiCol_ChildBg]              = Hex(kPanel, 0.0f);
    c[ImGuiCol_PopupBg]              = Hex(kPanel, 0.98f);
    c[ImGuiCol_Border]               = Hex(kRimDim, 0.90f);
    c[ImGuiCol_BorderShadow]         = ImVec4(0, 0, 0, 0);
    c[ImGuiCol_Separator]            = Hex(kRim, 0.45f);
    c[ImGuiCol_SeparatorHovered]     = Hex(kRim, 0.80f);
    c[ImGuiCol_SeparatorActive]      = Hex(kButtonRim);
    c[ImGuiCol_TitleBg]              = Hex(kBgMid, 0.96f);
    c[ImGuiCol_TitleBgActive]        = Hex(kBgEdge, 0.98f);
    c[ImGuiCol_TitleBgCollapsed]     = Hex(kBgMid, 0.85f);
    c[ImGuiCol_MenuBarBg]            = Hex(kBgEdge);
    c[ImGuiCol_FrameBg]              = Hex(kRankEmpty, 0.95f);
    c[ImGuiCol_FrameBgHovered]       = Hex(kButton, 1.0f);
    c[ImGuiCol_FrameBgActive]        = Hex(kHover);
    c[ImGuiCol_Button]               = Hex(kButton);
    c[ImGuiCol_ButtonHovered]        = Hex(kHover);
    c[ImGuiCol_ButtonActive]         = Hex(kSelFill);
    c[ImGuiCol_Header]               = Hex(kSelFillList, 0.95f);   // the selected row: dark red, as the game's lists
    c[ImGuiCol_HeaderHovered]        = Hex(kButton);
    c[ImGuiCol_HeaderActive]         = Hex(kSelFill);
    c[ImGuiCol_Tab]                  = Hex(kButton);
    c[ImGuiCol_TabHovered]           = Hex(kHover);
    c[ImGuiCol_TabActive]            = Hex(kSelFill);
    c[ImGuiCol_TabUnfocused]         = Hex(kButton);
    c[ImGuiCol_TabUnfocusedActive]   = Hex(kSelFill);
    c[ImGuiCol_CheckMark]            = Hex(kButtonRim);
    c[ImGuiCol_SliderGrab]           = Hex(kButtonRim);
    c[ImGuiCol_SliderGrabActive]     = Hex(kList);
    c[ImGuiCol_PlotHistogram]        = Hex(kRankBought);
    c[ImGuiCol_PlotHistogramHovered] = Hex(kButtonRim);
    c[ImGuiCol_ScrollbarBg]          = Hex(kBarBg, 0.60f);
    c[ImGuiCol_ScrollbarGrab]        = Hex(kButtonRimDim, 0.85f);
    c[ImGuiCol_ScrollbarGrabHovered] = Hex(kButtonRim, 0.90f);
    c[ImGuiCol_ScrollbarGrabActive]  = Hex(kList);
    c[ImGuiCol_ResizeGrip]           = Hex(kRim, 0.25f);
    c[ImGuiCol_ResizeGripHovered]    = Hex(kRim, 0.60f);
    c[ImGuiCol_ResizeGripActive]     = Hex(kButtonRim);
    c[ImGuiCol_TableHeaderBg]        = Hex(kBgEdge);
    c[ImGuiCol_TableBorderStrong]    = Hex(kRimDim);
    c[ImGuiCol_TableBorderLight]     = Hex(kRimDim, 0.5f);
    c[ImGuiCol_TableRowBg]           = ImVec4(0, 0, 0, 0);
    c[ImGuiCol_TableRowBgAlt]        = Hex(kPanelLow, 0.35f);
    c[ImGuiCol_TextSelectedBg]       = Hex(kButtonRim, 0.40f);
    c[ImGuiCol_NavHighlight]         = Hex(kButtonRim);
}

// Main menu, overlay hidden, no session: a small hint so players find the co-op lobby.
void LobbyUI::RenderMenuHint(const GameSnapshot& s) {
    const CoopSettings& c = GameState::Get().Settings();
    if (m_visible || !c.menuHint.load() || s.role != static_cast<int>(NetRole::None) || !KeyNamesDetail::SameNoCase(s.mapName, "EntryMenu")) return;
    std::string keys = KeyName(c.keyOverlay.load());
    // v0.18.16: a small game-style box with the key as a chip
    const ImVec2 size = ImGui::GetIO().DisplaySize;
    GamePopup::Spec p;
    p.id = "menuhint";
    p.title = "Extranet Co-op";   // the mod's name (the user, 12 Nov)
    p.keys = { { keys, "Host or join a game" } };
    p.scale = 0.85f;
    p.x = size.x * 0.03f;
    p.y = size.y * 0.94f;
    p.bottom = true;
    GamePopup::Draw(ImGui::GetBackgroundDrawList(), p);
}

void LobbyUI::Render() {
    const GameSnapshot s = GameState::Get().Read();
    if (m_autoHide.exchange(false) && !m_userToggled.exchange(true) && m_visible) {   // v0.18.10 (B7.2), once
        m_visible = false;
        Log("LobbyUI: overlay closed after the first load from the main menu (F11 / Insert opens it)");
    }
    GameState::Get().overlayVisible.store(m_visible);
    const int wantTheme = GameState::Get().Settings().me3Style.load() ? 1 : 0;
    if (wantTheme != m_themeApplied) { ApplyTheme(wantTheme != 0); m_themeApplied = wantTheme; }
    if (m_chatOpen.load() && s.role == static_cast<int>(NetRole::None)) CloseChat();   // session ended
    RenderPlayerHud(s);
    RenderPings(s);
    RenderChat(s);
    if (WantsNetLine(s)) RenderNetLine(s);
    RenderDownedScreen(s);
    RenderMenuHint(s);
    RenderGameWindows(s);                        // v0.18.5: a game's own windows (ME3: the squad menu)
    if (!m_visible) return;

    ImGui::SetNextWindowSize(ImVec2(560, 640), ImGuiCond_FirstUseEver);
    // The title shows the bound overlay keys (Cowork: it said "F11 / Insert" after a rebind); "###"
    // keeps the window's identity (position, size) when the text changes.
    const CoopSettings& keys = GameState::Get().Settings();
    std::string hideKeys = KeyName(keys.keyOverlay.load());
    if (keys.keyOverlay2.load()) hideKeys += " / " + KeyName(keys.keyOverlay2.load());
    const std::string title = std::string(GameInfo::kOverlayTitle) + "  v" ME3LE_COOP_VERSION_STRING "   (" + hideKeys + " to hide)###coopmain";
    if (ImGui::Begin(title.c_str(), &m_visible)) {
        if (g_me3Theme) GamePopup::WindowBrackets();   // v0.18.16: the game's frame
        if (!s.hooked || !s.gameThreadAlive) {
            ImGui::TextColored(kAmber, s.hooked ? "Waiting for the game thread (loading?)..." : "Waiting for the engine to start...");
        }
        ImGui::TextWrapped("Status: %s", s.statusMessage.c_str());
        ImGui::Separator();

        RenderConnection(s);
        if (s.role != static_cast<int>(NetRole::None)) {
            if (SectionHeader("Squad", ImGuiTreeNodeFlags_DefaultOpen)) RenderSquad(s);
            if (SectionHeader("Connection")) RenderNetStats(s);
            // menu tidy (DECISIONS ad429ccc): a game with nothing to show here (a port's host) skips the header
            if (WantsCombat(s) && SectionHeader("Combat", ImGuiTreeNodeFlags_DefaultOpen)) RenderCombat(s);
            if (s.dialogueActive && SectionHeader("Host conversation", ImGuiTreeNodeFlags_DefaultOpen)) RenderDialogue(s);
        }
        if (SectionHeader("Settings")) RenderSettings(s, false);
        if (SectionHeader("Keys and controller")) RenderKeys();
        else if (m_captureTarget.load() >= 0) m_captureTarget.store(-1);   // section closed mid-capture
        if (SectionHeader("Diagnostics")) {
            RenderDiagnostics(s);                // the game's own lines and tools
            RenderSettings(s, true);             // the sync switches and logging (moved here from Settings)
        }
    }
    ImGui::End();
}

// menu tidy (DECISIONS ad429ccc, the user: Host and Join bigger and more obvious for players new to the mod): a large
// button in the game's colours, filled with the selected-row colour and a bright rim, in the heading face; smaller for
// Stop hosting / Disconnect
static bool BigButton(const char* label, bool primary) {
    using namespace GameStyle;
    const ImVec2 size = primary ? ImVec2(250.0f, 42.0f) : ImVec2(190.0f, 32.0f);
    ImFont* head = primary ? HeadingFont() : nullptr;
    int colors = 0;
    if (g_me3Theme) {
        ImGui::PushStyleColor(ImGuiCol_Button, Hex(primary ? kSelFill : kButton));
        ImGui::PushStyleColor(ImGuiCol_ButtonHovered, Hex(primary ? kSelRim : kHover));
        ImGui::PushStyleColor(ImGuiCol_ButtonActive, Hex(kSelFillList));
        ImGui::PushStyleColor(ImGuiCol_Border, Hex(primary ? kSelRim : kButtonRim));
        ImGui::PushStyleColor(ImGuiCol_Text, Hex(primary ? kSelText : kText));
        colors = 5;
    }
    ImGui::PushStyleVar(ImGuiStyleVar_FrameBorderSize, primary ? 2.0f : 1.0f);
    if (head) ImGui::PushFont(head);
    const bool r = ImGui::Button(label, size);
    if (head) ImGui::PopFont();
    ImGui::PopStyleVar();
    if (colors) ImGui::PopStyleColor(colors);
    return r;
}

void LobbyUI::RenderConnection(const GameSnapshot& s) {
    NetManager& net = NetManager::Get();
    const NetRole role = static_cast<NetRole>(s.role);
    SteamService& steam = SteamService::Get();
    const bool steamOn = steam.On() && GameState::Get().Settings().steamNetworking.load();

    if (role == NetRole::None) {
        if (!m_nameDefaulted) {                 // v0.6.0: NetManager's name (the Windows user name, or the Steam name since v0.12.0)
            m_nameDefaulted = true;
            snprintf(m_name, sizeof(m_name), "%s", net.LocalName().c_str());
        }
        if (ImGui::InputText("Your name", m_name, sizeof(m_name))) net.SetLocalName(m_name);
        ImGui::InputText("Session password", m_password, sizeof(m_password), ImGuiInputTextFlags_Password);
        ImGui::TextDisabled("Optional. Set it when hosting over the internet; joiners must enter the same one.");
        // v0.12.0 (stage 8): one Host button for every way in; joining by IP or through Steam.
        ImGui::Spacing();
        if (BigButton("HOST A GAME", true)) net.StartHost(static_cast<uint16_t>(m_port), m_password, m_name);
        ImGui::SameLine();
        ImGui::BeginGroup();
        ImGui::TextDisabled("Other players join you");
        ImGui::TextDisabled(steamOn ? (GameState::Get().Settings().hostAlsoOnIp.load() ? "on Steam and IP" : "on Steam only") : "on IP");
        ImGui::EndGroup();
        ImGui::Spacing();
        ImGui::TextDisabled("Or join someone else's game:");
        if (ImGui::BeginTabBar("##jointabs")) {
            if (ImGui::BeginTabItem("IP")) {
                ImGui::InputText("Host IP", m_ip, sizeof(m_ip));
                ImGui::InputInt("Port", &m_port);
                if (m_port < 1024 || m_port > 65535) m_port = DEFAULT_COOP_PORT;
                if (BigButton("JOIN GAME", true)) net.Connect(m_ip, static_cast<uint16_t>(m_port), m_password, m_name);
                ImGui::EndTabItem();
            }
            if (ImGui::BeginTabItem("Steam friends")) {
                ImGui::TextWrapped("%s", steam.StatusLine().c_str());
                if (steamOn) {
                    const auto friends = steam.Friends();
                    int shown = 0;
                    for (const SteamFriendRow& f : friends) {
                        ImGui::PushID(static_cast<int>(f.id & 0x7FFFFFFF));
                        ImGui::BulletText("%s%s", f.name.c_str(), f.joinable ? "  - hosting co-op" : f.playingThisGame ? "  - playing ME LE" : "");
                        if (f.joinable) {
                            ImGui::SameLine();
                            if (ImGui::SmallButton("Join")) net.ConnectSteam(f.joinHost, m_password, m_name);
                        }
                        ImGui::PopID();
                        ++shown;
                    }
                    if (!shown) ImGui::TextDisabled("No Steam friends in ME LE right now (the list refreshes every few seconds).");
                    ImGui::SetNextItemWidth(220);
                    ImGui::InputText("##steamid", m_steamId, sizeof(m_steamId), ImGuiInputTextFlags_CharsDecimal);
                    ImGui::SameLine();
                    if (ImGui::Button("Join by Steam ID")) {
                        const unsigned long long id = strtoull(m_steamId, nullptr, 10);
                        if (id) net.ConnectSteam(id, m_password, m_name);
                    }
                } else {
                    ImGui::TextDisabled("Start the game through Steam (and keep steam_api64.dll next to the ASI), or join by IP.");
                }
                ImGui::EndTabItem();
            }
            ImGui::EndTabBar();
        }
        return;
    }

    if (role == NetRole::Host) {
        std::string where;
        if (net.HostingOnIp()) where = "UDP " + std::to_string(net.Port());
        if (net.HostingOnSteam()) where += (where.empty() ? "" : " and ") + std::string("Steam");
        ImGui::TextColored(kGreen, "HOSTING on %s  - you are Commander Shepard", where.c_str());
        for (uint8_t slot = 1; slot < kMaxPlayers; ++slot) {
            if (s.slotConnected[slot]) ImGui::BulletText("Player %u: connected (%s)", slot + 1, net.SlotTransport(slot).c_str());
            else ImGui::TextDisabled("  Player %u: open", slot + 1);
        }
        if (s.connected) ImGui::Text("Worst round-trip: %u ms", s.rttMs);
        if (BigButton("Stop hosting", false)) net.Disconnect();
        if (net.HostingOnSteam()) {   // v0.12.0: invites
            ImGui::SameLine();
            if (BigButton("Invite friend (Steam)", false)) steam.OpenInviteOverlay();
            if (ImGui::TreeNode("Invite a Steam friend playing ME LE")) {
                int shown = 0;
                for (const SteamFriendRow& f : steam.Friends()) {
                    if (!f.playingThisGame) continue;
                    ImGui::PushID(static_cast<int>(f.id & 0x7FFFFFFF));
                    ImGui::BulletText("%s", f.name.c_str());
                    ImGui::SameLine();
                    if (ImGui::SmallButton("Invite")) steam.Invite(f.id);
                    ImGui::PopID();
                    ++shown;
                }
                if (!shown) ImGui::TextDisabled("No Steam friends in ME LE right now.");
                ImGui::TreePop();
            }
        }
    } else {
        ImGui::TextColored(kBlue, "CLIENT - Player %u   (%s, %s)", s.mySlot + 1, net.HostAddress().c_str(), net.SlotTransport(0).c_str());
        if (s.connected) ImGui::TextColored(kGreen, "Connected, round-trip %u ms", s.rttMs);
        else ImGui::TextColored(kAmber, "Connecting / handshaking...");
        if (BigButton("Disconnect", false)) net.Disconnect();
        if (s.hostSaveKnown) {
            if (s.hostSaveLoadedHere) ImGui::TextColored(kGreen, "Playing the host's save (%s)", s.hostSaveFile.c_str());
            else ImGui::TextDisabled("Host is on %s/%s", s.hostSaveCareer.c_str(), s.hostSaveFile.c_str());
        }
    }
    const char* mapTag = s.inMission ? "   [combat mission]" : "";
#if ME_GAME == 2
    // v0.19.32 (me2-qa, 000513): ME2's squad follows in its hubs too (BioP_CitHub, KroHub, OmgHub, TwrHub), so InMission is
    // true there by design; only the label says hub.
    {
        std::string lower = s.mapName;
        std::transform(lower.begin(), lower.end(), lower.begin(), ::tolower);
        if (s.inMission && lower.find("hub") != std::string::npos) mapTag = "   [hub, squad with you]";
    }
#endif
    ImGui::Text("Map: %s%s", s.mapName.c_str(), mapTag);
    if (!s.sessionWarning.empty()) ImGui::TextColored(kAmber, "%s", s.sessionWarning.c_str());
}

void LobbyUI::RenderDialogue(const GameSnapshot& s) {
    if (!s.dialogueSubtitle.empty()) ImGui::TextWrapped("\"%s\"", s.dialogueSubtitle.c_str());
    for (size_t i = 0; i < s.dialogueReplies.size(); ++i) {
        const bool sel = static_cast<int>(i) == s.dialogueSelected;
        if (sel) ImGui::TextColored(kGreen, "> %s", s.dialogueReplies[i].c_str());
        else ImGui::Text("  %s", s.dialogueReplies[i].c_str());
    }
}

// v0.10.3 (user request 2026-10-15): the settings in collapsible groups (the first one open), each with
// its role in the header and a "Reset this group" button. Settings that only matter to the other role
// are greyed out while connected; their tooltip says who they affect. ImGui keeps the open groups for
// the session.
// Menu tidy (12 Nov, DECISIONS ad429ccc): `diagnostics` false draws the player's groups (Settings); true draws the
// mod's sync switches and logging, which moved under Diagnostics (turning one off breaks co-op; defaults unchanged).
// Settings a game never reads are left out there (ME1/ME2: #if ME_GAME == 3); they keep their defaults.
void LobbyUI::RenderSettings(const GameSnapshot& s, bool diagnostics) {
    CoopSettings& c = GameState::Get().Settings();
    static const CoopSettings kDefaults;
    const NetRole role = static_cast<NetRole>(s.role);
    enum Who { Both, HostOnly, ClientOnly };
    std::vector<std::function<void()>> resets;    // the open group's defaults
    auto other = [&](Who w) {
        return (w == HostOnly && role == NetRole::Client) || (w == ClientOnly && role == NetRole::Host);
    };
    auto tip = [&](const char* help, Who w) {
        if (!ImGui::IsItemHovered(ImGuiHoveredFlags_AllowWhenDisabled)) return;
        const char* who = w == HostOnly ? "Affects the host." : w == ClientOnly ? "Affects clients." : nullptr;
        if (help && who) ImGui::SetTooltip("%s\n%s", help, who);
        else if (help) ImGui::SetTooltip("%s", help);
        else if (who) ImGui::SetTooltip("%s", who);
    };
    auto box = [&](const char* label, std::atomic<bool> CoopSettings::*m, const char* help, Who w = Both) {
        resets.push_back([&c, m] { (c.*m).store((kDefaults.*m).load()); });
        ImGui::BeginDisabled(other(w));
        bool b = (c.*m).load();
        if (ImGui::Checkbox(label, &b)) (c.*m).store(b);
        ImGui::EndDisabled();
        tip(help, w);
    };
    auto number = [&](const char* label, std::atomic<int> CoopSettings::*m, int step, int fast, int lo, int hi, const char* help, Who w = Both) {
        resets.push_back([&c, m] { (c.*m).store((kDefaults.*m).load()); });
        ImGui::BeginDisabled(other(w));
        int v = (c.*m).load();
        ImGui::SetNextItemWidth(120);
        if (ImGui::InputInt(label, &v, step, fast)) (c.*m).store(std::max(lo, std::min(v, hi)));
        ImGui::EndDisabled();
        tip(help, w);
    };
    auto group = [&](const char* title, bool firstOpen) {
        resets.clear();
        return ImGui::TreeNodeEx(title, firstOpen ? ImGuiTreeNodeFlags_DefaultOpen : 0);
    };
    auto endGroup = [&](const char* id) {
        ImGui::PushID(id);
        if (ImGui::SmallButton("Reset this group to defaults")) for (auto& r : resets) r();
        ImGui::PopID();
        ImGui::TreePop();
    };

    if (diagnostics) {
        // moved from Settings (12 Nov): the mod's own plumbing; every switch here is on, and turning one off breaks co-op
        if (group("Sync (for testing; leave on)", false)) {
            ImGui::TextDisabled("These keep the games in step. Turn one off only to test what it does.");
            box("Follow host into missions (client)", &CoopSettings::autoFollowMap,
                "When the host starts a mission you return to the main menu; the host saves there as soon as it can and that save downloads.", ClientOnly);
            box("Download host save when the host loads one (client)", &CoopSettings::autoFetchHostSave,
                "Your copy is backed up first. You still load it yourself from Load Game.", ClientOnly);
            box("Mirror enemies from host (client)", &CoopSettings::enemyAuthority,
                "Puppet enemies from the host's snapshots and report your damage to the host.", ClientOnly);
            box("Hide enemies the host doesn't have (client)", &CoopSettings::hideOrphanEnemies,
                "Enemies that only exist in your game are hidden and frozen.", ClientOnly);
            box("Story triggers only from the host (client)", &CoopSettings::hostOnlyTriggers,
                "Triggers meant for Shepard alone (scene starts, enemy spawns, doors) fire in your game only when they fire in "
                "the host's, even when the squadmate you control walks into them first.", ClientOnly);
            box("Run the host's mission events (client)", &CoopSettings::kismetSync,
                "Consoles, cutscenes, enemy spawns: when the host's mission script fires an event, yours fires the same one.", ClientOnly);
            box("Plot follows the host", &CoopSettings::plotSync,
                "Plot flags and counters the host's game changes during the session are copied to the clients, so scripted "
                "branches match. A client that loads a save gets the host's whole table.");
            box("Mirror host cutscene camera", &CoopSettings::cinematicMirror, nullptr, ClientOnly);
            box("Mirror host conversations", &CoopSettings::dialogueMirror, nullptr, ClientOnly);
#if ME_GAME == 3
            box("Mirror conversation interrupts", &CoopSettings::mirrorInterrupts,
                "When the host takes a Paragon/Renegade interrupt mid-line, the clients' conversation takes it too.");
#endif
            box("Sync level streaming", &CoopSettings::streamingSync, nullptr);
            box("Sync doors", &CoopSettings::doorSync, nullptr);
            endGroup("sync");
        }
        if (group("Logging", false)) {
#if ME_GAME == 3
            box("Share my log with clients (host)", &CoopSettings::shareLogWithClients,
                "A client's log bundle can include the last 2 MB of your " ME_COOP_MOD_NAME ".log.", HostOnly);
#endif
            bool dbg = IsDebugLogging();
            if (ImGui::Checkbox("Verbose logging", &dbg)) SetDebugLogging(dbg);
            resets.push_back([] { SetDebugLogging(false); });
            endGroup("diag");
        }
        return;
    }

    if (group("Joining and saves", true)) {
        box("Load the host's save automatically (client)", &CoopSettings::autoLoadHostSave,
            "On joining, when the host starts a mission and when the host loads a save: download it and load it without the menus.", ClientOnly);
        box("Return to main menu when the session ends (client)", &CoopSettings::menuOnSessionEnd,
            "Your world was driven by the host, so it can't continue as single player.", ClientOnly);
        box("Keep co-op saves apart (client, experimental)", &CoopSettings::coopSavesApart,
            "Downloaded host saves go to a Coop_<career> folder instead of the host's career folder, so they don't mix with your own saves. "
            "Untested: turn it off if loading the host's save fails.", ClientOnly);
#if ME_GAME == 3
        box("Use the host's difficulty (client)", &CoopSettings::useHostDifficulty,
            "Damage you deal is reported to the host; matching difficulty keeps the numbers the same. Your own setting is not changed.", ClientOnly);
#endif
        box("Require matching mods (host)", &CoopSettings::requireMatchingMods,
            "Off: a client whose ME3Tweaks/DLC_MOD mods differ joins with a warning. On: it is refused. Official DLC must always match.", HostOnly);
        // v0.12.0 (stage 8): Steam networking. Takes effect for the next Host/Join; Steam itself starts with the game.
        box("Steam networking", &CoopSettings::steamNetworking,
            "Host on Steam as well, and join Steam friends without IP addresses or port forwarding (Steam relays the traffic). "
            "Needs the game started through Steam and steam_api64.dll next to the ASI. EA app players use IP.");
        box("Host also on LAN/IP (host)", &CoopSettings::hostAlsoOnIp,
            "While hosting on Steam, also accept players who join by IP address (for example EA app players).", HostOnly);
        box("Show me as joinable to Steam friends (host)", &CoopSettings::steamJoinable,
            "Steam friends see your session and can join it from their friends list or an invite.", HostOnly);
        endGroup("join");
    }
    if (group("Downed and revive", false)) {
#if ME_GAME == 3
        box("Co-op players revive the host", &CoopSettings::hostRevive,
            "While players are connected, Shepard goes down instead of dying; a co-op player revives him with Unity "
            "(medi-gel) from their power wheel. If everyone is down, Shepard dies and the game reloads (clients follow).");
#else
        box("Co-op players revive the host", &CoopSettings::hostRevive,
            "While players are connected in a mission, Shepard goes down instead of dying; a co-op player revives him with "
            "1 of the squad's medi-gel (hold Use next to him for 2 s, or the overlay's Revive button). If nobody does in "
            "time, the squad has no medi-gel or every player is down, Shepard dies and the game reloads (clients follow).");
#endif
#if ME_GAME == 3
        box("Medi-gel revive: Unity on the client's wheel", &CoopSettings::medigelRevive,
            "While a player is down, your squadmate gets Unity on its power wheel; casting it revives everyone who is down, from any range.");
        box("Downed Shepard falls (ragdoll)", &CoopSettings::downedRagdoll, "Shepard collapses while down and stands up when revived, on every machine.");
#endif
        number("Bleed-out time (s, host)", &CoopSettings::bleedOutSeconds, 10, 30, 0, 600,
               "A downed Shepard dies after this long unless a co-op player revives him. 0 = never.", HostOnly);
        endGroup("revive");
    }
    if (group("Combat and powers", false)) {
#if ME_GAME == 3   // v0.19.1: stand-ins are off in ME2 (spawning an enemy copy crashed ME2)
        box("Stand-ins for missing enemies (client)", &CoopSettings::enemyStandIns,
            "A host enemy that never spawned in your game gets a stand-in from its archetype at the host's position after 3 s, "
            "driven by the host like the others; your own copy replaces it if it spawns later. The log says why yours didn't spawn.", ClientOnly);
#elif ME_GAME == 1   // v0.20.62 (user decision D3): an experiment in ME1, off by default
        box("Stand-ins for missing enemies (client, experimental)", &CoopSettings::enemyStandIns,
            "Off by default. A host enemy your game never spawned gets a copy made from its archetype at the host's position, driven by "
            "the host like the others; your own copy replaces it if it spawns later. Spawning enemy copies crashed ME2, so this is a test.", ClientOnly);
#endif
        box("Sync powers and ragdolls", &CoopSettings::powerSync,
            "Client: your power casts are repeated by the host, so lifts, freezes and burns happen in the host's game "
            "(your own damage report near the target is dropped when the host casts it). Enemies ragdolled on the host ragdoll here too.");
#if ME_GAME == 3
        box("Show other players' powers", &CoopSettings::powerCastFx,
            "Client: the host's Shepard, the other players' squadmates and the unclaimed squadmates visibly cast their powers "
            "here: the cast animation, the effects, a thrown grenade or a Warp in flight and the detonation. Only the look: "
            "damage, lifts and freezes stay the host's. Your own casts are unchanged.", ClientOnly);
        box("Hotbar shows your squadmate's powers (client)", &CoopSettings::hotbarSquadPowers,
            "While you control a squadmate, the 8 quick slots (upper left) hold its powers; a slot casts like the power wheel "
            "and the host repeats it. Shepard's slots come back when you hand the squadmate back. Not tested in a session yet.", ClientOnly);
        box("Sync melee and enemy grabs", &CoopSettings::syncMelee,
            "A client's melee plays on its squadmate in the host's game (where the hit counts). When an enemy grabs a "
            "client's squadmate on the host (Brute, Banshee, Atlas), that client loses control until it lets go.");
        box("Clients can loot (host)", &CoopSettings::sharedLoot,
            "A client pressing Use next to medi-gel, credits, grenades or a weapon picks it up for the squad (the host's game takes it). "
            "Ammo crates stay Shepard's in the host's game; a client's Use at one refills that client's own squadmate (v0.13.0).", HostOnly);
        box("Clients can buy at stores (host)", &CoopSettings::clientPurchases,
            "A client buying a weapon, mod, upgrade or armour at a store asks the host's game to buy it with the squad's credits "
            "(the host's Shepard gets it, as in single player). Bonus powers, respecs and intel stay the host's to buy.", HostOnly);
#endif
        box("Power hotkeys Alt+1..Alt+4", &CoopSettings::powerHotkeys, "Cast your squadmate's powers 1-4 without the power wheel.", ClientOnly);
#if ME_GAME == 3
        box("Squadmate callouts (host)", &CoopSettings::squadVoices,
            "Players' squadmates call out their powers and weapon changes on the host, as AI squadmates do.", HostOnly);
#endif
#if ME_GAME != 1
        number("Co-op squadmates: health comes back after (s, host)", &CoopSettings::squadRegenDelaySec, 1, 5, 3, 30,
               "A squadmate a co-op player controls gets its health back this long after its last hit. AI squadmates keep the "
               "game's. Shields regenerate as usual.", HostOnly);
        number("...and refills over (s, host, 0 = at once)", &CoopSettings::squadRegenRefillSec, 1, 5, 0, 30,
               "The health then climbs to full over this long instead of jumping there; a hit stops it, and the wait starts again.", HostOnly);
#endif
#if ME_GAME == 3
        box("Co-op players can learn extra powers (host)", &CoopSettings::extraPowers,
            "On by default. A co-op player may teach its squadmate powers from the game's other classes (squad menu -> Abilities -> "
            "Learn a power), paying the rank-1 points. They stay in the save, also when it is later played without the mod.", HostOnly);
        if (GameState::Get().Settings().extraPowers.load())
            number("...at most per squadmate (host)", &CoopSettings::extraPowerMax, 1, 1, 0, 3, "Extra powers each squadmate may have.", HostOnly);
#endif
        endGroup("combat");
    }
#if ME_GAME == 3
    if (group("Enemies and difficulty (host)", false)) {
        box("Scale enemies for co-op (host)", &CoopSettings::enemyScaling,
            "Enemy max health and enemy damage as a percent of the game's values. Suggested health: 100% solo, "
            "130% with 2 players, 160% with 3. Applies to enemies that appear after it is turned on.", HostOnly);
        if (c.enemyScaling.load()) {
            number("Enemy health %", &CoopSettings::enemyHealthPct, 10, 50, 25, 500, nullptr, HostOnly);
            number("Enemy damage %", &CoopSettings::enemyDamagePct, 10, 50, 25, 500, nullptr, HostOnly);
        }
        number("Extra enemies % (host)", &CoopSettings::extraEnemyPct, 10, 25, 0, 100,
               "Chance that each enemy a mission spawns brings one more of its kind. 0 = off. Experimental.", HostOnly);
        number("...with at least N players", &CoopSettings::extraEnemyMinPlayers, 1, 1, 2, static_cast<int>(kMaxPlayers), nullptr, HostOnly);
        endGroup("enemies");
    }
    if (group("Your squadmate and camera (client)", false)) {
        box("Shepard's camera on your squadmate (client)", &CoopSettings::matchShepardCamera,
            "While you control a squadmate, the camera follows it like Shepard's, further back by the distance below, "
            "and the squadmate turns as fast as Shepard.", ClientOnly);
        if (c.matchShepardCamera.load())
            number("Squadmate camera distance %", &CoopSettings::squadCameraHookPct, 10, 25, 50, 250, nullptr, ClientOnly);
        box("Squadmate faces where you look (client)", &CoopSettings::snapSquadYaw,
            "Your squadmate's body turns with the camera every frame, like Shepard's (outside cover and actions).", ClientOnly);
        endGroup("camera");
    }
#endif
    if (group("Other players' characters", false)) {
        box("Show other players firing", &CoopSettings::showRemoteFiring,
            "Muzzle flash, sound, tracer and recoil on the other players' characters when they shoot (visual only).");
#if ME_GAME == 3
        box("Show other players in cover", &CoopSettings::showRemoteCover,
            "Other players' characters take cover (standing or crouched) where they do, and pop up or lean out when they aim. "
            "Experimental: in the first test the characters kept standing.");
        box("Other players' heads don't follow your camera", &CoopSettings::stillRemoteHeads,
            "Stops other players' characters (for a client: the host's Shepard) turning their head toward your camera. "
            "Their body still turns to where they aim.");
#endif
        endGroup("others");
    }
    if (group("Story, conversations and pausing", false)) {
        box("Hand squadmates to the story when it needs them (host)", &CoopSettings::storyBorrow,
            "When the mission script, a cutscene or a conversation needs a squadmate a player controls (it walks them to a "
            "mark, hides or swaps them), the host's AI takes it over and that player watches; control comes back when "
            "the scene is over. Off: the scene can wait forever until the player releases the squadmate.", HostOnly);
        box("Clients play the mission intro (host, experimental)", &CoopSettings::introCoop,
            "On by default (v0.18.2). When you open squad selection, clients load the chapter save the game just wrote and "
            "reach their own squad screen (covered: you pick the squad and outfits); a panel shows who is ready. Your "
            "confirm waits until everyone is there, then they launch with your squad and play the intro too. After 30 s "
            "the Squad section offers \"Start without them\": late players join after your intro. Off: clients "
            "join after your intro, as before.", HostOnly);
        box("Hide my reply wheel (client)", &CoopSettings::hideClientWheel,
            "In conversations the host is having, the host picks; your wheel is hidden. Subtitles and the camera stay.", ClientOnly);
        box("Dialogue voting", &CoopSettings::dialogueVoting,
            "On by default (v0.18.2); the host's setting decides. Clients vote for a reply while the host's wheel is up: "
            "1-6 while their own game shows the conversation, Ctrl+1..6 otherwise (plain digits would fire powers there, "
            "and a digit you bound to a mod key keeps Ctrl). The vote box sits lower centre, where the wheel would be. "
            "The host sees the votes and can pick any time; after the seconds below the reply with the most votes is "
            "picked. If nobody has voted by then, the vote stays open; once someone has, the others get 10 s more. A tie is the host's.", HostOnly);
        if (c.dialogueVoting.load()) number("Vote seconds", &CoopSettings::voteSeconds, 1, 5, 3, 60, nullptr);
        box("Never pause during co-op", &CoopSettings::noPauseInCoop,
            "Like ME3 multiplayer: the pause menu, power/weapon wheels, journal and switching away from the game window "
            "no longer stop the world while players are connected. Off: the host pausing freezes every client's enemies.");
        endGroup("story");
    }
    if (group("Normandy and hubs", false)) {
#if ME_GAME == 3
        box("Walk around the Normandy together", &CoopSettings::walkaroundBodies,
            "On the Normandy everyone walks their own Shepard. Other players appear as their squadmate (the host as Shepard). "
            "Off: clients follow the host's view instead. All players should use the same setting.");
        box("...and in the Citadel hubs", &CoopSettings::walkaroundHubs,
            "Same on the Citadel hub maps. There, other players appear as Shepard if their squadmate isn't part of the map.");
        box("...as your squadmate (client)", &CoopSettings::walkAsSquadmate,
            "On your own screen you walk as your claimed squadmate too, the same body the others see (Shepard is hidden; he "
            "comes back for conversations and cutscenes). Where the map has no copy of your squadmate, you stay Shepard.", ClientOnly);
#endif
        {   // v0.18.2 (P6, user decisions 2026-10-19): replaces "No own uses on the ship"
            resets.push_back([&c] { c.hubUseMode.store(kDefaults.hubUseMode.load()); });
            const bool off = role == NetRole::Host;
            ImGui::BeginDisabled(off);
            int mode = std::max(0, std::min(2, c.hubUseMode.load()));
            const char* modes[] = { "Sorted (story and missions through the host)", "All off (elevators, doors, stores only)", "Off (everything runs here)" };
            ImGui::SetNextItemWidth(330);
            if (ImGui::Combo("Your uses in hubs (client)", &mode, modes, 3)) c.hubUseMode.store(mode);
            ImGui::EndDisabled();
            tip("Sorted: on the Normandy and the Citadel, uses that change nothing lasting (ambient crew lines, repeatable "
                "chats, models, codex, datapads) run in your own game; if one changes the plot after all it is set back and "
                "goes to the host next time. Uses that change the story or start a mission are sent to the host, who must "
                "be near (about 15 m) and accepts or declines (F7 / F8). You can't talk to the squadmate you play. All off: "
                "the old rule (elevators, doors, lifts, ladders, stairs and stores only). Off: everything runs in your game "
                "only (desyncs).", ClientOnly);
        }
        box("Show the host's galaxy map position (host)", &CoopSettings::galaxyView,
            "While the host flies the galaxy map, clients see which cluster, system and planet it is at.", HostOnly);
        endGroup("hubs");
    }
    if (group("HUD and interface", false)) {
        box("Player names over characters", &CoopSettings::showNameTags, "\"Name \xC2\xB7 Squadmate\" above each other player's character.");
        box("Player health rows (top right)", &CoopSettings::showHealthRows, "Shields and health of every player in the session.");
        box("Connection line (bottom right)", &CoopSettings::showNetStatsHud, "Each player's ping and packet loss while connected. The full table is under Connection.");
        box("Text chat (Enter)", &CoopSettings::chatEnabled, "Enter opens a chat line during a session; Enter sends, Esc cancels. The Ping key (see the key list) marks what you aim at.");
        box("Co-op hint on the main menu", &CoopSettings::menuHint, "A small \"Extranet Co-op\" box with the overlay key on the main menu while this window is hidden.");
// v0.19.117: ME2 too (its power pictures; the user's decision 7 Nov); v0.21.139: ME1 too (its item icons, J5)
#if 1
        // v0.18.11 (WORKLIST_2026-10-23b F6): the squad menu's pictures come from a cache made from this PC's own install
        static std::string s_cacheMsg;
        ImGui::TextDisabled("Squad menu pictures: %s", PictureCache::Status().c_str());
        if (ImGui::Button("Build the picture cache")) PictureCache::StartTool(s_cacheMsg);
        tip("Starts " ME_COOP_MOD_NAME "_TextureCache in a window of its own. It waits until you quit the game, then exports the game's "
#if ME_GAME == 3
            "weapon and outfit pictures"
#elif ME_GAME == 1
            "weapon, maker and upgrade icons"
#else
            "power pictures"
#endif
            " from your install (about two minutes); start the game again to see them. Nothing is downloaded.", Both);
        if (!s_cacheMsg.empty()) ImGui::TextWrapped("%s", s_cacheMsg.c_str());
#endif
        endGroup("hud");
    }
}

// v0.4.7. Stage 3 run 7: "DOWN" only showed inside the overlay, which is usually hidden. Dim the
// whole screen and say so, whether or not the overlay is open.
static bool ClientDownedScreen(const GameSnapshot& s) {
    return static_cast<NetRole>(s.role) == NetRole::Client && s.possessing && s.myDowned;
}
static bool HostDownedScreen(const GameSnapshot& s) {
    return static_cast<NetRole>(s.role) == NetRole::Host && s.hostDowned;
}
static bool ReviveBanner(const GameSnapshot& s) {     // v0.4.9: the host is down, a client can help
#if ME_GAME == 3
    return static_cast<NetRole>(s.role) == NetRole::Client && s.possessing && !s.myDowned && s.hostDowned;
#else
    return static_cast<NetRole>(s.role) == NetRole::Client && !s.myDowned && s.hostDowned;   // v0.19.1: the button works from anywhere
#endif
}

static bool SpecialSectionBanner(const GameSnapshot& s) {   // v0.7.0 item 21
    return static_cast<NetRole>(s.role) == NetRole::Client && !s.hostSpecialSection.empty();
}
static bool StoryBorrowBanner(const GameSnapshot& s) {      // v0.13.0 (stage 9 §1)
#if ME_GAME != 3
    if (s.fullScreenGui) return false;                      // ME2 v0.19.90 (000807): not drawn over a Bink movie or a full-screen GUI
#endif
    return static_cast<NetRole>(s.role) == NetRole::Client && !s.storyBorrow.empty();
}
static bool GrabbedBanner(const GameSnapshot& s) {          // v0.8.0 item 27
    return static_cast<NetRole>(s.role) == NetRole::Client && !s.grabbedBy.empty();
}

bool LobbyUI::WantsScreenOverlay() const {
    const GameSnapshot s = GameState::Get().Read();
    return ClientDownedScreen(s) || HostDownedScreen(s) || ReviveBanner(s) || SpecialSectionBanner(s) || StoryBorrowBanner(s) || GrabbedBanner(s) || !s.storePurchase.empty() || !s.introLine.empty() || s.introCover || !s.hubPrompt.empty() || !s.hubSceneLine.empty() || !s.hubWaitLine.empty() || !s.rejoinLine.empty() || !s.sceneLoadLine.empty() || !s.hostGalaxy.empty() || !s.downedPlayers.empty() || !s.squadLost.empty() || !s.voteLines.empty() || WantsTags(s) || WantsRows(s) || WantsSelfBar(s) ||
           !s.noticeText.empty() ||                    // v0.18.34 (WORKLIST_2026-10-31b); v0.21.32: every game
           !s.screenCoverTitle.empty() ||              // v0.21.124 (ME1 H5)
           !s.pings.empty() || ChatLinesVisible(s) || m_chatOpen.load() || WantsNetLine(s) ||
           (GameState::Get().Settings().menuHint.load() && s.role == static_cast<int>(NetRole::None) && KeyNamesDetail::SameNoCase(s.mapName, "EntryMenu"));
}

static void CenteredText(ImDrawList* dl, const char* text, float px, float yFrac, ImU32 col) {
    const ImVec2 size = ImGui::GetIO().DisplaySize;
    ImFont* font = ImGui::GetFont();
    const ImVec2 ts = font->CalcTextSizeA(px, FLT_MAX, 0.0f, text);
    const ImVec2 at((size.x - ts.x) * 0.5f, (size.y - ts.y) * yFrac);
    dl->AddText(font, px, ImVec2(at.x + 2, at.y + 2), IM_COL32(0, 0, 0, 220), text);
    dl->AddText(font, px, at, col, text);
}

// v0.5.0 (stage 3 run 10: "this should not gray the screen, but rather give a similar HUD indicator
// to when a companion dies"): a compact alert near the top of the screen, a red medical cross and
// two lines, pulsing like the game's squad-down icon. Only the client's own downed state still dims.
// v0.18.16: drawn by GamePopup (the game's frame; the cross and the pulse stay).
static void HudAlert(ImDrawList* dl, const char* title, const char* line, ImU32 accent) {
    const ImVec2 size = ImGui::GetIO().DisplaySize;
    GamePopup::Spec p;
    p.id = "alert";
    p.title = title;
    p.lines = { line };
    p.kind = (accent & 0x0000FF00u) > 0x00009000u ? GamePopup::Kind::Prompt : GamePopup::Kind::Alert;   // amber when medi-gel is left
    p.cross = true;
    p.pulse = 5.0f;
    p.y = size.y * 0.09f;
    GamePopup::Draw(dl, p);
}


// v0.11.0 (two-PC: "dialogue voting and the galaxy-map pop-ups should be larger, in styled boxes"): a box
// in the overlay's ME3 style, text sized to the screen. x < 0 centres it. Lines with highlight[i] draw selected.
// v0.18.16 (the user, 25 Oct: "improve the look and feel ... especially the pop-up messages"): every box is a GamePopup.
void LobbyUI::SetPanelWidthCap(float px) { GamePopup::SetWidthCap(px); }

// v0.18.2 (P7): scale > 1 enlarges the text; bottom = true makes y the box's lower edge.
static void StyledPanel(ImDrawList* dl, float x, float y, const std::string& title, const std::vector<std::string>& lines,
                        int highlight = -1, float scale = 1.0f, bool bottom = false, const char* id = "panel") {
    GamePopup::Spec p;
    p.id = id;
    p.title = title;
    p.lines = lines;
    p.highlight = highlight;
    p.scale = scale;
    p.x = x;
    p.y = y;
    p.bottom = bottom;
    GamePopup::Draw(dl, p);
}

void LobbyUI::RenderDownedScreen(const GameSnapshot& s) {
    // H3.2 (WORKLIST_2026-10-22b): the banners sat under the overlay window (its panel cut the lend banner's left edge):
    // they go on the foreground list now; only the intro's full-screen cover stays behind the windows.
    ImDrawList* dl = ImGui::GetForegroundDrawList();
    ImDrawList* bg = ImGui::GetBackgroundDrawList();
    const ImVec2 size = ImGui::GetIO().DisplaySize;
    const float big = std::max(28.0f, size.y * 0.045f);
    if (!s.voteLines.empty()) {    // v0.10.0 (stage 6): dialogue voting panel, left side; v0.11.0: styled box
        const bool host = static_cast<NetRole>(s.role) == NetRole::Host;
        GamePopup::Spec p;
        p.id = host ? "votes-host" : "votes";
        p.title = host ? "VOTES" : "VOTE FOR A REPLY  (the host decides ties)";
        if (s.voteSecondsLeft >= 0.0f) {
            p.title += "   " + std::to_string(static_cast<int>(std::ceil(s.voteSecondsLeft))) + " s";
            const float total = std::max(static_cast<float>(GameState::Get().Settings().voteSeconds.load()), s.voteSecondsLeft);
            if (total > 0.0f) p.progress = s.voteSecondsLeft / total;   // v0.18.16: the time left as a bar too
        }
        p.lines = s.voteLines;
        // v0.18.2 (P7, user request 2026-10-19): a client's box sits lower centre, where the game's reply wheel would be
        // (the wheel is hidden while the host picks), larger. The host keeps the small tally on the left (its wheel is there).
        if (host) { p.x = size.x * 0.02f; p.y = size.y * 0.32f; }
        else { p.kind = GamePopup::Kind::Prompt; p.highlight = s.myVote; p.scale = 1.35f; p.y = size.y * 0.93f; p.bottom = true; }
        GamePopup::Draw(dl, p);
    }
    if (!s.hostGalaxy.empty() && s.screenCoverTitle.empty())     // v0.8.0 item 29; v0.11.0: styled box (v0.21.126: not under a screen cover)
        StyledPanel(dl, -1.0f, size.y * 0.18f, s.galaxyTitle.empty() ? "HOST ON THE GALAXY MAP" : s.galaxyTitle.c_str(), { s.hostGalaxy }, -1, 1.0f, false, "galaxy");   // v0.19.152: the pilot
    if (ClientDownedScreen(s)) {
        dl->AddRectFilled(ImVec2(0, 0), size, IM_COL32(0, 0, 0, 150));
        if (s.selfUpSeconds >= 0.0f) {
            char up[64];
            snprintf(up, sizeof(up), "You get up by yourself in %d s", static_cast<int>(std::ceil(s.selfUpSeconds)));
            CenteredText(dl, up, big, 0.45f, IM_COL32(255, 190, 70, 255));
        } else
        CenteredText(dl, "Waiting to be revived...", big, 0.45f, IM_COL32(255, 90, 90, 255));
    } else if (HostDownedScreen(s)) {
        char line[160];
        // v0.8.1: medi-gel only (user decision); the distance no longer matters.
        if (s.squadMedigel == 0)   // me1-qa 002389: the clients' banner says the same
            snprintf(line, sizeof(line), "No medi-gel left");
        else if (s.reviverDistance >= 0.0f)
            snprintf(line, sizeof(line), "Waiting for a co-op player's medi-gel");
        else
            snprintf(line, sizeof(line), "Every co-op player is down");
        char title[64];
        if (s.bleedOutSeconds >= 0.0f) snprintf(title, sizeof(title), "SHEPARD DOWN  %d s", static_cast<int>(std::ceil(s.bleedOutSeconds)));
        else snprintf(title, sizeof(title), "SHEPARD DOWN");
        HudAlert(dl, title, line, IM_COL32(255, 70, 70, 255));
    } else if (ReviveBanner(s)) {
        // v0.8.1 (user decision 2026-10-15): medi-gel (Unity) only.
        char line[160];
#if ME_GAME == 3
        if (s.squadMedigel == 0) snprintf(line, sizeof(line), "No medi-gel left");
        else if (s.squadMedigel > 0) snprintf(line, sizeof(line), "Use Unity from your power wheel (squad medi-gel: %d)", s.squadMedigel);
        else snprintf(line, sizeof(line), "Use Unity from your power wheel");
#else
        // v0.19.1 (R5, user decision 2026-10-20): hold Use next to him, or the overlay's Revive button; 1 medi-gel
        if (s.squadMedigel == 0) snprintf(line, sizeof(line), "No medi-gel left");
        else if (s.reviveHoldProgress >= 0.0f) snprintf(line, sizeof(line), "Reviving... %d%%", static_cast<int>(s.reviveHoldProgress * 100.0f));
        else snprintf(line, sizeof(line), "Hold Use next to him, or Revive in the overlay (1 of %d medi-gel)", std::max(s.squadMedigel, 0));
#endif
        char title[64];
        if (s.bleedOutSeconds >= 0.0f) snprintf(title, sizeof(title), "SHEPARD IS DOWN  %d s", static_cast<int>(std::ceil(s.bleedOutSeconds)));
        else snprintf(title, sizeof(title), "SHEPARD IS DOWN");
        HudAlert(dl, title, line, s.squadMedigel == 0 ? IM_COL32(255, 90, 90, 255) : IM_COL32(255, 190, 70, 255));
    } else if (!s.squadLost.empty()) {                      // v0.9.0 (5.2): our squadmate left the squad
        const std::string line = s.squadLost + ". Pick another squadmate in the overlay; you watch the host meanwhile.";
        StyledPanel(dl, -1.0f, size.y * 0.09f, "YOUR SQUADMATE LEFT", { line }, -1, 1.0f, false, "squadlost");
    } else if (!s.downedPlayers.empty() && !s.myDowned) {   // v0.9.0 (5.1): another player is down
        const std::string t = s.downedPlayers + " DOWN";
        char line[160];
        if (s.squadMedigel == 0) snprintf(line, sizeof(line), "No medi-gel left");
        else if (s.squadMedigel > 0) snprintf(line, sizeof(line), "Use Unity from your power wheel (squad medi-gel: %d)", s.squadMedigel);
        else snprintf(line, sizeof(line), "Use Unity from your power wheel");
        HudAlert(dl, t.c_str(), line, s.squadMedigel == 0 ? IM_COL32(255, 90, 90, 255) : IM_COL32(255, 190, 70, 255));
    } else if (GrabbedBanner(s)) {
        const std::string t = "GRABBED BY " + s.grabbedBy;
        HudAlert(dl, t.c_str(), "The host's game plays it out; you get control back when it lets go", IM_COL32(255, 120, 60, 255));
    } else if (SpecialSectionBanner(s) || StoryBorrowBanner(s)) {
        // v0.7.1 (Cowork): two short lines below the game's power bar. v0.13.0 (stage 9 §1): the same while the host's
        // story borrows our squadmate. v0.14.0 (Cowork L1a: white text over a bright ceiling was hard to read): styled box.
        const bool story = !SpecialSectionBanner(s);
        GamePopup::Spec p;
        p.id = story ? "story" : "special";
#if ME_GAME == 3
        // v0.18.7 (the user, 2026-10-22): no take-back in ME3; control comes back by itself. v0.18.15 (the user, 25 Oct): no
        // countdown, these words only
        p.title = story ? "Your squadmate is needed by the story." : "The host is in a special section (" + s.hostSpecialSection + ")";
        p.lines = { story ? "You get control back when the scene ends." : "You're watching. Your squadmate comes back when it ends." };
#else
        p.title = story ? s.storyBorrow : !s.hostSpecialTitle.empty() ? s.hostSpecialTitle : "The host is in a special section (" + s.hostSpecialSection + ")";
        // v0.19.8 (WORKLIST_2026-10-26c E3.1): no take-back in the ports either
        p.lines = { story ? "You're watching. You get control back when the scene ends."
                          : !s.hostSpecialLine.empty() ? s.hostSpecialLine   // ME1 v0.20.113 (D2): the Mako gunner seat
                          : "You're watching. Your squadmate comes back when it ends." };
#endif
        p.upperTitle = false;                       // a sentence, in the user's words
        p.y = size.y * 0.13f;
        GamePopup::Draw(dl, p);
    }
    if (!s.storePurchase.empty())   // v0.14.0 (stage 9 F1): client purchases through the host
        StyledPanel(dl, -1.0f, size.y * 0.80f, "STORE (CO-OP)", { s.storePurchase }, -1, 1.0f, false, "store");
    if (s.introCover)               // v0.18.2 (P8): a client's squad screen is covered while the host picks
        bg->AddRectFilled(ImVec2(0, 0), size, IM_COL32(2, 4, 8, 235));
#if ME_GAME != 3
    // v0.19.113 (ME2): the squad menu opened at the launch isn't drawn under the intro panel (it is on the foreground list)
    if (!s.introLine.empty() && !GameState::Get().squadMenuOpen.load())
#else
    if (!s.introLine.empty())       // v0.14.0 (stage 9 F3): the mission intro's soft hold (v0.18.2: a hard hold)
#endif
        StyledPanel(dl, -1.0f, size.y * (s.introCover ? 0.40f : 0.06f), "MISSION INTRO (CO-OP)", { s.introLine }, -1, 1.0f, false, "intro");
    if (!s.screenCoverTitle.empty()) {   // v0.21.124 (ME1 H5, DECISIONS b40fbc57): the automatic landing covers the screen
        bg->AddRectFilled(ImVec2(0, 0), size, IM_COL32(2, 4, 8, 215));
        GamePopup::Spec p;
        p.id = "screencover";
        p.title = s.screenCoverTitle;
        if (!s.screenCoverText.empty()) p.lines = { s.screenCoverText };
        p.progress = -2.0f;                // a wait: a moving segment until it ends
        p.scale = 1.6f;
        p.y = size.y * 0.36f;
        GamePopup::Draw(dl, p);
    }
    if (!s.hubPrompt.empty()) {     // v0.18.2 (P6): host: a co-op player's hub use waits for an answer
        GamePopup::Spec p;          // v0.18.16: the keys as chips, the 30 s as a bar
        p.id = "hubprompt";
        p.title = "Extranet Co-op";   // the mod's name (the user, 12 Nov); the line says "Player N wants to ..."
        p.kind = GamePopup::Kind::Prompt;
        p.lines = { s.hubPromptWhat.empty() ? s.hubPrompt : s.hubPromptWhat };
        if (!s.hubPromptWhat.empty()) p.keys = { { s.hubPromptAccept, "Accept" }, { s.hubPromptDecline, "Decline" } };
        p.progress = s.hubPromptFrac;
        p.scale = 1.15f;
        p.y = size.y * 0.22f;
        GamePopup::Draw(dl, p);
    }
    if (!s.hubSceneLine.empty())    // v0.18.2 (P6): client: the host's hub conversation we don't watch
        StyledPanel(dl, -1.0f, size.y * 0.06f, "HOST", { s.hubSceneLine }, -1, 1.0f, false, "hubscene");
    if (!s.rejoinLine.empty()) {    // D34 (the user, 27 and 30 Dec): shut out of the host's fight: a key joins the host
        GamePopup::Spec p;
        p.id = "rejoin";
        p.title = "Extranet Co-op";
        p.kind = GamePopup::Kind::Prompt;
        p.lines = { s.rejoinLine };
        p.keys = { { s.rejoinKey, "Join the host" } };
        p.y = size.y * 0.22f;
        GamePopup::Draw(dl, p);
    }
    if (!s.sceneLoadLine.empty()) { // v0.18.15 (L6.2): a card rather than a black screen while the host's scene loads here
        GamePopup::Spec p;
        p.id = "sceneload";
        p.title = "HOST'S SCENE";
        p.lines = { s.sceneLoadLine };
        p.progress = -2.0f;         // v0.18.16: waiting
        p.scale = 1.2f;
        p.y = size.y * 0.42f;
        GamePopup::Draw(dl, p);
    }
    if (!s.noticeText.empty() && s.screenCoverTitle.empty()) {    // v0.21.126 (me1-qa 001778): not over a screen cover. v0.18.34 (WORKLIST_2026-10-31b, the user: the mod's messages are pop-ups, not chat lines); v0.21.32: ME1/ME2 too
        GamePopup::Spec p;
        p.id = "notice";
        p.title = s.noticeTitle.empty() ? "Extranet Co-op" : s.noticeTitle;
        p.kind = s.noticeFrac <= -2.0f ? GamePopup::Kind::Prompt : GamePopup::Kind::Info;
        p.lines = { s.noticeText };
        p.progress = s.noticeFrac;
        p.scale = 1.05f;
        p.y = size.y * 0.31f;
#if ME_GAME != 3
        if (s.noticeFrac <= -2.0f && KeyNamesDetail::SameNoCase(s.mapName, "EntryMenu")) p.y = size.y * 0.72f;   // v0.21.307 (ME2, E213-1), v0.21.408 (ME1): below the menu's entries
#endif
        GamePopup::Draw(dl, p);
    }
    if (!s.hubWaitLine.empty()) {   // v0.18.15 (the user, 25 Oct): client: our request to the host, open or just answered
        GamePopup::Spec p;
        p.id = "hubwait";
        p.title = "REQUEST TO THE HOST";
        p.kind = s.hubWaiting ? GamePopup::Kind::Prompt : GamePopup::Kind::Info;
        p.lines = { s.hubWaitLine };
        p.progress = s.hubWaiting ? -2.0f : -1.0f;  // v0.18.16: a moving bar while it waits
        p.scale = 1.1f;
        p.y = size.y * 0.22f;
        GamePopup::Draw(dl, p);
    }
}

} // namespace ME3Coop
