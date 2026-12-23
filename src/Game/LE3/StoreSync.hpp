#pragma once
// StoreSync (v0.14.0, stage 9 F1): a client's store purchases go through the host (user decision
// 2026-10-16: the squad shares the host's credits; the host buys).
//
// The store screen (SFXGUI_Store, on PC SFXGUI_PCStore) calls ExBuy(index) from its Flash movie through
// ProcessEvent (functrace 2026-10-16); ExBuy opens the game's confirm box, whose answer runs
// ConfirmationMessageBoxInputPressed as a script delegate (not through ProcessEvent). So on a client:
//   * ExBuy on a buyable item is swallowed; the first press arms the item (banner "press Buy again"), the
//     second within 8 s sends PurchaseRequest {StoreGUIData path, NestedStoreGUIData path, ItemClassName, type}.
//   * Shepard-only items (powers, respecs, intel rewards) are left to the host.
// Host: finds both store data objects by path and the item in their StoreItemArray, checks it is unlocked
// (PlotUnlockID, PlotUnlockConditionalID), works out the price the way SFXGUI_Store does (GetCalculatedItemCost:
// store/nested discount or markup, global discounts; weapon upgrades from WeaponUpgradeCosts by level), checks
// Shepard's credits, then does what ConfirmationMessageBoxInputPressed does: SFXWeapon.Upgrade /
// SFXWeaponMod.Upgrade (static, on the class's default object; nothing is charged when they refuse), credits,
// PlotPurchaseID bools, PlotPurchaseInt, PVsToIncrement (existing player variables only: an FName can't be
// made from outside the VM). Answers PurchaseResult with the squad's credits.
// Client on success: takes the host's credit count, does the same steps without charging (so its store and
// weapons match), and refreshes the open store screen.
// Game thread only.

#include <string>

#include "Network/PacketDefs.hpp"
#include "EngineBridge.hpp"

namespace ME3Coop {

class StoreSync {
public:
    static StoreSync& Get();
    void Initialize();
    void Tick();
    void OnSessionEnded();
    bool OnStoreBuy(UObject* store, int index);    // hook (game thread): false = swallow ExBuy
    std::string Banner() const;                    // client: the purchase line for the HUD ("" none)
    void ProbeStores(const std::string& args);     // storeinfo [path]: loaded stores, or one store's items and prices
    void ProbeBuy(const std::string& args);        // v0.21.116: storebuy [index]: the open screen's items, or press Buy on one

private:
    StoreSync() = default;
    UObject* ResolveStoreData(const std::string& path, std::string* how);   // v0.17.0 (P4.3)
    uint8_t* FindItem(UObject* data, UObject* nested, const std::string& itemClass, uint8_t type, const std::string& itemName = std::string());
    int CalculatedCost(UObject* data, UObject* nested, int base);
    int Price(UObject* data, UObject* nested, const uint8_t* item, std::string& why);   // -1 = not for sale
    bool Apply(APawn* customer, UObject* data, UObject* nested, const std::string& itemClass, uint8_t type,
               bool charge, int& price, std::string& why, const std::string& itemName = std::string());
    void HandleRequest(uint8_t slot, const PurchaseRequestPacket& p);
    void HandleResult(const PurchaseResultPacket& p);
    UObject* StoreDefault();                       // Default__SFXGUI_Store (config)
    UObject* PlotTable();
    bool PlotBool(int id);
    bool Conditional(int id);
    UObject* OpenStore();                          // the client's open store screen, if any
    APawn* ShepardHere();                          // the local SFXPawn_Player (the customer)
    void SetBanner(const std::string& text, double seconds);

    UObject* m_cdo = nullptr;
    // Client.
    UObject* m_armStore = nullptr;
    int m_armIndex = -1;
    double m_armMs = 0;
    struct Pending { bool active = false; std::string store, nested, item, name; uint8_t type = 0; double sentMs = 0; } m_pending;
    std::string m_refusedName, m_refusedWhy;   // v0.18.0 (P4.2): the host's last refusal, not asked again for 5 s
    double m_refusedMs = 0;
    static std::string ItemsOf(UObject* data, UObject* nested, uint8_t type);   // v0.18.0: what a store sells (for refusals)
    std::string m_banner;
    double m_bannerUntilMs = 0;
};

} // namespace ME3Coop
