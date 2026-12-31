// StateNetLE1 (v0.21.167, the 9 Dec automation round; me1-qa's coverage asks 1-5 and its 002071 ask): ME1's own StateNet values beyond the
// shared players, pickups and tags (PortStateNet::RegisterExtra), so a nightly run judges these rows by DIVERGE. Every second, outside
// scenes, for each player as this screen has it (PortSquad::PawnForSlot; n = slot + 1):
//   player<n> Cover   a = 0 none, 1 standing cover, 2 low cover; b = the cover action (lean, pop-up, blind fire)   (D.4/D.6/D5)
//   player<n> Crouch  a = crouched 0/1 (low cover counts as crouched)                                             (F5)
//   (v0.21.168: cover action 10, PeekRight, reports as 0: a copy shows its player's action 0 as 10)
//   player<n> Anim    a = 1 an anim tree is on the mesh (0 = none: a bind pose / T-pose), b = in a matinee 0/1,
//                     c = the behaviour's action state (1 = combat stance)                                        (C.1, D.1, J3)
//   drawn.player<n>   Custom a = the weapon is drawn (the equipment's quick slot active) 0/1                      (K3/J3; me1-qa 002071)
//   yaw.player<n>     Custom a = yaw in whole degrees 0..359                                                      (J2)
//   pitch.player<n>   Custom a = aim pitch in whole degrees, -60..60: our own pawn's view, a copy's aim direction  (K2)
//   credits           Custom a = the party's credits (the host's are everyone's)                                 (B.5, C.2)
//   firing.player<n>  Custom a = firing 0/1: our own pawn a shot of its own in the last 1.5 s (the held weapon's count, as PortFx
//                     sends them), a copy its replayed fire (ShotFxLE1, on from the first replayed shot, off 1.5 s after the last);
//                     a hold of 5 s+ that the other screen doesn't show diverges (D.1). v0.21.262 (me1-qa 003171): not bFire, which
//                     stays 1 through an overheat and a probe hold that fires nothing
//   mesh.player<n>    Custom (text) = the body mesh's name (SkeletalMeshComponent.SkeletalMesh): an armour change (I.1)
//   (v0.21.261, DECISIONS 075d5570: the coverage rows still waiting on a field)
// StateNet compares Custom values exactly, but a copy's yaw and pitch trail its sender's. So yaw and pitch go out with a tolerance:
// a client whose own value is within 30 (yaw) / 15 (pitch) degrees of the host's newest reports the host's (see Tolerant); only a real
// difference diverges, and its line shows both numbers. Not while the pawn rides a vehicle, is down or a scene plays here.
#include <cmath>
#include <cstdlib>
#include <string>
#include <unordered_map>

#include "EngineBridge.hpp"
#include "Network/NetManager.hpp"
#include "Network/NetTransport.hpp"
#include "Network/PacketDefs.hpp"
#include "PortGame.hpp"
#include "PortFx.hpp"
#include "PortSquad.hpp"
#include "PortStateNet.hpp"
#include "StateNet.hpp"
#include "SdkLayout.hpp"

