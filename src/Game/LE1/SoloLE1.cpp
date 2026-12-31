// SoloLE1: ME1's half of the solo test mode (Port/PortSolo).
// Enemies: BioBaseSquad.CalculateThreat and BioAI_Core.IsAttackTargetValid both ask IsBioPawnHostile, which refuses a pawn whose behavior has
// m_bCombatTargetableOverride set and m_bCombatTargetable not (SFXGame.txt #2693, #2698, #2726, #7082): such a pawn is never picked, and an
// enemy that has it as its target lets go.
#include "PortGame.hpp"
#include "Core/Log.hpp"

#include "EngineBridge.hpp"
#include "SdkLayout.hpp"

namespace ME3Coop {
using namespace Sdk;

namespace {
constexpr uint32_t kPassiveBits = Behavior_bCombatTargetable | Behavior_bCombatTargetableOverride;

UObject* BehaviorOfPawn(APawn* p) {
    EngineBridge& eb = EngineBridge::Get();
    UObject* beh = Field<UObject*>(p, BioPawn_Behavior);
    return beh && eb.IsLiveObject(beh) && eb.IsA(beh, "BioActorBehavior") ? beh : nullptr;
}
bool PassiveState(APawn* shep, uint32_t& old) {
    UObject* beh = BehaviorOfPawn(shep);
    if (!beh) return false;
    old = Field<uint32_t>(beh, Behavior_Flags274) & kPassiveBits;
    return true;
}
void SetPassive(APawn* shep, bool on, uint32_t old) {
    if (UObject* beh = BehaviorOfPawn(shep)) {
        uint32_t& f = Field<uint32_t>(beh, Behavior_Flags274);
        f = (f & ~kPassiveBits) | (on ? Behavior_bCombatTargetableOverride : old);
    }
}
bool LeaveCover(APawn* shep) {
    if (Field<uint8_t>(shep, BioPawn_CoverState) == 0) return false;
    EngineBridge::Get().Call(shep, "LeaveCover", "BioPawn", nullptr);
    return true;
}
float HalfHeight(APawn* shep) {
    UObject* cyl = Field<UObject*>(shep, Pawn_CylinderComponent);
    return cyl ? Field<float>(cyl, CylinderComponent_CollisionHeight) : 90.0f;
}
// What Unity does to a dead squad member (Stage1Probe::Unity), with full health
bool Raise(APawn* p) {
    EngineBridge& eb = EngineBridge::Get();
    if (!eb.IsA(p, "BioPawn")) return false;
    Parms::Resurrect rr{ 1.0f, 0, 0 };
    return eb.Call(p, "Resurrect", "BioPawn", &rr) && rr.ReturnValue != 0;
}
// PortSelfUp (D35): what gets a dead squad member up in ME1 is a power of Shepard's: Unity (BioUnityScript.OnImpact #1462: m_HealthPercent), or a
// squad heal whose m_RezHealthPct is above 0 (BioHealSquadScript.OnImpact #863; it needs a medi-gel). Neither looks at the distance
bool HostCanRaise(APawn* shep, std::string& whyNot) {
    static double s_atMs = -1e12;
    static bool s_can = true;
    static std::string s_why;
    static APawn* s_of = nullptr;
    const double now = EngineBridge::NowMs();
    static double s_askedMs = -1e12;
    static std::string s_told;
    if (now - s_askedMs > 3000.0) s_told.clear();   // asked every tick while somebody is down: a new one is told again
    s_askedMs = now;
    if (shep != s_of || now - s_atMs > 500.0) {
        s_atMs = now;
        s_of = shep;
        s_can = false;
        s_why = "Shepard has no power that gets a squadmate up";
        EngineBridge& eb = EngineBridge::Get();
        UObject* beh = eb.IsA(shep, "BioPawn") ? BehaviorOfPawn(shep) : nullptr;
        FNameRaw unity{}, rez{};
        const bool haveUnity = eb.FindName("m_HealthPercent", unity), haveRez = eb.FindName("m_RezHealthPct", rez);
        if (!beh || !eb.IsA(beh, "BioEpicPawnBehavior")) {
            if (s_told != "?") { s_told = "?"; Log("PortSelfUp: Shepard's powers can't be read (" + eb.NameWithNumber(shep) + "): the normal rule, no 15 s"); }
            s_can = true; whyNot.clear(); return true;
        }   // not known: the normal rule
        auto& powers = Field<TArray<UObject*>>(beh, EpicBehavior_Powers);
        for (int i = 0; powers.Data && i < powers.Count && i < 32 && !s_can; ++i) {
            UObject* pw = powers.Data[i];
            if (!pw || !eb.IsLiveObject(pw) || !eb.IsA(pw, "BioPower") || Field<int32_t>(pw, Power_Enabled) <= 0) continue;
            Parms::PowerParameter u{ unity, 0.0f }, z{ rez, 0.0f };
            const bool isUnity = haveUnity && eb.Call(pw, "GetParameter", "BioPower", &u) && u.ReturnValue > 0.0f;
            const bool isRez = haveRez && eb.Call(pw, "GetParameter", "BioPower", &z) && z.ReturnValue > 0.0f;
            if (!isUnity && !isRez) continue;
            const float left = Field<float>(pw, Power_CooldownRemaining);
            const std::string name = eb.FNameToString(Field<FNameRaw>(pw, Power_nmPower));
            if (left > 15.0f) s_why = name + " recharges for " + std::to_string(static_cast<int>(left)) + " s more";
            else if (!isUnity && PortGame::SquadMedigel() < 1.0f) s_why = "no medi-gel for " + name;
            else {
                s_can = true;
                if (s_told != name) {   // me1-qa RUNT 004671: 61 s down and no word why
                    s_told = name;
                    char b[200];
                    snprintf(b, sizeof b, "PortSelfUp: a squadmate is down and Shepard can get it up with %s (%s, %.2f of its health; recharge %.1f s, medi-gel %.0f): no 15 s",
                             name.c_str(), isUnity ? "as Unity does" : "first aid, a medi-gel", isUnity ? u.ReturnValue : z.ReturnValue, left, PortGame::SquadMedigel());
                    Log(b);
                }
            }
        }
    }
    if (!s_can) whyNot = s_why;
    return s_can;
}
PortGame::SoloSupport MakeSupport() {
    PortGame::SoloSupport s;
    s.passiveState = &PassiveState;
    s.setPassive = &SetPassive;
    s.leaveCover = &LeaveCover;
    s.halfHeight = &HalfHeight;
    s.hostCanRaise = &HostCanRaise;
    s.raise = &Raise;
    return s;
}
const PortGame::SoloSupport kSolo = MakeSupport();
const bool s_registered = (PortGame::RegisterSoloSupport(&kSolo), true);
}
} // namespace ME3Coop
