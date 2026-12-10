#pragma once
// v0.20.57 (ME1 review O1; HANDOFF_Code_2026-10-27 item 5, ME2's B3 user decision 4 Nov "store credits should be shared"):
// ME1's stores through the host, with the host's credits. See StoreLE1.cpp.

#include <cstdint>
#include <string>

#include "EngineBridge.hpp"

namespace ME3Coop {
namespace StoreLE1 {

// Game thread, once per tick (from PortGame::ProbeTick): packet handlers on the first call, the host's credits to clients,
// a client's request timeout.
void Tick();
// The detour, before the shop handler's HandleEvent runs (game thread): false = swallow it (a client's buy or sell waits
// for the host). `shopClass` is BioSFHandler_Shop, resolved by RefreshGameHooks.
bool AllowShopEvent(UObject* handler, uint8_t command);
extern const void* g_shopClass;
// v0.21.2 (DECISIONS 2683d765 item 5): the detour, before BioSFHandler_Shop.SellAllJunk runs (the screen's own call): false =
// swallow it (a client's junk is sold through the host, item by item; what the host's game lacks stays).
bool AllowSellAllJunk(UObject* handler);
// v0.21.60 (001552's doubled Store text): the detour, before MassEffectGuiManager.ShowShopGui runs (game thread). In a session, a
// 'shop' panel still up (a client's first shop of the host's talk, left open) is taken down first: ShowShopGui adds a new one on
// top whatever is up (SFXGame.txt #21487).
void BeforeShowShop(UObject* mgr);
// Probe `store [list [filter]] | open [filter] | buy <n> | sell <n>` (QA's request after 000833: no shop on Runt's saves).
void Probe(const std::string& arg);

} // namespace StoreLE1
} // namespace ME3Coop
