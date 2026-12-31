// SoloLE2: ME2's half of the solo test mode (Port/PortSolo).
// Enemies: SFXAI_Core.SelectTarget passes over a pawn whose IsInvisible() is true (SFXGame.txt #12222; native exe+0xaa4d30: BioPawn.bIsStealthed),
// a forced target too. It is the Tactical Cloak's flag (SFXGameEffect_Cloak.OnApplied / DelayedRemoval); its look is the power's own, so
// Shepard stays visible. Those who already have him as their target are asked to choose again, as the cloak does it.
#include "PortGame.hpp"

#include "Core/Log.hpp"
#include "Network/NetManager.hpp"
#include "EngineBridge.hpp"
#include "PortSquad.hpp"
#include "SdkLayout.hpp"

namespace ME3Coop {
using namespace Sdk;

namespace {
bool PlaysJoker() { return PortSquad::Get().HostPlaysJoker(); }

void DropAsTarget(APawn* shep) {
    EngineBridge& eb = EngineBridge::Get();
    int asked = 0;
    for (APawn* p : eb.CollectPawns()) {
        if (p == shep || !eb.IsA(p, "BioPawn") || eb.IsDownOrDead(p)) continue;
        AController* ai = eb.ControllerOf(p);
        if (!ai || !eb.IsLiveObject(ai) || !eb.IsA(ai, "SFXAI_Core") || Field<AActor*>(ai, BioAi_FireTarget) != shep) continue;
        struct { uint32_t ReturnValue; } r{ 0 };
        if (!eb.Call(ai, "SelectTarget", "SFXAI_Core", &r)) continue;
        if (Field<AActor*>(ai, Controller_Focus) == shep) Field<AActor*>(ai, Controller_Focus) = nullptr;
        if (Field<AActor*>(ai, Controller_MoveTarget) == shep) Field<AActor*>(ai, Controller_MoveTarget) = nullptr;
        ++asked;
    }
    static int s_lines = 0;
    if (asked && s_lines < 40) { ++s_lines; Log("SoloLE2: " + std::to_string(asked) + " that had Shepard as their target chose again"); }
}
bool PassiveState(APawn* shep, uint32_t& old) {
    old = 0;   // not a running cloak's flag: put back after its end it would stay for good
    return EngineBridge::Get().IsA(shep, "BioPawn") && !PlaysJoker();
}
void SetPassive(APawn* shep, bool on, uint32_t) {
    uint32_t& f = Field<uint32_t>(shep, BioPawn_FlagsA90);
    if (!on || PlaysJoker()) { f &= ~BioPawn_bIsStealthed; return; }
    f |= BioPawn_bIsStealthed;
    static double s_nextMs = 0;
    const double now = EngineBridge::NowMs();
    if (now < s_nextMs) return;
    s_nextMs = now + 1000.0;
    DropAsTarget(shep);
}
bool LeaveCover(APawn* shep) {
    if (Field<uint8_t>(shep, BioPawn_CoverType) == 0) return false;
    EngineBridge& eb = EngineBridge::Get();
    AController* pc = eb.ControllerOf(shep);
    if (pc && eb.IsLiveObject(pc) && eb.IsA(pc, "BioPlayerController")) eb.Call(pc, "LeaveCover", "BioPlayerController", nullptr);   // its state goes to PlayerWalking too
    return true;
}
float HalfHeight(APawn* shep) {
    UObject* cyl = Field<UObject*>(shep, Pawn_CylinderComponent);
    return cyl ? Field<float>(cyl, CylinderComponent_CollisionHeight) : 90.0f;
}
bool Busy(APawn*, std::string& why) {
    if (!PlaysJoker()) return false;
    why = "you play Joker";
    return true;
}
bool Acting(APawn* shep) {
    EngineBridge& eb = EngineBridge::Get();
    AController* pc = eb.ControllerOf(shep);
    return pc && eb.IsLiveObject(pc) && eb.IsA(pc, "SFXPlayerController") && Field<uint8_t>(pc, PlayerController_CurrentCustomAction) != 0;
}
bool Raise(APawn* p) {   // what Unity does to a downed squadmate: SFXPawn_Henchman.Revive = Resurrect(1.0, false)
    EngineBridge& eb = EngineBridge::Get();
    if (!eb.IsA(p, "SFXPawn_Henchman")) return false;
    Parms::Revive r{ eb.PlayerPawn() };
    return eb.Call(p, "Revive", "SFXPawn_Henchman", &r) && !eb.IsDownOrDead(p);
}
PortGame::SoloSupport MakeSupport() {
    PortGame::SoloSupport s;
    s.passiveState = &PassiveState;
    s.setPassive = &SetPassive;
    s.leaveCover = &LeaveCover;
    s.halfHeight = &HalfHeight;
    s.busy = &Busy;
    s.acting = &Acting;
    s.raise = &Raise;
    return s;
}
const PortGame::SoloSupport kSolo = MakeSupport();
const bool s_registered = (PortGame::RegisterSoloSupport(&kSolo), true);
}
} // namespace ME3Coop
