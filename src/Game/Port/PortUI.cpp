// v0.19.0: the overlay's Squad, Combat and Diagnostics sections for ME1 and ME2 (the rest of the overlay is shared,
// src/UI/LobbyUI.cpp). Replaces the v0.16.0 skeletons' src/Game/LE1|LE2/LobbyUIGame.cpp.
#include "UI/LobbyUI.hpp"

#include <imgui.h>
#include <imgui_internal.h>   // v0.19.70: BringWindowToDisplayFront (as ME3's LobbyUIGame)

#include <algorithm>
#include <atomic>
#include <cctype>
#include <cfloat>
#include <cstdio>
#include <cstdlib>
#include <functional>
#include <string>

#include "Core/GameInfo.hpp"
#include "Core/Log.hpp"
#include "Network/NetManager.hpp"
#include "EngineBridge.hpp"
#include "GameState.hpp"
#include "PortBorrow.hpp"
#include "PortCombat.hpp"
#include "PortGame.hpp"
#include "PortIntro.hpp"
#include "PortProbe.hpp"
#include "PortRanks.hpp"
#include "PortRevive.hpp"
#include "PortSave.hpp"
#include "PortSolo.hpp"
#include "PortSquad.hpp"
#include "UI/GamePopup.hpp"
#include "UI/GameStyle.hpp"
#include "UI/PictureCache.hpp"

