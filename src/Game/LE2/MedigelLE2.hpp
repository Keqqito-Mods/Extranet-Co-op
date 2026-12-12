#pragma once
// ME2 v0.21.83 (user decision 11 Dec ~09:15: "yes the numbers should match"): the host's medi-gel is the party's. See MedigelLE2.cpp.

#include <cstdint>
#include <string>

#include "Network/PacketDefs.hpp"

namespace ME3Coop {
namespace MedigelLE2 {

constexpr uint8_t kItemTypeMedigel = 0xE3;   // PurchaseRequest/Result.itemType (StoreCredits has 0xE2): use First Aid, please / the answer (price = what is left)

void Tick();                                       // game thread (PortGame::ProbeTick)
void HostRequest(uint8_t slot);                    // host: a client's request (StoreCredits' PurchaseRequest handler passes it on)
void ClientResult(const PurchaseResultPacket& r);  // client: the host's answer (StoreCredits' PurchaseResult handler passes it on)
void Probe(const std::string& arg);                // probe `medigel [<n>|use|kill <tag>]`: read both counts here / set ours / First Aid (a client asks the host)

} // namespace MedigelLE2
} // namespace ME3Coop
