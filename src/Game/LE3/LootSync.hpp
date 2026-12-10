#pragma once
// LootSync: pickups and loot (v0.8.0, roadmap stage 3 item 26).
//
// ME3's pickups only work for an SFXPawn_Player: SFXTreasureUseModule.OnUsed (medi-gel, credits,
// grenades, ammo) and SFXDroppedPickup.Used (weapons) return early for anyone else, so a client
// controlling a squadmate could not loot. Now the client's Use key on (or next to) a pickup sends
// PickupRequest; the host checks the client's squadmate is in reach and runs the same function with
// its own Shepard as the user, so the loot goes to the party (the host's save). The host then
// announces PickupTaken, also for pickups the host takes itself, and every client disables or
// removes its copy. Ammo boxes are left alone in the host's game: they refill Shepard's weapons. v0.13.0: a client's Use at
// one refills its own squadmate's weapons in its own game (RefillOwnAmmo), and possessed squadmates pick up thermal clips.
// Identity: FNV-1a of the pickup's full path (placed actors have the same name everywhere), with kind
// + nearest position for spawned ones. Game thread only.

#include <array>
#include <string>
#include <unordered_map>
#include <vector>

#include "Network/PacketDefs.hpp"
#include "EngineBridge.hpp"

namespace ME3Coop {

class LootSync {
public:
    static LootSync& Get();
    void Initialize();
    void Tick();
    void OnSessionEnded();
    void ProbeList();                              // loot: list pickups seen in this world
    void ProbeAmmo();                              // v0.13.0 ammo: our weapons' spare ammo, pickup flag, thermal clips near us
    void ProbeKeyBinds(const std::string& filter); // v0.11.1 keybinds: the game's live bindings (Default mode; "all" = every mode)
    static uint32_t UseKey();                      // v0.11.1: the Use key in effect (ini key, or the game's action key for "Game")
    uint32_t GameMeleeKey() const { return m_gameMeleeKey; }   // C2: the key the game binds to PC_Melee (0 = not read yet)

private:
    LootSync() = default;
    struct Pickup {
        AActor* actor = nullptr;
        UObject* module = nullptr;                 // SFXTreasureUseModule for kind Treasure (armor / node: its use module)
        uint8_t kind = 0;
        uint32_t pathHash = 0;
        FVector at;
        int lastResource = -1;
        bool taken = false;
        std::string name;                          // v0.10.2: cached at scan time (a vanished actor can't be read)
        double nearShepardMs = 0;                  // v0.10.2: host: last time a player's character was within reach of it
        uint8_t nearSlot = 0;                      // v0.11.0: which player (the nearest at that time)
        float nearDist = 0;
    };
    void Scan();
    Pickup* Find(uint8_t kind, uint32_t pathHash, const FVector& at, float maxDist);
    Pickup* FindNear(const FVector& at, float maxDist, std::string* whyNot);
    static const char* Describe(const Pickup& p);
    void ClientUseTick(double now);
    void HostWatchTick(double now);
    void HandleRequest(uint8_t slot, const PickupRequestPacket& p);
    void HandleTaken(const PickupTakenPacket& p);
    void Announce(Pickup& p, uint8_t bySlot, bool alive = true);
    void NearShepardTick(double now);              // v0.10.2: host: which spawned pickups Shepard is next to
    void RefreshGameActionKey();                   // v0.11.1: read the key bound to PC_Action (every 5 s)
    double m_nextKeyReadMs = 0;
    std::string m_gameActionName;
    uint32_t m_gameMeleeKey = 0;
    std::string m_keyProblem;

    std::vector<Pickup> m_pickups;
    std::vector<uint32_t> m_ammoUsed;              // v0.13.0: client: crates we refilled from in this world
    void RefillOwnAmmo(APawn* me);                 // v0.13.0 (stage 9 §7): Use at an ammo crate (client)
    // v0.10.1 (Cowork): a spawned pickup counts as taken only if it is still gone on the next scan in
    // the same world (a reload tears the old world down before the epoch changes).
    std::vector<Pickup> m_vanished;
    int m_quietVanishLogs = 0;
    double m_nextNearMs = 0;
    uint64_t m_epoch = 0;
    double m_nextScanMs = 0, m_nextWatchMs = 0, m_lastRequestMs = 0;
    bool m_useWasDown = false;

    // v0.18.4 (WORKLIST_2026-10-20d S5, one route for every pickup): the host mirrors two of the engine stores every
    // lasting pickup ends in (the used-node GUIDs and the player variables) as they change; clients apply them and
    // their nodes disable themselves (the GUID list at spawn, DisabilityCheck on the variables).
    using Guid = std::array<int32_t, 4>;
    void StoresTick(double now);                   // host: UseModuleList / PlayerVariables changes -> PickupStore
    void HandleStore(const PickupStorePacket& p);  // client
    static void ReadUsedGuids(std::vector<Guid>& out);
    static void ReadPlayerVariables(std::unordered_map<std::string, int32_t>& out);
    static bool SetPlayerVariableHere(const std::string& name, int32_t value, std::string& how);
    void DisableHere(Pickup& p);                   // client: the kind's own disable (+ the node's GUID through Used)
    static bool SavedUseUsed(UObject* module);     // SFXModule_SavedUse.HasBeenUsed
    static std::vector<UObject*> MessageBoxes();   // live BioSFHandler_MessageBox objects
    void CloseHostPickupBoxes(const std::vector<UObject*>& before);   // host: the weapon choice a client's pickup opened
    static std::string ItemName(const Pickup& p);  // "Shotgun Raider" (the item class) or ""
    std::vector<Guid> m_hostGuids;
    std::unordered_map<std::string, int32_t> m_hostVars;
    bool m_storesBaseline = false;
    uint64_t m_storesEpoch = 0;
    double m_nextStoresMs = 0;
    uint8_t m_lastTaker = 0;                       // host: who took the last pickup (credited in PickupStore)
    double m_lastTakeMs = 0;
    double m_closeBoxUntilMs = 0;                  // host: keep removing a queued 'WeaponPickupUI' box until then
    int m_storeLogs = 0;
    // v0.21.4 (people session 13 Nov A2: the flamethrower pickup came back while Player 3 held one): host: a heavy-weapon factory a
    // client took, until its LastWeaponPickedUp names the weapon its squadmate holds here (the game then holds the respawn)
    struct HeavyHeld { UObject* factory = nullptr; APawn* pawn = nullptr; double sinceMs = 0; };
    std::vector<HeavyHeld> m_heavyHeld;
    void HeavyFactoryTick(double now);
};

} // namespace ME3Coop
