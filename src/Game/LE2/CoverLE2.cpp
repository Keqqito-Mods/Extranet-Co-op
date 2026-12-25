// v0.19.175 (the user, DECISIONS dd130618: other players' characters show high cover, lean and pop-up). ME2 registered no
// PortGame::CoverSupport, so copies showed no cover at all.
//
// ME2's BioPawn has UE3's cover set, as ME3 (SFXGame.txt BioPawn): CurrentLink / CurrentSlotIdx, CoverType (CT_None, Standing,
// MidLevel), CoverAction (ECoverAction 0-10), SetCoverInfo (link, slot; sets the type from the slot), SetCoverAction, LeaveCover
// (unclaims, clears all). ME3's copies (v0.10.3 PuppetFx) needed a CoverLink slot for the pose (IsInCover follows the link), so:
// * the sender: InCover while linked with a type, Crouched for MidLevel, and its own CoverAction in movementFlags bits 10-13
//   (agreed with me1-code for the ME1+ME2 bump; each game sends its own raw ECoverAction);
// * a copy: enters cover the game's way at the slot nearest to it (SetCoverInfo + CoverLink.Claim), retried at most once a second;
//   takes the sender's action (lean, pop-up, blind fire); leaves when the sender does. Never without a weapon in hand (ME3 v0.18.0:
//   the game's cover-action code read a null weapon).
// Probe:
//   cover watch <pawn> [s]                 the pawn's link, slot, type and action, logged on change (default 30 s)
//   cover fake <action> [type] [s]         our pawn's sent flags say "in cover" with this action (type 1 standing, 2 low; 10 s)
//   cover enter <pawn> [action]            the pawn into the nearest slot (as a copy would be), with the action
//   cover goto [<pawn>]                    our pawn to the cover slot nearest to us (3000 units) or to <pawn>, facing it
//   cover key [check]                      v0.21.73 (C2: a client's Use key took no cover, 002072): the cover key's own path for our pawn
//                                          (BioPlayerController.TryAcquireCover, SFXGame.txt #13990): logs every gate it tests, calls it,
//                                          and 0.3 s and 1.5 s later whether the pawn is in cover; `check` only logs the gates
//   cover leave <pawn> | off
// v0.21.47 (automation item 1, the people checklist's C1-C3: a copy out of cover, the wrong height or lean): each player's cover here
// for StateNet (PortStateNet::RegisterExtra), "player<n>" Field::Cover: a = 0 none, 1 standing, 2 low (MidLevel); b = the cover
// action (lean, pop-up, blind fire). A copy that couldn't take cover (no slot within 150 units, no weapon in hand) shows as
// `DIVERGE player<n> cover host=1,.. client=0,..`. Not while the pawn rides a vehicle, is down, or a scene plays here.

#include "CoverLE2.hpp"

#include <cctype>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <string>
#include <unordered_map>
#include <vector>

#include "Core/Log.hpp"
#include "Network/NetManager.hpp"
#include "Network/PacketDefs.hpp"
#include "EngineBridge.hpp"
#include "PortGame.hpp"
#include "PortSquad.hpp"
#include "PortStateNet.hpp"
#include "SdkLayout.hpp"
#include "StateNet.hpp"

