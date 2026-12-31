// v0.21.199 (me1-qa 002356/002155): on a client reloaded after the host's airlock launch on Feros the Normandy's outer hatch
// (BIOA_WAR20_08_PLC BioDoor_2, tag NorExteriorDoor, starting state Opened) looks shut; the host's stands open. The door sync compares state
// names (GetCurrentState) and logs nothing for it there, so the name is thought to say Opened while the mesh or the collision doesn't.
//   `doorinfo [name]`: the doors within 1500 units of our pawn (or the one named): state, transition, what their mesh plays, collision.
//   `doorset <name> force|cycle`: opens one here only. force = SetState(Opened) at once, without a transition; cycle = Closed at once, then
//   Opened the game's normal way.
// Diagnostics: nothing here runs unless a probe asks.
#include <cstdio>
#include <string>
#include <unordered_set>
#include <vector>

#include "Core/Log.hpp"
#include "EngineBridge.hpp"
#include "PortGame.hpp"
#include "PortSquad.hpp"
#include "SdkLayout.hpp"

namespace ME3Coop {
using namespace Sdk;

namespace {
std::string StateNameOf(UObject* state) {
    EngineBridge& eb = EngineBridge::Get();
    if (!state) return "none";
    if (!eb.IsLiveObject(state) || !eb.IsA(state, "BioState")) return "?";
    return eb.FNameToString(Field<FNameRaw>(state, BioState_StateName));
}

// What the mesh plays: every sequence node of its tree with weight.
std::string MeshAnims(UObject* mesh) {
    EngineBridge& eb = EngineBridge::Get();
    if (!mesh || !eb.IsLiveObject(mesh)) return "no mesh";
    if (!eb.IsA(mesh, "SkeletalMeshComponent")) return std::string("mesh ") + eb.Name(eb.ClassOf(mesh));
    std::vector<UObject*> todo{ Field<UObject*>(mesh, SkelMeshComp_Animations) };
    std::unordered_set<UObject*> seen;
    std::string out;
    int n = 0;
    while (!todo.empty() && seen.size() < 64) {
        UObject* node = todo.back();
        todo.pop_back();
        if (!node || !seen.insert(node).second || !eb.IsLiveObject(node)) continue;
        if (eb.IsA(node, "AnimNodeSequence")) {
            const float w = Field<float>(node, AnimNode_TotalWeight);
            char b[96];
            snprintf(b, sizeof b, " t=%.2f w=%.2f rate=%.2f %s", Field<float>(node, AnimSeq_CurrentTime), w, Field<float>(node, AnimSeq_Rate),
                     (Field<uint32_t>(node, AnimSeq_Flags) & 1u) ? "playing" : "stopped");
            if (n++ < 6) out += (out.empty() ? "" : ", ") + eb.FNameToString(Field<FNameRaw>(node, AnimSeq_Name)) + b;
        } else if (eb.IsA(node, "AnimNodeBlendBase")) {
            const auto& ch = Field<TArray<uint8_t>>(node, AnimBlend_Children);
            for (int i = 0; ch.Data && i < ch.Count && i < 32; ++i)
                todo.push_back(*reinterpret_cast<UObject**>(ch.Data + static_cast<size_t>(i) * AnimBlendChild_Size + AnimBlendChild_Anim));
        }
    }
    if (Field<uint32_t>(mesh, SkelMeshComp_Flags438) & SkelMeshComp_bPauseAnims) out += ", anims paused";
    return out.empty() ? "no sequence in its tree" : out;
}

void Describe(AActor* door, float dist) {
    EngineBridge& eb = EngineBridge::Get();
    UObject* beh = Field<UObject*>(door, ArtPlaceable_Behavior);
    if (!beh || !eb.IsLiveObject(beh)) { Log("Probe: doorinfo: " + eb.NameWithNumber(door) + ": no behavior"); return; }
    Parms::NameReturn cur{};
    eb.Call(beh, "GetCurrentState", "BioArtPlaceableBehavior", &cur);
    Parms::BoolReturn moving{};
    const bool haveMoving = eb.Call(beh, "IsTransitioning", "BioArtPlaceableBehavior", &moving);
    UObject* fsm = Field<UObject*>(door, ArtPlaceable_FSM);
    const bool haveFsm = fsm && eb.IsLiveObject(fsm) && eb.IsA(fsm, "BioFSMComponent");
    const uint32_t col = Field<uint32_t>(door, Actor_CollideFlags);
    char b[64];
    snprintf(b, sizeof b, "%.0f units", dist);
    std::string prox;   // v0.21.398: what the game's own closing reads
    if (eb.IsA(door, "BioDoor")) {
        UObject* type = Field<UObject*>(beh, BioActorBehavior_ActorType);
        const bool own = (Field<uint32_t>(beh, ActorBehavior_DeadFlags) & ActorBehavior_bUseRangeOverride) != 0 || !type || !eb.IsLiveObject(type);
        UObject* kept = Field<UObject*>(door, BioDoor_PlayerWithinProximity);
        APawn* pcPawn = eb.PlayerPawn();
        char r[96];
        snprintf(r, sizeof r, "; closes by range %.0f (%s), far close %.0f", own ? Field<float>(beh, ActorBehavior_UseRange) : Field<float>(type, BioActorType_UseRange),
                 own ? "its own" : "its type's", Field<float>(door, BioDoor_FarCloseDistance));
        prox = std::string(r) + ", player within: " + (kept ? (eb.IsLiveObject(kept) ? eb.NameWithNumber(kept) : std::string("?")) : std::string("none")) +
               ", our PC's pawn " + (pcPawn ? eb.NameWithNumber(pcPawn) + " at " + std::to_string(static_cast<int>((eb.Location(pcPawn) - eb.Location(door)).Size())) : std::string("none"));
    }
    Log("Probe: doorinfo: " + eb.FullPath(door, 16) + " (tag " + eb.FNameToString(eb.TagOf(door)) + ", " + b + "): state " +
        eb.FNameToString(cur.ReturnValue) + ", last " + eb.FNameToString(Field<FNameRaw>(beh, ArtPlaceableBehavior_LastState)) + ", pending " +
        (haveFsm ? StateNameOf(Field<UObject*>(fsm, FSMComp_PendingState)) + "/" + std::to_string(Field<uint8_t>(fsm, FSMComp_PendingChange)) : std::string("no FSM")) +
        ", transitioning " + (haveMoving ? (moving.ReturnValue ? "1" : "0") : "?") + "; collide " + ((col & Actor_bCollideActors) ? "1" : "0") +
        " block " + ((col & Actor_bBlockActors) ? "1" : "0") + " hidden " + ((Field<uint32_t>(door, Actor_HiddenFlags) & Actor_bHidden) ? "1" : "0") +
        prox + "; plays: " + MeshAnims(Field<UObject*>(door, ArtPlaceable_PlaceableMesh)));
}
}  // namespace

void DoorInfoLE1(const std::string& name) {
    EngineBridge& eb = EngineBridge::Get();
    APawn* me = PortSquad::Get().PossessedPawn();
    if (!me) me = eb.PlayerPawn();
    int n = 0, all = 0;
    for (const auto& d : PortGame::Doors()) {
        ++all;
        const float dist = me ? (eb.Location(me) - eb.Location(d.door)).Size() : 0.0f;
        if (name.empty() ? dist > 1500.0f : eb.NameWithNumber(d.door) != name) continue;
        if (++n <= 12) Describe(d.door, dist);
    }
    Log("Probe: doorinfo: " + std::to_string(n) + " of " + std::to_string(all) + " doors" + (name.empty() ? " within 1500 units" : " named " + name));
}

void DoorSetLE1(const std::string& name, const std::string& how) {
    EngineBridge& eb = EngineBridge::Get();
    APawn* me = PortSquad::Get().PossessedPawn();
    if (!me) me = eb.PlayerPawn();
    AActor* pick = nullptr;      // door names repeat across levels: the nearest one of that name
    float best = 0.0f;
    for (const auto& d : PortGame::Doors()) {
        if (eb.NameWithNumber(d.door) != name) continue;
        const float dist = me ? (eb.Location(me) - eb.Location(d.door)).Size() : 0.0f;
        if (!pick || dist < best) { pick = d.door; best = dist; }
    }
    if (!pick || (how != "force" && how != "cycle")) {
        Log("Probe: doorset <door name> force|cycle" + std::string(pick ? "" : ": no door named '" + name + "' here"));
        return;
    }
    UObject* beh = Field<UObject*>(pick, ArtPlaceable_Behavior);
    FNameRaw open{}, closed{};
    if (!beh || !eb.IsLiveObject(beh) || !eb.FindName("Opened", open) || !eb.FindName("Closed", closed)) { Log("Probe: doorset: no behavior or state names"); return; }
    auto set = [&](const FNameRaw& to, bool now) {
        Parms::ArtSetState p{};
        p.ToState = to;
        p.IgnoreTransition = now ? 1u : 0u;
        p.bRightNow = now ? 1u : 0u;
        const bool called = eb.Call(beh, "SetState", "BioArtPlaceableBehavior", &p);
        return std::string(!called ? "NOT called" : p.ReturnValue ? "taken" : "refused");
    };
    Describe(pick, best);
    std::string r;
    if (how == "cycle") r = "Closed at once " + set(closed, true) + ", then Opened " + set(open, false);
    else r = "Opened at once " + set(open, true);
    Log("Probe: doorset " + name + " " + how + " (this game only): " + r);
    Describe(pick, best);
}

}  // namespace ME3Coop
