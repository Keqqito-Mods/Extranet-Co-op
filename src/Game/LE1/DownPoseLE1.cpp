// v0.21.224 (KNOWN_ISSUES: "A downed host stays standing"; "The host revive worked ..., but Shepard doesn't visibly go down on the
// other screens"): ME3 has laid its downed Shepard down since v0.5.0 (SquadRevive, the shared `downedRagdoll` setting, on by default);
// ME1's PortRevive held him at 1 health on his feet.
//
// The game's own way (E:\ME LE 1 Dump\SFXGame.txt #5270 BioPawnBehavior.FeignDeath): FeignDeath(true) ragdolls the pawn
// (InitRagdoll) and counts m_nRemainInRagdoll up; while that counter is above 0, BioPawn.RagdollRecoverTimer (#5816) keeps him down;
// FeignDeath(false) counts it down and the timer stands him up with the game's own get-up. So:
//   * host: while PortRevive has its Shepard down, FeignDeath(true) once; revived: FeignDeath(false). A death (bleed-out, no medi-gel)
//     leaves him lying (the game over runs).
//   * client: while the host's vitals say he is down, the same on our copy of the host's Shepard (PortSquad's mirror), and the host's
//     transforms wait while it lies (PortSquad asks HoldsTransforms; a ragdoll pulled to the host's spot every tick would twitch).
//   * if he is up again by other means while still down (a ragdoll the game had already started, e.g. a Throw, ran its own recovery),
//     he is laid down again once a second with the plain InitRagdoll (FeignDeath again would count twice).
// Our counter is given back on a new world (the pawn is gone), at the session's end and when the setting is turned off.
// v0.21.228 (me1-qa 002698: the body lies drawn on both copies, but the host's own camera stayed at standing height looking ahead,
// so he never saw it; ME1's camera follows the controller's pitch): while the host is down his view eases down to about -38 degrees
// (over ~0.7 s; his look input is locked then) so his body lies in frame, and his own pitch comes back when he gets up.
// v0.21.229 (me1-qa 002700: at -38 degrees the camera, pivoting above him, looked at the grass ahead; only a boot and the rifle at the
// bottom edge): about -66 degrees, and 2 s in the pitch the game holds is logged once (its camera may clamp it).
// v0.21.334 (me1-qa 003905, E3905-1: a co-op player's own squadmate, down, stood upright on its own screen, held at 1 health): the same for the pawn
// a client plays while the host has it down (OwnTick), its view looking down at the body as the host's does.
#include "DownPoseLE1.hpp"

#include <algorithm>
#include <cmath>
#include <string>

#include "Core/Log.hpp"
#include "Network/NetManager.hpp"
#include "GameState.hpp"
#include "PortRevive.hpp"
#include "PortSquad.hpp"
#include "SdkLayout.hpp"

