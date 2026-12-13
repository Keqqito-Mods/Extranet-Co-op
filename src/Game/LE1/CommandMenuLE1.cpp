// v0.20.94 (ME1 QA's 001025): a command-HUD pick on a client.
//
// ME1's squad command menu (LeftShift held, SFXGameModeCommand) sends a pick (a second click on the selected icon; 001029)
// to BioSFHandler_PCHUD.HandleEvent, which passes it to BioSFHandler_HUD.HandleEvent, command 3
// (E:\ME LE 1 Dump\SFXGame.txt #20769): after SiftPlayerSquad, lstArguments[1] names the column (1 = m_nHench1Index,
// 2 = m_nHench2Index, else m_nShepardIndex), lstArguments[0] the slot in that column's m_lstMappablePowersPawn<n>, whose token
// is an index into the pawn's m_oBehavior.m_powers (-1 grenade, -2 heal, -3 weapon power, -4 armor emitter). With
// lstArguments[2] == 0 (or missing) it calls SquadOrderUsePower(nmPower, pawn); with 1 (Shepard's column) it only maps the power
// to the quick key. SquadOrderUsePower is native and called from script, so it never reaches ProcessEvent, and in the combat
// state the cast starts at once (001025: StartPhase 1 of our Garrus 0.1 s after the click). The host never heard of it.
//
// On a client that plays a squadmate, with power hotkeys on (as ME2's PowerWheelRoute):
//   * a pick of one of our own squadmate's powers is asked of the host (PortCombat::RequestPower, as Alt+N), aimed at our
//     pawn's current target when it is a pawn, else the crosshair's; the local order is swallowed (the host's cast reaches
//     us through the snapshots, and no local cast hits the host's copies);
//   * a pick for any other column (our hidden Shepard, the host's squadmates) is swallowed: those pawns are the host's;
//   * medi-gel is asked of the host (v0.21.204, MedigelLE1: one pool, the host's), the HUD's own first-aid command (20) too;
//   * grenades and the other special tokens, and quick-key mappings, run as before.

#include "CommandMenuLE1.hpp"

#include <cctype>
#include <cstdlib>
#include <string>
#include <vector>
#include <windows.h>

#include "Core/Log.hpp"
#include "Network/NetManager.hpp"
#include "GameState.hpp"
#include "HudArcLE1.hpp"
#include "MedigelLE1.hpp"
#include "PortCombat.hpp"
#include "PortSquad.hpp"
#include "SdkLayout.hpp"

