#include "GamePopup.hpp"

#include <algorithm>
#include <atomic>
#include <cctype>
#include <cfloat>
#include <cmath>
#include <unordered_map>

#include "GameStyle.hpp"

namespace ME3Coop {
namespace GamePopup {

namespace {
std::atomic<float> g_widthCap{0.0f};
struct Seen { double firstAt = 0, lastAt = 0; };
std::unordered_map<std::string, Seen> g_seen;   // render thread only
constexpr double kFadeIn = 0.18;                // seconds
constexpr double kForgetAfter = 0.5;            // a box gone this long fades in again next time

std::string Upper(std::string s) {
    for (char& c : s) c = static_cast<char>(std::toupper(static_cast<unsigned char>(c)));
    return s;
}

unsigned AccentOf(Kind k) {
    switch (k) {
    case Kind::Prompt: return GameStyle::kSelText;     // the game's gold for what wants an answer
    case Kind::Alert:  return 0xff4646;                // downed, game over
    default:           return GameStyle::kButtonRim;   // the game's cyan
    }
}

ImU32 A(unsigned rgb, float alpha, float k = 1.0f) { return GameStyle::Col(rgb, static_cast<int>(std::max(0.0f, std::min(1.0f, alpha * k)) * 255.0f)); }

void Brackets(ImDrawList* dl, ImVec2 p0, ImVec2 p1, float len, float thick, ImU32 col) {
    dl->AddLine(ImVec2(p0.x, p0.y), ImVec2(p0.x + len, p0.y), col, thick);
    dl->AddLine(ImVec2(p0.x, p0.y), ImVec2(p0.x, p0.y + len), col, thick);
    dl->AddLine(ImVec2(p1.x, p0.y), ImVec2(p1.x - len, p0.y), col, thick);
    dl->AddLine(ImVec2(p1.x, p0.y), ImVec2(p1.x, p0.y + len), col, thick);
    dl->AddLine(ImVec2(p0.x, p1.y), ImVec2(p0.x + len, p1.y), col, thick);
    dl->AddLine(ImVec2(p0.x, p1.y), ImVec2(p0.x, p1.y - len), col, thick);
    dl->AddLine(ImVec2(p1.x, p1.y), ImVec2(p1.x - len, p1.y), col, thick);
    dl->AddLine(ImVec2(p1.x, p1.y), ImVec2(p1.x, p1.y - len), col, thick);
}
} // namespace

void SetWidthCap(float px) { g_widthCap.store(px > 0.0f ? px : 0.0f); }

void WindowBrackets() {
    const ImVec2 p0 = ImGui::GetWindowPos(), sz = ImGui::GetWindowSize();
    const ImVec2 p1(p0.x + sz.x - 1.0f, p0.y + sz.y - 1.0f);
    ImDrawList* dl = ImGui::GetWindowDrawList();
    dl->PushClipRectFullScreen();
    Brackets(dl, p0, p1, 14.0f, 2.0f, GameStyle::Col(GameStyle::kButtonRim, 230));
    dl->PopClipRect();
}

ImVec4 Draw(ImDrawList* dl, const Spec& s) {
    const ImVec2 size = ImGui::GetIO().DisplaySize;
    ImFont* font = ImGui::GetFont();
    ImFont* head = GameStyle::HeadingFont() ? GameStyle::HeadingFont() : font;
    const double now = ImGui::GetTime();

    // fade and slide in when the box first shows (or shows again after a gap)
    Seen& seen = g_seen[s.id ? s.id : ""];
    if (seen.lastAt <= 0 || now - seen.lastAt > kForgetAfter) seen.firstAt = now;
    seen.lastAt = now;
    const float t = static_cast<float>(std::min(1.0, (now - seen.firstAt) / kFadeIn));
    const float alpha = t * t * (3.0f - 2.0f * t);
    const float slide = (1.0f - alpha) * 8.0f;

    const float tpx = std::max(18.0f, size.y * 0.023f) * s.scale, lpx = std::max(17.0f, size.y * 0.021f) * s.scale;
    const float kpx = lpx * 0.85f, pad = std::max(10.0f, size.y * 0.011f) * s.scale;
    const float icon = s.cross ? tpx + lpx : 0.0f;
    const float iconW = s.cross ? icon + pad : 0.0f;
    const std::string title = s.upperTitle ? Upper(s.title) : s.title;

    // width: the widest of title, lines and the key row, within 90 % of the screen (or the probe's cap)
    float w = title.empty() ? 0.0f : head->CalcTextSizeA(tpx, FLT_MAX, 0.0f, title.c_str()).x;
    for (const std::string& l : s.lines) w = std::max(w, font->CalcTextSizeA(lpx, FLT_MAX, 0.0f, l.c_str()).x + (s.highlight >= 0 ? pad : 0.0f));
    float keysW = 0.0f;
    for (const auto& k : s.keys)
        keysW += font->CalcTextSizeA(kpx, FLT_MAX, 0.0f, k.first.c_str()).x + kpx * 0.9f +
                 font->CalcTextSizeA(kpx, FLT_MAX, 0.0f, k.second.c_str()).x + pad * 1.6f;
    w = std::max(w, keysW);
    const float cap = g_widthCap.load();
    const float maxW = (cap > 0.0f ? std::min(cap, size.x) : size.x) * 0.9f;
    w = std::min(w + pad * 2.0f + iconW + 6.0f, maxW);
    const float wrapW = w - pad * 2.0f - iconW;

    // height: header band, wrapped lines, keys, time bar
    const float headH = title.empty() ? 0.0f : tpx + pad * 1.1f;
    std::vector<float> lineH(s.lines.size());
    float linesH = 0.0f;
    for (size_t i = 0; i < s.lines.size(); ++i) {
        const float rows = std::max(1.0f, std::round(font->CalcTextSizeA(lpx, FLT_MAX, wrapW, s.lines[i].c_str()).y / lpx));
        lineH[i] = lpx * (rows - 1.0f) + lpx * 1.35f;
        linesH += lineH[i];
    }
    const float keysH = s.keys.empty() ? 0.0f : kpx * 1.9f;
    const float barH = s.progress > -1.5f && s.progress < 0.0f ? 0.0f : 3.0f;
    float h = headH + pad + linesH + keysH + pad * 0.6f + barH;
    if (s.cross) h = std::max(h, headH + icon + pad * 2.0f);

    float x = s.x < 0.0f ? (size.x - w) * 0.5f : s.x;
    float y = (s.bottom ? s.y - h : s.y) + slide;
    const ImVec2 p0(x, y), p1(x + w, y + h);
    const unsigned accent = AccentOf(s.kind);
    const float pulse = s.pulse > 0.0f ? 0.6f + 0.4f * std::sin(static_cast<float>(now) * s.pulse) : 1.0f;

    // panel: the pause screen's gradient, a darker header band, rims and corner brackets
    dl->AddRectFilledMultiColor(p0, p1, A(GameStyle::kBgEdge, alpha, 0.94f), A(GameStyle::kBgEdge, alpha, 0.94f),
                                A(GameStyle::kBgMid, alpha, 0.94f), A(GameStyle::kBgMid, alpha, 0.94f));
    if (headH > 0.0f) {
        dl->AddRectFilled(p0, ImVec2(p1.x, y + headH), A(GameStyle::kButton, alpha, 0.95f));
        dl->AddLine(ImVec2(x, y + headH), ImVec2(p1.x, y + headH), A(accent, alpha, 0.85f * pulse), 1.5f);
    }
    dl->AddRect(p0, p1, A(GameStyle::kRimDim, alpha, 0.9f));
    Brackets(dl, p0, p1, std::max(8.0f, pad * 1.2f), 2.0f, A(accent, alpha, pulse));
    dl->AddRectFilled(ImVec2(x, y + headH), ImVec2(x + 3.0f, p1.y), A(accent, alpha, 0.9f * pulse));   // the accent strip

    if (headH > 0.0f)
        dl->AddText(head, tpx, ImVec2(x + pad + iconW, y + (headH - tpx) * 0.5f), A(GameStyle::kTitle, alpha), title.c_str());

    if (s.cross) {   // the game's squad-down sign: a red cross, pulsing with the rim
        const ImVec2 c(x + pad + icon * 0.5f, y + headH + pad + icon * 0.5f);
        const float arm = icon * 0.40f, thick = icon * 0.14f;
        dl->AddRectFilled(ImVec2(c.x - thick, c.y - arm), ImVec2(c.x + thick, c.y + arm), A(accent, alpha, pulse));
        dl->AddRectFilled(ImVec2(c.x - arm, c.y - thick), ImVec2(c.x + arm, c.y + thick), A(accent, alpha, pulse));
    }

    // lines; the selected one as the game's lists draw it
    float ly = y + headH + pad * 0.7f;
    const float lx = x + pad + iconW;
    for (size_t i = 0; i < s.lines.size(); ++i) {
        const bool hi = static_cast<int>(i) == s.highlight;
        if (hi) {
            dl->AddRectFilled(ImVec2(lx - pad * 0.5f, ly - lpx * 0.12f), ImVec2(p1.x - pad * 0.5f, ly + lineH[i] - lpx * 0.22f), A(GameStyle::kSelFillList, alpha, 0.95f));
            dl->AddRect(ImVec2(lx - pad * 0.5f, ly - lpx * 0.12f), ImVec2(p1.x - pad * 0.5f, ly + lineH[i] - lpx * 0.22f), A(GameStyle::kSelRim, alpha));
        }
        dl->AddText(font, lpx, ImVec2(lx + (hi ? pad * 0.3f : 0.0f), ly), A(hi ? GameStyle::kSelText : GameStyle::kText, alpha), s.lines[i].c_str(), nullptr, wrapW);
        ly += lineH[i];
    }

    // key chips: [F7] Accept   [F8] Decline
    if (!s.keys.empty()) {
        float kx = lx;
        const float ky = ly + kpx * 0.35f;
        for (const auto& k : s.keys) {
            const float kw = font->CalcTextSizeA(kpx, FLT_MAX, 0.0f, k.first.c_str()).x;
            const ImVec2 c0(kx, ky - kpx * 0.18f), c1(kx + kw + kpx * 0.7f, ky + kpx * 1.12f);
            dl->AddRectFilled(c0, c1, A(GameStyle::kButton, alpha));
            dl->AddRect(c0, c1, A(GameStyle::kButtonRim, alpha));
            dl->AddText(font, kpx, ImVec2(kx + kpx * 0.35f, ky), A(GameStyle::kTextSmall, alpha), k.first.c_str());
            kx = c1.x + kpx * 0.45f;
            dl->AddText(font, kpx, ImVec2(kx, ky), A(GameStyle::kText, alpha), k.second.c_str());
            kx += font->CalcTextSizeA(kpx, FLT_MAX, 0.0f, k.second.c_str()).x + pad * 1.6f;
        }
    }

    // the time bar along the bottom: what is left, or a moving segment while waiting
    if (barH > 0.0f) {
        const ImVec2 b0(x + 3.0f, p1.y - barH), b1(p1.x, p1.y);
        dl->AddRectFilled(b0, b1, A(GameStyle::kBarBg, alpha));
        if (s.progress >= 0.0f) {
            dl->AddRectFilled(b0, ImVec2(b0.x + (b1.x - b0.x) * std::min(1.0f, s.progress), b1.y), A(accent, alpha));
        } else {
            const float seg = (b1.x - b0.x) * 0.22f;
            const float ph = static_cast<float>(std::fmod(now * 0.6, 1.0));
            const float sx = b0.x + (b1.x - b0.x + seg) * ph - seg;
            dl->AddRectFilled(ImVec2(std::max(b0.x, sx), b0.y), ImVec2(std::min(b1.x, sx + seg), b1.y), A(accent, alpha));
        }
    }
    return ImVec4(p0.x, p0.y, p1.x, p1.y);
}

} // namespace GamePopup
} // namespace ME3Coop
