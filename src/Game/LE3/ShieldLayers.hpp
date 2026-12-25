#pragma once
// v0.21.172 (E4009-1): the shields a pawn holds (each an SFXShield_Base in its inventory chain, in the order a hit goes through them).
// Game thread only.
#include <cstdio>
#include <string>
#include <vector>
#include "EngineBridge.hpp"
#include "SdkLayout.hpp"

namespace ME3Coop {

inline std::vector<UObject*> ShieldLayers(EngineBridge& eb, APawn* p) {
    std::vector<UObject*> out;
    UObject* inv = p && eb.IsA(p, "BioPawn") ? Field<UObject*>(p, Sdk::Pawn_InvManager) : nullptr;
    if (!inv || !eb.IsLiveObject(inv) || eb.IsPendingKill(inv)) return out;
    UObject* it = Field<UObject*>(inv, Sdk::InvManager_InventoryChain);
    // a generator may hand out one per second: a long chain is read to its end
    for (int i = 0; it && eb.IsLiveObject(it) && i < 1024; ++i, it = Field<UObject*>(it, Sdk::Inventory_Next))
        if (eb.IsA(it, "SFXShield_Base")) out.push_back(it);
    return out;
}

inline std::string ShieldLayersText(EngineBridge& eb, const std::vector<UObject*>& layers) {
    std::string s;
    for (size_t i = 0; i < layers.size() && i < 8; ++i) {
        char part[64];
        snprintf(part, sizeof(part), " %.0f/%.0f", Field<float>(layers[i], Sdk::Shield_CurrentShields), Field<float>(layers[i], Sdk::Shield_MaxShieldsValue));
        s += (i ? ", " : " ") + eb.NameWithNumber(layers[i]) + part;
    }
    if (layers.size() > 8) s += ", " + std::to_string(layers.size() - 8) + " more";
    return s;
}

}  // namespace ME3Coop