namespace ME3Coop {
namespace CommandMenuLE1 {

using namespace Sdk;

const void* g_hudClass = nullptr;
const void* g_pcHudClass = nullptr;

namespace {

int s_logs = 0;
void LogCapped(const std::string& line) {
    ++s_logs;
    if (s_logs <= 20 || s_logs % 25 == 0) Log("CommandMenu: " + line + (s_logs >= 20 ? " (" + std::to_string(s_logs) + " picks)" : std::string()));
}

std::string Arg(const TArrayRaw& args, int i) {
    if (!args.Data || i < 0 || i >= args.Count || args.Count > 16) return std::string();
    const FStringRaw& s = static_cast<const FStringRaw*>(args.Data)[i];
    if (!s.Data || s.Count <= 0 || s.Count > 64 || IsBadReadPtr(s.Data, static_cast<size_t>(s.Count) * sizeof(wchar_t))) return std::string();
    return EngineBridge::FStringToUtf8(s);
}

int ArgInt(const TArrayRaw& args, int i) {   // UnrealScript's int(string): leading digits, else 0
    const std::string a = Arg(args, i);
    return a.empty() ? 0 : static_cast<int>(std::strtol(a.c_str(), nullptr, 10));
}

APawn* MemberAt(UObject* squad, int index) {
    EngineBridge& eb = EngineBridge::Get();
    if (!squad || index < 0 || !eb.IsLiveObject(squad) || !eb.IsA(squad, "BioBaseSquad")) return nullptr;
    auto& arr = Field<TArray<uint8_t>>(squad, BioBaseSquad_Members);
    if (!arr.Data || index >= arr.Count || arr.Count > 16) return nullptr;
    APawn* p = *reinterpret_cast<APawn* const*>(arr.Data + static_cast<size_t>(index) * 0x74 + MemberData_SquadMember);   // stride 0x74 (in game)
    return p && eb.IsLiveObject(p) ? p : nullptr;
}

int PowerIndex(const std::string& name) {
    auto low = [](std::string t) { for (auto& c : t) c = static_cast<char>(std::tolower(static_cast<unsigned char>(c))); return t; };
    const auto& mine = PortCombat::Get().MyPowers();
    for (size_t i = 0; i < mine.size(); ++i) if (low(mine[i]) == low(name)) return static_cast<int>(i);
    return -1;
}

} // namespace

bool AllowHudEvent(UObject* handler, const void* parms) {
    const auto* p = static_cast<const Parms::HudHandleEvent*>(parms);
    if (p) HudArcLE1::OnHudEvent(p->nCommand);   // v0.21.222: 18, the menu fills its columns from an unswapped update; v0.21.223: all logged
    if (!p || (p->nCommand != 3 && p->nCommand != 20)) return true;
    if (p->nCommand == 20) return !MedigelLE1::RequestHeal("the HUD's first aid");   // v0.21.204: a client asks the host
    NetManager& net = NetManager::Get();
    if (!net.IsClient() || !net.IsHandshaken()) return true;
    const bool routePowers = GameState::Get().Settings().powerHotkeys.load();   // off: only medi-gel is ours (v0.21.204)
    APawn* me = PortSquad::Get().PossessedPawn();
    if (!me) return true;   // we play our own Shepard: the game's menu as it is
    EngineBridge& eb = EngineBridge::Get();
    const TArrayRaw& args = p->lstArguments;
    if (args.Count < 2 || ArgInt(args, 0) < 0) return true;   // the script does nothing then
    const int slot = ArgInt(args, 0), column = ArgInt(args, 1);
    const bool order = args.Count < 3 || ArgInt(args, 2) == 0;
    if (!order) return true;   // a quick-key mapping (Shepard's column): no cast
    uint8_t none[8] = {};
    eb.Call(handler, "SiftPlayerSquad", "BioSFHandler_HUD", none);   // the script's first step (it runs again if we let it through)
    const size_t listAt = column == 1 ? Hud_MappablePowersPawn1 : column == 2 ? Hud_MappablePowersPawn2 : Hud_MappablePowersPawn0;
    const size_t indexAt = column == 1 ? Hud_Hench1Index : column == 2 ? Hud_Hench2Index : Hud_ShepardIndex;
    APawn* pawn = MemberAt(Field<UObject*>(handler, Hud_PlayerSquad), Field<int32_t>(handler, indexAt));
    auto& list = Field<TArray<int32_t>>(handler, listAt);
    if (!pawn || !list.Data || slot >= list.Count || list.Count > 64) {
        LogCapped("a pick (column " + std::to_string(column) + ", slot " + std::to_string(slot) + ") with no pawn or power here: let through");
        return true;
    }
    const int token = list.Data[slot];
    if (token == -2) return !MedigelLE1::RequestHeal("a medi-gel pick in the command menu");   // v0.21.204: it heals the squad, whoever's column it is
    if (!routePowers) return true;
    if (pawn != me) {
        LogCapped("a pick for " + eb.NameWithNumber(pawn) + " (column " + std::to_string(column) + "): the host plays that pawn, not ordered here");
        return false;
    }
    if (token < 0) {
        LogCapped(eb.NameWithNumber(me) + "'s pick of special token " + std::to_string(token) + " (-1 grenade, -3/-4 gear powers): run here as before");
        return true;
    }
    std::string power;
    UObject* beh = eb.IsA(me, "BioPawn") ? Field<UObject*>(me, BioPawn_Behavior) : nullptr;
    if (beh && eb.IsLiveObject(beh) && eb.IsA(beh, "BioEpicPawnBehavior")) {
        auto& powers = Field<TArray<UObject*>>(beh, EpicBehavior_Powers);
        if (powers.Data && token < powers.Count && token < 64)
            if (UObject* pw = powers.Data[token]; pw && eb.IsLiveObject(pw)) power = eb.FNameToString(Field<FNameRaw>(pw, Power_nmPower));
    }
    const int idx = power.empty() ? -1 : PortCombat::Get().MyPowers().empty() ? -1 : PowerIndex(power);
    if (idx < 0) {
        LogCapped(eb.NameWithNumber(me) + "'s pick of power token " + std::to_string(token) + " (" + (power.empty() ? "no power" : power) +
                  "): not one of the powers the host casts for us; not ordered here");
        return false;
    }
    APawn* aim = nullptr;   // the game would aim it at our pawn's current target (SquadOrderUsePower has no target parameter)
    if (AActor* t = beh ? Field<AActor*>(beh, Behavior_CurrentTarget) : nullptr;
        t && t != me && eb.IsLiveObject(t) && !eb.IsPendingKill(t) && eb.IsA(t, "Pawn"))
        aim = reinterpret_cast<APawn*>(t);
    PortCombat::Get().RequestPower(idx, aim);   // logs `PortCombat: Alt+N <power>: asked the host`
    LogCapped(eb.NameWithNumber(me) + " picked " + power + " in the command menu" + (aim ? " (its target " + eb.NameWithNumber(aim) + ")" : std::string(" (no target: the crosshair's)")) +
              ": asked the host; our own order not given");
    return false;
}

} // namespace CommandMenuLE1
} // namespace ME3Coop
