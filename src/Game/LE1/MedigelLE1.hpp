#pragma once
// v0.21.204 (user decision 11 Dec ~08:00): one medi-gel pool in ME1, the host's. See MedigelLE1.cpp.

#include <cstdint>

#include "Network/PacketDefs.hpp"

namespace ME3Coop {
namespace MedigelLE1 {

constexpr uint8_t kMedigelUse = 5;   // PurchaseRequest/Result.itemType (StoreLE1 has 0-4): one medi-gel, please / the answer (price = what is left)

void Tick();                                       // game thread (PortGame::ProbeTick)
void HostRequest(uint8_t slot);                    // host: a client's request (from StoreLE1's PurchaseRequest handler)
void ClientResult(const PurchaseResultPacket& r);  // client: the host's answer (from StoreLE1's PurchaseResult handler)
void LogHud();                                     // probe "medigel hud" (v0.21.206)
bool RequestHeal(const char* how);                 // client: ask for one; false = not a client in a session

} // namespace MedigelLE1
} // namespace ME3Coop
