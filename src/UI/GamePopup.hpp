#pragma once
// GamePopup (v0.18.16, WORKLIST_2026-10-25 "After the bug fixes" 1, the user: "improve the look and feel of everything the
// mod draws, especially the pop-up messages and the elements players interact with"): one renderer for every box the mod
// puts on the game's screen (the story-lend banner, requests to the host and the host's prompt, the vote box, special
// sections, downed alerts, store and intro lines, scene cards). Its frame follows the game's Mission Computer and squad
// screens (GameStyle's palette): a dark gradient panel, a header band with the title in the heading face, hairline rims
// with corner brackets, an accent strip by kind, the selected line as the game's lists draw it (dark red, gold text), key
// chips ("[F7] Accept") and a thin time bar. A box fades and slides in when it first shows. Render thread only (ImGui).

#include <string>
#include <utility>
#include <vector>

#include <imgui.h>

namespace ME3Coop {
namespace GamePopup {

enum class Kind { Info, Prompt, Alert };

struct Spec {
    const char* id = "";                     // fade-in state key (one per kind of box)
    std::string title;
    bool upperTitle = true;                  // the game's headings are capitals; a sentence title keeps its case
    std::vector<std::string> lines;
    int highlight = -1;                      // a line drawn as the selected row
    Kind kind = Kind::Info;
    std::vector<std::pair<std::string, std::string>> keys;   // chips under the lines: {key, action}
    float progress = -1.0f;                  // 0..1: a time bar (what is left); -2: waiting (a moving segment); else none
    float scale = 1.0f;
    float x = -1.0f;                         // < 0: centred
    float y = 0.0f;
    bool bottom = false;                     // y is the box's lower edge
    bool cross = false;                      // a medical cross at the left (downed alerts)
    float pulse = 0.0f;                      // > 0: the rim and accent pulse (alerts)
};

ImVec4 Draw(ImDrawList* dl, const Spec& s);   // returns the box (x0, y0, x1, y1)
void SetWidthCap(float px);                   // a narrow window on one PC (probe panelwidth); 0 = the display width
void WindowBrackets();                        // the current ImGui window gets the boxes' corner brackets (the game's frame)

} // namespace GamePopup
} // namespace ME3Coop
