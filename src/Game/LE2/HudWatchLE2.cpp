// ME2 v0.21.84 (me2-qa 002370, 002404, 002423: on a client the weapon and ammo readout stays hidden after some launches and cut-short
// conversations, and a weapon swap doesn't bring it back). Log only: which of the game's own conditions hides it.
//
// The game (E:\ME LE 2 Dump, SFXGame.txt): native code asks SFXSFHandler_HUD.ShouldDisplayWeaponIcon (#30431: a BioPawn played by the
// HUD's own m_pPlayerController, no heavy weapon in hand, m_bInSquadCommandMode off) and calls UpdateWeaponDisplay (#30427: hidden too when
// the pawn has no SFXWeapon). m_bWeaponVisible is what that function last set; the three clips follow only its changes. So:
//   * command mode on while no wheel is open, another PlayerController, or no weapon: the game keeps it off, and the line says which;
//   * m_bWeaponVisible on while the picture shows nothing: the clip (or the whole panel) is hidden some other way.
// One line per change of the state, at most 60 a world; COOP_EXPECT V284.hudweapon fails when the readout should show and is off for 5 s.

#include "HudWatchLE2.hpp"

#include <string>

#include "Core/Log.hpp"
#include "Network/NetManager.hpp"
#include "EngineBridge.hpp"
#include "PortGame.hpp"
#include "SdkLayout.hpp"

namespace ME3Coop {
namespace HudWatchLE2 {

using namespace Sdk;

namespace {

constexpr double kLookMs = 500.0;
constexpr double kOffMs = 5000.0;
constexpr int kMaxLogs = 60;

double s_lastMs = 0, s_offSinceMs = 0;
uint64_t s_epoch = 0;
std::string s_last;
int s_logs = 0;

struct Look { bool hud = false, ownPc = false, command = false, visible = false, weapon = false, heavy = false; int mode = -1; std::string text; };

Look See() {
    EngineBridge& eb = EngineBridge::Get();
    Look l;
    UObject* pc = eb.PC();
    APawn* me = eb.PlayerPawn();
    Parms::ObjectReturn r{};
    UObject* gui = pc && eb.IsLiveObject(pc) && eb.Call(pc, "GetScaleFormManager", "PlayerController", &r) ? static_cast<UObject*>(r.ReturnValue) : nullptr;
    UObject* hud = gui && eb.IsLiveObject(gui) && eb.IsA(gui, "MassEffectGuiManager") ? Field<UObject*>(gui, GuiManager_SFHudHandler) : nullptr;
    if (!hud || !eb.IsLiveObject(hud) || !eb.IsA(hud, "SFXSFHandler_HUD")) { l.text = "no HUD handler"; return l; }
    l.hud = true;
    const uint32_t f = Field<uint32_t>(hud, HudHandler_Flags);
    l.command = (f & HudHandler_bInSquadCommandMode) != 0;
    l.visible = (f & HudHandler_bWeaponVisible) != 0;
    l.ownPc = Field<UObject*>(hud, HudHandler_PlayerController) == pc;
    l.mode = eb.CurrentGameMode();
    UObject* game = Field<UObject*>(pc, PC_MyHUD);   // v0.21.87: the game's whole HUD (002471: a cut-short conversation left it off)
    const bool gameHud = !game || !eb.IsLiveObject(game) || !eb.IsA(game, "HUD") || (Field<uint32_t>(game, HUD_Flags) & HUD_bShowHUD) != 0;
    UObject* w = me ? Field<UObject*>(me, Pawn_Weapon) : nullptr;
    if (w && !eb.IsLiveObject(w)) w = nullptr;
    l.weapon = w && eb.IsA(w, "SFXWeapon");
    l.heavy = w && eb.IsA(w, "SFXHeavyWeapon");
    l.text = std::string("readout ") + (l.visible ? "ON" : "off") + (gameHud ? "" : ", the game's whole HUD HIDDEN (bShowHUD)") + ", command mode " + (l.command ? "ON" : "off") + ", the HUD's controller " +
             (l.ownPc ? "ours" : "NOT ours") + ", our " + (me ? eb.NameWithNumber(me) : std::string("pawn none")) + " holds " +
             (w ? eb.NameWithNumber(w) + (l.heavy ? " (heavy)" : "") : std::string("no weapon")) + ", game mode " + std::to_string(l.mode);
    return l;
}

} // namespace

void Tick() {
    EngineBridge& eb = EngineBridge::Get();
    const double now = EngineBridge::NowMs();
    if (now - s_lastMs < kLookMs) return;
    s_lastMs = now;
    if (eb.WorldEpoch() != s_epoch) { s_epoch = eb.WorldEpoch(); s_last.clear(); s_logs = 0; s_offSinceMs = 0; }
    if (!NetManager::Get().IsActive() || !eb.WorldSettled() || !eb.InMission()) { s_offSinceMs = 0; return; }
    const Look l = See();
    if (l.text != s_last) {
        s_last = l.text;
        if (++s_logs <= kMaxLogs) Log("HudWatchLE2: " + l.text);
    }
    // play, a weapon in hand, no wheel: the game should be showing it
    if (!l.hud || l.mode != 0 || !l.weapon || l.heavy || l.visible) {
        if (l.visible && l.mode == 0) COOP_EXPECT_MSG(true, "V284.hudweapon", "");
        s_offSinceMs = 0;
        return;
    }
    if (s_offSinceMs == 0) { s_offSinceMs = now; return; }
    if (s_offSinceMs > 0 && now - s_offSinceMs >= kOffMs) {
        s_offSinceMs = -1;   // once, until it shows again
        COOP_EXPECT_MSG(false, "V284.hudweapon", "the weapon readout is off for 5 s of play: " + l.text);
    }
}

void Probe() { Log("Probe: hudweapon: " + See().text); }

} // namespace HudWatchLE2
} // namespace ME3Coop