namespace ME3Coop {
namespace DownPoseLE1 {

using namespace Sdk;

namespace {

APawn* s_pawn = nullptr;      // the pawn we laid down (FeignDeath(true) given, not yet taken back)
int32_t s_pawnIndex = -1;     // its GObjects slot (liveness without a dereference)
uint64_t s_epoch = 0;
double s_reLayAtMs = 0;
int s_logs = 0;
APawn* s_own = nullptr;       // v0.21.334: client: our own squadmate, laid down the same way
int32_t s_ownIndex = -1;
double s_ownReLayAtMs = 0;
// host camera while down (v0.21.228)
constexpr int kDownPitch = -12000;  // FRotator units (65536 = 360 degrees): about -66 degrees (v0.21.229; -38 in v0.21.228 showed only a boot)
bool s_camHeld = false, s_camChecked = false;
int s_camOldPitch = 0;
double s_camLastMs = 0, s_camStartMs = 0;

int Signed16(int v) { return ((v + 32768) & 0xFFFF) - 32768; }

void HoldCamera(double now) {
    EngineBridge& eb = EngineBridge::Get();
    UObject* pc = eb.PC();
    if (!pc) return;
    FRotator& r = Field<FRotator>(pc, Actor_Rotation);
    const int cur = Signed16(r.Pitch);
    if (!s_camHeld) {
        s_camHeld = true;
        s_camOldPitch = cur;
        s_camLastMs = now;
        s_camStartMs = now;
        s_camChecked = false;
        if (s_logs++ < 40) Log("DownPose: our view looks down at the body (pitch " + std::to_string(cur) + " -> " + std::to_string(kDownPitch) + ")");
    }
    if (!s_camChecked && now - s_camStartMs > 2000.0) {   // what the game holds 2 s in (its camera may clamp the pitch)
        s_camChecked = true;
        if (s_logs++ < 40) Log("DownPose: 2 s in, our view holds pitch " + std::to_string(cur) + " (wanted " + std::to_string(kDownPitch) + ")");
    }
    const double dt = std::min(0.1, std::max(0.0, (now - s_camLastMs) / 1000.0));
    s_camLastMs = now;
    const int next = cur + static_cast<int>((kDownPitch - cur) * std::min(1.0, dt * 4.0));
    r.Pitch = std::abs(kDownPitch - next) < 40 ? kDownPitch : next;
}

void ReleaseCamera() {
    if (!s_camHeld) return;
    s_camHeld = false;
    if (UObject* pc = EngineBridge::Get().PC()) Field<FRotator>(pc, Actor_Rotation).Pitch = s_camOldPitch;
    if (s_logs++ < 40) Log("DownPose: our view back to its own pitch (" + std::to_string(s_camOldPitch) + ")");
}

UObject* BehaviorOf(APawn* p) {
    EngineBridge& eb = EngineBridge::Get();
    if (!p || !eb.IsLiveObject(p) || !eb.IsA(p, "BioPawn")) return nullptr;
    UObject* beh = Field<UObject*>(p, BioPawn_Behavior);
    return beh && eb.IsLiveObject(beh) && eb.IsA(beh, "BioPawnBehavior") ? beh : nullptr;
}

const char* Who(APawn* p) { return p == s_own ? "our own squadmate" : p == EngineBridge::Get().PlayerPawn() ? "the host's Shepard (ours)" : "our copy of the host's Shepard"; }

void Feign(APawn* p, bool down, const char* why) {
    EngineBridge& eb = EngineBridge::Get();
    UObject* beh = BehaviorOf(p);
    if (!beh) return;
    Parms::FeignDeath f{ down ? 1u : 0u, 0u };
    // v0.21.241 (me1-qa 002952: on a client, FeignDeath(true) on our copy of the host's Shepard, whose Controller still names our
    // PlayerController (Possess leaves it, ARCHITECTURE 5z85), made our PC drive that copy at every down, with no Possess call; the get-ups
    // didn't; PortSquad's v0.21.240 guard took the squadmate back 25-35 ms later): during the call the copy's Controller field is
    // cleared, and put back right after, so the ragdoll never reaches our PC
    UObject* pc = eb.PC();
    UObject*& ctrl = Field<UObject*>(p, Pawn_Controller);
    UObject* keptCtrl = nullptr;
    if (pc && ctrl == pc && p != eb.PlayerPawn()) { keptCtrl = ctrl; ctrl = nullptr; }
    const bool ok = eb.Call(beh, "FeignDeath", "BioPawnBehavior", &f);
    if (keptCtrl) {
        if (!ctrl) ctrl = keptCtrl;
        if (s_logs < 40) Log(std::string("DownPose: ") + eb.NameWithNumber(p) + " names our PlayerController: its Controller field was cleared during FeignDeath(" +
                             (down ? "true" : "false") + ") and put back; we drive " + (eb.PlayerPawn() ? eb.NameWithNumber(eb.PlayerPawn()) : std::string("nobody")) + " after it");
    }
    char line[260];
    snprintf(line, sizeof line, "DownPose: %s %s (%s): FeignDeath(%s) %s; physics %u, remain-in-ragdoll %d", Who(p), down ? "lies down" : "gets up", why,
             down ? "true" : "false", ok ? "called" : "FAILED", Field<uint8_t>(p, Actor_Physics), Field<int32_t>(beh, PawnBehavior_RemainInRagdoll));
    if (s_logs++ < 40) Log(line);
}

void Release(const char* why) {
    if (!s_own) ReleaseCamera();   // v0.21.334: a client's view is held for its own squadmate only
    if (!s_pawn) return;
    APawn* p = s_pawn;
    const bool live = EngineBridge::Get().IsLiveAt(p, s_pawnIndex) && !EngineBridge::Get().IsPendingKill(p);
    s_pawn = nullptr;
    s_pawnIndex = -1;
    if (live) Feign(p, false, why);
}

int32_t SlotOf(APawn* p) {
    const TArray<UObject*>* objs = EngineBridge::Get().GObjects();
    if (!objs || !objs->Data) return -1;
    for (int32_t i = 0; i < objs->Count; ++i) if (objs->Data[i] == p) return i;
    return -1;
}

void ReleaseOwn(const char* why) {
    if (!s_own) return;
    ReleaseCamera();
    APawn* p = s_own;
    if (EngineBridge::Get().IsLiveAt(p, s_ownIndex) && !EngineBridge::Get().IsPendingKill(p)) Feign(p, false, why);
    s_own = nullptr;   // after Feign: its log names the pawn
    s_ownIndex = -1;
}

// v0.21.334: client: the squadmate we play, while the host has it down
void OwnTick(bool setting) {
    EngineBridge& eb = EngineBridge::Get();
    APawn* me = NetManager::Get().IsClient() ? eb.PlayerPawn() : nullptr;
    if (me && (!eb.IsA(me, "BioPawn") || eb.IsA(me, "SFXPawn_Player"))) me = nullptr;
    const bool down = PortSquad::Get().MyDownSeen();
    if (!setting || !down || !me || !eb.InGame() || (s_own && s_own != me)) {
        ReleaseOwn(!setting ? "the setting is off" : !down ? "up again" : "another pawn now");
        return;
    }
    const double now = EngineBridge::NowMs();
    if (!s_own) {
        UObject* beh = BehaviorOf(me);
        if (!beh || (Field<uint32_t>(beh, PawnBehavior_MatineeFlags) & PawnBehavior_bIsFeigningDeath)) return;   // the game's own feign: not ours to end
        s_own = me;
        s_ownIndex = SlotOf(me);
        s_ownReLayAtMs = now + 1000.0;
        Feign(me, true, "the host has it down");
        return;
    }
    HoldCamera(now);
    if (now >= s_ownReLayAtMs && Field<uint8_t>(me, Actor_Physics) != Physics_RigidBody) {   // a recovery the game had already started
        s_ownReLayAtMs = now + 1000.0;
        Parms::BoolReturn r{};
        const bool ok = eb.Call(me, "InitRagdoll", "BioPawn", &r);
        if (s_logs++ < 40) Log(std::string("DownPose: our own squadmate stood up while still down; down again (InitRagdoll ") + (ok && r.ReturnValue ? "ok" : "refused") + ")");
    }
}

} // namespace

void Tick() {
    EngineBridge& eb = EngineBridge::Get();
    NetManager& net = NetManager::Get();
    if (eb.WorldEpoch() != s_epoch) { s_epoch = eb.WorldEpoch(); s_pawn = nullptr; s_pawnIndex = -1; s_own = nullptr; s_ownIndex = -1; s_camHeld = false; }   // that pawn went with its world
    if (!net.IsActive()) { ReleaseOwn("no session"); Release("no session"); return; }
    PortRevive& rv = PortRevive::Get();
    const bool setting = GameState::Get().Settings().downedRagdoll.load();
    OwnTick(setting);
    APawn* target = nullptr;
    bool down = false;
    if (net.IsHost()) { target = eb.PlayerPawn(); down = rv.HostDowned(); }
    else if (net.IsClient()) { target = PortSquad::Get().ShepardMirror(); down = rv.HostDownSeen(); }
    if (!setting || !down || !target || !eb.InGame()) {
        if (s_pawn) {
            // a death leaves him lying: the game over runs, and FeignDeath(false) would stand a dead Shepard up
            const bool dead = net.IsClient() ? rv.HostDiedSeen()
                                             : eb.IsLiveAt(s_pawn, s_pawnIndex) && (eb.IsDead(s_pawn) || eb.GetHealth(s_pawn) <= 0.0f);
            if (dead) { s_pawn = nullptr; s_pawnIndex = -1; if (net.IsHost()) s_camHeld = false; if (s_logs++ < 40) Log("DownPose: Shepard died: he stays lying"); }
            else Release(!setting ? "the setting is off" : !down ? "revived" : "no pawn here now");
        }
        return;
    }
    if (s_pawn && s_pawn != target) Release("another pawn now");
    const double now = EngineBridge::NowMs();
    if (!s_pawn) {
        UObject* beh = BehaviorOf(target);
        if (!beh) return;
        if (Field<uint32_t>(beh, PawnBehavior_MatineeFlags) & PawnBehavior_bIsFeigningDeath) {   // the game's own feign (Kismet): not ours to end
            if (s_logs++ < 40) Log(std::string("DownPose: ") + Who(target) + " already feigns death (the game's): left alone");
            s_pawn = nullptr;
            return;
        }
        Feign(target, true, net.IsHost() ? "down" : "the host is down");
        s_pawn = target;
        s_pawnIndex = SlotOf(target);
        s_reLayAtMs = now + 1000.0;
        return;
    }
    if (net.IsHost()) HoldCamera(now);   // v0.21.228
    // still down: if he is on his feet again (a recovery the game had already started), lay him down again
    if (now >= s_reLayAtMs && Field<uint8_t>(target, Actor_Physics) != Physics_RigidBody) {
        s_reLayAtMs = now + 1000.0;
        Parms::BoolReturn r{};
        // v0.21.241: as in Feign, our PlayerController kept out of the ragdoll's reach
        UObject* pc = eb.PC();
        UObject*& ctrl = Field<UObject*>(target, Pawn_Controller);
        UObject* keptCtrl = (pc && ctrl == pc && target != eb.PlayerPawn()) ? ctrl : nullptr;
        if (keptCtrl) ctrl = nullptr;
        const bool ok = eb.Call(target, "InitRagdoll", "BioPawn", &r);
        if (keptCtrl && !ctrl) ctrl = keptCtrl;
        if (s_logs++ < 40) Log(std::string("DownPose: ") + Who(target) + " stood up while still down; down again (InitRagdoll " + (ok && r.ReturnValue ? "ok" : "refused") + ")");
    }
}

bool HoldsTransforms(const APawn* p) {
    return p && p == s_pawn && NetManager::Get().IsClient() && Field<uint8_t>(const_cast<APawn*>(p), Actor_Physics) == Physics_RigidBody;
}

} // namespace DownPoseLE1
} // namespace ME3Coop
