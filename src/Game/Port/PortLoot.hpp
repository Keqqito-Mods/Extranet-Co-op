#pragma once
// v0.19.12 PortLoot (ME2; overnight Track 3 item 1, ME3's LootSync of v0.8.0 on the port interface): one-use pickups go
// through the host, whose game is the truth.
//
// ME2's pickups (credits, salvage, medi-gel, heavy ammo, probes) are actors with an SFXTreasureUseModule. Shepard's (or a
// possessed squadmate's) Use calls its OnUsed as a script delegate, which never reaches ProcessEvent, so it can't be
// swallowed: the module watches each copy's ResourcePercent instead (PortGame::ReadLoot).
//   * Client: a pickup of ours that empties without the host having said so was taken here: PickupRequest (kind
//     Treasure, FNV-1a of the module's path, the actor's position) goes to the host. What our own game awarded stays in
//     our game until the next host save is loaded (the host's save is the truth).
//   * Host: a request for a pickup that still holds something runs the game's own OnUsed with the host's Shepard as the
//     user (the award goes to the host's inventory = the party's), then announces it like every pickup the host's own
//     game empties: PickupTaken (byPlayer = who took it) to every client, which empties and greys its copy
//     (SetTargetable(false)). The host repeats the list of pickups taken in this world every 15 s for late loaders.
// ME1: PortGame::LootClassName() is null (BioContainer's loot screen is an item list, not one award); the module logs once
// and does nothing. Ammo crates and thermal clips (SFXAmmoContainer, SFXDroppedAmmo) stay local, as in ME3.
// Kismet-driven loot (upgrades, datapads, wall safes after a bypass) is a Used event: PortKismet's route, unchanged.

#include <cstdint>
#include <string>
#include <unordered_set>
#include <vector>

#include "Network/PacketDefs.hpp"
#include "EngineBridge.hpp"

namespace ME3Coop {

class PortLoot {
public:
    static PortLoot& Get();
    void Initialize();
    void Tick();
    void OnSessionEnded();
    // cooptest loot [list [all] | take <n> | ask <n> | hide <n> | taken <n>]: list the pickups here (n = list number);
    // take: as the host, a request from Player 2 for pickup n; ask: as a client, our own take of n (OnUsed here, as Use
    // does, then the request); hide: as a client, the host's PickupTaken for n; taken: the host's own take (OnUsed).
    void Probe(const std::string& args);

private:
    PortLoot() = default;
    struct Pickup {
        UObject* module = nullptr;
        int32_t gobjIndex = -1;
        uint32_t hash = 0;
        std::string name;           // the owner actor's name (cached)
        FVector at{};
        int type = -1;
        int lastPercent = -1;       // -1: not read yet
        bool hostSaidTaken = false; // client: the host's PickupTaken came (our copy emptied by us)
        bool asked = false;         // client: our request went out
        bool announced = false;     // host: PickupTaken sent
        bool levelLogged = false;   // v0.21.371: "its level isn't shown" logged
        double askedMs = 0;         // v0.20.23: client: when the request went out
        bool noAnswerLogged = false;// v0.20.23: client: "no answer in 5 s" logged
    };
    void ResetWorld();
    void Scan();
    void Poll(double now);
    Pickup* Find(uint32_t hash, const FVector& at);
    Pickup* ByListNumber(int n);
    void HandleRequest(uint8_t slot, const PickupRequestPacket& p);
    void HandleTaken(const PickupTakenPacket& p);
    void Announce(Pickup& p, uint8_t bySlot);
    void ClientTook(Pickup& p);
    void ReportStateNet(double now);   // v0.21.50: each nearby pickup's taken state to StateNet

    std::vector<Pickup> m_pickups;
    std::unordered_set<uint32_t> m_takenHashes;   // host: announced in this world (resent every 15 s)
    uint64_t m_epoch = 0;
    double m_nextScanMs = 0, m_nextPollMs = 0, m_nextResendMs = 0, m_nextReportMs = 0;
    bool m_loggedNoLoot = false;
    int m_logs = 0;
};

} // namespace ME3Coop
