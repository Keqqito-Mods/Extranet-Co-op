// v0.16.0 (ME1/ME2 port, step 2): ME3's overlay sections (Squad, Combat, Diagnostics). Moved unchanged from
// src/UI/LobbyUI.cpp (v0.15.1); the rest of the overlay is shared.
#include "UI/LobbyUI.hpp"

#include <windows.h>

#include <imgui.h>
#include <imgui_internal.h>   // BringWindowToDisplayFront (H3.4)

#include <algorithm>
#include <cstdio>
#include <functional>
#include <string>
#include <vector>

#include "Core/GameInfo.hpp"
#include "Core/Log.hpp"
#include "Util/KeyNames.hpp"
#include "BodyProbe.hpp"
#include "CombatSync.hpp"
#include "CoopHud.hpp"
#include "EngineBridge.hpp"
#include "GameState.hpp"
#include "KismetSync.hpp"
#include "LogBundle.hpp"
#include "MissionIntro.hpp"
#include "SaveSync.hpp"
#include "SoloMode.hpp"
#include "SquadLoadout.hpp"
#include "SquadManager.hpp"
#include "SquadMenu.hpp"
#include "SquadUpgrade.hpp"
#include "ExtraPowers.hpp"
#include "UI/GamePopup.hpp"
#include "UI/GameStyle.hpp"
#include "UI/PictureCache.hpp"
#include "Network/NetManager.hpp"

