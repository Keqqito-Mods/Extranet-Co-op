// v0.20.61 (ME1 review O3: other players' cover isn't shown in ME1). Before any sync, a probe: does a puppet copy take a cover
// pose from ABioPawn's cover bytes (eCoverState, CoverType, CoverAction; the native anim nodes BioAnimNodeCover2Type / Cover2Actions
// presumably read them), and which values does a real cover give? (ME3's cover on copies, v0.10.0 6.2, set SetCoverType /
// SetCoverAction from flags; ME1's BioPawn has SetCoverAction (native) and a plain CoverType byte.)
//   cover watch <pawn> [s]                  every tick, the pawn's cover bytes, logged when they change (default 30 s)
//   cover set <pawn> <state> <type> <action> [s]   write them every tick (default 10 s), SetCoverAction once; then it is let go
//   cover off
//   cover crouch <pawn> on|off          v0.20.63: BioPawn.SetShouldCrouch on it (bCanCrouch first)
// <pawn>: Stage1Probe::FindPawn's names (player, shepard, a tag, a squad name, hostbody).

#include <cmath>
#include "CoverLE1.hpp"

#include <windows.h>   // v0.21.159: GetAsyncKeyState, GetForegroundWindow (the goto watch)
#include <algorithm>
#include <vector>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <sstream>
#include <string>

#include "Core/Log.hpp"
#include "Network/PacketDefs.hpp"
#include "EngineBridge.hpp"
#include "SdkLayout.hpp"
#include "AnimRefLE1.hpp"
#include "PortGame.hpp"
#include "Stage1Probe.hpp"

#include <unordered_map>
#include <atomic>
#include <MinHook.h>