namespace ME3Coop {
namespace PortGame { AController* GiveCopyOwnControllerLE2(APawn* copy, std::string& how); }   // PortGameLE2.cpp (v0.19.181)
namespace CoverLE2 {

using namespace Sdk;

namespace {
// movementFlags bits 10-13: the sender's ECoverAction (protocol 509, agreed with me1-code 13 Nov)
constexpr int kActionShift = MovementFlags::CoverActionShift;
constexpr uint16_t kActionMask = MovementFlags::CoverActionMask;
constexpr float kSlotReach = 150.0f;       // a slot this close to the copy is "where its player is in cover" (ME3's)
constexpr float kSlotReachZ = 120.0f;

std::string Nm(const UObject* o) { return o ? EngineBridge::Get().NameWithNumber(o) : std::string("none"); }
bool LiveBio(APawn* p) {
    EngineBridge& eb = EngineBridge::Get();
    return p && eb.IsLiveObject(p) && !eb.IsPendingKill(p) && eb.IsA(p, "BioPawn");
}
UObject* LinkOf(APawn* p) {
    UObject* l = Field<UObject*>(p, BioPawn_CurrentLink);
    return l && EngineBridge::Get().IsLiveObject(l) ? l : nullptr;
}
std::string StateName(UObject* o) {
    EngineBridge& eb = EngineBridge::Get();
    if (!o || !eb.IsLiveObject(o)) return "-";
    Parms::NameReturn r{};
    return eb.Call(o, "GetStateName", "Object", &r) ? eb.FNameToString(r.ReturnValue) : std::string("?");
}
std::string Bytes(APawn* p) {
    // v0.19.177: the whole cover state, the pawn's and its controller's states (a real cover against a copy's)
    EngineBridge& eb = EngineBridge::Get();
    const uint32_t fl = Field<uint32_t>(p, BioPawn_FlagsA94);
    AController* c = eb.ControllerOf(p);
    char b[420];
    std::snprintf(b, sizeof b, "link %s slot %d (left %d right %d pct %.2f), CoverType %u, CoverAction %u, dir %u slotdir %u, "
                  "wasInCover %d stationary %d, action state %u, physics %u, weapon %s, pawn state %s, controller %s state %s",
                  Nm(LinkOf(p)).c_str(), Field<int32_t>(p, BioPawn_CurrentSlotIdx), Field<int32_t>(p, BioPawn_LeftSlotIdx),
                  Field<int32_t>(p, BioPawn_RightSlotIdx), Field<float>(p, BioPawn_CurrentSlotPct), Field<uint8_t>(p, BioPawn_CoverType),
                  Field<uint8_t>(p, BioPawn_CoverAction), Field<uint8_t>(p, BioPawn_CoverDirection), Field<uint8_t>(p, BioPawn_CurrentSlotDirection),
                  (fl & BioPawn_bWasInCover) ? 1 : 0, (fl & BioPawn_bIsInStationaryCover) ? 1 : 0, Field<uint8_t>(p, BioPawn_ActionState),
                  Field<uint8_t>(p, Actor_Physics), Field<UObject*>(p, Pawn_Weapon) ? "in hand" : "none", StateName(p).c_str(),
                  Nm(c).c_str(), StateName(c).c_str());
    return b;
}

// --- the probe's state
APawn* s_watch = nullptr;
double s_watchUntilMs = 0;
std::string s_last;
double s_fakeUntilMs = 0;
uint8_t s_fakeAction = 0, s_fakeType = CoverType_Standing;
uint64_t s_epoch = 0;

// --- every slot of every CoverLink in this world (WorldInfo.CoverList), per world and at most every 10 s (streaming adds links)
struct Slot { UObject* link; int32_t idx; FVector at; };
std::vector<Slot> s_slots;
uint64_t s_slotsEpoch = 0;
double s_slotsBuiltMs = -1e18;
int s_logs = 0;
bool LogMore() { return s_logs < 60 && ++s_logs; }

void BuildSlots() {
    EngineBridge& eb = EngineBridge::Get();
    const double now = EngineBridge::NowMs();
    if (s_slotsEpoch == eb.WorldEpoch() && now - s_slotsBuiltMs < 10000.0) return;
    s_slotsEpoch = eb.WorldEpoch();
    s_slotsBuiltMs = now;
    s_slots.clear();
    UObject* wi = eb.WorldInfo();
    if (!wi) return;
    int links = 0;
    for (UObject* link = Field<UObject*>(wi, WorldInfo_CoverList); link && links < 4000; link = Field<UObject*>(link, CoverLink_NextCoverLink), ++links) {
        if (!eb.IsLiveObject(link) || eb.IsPendingKill(link)) break;
        const TArrayRaw& slots = Field<TArrayRaw>(link, CoverLink_Slots);
        for (int32_t i = 0; i < slots.Count && i < 64 && s_slots.size() < 20000; ++i) {
            Parms::GetSlotLocation g{ i, 0u, {} };
            if (!eb.Call(link, "GetSlotLocation", "CoverLink", &g)) break;
            s_slots.push_back({ link, i, FVector(g.ReturnValue.X, g.ReturnValue.Y, g.ReturnValue.Z) });
        }
    }
    static uint64_t s_loggedEpoch = 0;
    if (s_loggedEpoch != eb.WorldEpoch()) {
        s_loggedEpoch = eb.WorldEpoch();
        Log("CoverLE2: " + std::to_string(s_slots.size()) + " cover slots on " + std::to_string(links) + " cover links in this world");
    }
}

void SetAction(APawn* p, uint8_t action) {
    Parms::CoverByte a{ action, {} };
    EngineBridge::Get().Call(p, "SetCoverAction", "BioPawn", &a);
}
void SetType(APawn* p, uint8_t type) {
    Parms::CoverByte t{ type, {} };
    EngineBridge::Get().Call(p, "SetCoverType", "BioPawn", &t);
}

// the pawn into cover at the slot nearest to it; false: none in reach (then only the type is set, the pose may not change)
bool EnterAt(APawn* p, uint8_t wantType, uint8_t action, const char* why) {
    EngineBridge& eb = EngineBridge::Get();
    BuildSlots();
    const FVector at = eb.Location(p);
    const Slot* best = nullptr;
    float bestD = kSlotReach;
    for (const Slot& s : s_slots) {
        const FVector d = s.at - at;
        if (std::fabs(d.Z) > kSlotReachZ) continue;
        const float d2 = d.Size2D();
        if (d2 < bestD) { bestD = d2; best = &s; }
    }
    if (!best || !eb.IsLiveObject(best->link) || eb.IsPendingKill(best->link)) {
        SetType(p, wantType);
        SetAction(p, action);
        if (LogMore()) Log("CoverLE2: " + Nm(p) + " (" + why + "): no cover slot within " + std::to_string(static_cast<int>(kSlotReach)) +
                           " units of " + std::to_string(s_slots.size()) + "; CoverType " + std::to_string(wantType) + " only");
        return false;
    }
    // v0.19.178 (QA 001284: a real cover at slot 1 read left 0 right 1 pct 1.00; ours read 1 1 0.00): between two slots as the game does
    const int32_t count = Field<TArrayRaw>(best->link, CoverLink_Slots).Count;
    const int32_t left = best->idx > 0 ? best->idx - 1 : best->idx, right = best->idx > 0 ? best->idx : (count > 1 ? 1 : 0);
    // v0.19.181 (QA 001298): a copy whose controller field still names our PlayerController (the host's Shepard copy) plays no cover
    // pose; one with its own disabled AI does. It gets the cast's own SFXAI_None first (taken off again before our PC takes it back).
    if (eb.ControllerOf(p) == eb.PC() && p != eb.PlayerPawn()) {
        std::string how;
        AController* own = PortGame::GiveCopyOwnControllerLE2(p, how);
        if (LogMore()) Log("CoverLE2: " + Nm(p) + " named our PlayerController: " + (own ? how : "no controller of its own (" + how + ")"));
    }
    Parms::SetCoverInfo s{ best->link, best->idx, left, right, best->idx > 0 ? 1.0f : 0.0f };
    const bool infoOk = eb.Call(p, "SetCoverInfo", "BioPawn", &s);
    Parms::CoverLinkClaim c{ p, best->idx, 0u };
    eb.Call(best->link, "Claim", "CoverLink", &c);
    if (Field<uint8_t>(p, BioPawn_CoverType) == 0) SetType(p, wantType);   // FindCoverType gave none: the sender's
    SetAction(p, action);
    Parms::BoolReturn in{};
    eb.Call(p, "IsInCover", "BioPawn", &in);
    if (LogMore()) Log("CoverLE2: " + Nm(p) + " (" + why + ") enters cover at " + Nm(best->link) + " slot " + std::to_string(best->idx) + " (" +
                       std::to_string(static_cast<int>(bestD)) + " units away): SetCoverInfo " + (infoOk ? "ok" : "FAILED") + ", Claim " +
                       (c.ReturnValue ? "ok" : "refused") + ", IsInCover() " + (in.ReturnValue ? "1" : "0") + "; " + Bytes(p));
    return true;
}

void Leave(APawn* p, const char* why) {
    EngineBridge& eb = EngineBridge::Get();
    UObject* link = LinkOf(p);
    const int32_t slot = Field<int32_t>(p, BioPawn_CurrentSlotIdx);
    if (link) eb.Call(p, "LeaveCover", "BioPawn", nullptr);   // unclaims, clears link, slot, type and action (while IsInCover)
    if (link && LinkOf(p) == link) {   // LeaveCover didn't run (IsInCover false): unclaim and clear it ourselves
        Parms::CoverLinkUnClaim u{ p, slot, 1u, 0u };
        eb.Call(link, "UnClaim", "CoverLink", &u);
        Field<UObject*>(p, BioPawn_CurrentLink) = nullptr;
        Field<int32_t>(p, BioPawn_CurrentSlotIdx) = -1;
    }
    Field<uint32_t>(p, BioPawn_FlagsA94) &= ~BioPawn_bIsInStationaryCover;   // v0.19.178
    if (Field<uint8_t>(p, BioPawn_CoverType) != 0) SetType(p, 0);
    if (Field<uint8_t>(p, BioPawn_CoverAction) != 0) SetAction(p, 0);
    if (LogMore()) Log("CoverLE2: " + Nm(p) + " leaves cover (" + why + "); " + Bytes(p));
}

// --- PortGame::CoverSupport
uint16_t CoverFlags(APawn* p) {
    EngineBridge& eb = EngineBridge::Get();
    if (!p || !eb.IsA(p, "BioPawn")) return 0;
    uint8_t type = 0, action = 0;
    if (s_fakeUntilMs > 0 && p == eb.PlayerPawn()) {
        type = s_fakeType;
        action = s_fakeAction;
    } else if (LinkOf(p)) {
        type = Field<uint8_t>(p, BioPawn_CoverType);
        action = Field<uint8_t>(p, BioPawn_CoverAction);
    }
    if (!type) return 0;
    uint16_t f = MovementFlags::InCover;
    if (type == CoverType_MidLevel) f |= MovementFlags::Crouched;
    f |= static_cast<uint16_t>((action > CoverAction_Max ? 0 : action) << kActionShift) & kActionMask;
    return f;
}

struct CopyCover { uint64_t epoch = 0; double retryMs = 0; bool unarmedLogged = false; uint16_t lastFlags = 0xFFFF; int holdLogs = 0; };
// v0.19.178 (QA 001284, C177-1: the host's real cover against the client's copy of it): the copy was linked with the right type and
// action but stayed physics 2 / FallingState for 18 s (our per-frame SetLocation leaves a puppet falling), its CoverDirection 0 (the
// real one 2 with a right peek) and bIsInStationaryCover off (on in the real one). While a copy is in cover: walking physics, the
// stationary flag, and the direction its action points to (left 1, right 2, up 3; a default action keeps the last).
uint8_t DirectionOf(uint8_t action) {
    switch (action) {
        case 1: case 3: case 7: return 1;           // BlindLeft, LeanLeft, PeekLeft
        case 2: case 4: case 8: return 2;           // BlindRight, LeanRight, PeekRight
        case 5: case 6: case 9: return 3;           // PopUp, BlindUp, PeekUp
        default: return 0;
    }
}
// v0.19.180 (QA 001291: every cover field of the copy matched the host's real cover, but it stood upright; only the controller's
// state differed, PlayerWalking: the host's Shepard copy names our own PlayerController, and PlayerCoverAcquired puts a PC in
// PlayerInCover; ME1 001293 (E140-1/2): the copy's BioAnimNodeCover2Type stays on its not-in-cover child, and held on the cover
// child the pose shows). The copy's BioAnimNodeCover2Type nodes (SFXGame_classes.h LE2, a UAnimNodeBlendList) are held on their
// in-cover child while it is in cover (the child named "...cover..." without "not"; else child 1, logged once with the names),
// and put back on child 0 when it leaves.
void CoverNodes(APawn* p, std::vector<UObject*>& out) {
    EngineBridge& eb = EngineBridge::Get();
    out.clear();
    UObject* mesh = Field<UObject*>(p, Pawn_Mesh);
    UObject* root = (mesh && eb.IsLiveObject(mesh) && eb.IsA(mesh, "SkeletalMeshComponent")) ? Field<UObject*>(mesh, SkelMeshComp_Animations) : nullptr;
    std::vector<UObject*> stack;
    if (root) stack.push_back(root);
    int visited = 0;
    while (!stack.empty() && visited < 3000) {
        UObject* nd = stack.back();
        stack.pop_back();
        ++visited;
        if (!nd || !eb.IsLiveObject(nd)) continue;
        if (eb.IsA(nd, "BioAnimNodeCover2Type")) out.push_back(nd);
        if (!eb.IsA(nd, "AnimNodeBlendBase")) continue;
        const TArrayRaw& ch = Field<TArrayRaw>(nd, AnimBlend_Children);
        const uint8_t* d = static_cast<const uint8_t*>(ch.Data);
        for (int32_t i = 0; d && i < ch.Count && i < 64; ++i) stack.push_back(*reinterpret_cast<UObject* const*>(d + i * AnimBlendChild_Size + AnimBlendChild_Anim));
    }
}
int InCoverChild(UObject* nd, std::string* names) {
    EngineBridge& eb = EngineBridge::Get();
    const TArrayRaw& ch = Field<TArrayRaw>(nd, AnimBlend_Children);
    const uint8_t* d = static_cast<const uint8_t*>(ch.Data);
    int pick = -1;
    for (int32_t i = 0; d && i < ch.Count && i < 16; ++i) {
        std::string nm = eb.FNameToString(*reinterpret_cast<const FNameRaw*>(d + i * AnimBlendChild_Size + AnimBlendChild_Name));
        if (names) *names += (i ? ", " : "") + std::to_string(i) + " " + nm;
        std::string lo = nm;
        for (char& c : lo) c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
        if (pick < 0 && lo.find("cover") != std::string::npos && lo.find("not") == std::string::npos) pick = i;
    }
    return pick >= 0 ? pick : (ch.Count > 1 ? 1 : 0);
}
// v0.21.235 (me1-code, ME1's crash 004014, E4014-1): the game can give a pawn a new anim tree while its mesh component stays; the old
// nodes are freed and other objects take their addresses, and IsLiveObject says yes to those. A kept node counts only while its GObjects
// slot, class, name and mesh component are what they were; the slot and class are read first, only then is it an anim node.
struct KeptNode { UObject* node; int32_t index; const void* cls; FNameRaw name; const void* skel; };
KeptNode KeepNode(UObject* n) {
    return { n, Field<int32_t>(n, Object_Index), Field<const void*>(n, Object_Class), Field<FNameRaw>(n, AnimNode_NodeName), Field<const void*>(n, AnimObject_SkelComponent) };
}
bool SameNode(const KeptNode& k) {
    if (!k.node || !EngineBridge::Get().IsLiveObject(k.node)) return false;
    if (Field<int32_t>(k.node, Object_Index) != k.index || Field<const void*>(k.node, Object_Class) != k.cls) return false;
    const FNameRaw& n = Field<FNameRaw>(k.node, AnimNode_NodeName);
    return n.Index == k.name.Index && n.Number == k.name.Number && Field<const void*>(k.node, AnimObject_SkelComponent) == k.skel;
}
UObject* TreeRootOf(APawn* p) {
    EngineBridge& eb = EngineBridge::Get();
    UObject* mesh = Field<UObject*>(p, Pawn_Mesh);
    return (mesh && eb.IsLiveObject(mesh) && eb.IsA(mesh, "SkeletalMeshComponent")) ? Field<UObject*>(mesh, SkelMeshComp_Animations) : nullptr;
}
std::unordered_map<APawn*, bool> s_nodesLogged;
void HoldCoverNodes(APawn* p, bool inCover) {
    EngineBridge& eb = EngineBridge::Get();
    struct Cache { std::vector<UObject*> nodes; std::vector<KeptNode> kept; UObject* root = nullptr; double ms = -1e18; uint64_t epoch = 0; };
    static std::unordered_map<APawn*, Cache> s_cache;   // the tree walked at most every 2 s per pawn
    Cache& c = s_cache[p];
    const double now = EngineBridge::NowMs();
    bool stale = c.epoch != eb.WorldEpoch() || now - c.ms > 2000.0;
    UObject* root = TreeRootOf(p);
    if (root != c.root) stale = true;
    for (size_t i = 0; !stale && i < c.kept.size(); ++i) stale = !SameNode(c.kept[i]);
    if (stale) {
        CoverNodes(p, c.nodes);
        c.kept.clear();
        for (UObject* nd : c.nodes) c.kept.push_back(KeepNode(nd));
        c.root = root; c.ms = now; c.epoch = eb.WorldEpoch();
    }
    const std::vector<UObject*>& nodes = c.nodes;
    bool& logged = s_nodesLogged[p];
    if (nodes.empty()) { if (!logged && inCover) { logged = true; Log("CoverLE2: " + Nm(p) + " has no BioAnimNodeCover2Type in its anim tree"); } return; }
    for (UObject* nd : nodes) {
        std::string names;
        const int want = inCover ? InCoverChild(nd, logged ? nullptr : &names) : 0;
        const int32_t cur = Field<int32_t>(nd, AnimBlendList_ActiveChild);
        if (!logged && inCover) Log("CoverLE2: " + Nm(p) + "'s " + eb.FNameToString(Field<FNameRaw>(nd, AnimNode_NodeName)) + " (" + Nm(nd) +
                                    ") on child " + std::to_string(cur) + "; children " + names + "; held on " + std::to_string(want));
        if (cur != want) { Parms::SetActiveChild a{ want, 0.2f }; eb.Call(nd, "SetActiveChild", "AnimNodeBlendList", &a); }
    }
    if (inCover) logged = true;
}
void Hold(APawn* copy, uint8_t action, CopyCover& cc) {
    HoldCoverNodes(copy, true);   // v0.19.180
    EngineBridge& eb = EngineBridge::Get();
    std::string fixed;
    if (Field<uint8_t>(copy, Actor_Physics) != Physics_Walking) {
        Parms::SetPhysics ph{ Physics_Walking, {} };
        eb.Call(copy, "SetPhysics", "Actor", &ph);
        fixed += " physics walking";
    }
    uint32_t& fl = Field<uint32_t>(copy, BioPawn_FlagsA94);
    if (!(fl & BioPawn_bIsInStationaryCover)) { fl |= BioPawn_bIsInStationaryCover; fixed += " stationary"; }
    if (const uint8_t dir = DirectionOf(action); dir && Field<uint8_t>(copy, BioPawn_CoverDirection) != dir) {
        Parms::CoverByte d{ dir, {} };
        if (!eb.Call(copy, "SetCoverDirection", "BioPawn", &d)) Field<uint8_t>(copy, BioPawn_CoverDirection) = dir;
        fixed += " direction " + std::to_string(dir);
    }
    if (!fixed.empty() && cc.holdLogs < 6 && LogMore()) { ++cc.holdLogs; Log("CoverLE2: " + Nm(copy) + " in cover:" + fixed + "; " + Bytes(copy)); }
}
std::unordered_map<APawn*, CopyCover> s_copies;

void ApplyCover(APawn* copy, uint16_t flags) {
    EngineBridge& eb = EngineBridge::Get();
    if (!LiveBio(copy)) return;
    CopyCover& cc = s_copies[copy];
    if (cc.epoch != eb.WorldEpoch()) cc = CopyCover{ eb.WorldEpoch() };   // a new world: the address may be another pawn now
    const bool linked = LinkOf(copy) != nullptr;
    const bool typed = Field<uint8_t>(copy, BioPawn_CoverType) != 0;
    if (eb.IsDownOrDead(copy)) { if (linked || typed) Leave(copy, "down"); return; }
    const bool armed = Field<UObject*>(copy, Pawn_Weapon) != nullptr;
    const bool want = (flags & MovementFlags::InCover) != 0;
    if (want && !armed) {
        if (!cc.unarmedLogged) { cc.unarmedLogged = true; Log("CoverLE2: " + Nm(copy) + " has no weapon in hand; it stays out of cover (the game's cover code needs one)"); }
        if (linked || typed) Leave(copy, "no weapon in hand");
        return;
    }
    uint8_t action = static_cast<uint8_t>((flags & kActionMask) >> kActionShift);
    if (action > CoverAction_Max) action = 0;
    const uint8_t wantType = (flags & MovementFlags::Crouched) ? CoverType_MidLevel : CoverType_Standing;
    const double now = EngineBridge::NowMs();
    if (want && !linked && now >= cc.retryMs) {
        cc.retryMs = now + 1000.0;
        EnterAt(copy, wantType, action, "its player is in cover");
    } else if (!want && (linked || typed)) {
        Leave(copy, "its player left cover");
        HoldCoverNodes(copy, false);   // v0.19.180: back on child 0
        cc.retryMs = 0;
    } else if (want && (linked || typed) && Field<uint8_t>(copy, BioPawn_CoverAction) != action) {
        SetAction(copy, action);
        if ((flags & kActionMask) != (cc.lastFlags & kActionMask) && LogMore())
            Log("CoverLE2: " + Nm(copy) + " cover action " + std::to_string(action) + " (its player's); " + Bytes(copy));
    }
    if (want && LinkOf(copy)) Hold(copy, action, cc);   // v0.19.178
    else if (!want) cc.holdLogs = 0;
    cc.lastFlags = flags;
}
const PortGame::CoverSupport kCoverSupportLE2{ &CoverFlags, &ApplyCover };
const bool s_coverRegistered = (PortGame::RegisterCoverSupport(&kCoverSupportLE2), true);

// v0.21.47 (automation item 1): see the header comment. Every player once a second (refreshed well inside StateNet::kRefreshMs).
void ReportStateNet() {
    EngineBridge& eb = EngineBridge::Get();
    NetManager& net = NetManager::Get();
    static double s_nextMs = 0;
    const double now = EngineBridge::NowMs();
    if (now < s_nextMs || !net.IsActive()) return;
    s_nextMs = now + 1000.0;
    if (PortStateNet::SceneHere()) return;
    for (uint8_t slot = 0; slot < kMaxPlayers; ++slot) {
        if (net.IsHost() && slot != 0 && !net.IsSlotReady(slot)) continue;
        APawn* p = PortSquad::Get().PawnForSlot(slot);
        if (!LiveBio(p) || eb.IsDownOrDead(p)) continue;
        UObject* veh = Field<UObject*>(p, Pawn_DrivenVehicle);
        if (veh && eb.IsLiveObject(veh)) continue;
        const uint16_t f = CoverFlags(p);
        const int32_t type = (f & MovementFlags::InCover) ? ((f & MovementFlags::Crouched) ? 2 : 1) : 0;
        const int32_t action = type ? static_cast<int32_t>((f & kActionMask) >> kActionShift) : 0;
        StateNet::Report("player" + std::to_string(slot + 1), StateNet::Field::Cover, type, action);
    }
}
const bool s_snRegistered = (PortStateNet::RegisterExtra(&ReportStateNet), true);
} // namespace

// v0.21.73 (C2): what TryAcquireCover tests, in its order. Two of the tests are native (FindPlayerCover, CanPerformEnterCover), so only
// asking them tells which one refuses a possessed squadmate.
std::string AskBool(UObject* o, const char* fn, const char* cls) {
    Parms::BoolReturn r{};
    return EngineBridge::Get().Call(o, fn, cls, &r) ? (r.ReturnValue & 1u ? "1" : "0") : "?";
}
std::string FindCoverLine(UObject* pc, bool useRotation) {
    EngineBridge& eb = EngineBridge::Get();
    Parms::FindPlayerCover f{};
    f.bUseRotation = useRotation ? 1u : 0u;
    if (!eb.Call(pc, "FindPlayerCover", "BioPlayerController", &f)) return "the call FAILED";
    if (!(f.ReturnValue & 1u)) return "none";
    UObject* link = nullptr;
    std::memcpy(&link, f.Link, sizeof(link));
    char b[160];
    snprintf(b, sizeof(b), "%s slots %d/%d pct %.2f", link && eb.IsLiveObject(link) ? Nm(link).c_str() : "?", f.LtSlotIdx, f.RtSlotIdx, f.LtToRtPct);
    return b;
}
int ActionStateOf(APawn* p) {
    UObject* beh = Field<UObject*>(p, BioPawn_Behavior);
    return beh && EngineBridge::Get().IsLiveObject(beh) ? Field<uint8_t>(beh, BioPawnBehavior_ActionState) : -1;
}
APawn* s_keyPawn = nullptr;
double s_keyMs = 0;
int s_keyStep = 0;

void CoverKey(bool call) {
    EngineBridge& eb = EngineBridge::Get();
    APawn* p = eb.PlayerPawn();
    UObject* pc = eb.PC();
    if (!LiveBio(p) || !pc || !eb.IsA(pc, "BioPlayerController")) { Log("CoverLE2: key: no pawn or BioPlayerController of ours"); return; }
    const int act = ActionStateOf(p);
    UObject* weapon = Field<UObject*>(p, Pawn_Weapon);
    Log("CoverLE2: key: " + Nm(p) + " (" + eb.Name(eb.ClassOf(p)) + "): controller state " + StateName(pc) + ", pawn state " + StateName(p) + ", game mode " +
        std::to_string(eb.CurrentGameMode()) + ", action state " + std::to_string(act) + (act == 0 ? " (explore: the key only draws the weapon)" : act == 1 ? " (combat)" : " (?)") +
        ", weapon " + (weapon && eb.IsLiveObject(weapon) ? Nm(weapon) : std::string("none")) + ", CoverRespectsRotation " +
        ((Field<uint32_t>(pc, BioPlayerController_FlagsB7C) & BioPC_CoverRespectsRotation) ? "1" : "0"));
    Log("CoverLE2: key: FindPlayerCover " + FindCoverLine(pc, false) + "; with rotation " + FindCoverLine(pc, true) + "; IsInAnimatedTransition " +
        AskBool(p, "IsInAnimatedTransition", "BioPawn") + ", CanPerformEnterCover " + AskBool(pc, "CanPerformEnterCover", "BioPlayerController") +
        ", IsPerformingBlockingAction " + AskBool(p, "IsPerformingBlockingAction", "BioPawn") + ", IsLocalPlayerController " +
        AskBool(pc, "IsLocalPlayerController", "PlayerController"));
    if (!call) return;
    Parms::TryAcquireCover t{};
    const bool ran = eb.Call(pc, "TryAcquireCover", "BioPlayerController", &t);
    Log(std::string("CoverLE2: key: TryAcquireCover ") + (!ran ? "FAILED to run" : (t.ReturnValue & 1u) ? "returned 1" : "returned 0 (refused)") +
        ", action state now " + std::to_string(ActionStateOf(p)));
    s_keyPawn = p;
    s_keyMs = EngineBridge::NowMs();
    s_keyStep = ran ? 1 : 0;
    s_epoch = eb.WorldEpoch();
}

void KeyTick(double now) {
    if (!s_keyStep || now - s_keyMs < (s_keyStep == 1 ? 300.0 : 1500.0)) return;
    EngineBridge& eb = EngineBridge::Get();
    if (eb.WorldEpoch() != s_epoch || !LiveBio(s_keyPawn)) { Log("CoverLE2: key: the pawn is gone"); s_keyStep = 0; return; }
    UObject* pc = eb.PC();
    Log("CoverLE2: key: " + Nm(s_keyPawn) + (s_keyStep == 1 ? " 0.3 s" : " 1.5 s") + " later: " + (LinkOf(s_keyPawn) ? "IN COVER" : "NOT in cover") +
        ", controller state " + (pc ? StateName(pc) : std::string("-")) + "; " + Bytes(s_keyPawn));
    s_keyStep = s_keyStep == 1 ? 2 : 0;
}

// v0.21.191 (me2-qa 003596/003604/003607: Kismet's ForcePlayerIntoCover held the host's Shepard, and each goto was undone within
// seconds): BioPlayerController.LeaveCover = BioPawn.LeaveCover, then GotoState PlayerWalking. Leave() clears only the pawn.
bool LeaveOwn(const char* why) {
    EngineBridge& eb = EngineBridge::Get();
    UObject* pc = eb.PC();
    APawn* me = eb.PlayerPawn();
    if (!pc || !me || !eb.IsA(pc, "BioPlayerController") || !eb.IsA(me, "BioPawn")) return false;
    const std::string before = StateName(pc);
    if (!LinkOf(me) && before != "PlayerInCover" && before != "PlayerInAimBack") return false;
    const bool ok = eb.Call(pc, "LeaveCover", "BioPlayerController", nullptr);
    Log("CoverLE2: our " + Nm(me) + " leaves cover (" + why + "): LeaveCover " + (ok ? "called" : "NOT found") + ", controller state " +
        before + " -> " + StateName(pc) + "; " + Bytes(me));
    return true;
}

void Probe(const std::string& arg, APawn* named) {
    EngineBridge& eb = EngineBridge::Get();
    char cmd[16] = {0}, who[64] = {0};
    const int n = std::sscanf(arg.c_str(), "%15s %63s", cmd, who);
    const std::string c0 = cmd;
    const double now = EngineBridge::NowMs();
    const char* usage = "CoverLE2: probe: cover watch <pawn> [s] | fake <action> [type] [s] | enter <pawn> [action] | goto [<pawn>] | key [check] | leave <pawn> | off";
    if (c0 == "off") {
        s_watchUntilMs = s_fakeUntilMs = 0;
        s_watch = nullptr;
        s_keyStep = 0;
        Log("CoverLE2: probe off");
        return;
    }
    if (c0 == "key") { CoverKey(std::string(who) != "check"); return; }   // v0.21.73
    if (c0 == "fake") {
        int a = 0, t = CoverType_Standing;
        float s = 10.0f;
        std::sscanf(arg.c_str(), "%*15s %d %d %f", &a, &t, &s);
        s_fakeAction = static_cast<uint8_t>(a < 0 || a > CoverAction_Max ? 0 : a);
        s_fakeType = static_cast<uint8_t>(t == CoverType_MidLevel ? CoverType_MidLevel : CoverType_Standing);
        s_fakeUntilMs = now + (s > 0 ? s : 10.0f) * 1000.0;
        Log("CoverLE2: our pawn " + Nm(eb.PlayerPawn()) + " is sent as in cover (type " + std::to_string(s_fakeType) + ", action " +
            std::to_string(s_fakeAction) + ") for " + std::to_string(static_cast<int>(s > 0 ? s : 10.0f)) + " s");
        return;
    }
    if (c0 == "goto") {   // our pawn to a cover slot, facing it (for a test: then `cover fake` or the game's cover key)
        // v0.19.176 (QA 001271: the nearest slot was 2997 units from the other player, so no screenshot showed the pose, and the
        // cover key did nothing with Shepard facing away): `cover goto <pawn>` takes the slot nearest to that pawn (150 units at
        // least, so the two don't overlap); our pawn and our view turn to the slot's rotation (it faces the cover)
        APawn* me = eb.PlayerPawn();
        if (!LiveBio(me)) { Log("CoverLE2: goto: no pawn of ours"); return; }
        BuildSlots();
        APawn* nearOf = (n >= 2 && named && eb.IsLiveObject(named) && named != me) ? named : me;
        const FVector at = eb.Location(nearOf);
        const float minD = nearOf == me ? 0.0f : 150.0f;
        const Slot* best = nullptr;
        float bestD = nearOf == me ? 3000.0f : 1e9f;
        for (const Slot& s : s_slots) {
            const float d = (s.at - at).Size();
            if (d >= minD && d < bestD && eb.IsLiveObject(s.link)) { bestD = d; best = &s; }
        }
        if (!best) { Log("CoverLE2: goto: no cover slot near " + Nm(nearOf) + " (" + std::to_string(s_slots.size()) + " slots)"); return; }
        Parms::SetLocation loc{ { best->at.X, best->at.Y, best->at.Z + 10.0f }, 0 };
        const bool ok = eb.Call(me, "SetLocation", "Actor", &loc);
        Parms::GetSlotRotation gr{ best->idx, 0u, {} };
        std::string facing = "rotation unknown";
        if (eb.Call(best->link, "GetSlotRotation", "CoverLink", &gr)) {
            Parms::SetRotation sr{ { 0, gr.ReturnValue.Yaw, 0 }, 0 };
            eb.Call(me, "SetRotation", "Actor", &sr);
            if (UObject* pc = eb.PC()) Field<FRotatorRaw>(pc, Actor_Rotation) = { -1500, gr.ReturnValue.Yaw, 0 };   // the view too, a little down
            facing = "facing yaw " + std::to_string(gr.ReturnValue.Yaw & 0xFFFF);
        }
        Log("CoverLE2: goto " + Nm(best->link) + " slot " + std::to_string(best->idx) + " (" + std::to_string(static_cast<int>(bestD)) +
            " units from " + Nm(nearOf) + "): " + (ok ? "moved" : "SetLocation FAILED") + ", " + facing);
        return;
    }
    APawn* p = n >= 2 ? named : nullptr;
    if (!LiveBio(p)) { Log(std::string(usage) + " (no pawn '" + who + "')"); return; }
    s_epoch = eb.WorldEpoch();
    if (c0 == "watch") {
        int s = 30;
        std::sscanf(arg.c_str(), "%*15s %*63s %d", &s);
        s_watch = p;
        s_watchUntilMs = now + (s > 0 ? s : 30) * 1000.0;
        s_last.clear();
        Log("CoverLE2: watching " + Nm(p) + " for " + std::to_string(s > 0 ? s : 30) + " s: " + Bytes(p));
        return;
    }
    if (c0 == "enter") {
        int a = 0;
        std::sscanf(arg.c_str(), "%*15s %*63s %d", &a);
        EnterAt(p, CoverType_Standing, static_cast<uint8_t>(a < 0 || a > CoverAction_Max ? 0 : a), "probe");
        return;
    }
    if (c0 == "leave" && p == eb.PlayerPawn()) {   // v0.21.191: ours needs its controller's state changed too
        if (!LeaveOwn("probe")) Log("CoverLE2: leave: our " + Nm(p) + " is not in cover (controller state " + StateName(eb.PC()) + ")");
        return;
    }
    if (c0 == "leave") { Leave(p, "probe"); return; }
    Log(usage);
}

void Tick() {
    EngineBridge& eb = EngineBridge::Get();
    const double now = EngineBridge::NowMs();
    KeyTick(now);   // v0.21.73
    if (s_fakeUntilMs > 0 && now >= s_fakeUntilMs) { s_fakeUntilMs = 0; Log("CoverLE2: fake cover ended"); }
    if (s_watchUntilMs > 0) {
        if (now >= s_watchUntilMs || !LiveBio(s_watch) || eb.WorldEpoch() != s_epoch) {
            Log(std::string("CoverLE2: watch ") + (now >= s_watchUntilMs ? "done" : "stopped (the pawn is gone)"));
            s_watchUntilMs = 0;
            s_watch = nullptr;
        } else {
            const std::string cur = Bytes(s_watch);
            if (cur != s_last) { s_last = cur; Log("CoverLE2: " + Nm(s_watch) + ": " + cur); }
        }
    }
}

} // namespace CoverLE2
} // namespace ME3Coop