namespace ME3Coop {
namespace ShotFxLE1 { bool IsFiring(const APawn* pawn); }   // v0.21.261
namespace StateNetLE1 {
using namespace Sdk;
namespace {

int32_t AngleDist(int32_t a, int32_t b, bool wrap) {
    int32_t d = std::abs(a - b);
    if (wrap) d = std::min(d, 360 - d);
    return d;
}
// v0.21.200 (me1-qa 002373: 'DIVERGE yaw.player2 host=94 client=91' for 15 s): both sides took the other's last value when it was near, so
// two near values could swap for as long as nobody turned. The host now reports its own value, changed only once it has moved by more
// than tol / 2; a client takes the host's when its own is within tol plus that half.
int32_t Tolerant(const std::string& name, int32_t v, int32_t tol, bool wrap) {
    if (NetManager::Get().IsClient()) {
        int32_t pv[3] = {};
        return StateNet::PeerValue(kSlotHost, name, StateNet::Field::Custom, pv) && AngleDist(pv[0], v, wrap) <= tol + tol / 2 ? pv[0] : v;
    }
    static std::unordered_map<std::string, int32_t> s_sent;
    const auto it = s_sent.emplace(name, v).first;
    if (AngleDist(it->second, v, wrap) > tol / 2) it->second = v;
    return it->second;
}
UObject* PartyInventory() {
    EngineBridge& eb = EngineBridge::Get();
    UObject* wi = eb.WorldInfo();
    UObject* squad = (wi && eb.IsA(wi, "BioWorldInfo")) ? Field<UObject*>(wi, BioWorldInfo_PlayerSquad) : nullptr;
    if (!squad || !eb.IsLiveObject(squad) || !eb.IsA(squad, "BioPlayerSquad")) return nullptr;
    Parms::ObjectReturn r{ nullptr };
    eb.Call(squad, "GetInventory", "BioPlayerSquad", &r);
    UObject* inv = static_cast<UObject*>(r.ReturnValue);
    return inv && eb.IsLiveObject(inv) && eb.IsA(inv, "BioInventory") ? inv : nullptr;
}

// v0.21.262: our own pawn's last real shot, sampled every tick from the game's own shot count (PortGame::ShotSupport, ShotFxLE1)
double s_ownShotMs = -1e9;
void SampleOwnShots(double now) {
    static APawn* s_pawn = nullptr;
    static UObject* s_weapon = nullptr;
    static int32_t s_last = 0;
    const PortGame::ShotSupport* ss = PortGame::GetShotSupport();
    APawn* own = EngineBridge::Get().PlayerPawn();
    if (NetManager::Get().IsClient()) own = PortSquad::Get().PossessedPawn();
    if (!ss || !ss->count || !own) { s_pawn = nullptr; return; }
    UObject* weapon = nullptr;
    const int32_t count = ss->count(own, &weapon);
    if (own != s_pawn || weapon != s_weapon || count < 0) { s_pawn = own; s_weapon = weapon; s_last = count < 0 ? 0 : count; return; }
    if (count > s_last || (count < s_last && count > 0)) s_ownShotMs = now;   // a drop to 0 is FireOn's reset, not a shot
    s_last = count;
}

void Report() {
    EngineBridge& eb = EngineBridge::Get();
    NetManager& net = NetManager::Get();
    static double s_nextMs = 0;
    const double now = EngineBridge::NowMs();
    if (net.IsActive()) SampleOwnShots(now);
    if (now < s_nextMs || !net.IsActive()) return;
    s_nextMs = now + 1000.0;
    if (!eb.WorldSettled()) return;
    // v0.21.365 (me1-qa 004225: a false DIVERGE credits 90/0: the award came 0.5 s before a scene, and our last report stayed at 0): in scenes too
    if (UObject* inv = PartyInventory()) StateNet::Report("credits", StateNet::Field::Custom, Field<int32_t>(inv, Inventory_Credits));
    if (PortStateNet::SceneHere()) return;
    APawn* own = eb.PlayerPawn();
    UObject* pc = eb.PC();
    for (uint8_t slot = 0; slot < kMaxPlayers; ++slot) {
        if (net.IsHost() && slot != 0 && !net.IsSlotReady(slot)) continue;
        // a client in a hub: the host body stands in for the host (PortStateNet compares its place); it has no cover, anim or gun of
        // its own, and our own Shepard hides, so the host's values here aren't reported
        if (APawn* body = slot == 0 && net.IsClient() ? PortGame::HostBody() : nullptr) {
            // v0.21.406 (RUNT 004577: a false DIVERGE yaw.player1 270/90, our value from before the body stood): it does turn with the host
            const int32_t by = static_cast<int32_t>(std::lround((Field<FRotator>(body, Actor_Rotation).Yaw & 0xFFFF) * 360.0 / 65536.0)) % 360;
            StateNet::Report("yaw.player1", StateNet::Field::Custom, Tolerant("yaw.player1", by, 20, true));
            continue;
        }
        APawn* p = PortSquad::Get().PawnForSlot(slot);
        if (!p || !eb.IsLiveObject(p) || eb.IsPendingKill(p) || !eb.IsA(p, "BioPawn") || eb.IsA(p, "BioVehicleBase") || eb.IsDownOrDead(p)) continue;
        const std::string n = std::to_string(slot + 1);
        const std::string name = "player" + n;
        // cover and crouch
        const uint8_t state = Field<uint8_t>(p, BioPawn_CoverState), type = Field<uint8_t>(p, BioPawn_CoverType);
        // v0.21.168 (me1-qa 002107, n10: 'player1 cover host=2,0,0 client=2,10,0' and 'player1 crouch host=1 client=0' through each low
        // cover stay): both are CoverLE1's choices for a copy, not a gap. Its SyncPose holds action 0 as 10 (PeekSide: the game's idle in
        // cover; 0 faced the wall, v0.20.142), and a copy whose tree poses low cover isn't crouched (v0.21.14). So action 10 reports as 0
        // on every screen, and low cover counts as crouched.
        const bool crouched = (Field<uint32_t>(p, Pawn_CrouchFlags) & Pawn_bIsCrouched) != 0;
        const bool low = state && (crouched || type >= 2);
        const uint8_t action = Field<uint8_t>(p, BioPawn_CoverAction);
        StateNet::Report(name, StateNet::Field::Cover, state ? (low ? 2 : 1) : 0, state && action != 10 ? action : 0);
        StateNet::Report(name, StateNet::Field::Crouch, (crouched || low) ? 1 : 0);
        // anim: tree, matinee, action state; the weapon drawn
        UObject* mesh = Field<UObject*>(p, Pawn_Mesh);
        const bool tree = mesh && eb.IsLiveObject(mesh) && eb.IsA(mesh, "SkeletalMeshComponent") && Field<UObject*>(mesh, SkelMeshComp_Animations);
        UObject* beh = Field<UObject*>(p, BioPawn_Behavior);
        if (beh && (!eb.IsLiveObject(beh) || !eb.IsA(beh, "BioPawnBehavior"))) beh = nullptr;
        if (beh) {
            const bool matinee = (Field<uint32_t>(beh, PawnBehavior_MatineeFlags) & PawnBehavior_bInMatinee) != 0;
            StateNet::Report(name, StateNet::Field::Anim, tree ? 1 : 0, matinee ? 1 : 0, Field<uint8_t>(beh, PawnBehavior_ActionState));
            UObject* equip = Field<UObject*>(beh, PawnBehavior_Equipment);
            if (equip && eb.IsLiveObject(equip) && eb.IsA(equip, "BioEquipment"))
                StateNet::Report("drawn." + name, StateNet::Field::Custom, (Field<uint32_t>(equip, Equipment_Flags) & Equipment_bQuickSlotActive) ? 1 : 0);
        }
        // v0.21.261: firing and the body mesh
        {
            bool firing = ShotFxLE1::IsFiring(p);
            if (p == own) firing = now - s_ownShotMs < 1500.0;
            StateNet::Report("firing." + name, StateNet::Field::Custom, firing ? 1 : 0);
            UObject* skel = mesh && eb.IsLiveObject(mesh) && eb.IsA(mesh, "SkeletalMeshComponent") ? Field<UObject*>(mesh, SkelMeshComp_SkeletalMesh) : nullptr;
            if (skel && eb.IsLiveObject(skel)) StateNet::ReportText("mesh." + name, StateNet::Field::Custom, eb.Name(skel));
        }
        // yaw and pitch, with a tolerance
        const int32_t yaw = static_cast<int32_t>(std::lround((Field<FRotator>(p, Actor_Rotation).Yaw & 0xFFFF) * 360.0 / 65536.0)) % 360;
        StateNet::Report("yaw." + name, StateNet::Field::Custom, Tolerant("yaw." + name, yaw, 20, true));
        double pitchDeg;
        if (p == own && pc) pitchDeg = static_cast<int16_t>(Field<FRotator>(pc, Actor_Rotation).Pitch & 0xFFFF) * 180.0 / 32768.0;
        else pitchDeg = std::asin(std::fmax(-1.0, std::fmin(1.0, static_cast<double>(Field<FVector>(p, BioPawn_AimDirection).Z)))) * 180.0 / 3.14159265358979;
        const int32_t pitch = static_cast<int32_t>(std::lround(std::fmax(-60.0, std::fmin(60.0, pitchDeg))));
        StateNet::Report("pitch." + name, StateNet::Field::Custom, Tolerant("pitch." + name, pitch, 10, false));
    }
}
const bool s_registered = (PortStateNet::RegisterExtra(&Report), true);

} // namespace
} // namespace StateNetLE1
} // namespace ME3Coop