namespace ME3Coop {

namespace {
const ImVec4 kGreen(0.30f, 0.95f, 0.45f, 1.0f);
const ImVec4 kBlue = GameStyle::Hex(GameStyle::kList);   // v0.18.10 (L1): the game's cyan list text
const ImVec4 kAmber(1.00f, 0.75f, 0.25f, 1.0f);
const ImVec4 kRed(1.00f, 0.35f, 0.35f, 1.0f);

void Queue(std::function<void()> f) { EngineBridge::Get().QueueGameThreadTask(std::move(f)); }
}

void LobbyUI::RenderSquad(const GameSnapshot& s) {
    const bool client = static_cast<NetRole>(s.role) == NetRole::Client;
    // v0.18.2 (P8): the mission intro's hold; (P6) a co-op player's hub use waiting for the host's answer.
    if (!client && (!s.introLine.empty() || s.introStartWithout)) {
        ImGui::TextColored(kAmber, "Mission intro: %s", s.introLine.c_str());
        ImGui::BeginDisabled(!s.introStartWithout);
        if (ImGui::Button("Start without them")) Queue([] { MissionIntro::Get().StartWithout(); });
        ImGui::EndDisabled();
        if (ImGui::IsItemHovered(ImGuiHoveredFlags_AllowWhenDisabled))
            ImGui::SetTooltip("Offered 30 s after squad selection opened while players are still on their way. Your held squad "
                              "launches now; late players join after your intro.");
        ImGui::Separator();
    }
    if (!client && !s.hubPrompt.empty()) {
        ImGui::TextColored(kAmber, "%s", s.hubPrompt.c_str());
        if (ImGui::Button("Accept")) Queue([] { KismetSync::Get().AnswerHubPrompt(true); });
        ImGui::SameLine();
        if (ImGui::Button("Decline")) Queue([] { KismetSync::Get().AnswerHubPrompt(false); });
        ImGui::Separator();
    }
    if (static_cast<NetRole>(s.role) == NetRole::Host) {   // v0.21.266: the solo test mode (reads atomics only)
        bool solo = SoloMode::OnAnyThread();
        if (ImGui::Checkbox("Solo test mode (nobody at the host)", &solo)) Queue([solo] { SoloMode::Get().SetOn(solo, "overlay"); });
        if (ImGui::IsItemHovered())
            ImGui::SetTooltip("For testing alone as the co-op player: Shepard follows the player, can't be shot dead, is ignored by enemies, and the "
                              "players' requests are accepted by themselves. Conversations stay yours. Off again when the session ends.");
        if (SoloMode::OnAnyThread()) {
            ImGui::TextColored(kAmber, "Solo test mode: %s", SoloMode::StateTextAnyThread());
            const bool paused = SoloMode::PausedAnyThread();
            if (ImGui::Button("Bring Shepard to the player")) Queue([] { SoloMode::Get().BringHere(); });
            ImGui::SameLine();
            if (ImGui::Button(paused ? "Follow again" : "Pause following")) Queue([paused] { SoloMode::Get().SetFollowPaused(!paused); });
            bool getUp = SoloMode::GetUpAnyThread();   // v0.21.267
            if (ImGui::Checkbox("Downed squadmates get up after 15 seconds", &getUp)) Queue([getUp] { SoloMode::Get().SetGetUp(getUp); });
            if (ImGui::IsItemHovered())
                ImGui::SetTooltip("A player's downed squadmate gets up by itself. Medi-gel from the host works before that. Switch it off to test being revived.");
            ImGui::BeginDisabled(!s.inMission);
            if (ImGui::Button("Shepard down (revive test)")) Queue([] { SoloMode::Get().Probe("down"); });
            ImGui::EndDisabled();
        }
        ImGui::Separator();
    }
    ImGui::BulletText("Player 1 (host): Commander Shepard");
    // v0.18.17 (WORKLIST_2026-10-25b M6, "Player 3: (no squadmate claimed)" with two players in): only the players who are in
    for (uint8_t slot = 1; slot < kMaxPlayers; ++slot) {
        if (!s.slotConnected[slot]) continue;
        const SquadmateInfo* info = GetSquadmateInfo(s.claims[slot]);
        ImGui::BulletText("Player %u: %s", slot + 1, info ? info->name : "(no squadmate claimed)");
    }
    if (client) {
        if (!s.possessionStatus.empty()) ImGui::TextColored(s.possessing ? kGreen : kAmber, "%s", s.possessionStatus.c_str());
        // v0.18.7 (the user, 2026-10-22, answering HANDOFF_v0186 1): no "Take my squadmate back" button for any lend
        // (v0.15.0-v0.18.6); control comes back by itself when the host gives the squadmate back (D-a).
        if (!s.storyBorrow.empty())
            ImGui::TextDisabled("The story needs your squadmate; you get control back by itself when the host gives it back.");
        // v0.18.17 (M6): since v0.18.15 clients take control in non-combat sections too; the hubs keep walk bodies
        ImGui::TextDisabled("Claim a squadmate the host has recruited. You control it in missions, non-combat");
        ImGui::TextDisabled("sections included; on the Normandy and the Citadel you walk as it beside the host.");
    } else {
        ImGui::TextDisabled("Players claim squadmates from their own overlay. Their companion's AI is");
        ImGui::TextDisabled("switched off on your side and driven by them.");
    }
    ImGui::Spacing();

    int shown = 0;
    for (const RosterEntry& e : s.roster) {
        if (!e.available) continue;
        ++shown;
        ImGui::PushID(static_cast<int>(e.id));
        if (e.claimedBySlot == s.mySlot && client) ImGui::TextColored(kGreen, "%s (you)", e.name.c_str());
        else if (e.claimedBySlot != 0xFF) ImGui::TextColored(kAmber, "%s (Player %u)", e.name.c_str(), e.claimedBySlot + 1);
        else ImGui::Text("%s", e.name.c_str());
        ImGui::SameLine(200);
        ImGui::TextDisabled("%s", e.role.c_str());
        if (client) {
            ImGui::SameLine(430);
            const SquadmateID id = e.id;
            if (e.claimedBySlot == s.mySlot) {
                if (ImGui::SmallButton("Release")) Queue([] { SquadManager::Get().RequestClaim(SquadmateID::None); });
            } else if (e.claimedBySlot == 0xFF) {
                if (ImGui::SmallButton("Claim")) Queue([id] { SquadManager::Get().RequestClaim(id); });
            }
        }
        ImGui::PopID();
    }
    // v0.16.8 (Cowork 2026-10-17: "No squadmates detected" while the client controlled Liara): with a claim and no
    // roster yet (the host's list hasn't arrived, or `sim client`), show the squadmate we have instead.
    const SquadmateInfo* mine = (client && s.mySlot < kMaxPlayers) ? GetSquadmateInfo(s.claims[s.mySlot]) : nullptr;
    if (shown == 0 && mine) {
        ImGui::TextColored(kGreen, "%s (you)", mine->name);
        ImGui::SameLine(430);
        if (ImGui::SmallButton("Release")) Queue([] { SquadManager::Get().RequestClaim(SquadmateID::None); });
    }
    else if (shown == 0) ImGui::TextColored(kAmber, s.inMission ? "No squadmates detected in this mission." : "No recruited squadmates found in the save.");

    // v0.13.0 (stage 9 §3): our squadmate's weapons, applied by the host. v0.18.5 (WORKLIST_2026-10-20c S1): chosen in
    // the squad menu (Gear: weapons with their text, mods); the overlay opens it.
    if (client) {
        ImGui::Spacing();
        if (ImGui::Button("Squad menu: weapons and mods")) { GameState::Get().squadMenuTabRequest.store(0); GameState::Get().squadMenuOpen.store(true); }
        ImGui::SameLine();
        if (ImGui::Button("Abilities")) { GameState::Get().squadMenuTabRequest.store(1); GameState::Get().squadMenuOpen.store(true); }
        ImGui::SameLine();
        if (ImGui::Button("Outfits")) { GameState::Get().squadMenuTabRequest.store(2); GameState::Get().squadMenuOpen.store(true); }
        ImGui::TextDisabled("Or press %s in the game. Changes go through the host.", KeyName(GameState::Get().Settings().keySquadMenu.load()).c_str());
        if (!s.loadoutStatus.empty()) ImGui::TextDisabled("Loadout: %s", s.loadoutStatus.c_str());
    }
}

void LobbyUI::RenderCombat(const GameSnapshot& s) {
    const bool client = static_cast<NetRole>(s.role) == NetRole::Client;
    ImGui::TextDisabled("Host-authoritative: the host's game decides enemies, damage and deaths.");
    if (client) {
        ImGui::Text("Enemies mirrored: %d   missing locally: %d   hidden: %d", s.enemiesTracked, s.enemiesUnmatched, s.enemiesOrphaned);
        ImGui::Text("Damage reports sent: %u", s.damageReportsSent);
        if (s.possessing) {
            const auto& v = s.myVitals;
            if (v.healthMax > 0) ImGui::Text("Health %.0f / %.0f   Shields %.0f / %.0f", v.health, v.healthMax, v.shields, v.shieldsMax);
            if (s.myDowned) ImGui::TextColored(kRed, "DOWN - waiting for the host to revive you");
        }
        ImGui::Spacing();
        ImGui::Text("Powers: Alt+1..Alt+4 (same as the power wheel), or click:");
        if (s.myPowers.empty()) ImGui::TextDisabled("  (available once you control your companion in a mission)");
        for (size_t i = 0; i < s.myPowers.size(); ++i) {
            ImGui::PushID(static_cast<int>(i));
            if (i % 2) ImGui::SameLine(270);
            std::string label = (i < 4 ? "Alt+" + std::to_string(i + 1) + "  " : std::string()) + s.myPowers[i];
            if (ImGui::Button(label.c_str(), ImVec2(250, 24))) {
                int idx = static_cast<int>(i);
                Queue([idx] { CombatSync::Get().RequestPower(idx); });
            }
            ImGui::PopID();
        }
        if (!s.lastPowerResult.empty()) ImGui::TextDisabled("Last: %s", s.lastPowerResult.c_str());
        // v0.8.0 item 25: our squadmate's ranks and points; the host spends them the game's way. v0.18.5 (S1): the squad
        // menu's Abilities tab shows them with the game's text; the short list stays here.
        if (s.myTalentPoints >= 0) {
            ImGui::Spacing();
            ImGui::Text("Squadmate ranks (unspent points: %d):", s.myTalentPoints);
            ImGui::SameLine();
            if (ImGui::SmallButton("Open in the squad menu")) { GameState::Get().squadMenuTabRequest.store(1); GameState::Get().squadMenuOpen.store(true); }
            // v0.10.0 (stage 6): buy a rank yourself; from rank 4 pick the evolution (A or B). The host checks it.
            for (size_t i = 0; i < s.mySquadPowers.size(); ++i) {
                const SquadPowerRow& r = s.mySquadPowers[i];
                ImGui::PushID(static_cast<int>(i) + 1000);
                ImGui::BulletText("%s  rank %d%s", r.label.c_str(), r.rank, r.nextCost >= 0 ? "" : (r.rank >= 6 ? " (max)" : ""));
                if (r.nextCost >= 0) {
                    const bool afford = s.myTalentPoints >= r.nextCost;
                    ImGui::SameLine(300);
                    ImGui::BeginDisabled(!afford);
                    const std::string power = r.power;
                    if (r.rank + 1 >= 4) {
                        char a[48], b[48];
                        snprintf(a, sizeof(a), "Rank %d A (%d)", r.rank + 1, r.nextCost);
                        snprintf(b, sizeof(b), "Rank %d B (%d)", r.rank + 1, r.nextCost);
                        if (ImGui::SmallButton(a)) Queue([power] { SquadUpgrade::Get().RequestRank(power, 1); });
                        ImGui::SameLine();
                        if (ImGui::SmallButton(b)) Queue([power] { SquadUpgrade::Get().RequestRank(power, 2); });
                    } else {
                        char a[48];
                        snprintf(a, sizeof(a), "Rank %d (%d)", r.rank + 1, r.nextCost);
                        if (ImGui::SmallButton(a)) Queue([power] { SquadUpgrade::Get().RequestRank(power, 0); });
                    }
                    ImGui::EndDisabled();
                }
                ImGui::PopID();
            }
            ImGui::BeginDisabled(s.myTalentPoints <= 0);
            if (ImGui::Button("Spend points (the game's auto level-up, applied by the host)"))
                Queue([] { SquadUpgrade::Get().RequestAutoLevel(); });
            ImGui::EndDisabled();
            if (!s.squadUpgradeStatus.empty()) ImGui::TextDisabled("%s", s.squadUpgradeStatus.c_str());
        }
    } else {
        ImGui::Text("Actors in snapshot: %d   Damage reports applied: %u", s.enemiesTracked, s.damageReportsApplied);
    }
}

// ===============================================================================================================
// v0.18.5 (WORKLIST_2026-10-20c S1-S4): the co-op squad menu, a window of its own (about 90% of the screen) drawn even
// with the overlay hidden. Its key (K) or Escape closes it (Hooks.cpp); the game gets no input meanwhile and the game
// thread holds the squadmate still. Everything it changes is a request the host decides. No images yet (S5): tiles.
// ===============================================================================================================
namespace {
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
// a coloured tile with initials where the game's picture would go (biotic blue, tech amber, combat red, gear grey)
void Tile(const std::string& name, int kind, float size) {
    ImDrawList* dl = ImGui::GetWindowDrawList();
    const ImVec2 p = ImGui::GetCursorScreenPos();
    static const ImU32 kCols[] = { IM_COL32(150, 60, 50, 255), IM_COL32(50, 90, 170, 255), IM_COL32(170, 120, 40, 255), IM_COL32(70, 80, 90, 255) };
    dl->AddRectFilled(p, ImVec2(p.x + size, p.y + size), kCols[kind >= 0 && kind < 4 ? kind : 3]);
    dl->AddRect(p, ImVec2(p.x + size, p.y + size), GameStyle::Col(GameStyle::kButtonRim, 160));   // v0.18.10 (L1): square, cyan rim
    const std::string t = Initials(name);
    const float px = size * 0.42f;
    const ImVec2 ts = ImGui::GetFont()->CalcTextSizeA(px, FLT_MAX, 0.0f, t.c_str());
    dl->AddText(ImGui::GetFont(), px, ImVec2(p.x + (size - ts.x) * 0.5f, p.y + (size - ts.y) * 0.5f), IM_COL32(240, 245, 250, 255), t.c_str());
    ImGui::Dummy(ImVec2(size, size));
}
// v0.18.11 (WORKLIST_2026-10-23b F6): the game's own picture from the PNG cache, fitted into maxW x maxH with its shape kept;
// false = none (no cache, not in it, still loading), and the caller draws its tile
bool Picture(const std::string& path, float maxW, float maxH) {
    int w = 0, h = 0;
    const unsigned long long tex = PictureCache::Find(path, w, h);
    if (!tex || w <= 0 || h <= 0) return false;
    const float k = std::min(maxW / static_cast<float>(w), maxH / static_cast<float>(h));
    ImGui::Image(static_cast<ImTextureID>(tex), ImVec2(w * k, h * k));
    return true;
}
// v0.18.16 (WORKLIST_2026-10-25 "After the bug fixes" 2): a power's own icon (frame <Icon> of GUI_SF_PowerIcons.PowerIcons,
// rendered by the picture cache tool 1.1.0) on a dark square with the game's cyan rim, as the squad screen shows powers;
// false = no picture (an older cache), and the caller draws its tile
bool PowerPicture(int icon, float size) {
    int w = 0, h = 0;
    const unsigned long long tex = icon > 0 ? PictureCache::Find("GUI_SF_PowerIcons.PowerIcons#" + std::to_string(icon), w, h, true) : 0;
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
// v0.18.12 (WORKLIST_2026-10-23c G4.2: the outfit pictures looked alike, small and dark): the game's outfit art is a dark
// unlit figure ("Garrus0") with a lit one beside it for the outfit under the cursor ("Garrus0Glow"); the lit one is drawn
// when the cache has it, cropped to the figure (the top 72%, without the floor reflection) and about 110 x 200
bool OutfitPicture(const std::string& path) {
    int w = 0, h = 0;
    unsigned long long tex = path.empty() ? 0 : PictureCache::Find(path + "Glow", w, h, true);
    if (!tex) tex = PictureCache::Find(path, w, h);
    if (!tex || w <= 0 || h <= 0) return false;
    const ImVec2 uv0(0.10f, 0.0f), uv1(0.90f, 0.72f);
    const float cw = w * (uv1.x - uv0.x), ch = h * (uv1.y - uv0.y);
    const float k = std::min(110.0f / cw, 200.0f / ch);
    ImGui::Image(static_cast<ImTextureID>(tex), ImVec2(cw * k, ch * k), uv0, uv1);
    return true;
}
}

void LobbyUI::RenderGameWindows(const GameSnapshot& s) {
    (void)s;
    GameState& gs = GameState::Get();
    static bool s_wasOpen = false;
    const bool open = gs.squadMenuOpen.load();
    const bool justOpened = open && !s_wasOpen;
    s_wasOpen = open;
    if (!open) return;
    const SquadMenuView v = SquadMenu::Get().View();
    ImGuiIO& io = ImGui::GetIO();
    const ImVec2 ds = io.DisplaySize;
    // the game dimmed behind it, in the pause screen's navy (v0.18.10 L1)
    ImGui::GetBackgroundDrawList()->AddRectFilledMultiColor(ImVec2(0, 0), ds, GameStyle::Col(GameStyle::kBgEdge, 170), GameStyle::Col(GameStyle::kBgMid, 200),
                                                            GameStyle::Col(GameStyle::kBgMid, 200), GameStyle::Col(GameStyle::kBgEdge, 170));
    ImGui::SetNextWindowPos(ImVec2(ds.x * 0.05f, ds.y * 0.05f), ImGuiCond_Always);
    ImGui::SetNextWindowSize(ImVec2(ds.x * 0.90f, ds.y * 0.90f), ImGuiCond_Always);
    ImGui::SetNextWindowBgAlpha(1.0f);   // H3.4: opaque (the overlay's text showed through at 0.96)
    if (!ImGui::Begin("##coopsquadmenu", nullptr, ImGuiWindowFlags_NoTitleBar | ImGuiWindowFlags_NoResize | ImGuiWindowFlags_NoMove |
                                                  ImGuiWindowFlags_NoCollapse | ImGuiWindowFlags_NoSavedSettings)) { ImGui::End(); return; }
    if (justOpened) ImGui::SetWindowFocus();
    GamePopup::WindowBrackets();                              // v0.18.16: the game's frame
    // H3.4 (WORKLIST_2026-10-22b): the overlay window, focused later, was drawn over the menu; keep the menu in front
    // without taking the keyboard from what has it.
    // Not while one of its combos is open (a popup shares the windows' layer; it would go behind).
    if (!ImGui::IsPopupOpen(nullptr, ImGuiPopupFlags_AnyPopupId | ImGuiPopupFlags_AnyPopupLevel))
        ImGui::BringWindowToDisplayFront(ImGui::GetCurrentWindow());
    // header: the squadmate we play, its level and points; Close
    if (ImFont* head = GameStyle::HeadingFont()) {            // v0.18.10 (L1): the heading face, white, as the game's titles
        ImGui::PushFont(head);
        ImGui::TextColored(GameStyle::Hex(GameStyle::kTitle), "Squad  -  %s", v.valid ? v.squad.c_str() : "...");
        ImGui::PopFont();
    } else {
        ImGui::SetWindowFontScale(1.6f);
        ImGui::TextColored(kBlue, "SQUAD  -  %s", v.valid ? v.squad.c_str() : "...");
        ImGui::SetWindowFontScale(1.0f);
    }
    ImGui::SameLine(ImGui::GetWindowWidth() - 190.0f);
    if (ImGui::Button("Close  (K / Esc)", ImVec2(170, 30))) gs.squadMenuOpen.store(false);
    if (v.valid && !v.shepard)
        ImGui::Text("Level %d     Unspent talent points: %s", v.level, v.points >= 0 ? std::to_string(v.points).c_str() : "?");
    ImGui::TextDisabled("Your squadmate is standing still while the menu is open. Changes go through the host.");
    if (v.valid && !v.why.empty()) ImGui::TextColored(kAmber, "Greyed out: %s", v.why.c_str());
    ImGui::Separator();
    if (!v.valid) { ImGui::TextDisabled("Reading your squadmate..."); ImGui::End(); return; }

    const int wantTab = gs.squadMenuTabRequest.exchange(-1);
    ImGui::SetWindowFontScale(1.3f);
    if (ImGui::BeginTabBar("##sqtabs")) {
        ImGui::SetWindowFontScale(1.3f);
        const bool gear = ImGui::BeginTabItem("   Gear   ", nullptr, wantTab == 0 ? ImGuiTabItemFlags_SetSelected : 0);
        ImGui::SetWindowFontScale(1.0f);
        if (gear) {
            gs.squadMenuTab.store(0);
            ImGui::BeginDisabled(!v.usable);
            static std::string s_selected[kLoadoutGroups];
            static std::string s_pick[kLoadoutGroups][2];
            static std::string s_pickFor[kLoadoutGroups];
            if (v.groups.empty()) ImGui::TextDisabled("No weapons yet: the host sends your squadmate's loadout (%s).", v.gearStatus.empty() ? "waiting" : v.gearStatus.c_str());
            const int cols = std::max(1, static_cast<int>(v.groups.size()));
            if (!v.groups.empty() && ImGui::BeginTable("##gear", cols, ImGuiTableFlags_BordersInnerV | ImGuiTableFlags_SizingStretchSame)) {
                for (const MenuGroup& g : v.groups) ImGui::TableSetupColumn(g.groupName.c_str());
                ImGui::TableHeadersRow();
                ImGui::TableNextRow();
                for (const MenuGroup& g : v.groups) {
                    ImGui::TableNextColumn();
                    ImGui::PushID(g.group + 300);
                    const int gi = g.group >= 0 && g.group < kLoadoutGroups ? g.group : 0;
                    if (s_selected[gi].empty() || std::none_of(g.weapons.begin(), g.weapons.end(), [&](const MenuWeapon& w) { return w.loadoutName == s_selected[gi]; }))
                        s_selected[gi] = g.current.empty() && !g.weapons.empty() ? g.weapons[0].loadoutName : g.current;
                    for (const MenuWeapon& w : g.weapons) {
                        const std::string label = w.name + (w.current ? "   (equipped)" : "") + (w.loaded ? "" : "   (not in this area)");
                        if (ImGui::Selectable(label.c_str(), s_selected[gi] == w.loadoutName)) s_selected[gi] = w.loadoutName;
                    }
                    ImGui::Separator();
                    for (const MenuWeapon& w : g.weapons) {
                        if (w.loadoutName != s_selected[gi]) continue;
                        if (!Picture(w.image, 192.0f, 96.0f)) Tile(w.name, 3, 64.0f);
                        ImGui::SameLine();
                        ImGui::BeginGroup();
                        ImGui::TextColored(kBlue, "%s", w.name.c_str());
                        if (!w.type.empty()) ImGui::TextDisabled("%s", w.type.c_str());
                        if (w.loaded) ImGui::Text("Damage %.0f   Rate %.0f   Clip %.0f   Weight %.2f", w.damage, w.rateOfFire, w.magSize, w.weight);
                        ImGui::EndGroup();
                        if (!w.shortDesc.empty()) ImGui::TextWrapped("%s", w.shortDesc.c_str());
                        if (!w.longDesc.empty() && ImGui::TreeNode("More")) { ImGui::TextWrapped("%s", w.longDesc.c_str()); ImGui::TreePop(); }
                        if (!w.current) {
                            const int grp = g.group;
                            const std::string name = w.loadoutName;
                            ImGui::BeginDisabled(!w.loaded);
                            if (ImGui::Button("Equip")) Queue([grp, name] { SquadLoadout::Get().RequestWeapon(grp, name); });
                            ImGui::EndDisabled();
                        }
                    }
                    // mods of the equipped weapon: at most one of each kind, only unlocked ones
                    if (!g.current.empty() && !g.mods.empty()) {
                        ImGui::Separator();
                        ImGui::Text("Mods (%s):", g.defaultMods ? "the game's defaults" : "chosen");
                        if (s_pickFor[gi] != g.current) { s_pickFor[gi] = g.current; s_pick[gi][0] = g.currentMods[0]; s_pick[gi][1] = g.currentMods[1]; }
                        for (int k = 0; k < g.maxMods; ++k) {
                            ImGui::PushID(k);
                            std::string cur = "(none)";
                            for (const MenuMod& m : g.mods) if (m.path == s_pick[gi][k] || (!s_pick[gi][k].empty() && m.path.find(s_pick[gi][k]) != std::string::npos)) cur = m.name;
                            ImGui::SetNextItemWidth(-1);
                            if (ImGui::BeginCombo("##mod", cur.c_str())) {
                                if (ImGui::Selectable("(none)", s_pick[gi][k].empty())) s_pick[gi][k].clear();
                                for (const MenuMod& m : g.mods) {
                                    const MenuMod* other = nullptr;
                                    for (const MenuMod& o : g.mods) if (o.path == s_pick[gi][1 - k]) other = &o;
                                    const bool clash = other && other->category == m.category;
                                    ImGui::BeginDisabled(!m.unlocked || clash);
                                    const std::string label = m.name + (m.unlocked ? " (level " + std::to_string(m.level) + ")" : " (locked)") + (clash ? " (same kind)" : "");
                                    if (ImGui::Selectable(label.c_str(), m.path == s_pick[gi][k])) s_pick[gi][k] = m.path;
                                    ImGui::EndDisabled();
                                    if (ImGui::IsItemHovered(ImGuiHoveredFlags_AllowWhenDisabled) && !m.desc.empty()) ImGui::SetTooltip("%s", m.desc.c_str());
                                }
                                ImGui::EndCombo();
                            }
                            ImGui::PopID();
                        }
                        if (ImGui::Button("Apply mods")) {
                            const int grp = g.group;
                            const std::string w = g.current, m1 = s_pick[gi][0], m2 = s_pick[gi][1];
                            Queue([grp, w, m1, m2] { SquadMenu::Get().RequestMods(grp, w, m1, m2); });
                        }
                    }
                    // H3.3 (WORKLIST_2026-10-22b): a mod result shows under the weapon it is about
                    if (!v.gearStatus.empty() && v.gearStatusGroup == g.group) ImGui::TextWrapped("%s", v.gearStatus.c_str());
                    ImGui::PopID();
                }
                ImGui::EndTable();
            }
            ImGui::EndDisabled();
            if (!v.gearStatus.empty() && v.gearStatusGroup < 0) ImGui::TextDisabled("%s", v.gearStatus.c_str());
            ImGui::EndTabItem();
        }
        ImGui::SetWindowFontScale(1.3f);
        const bool abil = ImGui::BeginTabItem("   Abilities   ", nullptr, wantTab == 1 ? ImGuiTabItemFlags_SetSelected : 0);
        ImGui::SetWindowFontScale(1.0f);
        if (abil) {
            gs.squadMenuTab.store(1);
            ImGui::BeginDisabled(!v.usable);
            static int s_power = 0;
            static bool s_learnView = false;   // v0.18.10 (B4 / S6): the "Learn a power" page instead of a power
            static std::string s_hover;
            if (s_power >= static_cast<int>(v.powers.size())) s_power = 0;
            ImGui::BeginChild("##plist", ImVec2(ImGui::GetContentRegionAvail().x * 0.30f, -40), true);
            for (size_t i = 0; i < v.powers.size(); ++i) {
                const MenuPower& p = v.powers[i];
                ImGui::PushID(static_cast<int>(i) + 500);
                if (!PowerPicture(p.icon, 36.0f)) Tile(p.name, p.kind, 36.0f);   // v0.18.16
                ImGui::SameLine();
                const std::string label = p.name + "   rank " + std::to_string(p.rank) + (p.passive ? "  (passive)" : "") + (p.extra ? "  (extra)" : "");
                if (ImGui::Selectable(label.c_str(), !s_learnView && s_power == static_cast<int>(i), 0, ImVec2(0, 36))) { s_power = static_cast<int>(i); s_learnView = false; }
                ImGui::PopID();
            }
            if (v.powers.empty()) ImGui::TextDisabled("%s", v.powerStatus.empty() ? "No powers read yet." : v.powerStatus.c_str());
            else {
                ImGui::Spacing();
                const std::string learnLabel = "+  Learn a power  (" + std::to_string(v.extraCount) + "/" + std::to_string(v.learnMax) + " extra)";
                if (ImGui::Selectable(learnLabel.c_str(), s_learnView, 0, ImVec2(0, 30))) s_learnView = true;
            }
            ImGui::EndChild();
            ImGui::SameLine();
            ImGui::BeginChild("##pdetail", ImVec2(0, -40), true);
            s_hover.clear();
            if (s_learnView) {
                // v0.18.10 (B4 / S6): powers from the game's other classes; the host decides (its setting, limit, points)
                ImGui::SetWindowFontScale(1.3f);
                ImGui::TextColored(kBlue, "Learn a power");
                ImGui::SetWindowFontScale(1.0f);
                if (!v.learnAllowed) ImGui::TextWrapped("The host hasn't allowed extra powers (host setting: Settings -> Combat and powers -> \"Co-op players can learn extra powers\").");
                else ImGui::TextWrapped("Up to %d extra powers for your squadmate. Learning one buys its rank 1; then rank it up like the others. "
                                        "Removing an extra power gives back every point spent on it.", v.learnMax);
                if (!v.learnStatus.empty()) ImGui::TextColored(ImVec4(1.0f, 0.8f, 0.4f, 1.0f), "%s", v.learnStatus.c_str());
                ImGui::Separator();
                const bool full = v.extraCount >= v.learnMax;
                if (ImGui::BeginTable("##learn", 3, ImGuiTableFlags_RowBg | ImGuiTableFlags_SizingStretchProp)) {
                    ImGui::TableSetupColumn("Power", ImGuiTableColumnFlags_WidthStretch, 0.32f);
                    ImGui::TableSetupColumn("What it does", ImGuiTableColumnFlags_WidthStretch, 0.53f);
                    ImGui::TableSetupColumn("", ImGuiTableColumnFlags_WidthStretch, 0.15f);
                    for (size_t i = 0; i < v.learnable.size(); ++i) {
                        const MenuLearn& l = v.learnable[i];
                        ImGui::PushID(static_cast<int>(i) + 1500);
                        ImGui::TableNextRow();
                        ImGui::TableNextColumn();
                        if (PowerPicture(l.icon, 40.0f)) ImGui::SameLine();   // v0.18.16
                        ImGui::BeginGroup();
                        ImGui::TextColored(l.why.empty() ? kBlue : ImVec4(0.45f, 0.45f, 0.45f, 1.0f), "%s", l.name.c_str());
                        if (l.cost >= 0) ImGui::TextDisabled("%d point%s", l.cost, l.cost == 1 ? "" : "s");
                        ImGui::EndGroup();
                        ImGui::TableNextColumn();
                        ImGui::TextWrapped("%s", !l.why.empty() ? l.why.c_str() : l.desc.c_str());
                        ImGui::TableNextColumn();
                        // v0.18.11 (WORKLIST_2026-10-23b F5.2): a button that can't be used is drawn in the game's disabled grey
                        const bool off = !l.why.empty() || !v.learnAllowed || full || (l.cost >= 0 && v.points < l.cost);
                        if (off) {
                            ImGui::PushStyleColor(ImGuiCol_Button, GameStyle::Hex(GameStyle::kDisabledFill));
                            ImGui::PushStyleColor(ImGuiCol_Text, GameStyle::Hex(GameStyle::kDisabledText));
                        }
                        ImGui::BeginDisabled(off);
                        if (ImGui::Button("Learn")) { const std::string path = l.path; Queue([path] { ExtraPowers::Get().Request(kLearnPower, path); }); }
                        ImGui::EndDisabled();
                        if (off) ImGui::PopStyleColor(2);
                        ImGui::PopID();
                    }
                    ImGui::EndTable();
                }
            } else if (!v.powers.empty()) {
                const MenuPower& p = v.powers[static_cast<size_t>(s_power)];
                if (!PowerPicture(p.icon, 72.0f)) Tile(p.name, p.kind, 72.0f);   // v0.18.16
                ImGui::SameLine();
                ImGui::BeginGroup();
                ImGui::SetWindowFontScale(1.3f);
                ImGui::TextColored(kBlue, "%s", p.name.c_str());
                ImGui::SetWindowFontScale(1.0f);
                ImGui::Text("Rank %d%s", p.rank, p.nextCost >= 0 ? ("   next rank: " + std::to_string(p.nextCost) + " points").c_str() : (p.rank >= 6 ? "   (highest rank)" : ""));
                ImGui::EndGroup();
                if (!p.desc.empty()) ImGui::TextWrapped("%s", p.desc.c_str());
                ImGui::Spacing();
                // the rank track: ranks 1-3 one box each, 4-6 two (the evolutions); bought ones filled, the next one buyable
                const float box = std::max(90.0f, (ImGui::GetContentRegionAvail().x - 40.0f) / 6.0f);
                for (int r = 0; r < static_cast<int>(p.ranks.size()) && r < 6; ++r) {
                    const MenuRank& mr = p.ranks[static_cast<size_t>(r)];
                    if (r) ImGui::SameLine();
                    ImGui::BeginGroup();
                    ImGui::PushID(r + 700);
                    const bool next = r == p.rank && p.nextCost >= 0;
                    const bool afford = next && v.points >= p.nextCost;
                    auto rankBox = [&](const std::string& name, const std::string& desc, int evo, float h) {
                        const bool bought = r < p.rank && (evo == 0 || p.evolved[r] == evo);
                        // v0.18.10 (L1): the game's rank cells: bought cyan, the next one red, empty navy
                        ImGui::PushStyleColor(ImGuiCol_Button, bought ? GameStyle::Hex(GameStyle::kRankBought) : next ? GameStyle::Hex(GameStyle::kRankNext, 0.85f)
                                                                                                                         : GameStyle::Hex(GameStyle::kRankEmpty));
                        ImGui::BeginDisabled(!afford);
                        const std::string label = (name.empty() ? "Rank " + std::to_string(r + 1) : name) + "##" + std::to_string(evo);
                        if (ImGui::Button(label.c_str(), ImVec2(box, h))) {
                            const std::string power = p.power;
                            Queue([power, evo] { SquadUpgrade::Get().RequestRank(power, evo); });
                        }
                        ImGui::EndDisabled();
                        ImGui::PopStyleColor();
                        if (ImGui::IsItemHovered(ImGuiHoveredFlags_AllowWhenDisabled)) s_hover = (name.empty() ? "" : name + ": ") + desc;
                    };
                    ImGui::TextDisabled("Rank %d", r + 1);
                    if (r < 3) rankBox(mr.name, mr.desc, 0, 60.0f);
                    else { rankBox(mr.evo1Name, mr.evo1Desc, 1, 28.0f); rankBox(mr.evo2Name, mr.evo2Desc, 2, 28.0f); }
                    ImGui::PopID();
                    ImGui::EndGroup();
                }
                ImGui::Spacing();
                ImGui::Separator();
                ImGui::TextWrapped("%s", s_hover.empty() ? "Point at a rank to read what it improves; click the highlighted one to buy it." : s_hover.c_str());
                if (p.extra && !p.classPath.empty()) {   // v0.18.10 (B4 / S6)
                    if (ImGui::Button("Remove this extra power (points back)")) {
                        const std::string path = p.classPath;
                        Queue([path] { ExtraPowers::Get().Request(kLearnRemove, path); });
                    }
                }
            }
            ImGui::EndChild();
            ImGui::BeginDisabled(v.points <= 0);
            if (ImGui::Button("Spend points automatically")) Queue([] { SquadUpgrade::Get().RequestAutoLevel(); });
            ImGui::EndDisabled();
            if (v.extraCount > 0) {   // v0.18.10 (B4 / S6)
                ImGui::SameLine();
                if (ImGui::Button("Remove all extra powers")) Queue([] { ExtraPowers::Get().Request(kLearnRemoveAll, ""); });
            }
            if (!v.powerStatus.empty()) { ImGui::SameLine(); ImGui::TextDisabled("%s", v.powerStatus.c_str()); }
            ImGui::EndDisabled();
            ImGui::EndTabItem();
        }
        ImGui::SetWindowFontScale(1.3f);
        const bool outfits = ImGui::BeginTabItem("   Outfits   ", nullptr, wantTab == 2 ? ImGuiTabItemFlags_SetSelected : 0);
        ImGui::SetWindowFontScale(1.0f);
        if (outfits) {
            gs.squadMenuTab.store(2);
            ImGui::BeginDisabled(!v.usable);
            if (v.outfits.empty()) ImGui::TextDisabled("No outfits for this squadmate.");
            for (size_t i = 0; i < v.outfits.size(); ++i) {
                const MenuOutfit& o = v.outfits[i];
                ImGui::PushID(static_cast<int>(i) + 900);
                if (!OutfitPicture(o.image)) Tile(o.text, 3, 56.0f);
                ImGui::SameLine();
                ImGui::BeginGroup();
                const std::string first = o.text.substr(0, o.text.find('\n'));
                ImGui::TextColored(o.current ? kGreen : o.unlocked ? kBlue : ImVec4(0.5f, 0.5f, 0.5f, 1.0f), "%s%s%s", first.c_str(), o.current ? "   (wearing)" : "",
                                   o.unlocked ? "" : "   (locked)");
                if (o.text.find('\n') != std::string::npos) ImGui::TextWrapped("%s", o.text.substr(o.text.find('\n') + 1).c_str());
                if (!o.current && o.unlocked) {
                    const int id = o.id;
                    if (ImGui::Button("Wear this")) Queue([id] { SquadMenu::Get().RequestOutfit(id); });
                }
                ImGui::EndGroup();
                ImGui::PopID();
                ImGui::Spacing();
            }
            ImGui::TextDisabled("A new outfit shows from the next area or mission start.");
            if (!v.outfitStatus.empty()) ImGui::TextDisabled("%s", v.outfitStatus.c_str());
            ImGui::EndDisabled();
            ImGui::EndTabItem();
        }
        ImGui::EndTabBar();
    }
    ImGui::SetWindowFontScale(1.0f);
    ImGui::End();
}

void LobbyUI::RenderDiagnostics(const GameSnapshot& s) {
    if (static_cast<NetRole>(s.role) == NetRole::Client) {
        if (ImGui::Button("Get host save", ImVec2(130, 24)) && s.connected) Queue([] { SaveSync::Get().RequestHostSave(true); });
        ImGui::SameLine();
        ImGui::TextDisabled("downloads and loads the host's current save (normally automatic)");
        if (s.hostSaveKnown && !s.hostSaveLoadedHere && s.hostSaveHaveCopy)
            ImGui::TextDisabled("You already have the host's %s; Load Game also works.", s.hostSaveFile.c_str());
    }
    ImGui::Text("ProcessEvent hook: %s   Game thread: %s", s.hooked ? "yes" : "no", s.gameThreadAlive ? "ticking" : "idle");
    ImGui::Text("In game: %s   Mission: %s   Cinematic: %s", s.inGame ? "yes" : "no", s.inMission ? "yes" : "no", s.inCinematic ? "yes" : "no");
    ImGui::Text("Rejected packets: %llu", static_cast<unsigned long long>(s.rejectedPackets));
    if (ImGui::Button("Write log bundle (zip)")) Queue([] { LogBundle::Get().Request(); });
    ImGui::SameLine();
    ImGui::TextDisabled("logs, newest crash dump, settings%s -> Logs\\ME3LECoop_bundle_*.zip",
                        static_cast<NetRole>(s.role) == NetRole::Client ? ", the host's log" : "");
    if (ImGui::Button("Dump pawns to log")) Queue([] { EngineBridge::Get().DumpPawnsToLog(); });
    ImGui::SameLine();
    ImGui::TextDisabled("(writes tags/classes to " ME_COOP_MOD_NAME ".log)");

    // 12 Nov (menu tidy): the v0.7 walkaround body probe buttons are gone; BodyProbe's probe console commands remain
    ImGui::Separator();
    for (const auto& line : GetRecentLogLines(10)) ImGui::TextUnformatted(line.c_str());
}

bool LobbyUI::WantsCombat(const GameSnapshot&) const { return true; }   // ME3: ranks and powers for host and clients

} // namespace ME3Coop