namespace ME3Coop {

namespace {
const ImVec4 kGreen(0.30f, 0.95f, 0.45f, 1.0f);
const ImVec4 kAmber(1.00f, 0.75f, 0.25f, 1.0f);
void Queue(std::function<void()> f) { EngineBridge::Get().QueueGameThreadTask(std::move(f)); }
const char* NameOf(SquadmateID id) {
    const PortGame::SquadInfo* i = PortGame::Info(static_cast<uint8_t>(id));
    return i ? i->name : nullptr;
}
}

// v0.19.14 (overnight Track 3 item 10): the co-op squad menu. v0.19.70 (user decision 5 Nov ~10:20: "each game also has its own
// version of the squad menu but with each games variations"): a window of its own as ME3's SquadMenu (v0.18.5), opened with the
// squad menu key (K) on a client, with tabs. v0.21.13 (DECISIONS 3463a476, B3: "close to ME3's squad menu in look and feel, keeping
// each game's own features"): the layout of ME3's menu (src/Game/LE3/LobbyUIGame.cpp): Gear as one column per weapon group with
// the selected weapon under its list, Abilities as a power list beside a detail pane with the game's text and the rank track
// (bought / next / empty cells in GameStyle's colours, hover text), Outfits as a picture tile and text per outfit; ME1's Mods tab
// in the same frame. Every change is still a request the host decides (PortRanks). A game's text comes through RankRow's
// name/desc/cells (ME2 from SFXPower; empty: ranks only, with a plain rank-up button).
namespace {
const ImVec4 kBlue = GameStyle::Hex(GameStyle::kList);
const ImVec4 kGrey(0.45f, 0.45f, 0.45f, 1.0f);
std::string Initials(const std::string& name) {
    std::string out;
    bool start = true;
    for (char c : name) {
        if (c == ' ' || c == '-' || c == '_') { start = true; continue; }
        if (start && out.size() < 2) out += static_cast<char>(toupper(static_cast<unsigned char>(c)));
        start = false;
    }
    return out.empty() ? "?" : out;
}
// a coloured tile with initials where the game's picture would go (ME3's Tile: combat red, biotic blue, tech amber, gear grey)
void Tile(const std::string& name, int kind, float size) {
    ImDrawList* dl = ImGui::GetWindowDrawList();
    const ImVec2 p = ImGui::GetCursorScreenPos();
    static const ImU32 kCols[] = { IM_COL32(150, 60, 50, 255), IM_COL32(50, 90, 170, 255), IM_COL32(170, 120, 40, 255), IM_COL32(70, 80, 90, 255) };
    dl->AddRectFilled(p, ImVec2(p.x + size, p.y + size), kCols[kind >= 0 && kind < 4 ? kind : 3]);
    dl->AddRect(p, ImVec2(p.x + size, p.y + size), GameStyle::Col(GameStyle::kButtonRim, 160));
    const std::string t = Initials(name);
    const float px = size * 0.42f;
    const ImVec2 ts = ImGui::GetFont()->CalcTextSizeA(px, FLT_MAX, 0.0f, t.c_str());
    dl->AddText(ImGui::GetFont(), px, ImVec2(p.x + (size - ts.x) * 0.5f, p.y + (size - ts.y) * 0.5f), IM_COL32(240, 245, 250, 255), t.c_str());
    ImGui::Dummy(ImVec2(size, size));
}
// a power's icon from the picture cache on a dark square with the rim (v0.19.117); false = none (the caller draws a tile)
bool PowerIcon(const std::string& picture, float size) {
    int pw = 0, ph = 0;
    const unsigned long long tex = picture.empty() ? 0 : PictureCache::Find(picture, pw, ph, true);
    if (!tex) return false;
    ImDrawList* dl = ImGui::GetWindowDrawList();
    const ImVec2 p = ImGui::GetCursorScreenPos();
    dl->AddRectFilled(p, ImVec2(p.x + size, p.y + size), GameStyle::Col(GameStyle::kRankEmpty));
    dl->AddRect(p, ImVec2(p.x + size, p.y + size), GameStyle::Col(GameStyle::kButtonRim, 160));
    const float pad = size * 0.08f;
    dl->AddImage(static_cast<ImTextureID>(tex), ImVec2(p.x + pad, p.y + pad), ImVec2(p.x + size - pad, p.y + size - pad));
    ImGui::Dummy(ImVec2(size, size));
    return true;
}
int KindOf(const std::string& label) {   // tile colour by name, as ME3's menu before its icons
    std::string l;
    for (char c : label) l += static_cast<char>(tolower(static_cast<unsigned char>(c)));
    for (const char* b : { "warp", "throw", "pull", "singularity", "barrier", "shockwave", "stasis", "slam", "reave", "dominate", "lift", "charge", "nova" })
        if (l.find(b) != std::string::npos) return 1;
    for (const char* t : { "overload", "incinerat", "cryo", "drone", "hack", "sabotage", "shield", "tech", "neural", "damping", "decryption", "ai_" })
        if (l.find(t) != std::string::npos) return 2;
    return 0;
}
// a button that can't be used, in the game's disabled grey (ME3 v0.18.11 F5.2)
bool MenuButton(const char* label, bool off, ImVec2 size = ImVec2(0, 0)) {
    if (off) {
        ImGui::PushStyleColor(ImGuiCol_Button, GameStyle::Hex(GameStyle::kDisabledFill));
        ImGui::PushStyleColor(ImGuiCol_Text, GameStyle::Hex(GameStyle::kDisabledText));
    }
    ImGui::BeginDisabled(off);
    const bool pressed = ImGui::Button(label, size);
    ImGui::EndDisabled();
    if (off) ImGui::PopStyleColor(2);
    return pressed;
}
void BigText(const ImVec4& col, const std::string& text) {
    ImGui::SetWindowFontScale(1.3f);
    ImGui::TextColored(col, "%s", text.c_str());
    ImGui::SetWindowFontScale(1.0f);
}
std::string RowName(const SquadPowerRow& r) { return r.name.empty() ? r.label : r.name; }
}

static void RenderAbilities(const GameSnapshot& s) {
    const bool me1 = GameInfo::kGameId == 1;
    if (s.myTalentPoints < 0) {
        ImGui::TextDisabled(me1 ? "No talents to show (no squadmate's talents read here yet)." : "No ranks to show (no level-up helper in this world yet).");
        return;
    }
    GameState& gs = GameState::Get();
    static int s_power = 0;
    static std::string s_hover;
    const int req = gs.squadMenuPowerRequest.exchange(-1);
    if (req >= 0) s_power = req;
    if (s_power >= static_cast<int>(s.mySquadPowers.size())) s_power = 0;
    // the list (ME3: 30% of the width, a 36 px icon and the name with its rank)
    ImGui::BeginChild("##plist", ImVec2(ImGui::GetContentRegionAvail().x * 0.30f, -40), true);
    for (size_t i = 0; i < s.mySquadPowers.size(); ++i) {
        const SquadPowerRow& r = s.mySquadPowers[i];
        ImGui::PushID(static_cast<int>(i) + 4000);
        if (!PowerIcon(r.picture, 36.0f)) Tile(RowName(r), KindOf(r.label), 36.0f);
        ImGui::SameLine();
        const std::string label = RowName(r) + "   rank " + std::to_string(r.rank) + (r.passive ? "  (passive)" : "") + (r.locked ? "  (locked)" : "") +
                                  (r.nextCost > 0 && s.myTalentPoints >= r.nextCost ? "  +" : "");
        if (ImGui::Selectable(label.c_str(), s_power == static_cast<int>(i), 0, ImVec2(0, 36))) s_power = static_cast<int>(i);
        ImGui::PopID();
    }
    if (s.mySquadPowers.empty()) ImGui::TextDisabled("No powers read yet.");
    ImGui::EndChild();
    ImGui::SameLine();
    // the selected power
    ImGui::BeginChild("##pdetail", ImVec2(0, -40), true);
    s_hover.clear();
    if (!s.mySquadPowers.empty()) {
        const SquadPowerRow& p = s.mySquadPowers[static_cast<size_t>(s_power)];
        const std::string power = p.power;
        if (!PowerIcon(p.picture, 72.0f)) Tile(RowName(p), KindOf(p.label), 72.0f);
        ImGui::SameLine();
        ImGui::BeginGroup();
        BigText(kBlue, RowName(p));
        const bool maxed = p.nextCost < 0 && !p.locked;
        ImGui::Text("Rank %d%s", p.rank, p.locked ? "   (locked: your squadmate's level is too low)" : p.nextCost > 0 ? ("   next rank: " + std::to_string(p.nextCost) + " point" + (p.nextCost == 1 ? "" : "s")).c_str()
                                                       : maxed ? "   (highest rank)" : "");
        ImGui::EndGroup();
        if (!p.desc.empty()) ImGui::TextWrapped("%s", p.desc.c_str());
        ImGui::Spacing();
        if (!p.cells.empty()) {
            // the rank track: one cell per rank, two half-height ones where the game evolves a power (ME2's rank 4)
            int maxRank = 0;
            for (const SquadPowerRow::Cell& c : p.cells) maxRank = std::max(maxRank, c.rank);
            // v0.21.14 (ME1 QA 001482: ten ranks ran past the pane): cells at least 90 px, wrapped into as many rows as they need
            const float gap = ImGui::GetStyle().ItemSpacing.x, avail = ImGui::GetContentRegionAvail().x;
            const int perRow = std::max(1, std::min(std::max(1, maxRank), static_cast<int>((avail + gap) / (90.0f + gap))));
            const float box = std::max(40.0f, (avail - gap * (perRow - 1)) / static_cast<float>(perRow) - 1.0f);
            for (int rk = 1; rk <= maxRank; ++rk) {
                if ((rk - 1) % perRow) ImGui::SameLine();
                ImGui::BeginGroup();
                ImGui::PushID(rk + 700);
                ImGui::TextDisabled("Rank %d", rk);
                int n = 0;
                for (const SquadPowerRow::Cell& c : p.cells) if (c.rank == rk) ++n;
                for (const SquadPowerRow::Cell& c : p.cells) {
                    if (c.rank != rk) continue;
                    const bool bought = rk <= p.rank && (c.evo == 0 || p.evolved == c.evo);
                    const bool next = rk == p.rank + 1 && p.nextCost > 0 && !p.locked;
                    const bool afford = next && s.myTalentPoints >= p.nextCost;
                    ImGui::PushStyleColor(ImGuiCol_Button, bought ? GameStyle::Hex(GameStyle::kRankBought) : next ? GameStyle::Hex(GameStyle::kRankNext, 0.85f)
                                                                                                                 : GameStyle::Hex(GameStyle::kRankEmpty));
                    ImGui::PushStyleColor(ImGuiCol_Text, bought ? GameStyle::Hex(GameStyle::kSelText) : GameStyle::Hex(GameStyle::kText));
                    ImGui::BeginDisabled(!afford);
                    const std::string cl = (c.name.empty() ? (c.evo ? std::string(c.evo == 1 ? "Evolution A" : "Evolution B") : "Rank " + std::to_string(rk)) : c.name) +
                                           "##" + std::to_string(c.evo);
                    if (ImGui::Button(cl.c_str(), ImVec2(box, n > 1 ? 28.0f : 60.0f))) {
                        const int evo = c.evo;
                        Queue([power, evo] { PortRanks::Get().RequestRank(power, evo); });
                    }
                    ImGui::EndDisabled();
                    ImGui::PopStyleColor(2);
                    if (ImGui::IsItemHovered(ImGuiHoveredFlags_AllowWhenDisabled))
                        s_hover = c.desc.empty() ? (c.name.empty() ? "Rank " + std::to_string(c.rank) : c.name)   // v0.21.14: ME1's cells have no text
                                                 : (c.name.empty() ? std::string() : c.name + ": ") + c.desc;
                }
                ImGui::PopID();
                ImGui::EndGroup();
            }
            ImGui::Spacing();
            ImGui::Separator();
            ImGui::TextWrapped("%s", s_hover.empty() ? "Point at a rank to read what it improves; click the highlighted one to buy it (the host decides)." : s_hover.c_str());
        } else if (p.nextCost > 0) {
            // no rank text from this game: the plain buttons (ME2's rank 4 is an evolution, A or B)
            const bool off = s.myTalentPoints < p.nextCost;
            if (!me1 && p.rank + 1 >= 4) {
                char a[48], b[48];
                snprintf(a, sizeof(a), "Rank up: 4 A (%d)", p.nextCost);
                snprintf(b, sizeof(b), "Rank up: 4 B (%d)", p.nextCost);
                if (MenuButton(a, off)) Queue([power] { PortRanks::Get().RequestRank(power, 1); });
                ImGui::SameLine();
                if (MenuButton(b, off)) Queue([power] { PortRanks::Get().RequestRank(power, 2); });
            } else {
                char a[48];
                snprintf(a, sizeof(a), "Rank up: %d (%d)", p.rank + 1, p.nextCost);
                if (MenuButton(a, off)) Queue([power] { PortRanks::Get().RequestRank(power, 0); });
            }
        }
    }
    ImGui::EndChild();
    ImGui::Text(me1 ? "Unspent talent points: %d" : "Unspent points: %d", s.myTalentPoints);
    if (!s.squadUpgradeStatus.empty()) { ImGui::SameLine(); ImGui::TextDisabled("   %s", s.squadUpgradeStatus.c_str()); }
}

static std::string ShortWeaponName(const GameSnapshot& s, const std::string& w) {
    for (const auto& e : s.weaponShown) if (e.first == w) return e.second;   // v0.19.146: the game's own name (ME2)
    const size_t bar = w.find('|');   // v0.20.49: ME1's "<key>|<shown>"
    if (bar != std::string::npos) return w.substr(bar + 1);
    const size_t h = w.find("SFXHeavyWeapon_");   // v0.19.145: ME2's heavy weapons (Gear tab group 5)
    if (h != std::string::npos) return w.substr(h + 15);
    const size_t u = w.find("SFXWeapon_");
    return u == std::string::npos ? w.substr(w.find('.') + 1) : w.substr(u + 10);
}

// v0.21.139 (ME1 J5, DECISIONS b40fbc57: ME3-style weapon mods with pictures): an item's picture from the cache (ME1: its
// inventory icon, the maker's logo in the corner), else the coloured tile with initials
static bool ItemPics(const GameSnapshot& s, const std::string& item, std::string& main, std::string& maker) {
    for (const auto& e : s.itemPictures) {
        if (e.first != item) continue;
        const size_t tab = e.second.find('\t');
        main = e.second.substr(0, tab);
        maker = tab == std::string::npos ? std::string() : e.second.substr(tab + 1);
        return true;
    }
    return false;
}
static void ItemPicture(const GameSnapshot& s, const std::string& item, float size) {
    std::string main, maker;
    ItemPics(s, item, main, maker);
    const ImVec2 p = ImGui::GetCursorScreenPos();
    if (!PowerIcon(main, size)) { Tile(ShortWeaponName(s, item), 3, size); return; }
    int pw = 0, ph = 0;
    const unsigned long long logo = maker.empty() ? 0 : PictureCache::Find(maker, pw, ph, true);
    if (!logo) return;
    const float ls = size * 0.38f;
    ImGui::GetWindowDrawList()->AddImage(static_cast<ImTextureID>(logo), ImVec2(p.x + size - ls - 2.0f, p.y + size - ls - 2.0f), ImVec2(p.x + size - 2.0f, p.y + size - 2.0f));
}

// the items with upgrade slots, in the Mods rows' order ({group, item string})
static std::vector<std::pair<int, std::string>> ModdableItems(const GameSnapshot& s) {
    std::vector<std::pair<int, std::string>> out;
    for (const SquadModRow& m : s.squadMods) {
        bool seen = false;
        for (const auto& e : out) seen = seen || (e.first == m.group && e.second == m.item);
        if (!seen) out.emplace_back(m.group, m.item);
    }
    return out;
}
// the item whose mods screen is open (render thread); the probe asks through s_modsRequest (-2 none, -1 back, n = item n)
static int s_modsGroup = -1;
static std::string s_modsItem;
static std::atomic<int> s_modsRequest{ -2 };

static void RenderGear(const GameSnapshot& s) {
    const PortGame::SquadMenuSupport* sup = PortGame::GetSquadMenuSupport();
    if (!sup || !sup->gearState) {
        ImGui::TextDisabled("Weapons: use the game's weapon wheel.");
        return;
    }
    // v0.19.72: the loadout, per weapon group the squadmate may use, as the host sent it (the weapons it may take there).
    // "Equip" asks the host (LoadoutRequest); its copy and ours take the weapon the squad screen's way. v0.21.13: one column per
    // group (ME3's Gear tab): the group's weapons as a list, the selected one under it with Equip.
    static const char* kMe2Names[kLoadoutGroups] = { "Assault rifle", "Shotgun", "Sniper rifle", "SMG", "Pistol", "Heavy weapon" };
    const char* const* kGroupNames = sup->gearGroupNames ? sup->gearGroupNames : kMe2Names;   // v0.20.49: the game's own labels (ME1)
    if (s.squadGear.empty()) ImGui::TextDisabled("Loadout: asking the host...");
    static std::string s_selected[kLoadoutGroups];
    const int cols = std::max(1, static_cast<int>(s.squadGear.size()));
    if (!s.squadGear.empty() && ImGui::BeginTable("##gear", cols, ImGuiTableFlags_BordersInnerV | ImGuiTableFlags_SizingStretchSame)) {
        for (const LoadoutGroupRow& g : s.squadGear) ImGui::TableSetupColumn(g.group >= 0 && g.group < kLoadoutGroups ? kGroupNames[g.group] : "?");
        ImGui::TableHeadersRow();
        ImGui::TableNextRow();
        for (const LoadoutGroupRow& g : s.squadGear) {
            ImGui::TableNextColumn();
            ImGui::PushID(7000 + g.group);
            const int gi = g.group >= 0 && g.group < kLoadoutGroups ? g.group : 0;
            std::vector<std::string> all;
            if (!g.current.empty()) all.push_back(g.current);
            for (const std::string& w : g.options) if (w != g.current) all.push_back(w);
            if (s_selected[gi].empty() || std::find(all.begin(), all.end(), s_selected[gi]) == all.end()) s_selected[gi] = all.empty() ? std::string() : all[0];
            if (all.empty()) ImGui::TextDisabled("(none)");
            for (size_t i = 0; i < all.size(); ++i) {
                ImGui::PushID(static_cast<int>(i));
                const std::string label = ShortWeaponName(s, all[i]) + (all[i] == g.current ? "   (equipped)" : "");
                if (ImGui::Selectable(label.c_str(), s_selected[gi] == all[i])) s_selected[gi] = all[i];
                ImGui::PopID();
            }
            if (!s_selected[gi].empty()) {
                ImGui::Separator();
                const std::string w = s_selected[gi];
                ItemPicture(s, w, 56.0f);   // v0.21.139 (ME1 J5): the game's icon where the picture cache has it
                ImGui::SameLine();
                ImGui::BeginGroup();
                ImGui::TextColored(kBlue, "%s", ShortWeaponName(s, w).c_str());
                ImGui::TextDisabled("%s", g.group >= 0 && g.group < kLoadoutGroups ? kGroupNames[g.group] : "");
                ImGui::EndGroup();
                if (w == g.current) ImGui::TextColored(kGreen, "Equipped");
                else {
                    const uint8_t grp = static_cast<uint8_t>(g.group);
                    if (ImGui::Button("Equip")) Queue([grp, w] { PortRanks::Get().RequestGear(grp, w); });
                }
            }
            ImGui::PopID();
        }
        ImGui::EndTable();
    }
    if (GameInfo::kGameId != 2) return;   // ME1: no "carried now" list (its weapons are the quick slots above)
    ImGui::Spacing();
    ImGui::Separator();
    // ME2: the weapons in our squadmate's inventory now; the host's copy follows the switch.
    ImGui::TextColored(GameStyle::Hex(GameStyle::kLabel), "IN HAND NOW");
    if (s.loadoutGroups.empty() || s.loadoutGroups[0].options.empty()) { ImGui::TextDisabled("  none in its inventory here"); return; }
    const LoadoutGroupRow& g = s.loadoutGroups[0];
    for (size_t i = 0; i < g.options.size(); ++i) {
        const std::string& w = g.options[i];
        ImGui::PushID(static_cast<int>(i) + 5000);
        if (i) ImGui::SameLine(0, 24.0f);
        if (w == g.current) {
            ImGui::PushStyleColor(ImGuiCol_Button, GameStyle::Hex(GameStyle::kSelFill));
            ImGui::PushStyleColor(ImGuiCol_Text, GameStyle::Hex(GameStyle::kSelText));
            ImGui::Button((ShortWeaponName(s, w) + "  (in hand)").c_str());
            ImGui::PopStyleColor(2);
        } else if (ImGui::Button(ShortWeaponName(s, w).c_str())) Queue([w] { PortRanks::Get().UseWeapon(w); });
        ImGui::PopID();
    }
}

// v0.19.71: the game's outfits for our squadmate (PortGame::SquadMenuSupport; ME2: the squad screen's appearances). "Wear this"
// asks the host (OutfitRequest); the note says when it shows. v0.21.13: ME3's rows (a tile, the name, the button).
static void RenderOutfits(const GameSnapshot& s) {
    const PortGame::SquadMenuSupport* sup = PortGame::GetSquadMenuSupport();
    if (s.squadOutfits.empty()) ImGui::TextDisabled("No outfits for this squadmate.");
    for (size_t i = 0; i < s.squadOutfits.size(); ++i) {
        const SquadOutfitRow& o = s.squadOutfits[i];
        ImGui::PushID(static_cast<int>(i) + 6000);
        Tile(o.label, 3, 56.0f);
        ImGui::SameLine();
        ImGui::BeginGroup();
        ImGui::TextColored(o.current ? kGreen : o.unlocked ? kBlue : kGrey, "%s%s%s", o.label.c_str(), o.current ? "   (wearing)" : "", o.unlocked ? "" : "   (locked)");
        if (!o.current && o.unlocked) {
            const int id = o.id;
            if (ImGui::Button("Wear this")) Queue([id] { PortRanks::Get().RequestOutfit(id); });
        }
        ImGui::EndGroup();
        ImGui::PopID();
        ImGui::Spacing();
    }
    if (sup && sup->outfitNote) { ImGui::Spacing(); ImGui::TextDisabled("%s", sup->outfitNote); }
}

// v0.21.139 (ME1 J5, DECISIONS b40fbc57: ME3-style weapon mods): under the Gear table, one picture button per item with
// upgrade slots; a button opens that item's own screen (RenderModScreen)
static void RenderModdableRow(const GameSnapshot& s) {
    const std::vector<std::pair<int, std::string>> items = ModdableItems(s);
    if (items.empty()) { ImGui::TextDisabled("Nothing it carries has upgrade slots."); return; }
    const PortGame::SquadMenuSupport* sup = PortGame::GetSquadMenuSupport();
    const char* const* names = sup && sup->gearGroupNames ? sup->gearGroupNames : nullptr;
    const float cell = 150.0f;
    for (size_t i = 0; i < items.size(); ++i) {
        const auto& [group, item] = items[i];
        int slots = 0, filled = 0;
        for (const SquadModRow& m : s.squadMods) if (m.group == group && m.item == item) { ++slots; if (!m.current.empty()) ++filled; }
        if (i && ImGui::GetContentRegionAvail().x > cell) ImGui::SameLine(0, 18.0f);
        ImGui::PushID(static_cast<int>(i) + 9000);
        ImGui::BeginGroup();
        ItemPicture(s, item, 64.0f);
        ImGui::SameLine();
        ImGui::BeginGroup();
        ImGui::PushTextWrapPos(ImGui::GetCursorPosX() + cell - 72.0f);
        ImGui::TextColored(kBlue, "%s", ShortWeaponName(s, item).c_str());
        ImGui::PopTextWrapPos();
        ImGui::TextDisabled("%s", names && group >= 0 && group < kLoadoutGroups ? names[group] : "");
        ImGui::Text("%d of %d filled", filled, slots);
        if (ImGui::SmallButton("Upgrades...")) { s_modsGroup = group; s_modsItem = item; }
        ImGui::EndGroup();
        ImGui::EndGroup();
        ImGui::PopID();
    }
}

// v0.21.139 (ME1 J5): one item's upgrade and ammo slots on their own screen, as ME3's weapon mods: the item's picture and
// name, then a row per slot (what is in it, Take out) with the mods that fit as picture buttons (Put in). The requests are
// v0.20.49's (WeaponModRequest through the host; its copy and ours change the slot the inventory screen's way).
static void RenderModScreen(const GameSnapshot& s) {
    const PortGame::SquadMenuSupport* sup = PortGame::GetSquadMenuSupport();
    const char* const* names = sup && sup->gearGroupNames ? sup->gearGroupNames : nullptr;
    auto shown = [](const std::string& w) { const size_t bar = w.find('|'); return bar == std::string::npos ? w : w.substr(bar + 1); };
    if (ImGui::Button("<  Back to Gear", ImVec2(170, 28))) { s_modsGroup = -1; s_modsItem.clear(); return; }
    bool any = false;
    for (const SquadModRow& m : s.squadMods) any = any || (m.group == s_modsGroup && m.item == s_modsItem);
    if (!any) {   // swapped out meanwhile (the host's answer, a Gear change): back to the weapons
        ImGui::TextDisabled("That item isn't equipped any more.");
        s_modsGroup = -1;
        s_modsItem.clear();
        return;
    }
    ImGui::Spacing();
    ItemPicture(s, s_modsItem, 96.0f);
    ImGui::SameLine();
    ImGui::BeginGroup();
    BigText(kBlue, shown(s_modsItem));
    ImGui::TextDisabled("%s", names && s_modsGroup >= 0 && s_modsGroup < kLoadoutGroups ? names[s_modsGroup] : "");
    ImGui::EndGroup();
    ImGui::Separator();
    for (size_t i = 0; i < s.squadMods.size(); ++i) {
        const SquadModRow& m = s.squadMods[i];
        if (m.group != s_modsGroup || m.item != s_modsItem) continue;
        ImGui::PushID(static_cast<int>(i) + 8000);
        ImGui::Spacing();
        ImGui::TextColored(GameStyle::Hex(GameStyle::kLabel), "%s", m.slotLabel.c_str());
        const uint8_t grp = static_cast<uint8_t>(m.group);
        const std::string item = m.item;
        const int slot = m.slot;
        if (m.current.empty()) {
            ImGui::TextDisabled("  (empty)");
        } else {
            ItemPicture(s, m.current, 48.0f);
            ImGui::SameLine();
            ImGui::BeginGroup();
            ImGui::TextColored(kGreen, "%s", shown(m.current).c_str());
            if (ImGui::SmallButton("Take out")) Queue([grp, item, slot] { PortRanks::Get().RequestMod(grp, item, slot, std::string()); });
            ImGui::EndGroup();
        }
        bool first = true;
        const float cell = 190.0f;
        for (size_t k = 0; k < m.options.size(); ++k) {
            const std::string& o = m.options[k];
            if (o == m.current) continue;
            ImGui::PushID(static_cast<int>(k));
            if (!first && ImGui::GetContentRegionAvail().x > cell) ImGui::SameLine(0, 16.0f);
            first = false;
            ImGui::BeginGroup();
            ItemPicture(s, o, 40.0f);
            ImGui::SameLine();
            ImGui::BeginGroup();
            ImGui::PushTextWrapPos(ImGui::GetCursorPosX() + cell - 48.0f);
            ImGui::Text("%s", shown(o).c_str());
            ImGui::PopTextWrapPos();
            if (ImGui::SmallButton("Put in")) Queue([grp, item, slot, o] { PortRanks::Get().RequestMod(grp, item, slot, o); });
            ImGui::EndGroup();
            ImGui::EndGroup();
            ImGui::PopID();
        }
        if (first && m.current.empty()) ImGui::TextDisabled("  nothing in the inventory fits");
        ImGui::Spacing();
        ImGui::Separator();
        ImGui::PopID();
    }
    if (sup && sup->modNote) { ImGui::Spacing(); ImGui::TextDisabled("%s", sup->modNote); }
}

// v0.20.49 (ME1): the upgrade and ammo slots of what our squadmate carries (PortGame::SquadMenuSupport::modRows, from our copy).
// "Put in" / "Take out" ask the host (WeaponModRequest); its copy and ours change the slot the inventory screen's way.
// v0.21.139: replaced on screen by RenderModdableRow + RenderModScreen; kept for a game without pictures (not drawn now).
[[maybe_unused]] static void RenderMods(const GameSnapshot& s) {
    const PortGame::SquadMenuSupport* sup = PortGame::GetSquadMenuSupport();
    const char* const* names = sup && sup->gearGroupNames ? sup->gearGroupNames : nullptr;
    auto shown = [](const std::string& w) { const size_t bar = w.find('|'); return bar == std::string::npos ? w : w.substr(bar + 1); };
    if (s.squadMods.empty()) { ImGui::TextDisabled("Nothing it carries has upgrade slots."); return; }
    std::string lastItem;
    int lastGroup = -1;
    const float w = ImGui::GetContentRegionAvail().x;
    const float colCurrent = w * 0.28f, colButton = w * 0.70f;
    for (size_t i = 0; i < s.squadMods.size(); ++i) {
        const SquadModRow& m = s.squadMods[i];
        if (m.item != lastItem || m.group != lastGroup) {
            if (i) ImGui::Spacing();
            ImGui::Text("%s%s%s", names && m.group >= 0 && m.group < kLoadoutGroups ? names[m.group] : "", names ? ":  " : "", shown(m.item).c_str());
            lastItem = m.item;
            lastGroup = m.group;
        }
        ImGui::PushID(static_cast<int>(i) + 8000);
        ImGui::BulletText("%s", m.slotLabel.c_str());
        ImGui::SameLine(colCurrent);
        ImGui::TextColored(kGreen, "%s", m.current.empty() ? "(empty)" : shown(m.current).c_str());
        const uint8_t grp = static_cast<uint8_t>(m.group);
        const std::string item = m.item;
        const int slot = m.slot;
        if (!m.current.empty()) {
            ImGui::SameLine(colButton);
            if (ImGui::SmallButton("Take out")) Queue([grp, item, slot] { PortRanks::Get().RequestMod(grp, item, slot, std::string()); });
        }
        for (size_t k = 0; k < m.options.size(); ++k) {
            const std::string& o = m.options[k];
            if (o == m.current) continue;
            ImGui::PushID(static_cast<int>(k));
            ImGui::Text("      %s", shown(o).c_str());
            ImGui::SameLine(colButton);
            if (ImGui::SmallButton("Put in")) Queue([grp, item, slot, o] { PortRanks::Get().RequestMod(grp, item, slot, o); });
            ImGui::PopID();
        }
        ImGui::PopID();
    }
    if (sup && sup->modNote) { ImGui::Spacing(); ImGui::TextDisabled("%s", sup->modNote); }
}

static void RenderPortSquadMenu(const GameSnapshot& s, bool client) {
    ImGui::Spacing();
    if (!ImGui::TreeNodeEx("Squad menu", ImGuiTreeNodeFlags_DefaultOpen)) return;
    if (client) {
        if (s.loadoutSquad.empty() && s.myTalentPoints < 0) {
            ImGui::TextDisabled("Your squadmate's ranks and weapons show here while you control it.");
        } else {
            ImGui::Text("%s%s", s.loadoutSquad.empty() ? "Your squadmate" : s.loadoutSquad.c_str(),
                        s.myTalentPoints >= 0 ? ("  (unspent points: " + std::to_string(s.myTalentPoints) + ")").c_str() : "");
        }
        if (ImGui::Button("Open the squad menu  (K)")) GameState::Get().squadMenuOpen.store(true);
        if (!s.squadUpgradeStatus.empty()) ImGui::TextDisabled("%s", s.squadUpgradeStatus.c_str());
    } else {
        if (ImGui::SmallButton(s.mySquadPowers.empty() ? "Show my squad" : "Refresh")) Queue([] { PortRanks::Get().RefreshHostView("overlay"); });
        if (!s.loadoutStatus.empty()) { ImGui::SameLine(); ImGui::TextDisabled("(%s)", s.loadoutStatus.c_str()); }
        for (size_t i = 0; i < s.mySquadPowers.size(); ++i) {
            const SquadPowerRow& r = s.mySquadPowers[i];
            if (r.power.empty()) { ImGui::Text("%s", r.label.c_str()); continue; }
            ImGui::BulletText("%s  rank %d%s%s", r.label.c_str(), r.rank, r.locked ? " (locked)" : "",
                              r.nextCost > 0 ? (" (next: " + std::to_string(r.nextCost) + ")").c_str() : "");
        }
        ImGui::TextDisabled("Your AI squadmates rank up in the game's own squad screen; a player's squadmate from that player's");
        ImGui::TextDisabled("squad menu (you buy it on your copy and answer). Shown as of the last refresh.");
    }
    ImGui::TreePop();
}

// v0.19.70: the squad menu window (a client's; the key opens it only on clients, Core/Hooks.cpp). Drawn with the overlay hidden
// too; Escape or K closes it. The game gets no input while it is open (Hooks.cpp), so the squadmate stands still. v0.21.13 (B3):
// ME3's frame: 90% of the screen, the header (squadmate, points, Close), the tabs at 1.3x in ME3's order (Gear, Abilities, then
// ME1's Mods, Outfits).
void LobbyUI::RenderGameWindows(const GameSnapshot& s) {
    GameState& gs = GameState::Get();
    static bool s_wasOpen = false;
    const bool open = gs.squadMenuOpen.load();
    const bool justOpened = open && !s_wasOpen;
    s_wasOpen = open;
    if (!open) return;
    ImGuiIO& io = ImGui::GetIO();
    const ImVec2 ds = io.DisplaySize;
    ImGui::GetBackgroundDrawList()->AddRectFilledMultiColor(ImVec2(0, 0), ds, GameStyle::Col(GameStyle::kBgEdge, 170), GameStyle::Col(GameStyle::kBgMid, 200),
                                                            GameStyle::Col(GameStyle::kBgMid, 200), GameStyle::Col(GameStyle::kBgEdge, 170));
    ImGui::SetNextWindowPos(ImVec2(ds.x * 0.05f, ds.y * 0.05f), ImGuiCond_Always);
    ImGui::SetNextWindowSize(ImVec2(ds.x * 0.90f, ds.y * 0.90f), ImGuiCond_Always);
    ImGui::SetNextWindowBgAlpha(1.0f);
    if (!ImGui::Begin("##portsquadmenu", nullptr, ImGuiWindowFlags_NoTitleBar | ImGuiWindowFlags_NoResize | ImGuiWindowFlags_NoMove |
                                                  ImGuiWindowFlags_NoCollapse | ImGuiWindowFlags_NoSavedSettings)) { ImGui::End(); return; }
    if (justOpened) ImGui::SetWindowFocus();
    GamePopup::WindowBrackets();
    if (!ImGui::IsPopupOpen(nullptr, ImGuiPopupFlags_AnyPopupId | ImGuiPopupFlags_AnyPopupLevel)) ImGui::BringWindowToDisplayFront(ImGui::GetCurrentWindow());
    const std::string who = s.loadoutSquad.empty() ? std::string("your squadmate") : s.loadoutSquad;
    if (ImFont* head = GameStyle::HeadingFont()) {
        ImGui::PushFont(head);
        ImGui::TextColored(GameStyle::Hex(GameStyle::kTitle), "Squad  -  %s", who.c_str());
        ImGui::PopFont();
    } else {
        ImGui::SetWindowFontScale(1.6f);
        ImGui::TextColored(GameStyle::Hex(GameStyle::kTitle), "SQUAD  -  %s", who.c_str());
        ImGui::SetWindowFontScale(1.0f);
    }
    ImGui::SameLine(ImGui::GetWindowWidth() - 190.0f);
    if (ImGui::Button("Close  (K / Esc)", ImVec2(170, 30))) gs.squadMenuOpen.store(false);
    if (s.myTalentPoints >= 0) ImGui::Text(GameInfo::kGameId == 1 ? "Unspent talent points: %d" : "Unspent points: %d", s.myTalentPoints);
    ImGui::TextDisabled("Your squadmate is standing still while the menu is open. Changes go through the host.");
    if (!s.squadUpgradeStatus.empty()) ImGui::TextColored(kAmber, "%s", s.squadUpgradeStatus.c_str());
    ImGui::Separator();
    if (s.loadoutSquad.empty() && s.myTalentPoints < 0) {
        ImGui::TextDisabled("Your squadmate's ranks and weapons show here while you control it.");
        ImGui::End();
        return;
    }
    const int wantTab = gs.squadMenuTabRequest.exchange(-1);
    // tab numbers as ME3's GameState.squadMenuTab: 0 Gear, 1 Abilities, 2 Outfits, 3 Mods
    auto tab = [&](const char* label, int n) {
        ImGui::SetWindowFontScale(1.3f);
        const bool on = ImGui::BeginTabItem(label, nullptr, wantTab == n ? ImGuiTabItemFlags_SetSelected : 0);
        ImGui::SetWindowFontScale(1.0f);
        if (on) gs.squadMenuTab.store(n);
        return on;
    };
    ImGui::SetWindowFontScale(1.3f);
    if (ImGui::BeginTabBar("##portsqtabs")) {
        ImGui::SetWindowFontScale(1.0f);
        // v0.20.49: Mods only where the game has them (ME1: modRows). v0.21.91 (ME1 J5, the 23 Nov session: "weapon mods should be on
        // the same screen as the weapons"): they are drawn on the Gear tab under the weapons, no tab of their own
        const PortGame::SquadMenuSupport* msup = PortGame::GetSquadMenuSupport();
        const bool mods = msup && msup->modRows;
        // v0.21.139 (ME1 J5, DECISIONS b40fbc57): ME3's weapon mods: the items with slots as pictures under the weapons, each
        // opening its own screen in place of the Gear table
        if (const int req = s_modsRequest.exchange(-2); req != -2 && mods) {
            const std::vector<std::pair<int, std::string>> items = ModdableItems(s);
            if (req >= 0 && req < static_cast<int>(items.size())) { s_modsGroup = items[static_cast<size_t>(req)].first; s_modsItem = items[static_cast<size_t>(req)].second; }
            else { s_modsGroup = -1; s_modsItem.clear(); }
        }
        if (tab("   Gear   ", 0)) {
            if (mods && s_modsGroup >= 0) RenderModScreen(s);
            else {
                RenderGear(s);
                if (mods) {
                    ImGui::Spacing();
                    ImGui::Separator();
                    ImGui::TextColored(GameStyle::Hex(GameStyle::kTitle), "Upgrades and ammo");
                    RenderModdableRow(s);
                }
            }
            ImGui::EndTabItem();
        }
        if (tab("   Abilities   ", 1)) { RenderAbilities(s); ImGui::EndTabItem(); }
        if (!s.squadOutfits.empty() && tab("   Outfits   ", 2)) { RenderOutfits(s); ImGui::EndTabItem(); }
        ImGui::EndTabBar();
    }
    ImGui::SetWindowFontScale(1.0f);
    ImGui::End();
}

// v0.21.13 (me2-qa, 17 Nov: the relay can click only fixed window points, and ImGui layouts move): the squad menu by probe, as a
// player would use it. Game thread (the probe tick). "open" | "close" | "tab gear|abilities|outfits|mods" | "power <n>" (the
// Abilities pane shows row n) | "rank <n> [a|b]" (buys row n's next rank, as its highlighted cell) | "equip <group> <n>" (the
// n-th weapon of that Gear column) | "use <n>" (ME2's in-hand row) | "wear <n>" | "dump" (what the menu shows, logged).
void PortSquadMenuProbe(const std::string& line) {
    GameState& gs = GameState::Get();
    GameSnapshot s;
    PortRanks::Get().FillSnapshot(s);
    std::string cmd, a1, a2;
    {
        size_t i = 0;
        auto word = [&]() { while (i < line.size() && line[i] == ' ') ++i; const size_t st = i; while (i < line.size() && line[i] != ' ') ++i; return line.substr(st, i - st); };
        cmd = word(); a1 = word(); a2 = word();
    }
    const int n1 = a1.empty() ? -1 : atoi(a1.c_str()), n2 = a2.empty() ? -1 : atoi(a2.c_str());
    if (cmd == "open" || cmd == "close") {
        gs.squadMenuOpen.store(cmd == "open");
        Log("PortUI: squadmenu " + cmd + " (" + (s.loadoutSquad.empty() ? std::string("no squadmate") : s.loadoutSquad) + ", " +
            std::to_string(s.mySquadPowers.size()) + " powers, " + (s.squadGear.empty() ? std::string("gear: asking the host") : std::to_string(s.squadGear.size()) + " gear groups") + ", " +
            std::to_string(s.squadOutfits.size()) + " outfits)");
    } else if (cmd == "tab") {
        const PortGame::SquadMenuSupport* msup = PortGame::GetSquadMenuSupport();
        const bool mods = msup && msup->modRows;   // v0.21.14 (001475): Mods only where the window shows it (ME1)
        const int t = a1 == "gear" ? 0 : a1 == "abilities" ? 1 : a1 == "outfits" ? 2 : a1 == "mods" && mods ? 0 : -1;   // v0.21.91: mods are on Gear
        if (t < 0) { Log(std::string("PortUI: squadmenu tab: gear|abilities|outfits") + (mods ? "|mods" : "")); return; }
        gs.squadMenuTabRequest.store(t);
        Log("PortUI: squadmenu tab " + a1);
    } else if (cmd == "power" || cmd == "rank") {
        if (n1 < 0 || n1 >= static_cast<int>(s.mySquadPowers.size())) { Log("PortUI: squadmenu " + cmd + ": row 0-" + std::to_string(static_cast<int>(s.mySquadPowers.size()) - 1)); return; }
        const SquadPowerRow& r = s.mySquadPowers[static_cast<size_t>(n1)];
        gs.squadMenuTabRequest.store(1);
        gs.squadMenuPowerRequest.store(n1);
        if (cmd == "power") { Log("PortUI: squadmenu power " + std::to_string(n1) + ": " + RowName(r) + " rank " + std::to_string(r.rank)); return; }
        const int evo = a2 == "a" ? 1 : a2 == "b" ? 2 : 0;
        Log("PortUI: squadmenu rank " + std::to_string(n1) + ": " + RowName(r) + " rank " + std::to_string(r.rank) + " -> " + std::to_string(r.rank + 1) +
            (evo ? (evo == 1 ? " A" : " B") : "") + ", cost " + std::to_string(r.nextCost) + ", points " + std::to_string(s.myTalentPoints));
        PortRanks::Get().RequestRank(r.power, evo);
    } else if (cmd == "equip") {
        for (const LoadoutGroupRow& g : s.squadGear) {
            if (g.group != n1) continue;
            std::vector<std::string> all;
            if (!g.current.empty()) all.push_back(g.current);
            for (const std::string& w : g.options) if (w != g.current) all.push_back(w);
            if (n2 < 0 || n2 >= static_cast<int>(all.size())) { Log("PortUI: squadmenu equip " + a1 + ": weapon 0-" + std::to_string(static_cast<int>(all.size()) - 1)); return; }
            gs.squadMenuTabRequest.store(0);
            Log("PortUI: squadmenu equip group " + a1 + " weapon " + a2 + ": " + ShortWeaponName(s, all[static_cast<size_t>(n2)]) + (all[static_cast<size_t>(n2)] == g.current ? " (already equipped)" : ""));
            PortRanks::Get().RequestGear(static_cast<uint8_t>(g.group), all[static_cast<size_t>(n2)]);
            return;
        }
        Log("PortUI: squadmenu equip: no gear group " + a1);
    } else if (cmd == "use") {
        const int carried = s.loadoutGroups.empty() ? 0 : static_cast<int>(s.loadoutGroups[0].options.size());
        if (n1 < 0 || n1 >= carried) {   // v0.21.14 (001475): say the range (0 = the first button of IN HAND NOW)
            Log(carried ? "PortUI: squadmenu use: weapon 0-" + std::to_string(carried - 1) + " (IN HAND NOW, left to right)" : std::string("PortUI: squadmenu use: no weapon in hand"));
            return;
        }
        const std::string w = s.loadoutGroups[0].options[static_cast<size_t>(n1)];
        Log("PortUI: squadmenu use " + a1 + ": " + ShortWeaponName(s, w));
        PortRanks::Get().UseWeapon(w);
    } else if (cmd == "wear") {
        if (n1 < 0 || n1 >= static_cast<int>(s.squadOutfits.size())) { Log("PortUI: squadmenu wear: outfit 0-" + std::to_string(static_cast<int>(s.squadOutfits.size()) - 1)); return; }
        gs.squadMenuTabRequest.store(2);
        Log("PortUI: squadmenu wear " + a1 + ": " + s.squadOutfits[static_cast<size_t>(n1)].label);
        PortRanks::Get().RequestOutfit(s.squadOutfits[static_cast<size_t>(n1)].id);
    } else if (cmd == "mods") {   // v0.21.139 (ME1 J5): "mods" lists the items with slots, "mods <n>" opens one's screen, "mods back"
        const std::vector<std::pair<int, std::string>> items = ModdableItems(s);
        if (a1 == "back") { s_modsRequest.store(-1); Log("PortUI: squadmenu mods back"); return; }
        if (n1 < 0 || n1 >= static_cast<int>(items.size())) {
            for (size_t i = 0; i < items.size(); ++i) {
                std::string main, maker;
                const bool pics = ItemPics(s, items[i].second, main, maker);
                Log("PortUI: squadmenu mods item " + std::to_string(i) + ": group " + std::to_string(items[i].first) + " " + ShortWeaponName(s, items[i].second) +
                    (pics ? " (picture '" + main + "', maker '" + maker + "')" : " (no picture)"));
            }
            Log("PortUI: squadmenu mods <0-" + std::to_string(static_cast<int>(items.size()) - 1) + ">|back (" + std::to_string(s.itemPictures.size()) + " item pictures known)");
            return;
        }
        gs.squadMenuTabRequest.store(0);
        s_modsRequest.store(n1);
        Log("PortUI: squadmenu mods " + a1 + ": " + ShortWeaponName(s, items[static_cast<size_t>(n1)].second));
    } else if (cmd == "modset") {   // v0.21.139: "modset <row> <option n>|out" (row = the n-th Mods row, as 'dump' lists them)
        if (n1 < 0 || n1 >= static_cast<int>(s.squadMods.size())) { Log("PortUI: squadmenu modset: row 0-" + std::to_string(static_cast<int>(s.squadMods.size()) - 1)); return; }
        const SquadModRow& m = s.squadMods[static_cast<size_t>(n1)];
        std::string want;
        if (a2 != "out") {
            if (n2 < 0 || n2 >= static_cast<int>(m.options.size())) { Log("PortUI: squadmenu modset " + a1 + ": option 0-" + std::to_string(static_cast<int>(m.options.size()) - 1) + " or out"); return; }
            want = m.options[static_cast<size_t>(n2)];
        }
        Log("PortUI: squadmenu modset row " + a1 + " (" + ShortWeaponName(s, m.item) + " " + m.slotLabel + "): " + (want.empty() ? std::string("take out ") + ShortWeaponName(s, m.current) : "put in " + ShortWeaponName(s, want)));
        PortRanks::Get().RequestMod(static_cast<uint8_t>(m.group), m.item, m.slot, want);
    } else if (cmd == "dump") {
        Log("PortUI: squadmenu dump: " + (s.loadoutSquad.empty() ? std::string("no squadmate") : s.loadoutSquad) + ", points " + std::to_string(s.myTalentPoints) +
            (s.squadUpgradeStatus.empty() ? std::string() : ", status \"" + s.squadUpgradeStatus + "\""));
        for (size_t i = 0; i < s.mySquadPowers.size(); ++i) {
            const SquadPowerRow& r = s.mySquadPowers[i];
            std::string cells;
            for (const SquadPowerRow::Cell& c : r.cells)
                cells += (cells.empty() ? "" : " | ") + std::to_string(c.rank) + (c.evo ? (c.evo == 1 ? "A" : "B") : "") + " " + (c.name.empty() ? "(no name)" : c.name) +
                         (c.desc.empty() ? " (no text)" : "");
            Log("PortUI: squadmenu power " + std::to_string(i) + ": " + RowName(r) + " (" + r.power + ") rank " + std::to_string(r.rank) + ", next " + std::to_string(r.nextCost) +
                (r.locked ? ", locked" : "") + (r.evolved ? (r.evolved == 1 ? ", evolved A" : ", evolved B") : "") + (r.picture.empty() ? ", no icon" : ", icon") +
                ", text " + std::to_string(r.desc.size()) + " chars \"" + r.desc.substr(0, 80) + "\"; cells: " + (cells.empty() ? "none" : cells));
        }
        for (const LoadoutGroupRow& g : s.squadGear) {
            std::string ws;
            for (const std::string& w : g.options) ws += (ws.empty() ? "" : ", ") + ShortWeaponName(s, w);
            Log("PortUI: squadmenu gear group " + std::to_string(g.group) + ": equipped " + (g.current.empty() ? std::string("(none)") : ShortWeaponName(s, g.current)) + "; options " + ws);
        }
        for (const SquadOutfitRow& o : s.squadOutfits)
            Log("PortUI: squadmenu outfit " + std::to_string(o.id) + ": " + o.label + (o.current ? " (wearing)" : "") + (o.unlocked ? "" : " (locked)"));
        for (size_t i = 0; i < s.squadMods.size(); ++i) {   // v0.21.139 (ME1 J5): the Mods rows, for 'modset'
            const SquadModRow& m = s.squadMods[i];
            std::string os;
            for (const std::string& o : m.options) os += (os.empty() ? "" : ", ") + ShortWeaponName(s, o);
            Log("PortUI: squadmenu mod row " + std::to_string(i) + ": " + ShortWeaponName(s, m.item) + " slot " + std::to_string(m.slot) + " " + m.slotLabel + ": " +
                (m.current.empty() ? std::string("(empty)") : ShortWeaponName(s, m.current)) + "; options " + (os.empty() ? std::string("none") : os));
        }
    } else {
        Log("PortUI: squadmenu open|close|tab <name>|power <n>|rank <n> [a|b]|equip <group> <n>|use <n>|wear <n>|mods [<n>|back]|modset <row> <n>|out|dump");
    }
}

void LobbyUI::RenderSquad(const GameSnapshot& s) {
    const bool client = static_cast<NetRole>(s.role) == NetRole::Client;
    if (static_cast<NetRole>(s.role) == NetRole::Host && PortSolo::Available()) {   // the solo test mode (reads atomics only)
        bool solo = PortSolo::OnAnyThread();
        if (ImGui::Checkbox("Solo test mode (nobody at the host)", &solo)) Queue([solo] { PortSolo::Get().SetOn(solo, "overlay"); });
        if (ImGui::IsItemHovered())
            ImGui::SetTooltip("For testing alone as the co-op player: Shepard follows the player, can't be shot dead, is ignored by enemies, and the "
                              "players' requests are accepted by themselves. Conversations stay yours. Off again when the session ends.");
        if (PortSolo::OnAnyThread()) {
            ImGui::TextColored(kAmber, "Solo test mode: %s", PortSolo::StateTextAnyThread());
            const bool paused = PortSolo::PausedAnyThread();
            if (ImGui::Button("Bring Shepard to the player")) Queue([] { PortSolo::Get().BringHere(); });
            ImGui::SameLine();
            if (ImGui::Button(paused ? "Follow again" : "Pause following")) Queue([paused] { PortSolo::Get().SetFollowPaused(!paused); });
            bool getUp = PortSolo::GetUpAnyThread();
            if (ImGui::Checkbox("Downed squadmates get up after 15 seconds", &getUp)) Queue([getUp] { PortSolo::Get().SetGetUp(getUp); });
            if (ImGui::IsItemHovered())
                ImGui::SetTooltip("A player's downed squadmate gets up by itself. Medi-gel from the host works before that. Switch it off to test being revived.");
            ImGui::BeginDisabled(!s.inMission);
            if (ImGui::Button("Shepard down (revive test)")) Queue([] { PortSolo::Get().Probe("down"); });
            ImGui::EndDisabled();
        }
        ImGui::Separator();
    }
    ImGui::BulletText("Player 1 (host): Commander Shepard");
    for (uint8_t slot = 1; slot < kMaxPlayers; ++slot) {
        const char* n = NameOf(s.claims[slot]);
        ImGui::BulletText("Player %u: %s", slot + 1, n ? n : "(no squadmate claimed)");
    }
    if (client) {
        if (!s.possessionStatus.empty()) ImGui::TextColored(s.possessing ? kGreen : kAmber, "%s", s.possessionStatus.c_str());
        // R5 (v0.19.1): the host's Shepard is down: 1 of the squad's medi-gel gets him up (from anywhere; or hold Use by him).
        if (s.hostDowned && !s.myDowned) {
            ImGui::BeginDisabled(s.squadMedigel == 0);
            if (ImGui::Button("Revive the host (1 medi-gel)")) Queue([] { PortRevive::Get().RequestRevive("overlay button"); });
            ImGui::EndDisabled();
            ImGui::SameLine();
            ImGui::TextDisabled(s.squadMedigel == 0 ? "no medi-gel left" : "or hold Use next to him for 2 s");
        }
        // v0.19.8 (WORKLIST_2026-10-26c E3.1; the user, 21 Oct, as ME3 v0.18.7): no "Take my squadmate back" button; control
        // comes back by itself when the scene ends.
        if (!s.storyBorrow.empty())
            ImGui::TextDisabled("The story needs your squadmate; you get control back by itself when the scene ends.");
        ImGui::TextDisabled("Claim one of the host's squadmates. You control it wherever the squad follows the host, and in");
        ImGui::TextDisabled(GameInfo::kGameId == 2 ? "hubs like the Normandy while it stands near you; elsewhere you walk your own Shepard."
                                                   : "hubs where it follows you; on the Normandy it walks where you walk (your Shepard is hidden).");
    } else {
        ImGui::TextDisabled("Players claim squadmates from their own overlay. A claimed squadmate's AI is off on your");
        ImGui::TextDisabled("side and its player drives it.");
        // v0.19.13 (Track 3 item 4, as ME3 v0.18.2): the squad selection hold; "Start without them" after 30 s.
        if (!s.introLine.empty() || s.introStartWithout) {
            ImGui::TextColored(kAmber, "%s", s.introLine.c_str());
            ImGui::BeginDisabled(!s.introStartWithout);
            if (ImGui::Button("Start without them")) Queue([] { PortIntro::Get().StartWithout(); });
            ImGui::EndDisabled();
        }
    }
    ImGui::Spacing();
    int shown = 0;
    for (const RosterEntry& e : s.roster) {
        if (!e.available && e.claimedBySlot == 0xFF) continue;
        ++shown;
        ImGui::PushID(static_cast<int>(e.id));
        if (e.claimedBySlot == s.mySlot && client) ImGui::TextColored(kGreen, "%s (you)", e.name.c_str());
        else if (e.claimedBySlot != 0xFF) ImGui::TextColored(kAmber, "%s (Player %u)", e.name.c_str(), e.claimedBySlot + 1);
        else ImGui::Text("%s", e.name.c_str());
        ImGui::SameLine(200);
        ImGui::TextDisabled("%s", e.role.c_str());
        if (client) {
            ImGui::SameLine(430);
            const uint8_t id = static_cast<uint8_t>(e.id);
            if (e.claimedBySlot == s.mySlot) {
                if (ImGui::SmallButton("Release")) Queue([] { PortSquad::Get().RequestClaim(0); });
            } else if (e.claimedBySlot == 0xFF && e.available) {
                if (ImGui::SmallButton("Claim")) Queue([id] { PortSquad::Get().RequestClaim(id); });
            }
        }
        ImGui::PopID();
    }
    if (shown == 0) ImGui::TextColored(kAmber, s.inMission ? "No squadmates here." : "No squad follows the host here.");
    RenderPortSquadMenu(s, client);
}

// v0.20.131 (menu tidy, the user's decision ad429ccc): Combat is the client's powers; the counters are under Diagnostics, the
// health line went (the HUD rows show it), ME2's regen numbers are in Settings -> Combat (LobbyUI).
void LobbyUI::RenderCombat(const GameSnapshot& s) {
    if (!s.myPowers.empty()) {
        ImGui::TextDisabled("Powers (the host casts them from its copy of your squadmate):");
        for (size_t i = 0; i < s.myPowers.size() && i < 8; ++i) {
            ImGui::PushID(static_cast<int>(i) + 3000);
            const int idx = static_cast<int>(i);
            if (ImGui::SmallButton(s.myPowers[i].c_str())) Queue([idx] { PortCombat::Get().RequestPower(idx); });
            if (i < 4) { ImGui::SameLine(); ImGui::TextDisabled("Alt+%d", idx + 1); }
            ImGui::PopID();
        }
    } else {
        ImGui::TextDisabled("Your squadmate's powers show here while you control it.");
    }
    // v0.19.14: the ranks moved to Squad -> Squad menu (with the weapons).
    if (s.myTalentPoints >= 0) ImGui::TextDisabled("Ranks (%d unspent points) and weapons: Squad -> Squad menu.", s.myTalentPoints);
}

void LobbyUI::RenderDiagnostics(const GameSnapshot& s) {
    ImGui::Text("ProcessEvent hook: %s   Game thread: %s", s.hooked ? "yes" : "no", s.gameThreadAlive ? "ticking" : "idle");
    ImGui::Text("Map: %s   In game: %s   Squad here: %s", s.mapName.c_str(), s.inGame ? "yes" : "no", s.inMission ? "yes" : "no");
    ImGui::TextWrapped("%s", s.probeStatus.c_str());
    // v0.20.131 (menu tidy): the combat counters, from the Combat section
    const NetRole role = static_cast<NetRole>(s.role);
    if (role == NetRole::Client) {
        ImGui::Text("Host enemies mirrored: %d   unmatched: %d   hidden here: %d", s.enemiesTracked, s.enemiesUnmatched, s.enemiesOrphaned);
        ImGui::Text("Damage reports sent: %u", s.damageReportsSent);
        if (!s.lastPowerResult.empty()) ImGui::TextWrapped("Last power: %s", s.lastPowerResult.c_str());
    } else if (role == NetRole::Host) {
        ImGui::Text("Pawns sent to clients: %d   damage reports applied: %u", s.enemiesTracked, s.damageReportsApplied);
    }
    if (static_cast<NetRole>(s.role) == NetRole::Client) {
        if (s.hostSaveKnown)
            ImGui::Text("Host save: %s/%s (%s%s)", s.hostSaveCareer.c_str(), s.hostSaveFile.c_str(), s.hostSaveHaveCopy ? "copy here" : "not here",
                        s.hostSaveLoadedHere ? ", loaded" : "");
        if (ImGui::Button("Get host save")) Queue([] { PortSave::Get().RequestHostSave(true); });
        ImGui::SameLine();
    }
    if (ImGui::Button("Dump pawns to log")) Queue([] { EngineBridge::Get().DumpPawnsToLog(); });
    ImGui::SameLine();
    if (ImGui::Button("Co-op state to log")) Queue([] { PortProbe::Get().Run("coop"); });
}

// v0.20.131 (menu tidy): Combat is a client's squadmate powers; the host has nothing there (its counters are under Diagnostics)
bool LobbyUI::WantsCombat(const GameSnapshot& s) const {
    return static_cast<NetRole>(s.role) == NetRole::Client && (s.possessing || !s.myPowers.empty());
}

} // namespace ME3Coop
