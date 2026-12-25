#pragma once
// v0.21.344 (me1-qa 004014, E4014-1: a client crashed 4.6 s into Saren's death scene, FollowBlends reading a garbage Children pointer).
// Anim nodes kept from one tick to the next. The game can give a pawn a new anim tree while its mesh component stays (the scene did); the
// old nodes are freed and other objects take their addresses, and IsLiveObject says yes to those: the crash's own log line lists Shepard's
// four aim nodes as 'None', 'StandingGunAiming', 'Death', 'Death'. So a kept node counts only while everything it was still holds: its
// GObjects slot, class, name and mesh component, and its tree's root is the one the mesh has now.

#include <cstdint>
#include <vector>

#include "EngineBridge.hpp"
#include "SdkLayout.hpp"

namespace ME3Coop { namespace AnimRefLE1 {

inline bool g_oldCheck = false;   // v0.21.345, probe `cover nodecheck old`: as before .344 (IsLiveObject only), to show the crash is this one

struct NodeId {
    UObject* node = nullptr;
    int32_t index = -1;
    const void* cls = nullptr;
    Sdk::FNameRaw name{};
    const void* skel = nullptr;
};

inline NodeId Of(UObject* n) {
    NodeId i;
    if (!n || !EngineBridge::Get().IsLiveObject(n)) return i;
    i.node = n;
    i.index = Field<int32_t>(n, Sdk::Object_Index);
    i.cls = Field<const void*>(n, Sdk::Object_Class);
    i.name = Field<Sdk::FNameRaw>(n, Sdk::AnimNode_NodeName);
    i.skel = Field<const void*>(n, Sdk::AnimObject_SkelComponent);
    return i;
}

// (the slot and the class first: only then is it an anim node, whose other fields may be read)
inline bool Same(const NodeId& i) {
    if (!i.node || !EngineBridge::Get().IsLiveObject(i.node)) return false;
    if (g_oldCheck) return true;
    if (Field<int32_t>(i.node, Sdk::Object_Index) != i.index || Field<const void*>(i.node, Sdk::Object_Class) != i.cls) return false;
    const Sdk::FNameRaw& n = Field<Sdk::FNameRaw>(i.node, Sdk::AnimNode_NodeName);
    return n.Index == i.name.Index && n.Number == i.name.Number && Field<const void*>(i.node, Sdk::AnimObject_SkelComponent) == i.skel;
}

inline UObject* RootOf(APawn* p) {
    EngineBridge& eb = EngineBridge::Get();
    UObject* mesh = Field<UObject*>(p, Sdk::Pawn_Mesh);
    return mesh && eb.IsLiveObject(mesh) && eb.IsA(mesh, "SkeletalMeshComponent") ? Field<UObject*>(mesh, Sdk::SkelMeshComp_Animations) : nullptr;
}

// The nodes a caller keeps of one pawn's tree
struct Kept {
    NodeId root;
    std::vector<NodeId> nodes;
    void Keep(APawn* p, const std::vector<UObject*>& of) {
        root = Of(RootOf(p));
        nodes.clear();
        for (UObject* n : of) if (n) nodes.push_back(Of(n));
    }
    // False: look the tree up again, and touch none of the nodes kept
    bool Holds(APawn* p) const {
        if (!g_oldCheck && (RootOf(p) != root.node || (root.node && !Same(root)))) return false;
        for (const NodeId& i : nodes) if (!Same(i)) return false;
        return true;
    }
};

} } // namespace ME3Coop::AnimRefLE1
