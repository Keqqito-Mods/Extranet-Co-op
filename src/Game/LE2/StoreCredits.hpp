#pragma once
// v0.19.58 (ME2 B3, user decision 4 Nov: "Yes, store credits should be shared"): the host's credits are the party's.
// The host sends its Shepard's credits to the clients (PurchaseResult, itemType kItemTypeCredits); a client keeps the
// credits of the pawn it plays at that number, so its own store shows and charges the party's credits. A client's
// store buy (BioSeqAct_AwardTreasure, seen by its ActivateCount since v0.19.62) still runs in its own game, and is sent to the host
// (PurchaseRequest), whose game buys the same treasure (SFXPlotTreasure.AwardTreasure): the charge and the item land
// in the host's save. LE2 only; ME3's PurchaseRequest/Result packets, no wire change.
#include <string>

#include "EngineBridge.hpp"

namespace ME3Coop {
namespace StoreCredits {

constexpr uint8_t kItemTypeCredits = 0xE2;   // PurchaseRequest/Result.itemType for ME2's treasure buys and credit updates
constexpr uint8_t kResultCreditsOnly = 2;    // PurchaseResult.ok: no buy, the host's credits only

void Tick();                                 // game thread (PortGame::ProbeTick)
void Probe(const std::string& arg);          // v0.19.59: probe `store [buy <index>|back]`

} // namespace StoreCredits
} // namespace ME3Coop
