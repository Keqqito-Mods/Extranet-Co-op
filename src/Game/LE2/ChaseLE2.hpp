#pragma once
// v0.21.203 (ME2; the user, DECISIONS 22 Dec ~17:15): the Shadow Broker car chase (BioP_Exp1Lvl2) is one chase: both players chase the
// host's target, only the host's game fails, restarts or ends it, and both arrive at the hotel. The co-op player keeps its own taxi
// (HammerLE2). Until then each copy ran the level's whole chase by itself (me2-qa 003772, 003777).
//   Host: twice a second where the target's matinee is (KismetOpSeek); after the chase a save for the clients.
//   Client: its target's matinee goes where the host's is; its own fail, end and visibility test are switched off at their input links;
//   a new taxi waits until our copy of the host's stands where the host's does; far behind, ours is put beside the host's; once the host
//   is past the chase, its next save is loaded (the hotel, with the host's new squad).
// Game thread only (HammerLE2::Tick).

#include "EngineBridge.hpp"   // APawn (an alias)

namespace ME3Coop {
namespace ChaseLE2 {
void Tick(double now);
bool TaxiMayStart(APawn* hostCopy, double now);   // client: false while a new taxi of ours should wait (this map's chase only)
}
}