namespace ME3Coop {
extern int g_le1BodyMoveBits;   // EngineBridgeGame.cpp (probe bodymove)
namespace CoverLE1 {

using namespace Sdk;

namespace {
APawn* s_watch = nullptr;
double s_watchUntilMs = 0;
std::string s_last;
APawn* s_set = nullptr;
double s_setUntilMs = 0, s_setStartMs = 0;
uint8_t s_state = 0, s_type = 0, s_action = 0;
bool s_setChecked = false;
uint64_t s_epoch = 0;
// v0.21.158 (D5): the goto watch (GotoWatchTick, below the probe)
struct GotoWatch { APawn* pawn = nullptr; double startMs = 0; double movingMs = -1; int slotYaw = 0; FVector where{}; bool done = false;
                   // v0.21.159 (002034: every miss had 'move -16384', velocity 1-5): the input over the watch, per tick
                   int ticks = 0, wDown = 0, front = 0, fwdTicks = 0; float baseYMax = 0, strafeMin = 0, strafeMax = 0, joyUpMax = 0;
                   bool everMoved = false;
                   FVector placed{}; bool placedChecked = false; };   // v0.21.162: where SetLocation put it, checked at 0.5 s
GotoWatch s_gw;

std::string Bytes(APawn* p) {
    EngineBridge& eb = EngineBridge::Get();
    UObject* beh = Field<UObject*>(p, BioPawn_Behavior);
    const int action = beh && eb.IsA(beh, "BioPawnBehavior") ? Field<uint8_t>(beh, PawnBehavior_ActionState) : -1;
    char b[300];
    snprintf(b, sizeof b, "bInCover %d, eCoverState %u, CoverType %u, CoverAction %u, lean %u (desired %u), lean bias %u, move dir %u; action state %d, physics %u, crouch bits 0x%02X",
             (Field<uint32_t>(p, BioPawn_CoverFlags) & BioPawn_bInCover) ? 1 : 0, Field<uint8_t>(p, BioPawn_CoverState), Field<uint8_t>(p, BioPawn_CoverType), Field<uint8_t>(p, BioPawn_CoverAction),
             Field<uint8_t>(p, BioPawn_LeanAnimState), Field<uint8_t>(p, BioPawn_DesiredLeanState), Field<uint8_t>(p, BioPawn_CoverLeanBias),
             Field<uint8_t>(p, BioPawn_CoverMoveDirection), action, Field<uint8_t>(p, Actor_Physics), Field<uint32_t>(p, Pawn_CrouchFlags) & 0x58u);
    return b;
}
bool Live(APawn* p) {
    EngineBridge& eb = EngineBridge::Get();
    return p && eb.IsLiveObject(p) && !eb.IsPendingKill(p) && eb.IsA(p, "BioPawn") && eb.WorldEpoch() == s_epoch;
}
// v0.20.63 (000849/000850: six cover byte sets left the copy upright; its anim tree doesn't read them). ME1's AI crouches at low
// cover (BioSeqData_UseCover.GetCrouchByCoverType: every slot type but none/standing), so a copy shows another player's low cover
// and crouch as a crouch: the sender's InCover / Crouched flags (PawnTransformPacket.movementFlags), the copy's
// BioPawn.SetShouldCrouch (-> Pawn.ShouldCrouch), with bCanCrouch on first. A crouch the copy's game drops is asked again 1 s later.
uint16_t CoverFlags(APawn* p) {
    EngineBridge& eb = EngineBridge::Get();
    if (!p || !eb.IsA(p, "BioPawn")) return 0;
    uint16_t f = 0;
    const uint8_t state = Field<uint8_t>(p, BioPawn_CoverState), type = Field<uint8_t>(p, BioPawn_CoverType);
    if (state != 0) f |= MovementFlags::InCover;
    if ((Field<uint32_t>(p, Pawn_CrouchFlags) & Pawn_bIsCrouched) || (state != 0 && type >= 2)) f |= MovementFlags::Crouched;
    // v0.20.141 (protocol 509, agreed with me2-code): the sender's own ECoverAction in bits 10-13 while in cover
    const uint8_t action = Field<uint8_t>(p, BioPawn_CoverAction);
    if (state != 0 && action < 14) f |= static_cast<uint16_t>(action << MovementFlags::CoverActionShift) & MovementFlags::CoverActionMask;
    return f;
}
void SyncPose(APawn* copy, uint16_t flags);   // below (the copy's cover anim nodes)
void HoldTwitch(APawn* copy);                  // v0.21.50, below
void HoldAim(APawn* copy);                     // v0.21.51, below
void HoldAmbient(APawn* copy);                 // v0.21.97, below
void EdgeApply(APawn* p, bool want);           // v0.21.107, below
bool InCoverNow(APawn* p);
bool EdgeIsOn();
bool BlendIsOn();                              // v0.21.111, below
void FollowBlends(APawn* copy);                // v0.21.108, below
bool TreePosesCover(APawn* copy);              // below: v0.21.14, its tree has Shepard's BioAnimNodeCover2Type
bool CopyPoseIn(APawn* copy);                  // below: v0.21.21, SyncPose has the copy in cover now
bool s_poseSync = true;
double s_aimLogAtMs = 0;                      // v0.21.287: when the probe aim logs the zoom state
double s_aimUntilMs = 0;                      // v0.21.15: probe `cover aim <s>`                       // probe `cover sync on|off`
struct CopyCrouch { bool want = false; double askedMs = 0; bool treePosed = false; double coverSeenMs = 0; double lastInCoverMs = 0;
                    double changedMs = 0; };   // v0.21.166: the last crouch/stand change (F5's check)
constexpr float kCoverEnterSpeed = 120.0f;     // v0.21.21: u/s; a walk is ~200, a run ~400
constexpr double kCoverEnterMaxMs = 2000.0;   // v0.21.22 (001439: 0.8 s ran out 0.13 s before a 6 m run-in arrived)
std::unordered_map<APawn*, CopyCrouch> s_copies;
int s_crouchLogs = 0;
bool Crouch(APawn* p, bool on, std::string* how) {
    EngineBridge& eb = EngineBridge::Get();
    uint32_t& bits = Field<uint32_t>(p, Pawn_CrouchFlags);
    const uint32_t before = bits;
    if (on) bits |= Pawn_bCanCrouch;
    Parms::BoolReturn c{ on ? 1u : 0u };   // ABioPawn_eventSetShouldCrouch_Parms: bCrouch (4 bytes)
    const bool ok = eb.Call(p, "SetShouldCrouch", "BioPawn", &c);
    if (how) {
        char b[160];
        snprintf(b, sizeof b, "SetShouldCrouch(%s) %s; bits before 0x%02X (wants %d, crouched %d, can %d), after 0x%02X", on ? "true" : "false",
                 ok ? "called" : "FAILED", before & 0x58u, (before & Pawn_bWantsToCrouch) ? 1 : 0, (before & Pawn_bIsCrouched) ? 1 : 0,
                 (before & Pawn_bCanCrouch) ? 1 : 0, bits & 0x58u);
        *how = b;
    }
    return ok;
}
void ApplyCover(APawn* copy, uint16_t flags) {
    EngineBridge& eb = EngineBridge::Get();
    if (!copy || !eb.IsA(copy, "BioPawn")) return;
    if (!eb.IsDownOrDead(copy)) { HoldTwitch(copy); HoldAim(copy); HoldAmbient(copy); }   // v0.21.50/51 (L3), v0.21.97 (J2)
    EdgeApply(copy, EdgeIsOn() && !eb.IsA(copy, "SFXPawn_Player") && InCoverNow(copy));   // v0.21.107 (D6): our edge for a copy in cover
    if (!eb.IsA(copy, "SFXPawn_Player")) FollowBlends(copy);   // v0.21.108 (D6 experiment, probe cover blend on)
    // v0.21.21 (the user's second fix queue item 8, the 13-14 Nov session's D5: "squadmates slide into cover instead of walking"):
    // the sender's game is in cover as soon as it starts its move into it, so the copy took the cover pose while it still
    // travelled there. While the copy still moves faster than kCoverEnterSpeed, its cover is held off (kCoverEnterMaxMs at most),
    // so it runs to the spot first.
    {
        CopyCrouch& ce = s_copies[copy];
        const bool wantIn = (flags & MovementFlags::InCover) != 0;
        const double t = EngineBridge::NowMs();
        if (!wantIn) ce.coverSeenMs = 0;
        else {
            if (ce.coverSeenMs <= 0) ce.coverSeenMs = t;
            const FVector v = eb.Velocity(copy);
            const bool posed = CopyPoseIn(copy);
            if (!posed && v.Size2D() > kCoverEnterSpeed && t - ce.coverSeenMs < kCoverEnterMaxMs)
                flags = static_cast<uint16_t>(flags & ~(MovementFlags::InCover | MovementFlags::Crouched | MovementFlags::CoverActionMask));
        }
    }
    SyncPose(copy, eb.IsDownOrDead(copy) ? 0 : flags);   // v0.20.141: a downed copy leaves its cover pose
    if (eb.IsDownOrDead(copy)) return;
    bool want = (flags & MovementFlags::Crouched) != 0;
    CopyCrouch& cc = s_copies[copy];
    // v0.21.120 (001763: v0.21.119's guard missed 2 of 3 exits: the low-cover branch below returns before it, so the time was never
    // stamped in cover): the last time its player's flags said InCover, stamped before anything returns
    if (flags & MovementFlags::InCover) cc.lastInCoverMs = EngineBridge::NowMs();
    // v0.21.14 (me1-qa 001416, E2113-4: the host's Shepard copy in low cover lost its crouch every second, 50-150 ms after each
    // SetShouldCrouch, 34 times in 35 s, while stills showed it kneeling): a copy whose tree poses cover itself (Shepard's
    // BioAnimNodeCover2Type, held on Low by SyncPose) isn't asked to crouch in cover; each ask and drop changed its collision height
    if ((flags & MovementFlags::InCover) && want) {
        if (TreePosesCover(copy)) {
            if (!cc.treePosed && s_crouchLogs < 40 && ++s_crouchLogs)
                Log("CoverLE1: " + eb.NameWithNumber(copy) + "'s low cover is posed by its cover tree (Cover2Type Low); no crouch asked");
            cc.treePosed = true;
            want = false;
            if (!cc.want) return;   // nothing of ours to undo
        }
    } else {
        cc.treePosed = false;
    }
    const bool is = (Field<uint32_t>(copy, Pawn_CrouchFlags) & Pawn_bIsCrouched) != 0;
    const double now = EngineBridge::NowMs();
    // v0.21.119 (F5, the 23 Nov drone fight: on Player 2's screen the host's Shepard crouched and stood up every 1-2 s in low cover on
    // uneven ground; me1-qa 001761: the host's own bits hold steady, but its crouched bit lingers ~20 ms after a cover exit (and an
    // aimback clears bInCover while it stays crouched), so our follow crouched the copy and stood it up 68 ms later): for 0.7 s after
    // its player's flags last said InCover, a crouched bit doesn't start a crouch on the copy (a crouch that lasts goes through after)
    if (!(flags & MovementFlags::InCover) && want && !cc.want && cc.lastInCoverMs > 0 && now - cc.lastInCoverMs < 700.0) want = false;
    if (want == cc.want && (is == want || now - cc.askedMs < 1000.0)) return;
    const bool changed = want != cc.want;
    // v0.21.166 (automation item 5, the v0.21.119/120 F5 fix): no crouch flicker: a copy's crouch or stand never undoes the change before it
    // within 0.5 s (the bug stood the copy up 68 ms after crouching it)
    if (changed) {
        COOP_EXPECT_MSG(cc.changedMs <= 0 || now - cc.changedMs >= 500.0, "F5.crouchflicker",
                        eb.NameWithNumber(copy) + (want ? " crouched " : " stood up ") + std::to_string(static_cast<int>(now - cc.changedMs)) + " ms after the change before");
        cc.changedMs = now;
    }
    cc.want = want;
    cc.askedMs = now;
    std::string how;
    Crouch(copy, want, &how);
    if (s_crouchLogs < 40 && ++s_crouchLogs)
        Log("CoverLE1: " + eb.NameWithNumber(copy) + (changed ? (want ? " crouches (its player's " + std::string((flags & MovementFlags::InCover) ? "low cover" : "crouch") + ")"
                                                                     : (cc.lastInCoverMs > 0 && now - cc.lastInCoverMs < 2000.0 ? " stands up (its player left cover)" : " stands up (its player stands)"))
                                                          : std::string(want ? " lost its crouch; asked again (its player still crouches)" : " follows its player standing (the copy had been crouched here)"))
                                                          + ": " + how);
}
const PortGame::CoverSupport kCoverSupportLE1{ &CoverFlags, &ApplyCover };
const bool s_coverRegistered = (PortGame::RegisterCoverSupport(&kCoverSupportLE1), true);

void Write(APawn* p) {
    // v0.20.138: bInCover too (BioPawn.IsInCover; 000849/000850's byte sets left it off)
    if (s_state) Field<uint32_t>(p, BioPawn_CoverFlags) |= BioPawn_bInCover; else Field<uint32_t>(p, BioPawn_CoverFlags) &= ~BioPawn_bInCover;
    Field<uint8_t>(p, BioPawn_CoverState) = s_state;
    Field<uint8_t>(p, BioPawn_CoverType) = s_type;
    Field<uint8_t>(p, BioPawn_CoverAction) = s_action;
}

// v0.20.139 (001289: a copy's 'CoverSwitch' (BioAnimNodeCover2Type) stays on Not In Cover with the cover bytes set): probe
// `cover pose <pawn> <node> <child> [s]` holds a named node of the pawn's anim tree on a child every tick
APawn* s_pose = nullptr;
std::string s_poseNode;
int s_poseChild = 0;
double s_poseUntilMs = 0;
UObject* s_poseNodeObj = nullptr;
AnimRefLE1::NodeId s_poseNodeId;
int s_poseLogs = 0;
UObject* FindAnimNode(APawn* p, const std::string& name) {
    EngineBridge& eb = EngineBridge::Get();
    UObject* mesh = Field<UObject*>(p, Pawn_Mesh);
    UObject* root = (mesh && eb.IsLiveObject(mesh) && eb.IsA(mesh, "SkeletalMeshComponent")) ? Field<UObject*>(mesh, SkelMeshComp_Animations) : nullptr;
    std::vector<UObject*> stack{ root }, seen;
    while (!stack.empty() && seen.size() < 600) {
        UObject* n = stack.back(); stack.pop_back();
        if (!n || !eb.IsLiveObject(n) || std::find(seen.begin(), seen.end(), n) != seen.end()) continue;
        seen.push_back(n);
        if (eb.FNameToString(Field<FNameRaw>(n, AnimNode_NodeName)) == name) return n;
        if (!eb.IsA(n, "AnimNodeBlendBase")) continue;
        const auto& ch = Field<TArray<uint8_t>>(n, AnimBlend_Children);
        for (int i = 0; i < ch.Count && ch.Data; ++i) stack.push_back(*reinterpret_cast<UObject* const*>(ch.Data + i * AnimBlendChild_Size + AnimBlendChild_Anim));
    }
    return nullptr;
}
// v0.20.141 (QA 001293 E140-1/2: a copy holding its 'CoverSwitch' on the cover child stands back to the wall, gun up, and the game
// never moves the node back): another player's cover on its copy. The sender's InCover / Crouched flags and its cover action
// (bits 10-13) put the copy's cover bytes (bInCover, eCoverState, CoverType, CoverAction; the copy's CoverFire* nodes follow them)
// and hold its tree's cover nodes:
// * Shepard's tree: BioAnimNodeCover2Type 'CoverSwitch' 1 High / 2 Low (Crouched), and the matching BioAnimNodeCover2Actions
//   ('HighCover' / 'LowCover') on the child for the action (001289's real cover: PeekRight 10 -> 3 PeekSide, a shot's BlindRight 2
//   -> 5 PartialLean; the others by their names; left and right show alike: the mirror isn't synced);
// * the squad's tree: BioAnimNodeBlendState 'CoverSwitch' 1 Cover (low cover: the copy's crouch, CoverPostureSwitch, as before).
// Out of cover the nodes go back to 0 once and are left to the game.
struct CopyPose {
    uint64_t epoch = 0;
    AnimRefLE1::Kept kept;    // v0.21.344 (E4014-1): sw, high, low and dir as they were found
    UObject* mesh = nullptr;
    UObject* sw = nullptr;
    UObject* high = nullptr;
    UObject* low = nullptr;
    UObject* dir = nullptr;   // the squad's tree: BioAnimNodeBlendState 'CoverDir' (0 Left, 1 Right, 2 Up)
    bool cover2 = false;
    bool in = false;
    int type = 0, action = -1, resets = 0;
    double findMs = 0;
    bool heldLean = false;   // v0.21.5: we hold the lean state bytes
    double leanInMs = 0, leanOutMs = 0;   // v0.21.19: when our held lean started (Entering) / ended (Exiting)
    int leanAction = 0;      // v0.21.4: the last lean (1-8) and when it came
    double leanMs = 0;
};
std::unordered_map<APawn*, CopyPose> s_poses;
constexpr double kLeanInMs = 300.0, kLeanOutMs = 300.0;   // v0.21.19: Entering / Exiting on a copy's lean
int s_introLogs = 0;   // v0.21.17
std::unordered_map<UObject*, int> s_lastLean;   // v0.21.17: Cover2Actions node -> the child we last wanted
bool CopyPoseIn(APawn* copy) {
    auto it = s_poses.find(copy);
    return it != s_poses.end() && it->second.in && it->second.epoch == EngineBridge::Get().WorldEpoch();
}
bool TreePosesCover(APawn* copy) {
    auto it = s_poses.find(copy);
    return it != s_poses.end() && it->second.cover2 && it->second.epoch == EngineBridge::Get().WorldEpoch();
}
int s_poseSyncLogs = 0;
int ActionChild(int a) {
    switch (a) {
    case 1: case 2: return 5;    // Blind: PartialLean
    case 3: case 4: case 5: case 6: return 1;   // Lean, Step: Lean
    case 7: return 2;            // PopUp
    case 8: return 6;            // BlindUp: PartialPopUp
    case 9: case 10: return 3;   // Peek: PeekSide
    case 11: return 4;           // PeekUp
    case 13: return 7;           // Aimback
    default: return 0;
    }
}
// the squad's tree's 'CoverDir' child for an action (-1: not a firing action, left to the game)
int SquadDir(int a) {
    switch (a) {
    case 1: case 3: case 5: return 0;
    case 2: case 4: case 6: return 1;
    case 7: case 8: return 2;
    default: return -1;
    }
}
// true when the node had to be moved
bool HoldChild(UObject* n, int child) {
    EngineBridge& eb = EngineBridge::Get();
    if (!n || !eb.IsLiveObject(n)) return false;
    if (eb.IsA(n, "AnimNodeBlendList")) {
        const auto& ch = Field<TArray<uint8_t>>(n, AnimBlend_Children);
        const int from = Field<int32_t>(n, AnimBlendList_ActiveChild);
        // v0.21.17: only a new lean of ours restarts a transition's intro; the game moving the node back and our re-hold don't
        if (s_lastLean.size() > 512) s_lastLean.clear();   // nodes of earlier worlds
        int& last = s_lastLean[n];
        const bool fresh = last != child;
        last = child;
        if (child >= ch.Count || from == child) return false;
        float blend = 0.2f;
        // v0.21.17 (D8, 14 Nov: "the host leans, but snaps into place without animating"): a Cover2Actions switch takes the node's
        // own blend time for that lean (into it: Default2X; back to Default: X2Default), and a Cover2Transition child it switches
        // to starts at its Intro (the lean-in animation) instead of where it was left
        const bool actions = eb.IsA(n, "BioAnimNodeCover2Actions");
        if (actions) {
            const int lean = child ? child : from;
            const int pair = lean == 1 ? 0 : lean == 2 ? 1 : (lean == 3 || lean == 4) ? 2 : lean == 5 ? 3 : lean == 6 ? 4 : lean == 7 ? 5 : -1;
            if (pair >= 0) {
                const float d = Field<float>(n, Cover2Actions_BlendTimes + 8 * pair + (child ? 0 : 4));
                // v0.21.19 (001425: Shepard's tree reads 0.00 here, which made it an instant switch): the node's time when it has one
                if (d >= 0.05f && d <= 2.0f) blend = d;
            }
        }
        Parms::SetActiveChild a{ child, blend };
        eb.Call(n, "SetActiveChild", "AnimNodeBlendList", &a);
        if (actions && child > 0 && fresh) {
            UObject* t = *reinterpret_cast<UObject* const*>(ch.Data + child * AnimBlendChild_Size + AnimBlendChild_Anim);
            if (t && eb.IsLiveObject(t) && eb.IsA(t, "BioAnimNodeCover2Transition")) {
                Field<uint8_t>(t, Cover2Transition_CurrentState) = 0;
                Field<uint32_t>(t, Cover2Transition_Flags) &= ~Cover2Transition_bSkipIntro;
                if (s_introLogs < 12 && ++s_introLogs)
                    Log("CoverLE1: " + eb.NameWithNumber(n) + " child " + std::to_string(from) + " -> " + std::to_string(child) + " in " + std::to_string(blend).substr(0, 4) +
                        " s; its " + eb.NameWithNumber(t) + " starts at its intro");
            } else if (s_introLogs < 12 && ++s_introLogs) {
                Log("CoverLE1: " + eb.NameWithNumber(n) + " child " + std::to_string(from) + " -> " + std::to_string(child) + " in " + std::to_string(blend).substr(0, 4) +
                    " s; child " + (t ? eb.Name(eb.ClassOf(t)) : std::string("none")) + " (no transition node)");
            }
        }
        return true;
    }
    if (eb.IsA(n, "BioAnimNodeBlendState")) {
        const bool moved = Field<int32_t>(n, BlendState_ActiveChild) != child || Field<int32_t>(n, BioBlend_TargetChild) != child;
        Field<int32_t>(n, BlendState_ActiveChild) = child;
        Field<int32_t>(n, BioBlend_TargetChild) = child;
        return moved;
    }
    return false;
}
void SyncPose(APawn* copy, uint16_t flags) {
    EngineBridge& eb = EngineBridge::Get();
    if (!s_poseSync || (s_poseUntilMs > 0 && s_pose == copy)) return;   // the `cover pose` probe holds this one
    const bool in = (flags & MovementFlags::InCover) != 0;
    CopyPose& cp = s_poses[copy];
    if (cp.epoch != eb.WorldEpoch()) { cp = CopyPose{}; cp.epoch = eb.WorldEpoch(); }   // a new world: the address may be another pawn
    if (!in && !cp.in) {
        // v0.21.49 (L3, me1-qa 001540: Eden's ambush Kismet, BioSeqAct_UseCover, put the host's copy of the client's Kaidan in cover by
        // itself; its player wasn't in cover, so we never touched it, and with its AI off it popped up and leaned out of the crate in
        // the game's own cover idle the whole time): a copy in cover of its own while its player isn't is taken out by the same
        // leave path as a player's exit from cover
        const uint8_t ownState = Field<uint8_t>(copy, BioPawn_CoverState);
        if (ownState == 0 && !(Field<uint32_t>(copy, BioPawn_CoverFlags) & BioPawn_bInCover)) return;
        static int s_ownCoverLogs = 0;
        if (s_ownCoverLogs < 40 && ++s_ownCoverLogs)
            Log("CoverLE1: " + eb.NameWithNumber(copy) + " is in cover of its own (state " + std::to_string(ownState) + ", type " +
                std::to_string(Field<uint8_t>(copy, BioPawn_CoverType)) + ", action " + std::to_string(Field<uint8_t>(copy, BioPawn_CoverAction)) +
                ") while its player isn't: taken out");
        cp.in = true; cp.heldLean = true;   // the leave path below clears the bytes and lets the nodes go
    }
    const double now = EngineBridge::NowMs();
    UObject* mesh = Field<UObject*>(copy, Pawn_Mesh);
    if (mesh != cp.mesh || !cp.kept.Holds(copy) || (!cp.sw && now - cp.findMs > 2000.0)) {
        cp.mesh = mesh; cp.findMs = now;
        cp.sw = FindAnimNode(copy, "CoverSwitch");
        cp.cover2 = cp.sw && eb.IsA(cp.sw, "BioAnimNodeCover2Type");
        cp.high = cp.cover2 ? FindAnimNode(copy, "HighCover") : nullptr;
        cp.low = cp.cover2 ? FindAnimNode(copy, "LowCover") : nullptr;
        cp.dir = cp.sw && !cp.cover2 ? FindAnimNode(copy, "CoverDir") : nullptr;
        cp.kept.Keep(copy, { cp.sw, cp.high, cp.low, cp.dir });
    }
    const int type = in ? ((flags & MovementFlags::Crouched) ? 2 : 1) : 0;
    int action = in ? (flags & MovementFlags::CoverActionMask) >> MovementFlags::CoverActionShift : 0;
    // v0.20.142 (QA 001295 E141-1: the host's Shepard sat in cover at action 0, and 'HighCover' held on 0 Default showed the copy
    // facing the wall; 001293's copy at action 10 stood back to the rock): Shepard's tree at action 0 in cover shows the game's
    // idle in cover, 10 (PeekRight -> PeekSide)
    if (in && action == 0 && cp.cover2) action = 10;
    // v0.21.4 (me1-qa 001330 E213-5: the sender's action flipped 3 <-> 10 every 0.1-0.5 s, and with it the lean side 1 <-> 2, so a
    // left lean never settled on the copy): a lean, pop-up or blind fire (1-8) is held 400 ms against a peek or idle (0, 9-13)
    // that follows it; a new lean or leaving cover takes over at once
    if (in && action >= 1 && action <= 8) { cp.leanAction = action; cp.leanMs = now; }
    else if (in && cp.leanAction && now - cp.leanMs < 400.0) action = cp.leanAction;
    else cp.leanAction = 0;
    // the bytes
    uint32_t& cf = Field<uint32_t>(copy, BioPawn_CoverFlags);
    if (in) cf |= BioPawn_bInCover; else cf &= ~BioPawn_bInCover;
    Field<uint8_t>(copy, BioPawn_CoverState) = in ? 1 : 0;
    // v0.21.111 (D6 experiment, 001741: no 'lean request held' line: our eCoverState stayed 1, and the copy's own tick (+0xab0f30) keeps
    // a desired lean only at eCoverState > 1): under 'cover blend on' a lean's side is the copy's eCoverState too, as the game's own lean
    // sets it (2 lean left, 3 lean right, 4 pop-up)
    if (in && BlendIsOn()) {
        const int sd = (action >= 1 && action <= 4) || (action >= 7 && action <= 11) ? SquadDir(action) : -1;
        const int side = action == 9 ? 0 : action == 10 ? 1 : action == 11 ? 2 : sd;
        if (side == 0) Field<uint8_t>(copy, BioPawn_CoverState) = 2;
        else if (side == 1) Field<uint8_t>(copy, BioPawn_CoverState) = 3;
        else if (side == 2) Field<uint8_t>(copy, BioPawn_CoverState) = 4;
    }
    Field<uint8_t>(copy, BioPawn_CoverType) = static_cast<uint8_t>(type);
    Field<uint8_t>(copy, BioPawn_CoverAction) = static_cast<uint8_t>(action);
    // v0.21.2 (DECISIONS 2683d765 item 4: a left lean showed as a right one): the side of a left/right action as the pawn's
    // CoverLeanBias (Engine.txt CoverLink.ECoverDirection: 0 Default, 1 Left, 2 Right, 3 Up; SFXGame.txt BioPawn.SetCoverLeanBias),
    // which the game's own lean sets; the side's actions: 1/3/5 and 9 (PeekLeft) left, 2/4/6 and 10 (PeekRight) right, 7/8 up
    // (SquadDir); else Default. Whether the copy's tree mirrors by it is E212-3's question.
    {
        const int side = SquadDir(action);
        const uint8_t bias = !in ? 0 : side == 0 ? 1 : side == 1 ? 2 : side == 2 ? 3 : (action == 9 ? 1 : action == 10 ? 2 : 0);
        Field<uint8_t>(copy, BioPawn_CoverLeanBias) = bias;
        // v0.21.5 (me1-qa 001335 E214-2: on the copy the lean byte cycled 0 <-> 1 (NoState / Entering) and never reached 2, and the
        // left lean never showed; the sender's own goes 2, then 3): during a lean, pop-up or blind fire (1-8) the copy's
        // eLeanAnimationState and eDesiredLeanAnimationState are held on 2 (EBioCoverAnimState eBioAnimCover_InCover, SFXGame.txt
        // #786); after it they go to 0 once and are the game's again
        // v0.21.19 (D8, me1-qa 001425: the lean children are BioAnimNodeBlendStates, the switch was instant and the stills
        // jumped from upright to full lean): a new lean plays Entering (1) for kLeanInMs before InCover (2), and the end of a
        // lean plays Exiting (3) for kLeanOutMs before NoState (0), as the game's own lean goes through them
        const bool leaning = in && action >= 1 && action <= 8;
        if (leaning) {
            if (!cp.heldLean) { cp.heldLean = true; cp.leanInMs = now; cp.leanOutMs = 0; }
            const uint8_t st = now - cp.leanInMs < kLeanInMs ? 1 : 2;
            Field<uint8_t>(copy, BioPawn_LeanAnimState) = st;
            Field<uint8_t>(copy, BioPawn_DesiredLeanState) = 2;
        } else if (cp.heldLean) {
            cp.heldLean = false;
            cp.leanOutMs = in ? now : 0;   // out of cover the bytes are the game's again at once (SyncPose stops after this frame)
            Field<uint8_t>(copy, BioPawn_LeanAnimState) = in ? 3 : 0;
            Field<uint8_t>(copy, BioPawn_DesiredLeanState) = 0;
        } else if (cp.leanOutMs > 0) {
            if (now - cp.leanOutMs < kLeanOutMs) {
                Field<uint8_t>(copy, BioPawn_LeanAnimState) = 3;
                Field<uint8_t>(copy, BioPawn_DesiredLeanState) = 0;
            } else {
                Field<uint8_t>(copy, BioPawn_LeanAnimState) = 0;
                Field<uint8_t>(copy, BioPawn_DesiredLeanState) = 0;
                cp.leanOutMs = 0;
            }
        }
    }
    // the nodes
    int moved = 0;
    if (cp.sw) moved += HoldChild(cp.sw, cp.cover2 ? type : (in ? 1 : 0)) ? 1 : 0;
    if (cp.cover2) {
        UObject* act = type == 2 ? cp.low : cp.high;
        UObject* other = type == 2 ? cp.high : cp.low;
        if (act) moved += HoldChild(act, in ? ActionChild(action) : 0) ? 1 : 0;
        if (other && (!in || type != cp.type)) HoldChild(other, 0);
    } else if (cp.dir && in) {
        const int d = SquadDir(action);   // a lean / pop-up: that side held; else the game's own choice
        if (d >= 0) moved += HoldChild(cp.dir, d) ? 1 : 0;
    }
    const bool changed = in != cp.in || type != cp.type || action != cp.action;
    if (!changed && moved) ++cp.resets;
    if (changed && s_poseSyncLogs < 60 && ++s_poseSyncLogs)
        Log("CoverLE1: " + eb.NameWithNumber(copy) + (in ? std::string(" in ") + (type == 2 ? "low" : "high") + " cover, action " + std::to_string(action) +
                                                          (cp.cover2 ? " (HighCover/LowCover child " + std::to_string(ActionChild(action)) + ")" : std::string())
                                                        : std::string(" leaves cover")) +
            "; 'CoverSwitch' " + (cp.sw ? (cp.cover2 ? "Cover2Type" : eb.Name(eb.ClassOf(cp.sw))) : "NOT FOUND") +
            (cp.cover2 ? std::string(", HighCover ") + (cp.high ? "found" : "missing") + ", LowCover " + (cp.low ? "found" : "missing")
                       : std::string(", CoverDir ") + (cp.dir ? (SquadDir(action) >= 0 ? "held on " + std::to_string(SquadDir(action)) : std::string("free")) : "missing")) +
            (cp.resets ? "; the game moved the nodes back " + std::to_string(cp.resets) + " time(s) since the last change" : std::string()));
    if (changed) cp.resets = 0;
    cp.in = in; cp.type = type; cp.action = action;
}
// v0.21.50 (L3, me1-qa 001543's animwatch: the host's copy of the client's Kaidan, AI off, stood in CombatMode Combat, no cover, with
// CombatTwitches on Child2 = CB_Twitch1 looping; the stills showed it popping up, leaning out and looking behind it, while the client's
// own Kaidan stood still). The henchman tree (BIOG_AnimTree_Humanoid.BIOG_Hench_O, dump BIOA_JUG70_00_DSG.txt #323/#384): the state
// node 'CombatTwitch' picks Idle = the AnimNodeRandom 'CombatTwitches' (Child1 CB_Idle, Child2 CB_Twitch1, Child3 CB_Twitch2, Child4
// CB_Idle), an AI henchman's random combat-idle looks. A copy plays its player's moves, so its 'CombatTwitches' is held on child 0
// (CB_Idle) every tick (probe `bodymove` bit 16384, on by default); a tree without the node (Shepard's) is looked up every 2 s only.
// v0.21.97 (J2, the 23 Nov people session: "Shepard still jitters for Player 2"; me1-qa 001703/001705: the client's copy of the
// host's Shepard stood fixed (moved 0, own turn 0), but its tree's NonCombatSpeed Idle = BioAnimNodeBlendAdditive 'AddTwitches'
// laid the AnimNodeRandom 'AmbientTwitches' (AM_WeightShift01-05, AM_PistolTwitch01-06) over EX_Idle, picked on each screen by
// itself: the host's and the copy's picks never matched). A copy plays its player's moves, so the twitches' sequences are held
// still at their first frame (bPlaying off, CurrentTime 0) every tick (probe `bodymove` bit 65536, on by default): the random node
// never sees a child end, so it never picks another, and the copy stands on EX_Idle. Nothing is detached or replaced.
struct CopyAmbient { uint64_t epoch = 0; AnimRefLE1::Kept kept; UObject* mesh = nullptr; UObject* node = nullptr; double findMs = 0; bool logged = false; };
std::unordered_map<APawn*, CopyAmbient> s_ambient;
void HoldAmbient(APawn* copy) {
    if (!(g_le1BodyMoveBits & 65536)) return;
    EngineBridge& eb = EngineBridge::Get();
    CopyAmbient& t = s_ambient[copy];
    if (t.epoch != eb.WorldEpoch()) { t = CopyAmbient{}; t.epoch = eb.WorldEpoch(); }
    const double now = EngineBridge::NowMs();
    UObject* mesh = Field<UObject*>(copy, Pawn_Mesh);
    if (mesh != t.mesh || !t.kept.Holds(copy) || (!t.node && now - t.findMs > 2000.0)) {
        t.mesh = mesh; t.findMs = now;
        t.node = FindAnimNode(copy, "AmbientTwitches");
        if (t.node && !eb.IsA(t.node, "AnimNodeBlendBase")) t.node = nullptr;
        t.kept.Keep(copy, { t.node });
    }
    if (!t.node) return;
    const auto& ch = Field<TArray<uint8_t>>(t.node, AnimBlend_Children);
    int held = 0;
    for (int i = 0; ch.Data && i < ch.Count && i < 32; ++i) {
        UObject* s = *reinterpret_cast<UObject* const*>(ch.Data + i * AnimBlendChild_Size + AnimBlendChild_Anim);
        if (!s || !eb.IsLiveObject(s) || !eb.IsA(s, "AnimNodeSequence")) continue;
        Field<uint32_t>(s, AnimSeq_Flags) &= ~1u;   // bPlaying
        Field<float>(s, AnimSeq_CurrentTime) = 0.0f;
        ++held;
    }
    if (!t.logged && held) {
        t.logged = true;
        static int s_ambLogs = 0;
        if (s_ambLogs < 20 && ++s_ambLogs)
            Log("CoverLE1: " + eb.NameWithNumber(copy) + "'s 'AmbientTwitches' held still (" + std::to_string(held) +
                " twitch sequences at their first frame): its player's own idle twitches are picked on its player's screen only");
    }
}

struct CopyTwitch { uint64_t epoch = 0; AnimRefLE1::Kept kept; UObject* mesh = nullptr; UObject* node = nullptr; double findMs = 0; bool logged = false; };
std::unordered_map<APawn*, CopyTwitch> s_twitch;
void HoldTwitch(APawn* copy) {
    if (!(g_le1BodyMoveBits & 16384)) return;
    EngineBridge& eb = EngineBridge::Get();
    CopyTwitch& t = s_twitch[copy];
    if (t.epoch != eb.WorldEpoch()) { t = CopyTwitch{}; t.epoch = eb.WorldEpoch(); }
    const double now = EngineBridge::NowMs();
    UObject* mesh = Field<UObject*>(copy, Pawn_Mesh);
    if (mesh != t.mesh || !t.kept.Holds(copy) || (!t.node && now - t.findMs > 2000.0)) {
        t.mesh = mesh; t.findMs = now;
        t.node = FindAnimNode(copy, "CombatTwitches");
        if (t.node && !eb.IsA(t.node, "AnimNodeBlendList")) t.node = nullptr;
        t.kept.Keep(copy, { t.node });
    }
    if (!t.node) return;
    const int was = Field<int32_t>(t.node, AnimBlendList_ActiveChild);
    if (HoldChild(t.node, 0) && !t.logged) {
        t.logged = true;
        static int s_twitchLogs = 0;
        if (s_twitchLogs < 20 && ++s_twitchLogs)
            Log("CoverLE1: " + eb.NameWithNumber(copy) + "'s 'CombatTwitches' held on its idle (was child " + std::to_string(was) +
                "): a copy plays its player's moves, not an AI henchman's combat-idle looks");
    }
}

// v0.21.51 (L3, me1-qa 001546: with the twitches held, the copy's torso and head stayed turned to its right, away from the host who
// faced it, animwatch CB_Idle w0.63 / CB_IdleRight w0.37): the henchman tree's BioAnimNodeBlendByAim nodes (Level-Front CB_Idle,
// Level-Left/Right CB_IdleLeft/Right, Up-*, Down-*; YawTwistLimitDegrees 45) twist the body toward an AI aim the copy doesn't have.
// Its player's own pawn aims where it faces (PlayerMoveCombat), so a copy's aim nodes are held on yaw 0 (m_fYaw, m_fTargetYaw) every
// tick (probe `bodymove` bit 32768, on by default). Logged every 2 s per copy for the first 40 lines: what the node had at our write.
struct CopyAim { uint64_t epoch = 0; AnimRefLE1::Kept kept; UObject* mesh = nullptr; std::vector<UObject*> nodes; double findMs = 0, logMs = 0; };
std::unordered_map<APawn*, CopyAim> s_aims;
// v0.21.232 (K2, me1-qa 002795 + the image: SdkLayout RVA_BlendByAim*): a henchman tree's gun-aim node takes its pitch from the AI's
// target or the pawn's own Rotation (always 0 on a copy), and its TickAnim weighs the Up/Down rows from m_fPitch right after that
// update. The update is hooked (MinHook, once a live node's vtable[99] and the call in it are seen to match the image): right after the
// game's own update, a node HoldAim marked this tick gets the sender's pitch back, so the game's own weights tilt the gun.
// v0.21.368 (E4258-1, me1-qa 004258): placed once, at the first mark, and left on: every MH_EnableHook/MH_DisableHook freezes the game's
// threads and stopped the picture for about 0.1 s. Without a mark of the last 250 ms the detour changes nothing. DllMain's
// MH_DisableHook(MH_ALL_HOOKS) takes it out on an unload.
// The detour makes no engine call: it reads our marks and writes one float of the node it was called for.
struct AimMark { std::atomic<UObject*> node{ nullptr }; std::atomic<float> pitch{ 0.0f }; std::atomic<uint64_t> at{ 0 }; };
constexpr int kAimMarks = 16;
constexpr uint64_t kAimMarkFreshMs = 250;
AimMark s_aimMarks[kAimMarks];
using AimUpdateFn = void (*)(UObject*, float);
AimUpdateFn s_aimOrig = nullptr;
void* s_aimTarget = nullptr;
bool s_aimHookTried = false, s_aimMarking = false;
double s_aimMarkedMs = 0;
std::atomic<int> s_aimCalls{ 0 }, s_aimSet{ 0 };
void AimUpdateDetour(UObject* node, float dt) {
    s_aimOrig(node, dt);
    s_aimCalls.fetch_add(1, std::memory_order_relaxed);
    const uint64_t t = GetTickCount64();
    for (AimMark& m : s_aimMarks) {
        if (m.node.load(std::memory_order_relaxed) != node || t - m.at.load(std::memory_order_relaxed) > kAimMarkFreshMs) continue;
        const float lim = Field<float>(node, BlendByAim_PitchLimitDegrees) * 0.0174532925f;
        Field<float>(node, BlendByAim_Pitch) = std::clamp(m.pitch.load(std::memory_order_relaxed), -lim, lim);
        s_aimSet.fetch_add(1, std::memory_order_relaxed);
        return;
    }
}
void SetAimMarking(bool on) {   // the log only
    if (on == s_aimMarking) return;
    s_aimMarking = on;
    Log(std::string("CoverLE1: aim pitch hook ") + (on ? "in use" : "idle") + " (" + std::to_string(s_aimCalls.load()) + " updates, " + std::to_string(s_aimSet.load()) + " with our pitch so far)");
}
void TryAimHook(UObject* node) {
    s_aimHookTried = true;   // one try per game run
    const uintptr_t exe = reinterpret_cast<uintptr_t>(GetModuleHandleW(nullptr));
    void* const* vt = *reinterpret_cast<void* const* const*>(node);
    const uint8_t* call = reinterpret_cast<const uint8_t*>(exe + RVA_BlendByAimUpdateCall);
    const uint8_t* fn = reinterpret_cast<const uint8_t*>(exe + RVA_BlendByAimUpdateAim);
    static const uint8_t kPrologue[] = { 0x48, 0x8B, 0xC4, 0x55, 0x56, 0x48, 0x8D, 0x68, 0xA1 };   // mov rax,rsp; push rbp; push rsi; lea rbp,[rax-0x5f]
    std::string why;
    if (IsBadReadPtr(vt + VTable_BlendByAimTickAnim, sizeof(void*)) || vt[VTable_BlendByAimTickAnim] != reinterpret_cast<void*>(exe + RVA_BlendByAimTickAnim)) why = "vtable[99] isn't the image's TickAnim";
    else if (IsBadReadPtr(call, 5) || call[0] != 0xE8 || reinterpret_cast<uintptr_t>(call + 5) + static_cast<intptr_t>(*reinterpret_cast<const int32_t*>(call + 1)) != exe + RVA_BlendByAimUpdateAim) why = "TickAnim doesn't call the aim update there";
    else if (IsBadReadPtr(fn, sizeof kPrologue) || memcmp(fn, kPrologue, sizeof kPrologue) != 0) why = "the aim update's first bytes differ";
    if (!why.empty()) { Log("CoverLE1: aim pitch hook not placed: " + why + "; squadmate copies aim level as before"); return; }
    MH_STATUS st = MH_CreateHook(const_cast<uint8_t*>(fn), reinterpret_cast<void*>(&AimUpdateDetour), reinterpret_cast<void**>(&s_aimOrig));
    const bool created = st == MH_OK;
    if (created) st = MH_EnableHook(const_cast<uint8_t*>(fn));
    if (created && st != MH_OK) MH_RemoveHook(const_cast<uint8_t*>(fn));
    if (st == MH_OK) s_aimTarget = const_cast<uint8_t*>(fn); else s_aimOrig = nullptr;
    char line[160];
    snprintf(line, sizeof line, "CoverLE1: aim pitch hook of BioAnimNodeBlendByAim's aim update (image +0x%llx): %s",
             static_cast<unsigned long long>(RVA_BlendByAimUpdateAim), st == MH_OK ? "in place" : ("FAILED " + std::to_string(st)).c_str());
    Log(line);
}
void MarkAimPitch(UObject* node, float pitch) {
    if (!s_aimHookTried) TryAimHook(node);
    if (!s_aimTarget) return;
    const uint64_t t = GetTickCount64();
    AimMark* slot = nullptr;
    for (AimMark& m : s_aimMarks) if (m.node.load(std::memory_order_relaxed) == node) { slot = &m; break; }
    if (!slot) for (AimMark& m : s_aimMarks) if (t - m.at.load(std::memory_order_relaxed) > kAimMarkFreshMs) { slot = &m; break; }
    if (!slot) return;
    slot->node.store(node, std::memory_order_relaxed); slot->pitch.store(pitch, std::memory_order_relaxed); slot->at.store(t, std::memory_order_relaxed);
    s_aimMarkedMs = EngineBridge::NowMs();
    SetAimMarking(true);
}
void AimHookTick(double now) {   // from Tick: idle 2 s after the last mark
    if (s_aimMarking && now - s_aimMarkedMs > 2000.0) SetAimMarking(false);
}

void HoldAim(APawn* copy) {
    if (!(g_le1BodyMoveBits & 32768)) return;
    EngineBridge& eb = EngineBridge::Get();
    CopyAim& a = s_aims[copy];
    if (a.epoch != eb.WorldEpoch()) { a = CopyAim{}; a.epoch = eb.WorldEpoch(); }
    const double now = EngineBridge::NowMs();
    UObject* mesh = Field<UObject*>(copy, Pawn_Mesh);
    const bool stale = !a.kept.Holds(copy);   // v0.21.344 (E4014-1): our writes went into whatever had taken the old nodes' place
    if (mesh != a.mesh || stale || (a.nodes.empty() && now - a.findMs > 2000.0)) {
        a.mesh = mesh; a.findMs = now; a.nodes.clear();
        UObject* root = (mesh && eb.IsLiveObject(mesh) && eb.IsA(mesh, "SkeletalMeshComponent")) ? Field<UObject*>(mesh, SkelMeshComp_Animations) : nullptr;
        std::vector<UObject*> stack{ root }, seen;
        while (!stack.empty() && seen.size() < 600) {
            UObject* n = stack.back(); stack.pop_back();
            if (!n || !eb.IsLiveObject(n) || std::find(seen.begin(), seen.end(), n) != seen.end()) continue;
            seen.push_back(n);
            if (eb.IsA(n, "BioAnimNodeBlendByAim")) a.nodes.push_back(n);
            if (!eb.IsA(n, "AnimNodeBlendBase")) continue;
            const auto& ch = Field<TArray<uint8_t>>(n, AnimBlend_Children);
            for (int i = 0; i < ch.Count && ch.Data; ++i) stack.push_back(*reinterpret_cast<UObject* const*>(ch.Data + i * AnimBlendChild_Size + AnimBlendChild_Anim));
        }
        a.kept.Keep(copy, a.nodes);
    }
    if (a.nodes.empty()) return;
    static int s_aimLogs = 0;
    if (now - a.logMs >= 2000.0 && s_aimLogs < 40) {
        a.logMs = now; ++s_aimLogs;
        std::string l = "CoverLE1: " + eb.NameWithNumber(copy) + "'s " + std::to_string(a.nodes.size()) + " aim node(s) at our write:";
        for (UObject* n : a.nodes) {
            char b[160];
            snprintf(b, sizeof b, " [%s yaw %.3f target %.3f pitch %.3f weight %.2f]", eb.FNameToString(Field<FNameRaw>(n, AnimNode_NodeName)).c_str(),
                     Field<float>(n, BlendByAim_Yaw), Field<float>(n, BlendByAim_TargetYaw), Field<float>(n, BlendByAim_Pitch), Field<float>(n, AnimNode_TotalWeight));
            l += b;
        }
        Log(l + "; held on yaw 0");
    }
    // v0.21.134 (K2, me1-qa 001811: the host's Shepard copy's aim nodes took pitch asin(z) of its aim direction by themselves, 0.437 at
    // z 0.42, -0.611 at z -0.57; a squadmate copy's henchman nodes stayed at pitch 0 with the same z, its pistol level): a squadmate
    // copy's aim nodes get that pitch here (radians, as the game's own), from the aim direction the sender's view pitch set
    const bool henchTree = !eb.IsA(copy, "SFXPawn_Player");
    const FVector ad = Field<FVector>(copy, BioPawn_AimDirection);
    const float pitch = henchTree ? static_cast<float>(std::asin(std::clamp(static_cast<double>(ad.Z), -0.87, 0.87))) : 0.0f;
    for (UObject* n : a.nodes) {
        Field<float>(n, BlendByAim_Yaw) = 0.0f; Field<float>(n, BlendByAim_TargetYaw) = 0.0f;
        // v0.21.137 (me1-qa 001814/001816/001820: the written pitch read 0 again by the next tick; the node's own update recomputes it
        // from an AI source a copy doesn't have): m_fTimeToUpdate, the node's update throttle, is pushed out each tick so our pitch
        // stays for the blend
        if (henchTree) { Field<float>(n, BlendByAim_Pitch) = pitch; Field<float>(n, BlendByAim_TimeToUpdate) = 0.5f; MarkAimPitch(n, pitch); }
    }
}

// v0.20.141 (QA 001294 E140-0: a possessed squadmate in real cover has CanFireWeapon no at CoverAction 0, and the game never leans
// it on fire: its CanDoCoverAction checks all say no for a henchman; Shepard's own fire leans by itself, 001285): while we play a
// squadmate in cover and hold fire, its cover action is set to a lean (high cover LeanRight 4, low cover PopUp 7; QA fired with
// 4, 3, 7 and 2), kept while fire is held (asked again if the game takes it back), and back to 0 0.4 s after fire is let go.
// The lean goes to the copies in bits 10-13 like any cover action.
APawn* s_leanPawn = nullptr;
uint8_t s_lean = 0;
double s_leanReleaseMs = 0, s_leanAskMs = 0, s_leanTryMs = 0;
int s_leanTry = 0;
// v0.20.142 (001296: at low cover PopUp 7 left the lean at 1, desired 2, and CanFireWeapon went no 1 s in): the leans tried in order,
// the next one when CanFireWeapon is still no 0.6 s after a set
const uint8_t kLowLeans[] = { 7, 4, 3 }, kHighLeans[] = { 4, 3 };
int s_leanLogs = 0;
void SetAction(APawn* p, uint8_t a) {
    Parms::ChangeQuickSlot ca{ a };   // one byte, as BioPawn.SetCoverAction(ECoverAction)
    EngineBridge::Get().Call(p, "SetCoverAction", "BioPawn", &ca);
}
// v0.21.115 (D5, me1-qa 001751: while our possessed Kaidan was in cover our PlayerController stayed in state PlayerWalking; the host's
// went to PlayerInCover, where A/D gave CoverMoveDirection 1/2 and leans CoverAction 9/10): the game's own cover controls
// (BioPlayerController.PlayerInCover.PlayerMove, SFXGame.txt #28310: sideways moves, leans and pop-ups by input, aimback, the exit)
// run only in that state, which BioPlayerController.OnEnteredCover (#28011) enters for the player's own pawn. While our PC plays a
// squadmate that is in cover and the PC is still PlayerWalking, we call OnEnteredCover (at most once a second; probe `cover pcstate
// off|on`). FireLeanTick (v0.20.141) leaves the leans to the game while the PC is in PlayerInCover.
// v0.21.116 (001753: in PlayerInCover A/D still did nothing, and with FireLeanTick standing down the aim/fire lean was lost): off by
// default again until the game's A/D path works for our squadmate; `cover pcstate on` for the tests
// v0.21.123: on by default again, now with our cover module (001769: the game's own moves, leans and fire in PlayerInCover)
bool s_pcStateOff = false;
bool s_pcInCover = false;   // our PC is in PlayerInCover (FireLeanTick stands down)
bool PcInCover() { return s_pcInCover; }
double s_pcEnterMs = 0;
int s_pcLogs = 0;
// v0.21.117 (D5, me1-qa 001755: in PlayerInCover the client's A/D reached its PC (RemappedJoyRight -1/+1, as the host's) but its
// CoverMoveDirection stayed 0; the host's went 1/2. The native that decides it (BioPlayerController.DetermineLeanDirection, exec
// +0xbae4b0 -> vtable +0xBD0) refuses our squadmate). EXPERIMENT (probe `cover slide on`, off by default): while our PC plays a
// squadmate in cover, its A/D (the input's aStrafe) set its CoverMoveDirection (1 left, 2 right) and CoverLeanBias each tick, as
// PlayerInCover.PlayerMove does for Shepard, to see whether the pawn's own cover move carries it along the cover.
// v0.21.118 (001757: in PlayerWalking the strafe walked Kaidan straight out of cover, and the move dir we set stayed 1): only while our
// PC is in PlayerInCover (whose move doesn't walk the pawn off the wall, 001753), and written right after the PC's PlayerTick
// (AfterPlayerTick: our OnPlayerTick runs before it, and PlayerInCover.PlayerMove sets CoverMoveDirection itself); the direction we
// set is cleared when the pawn leaves cover or the PC leaves PlayerInCover.
bool s_slideOn = false;
int s_slideLogs = 0;
uint8_t s_slideWas = 0;
APawn* s_slidePawn = nullptr;
bool PcInCover();
void SlideAfter() {
    EngineBridge& eb = EngineBridge::Get();
    UObject* pc = eb.PC();
    APawn* me = eb.PlayerPawn();
    const bool ours = s_slideOn && pc && me && eb.IsA(me, "BioPawn") && !eb.IsA(me, "SFXPawn_Player") && !eb.IsDownOrDead(me);
    const bool inCover = ours && (Field<uint32_t>(me, BioPawn_CoverFlags) & BioPawn_bInCover) && PcInCover();
    if (!inCover) {
        if (s_slidePawn && s_slideWas && eb.IsLiveObject(s_slidePawn)) Field<uint8_t>(s_slidePawn, BioPawn_CoverMoveDirection) = 0;
        s_slideWas = 0;
        s_slidePawn = nullptr;
        return;
    }
    UObject* in = Field<UObject*>(pc, PlayerController_PlayerInput);
    if (!in || !eb.IsLiveObject(in) || !eb.IsA(in, "PlayerInput")) return;
    const float strafe = Field<float>(in, PlayerInput_aStrafe);
    const uint8_t dir = strafe < -0.5f ? 1 : strafe > 0.5f ? 2 : 0;
    s_slidePawn = me;
    Field<uint8_t>(me, BioPawn_CoverMoveDirection) = dir;
    if (dir) Field<uint8_t>(me, BioPawn_CoverLeanBias) = dir;
    if (dir != s_slideWas) {
        s_slideWas = dir;
        const FVector at = eb.Location(me);
        if (s_slideLogs < 40 && ++s_slideLogs)
            Log("CoverLE1: slide: " + eb.NameWithNumber(me) + " move dir " + std::to_string(dir) + " (aStrafe " + std::to_string(strafe).substr(0, 5) + ") at (" +
                std::to_string(static_cast<int>(at.X)) + ", " + std::to_string(static_cast<int>(at.Y)) + ")");
    }
}

UObject* CoverModuleOf(APawn* p);   // v0.21.123, below
void PcCoverTick(double now) {
    EngineBridge& eb = EngineBridge::Get();
    UObject* pc = eb.PC();
    APawn* me = eb.PlayerPawn();
    s_pcInCover = false;
    if (!pc || !me || !eb.IsA(pc, "BioPlayerController") || !eb.IsA(me, "BioPawn") || eb.IsA(me, "SFXPawn_Player") || eb.IsDownOrDead(me)) return;
    static FNameRaw s_walking{}, s_inCover{};
    static bool s_names = false;
    if (!s_names) s_names = eb.FindName("PlayerWalking", s_walking) && eb.FindName("PlayerInCover", s_inCover);
    if (!s_names) return;
    Parms::NameReturn sn{};
    if (!eb.Call(pc, "GetStateName", "Object", &sn)) return;
    s_pcInCover = sn.ReturnValue.Index == s_inCover.Index;
    const bool inCover = (Field<uint32_t>(me, BioPawn_CoverFlags) & BioPawn_bInCover) != 0;
    if (s_pcStateOff || !inCover || sn.ReturnValue.Index != s_walking.Index || now - s_pcEnterMs < 1000.0) return;
    // v0.21.123: only with a cover module (ours, v0.21.121): without one PlayerInCover gives no moves and loses FireLeanTick's lean (001753)
    if (!CoverModuleOf(me)) return;
    s_pcEnterMs = now;
    const bool ok = eb.Call(pc, "OnEnteredCover", "BioPlayerController", nullptr);
    Parms::NameReturn after{};
    eb.Call(pc, "GetStateName", "Object", &after);
    s_pcInCover = after.ReturnValue.Index == s_inCover.Index;
    if (s_pcLogs < 30 && ++s_pcLogs)
        Log("CoverLE1: " + eb.NameWithNumber(me) + " is in cover but our PC was in PlayerWalking: OnEnteredCover " + (ok ? "called" : "FAILED") +
            ", PC now in " + eb.FNameToString(after.ReturnValue) + " (the game's own in-cover controls: sideways moves, leans, aimback)");
}

void FireLeanTick(double now) {
    EngineBridge& eb = EngineBridge::Get();
    UObject* pc = eb.PC();
    APawn* p = eb.PlayerPawn();
    const bool ours = pc && p && eb.IsA(p, "BioPawn") && !eb.IsA(p, "SFXPawn_Player") && !eb.IsDownOrDead(p);
    const bool inCover = ours && Field<uint8_t>(p, BioPawn_CoverState) != 0 && !s_pcInCover;   // v0.21.115: the game's own leans in PlayerInCover
    // v0.21.14 (D7, 14 Nov: "you can't aim out of cover without firing"): the aim key (BioPlayerInput.bWantsToZoom, which Shepard's
    // own BioPawn.ProcessViewRotation reads for its pop-up) leans out too, as fire does
    UObject* input = pc ? Field<UObject*>(pc, PlayerController_PlayerInput) : nullptr;
    const bool aim = inCover && input && eb.IsA(input, "BioPlayerInput") && Field<uint8_t>(input, BioPlayerInput_bWantsToZoom) != 0;
    const bool fire = inCover && (Field<uint8_t>(pc, Controller_bFire) != 0 || aim);
    if (s_leanPawn && (s_leanPawn != p || !inCover)) {   // another pawn, or it left cover: the game's own exit set the action
        if (s_leanLogs < 40 && ++s_leanLogs) Log("CoverLE1: fire lean ended (" + std::string(s_leanPawn != p ? "another pawn" : "out of cover") + ")");
        s_leanPawn = nullptr; s_lean = 0;
        return;
    }
    if (!inCover) return;
    const uint8_t cur = Field<uint8_t>(p, BioPawn_CoverAction);
    if (fire) {
        s_leanReleaseMs = 0;
        if (!s_leanPawn) {
            s_leanPawn = p;
            s_leanTry = 0;
            s_lean = Field<uint8_t>(p, BioPawn_CoverType) >= 2 ? kLowLeans[0] : kHighLeans[0];
            const std::string before = Bytes(p);
            SetAction(p, s_lean);
            Parms::BoolReturn can{ 0 };
            eb.Call(p, "CanFireWeapon", "BioPawn", &can);
            s_leanAskMs = s_leanTryMs = now;
            if (s_leanLogs < 40 && ++s_leanLogs)
                Log(std::string("CoverLE1: ") + (aim ? "aim" : "fire") + " held in cover with " + eb.NameWithNumber(p) + ": SetCoverAction(" + std::to_string(s_lean) + "), CanFireWeapon " +
                    (can.ReturnValue ? "yes" : "NO") + " (before: " + before + ")");
        } else if (now - s_leanTryMs > 600.0) {   // v0.20.142: still can't fire after 0.6 s: the next lean
            s_leanTryMs = now;
            Parms::BoolReturn can{ 0 };
            eb.Call(p, "CanFireWeapon", "BioPawn", &can);
            const bool low = Field<uint8_t>(p, BioPawn_CoverType) >= 2;
            const uint8_t* list = low ? kLowLeans : kHighLeans;
            const int count = low ? 3 : 2;
            if (!can.ReturnValue && s_leanTry + 1 < count) {
                const uint8_t was = s_lean;
                s_lean = list[++s_leanTry];
                SetAction(p, s_lean);
                s_leanAskMs = now;
                if (s_leanLogs < 40 && ++s_leanLogs)
                    Log("CoverLE1: fire lean: CanFireWeapon still no 0.6 s after " + std::to_string(was) + " (" + Bytes(p) + "); trying " + std::to_string(s_lean));
            }
        } else if (cur != s_lean && now - s_leanAskMs > 250.0) {
            s_leanAskMs = now;
            SetAction(p, s_lean);
            if (s_leanLogs < 40 && ++s_leanLogs) Log("CoverLE1: fire lean: the game set CoverAction " + std::to_string(cur) + "; asked " + std::to_string(s_lean) + " again");
        }
        return;
    }
    if (!s_leanPawn) return;
    if (s_leanReleaseMs <= 0) { s_leanReleaseMs = now + 400.0; return; }
    if (now < s_leanReleaseMs) return;
    if (cur == s_lean) SetAction(p, 0);
    if (s_leanLogs < 40 && ++s_leanLogs) Log("CoverLE1: fire let go: " + eb.NameWithNumber(p) + " back from the lean (CoverAction " + std::to_string(cur) + " -> " + std::to_string(Field<uint8_t>(p, BioPawn_CoverAction)) + ")");
    s_leanPawn = nullptr; s_lean = 0; s_leanReleaseMs = 0;
}
// v0.20.142 (001296: the client's own Kaidan stood upright in low cover, its copy on the host crouched): the squadmate we play
// crouches at low cover (MidLevel) as the AI's own cover does (BioSeqData_UseCover.GetCrouchByCoverType), stands up when it leaves;
// a crouch the game drops is asked again every second (up to 5 times per cover)
APawn* s_ownCrouch = nullptr;
double s_ownCrouchAskMs = 0;
int s_ownCrouchAsks = 0, s_ownCrouchLogs = 0;
void OwnCrouchTick(double now) {
    EngineBridge& eb = EngineBridge::Get();
    APawn* p = eb.PlayerPawn();
    const bool ours = p && eb.IsA(p, "BioPawn") && !eb.IsA(p, "SFXPawn_Player") && !eb.IsDownOrDead(p);
    const bool want = ours && Field<uint8_t>(p, BioPawn_CoverState) != 0 && Field<uint8_t>(p, BioPawn_CoverType) >= 2;
    if (s_ownCrouch && (s_ownCrouch != p || !want)) {
        std::string how;
        if (s_ownCrouch == p) Crouch(p, false, &how);
        if (s_ownCrouchLogs < 30 && ++s_ownCrouchLogs) Log("CoverLE1: our squadmate left low cover: " + (how.empty() ? std::string("another pawn now") : how));
        s_ownCrouch = nullptr;
        return;
    }
    if (!want) return;
    const bool is = (Field<uint32_t>(p, Pawn_CrouchFlags) & Pawn_bIsCrouched) != 0;
    if (s_ownCrouch == p && (is || s_ownCrouchAsks >= 5 || now - s_ownCrouchAskMs < 1000.0)) return;
    if (s_ownCrouch != p) s_ownCrouchAsks = 0;
    s_ownCrouch = p;
    s_ownCrouchAskMs = now;
    ++s_ownCrouchAsks;
    std::string how;
    Crouch(p, true, &how);
    if (s_ownCrouchLogs < 30 && ++s_ownCrouchLogs) Log("CoverLE1: our squadmate " + eb.NameWithNumber(p) + " in low cover crouches (ask " + std::to_string(s_ownCrouchAsks) + "): " + how);
}
// v0.21.104 (D6/D7, F5: "the host doesn't see Player 2's lean; Player 2 aims out of the world"; me1-qa 001725 with 001723's image):
// BioPawn.CanDoCoverAction (native +0xa970e0) gives a lean only from the pawn's CurrentEdge (+0x8BC, an SFXDynamicEdgeMarker and its
// bStand/CrouchLean bits), and the pawn's tick sets CurrentEdge (+0xaa0f07) only when vtable slot 99 (+0x2a05f0) says yes: the top of
// the pawn's Owner chain (+0x194) must lead to a local player controller. Our possessed squadmate kept its old Owner, so it never had
// an edge (Kaidan 'edge none' in slot 1 of the same CoverLink as the host's Shepard, which had SFXDynamicEdgeMarker_0) and every lean
// was refused. While our PlayerController plays a squadmate, that squadmate's Owner is our PC (as UE3's PossessedBy sets it); the
// Owner it had is put back when we stop playing it. Probe `cover owner off|on`.
bool s_ownerOff = false;
APawn* s_ownPawn = nullptr;
UObject* s_ownOrig = nullptr;
uint64_t s_ownEpoch = 0;
int s_ownLogs = 0, s_ownSets = 0;
bool s_ownEdgeLogged = false;
double s_ownSetMs = 0;
void SetOwnerOf(APawn* p, UObject* o) {
    Parms::SetOwner so{ o };
    EngineBridge::Get().Call(p, "SetOwner", "Actor", &so);
}
void OwnerTick(double now) {
    EngineBridge& eb = EngineBridge::Get();
    APawn* me = eb.PlayerPawn();
    UObject* pc = eb.PC();
    const bool want = !s_ownerOff && me && pc && eb.IsLiveObject(me) && !eb.IsPendingKill(me) && eb.IsA(me, "BioPawn") &&
                      !eb.IsA(me, "SFXPawn_Player") && !eb.IsA(me, "BioVehicleBase");
    if (s_ownPawn && (s_ownPawn != me || !want || s_ownEpoch != eb.WorldEpoch())) {
        if (s_ownEpoch == eb.WorldEpoch() && eb.IsLiveObject(s_ownPawn) && Field<UObject*>(s_ownPawn, Actor_Owner) == pc) {
            UObject* back = (s_ownOrig && eb.IsLiveObject(s_ownOrig)) ? s_ownOrig : nullptr;
            SetOwnerOf(s_ownPawn, back);
            if (s_ownLogs < 30 && ++s_ownLogs) Log("CoverLE1: " + eb.NameWithNumber(s_ownPawn) + "'s Owner back to " + (back ? eb.NameWithNumber(back) : std::string("none")) + " (we no longer play it)");
        }
        s_ownPawn = nullptr;
        s_ownOrig = nullptr;
    }
    if (!want) return;
    if (s_ownPawn != me) {
        s_ownPawn = me;
        s_ownOrig = Field<UObject*>(me, Actor_Owner);
        s_ownEpoch = eb.WorldEpoch();
        s_ownEdgeLogged = false;
        s_ownSets = 0;
    }
    if (Field<UObject*>(me, Actor_Owner) != pc) {
        UObject* was = Field<UObject*>(me, Actor_Owner);
        SetOwnerOf(me, pc);
        ++s_ownSets;
        s_ownSetMs = now;
        if (s_ownLogs < 30 && (s_ownSets <= 3 || s_ownSets % 100 == 0) && ++s_ownLogs)
            Log("CoverLE1: " + eb.NameWithNumber(me) + "'s Owner was " + (was && eb.IsLiveObject(was) ? eb.NameWithNumber(was) : std::string("none")) +
                ", now our PlayerController (" + (Field<UObject*>(me, Actor_Owner) == pc ? "taken" : "NOT taken") + ", set " + std::to_string(s_ownSets) +
                " time(s)): its tick finds a cover edge, so the game's own leans work for it");
    }
    if (!s_ownEdgeLogged && now - s_ownSetMs > 2000.0 && (Field<uint32_t>(me, BioPawn_CoverFlags) & BioPawn_bInCover)) {
        s_ownEdgeLogged = true;
        UObject* edge = Field<UObject*>(me, BioPawn_CurrentEdge);
        if (s_ownLogs < 30 && ++s_ownLogs)
            Log("CoverLE1: " + eb.NameWithNumber(me) + " in cover: its cover edge is " + (edge && eb.IsLiveObject(edge) ? eb.NameWithNumber(edge) : std::string("none")));
    }
}

// v0.21.121 (D5 research, the user's decision ceac57ba: "begin the research into the cover data"). The sideways move along cover (and
// the game's own edges for leans) comes from the pawn's SFXModule_Cover (Actor.Modules +0x70), a default subobject only
// Default__SFXPawn_Player has (CoverMod0; Default__BioPawn has only AimAssistMod), so a squadmate never gets one. EXPERIMENT (probe
// `cover module on`, off by default; our own possessed squadmate only): one SFXModule_Cover is made for it the way UnrealScript's `new`
// makes an object (execNew, GNatives[0x11] at +0x11e0c0, calls StaticConstructObject +0x16d610 with (Class, Outer, Name, Flags,
// Template, Error, Template ? INVALID_OBJECT : NULL, NULL)), with Default__SFXPawn_Player.CoverMod0 as its template, the pawn as its
// Outer and GError (+0x16b66c8) as the error device, and added to the pawn's Modules (in place when the array has room, else after
// the engine's appRealloc +0xf23b0, so the engine frees it as its own). Its PostBeginPlay sets its Owner and pawn sizes; on cover entry
// we call PlayerEnteredCover, then PlayerFinishedCoverAlign 0.5 s later, and PlayerLeftCover on exit, as BioPawn's own script does for
// Shepard. The code addresses are checked against their first bytes (this exe, 2.0.0.48602) before any call; a mismatch turns it off.
// The module is never taken out again (that would be the engine's only reference to it; the v0.21.68 lesson).
// v0.21.123 (me1-qa 001769, D5 PASS with both probes: Kaidan slid to both edges in PlayerInCover, leaned round and fired, no crash):
// on by default; `cover module off` turns it off
bool s_moduleOn = true;
struct ModState { uint64_t epoch = 0; UObject* mod = nullptr; bool tried = false, wasInCover = false, aligned = false, ours = false, biasSeeded = false, reported = false; double enterMs = 0; };   // v0.21.134: reported
std::unordered_map<APawn*, ModState> s_mods;
int s_modLogs = 0;
void ModNote(const std::string& s) { if (s_modLogs < 300 && ++s_modLogs) Log("CoverLE1: module: " + s); }

UObject* CoverModuleOf(APawn* p) {
    EngineBridge& eb = EngineBridge::Get();
    const auto& mods = Field<TArray<UObject*>>(p, Actor_Modules);
    for (int32_t i = 0; mods.Data && i < mods.Count && i < 32; ++i)
        if (mods.Data[i] && eb.IsLiveObject(mods.Data[i]) && eb.IsA(mods.Data[i], "SFXModule_Cover")) return mods.Data[i];
    return nullptr;
}

bool CodeMatches(uintptr_t base, uint32_t rva, const uint8_t* sig, size_t n) {
    const auto* at = reinterpret_cast<const uint8_t*>(base + rva);
    if (IsBadReadPtr(at, n)) return false;
    return memcmp(at, sig, n) == 0;
}

UObject* MakeCoverModule(APawn* p) {
    EngineBridge& eb = EngineBridge::Get();
    const uintptr_t base = reinterpret_cast<uintptr_t>(GetModuleHandleW(nullptr));
    static const uint8_t kScoSig[] = { 0x48, 0x8b, 0xc4, 0x4c, 0x89, 0x40, 0x18, 0x56, 0x57, 0x41, 0x54, 0x41 };       // +0x16d610
    static const uint8_t kReallocSig[] = { 0x48, 0x89, 0x5c, 0x24, 0x08, 0x48, 0x89, 0x6c, 0x24, 0x10, 0x48, 0x89 };   // +0xf23b0
    if (!CodeMatches(base, 0x16d610, kScoSig, sizeof kScoSig) || !CodeMatches(base, 0xf23b0, kReallocSig, sizeof kReallocSig)) {
        ModNote("StaticConstructObject / appRealloc not where 2.0.0.48602 has them; module experiment off");
        s_moduleOn = false;
        return nullptr;
    }
    void* const* gerrSlot = reinterpret_cast<void* const*>(base + 0x16b66c8);
    void* gerr = IsBadReadPtr(gerrSlot, 8) ? nullptr : *gerrSlot;
    UClass* cls = eb.FindClass("SFXModule_Cover");
    if (!cls || !gerr) { ModNote(std::string("no ") + (!cls ? "SFXModule_Cover class" : "GError")); return nullptr; }
    // the template: Default__SFXPawn_Player's CoverMod0 (its config values: CoverHeight, SearchDistance ...)
    UObject* tmpl = nullptr;
    if (TArray<UObject*>* objs = eb.GObjects()) {
        for (int32_t i = 0; i < objs->Count && !tmpl; ++i) {
            UObject* o = objs->Data[i];
            if (!o || eb.IsPendingKill(o) || !eb.IsA(o, "SFXModule_Cover")) continue;
            if (eb.FullPath(o, 4).find("Default__SFXPawn_Player") != std::string::npos) tmpl = o;
        }
    }
    using Sco = UObject* (*)(UClass*, UObject*, uint64_t, uint64_t, UObject*, void*, UObject*, void*);
    using Realloc = void* (*)(void*, uint32_t, uint32_t);
    const Sco sco = reinterpret_cast<Sco>(base + 0x16d610);
    const Realloc realloc_ = reinterpret_cast<Realloc>(base + 0xf23b0);
    UObject* mod = sco(cls, p, 0ull /*NAME_None*/, 0ull, tmpl, gerr, tmpl ? reinterpret_cast<UObject*>(static_cast<intptr_t>(-1)) : nullptr, nullptr);
    if (!mod || !eb.IsLiveObject(mod)) { ModNote("StaticConstructObject gave none for " + eb.NameWithNumber(p)); return nullptr; }
    auto& arr = Field<TArray<UObject*>>(p, Actor_Modules);
    const int32_t was = arr.Count, max = arr.Max;
    if (arr.Count >= arr.Max) {
        const int32_t newMax = arr.Count + 4;
        void* nd = realloc_(arr.Data, static_cast<uint32_t>(newMax * sizeof(UObject*)), 16);
        if (!nd) { ModNote("appRealloc failed; the module is left unattached"); return nullptr; }
        arr.Data = static_cast<UObject**>(nd);
        arr.Max = newMax;
    }
    arr.Data[arr.Count++] = mod;
    Field<AActor*>(mod, Module_Owner) = p;
    eb.Call(mod, "PostBeginPlay", "SFXModule_Cover", nullptr);
    ModNote("made " + eb.NameWithNumber(mod) + " for " + eb.NameWithNumber(p) + " from template " + (tmpl ? eb.FullPath(tmpl, 3) : std::string("none (class default)")) +
            "; Modules " + std::to_string(was) + " -> " + std::to_string(arr.Count) + " (max " + std::to_string(max) + " -> " + std::to_string(arr.Max) + ")");
    return mod;
}

std::string ModInfo(UObject* mod) {
    EngineBridge& eb = EngineBridge::Get();
    const auto& em = Field<TArray<UObject*>>(mod, ModuleCover_EdgeMarkers);
    char b[120];
    snprintf(b, sizeof b, "edges %d, flags 0x%X (enabled/left/right)", em.Count, Field<uint32_t>(mod, ModuleCover_Flags));
    (void)eb;
    return b;
}

void ModuleTick(double now) {
    if (!s_moduleOn) return;
    EngineBridge& eb = EngineBridge::Get();
    APawn* me = eb.PlayerPawn();
    if (!me || !eb.PC() || !eb.IsLiveObject(me) || !eb.IsA(me, "BioPawn") || eb.IsA(me, "SFXPawn_Player") || eb.IsDownOrDead(me)) return;
    ModState& m = s_mods[me];
    if (m.epoch != eb.WorldEpoch()) { m = ModState{}; m.epoch = eb.WorldEpoch(); }
    if (m.mod && !eb.IsLiveObject(m.mod)) m.mod = nullptr;
    if (!m.mod) {
        if (UObject* has = CoverModuleOf(me)) m.mod = has;
        else if (!m.tried) { m.tried = true; m.mod = MakeCoverModule(me); m.ours = m.mod != nullptr; }
        if (!m.mod) return;
    }
    if (!m.ours) return;   // a pawn with its own module (the game feeds it)
    const bool inCover = (Field<uint32_t>(me, BioPawn_CoverFlags) & BioPawn_bInCover) != 0;
    if (inCover && !m.wasInCover) {
        eb.Call(m.mod, "PlayerEnteredCover", "SFXModule_Cover", nullptr);
        m.enterMs = now; m.aligned = false; m.biasSeeded = false; m.reported = false;
        ModNote(eb.NameWithNumber(me) + " entered cover: PlayerEnteredCover; " + ModInfo(m.mod));
    }
    if (inCover && !m.aligned && now - m.enterMs > 500.0) {
        m.aligned = true;
        eb.Call(m.mod, "PlayerFinishedCoverAlign", "SFXModule_Cover", nullptr);
        ModNote(eb.NameWithNumber(me) + ": PlayerFinishedCoverAlign; " + ModInfo(m.mod));
    }
    // v0.21.122 (me1-qa 001767: with our module the pawn had edges 2 / flags 0x7 and an edge, yet A/D still gave move dir 0): the PC's
    // DetermineLeanDirection (+0xc73900) turns the stick into a lean bias only from the bias it already has (left from 2, right from 1;
    // a bias of 0 stays 0), and UpdatePlayerPosture moves only toward that bias. Shepard's cover entry seeds it (BioPawn.OnExitedAimback:
    // SetCoverLeanBias(CanDoCoverAction(LeanLeft) ? Left : Right)); our squadmate's entry through OnEnteredCover doesn't, so while our PC
    // is in PlayerInCover and the bias is 0 we seed it the same way, once per cover entry
    if (inCover && !m.biasSeeded && PcInCover() && Field<uint8_t>(me, BioPawn_CoverLeanBias) == 0) {
        m.biasSeeded = true;
        Parms::CanDoCoverAction c{ 3, {}, 0, 0, 0 };
        eb.Call(me, "CanDoCoverAction", "BioPawn", &c);
        Parms::ChangeQuickSlot bias{ static_cast<uint8_t>(c.ReturnValue ? 1 : 2) };   // one byte, as SetCoverLeanBias(ECoverDirection)
        eb.Call(me, "SetCoverLeanBias", "BioPawn", &bias);
        ModNote(eb.NameWithNumber(me) + ": lean bias seeded to " + std::to_string(bias.eSlot) + " (CanDoCoverAction(LeanLeft) " + (c.ReturnValue ? "y" : "n") +
                "), now " + std::to_string(Field<uint8_t>(me, BioPawn_CoverLeanBias)));
    }
    // v0.21.134 (F5: P3's log, 25 Nov 23:34, had this line on every tick of the 100 ms window, 9 per entry, so the 60-line cap ran out
    // before the drone fight): once per entry
    if (inCover && m.aligned && !m.reported && now - m.enterMs > 1500.0) {
        m.reported = true;
        UObject* edge = Field<UObject*>(me, BioPawn_CurrentEdge);
        ModNote(eb.NameWithNumber(me) + " 1.5 s in cover: " + ModInfo(m.mod) + ", its edge " + (edge && eb.IsLiveObject(edge) ? eb.NameWithNumber(edge) : std::string("none")));
    }
    if (!inCover && m.wasInCover) {
        eb.Call(m.mod, "PlayerLeftCover", "SFXModule_Cover", nullptr);
        ModNote(eb.NameWithNumber(me) + " left cover: PlayerLeftCover");
    }
    m.wasInCover = inCover;
}
bool HasOurModule(APawn* p) {
    auto it = s_mods.find(p);
    return it != s_mods.end() && it->second.mod && it->second.ours && EngineBridge::Get().IsLiveObject(it->second.mod);
}

// v0.21.106/107 (D6/D7, me1-qa 001729: our possessed Kaidan has no SFXModule_Cover, only SFXModule_AimAssistTarget; the host's Shepard has
// SFXModule_Cover {edges 2, flags 0x7} and an edge). CanDoCoverAction's jump table (+0xa974a0): the left/right actions (BlindLeft/Right,
// LeanLeft/Right, PeekLeft/Right: 1-4, 9, 10) need CurrentEdge and its stand/crouch lean bits; PopUp/BlindUp/PeekUp (7, 8, 11) need
// nCoverLeanFlags bit 0x2. A henchman has no module to keep either, so while it is in cover, one SFXDynamicEdgeMarker of ours (spawned
// by class, collision off) follows it, faces out of the cover (-CoverNormal), has every lean bit on and is its CurrentEdge (the pawn
// tick never clears an edge it didn't find); at mid-level cover nCoverLeanFlags gets 0x2. Out of cover: CurrentEdge none.
// v0.21.106 (probe, 001731): our own possessed squadmate's leans pass CanDoCoverAction (1-4 y) and the camera peeks out (D7).
// v0.21.107: on by default for it, and the same for every copy of another player's squadmate in cover (ApplyCover), for D6 (the host's
// copy had edge none and no lean pose). `cover edge off|on` switches both; off destroys the markers.
bool s_edgeOn = true;
struct EdgeOf { UObject* marker = nullptr; uint64_t epoch = 0; bool set = false; };
std::unordered_map<APawn*, EdgeOf> s_edges;
int s_edgeLogs = 0;
constexpr size_t EdgeMarker_Flags = 0x02A8;   // ASFXDynamicEdgeMarker: bInitialized 0x1, ... bStandLeanLeft 0x8, bStandLeanRight 0x10, bCrouchLeanLeft 0x20, bCrouchLeanRight 0x40
void EdgeNote(const std::string& s) { if (s_edgeLogs < 40 && ++s_edgeLogs) Log("CoverLE1: edge: " + s); }

// want = the pawn is in cover and should have our edge now
void EdgeApply(APawn* p, bool want) {
    EngineBridge& eb = EngineBridge::Get();
    if (!p) return;
    EdgeOf& e = s_edges[p];
    if (e.epoch != eb.WorldEpoch()) { e = EdgeOf{}; e.epoch = eb.WorldEpoch(); }   // a new world: its actors are gone
    if (e.marker && !eb.IsLiveObject(e.marker)) { e.marker = nullptr; e.set = false; }
    const bool live = eb.IsLiveObject(p) && !eb.IsPendingKill(p) && eb.IsA(p, "BioPawn");
    if (!live) { e.set = false; return; }
    UObject*& cur = Field<UObject*>(p, BioPawn_CurrentEdge);
    if (!want) {
        if (e.set && e.marker && cur == e.marker) { cur = nullptr; EdgeNote(eb.NameWithNumber(p) + "'s edge cleared"); }
        e.set = false;
        return;
    }
    if (cur && cur != e.marker && eb.IsLiveObject(cur)) return;   // the game gives this pawn its own edge (it has an SFXModule_Cover)
    if (!e.marker) {
        UClass* cls = eb.FindClass("SFXDynamicEdgeMarker");
        if (!cls) { EdgeNote("no SFXDynamicEdgeMarker class loaded"); return; }
        const FVector at = eb.Location(p);
        Parms::ActorSpawn sp{};
        sp.SpawnClass = cls;
        sp.SpawnOwner = p;
        sp.SpawnLocation = { at.X, at.Y, at.Z };
        sp.bNoCollisionFail = 1;
        eb.Call(p, "Spawn", "Actor", &sp);
        e.marker = static_cast<UObject*>(sp.ReturnValue);
        if (!e.marker) { EdgeNote("Actor.Spawn(SFXDynamicEdgeMarker) returned None for " + eb.NameWithNumber(p)); return; }
        Parms::SetCollision sc{ 0u, 0u, 0u };
        eb.Call(e.marker, "SetCollision", "Actor", &sc);
        EdgeNote("spawned " + eb.NameWithNumber(e.marker) + " for " + eb.NameWithNumber(p));
    }
    const FVector at = eb.Location(p);
    Parms::SetLocation sl{ { at.X, at.Y, at.Z }, 0 };
    eb.Call(e.marker, "SetLocation", "Actor", &sl);
    const FVector n = Field<FVector>(p, BioPawn_CoverNormal);
    if (n.X != 0.0f || n.Y != 0.0f) {
        const int32_t yaw = static_cast<int32_t>(std::atan2(-n.Y, -n.X) * (32768.0 / 3.14159265358979)) & 0xFFFF;
        Parms::SetRotation sr{ { 0, yaw, 0 }, 0 };
        eb.Call(e.marker, "SetRotation", "Actor", &sr);
    }
    Field<uint32_t>(e.marker, EdgeMarker_Flags) |= 0x1u | 0x8u | 0x10u | 0x20u | 0x40u;
    cur = e.marker;
    if (Field<uint8_t>(p, BioPawn_CoverType) == 2) Field<int32_t>(p, BioPawn_CoverLeanFlags) |= 0x2;   // mid-level cover: pop-up
    if (!e.set) {
        e.set = true;
        EdgeNote(eb.NameWithNumber(p) + " in cover (type " + std::to_string(Field<uint8_t>(p, BioPawn_CoverType)) + "): its edge is " +
                 eb.NameWithNumber(e.marker) + ", every lean bit on");
    }
}
bool EdgeIsOn() { return s_edgeOn; }

// v0.21.108 (D6, me1-qa 001735: on the host's copy of the client's Kaidan, the henchman tree's cover BlendStates took the right child
// ('CoverSwitch' active 1 / target 1 / last 1, 'CoverDir' active 1) but their child weights stayed on the old child (NoCover w1.00,
// Left w1.00), so the whole cover branch had weight 0 and the copy never showed cover or a lean; 001618 saw the same). EXPERIMENT
// (probe `cover blend on`, off by default): each tick, on a copy, every BioAnimNodeBlendState driven by a CombatBehavior whose own blend
// isn't running (m_bIsBlending off) and whose child weights don't match its m_nActiveChild has them moved there over ~0.25 s. Only the
// weights are written; nothing is detached or replaced.
// v0.21.112 (me1-qa 001743, D6 PASS with the probe: the host saw Kaidan lean out right of the rock, pistol aimed, then back in cover): on
// by default; `cover blend off` turns it off
bool s_blendOn = true;
bool BlendIsOn() { return s_blendOn; }
// v0.21.109 (001737: with the weights following, the copy showed a real cover pose, but no lean: 'CoverRight' was on Exit 2 s after the
// action and its CB_CoverRight* sequences sat at t0, stopped): a native BlendState switch also starts the new child's sequence, which
// our weight move didn't, so the lean's Enter never played (and never ended). When a followed node's active child changes to an
// AnimNodeSequence, that sequence is played from its start (its own looping flag, rate 1); each switch is logged with the pawn's lean
// states (eLeanAnimationState / eDesiredLeanAnimationState) and CoverAction.
struct CopyBlend { uint64_t epoch = 0; AnimRefLE1::Kept kept; UObject* mesh = nullptr; std::vector<UObject*> nodes; std::vector<int> lastActive; double findMs = 0, lastMs = 0; int logs = 0; };
std::unordered_map<APawn*, CopyBlend> s_blends;
// v0.21.110 (001739: CoverRight went Enter -> Exit with no Loop, our lines reading 'desired 0' while the watch read 'desired 2'): the
// copy's tick writes eDesiredLeanAnimationState itself (+0xab0f30): for a pawn no local player drives (slot 99 no), desired = 2 only
// while nCoverLeanRequests (+0x9B0, ABioPawn) > 0, eCoverState > 1 (a lean or pop-up) and its modal active isn't a certain class, else
// 0. An AI-off copy never requests a lean, so its lean always exited. While a copy's cover state is a lean (eCoverState > 1, which
// SyncPose sets from its player), its nCoverLeanRequests is held at 1; back to 0 when the lean ends (only what we set).
std::unordered_map<APawn*, bool> s_leanReq;
void HoldLeanRequest(APawn* copy) {
    EngineBridge& eb = EngineBridge::Get();
    int32_t& req = Field<int32_t>(copy, BioPawn_CoverLeanRequests);
    const bool leaning = (Field<uint32_t>(copy, BioPawn_CoverFlags) & BioPawn_bInCover) && Field<uint8_t>(copy, BioPawn_CoverState) > 1 && !eb.IsDownOrDead(copy);
    bool& ours = s_leanReq[copy];
    static int s_reqLogs = 0;
    if (leaning) {
        if (req < 1) {
            if (s_reqLogs < 40 && ++s_reqLogs)
                Log("CoverLE1: blend: " + eb.NameWithNumber(copy) + " lean request " + std::to_string(req) + " -> 1 (state " + std::to_string(Field<uint8_t>(copy, BioPawn_CoverState)) +
                    ", desired lean " + std::to_string(Field<uint8_t>(copy, BioPawn_DesiredLeanState)) + ")");
            req = 1;
            if (!ours && s_reqLogs < 40 && ++s_reqLogs)
                Log("CoverLE1: blend: " + eb.NameWithNumber(copy) + " leans (state " + std::to_string(Field<uint8_t>(copy, BioPawn_CoverState)) +
                    "): its lean request held at 1, so its own tick keeps the desired lean");
            ours = true;
        }
    } else if (ours) {
        if (req == 1) req = 0;
        ours = false;
    }
}

void FollowBlends(APawn* copy) {
    if (!s_blendOn) return;
    EngineBridge& eb = EngineBridge::Get();
    HoldLeanRequest(copy);   // v0.21.110
    CopyBlend& cb = s_blends[copy];
    if (cb.epoch != eb.WorldEpoch()) { cb = CopyBlend{}; cb.epoch = eb.WorldEpoch(); }
    const double now = EngineBridge::NowMs();
    UObject* mesh = Field<UObject*>(copy, Pawn_Mesh);
    const bool stale = !cb.kept.Holds(copy);   // v0.21.344 (E4014-1)
    if (stale && !cb.nodes.empty()) {
        static int s_treeLogs = 0;
        if (s_treeLogs < 40 && ++s_treeLogs) Log("CoverLE1: " + eb.NameWithNumber(copy) + "'s anim tree isn't the one we knew: its nodes are looked up again");
    }
    if (mesh != cb.mesh || stale || (cb.nodes.empty() && now - cb.findMs > 2000.0)) {
        cb.mesh = mesh; cb.findMs = now; cb.nodes.clear();
        UObject* root = (mesh && eb.IsLiveObject(mesh) && eb.IsA(mesh, "SkeletalMeshComponent")) ? Field<UObject*>(mesh, SkelMeshComp_Animations) : nullptr;
        std::vector<UObject*> stack{ root }, seen;
        while (!stack.empty() && seen.size() < 800) {
            UObject* n = stack.back(); stack.pop_back();
            if (!n || !eb.IsLiveObject(n) || std::find(seen.begin(), seen.end(), n) != seen.end()) continue;
            seen.push_back(n);
            if (eb.IsA(n, "BioAnimNodeBlendState")) {
                UObject* beh = Field<UObject*>(n, BlendState_Behavior);
                if (beh && eb.IsLiveObject(beh) && eb.IsA(beh, "BioAnimNodeBlendStateCombatBehavior")) cb.nodes.push_back(n);
            }
            if (!eb.IsA(n, "AnimNodeBlendBase")) continue;
            const auto& ch = Field<TArray<uint8_t>>(n, AnimBlend_Children);
            for (int i = 0; i < ch.Count && ch.Data; ++i) stack.push_back(*reinterpret_cast<UObject* const*>(ch.Data + i * AnimBlendChild_Size + AnimBlendChild_Anim));
        }
        if (cb.logs < 3 && ++cb.logs) Log("CoverLE1: blend: " + eb.NameWithNumber(copy) + " has " + std::to_string(cb.nodes.size()) + " combat BlendState node(s) to follow");
        cb.kept.Keep(copy, cb.nodes);
        cb.lastActive.assign(cb.nodes.size(), -1);
        for (size_t k = 0; k < cb.nodes.size(); ++k) cb.lastActive[k] = Field<int32_t>(cb.nodes[k], BlendState_ActiveChild);
    }
    static int s_playLogs = 0;
    for (size_t k = 0; k < cb.nodes.size() && k < cb.lastActive.size(); ++k) {   // v0.21.109: a switch plays the new child's sequence
        UObject* n = cb.nodes[k];
        const int act = Field<int32_t>(n, BlendState_ActiveChild);
        if (act == cb.lastActive[k]) continue;
        const int was = cb.lastActive[k];
        cb.lastActive[k] = act;
        const auto& ch = Field<TArray<uint8_t>>(n, AnimBlend_Children);
        if (!ch.Data || act < 0 || act >= ch.Count) continue;
        UObject* c = *reinterpret_cast<UObject* const*>(ch.Data + act * AnimBlendChild_Size + AnimBlendChild_Anim);
        std::string what = "a " + std::string(c && eb.IsLiveObject(c) ? eb.Name(eb.ClassOf(c)) : "none");
        if (c && eb.IsLiveObject(c) && eb.IsA(c, "AnimNodeSequence")) {
            Parms::PlayAnim pa{ (Field<uint32_t>(c, AnimSeq_Flags) & 0x2u) ? 1u : 0u, 1.0f, 0.0f };
            eb.Call(c, "PlayAnim", "AnimNodeSequence", &pa);
            what = "sequence " + eb.FNameToString(Field<FNameRaw>(c, AnimSeq_Name)) + " played" + (pa.bLoop ? " (looping)" : "");
        }
        if (s_playLogs < 60 && ++s_playLogs)
            Log("CoverLE1: blend: " + eb.NameWithNumber(copy) + "'s '" + eb.FNameToString(Field<FNameRaw>(n, AnimNode_NodeName)) + "' child " + std::to_string(was) +
                " -> " + std::to_string(act) + ": " + what + "; lean " + std::to_string(Field<uint8_t>(copy, BioPawn_LeanAnimState)) + " (desired " +
                std::to_string(Field<uint8_t>(copy, BioPawn_DesiredLeanState)) + "), action " + std::to_string(Field<uint8_t>(copy, BioPawn_CoverAction)));
    }
    const double dt = cb.lastMs > 0 ? std::min(0.1, (now - cb.lastMs) / 1000.0) : 0.016;
    cb.lastMs = now;
    const float step = static_cast<float>(dt / 0.25);
    static int s_moveLogs = 0;
    for (UObject* n : cb.nodes) {
        if (Field<uint32_t>(n, BioBlend_Flags) & 0x1u) continue;   // its own blend runs
        auto& ch = Field<TArray<uint8_t>>(n, AnimBlend_Children);
        const int act = Field<int32_t>(n, BlendState_ActiveChild);
        if (!ch.Data || act < 0 || act >= ch.Count) continue;
        bool moved = false;
        for (int i = 0; i < ch.Count; ++i) {
            float& w = *reinterpret_cast<float*>(ch.Data + i * AnimBlendChild_Size + AnimBlendChild_Weight);
            const float want = i == act ? 1.0f : 0.0f;
            if (std::fabs(w - want) < 0.001f) continue;
            w = w < want ? std::min(want, w + step) : std::max(want, w - step);
            moved = true;
        }
        if (moved && s_moveLogs < 40 && ++s_moveLogs)
            Log("CoverLE1: blend: " + eb.NameWithNumber(copy) + "'s '" + eb.FNameToString(Field<FNameRaw>(n, AnimNode_NodeName)) + "' weights moved toward child " + std::to_string(act));
    }
}
bool InCoverNow(APawn* p) {
    return p && (Field<uint32_t>(p, BioPawn_CoverFlags) & BioPawn_bInCover) && !EngineBridge::Get().IsDownOrDead(p);
}
void EdgeTick() {   // our own possessed squadmate (copies: ApplyCover)
    EngineBridge& eb = EngineBridge::Get();
    APawn* me = eb.PlayerPawn();
    const bool ours = me && eb.PC() && eb.IsLiveObject(me) && eb.IsA(me, "BioPawn") && !eb.IsA(me, "SFXPawn_Player");
    if (ours) EdgeApply(me, s_edgeOn && InCoverNow(me) && !HasOurModule(me));   // v0.21.121: not with a real cover module
    // a pawn we played before: its edge off once we don't play it (a copy's ApplyCover takes it over if it is one)
    static APawn* s_last = nullptr;
    if (s_last && s_last != me) { EdgeApply(s_last, false); }
    s_last = ours ? me : nullptr;
}
void EdgeAllOff() {
    EngineBridge& eb = EngineBridge::Get();
    for (auto& [p, e] : s_edges) {
        if (e.epoch != eb.WorldEpoch()) continue;
        if (eb.IsLiveObject(p) && e.marker && Field<UObject*>(p, BioPawn_CurrentEdge) == e.marker) Field<UObject*>(p, BioPawn_CurrentEdge) = nullptr;
        if (e.marker && eb.IsLiveObject(e.marker)) { Parms::BoolReturn d{ 0 }; eb.Call(e.marker, "Destroy", "Actor", &d); }
    }
    s_edges.clear();
}

void PoseTick(double now) {
    EngineBridge& eb = EngineBridge::Get();
    if (s_poseUntilMs <= 0) return;
    if (now >= s_poseUntilMs || !Live(s_pose)) { Log("CoverLE1: pose done"); s_poseUntilMs = 0; s_pose = nullptr; s_poseNodeObj = nullptr; return; }
    if (!s_poseNodeObj || !AnimRefLE1::Same(s_poseNodeId)) { s_poseNodeObj = FindAnimNode(s_pose, s_poseNode); s_poseNodeId = AnimRefLE1::Of(s_poseNodeObj); }
    UObject* n = s_poseNodeObj;
    if (!n) { if (s_poseLogs < 5 && ++s_poseLogs) Log("CoverLE1: pose: no node '" + s_poseNode + "' on " + eb.NameWithNumber(s_pose)); return; }
    int before = -1;
    if (eb.IsA(n, "AnimNodeBlendList")) {
        before = Field<int32_t>(n, AnimBlendList_ActiveChild);
        if (before != s_poseChild) { Parms::SetActiveChild a{ s_poseChild, 0.2f }; eb.Call(n, "SetActiveChild", "AnimNodeBlendList", &a); }
    } else if (eb.IsA(n, "BioAnimNodeBlendState")) {
        before = Field<int32_t>(n, BlendState_ActiveChild);
        Field<int32_t>(n, BlendState_ActiveChild) = s_poseChild;
        Field<int32_t>(n, BioBlend_TargetChild) = s_poseChild;
    } else { if (s_poseLogs < 5 && ++s_poseLogs) Log("CoverLE1: pose: '" + s_poseNode + "' is a " + eb.Name(eb.ClassOf(n)) + ", not a blend list or state"); return; }
    if (before != s_poseChild && s_poseLogs < 30 && ++s_poseLogs)
        Log("CoverLE1: pose: " + eb.NameWithNumber(s_pose) + " '" + s_poseNode + "' was on child " + std::to_string(before) + "; set to " + std::to_string(s_poseChild));
}

// v0.20.139: the nearest slot to `at` of the loaded CoverLinks (all, or those named `name`), by CoverLink.GetSlotLocation
bool NearestSlot(const FVector& at, const std::string& name, int onlySlot, UObject*& link, int& slot, FVector& where, float& dist, int& links) {
    EngineBridge& eb = EngineBridge::Get();
    UClass* cls = eb.FindClass("CoverLink");
    TArray<UObject*>* objs = eb.GObjects();
    link = nullptr; slot = -1; dist = 1e30f; links = 0;
    for (int32_t i = 0; cls && objs && i < objs->Count; ++i) {
        UObject* o = objs->Data[i];
        if (!o || !eb.IsA(o, cls) || eb.IsPendingKill(o) || strncmp(eb.Name(o), "Default__", 9) == 0) continue;
        if (!name.empty() && eb.NameWithNumber(o) != name) continue;
        ++links;
        const auto& slots = Field<TArrayRaw>(o, CoverLink_Slots);
        for (int32_t k = 0; k < slots.Count && k < 64; ++k) {
            if (onlySlot >= 0 && k != onlySlot) continue;
            Parms::CoverSlotLocation sl{ k, 0, {} };
            if (!eb.Call(o, "GetSlotLocation", "CoverLink", &sl)) continue;
            const FVector w(sl.ReturnValue.X, sl.ReturnValue.Y, sl.ReturnValue.Z);
            const float d = (w - at).Size();
            if (d < dist) { dist = d; link = o; slot = k; where = w; }
        }
    }
    return link != nullptr;
}
} // namespace

void Probe(const std::string& arg) {
    EngineBridge& eb = EngineBridge::Get();
    char cmd[16] = {0}, who[64] = {0};
    int a = -1, b = -1, c = -1;
    float s = 0.0f;
    const int n = sscanf(arg.c_str(), "%15s %63s %d %d %d %f", cmd, who, &a, &b, &c, &s);
    const std::string c0 = cmd;
    if (c0 == "module") {   // v0.21.121: cover module on|off (a real SFXModule_Cover for our possessed squadmate)
        const std::string v = who;
        if (v == "on") s_moduleOn = true; else if (v == "off") s_moduleOn = false;
        APawn* me = eb.PlayerPawn();
        UObject* mod = me && eb.IsA(me, "BioPawn") ? CoverModuleOf(me) : nullptr;
        const auto* arr = me ? &Field<TArray<UObject*>>(me, Actor_Modules) : nullptr;
        Log(std::string("CoverLE1: probe module ") + (s_moduleOn ? "on" : "off") + ": our pawn " + (me ? eb.NameWithNumber(me) : std::string("none")) +
            (arr ? ", Modules " + std::to_string(arr->Count) + " (max " + std::to_string(arr->Max) + ")" : std::string()) +
            ", cover module " + (mod ? eb.NameWithNumber(mod) + " (" + ModInfo(mod) + ")" : std::string("none")));
        return;
    }
    if (c0 == "slide") {   // v0.21.117: cover slide on|off (A/D set our squadmate's CoverMoveDirection in cover)
        const std::string v = who;
        if (v == "on") s_slideOn = true; else if (v == "off") s_slideOn = false;
        Log(std::string("CoverLE1: probe slide ") + (s_slideOn ? "on" : "off"));
        return;
    }
    if (c0 == "pcstate") {   // v0.21.115: cover pcstate off|on (our PC to PlayerInCover when our squadmate is in cover)
        const std::string v = who;
        if (v == "off") s_pcStateOff = true; else if (v == "on") s_pcStateOff = false;
        Log(std::string("CoverLE1: probe pcstate ") + (s_pcStateOff ? "off" : "on") + ", our PC in PlayerInCover " + (s_pcInCover ? "yes" : "no"));
        return;
    }
    if (c0 == "pc") {   // v0.21.114 (D5, 001749: the client's cover camera looked back at its squadmate; A/D in cover moved nothing):
                        // what BioPlayerController.PlayerInCover.PlayerMove (SFXGame.txt #28310) reads, for our pawn
        APawn* me = eb.PlayerPawn();
        UObject* pc = eb.PC();
        if (!me || !pc || !eb.IsA(me, "BioPawn")) { Log("CoverLE1: probe pc: no pawn of ours"); return; }
        Parms::NameReturn sn{};
        const bool st = eb.Call(pc, "GetStateName", "Object", &sn);
        const FRotator pr = Field<FRotator>(pc, Actor_Rotation), mr = eb.Rotation(me);
        const FVector n = Field<FVector>(me, BioPawn_CoverNormal);
        const double k = 3.14159265358979 / 32768.0;
        const double vx = std::cos(pr.Yaw * k), vy = std::sin(pr.Yaw * k);
        const double nl = std::sqrt(static_cast<double>(n.X) * n.X + static_cast<double>(n.Y) * n.Y);
        const double camDot = nl > 0 ? (vx * -n.X + vy * -n.Y) / nl : 0.0;   // PlayerMove's NoZDot(Vector(Rotation), -CoverNormal)
        Parms::AtEdgeSlot al{ 15.0f, 0, 0 }, ar{ 15.0f, 0, 0 };
        Parms::BoolReturn pl{ 0 }, prr{ 0 };
        eb.Call(me, "IsAtLeftEdgeSlot", "BioPawn", &al);
        eb.Call(me, "IsAtRightEdgeSlot", "BioPawn", &ar);
        eb.Call(me, "IsPastLeftEdgeSlot", "BioPawn", &pl);
        eb.Call(me, "IsPastRightEdgeSlot", "BioPawn", &prr);
        char b[420];
        snprintf(b, sizeof b, "CoverLE1: probe pc: %s state %s; PC yaw %.1f, pawn yaw %.1f, CoverNormal (%.2f, %.2f, %.2f), camera dot %.2f (PlayerMove turns to aimback below 0.3 standing / 0 mid); "
                 "at left/right edge %u/%u, past left/right %u/%u; ",
                 eb.NameWithNumber(pc).c_str(), st ? eb.FNameToString(sn.ReturnValue).c_str() : "?", (pr.Yaw & 0xFFFF) * 360.0 / 65536.0, (mr.Yaw & 0xFFFF) * 360.0 / 65536.0,
                 n.X, n.Y, n.Z, camDot, al.ReturnValue, ar.ReturnValue, pl.ReturnValue, prr.ReturnValue);
        UObject* in = Field<UObject*>(pc, PlayerController_PlayerInput);
        char ib[220] = "";
        if (in && eb.IsLiveObject(in) && eb.IsA(in, "PlayerInput"))
            snprintf(ib, sizeof ib, "; input: RemappedJoyRight %.2f, RemappedJoyUp %.2f, RawJoyRight %.2f, RawJoyUp %.2f, aStrafe %.1f, aBaseY %.1f",
                     Field<float>(pc, BioPC_RemappedJoyRight), Field<float>(pc, BioPC_RemappedJoyUp), Field<float>(in, PlayerInput_RawJoyRight),
                     Field<float>(in, PlayerInput_RawJoyUp), Field<float>(in, PlayerInput_aStrafe), Field<float>(in, PlayerInput_aBaseY));
        Log(std::string(b) + Bytes(me) + ib);   // v0.21.116: the input axes
        return;
    }
    if (c0 == "leave") {   // v0.21.113: cover leave (the game's TryExitCover, SFXGame.txt #26465, which TapAction calls in cover:
                           // PC.PushOffCover + Pawn.LeaveCover; exec input never reaches ProcessEvent, so the relay can't tap it)
        APawn* me = eb.PlayerPawn();
        UObject* pc = eb.PC();
        if (!me || !pc || !eb.IsA(me, "BioPawn")) { Log("CoverLE1: probe leave: no pawn of ours"); return; }
        const std::string before = Bytes(me);
        const bool push = eb.IsA(pc, "BioPlayerController") && eb.Call(pc, "PushOffCover", "BioPlayerController", nullptr);
        const bool leave = eb.Call(me, "LeaveCover", "BioPawn", nullptr);
        Log("CoverLE1: probe leave: " + eb.NameWithNumber(me) + " PushOffCover " + (push ? "called" : "FAILED") + ", LeaveCover " + (leave ? "called" : "FAILED") +
            "; before: " + before + "; after: " + Bytes(me));
        return;
    }
    if (c0 == "nodecheck") {   // v0.21.345: cover nodecheck old|new (E4014-1; old can crash the game, that is its use)
        const std::string v = who;
        if (v == "old") AnimRefLE1::g_oldCheck = true; else if (v == "new") AnimRefLE1::g_oldCheck = false;
        Log(std::string("CoverLE1: probe nodecheck: ") + (AnimRefLE1::g_oldCheck ? "OLD (a live object at the address is enough; can crash)" : "new"));
        return;
    }
    if (c0 == "blend") {   // v0.21.108: cover blend on|off (copies' combat BlendState weights follow their active child)
        const std::string v = who;
        if (v == "on") s_blendOn = true; else if (v == "off") s_blendOn = false;
        Log(std::string("CoverLE1: probe blend ") + (s_blendOn ? "on" : "off") + ": " + std::to_string(s_blends.size()) + " copy(ies) seen");
        return;
    }
    if (c0 == "edge") {   // v0.21.106/107: cover edge on|off (our edge markers for squadmates in cover without an SFXModule_Cover)
        const std::string v = who;
        if (v == "on") s_edgeOn = true;
        else if (v == "off") { s_edgeOn = false; EdgeAllOff(); }
        APawn* me = eb.PlayerPawn();
        UObject* edge = me && eb.IsA(me, "BioPawn") ? Field<UObject*>(me, BioPawn_CurrentEdge) : nullptr;
        char b[220];
        snprintf(b, sizeof b, "CoverLE1: probe edge %s: our pawn %s, its edge %s, lean flags 0x%X, cover type %u; %zu pawn(s) with a marker of ours",
                 s_edgeOn ? "on" : "off", me ? eb.NameWithNumber(me).c_str() : "none", edge && eb.IsLiveObject(edge) ? eb.NameWithNumber(edge).c_str() : "none",
                 me && eb.IsA(me, "BioPawn") ? Field<int32_t>(me, BioPawn_CoverLeanFlags) : 0, me && eb.IsA(me, "BioPawn") ? Field<uint8_t>(me, BioPawn_CoverType) : 0,
                 s_edges.size());
        Log(b);
        return;
    }
    if (c0 == "owner") {   // v0.21.104: cover owner off|on (our possessed squadmate's Owner = our PC, for its cover edge)
        const std::string v = who;
        if (v == "off") s_ownerOff = true; else if (v == "on") s_ownerOff = false;
        APawn* me = eb.PlayerPawn();
        UObject* own = me ? Field<UObject*>(me, Actor_Owner) : nullptr;
        UObject* edge = me && eb.IsA(me, "BioPawn") ? Field<UObject*>(me, BioPawn_CurrentEdge) : nullptr;
        Log(std::string("CoverLE1: probe owner ") + (s_ownerOff ? "off" : "on") + ": our pawn " + (me ? eb.NameWithNumber(me) : std::string("none")) +
            ", its Owner " + (own && eb.IsLiveObject(own) ? eb.NameWithNumber(own) : std::string("none")) + ", its cover edge " +
            (edge && eb.IsLiveObject(edge) ? eb.NameWithNumber(edge) : std::string("none")) + ", sets " + std::to_string(s_ownSets));
        return;
    }
    if (c0 == "off") {
        s_watchUntilMs = s_setUntilMs = 0;
        s_watch = s_set = nullptr;
        Log("CoverLE1: probe off");
        return;
    }
    if (c0 == "aim") {   // v0.21.15 (me1-qa: the relay can't hold the right mouse button): cover aim <s> holds the aim key's
        // BioPlayerInput.bWantsToZoom on our PlayerInput for <s> seconds (default 2), written every tick before the lean check reads it
        const float secs = who[0] ? static_cast<float>(std::atof(who)) : 2.0f;
        s_aimUntilMs = EngineBridge::NowMs() + 1000.0 * std::max(0.1f, std::min(secs, 30.0f));
        s_aimLogAtMs = EngineBridge::NowMs() + 800.0;   // v0.21.287
        Log("CoverLE1: probe aim: bWantsToZoom held for " + std::to_string(secs) + " s");
        return;
    }
    if (c0 == "sync") {   // v0.20.141: cover sync on|off (other players' cover poses on their copies; on by default)
        s_poseSync = std::string(who) != "off";
        Log(std::string("CoverLE1: cover pose sync ") + (s_poseSync ? "on" : "off (copies keep what they have; the crouch at low cover stays)"));
        return;
    }
    APawn* p = n >= 2 ? Stage1Probe::Get().FindPawn(who) : nullptr;
    if (!p || !eb.IsA(p, "BioPawn")) { Log("CoverLE1: probe: cover watch <pawn> [s] | set <pawn> <state> <type> <action> [s] | off (no pawn '" + std::string(who) + "')"); return; }
    s_epoch = eb.WorldEpoch();
    const double now = EngineBridge::NowMs();
    if (c0 == "watch") {
        const float secs = a > 0 ? static_cast<float>(a) : 30.0f;
        s_watch = p;
        s_watchUntilMs = now + secs * 1000.0;
        s_last.clear();
        Log("CoverLE1: watching " + eb.NameWithNumber(p) + " for " + std::to_string(static_cast<int>(secs)) + " s: " + Bytes(p));
        return;
    }
    if (c0 == "action") {   // v0.20.140 (001285: a possessed squadmate in cover never leans, CanFireWeapon no): `cover action <pawn> <n>`
        // BioPawn.SetCoverAction(n) once (ECoverAction: 1 BlindLeft, 2 BlindRight, 3 LeanLeft, 4 LeanRight, 7 PopUp, 8 BlindUp), then
        // CanDoCoverAction for each and CanFireWeapon are logged
        if (a < 0 || a > 13) { Log("CoverLE1: action <pawn> <0-13>"); return; }
        const std::string before = Bytes(p);
        std::string can;
        for (int k : { 1, 2, 3, 4, 7, 8 }) {
            Parms::CanDoCoverAction q{ static_cast<uint8_t>(k), {}, 0, 0, 0 };
            eb.Call(p, "CanDoCoverAction", "BioPawn", &q);
            can += (can.empty() ? "" : " ") + std::to_string(k) + ":" + (q.ReturnValue ? "y" : "n");
        }
        Parms::ChangeQuickSlot ca{ static_cast<uint8_t>(a) };   // one byte, as BioPawn.SetCoverAction(ECoverAction)
        const bool ok = eb.Call(p, "SetCoverAction", "BioPawn", &ca);
        Parms::BoolReturn fire{ 0 };
        eb.Call(p, "CanFireWeapon", "BioPawn", &fire);
        Log("CoverLE1: action: " + eb.NameWithNumber(p) + " SetCoverAction(" + std::to_string(a) + ") " + (ok ? "called" : "FAILED") + "; CanDoCoverAction " +
            can + "; CanFireWeapon now " + (fire.ReturnValue ? "yes" : "no") + "; before: " + before + "; now: " + Bytes(p));
        return;
    }
    if (c0 == "pose") {   // v0.20.139: cover pose <pawn> <node name> <child> [s] (default 10 s)
        std::istringstream in(arg);
        std::string c, w, node;
        int child = -1;
        float secs = 10.0f;
        in >> c >> w >> node >> child >> secs;
        if (node.empty() || child < 0) { Log("CoverLE1: pose <pawn> <node name> <child> [s]"); return; }
        s_pose = p; s_poseNode = node; s_poseChild = child; s_poseNodeObj = nullptr; s_poseLogs = 0;
        s_poseUntilMs = now + (secs > 0 ? secs : 10.0f) * 1000.0;
        Log("CoverLE1: pose: holding " + eb.NameWithNumber(p) + "'s '" + node + "' on child " + std::to_string(child) + " for " + std::to_string(static_cast<int>(secs)) + " s");
        return;
    }
    if (c0 == "goto") {   // v0.20.139 (QA 001282: a relay can't walk into cover): `cover goto <pawn> nearest|<link name> [slot]`
        // puts the pawn at that slot's GetSlotLocation facing its GetSlotRotation (our own pawn: our view too), so W takes the cover
        std::istringstream in(arg);
        std::string c, w, linkName;
        int onlySlot = -1;
        float back = 48.0f;   // v0.21.159: `cover goto <pawn> nearest|<link> [slot] [back]`
        in >> c >> w >> linkName >> onlySlot >> back;
        if (!(back >= 0.0f && back <= 200.0f)) back = 48.0f;
        if (linkName == "nearest" || linkName == "Nearest") linkName.clear();
        UObject* link = nullptr; int slot = -1; FVector where; float dist = 0; int links = 0;
        if (!NearestSlot(eb.Location(p), linkName, onlySlot, link, slot, where, dist, links)) {
            Log("CoverLE1: goto: no slot (" + std::to_string(links) + " cover links" + (linkName.empty() ? "" : " named " + linkName) + " loaded)");
            return;
        }
        Parms::CoverSlotRotation sr{ slot, 0, {} };
        eb.Call(link, "GetSlotRotation", "CoverLink", &sr);
        // v0.21.159 (me1-qa 002034/002035: every miss had velocity 1-5 at the slot, both hits 34/88: the pawn's native cover test takes
        // cover as it walks into it, and a pawn put on the slot is against the wall already): the pawn goes `back` units (48) behind the
        // slot, inside CoverTestDistance (80), so W walks it in
        const FVector slotAt = where;
        const double yawRad = (sr.ReturnValue.Yaw & 0xFFFF) * 3.14159265358979 / 32768.0;
        where.X -= static_cast<float>(std::cos(yawRad) * back);
        where.Y -= static_cast<float>(std::sin(yawRad) * back);
        Parms::SetLocation loc{ { where.X, where.Y, where.Z }, 0 };
        eb.Call(p, "SetLocation", "Actor", &loc);
        Parms::SetRotation rot{ { 0, sr.ReturnValue.Yaw, 0 }, 0 };
        eb.Call(p, "SetRotation", "Actor", &rot);
        // v0.21.160 (me1-qa 002040: the reload-part goto, pawn and PC at +0, and W walked the pawn 423 units away from the slot; the host's
        // PC sat ~160 deg off right after the goto, 002034-002040): ME1 moves by the stick turned by the camera
        // (BioPlayerController.ComputeMovementStickAngle), and SFXPlayerCamera's camera mode keeps its own m_pov.Rotation, which put the
        // PC's back. SFXPlayerCamera.SetBaseRotation (SFXGame.txt #27080) sets both.
        std::string viewHow = "view not turned";
        // v0.21.162 (me1-qa 002052/002054: the host's pawn and view ended +26180/+32142 off the slot: the recipe's `face kaidan 200`,
        // 40 s earlier, still held its view on Kaidan): a goto of our own pawn ends any `face` hold first
        const bool faceStopped = p == eb.PlayerPawn() && Stage1Probe::Get().StopFaceHold();
        if (p == eb.PlayerPawn()) if (UObject* pc = eb.PC()) {
            Field<FRotator>(pc, Actor_Rotation) = FRotator(0, sr.ReturnValue.Yaw, 0);
            UObject* cam = Field<UObject*>(pc, PC_PlayerCamera);
            Parms::SetBaseRotation br{ { 0, sr.ReturnValue.Yaw, 0 } };
            const bool ok = cam && eb.IsLiveObject(cam) && eb.IsA(cam, "SFXPlayerCamera") && eb.Call(cam, "SetBaseRotation", "SFXPlayerCamera", &br);
            viewHow = ok ? "camera turned (SetBaseRotation)" : "camera NOT turned (no SFXPlayerCamera)";
            if (faceStopped) viewHow += "; the probe's face hold ended";
        }
        Field<FVector>(p, Actor_Velocity) = FVector(0, 0, 0);
        char b[220];
        snprintf(b, sizeof b, " slot %d at (%.0f, %.0f, %.0f) yaw %d (%.0f units away), placed %.0f units behind it: SetLocation %s; now hold W into it",
                 slot, slotAt.X, slotAt.Y, slotAt.Z, sr.ReturnValue.Yaw, dist, back, loc.ReturnValue ? "OK" : "REFUSED");
        Log("CoverLE1: goto: " + eb.NameWithNumber(p) + " -> " + eb.FullPath(link, 3) + b + "; " + viewHow);
        if (p == eb.PlayerPawn()) {   // v0.21.158
            s_gw = GotoWatch{};
            s_gw.pawn = p;
            s_gw.startMs = EngineBridge::NowMs();
            s_gw.slotYaw = sr.ReturnValue.Yaw & 0xFFFF;
            s_gw.where = slotAt;
            s_gw.placed = where;
        }
        return;
    }
    if (c0 == "use") {   // v0.20.135 (cover on copies): the squad's nearest cover slot, taken through the pawn's own controller
        UObject* beh = Field<UObject*>(p, BioPawn_Behavior);
        UObject* squad = beh && eb.IsA(beh, "BioEpicPawnBehavior") ? Field<UObject*>(beh, EpicBehavior_Squad) : nullptr;
        AController* ctrl = eb.ControllerOf(p);
        const std::string ctrlName = ctrl && eb.IsLiveObject(ctrl) ? eb.NameWithNumber(ctrl) + " (" +
            eb.NameWithNumber(reinterpret_cast<const UObject*>(eb.ClassOf(ctrl))) + ")" : std::string("none");
        const FVector at = eb.Location(p);
        Parms::FindCoverNearPoint f{};
        bool found = false;
        if (arg.find(" nearest") != std::string::npos) {
            // v0.20.137 (QA 001276: the squad's FindCoverNearPoint found nothing outside a fight): the nearest slot of any loaded
            // CoverLink (GObjects), by CoverLink.GetSlotLocation
            UClass* cls = eb.FindClass("CoverLink");
            TArray<UObject*>* objs = eb.GObjects();
            float best = 1e30f;
            int links = 0;
            for (int32_t i = 0; cls && objs && i < objs->Count; ++i) {
                UObject* o = objs->Data[i];
                if (!o || !eb.IsA(o, cls) || eb.IsPendingKill(o) || strncmp(eb.Name(o), "Default__", 9) == 0) continue;
                ++links;
                const auto& slots = Field<TArrayRaw>(o, CoverLink_Slots);
                for (int32_t k = 0; k < slots.Count && k < 64; ++k) {
                    Parms::CoverSlotLocation sl{ k, 0, {} };
                    if (!eb.Call(o, "GetSlotLocation", "CoverLink", &sl)) continue;
                    const FVector d(sl.ReturnValue.X - at.X, sl.ReturnValue.Y - at.Y, sl.ReturnValue.Z - at.Z);
                    if (d.Size() < best) { best = d.Size(); f.ReturnValue = { o, k, 1, best }; }
                }
            }
            found = f.ReturnValue.oCoverObject != nullptr;
            Log("CoverLE1: use nearest: " + std::to_string(links) + " cover links loaded");
        } else {
            if (!squad || !eb.IsLiveObject(squad) || !eb.IsA(squad, "BioBaseSquad")) { Log("CoverLE1: use: " + eb.NameWithNumber(p) + " has no squad"); return; }
            f.vPoint = { at.X, at.Y, at.Z };
            f.fMaxRange = a > 0 ? static_cast<float>(a) : 800.0f;
            f.oWhoSeeksCover = p;
            f.nMinRank = 0;
            found = eb.Call(squad, "FindCoverNearPoint", "BioBaseSquad", &f);
        }
        UObject* link = static_cast<UObject*>(f.ReturnValue.oCoverObject);
        const std::string linkName = link && eb.IsLiveObject(link) ? eb.FullPath(link, 3) : std::string("none");
        char rec[200];
        snprintf(rec, sizeof rec, "slot %d, rank %d, dist %.0f", f.ReturnValue.nCoverSlot, f.ReturnValue.nRank, f.ReturnValue.fDist);
        if (!found || !link) { Log("CoverLE1: use: no cover within " + std::to_string(static_cast<int>(f.fMaxRange)) + " of " + eb.NameWithNumber(p) +
                                   " (FindCoverNearPoint " + (found ? "called" : "FAILED") + "); controller " + ctrlName); return; }
        if (!ctrl || !eb.IsLiveObject(ctrl) || !eb.IsA(ctrl, "BioAiController")) { Log("CoverLE1: use: found " + linkName + " " + rec + ", but the controller is " + ctrlName + ", not a BioAiController"); return; }
        Parms::PushUseCover u{};
        u.oCoverInfo = f.ReturnValue;
        const bool pushed = eb.Call(ctrl, "PushUseCover", "BioAiController", &u);
        UObject* sd = static_cast<UObject*>(u.ReturnValue);
        Log("CoverLE1: use: " + eb.NameWithNumber(p) + " -> " + linkName + " " + rec + "; controller " + ctrlName + "; PushUseCover " +
            (pushed ? "called" : "FAILED") + ", seq data " + (sd && eb.IsLiveObject(sd) ? eb.NameWithNumber(sd) : std::string("none")) + "; watching 20 s");
        s_watch = p;
        s_watchUntilMs = now + 20000.0;
        s_last.clear();
        return;
    }
    if (c0 == "leave") {   // v0.20.135: BioPawn.LeaveCover (the game's own exit)
        const std::string before = Bytes(p);
        const bool ok = eb.Call(p, "LeaveCover", "BioPawn", nullptr);
        Log("CoverLE1: leave: " + eb.NameWithNumber(p) + " LeaveCover " + (ok ? "called" : "FAILED") + "; before: " + before);
        return;
    }
    if (c0 == "crouch") {   // v0.20.63: cover crouch <pawn> on|off
        const bool on = arg.find(" off") == std::string::npos;
        std::string how;
        Crouch(p, on, &how);
        Log("CoverLE1: probe crouch " + eb.NameWithNumber(p) + ": " + how + "; watch it with `cover watch`");
        return;
    }
    if (c0 == "set" && n >= 5) {
        s_set = p;
        s_state = static_cast<uint8_t>(a);
        s_type = static_cast<uint8_t>(b);
        s_action = static_cast<uint8_t>(c);
        s_setStartMs = now;
        s_setUntilMs = now + (n >= 6 && s > 0 ? s : 10.0f) * 1000.0;
        s_setChecked = false;
        const std::string before = Bytes(p);
        Write(p);
        Parms::ChangeQuickSlot ca{ s_action };   // one byte, as BioPawn.SetCoverAction(ECoverAction)
        const bool ok = eb.Call(p, "SetCoverAction", "BioPawn", &ca);
        Log("CoverLE1: set " + eb.NameWithNumber(p) + " to state " + std::to_string(a) + ", type " + std::to_string(b) + ", action " +
            std::to_string(c) + " every tick for " + std::to_string(static_cast<int>((s_setUntilMs - now) / 1000.0)) + " s (SetCoverAction " +
            (ok ? "called" : "FAILED") + "); before: " + before);
        return;
    }
    Log("CoverLE1: probe: cover watch <pawn> [s] | set <pawn> <state> <type> <action> [s] | use <pawn> [range|nearest] | goto <pawn> nearest|<link> [slot] | pose <pawn> <node> <child> [s] | action <pawn> <n> | leave <pawn> | sync on|off | crouch <pawn> on|off | off");
}

// v0.21.158 (D5, me1-qa 002024/002029: after the same `cover goto kaidan nearest` to CoverLink_1 slot 0, W took the cover in 001972 and
// nothing at all in 002024 and 002029, PC in PlayerWalking, bInCover 0): ME1's player cover is the pawn's own native trace test
// (ABioPawn CoverTimer/CoverPlayerInterval, CoverTestDistance/Angle/CameraAngle, bTestNPCCover; SDK LE1 SFXGame_classes.h; the script
// side is only BioPawn.PlayerAcquiredCover, SFXGame.txt #5980), so nothing in our log said why. For 15 s after a goto of our own pawn,
// one line when it enters cover and one when it has moved 1.5 s without cover: what that test reads (the timer, the angles, the pawn's,
// our view's and the move's yaw against the slot's, the distance from the slot), so a miss can be laid beside a hit. (s_gw: top of file)

int YawOf(double x, double y) { return static_cast<int>(std::lround(std::atan2(y, x) * 32768.0 / 3.14159265358979)) & 0xFFFF; }
int YawDiff(int a, int b) { int d = ((a - b) & 0xFFFF); return d > 32768 ? d - 65536 : d; }

void GotoWatchNote(APawn* p, const char* what, double now) {
    EngineBridge& eb = EngineBridge::Get();
    UObject* pc = eb.PC();
    const FVector loc = eb.Location(p);
    const FVector acc = Field<FVector>(p, Actor_Acceleration);
    const FVector vel = Field<FVector>(p, Actor_Velocity);
    const int pawnYaw = Field<FRotator>(p, Actor_Rotation).Yaw & 0xFFFF;
    const int viewYaw = pc ? (Field<FRotator>(pc, Actor_Rotation).Yaw & 0xFFFF) : -1;
    const bool moving = acc.X != 0 || acc.Y != 0;
    const uint32_t flags = Field<uint32_t>(p, BioPawn_CoverFlags);
    char b[640];
    snprintf(b, sizeof b, "CoverLE1: goto watch: %s %s %.1f s after the goto, %.0f units from the slot; yaw vs the slot's: pawn %+d, view %+d, "
             "move %s, velocity %.0f; cover test: timer %.2f / player %.2f npc %.2f, distance %.0f, angle %.1f, camera angle %.1f, bTestNPCCover %d, "
             "bWasInCover %d; %s",
             eb.NameWithNumber(p).c_str(), what, (now - s_gw.startMs) / 1000.0, std::hypot(loc.X - s_gw.where.X, loc.Y - s_gw.where.Y),
             YawDiff(pawnYaw, s_gw.slotYaw), viewYaw < 0 ? 0 : YawDiff(viewYaw, s_gw.slotYaw),
             moving ? std::to_string(YawDiff(YawOf(acc.X, acc.Y), s_gw.slotYaw)).c_str() : "none", std::hypot(vel.X, vel.Y),
             Field<float>(p, BioPawn_CoverTimer), Field<float>(p, BioPawn_CoverPlayerInterval), Field<float>(p, BioPawn_CoverNPCInterval),
             Field<float>(p, BioPawn_CoverTestDistance), Field<float>(p, BioPawn_CoverTestAngle), Field<float>(p, BioPawn_CoverTestCameraAngle),
             (flags & BioPawn_bTestNPCCover) ? 1 : 0, (flags & BioPawn_bWasInCover) ? 1 : 0, Bytes(p).c_str());
    Log(b);
    // v0.21.159 (002034): in PlayerMoveCombat (SFXGame.txt #28250) the move is aForward * X + aStrafe * Y of the pawn's rotation, so
    // 'move -16384' with the pawn at +0 is aForward 0 and aStrafe < 0: was W in at all? Its key (async, global), our window in front,
    // the PlayerInput axes over the watch and now, and the PC's state
    // v0.21.161 (me1-qa 002047: the client's first goto walked from 48 behind to 7 units from the slot and stopped, velocity 0, no
    // cover; the same goto hit in 002040): what is ahead of the pawn along the slot's facing (actors on), how far, and the hit surface's
    // facing against the slot's (the cover test wants a wall within CoverTestAngle)
    {
        const double yr = s_gw.slotYaw * 3.14159265358979 / 32768.0;
        Parms::ActorTrace t{};
        t.TraceStart = { loc.X, loc.Y, loc.Z };
        t.TraceEnd = { loc.X + static_cast<float>(std::cos(yr) * 120.0), loc.Y + static_cast<float>(std::sin(yr) * 120.0), loc.Z };
        t.bTraceActors = 1;
        std::string ahead = "nothing within 120";
        if (pc && eb.Call(pc, "Trace", "Actor", &t) && t.ReturnValue) {
            UObject* hit = static_cast<UObject*>(t.ReturnValue);
            const int nyaw = YawOf(-t.HitNormal.X, -t.HitNormal.Y);   // the way into the surface
            char hb[200];
            snprintf(hb, sizeof hb, "%.0f units: %s, into its surface %+d vs the slot, normal z %.2f", std::hypot(t.HitLocation.X - loc.X, t.HitLocation.Y - loc.Y),
                     (eb.IsLiveObject(hit) ? eb.NameWithNumber(hit) : std::string("?")).c_str(), YawDiff(nyaw, s_gw.slotYaw), t.HitNormal.Z);
            ahead = hb;
        }
        Log("CoverLE1: goto watch ahead of " + eb.NameWithNumber(p) + " along the slot: " + ahead);
    }
    UObject* in = pc ? Field<UObject*>(pc, PlayerController_PlayerInput) : nullptr;
    std::string state = "?";
    Parms::NameReturn sn{};
    if (pc && eb.Call(pc, "GetStateName", "Object", &sn)) state = eb.FNameToString(sn.ReturnValue);
    snprintf(b, sizeof b, "CoverLE1: goto watch input over %d ticks: W key down %d, our window in front %d, aForward > 0 in %d; max aBaseY %.2f, "
             "RawJoyUp %.2f, aStrafe %.2f..%.2f; now aForward %.2f aStrafe %.2f aBaseY %.2f; PC state %s",
             s_gw.ticks, s_gw.wDown, s_gw.front, s_gw.fwdTicks, s_gw.baseYMax, s_gw.joyUpMax, s_gw.strafeMin, s_gw.strafeMax,
             in ? Field<float>(in, PlayerInput_aForward) : 0.f, in ? Field<float>(in, PlayerInput_aStrafe) : 0.f,
             in ? Field<float>(in, PlayerInput_aBaseY) : 0.f, state.c_str());
    Log(b);
}

void GotoWatchInput() {   // v0.21.159: once a tick while the watch runs
    EngineBridge& eb = EngineBridge::Get();
    UObject* pc = eb.PC();
    UObject* in = pc ? Field<UObject*>(pc, PlayerController_PlayerInput) : nullptr;
    ++s_gw.ticks;
    if (GetAsyncKeyState('W') & 0x8000) ++s_gw.wDown;
    DWORD pid = 0;
    if (HWND fg = GetForegroundWindow()) GetWindowThreadProcessId(fg, &pid);
    if (pid == GetCurrentProcessId()) ++s_gw.front;
    if (!in) return;
    const float fwd = Field<float>(in, PlayerInput_aForward), st = Field<float>(in, PlayerInput_aStrafe);
    if (fwd > 0) ++s_gw.fwdTicks;
    s_gw.baseYMax = std::max(s_gw.baseYMax, std::fabs(Field<float>(in, PlayerInput_aBaseY)));
    s_gw.joyUpMax = std::max(s_gw.joyUpMax, std::fabs(Field<float>(in, PlayerInput_RawJoyUp)));
    s_gw.strafeMin = std::min(s_gw.strafeMin, st);
    s_gw.strafeMax = std::max(s_gw.strafeMax, st);
}

void GotoWatchTick(double now) {
    if (!s_gw.pawn || s_gw.done) return;
    EngineBridge& eb = EngineBridge::Get();
    APawn* p = s_gw.pawn;
    if (now - s_gw.startMs > 15000.0 || !Live(p) || p != eb.PlayerPawn()) {
        if (Live(p) && p == eb.PlayerPawn()) {
            if (!s_gw.everMoved) GotoWatchNote(p, "never moved", now);
            else GotoWatchNote(p, "moved, never 1.5 s at a time, and took no cover", now);   // v0.21.159
        }
        s_gw.done = true;
        return;
    }
    GotoWatchInput();
    // v0.21.162 (me1-qa 002052: the host's Shepard ended both gotos at the same spot ~158 units from the slot facing yaw -19700, velocity 0
    // with W held; ANIMCUTSCENE_PRO_10_D_Ambush had begun anim control on it at 23:05:50): 0.5 s after the goto, did the placement hold, and
    // is the pawn still in a matinee (BioPawnBehavior.m_bInMatinee, what BeginAnimControl sets and FinishAnimControl clears)
    if (!s_gw.placedChecked && now - s_gw.startMs >= 500.0) {
        s_gw.placedChecked = true;
        const FVector at = eb.Location(p);
        UObject* beh = Field<UObject*>(p, BioPawn_Behavior);
        if (beh && (!eb.IsLiveObject(beh) || !eb.IsA(beh, "BioPawnBehavior"))) beh = nullptr;
        const int inMatinee = beh ? ((Field<uint32_t>(beh, PawnBehavior_MatineeFlags) & PawnBehavior_bInMatinee) ? 1 : 0) : -1;
        char b[300];
        snprintf(b, sizeof b, "CoverLE1: goto watch 0.5 s: %s is %.0f units from where the goto placed it (%.0f from the slot), yaw vs the slot's %+d, "
                 "physics %u, in a matinee %d", eb.NameWithNumber(p).c_str(), std::hypot(at.X - s_gw.placed.X, at.Y - s_gw.placed.Y),
                 std::hypot(at.X - s_gw.where.X, at.Y - s_gw.where.Y), YawDiff(Field<FRotator>(p, Actor_Rotation).Yaw & 0xFFFF, s_gw.slotYaw),
                 static_cast<unsigned>(Field<uint8_t>(p, Actor_Physics)), inMatinee);
        Log(b);
    }
    if (Field<uint32_t>(p, BioPawn_CoverFlags) & BioPawn_bInCover) { GotoWatchNote(p, "entered cover", now); s_gw.done = true; return; }
    const FVector acc = Field<FVector>(p, Actor_Acceleration);
    if (acc.X == 0 && acc.Y == 0) { s_gw.movingMs = -1; return; }   // v0.21.159: 1.5 s of moving at a time
    s_gw.everMoved = true;
    if (s_gw.movingMs < 0) s_gw.movingMs = now;
    if (now - s_gw.movingMs >= 1500.0) { GotoWatchNote(p, "has moved 1.5 s without cover", now); s_gw.done = true; }
}

void AfterPlayerTick() { SlideAfter(); }   // v0.21.118

void Tick() {
    EngineBridge& eb = EngineBridge::Get();
    const double now = EngineBridge::NowMs();
    PoseTick(now);
    AimHookTick(now);    // v0.21.232 (K2)
    if (s_aimUntilMs > 0) {   // v0.21.15: probe cover aim
        UObject* pc = eb.PC();
        UObject* input = pc ? Field<UObject*>(pc, PlayerController_PlayerInput) : nullptr;
        const bool on = now < s_aimUntilMs;
        if (input && eb.IsA(input, "BioPlayerInput")) Field<uint8_t>(input, BioPlayerInput_bWantsToZoom) = on ? 1 : 0;
        if (!on) { s_aimUntilMs = 0; Log("CoverLE1: probe aim done (bWantsToZoom 0)"); }
        // v0.21.287 (ME1 people session 19 Dec, #4: no sniper scope on a right-click hold): 0.8 s in, what the game made of the hold.
        // BioPlayerInput.PostProcessInput (SFXGame.txt #16482) calls PC.SetZoomed from bWantsToZoom unless bForceNoZoom (port arms,
        // a weapon switch, a grenade, a power, cover CA_Default); BioWeaponRanged.SetZoomed hides the gun when the aim mode is scoped
        // (#10686); SFXCameraMode_TightAim takes the weapon's GetZoomFOV (#25973)
        if (on && s_aimLogAtMs > 0 && now >= s_aimLogAtMs && pc) {
            s_aimLogAtMs = 0;
            APawn* p = eb.PlayerPawn();
            Parms::BoolReturn z{};
            eb.Call(pc, "IsZoomed", "BioPlayerController", &z);
            UObject* w = p && eb.IsLiveObject(p) ? Field<UObject*>(p, Pawn_Weapon) : nullptr;
            std::string ws = "no weapon";
            if (w && eb.IsLiveObject(w)) {
                ws = eb.NameWithNumber(w) + " (" + eb.Name(eb.ClassOf(w)) + ")";
                if (eb.IsA(w, "BioWeaponRanged")) {
                    Parms::BoolReturn sc{};
                    Parms::FloatReturn fov{};
                    eb.Call(w, "IsScoped", "BioWeaponRanged", &sc);
                    eb.Call(w, "GetZoomFOV", "BioWeaponRanged", &fov);
                    char b[96];
                    snprintf(b, sizeof(b), ", scoped %s, zoom FOV %.1f", sc.ReturnValue ? "yes" : "no", fov.ReturnValue);
                    ws += b;
                }
            }
            const bool portArms = p && eb.IsA(p, "BioPawn") && (Field<uint32_t>(p, BioPawn_CoverFlags) & BioPawn_bInPortArms);
            Log("CoverLE1: probe aim 0.8 s in: " + (p ? eb.NameWithNumber(p) + " (" + eb.Name(eb.ClassOf(p)) + ")" : std::string("no pawn")) +
                ", PC.IsZoomed " + (z.ReturnValue ? "yes" : "no") + ", weapon " + ws + ", port arms " + (portArms ? "yes" : "no"));
        }
    }
    OwnerTick(now);      // v0.21.104 (D6/D7)
    PcCoverTick(now);    // v0.21.115 (D5)
    ModuleTick(now);     // v0.21.121 (D5 research, probe cover module on)
    EdgeTick();          // v0.21.106 (D6/D7 experiment, probe cover edge on)
    FireLeanTick(now);   // v0.20.141
    OwnCrouchTick(now);  // v0.20.142
    GotoWatchTick(now);  // v0.21.158 (D5)
    if (s_watchUntilMs > 0) {
        if (now >= s_watchUntilMs || !Live(s_watch)) {
            Log(std::string("CoverLE1: watch ") + (now >= s_watchUntilMs ? "done" : "stopped (the pawn is gone)"));
            s_watchUntilMs = 0;
            s_watch = nullptr;
        } else {
            const std::string cur = Bytes(s_watch);
            if (cur != s_last) { s_last = cur; Log("CoverLE1: " + eb.NameWithNumber(s_watch) + ": " + cur); }
        }
    }
    if (s_setUntilMs > 0) {
        if (now >= s_setUntilMs || !Live(s_set)) {
            if (Live(s_set)) Log("CoverLE1: set done; " + eb.NameWithNumber(s_set) + " let go at: " + Bytes(s_set));
            else Log("CoverLE1: set stopped (the pawn is gone)");
            s_setUntilMs = 0;
            s_set = nullptr;
        } else {
            // what the pawn's own tick made of our bytes since the last write, once, 0.5 s in
            if (!s_setChecked && now - s_setStartMs > 500.0) { s_setChecked = true; Log("CoverLE1: 0.5 s in, before our write: " + Bytes(s_set)); }
            Write(s_set);
        }
    }
}

} // namespace CoverLE1
} // namespace ME3Coop
