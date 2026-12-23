// v0.19.58 (ME2 B3): shared store credits. See StoreCredits.hpp.
#include "StoreCredits.hpp"
#include "MedigelLE2.hpp"

#include <algorithm>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <string>
#include <vector>

#include "Core/Log.hpp"
#include "EngineBridge.hpp"
#include "Network/NetManager.hpp"
#include "PortSquad.hpp"
#include "Util/Validation.hpp"

namespace ME3Coop {
namespace StoreCredits {

using namespace Sdk;

namespace {
constexpr double kHostCheckMs = 1000.0;     // the host looks at its credits once a second
constexpr double kHostResendMs = 10000.0;   // and sends them every 10 s anyway (a player who joined since)
constexpr double kClientApplyMs = 500.0;
constexpr double kPendingMs = 8000.0;       // a client's buy waits this long for the host's answer before the host's number wins
constexpr int kMaxLogs = 60;                // per world

bool s_registered = false;
UClass* s_buyClass = nullptr;
UClass* s_resClass = nullptr;               // v0.19.64: SFXSeqAct_AwardResource (the kiosks' upgrades charge through it)
constexpr const char* kUpgradeItem = "upgrade";   // PurchaseRequest.item for an upgrade buy; .store = its SequenceReference
// v0.19.64 host: transition ops we started with their outputs held off, and when to let them go again
struct Held { UObject* op; double untilMs; uint32_t wasOff; };   // wasOff: output links already disabled by the level
std::vector<Held> s_held;
uint64_t s_epoch = 0;
int s_logs = 0;
// host
int s_sent = -1;
double s_lastCheckMs = 0, s_lastSendMs = 0;
// client
int s_hostCredits = -1;                     // the host's credits, as last heard (-1 none yet)
double s_lastApplyMs = 0;
double s_pendingUntilMs = 0;                // a buy of ours the host hasn't answered yet
int s_pendingCredits = -1;                  // our credits after that buy
int s_lastSet = -1;                         // v0.19.60: the number our pawn had at our last check
void* s_lastSetPawn = nullptr;              // v0.19.62: ... and whose (a new pawn's own 0 is no spend)
// v0.19.62: the buy ops, watched by their ActivateCount (either side)
constexpr double kScanMs = 5000.0;
struct Watched { UObject* op; int32_t count; bool resource; };
std::vector<Watched> s_ops;
double s_nextScanMs = 0;
int s_prevCredits = -1;                     // our pawn's credits at the end of the last tick
void* s_prevPawn = nullptr;

void Note(const std::string& line) {
    if (++s_logs <= kMaxLogs) Log("StoreCredits: " + line);
}

int* CreditsOf(APawn* pawn) {
    EngineBridge& eb = EngineBridge::Get();
    if (!pawn || !eb.IsLiveObject(pawn)) return nullptr;
    // v0.19.162 (QA 001211/001223: the host in the Hammerhead sent the party's credits as 0, its vehicle's inventory): a vehicle's driver's
    if (eb.IsA(pawn, "Vehicle")) {
        APawn* drv = Field<APawn*>(pawn, Vehicle_Driver);
        if (!drv || drv == pawn || !eb.IsLiveObject(drv) || eb.IsA(drv, "Vehicle")) return nullptr;
        pawn = drv;
    }
    UObject* inv = Field<UObject*>(pawn, Pawn_InvManager);
    if (!inv || !eb.IsLiveObject(inv) || !eb.IsA(inv, "SFXInventoryManager")) return nullptr;
    return &Field<int32_t>(inv, SFXInvManager_Credits);
}

void SendCredits(int credits) {
    PurchaseResultPacket out{};
    out.ok = kResultCreditsOnly;
    out.itemType = kItemTypeCredits;
    out.creditsAfter = credits;
    NetManager::Get().Broadcast(CH_WORLD, out, true);
    s_sent = credits;
    s_lastSendMs = EngineBridge::NowMs();
}

// The host: buy treasure `id` for a client's buy in its own game.
void HostBuy(uint8_t slot, const PurchaseRequestPacket& p) {
    EngineBridge& eb = EngineBridge::Get();
    const std::string idText = SafeString(p.item);
    const bool discount = SafeString(p.itemName) == "1";
    char* end = nullptr;
    const long id = strtol(idText.c_str(), &end, 10);
    PurchaseResultPacket out{};
    out.itemType = kItemTypeCredits;
    snprintf(out.item, sizeof(out.item), "%s", idText.c_str());
    int* credits = CreditsOf(eb.PlayerPawn());
    UObject* wi = eb.WorldInfo();
    UObject* treasure = (wi && eb.IsA(wi, "BioWorldInfo")) ? Field<UObject*>(wi, BioWorldInfo_Treasure) : nullptr;
    const char* why = nullptr;
    if (idText.empty() || !end || *end != '\0' || id <= 0 || id > 100000) why = "no treasure id";
    else if (!credits) why = "the host's Shepard has no credits here";
    else if (!treasure || !eb.IsLiveObject(treasure)) why = "the host's world has no treasure table";
    if (!why) {
        const int before = *credits;
        Parms::AwardTreasure a{ static_cast<int32_t>(id), discount ? 1u : 0u, 0u };
        if (!eb.Call(treasure, "AwardTreasure", "SFXPlotTreasure", &a)) why = "the call failed";
        else if (!a.ReturnValue) why = "the host's game refused it (owned already, can't afford or doesn't qualify)";
        out.ok = (!why && a.ReturnValue) ? 1 : 0;
        credits = CreditsOf(eb.PlayerPawn());
        const int after = credits ? *credits : before;
        out.price = before - after;
        out.creditsAfter = after;
        Note("Player " + std::to_string(slot + 1) + " bought treasure " + idText + (discount ? " (discount)" : "") + " in its game: " +
             (out.ok ? "bought here too, " + std::to_string(before) + " -> " + std::to_string(after) + " credits" : std::string("NOT bought here: ") + why));
    } else {
        out.creditsAfter = credits ? *credits : -1;
        Note("Player " + std::to_string(slot + 1) + "'s buy of treasure '" + idText + "' NOT made: " + why);
    }
    if (why) snprintf(out.reason, sizeof(out.reason), "%s", why);
    NetManager::Get().SendToSlot(slot, CH_WORLD, out, true);
    if (out.creditsAfter >= 0) SendCredits(out.creditsAfter);   // everyone has the new number at once
}

// v0.19.64 (000682): the host buys a client's upgrade. The client's game charged `price` through SFXSeqAct_AwardResource
// inside the item's SequenceReference (p.store, our own copy found by path) and then granted the item through the
// reference's "ItemPurchased" output. The host charges the same price and starts only the plot transitions on that output
// (BioSeqAct_PMExecuteTransition), with their own outputs held off for 1.5 s so nothing after them (the store's screens) runs here.
// v0.19.65 (000687: "the host's world has no such store item" for a reference the host had): the client names the reference
// by FullPath(ref, 4) ("PersistentLevel.Main_Sequence....SequenceReference_7"), while FindObjectByPath compares whole paths
// (with "BioD_OmgHub_450Market.TheWorld." in front). Match the same 4-deep tail here; `count` = how many matched.
UObject* FindRefByTail(const std::string& path, int& count) {
    EngineBridge& eb = EngineBridge::Get();
    count = 0;
    UClass* cls = eb.FindClass("SequenceReference");
    TArray<UObject*>* objs = eb.GObjects();
    const size_t dot = path.rfind('.');
    const std::string leaf = dot == std::string::npos ? path : path.substr(dot + 1);
    UObject* found = nullptr;
    for (int i = 0; cls && objs && objs->Data && i < objs->Count; ++i) {
        UObject* o = objs->Data[i];
        if (!o || !eb.IsA(o, cls) || eb.IsPendingKill(o)) continue;
        if (_stricmp(eb.NameWithNumber(o).c_str(), leaf.c_str()) != 0) continue;
        if (_stricmp(eb.FullPath(o, 4).c_str(), path.c_str()) != 0) continue;
        if (!found) found = o;
        ++count;
    }
    return found;
}

// The variables a sequence op's variable link named `desc` holds (none if the link isn't there).
std::vector<UObject*> LinkedVars(UObject* op, const char* desc) {
    std::vector<UObject*> out;
    auto& links = Field<TArray<uint8_t>>(op, SeqOp_VariableLinks);
    for (int i = 0; links.Data && i < std::min(links.Count, 32); ++i) {
        uint8_t* vl = links.Data + static_cast<size_t>(i) * SeqVarLink_Stride;
        if (desc && EngineBridge::FStringToUtf8(Field<FStringRaw>(vl, SeqVarLink_LinkDesc)) != desc) continue;
        auto& vars = Field<TArray<UObject*>>(vl, SeqVarLink_LinkedVariables);
        for (int k = 0; vars.Data && k < std::min(vars.Count, 16); ++k) if (vars.Data[k]) out.push_back(vars.Data[k]);
    }
    return out;
}

// v0.19.66 (000692: the client bought the Pads the host already owned, and the host bought them again): the plot bool that
// says the party owns a kiosk upgrade. The store lists each item with its own "AddLine" SequenceReference, whose ItemPlotBool
// hides it once owned; that reference shares its price variable (NewDiscountPrice) with the item's buy reference's ItemPrice
// (dump: SequenceReference_8's ItemPrice SeqVar_Int_5 = SequenceReference_11's NewDiscountPrice, ItemPlotBool 4437
// Shoulders_Str_Boost_Pads). Returns the bool's index, or -1 if no list entry names it. `line` names what was found.
int OwnedBoolOf(UObject* buyRef, std::string& line) {
    EngineBridge& eb = EngineBridge::Get();
    std::vector<UObject*> price = LinkedVars(buyRef, "ItemPrice");
    if (price.empty()) { line = "its ItemPrice has no variable"; return -1; }
    UObject* outer = Field<UObject*>(buyRef, Object_Outer);
    UClass* cls = eb.FindClass("SequenceReference");
    TArray<UObject*>* objs = eb.GObjects();
    for (int i = 0; cls && objs && objs->Data && i < objs->Count; ++i) {
        UObject* o = objs->Data[i];
        if (!o || o == buyRef || Field<UObject*>(o, Object_Outer) != outer || !eb.IsA(o, cls)) continue;
        std::vector<UObject*> plot = LinkedVars(o, "ItemPlotBool");
        if (plot.empty() || !eb.IsA(plot[0], "BioSeqVar_StoryManagerBool")) continue;
        bool shares = false;
        for (UObject* v : LinkedVars(o, nullptr)) if (v == price[0]) { shares = true; break; }
        if (!shares) continue;
        const int idx = Field<int32_t>(plot[0], StoryManagerBool_Index);
        line = "listed by " + eb.NameWithNumber(o) + ", owned bool " + std::to_string(idx);
        return idx;
    }
    line = "no list entry shares its price " + eb.NameWithNumber(price[0]);
    return -1;
}

void HostBuyUpgrade(uint8_t slot, const PurchaseRequestPacket& p) {
    EngineBridge& eb = EngineBridge::Get();
    const std::string path = SafeString(p.store);
    const long price = strtol(SafeString(p.itemName).c_str(), nullptr, 10);
    PurchaseResultPacket out{};
    out.itemType = kItemTypeCredits;
    snprintf(out.item, sizeof(out.item), "%s", kUpgradeItem);
    int* credits = CreditsOf(eb.PlayerPawn());
    int matches = 0;
    UObject* ref = path.empty() ? nullptr : FindRefByTail(path, matches);
    if (matches > 1)
        Note("Player " + std::to_string(slot + 1) + "'s upgrade: " + std::to_string(matches) + " store items here are named " + path + ": the first one is used");
    const char* why = nullptr;
    if (price <= 0 || price > 10000000) why = "no price";
    else if (!credits) why = "the host's Shepard has no credits here";
    else if (*credits < price) why = "the party can't afford it";
    else if (!ref) why = "the host's world has no such store item";
    if (!why) {
        std::string ownedLine;
        const int owned = OwnedBoolOf(ref, ownedLine);
        const int has = owned >= 0 ? eb.GetPlotBool(owned) : -1;
        Note("Player " + std::to_string(slot + 1) + "'s upgrade " + eb.NameWithNumber(ref) + ": " + ownedLine +
             (owned >= 0 ? (has == 1 ? " (set: owned)" : has == 0 ? " (clear)" : " (unreadable)") : std::string()));
        if (has == 1) why = "the party owns that upgrade already";
    }
    std::vector<std::pair<UObject*, int32_t>> grants;
    if (!why) {
        auto& outs = Field<TArray<uint8_t>>(ref, SeqOp_OutputLinks);
        for (int i = 0; outs.Data && i < std::min(outs.Count, 16); ++i) {
            uint8_t* ol = outs.Data + static_cast<size_t>(i) * SeqOutputLink_Stride;
            if (EngineBridge::FStringToUtf8(Field<FStringRaw>(ol, SeqOutputLink_LinkDesc)) != "ItemPurchased") continue;
            auto& targets = Field<TArray<uint8_t>>(ol, SeqOutputLink_Links);
            for (int k = 0; targets.Data && k < std::min(targets.Count, 16); ++k) {
                uint8_t* link = targets.Data + static_cast<size_t>(k) * SeqOutputInputLink_Stride;
                UObject* op = Field<UObject*>(link, SeqOutputInputLink_LinkedOp);
                if (!op || !eb.IsLiveObject(op) || !eb.IsA(op, "BioSeqAct_PMExecuteTransition")) {
                    Note("Player " + std::to_string(slot + 1) + "'s upgrade: " + path + "'s ItemPurchased also leads to " +
                         (op ? eb.NameWithNumber(op) : std::string("None")) + ": not run here");
                    continue;
                }
                grants.push_back({ op, Field<int32_t>(link, SeqOutputInputLink_InputLinkIdx) });
            }
        }
        if (grants.empty()) why = "the store item grants nothing the host can run";
    }
    const int before = credits ? *credits : -1;
    if (!why) {
        *credits = before - static_cast<int>(price);
        std::string ran;
        for (auto& g : grants) {
            auto& gouts = Field<TArray<uint8_t>>(g.first, SeqOp_OutputLinks);
            uint32_t wasOff = 0;
            for (int i = 0; gouts.Data && i < std::min(gouts.Count, 32); ++i) {
                uint32_t& fl = Field<uint32_t>(gouts.Data + static_cast<size_t>(i) * SeqOutputLink_Stride, SeqOutputLink_Flags);
                if (fl & SeqOutputLink_bDisabled) wasOff |= 1u << i;
                fl |= SeqOutputLink_bDisabled;
            }
            s_held.push_back({ g.first, EngineBridge::NowMs() + 1500.0, wasOff });
            Parms::ForceActivateInput f{ g.second };
            const bool ok = eb.Call(g.first, "ForceActivateInput", "SequenceOp", &f);
            ran += (ran.empty() ? "" : ", ") + eb.NameWithNumber(g.first) + " (transition " +
                   std::to_string(Field<int32_t>(g.first, PMExecuteTransition_Index)) + (ok ? ")" : ", the start FAILED)");
        }
        out.ok = 1;
        out.price = static_cast<int32_t>(price);
        out.creditsAfter = *credits;
        Note("Player " + std::to_string(slot + 1) + " bought the upgrade " + path + " for " + std::to_string(price) + " credits in its game: bought here too, " +
             std::to_string(before) + " -> " + std::to_string(*credits) + " credits; started " + ran);
    } else {
        out.creditsAfter = before;
        Note("Player " + std::to_string(slot + 1) + "'s buy of the upgrade " + (path.empty() ? std::string("(no path)") : path) + " for " +
             std::to_string(price) + " credits NOT made: " + why);
    }
    if (why) snprintf(out.reason, sizeof(out.reason), "%s", why);
    NetManager::Get().SendToSlot(slot, CH_WORLD, out, true);
    if (out.creditsAfter >= 0) SendCredits(out.creditsAfter);
}

// v0.19.64 host: give the started transitions their outputs back once they have run.
void HeldTick() {
    EngineBridge& eb = EngineBridge::Get();
    const double now = EngineBridge::NowMs();
    for (size_t i = 0; i < s_held.size();) {
        if (now < s_held[i].untilMs) { ++i; continue; }
        UObject* op = s_held[i].op;
        if (eb.IsLiveObject(op) && eb.IsA(op, "BioSeqAct_PMExecuteTransition")) {
            auto& gouts = Field<TArray<uint8_t>>(op, SeqOp_OutputLinks);
            for (int k = 0; gouts.Data && k < std::min(gouts.Count, 32); ++k) {
                uint32_t& fl = Field<uint32_t>(gouts.Data + static_cast<size_t>(k) * SeqOutputLink_Stride, SeqOutputLink_Flags);
                fl &= ~SeqOutputLink_bHasImpulse;   // an impulse held back while off never fires late
                if (!(s_held[i].wasOff & (1u << k))) fl &= ~SeqOutputLink_bDisabled;
            }
        }
        s_held.erase(s_held.begin() + i);
    }
}

void ClientResult(const PurchaseResultPacket& p) {
    if (p.itemType != kItemTypeCredits) return;
    if (p.creditsAfter < 0) return;
    const bool answer = p.ok != kResultCreditsOnly;
    if (answer) {
        s_pendingUntilMs = 0;
        s_lastSet = -1;   // v0.19.65 (000687): our seen buy's drop is answered; don't count it again as an unseen spend
        const std::string what = SafeString(p.item) == kUpgradeItem ? std::string("the upgrade") : "treasure " + SafeString(p.item);
        Note(std::string("the host ") + (p.ok ? "bought" : "did NOT buy") + " " + what + " too" +
             (p.ok ? " (" + std::to_string(p.price) + " credits)" : ": " + SafeString(p.reason) + " (our own game keeps its item until the host's next save loads)") +
             "; the party has " + std::to_string(p.creditsAfter) + " credits");
    } else if (s_hostCredits != p.creditsAfter) {
        Note("the host's credits: " + std::to_string(p.creditsAfter));
    }
    s_hostCredits = p.creditsAfter;
    s_lastApplyMs = 0;   // apply at the next tick
}

void Register() {
    if (s_registered) return;
    s_registered = true;
    NetManager& net = NetManager::Get();
    net.RegisterHandler(PacketType::PurchaseRequest, [](uint8_t slot, const uint8_t* d, size_t) {
        PurchaseRequestPacket p; memcpy(&p, d, sizeof(p));
        if (!NetManager::Get().IsHost()) return;
        if (p.itemType == MedigelLE2::kItemTypeMedigel) { if (slot > 0 && slot < kMaxPlayers) MedigelLE2::HostRequest(slot); return; }   // v0.21.83
        if (p.itemType != kItemTypeCredits) return;
        if (SafeString(p.item) == kUpgradeItem) HostBuyUpgrade(slot, p); else HostBuy(slot, p);
    });
    net.RegisterHandler(PacketType::PurchaseResult, [](uint8_t, const uint8_t* d, size_t) {
        PurchaseResultPacket p; memcpy(&p, d, sizeof(p));
        if (!NetManager::Get().IsClient()) return;
        if (p.itemType == MedigelLE2::kItemTypeMedigel) { MedigelLE2::ClientResult(p); return; }   // v0.21.83
        ClientResult(p);
    });
}
} // namespace

// v0.19.62 (000672: BioSeqAct_AwardTreasure.Activated never reaches ProcessEvent, so v0.19.58's hook never saw a buy):
// each tick looks at every live buy op's ActivateCount (the engine's own count of its runs; ops cached by a GObjects walk
// every 5 s). A run since the last tick is a buy when our credits dropped across that tick; the op's nState and bDiscount
// are the values Kismet copied in for that run.
void OnBuyRan(UObject* op, int before, int after) {
    EngineBridge& eb = EngineBridge::Get();
    NetManager& net = NetManager::Get();
    const int id = Field<int32_t>(op, AwardTreasure_State);
    const bool discount = (Field<uint32_t>(op, AwardTreasure_Flags) & 0x1u) != 0;
    Note(eb.FullPath(op, 4) + " ran (treasure " + std::to_string(id) + (discount ? ", discount" : "") + "): our " +
         (eb.PlayerPawn() ? eb.NameWithNumber(eb.PlayerPawn()) : std::string("pawn none")) + "'s credits " + std::to_string(before) +
         " -> " + std::to_string(after));
    if (before < 0 || after < 0 || after >= before) return;   // no credits spent: not a store buy (a pickup, a refusal)
    const int spent = before - after;
    if (net.IsClient()) {
        PurchaseRequestPacket out{};
        out.itemType = kItemTypeCredits;
        snprintf(out.item, sizeof(out.item), "%d", id);
        snprintf(out.itemName, sizeof(out.itemName), "%s", discount ? "1" : "0");
        snprintf(out.store, sizeof(out.store), "%s", eb.NameWithNumber(op).c_str());
        net.SendToHost(CH_WORLD, out, true);
        s_pendingUntilMs = EngineBridge::NowMs() + kPendingMs;
        s_pendingCredits = after;
        Note("we bought treasure " + std::to_string(id) + " for " + std::to_string(spent) + " credits (" + eb.NameWithNumber(op) +
             "): asking the host to buy it for the party");
    } else if (net.IsHost()) {
        Note("the host bought treasure " + std::to_string(id) + " for " + std::to_string(spent) + " credits; sending " + std::to_string(after));
        SendCredits(after);
    }
}

// v0.19.64 (000682: the Gauntlets and the Strength Boost Pads were bought with no buy op seen): a kiosk's upgrade (7 of the
// 8 Marsh items) charges through SFXSeqAct_AwardResource (CREDITS, a negative amount) inside the item's SequenceReference,
// and the reference's ItemPurchased output grants it. A run of such an op with a credit drop is the buy: the client sends the
// reference's path and the price, and the host buys it its own way (HostBuyUpgrade).
void OnUpgradeRan(UObject* op, int before, int after) {
    EngineBridge& eb = EngineBridge::Get();
    NetManager& net = NetManager::Get();
    if (Field<uint8_t>(op, AwardResource_TreasureType) != kTreasureTypeCredits) return;   // eezo, probes, ...: not a buy
    if (before < 0 || after < 0 || after >= before) return;                                // credits given, not spent
    UObject* seq = Field<UObject*>(op, Object_Outer);
    UObject* ref = seq ? Field<UObject*>(seq, Object_Outer) : nullptr;
    const bool inRef = ref && eb.IsLiveObject(ref) && eb.IsA(ref, "SequenceReference");
    const std::string path = inRef ? eb.FullPath(ref, 4) : std::string();
    const int spent = before - after;
    Note(eb.FullPath(op, 4) + " ran (credits " + std::to_string(-spent) + "): our " +
         (eb.PlayerPawn() ? eb.NameWithNumber(eb.PlayerPawn()) : std::string("pawn none")) + "'s credits " + std::to_string(before) +
         " -> " + std::to_string(after) + (inRef ? "" : " (not inside a store item's SequenceReference)"));
    if (net.IsClient()) {
        if (!inRef || path.size() >= sizeof(PurchaseRequestPacket{}.store)) {
            Note("our game spent " + std::to_string(spent) + " credits through " + eb.NameWithNumber(op) + ", but it isn't a store item we can name: not sent (the host's number wins)");
            return;
        }
        PurchaseRequestPacket out{};
        out.itemType = kItemTypeCredits;
        snprintf(out.item, sizeof(out.item), "%s", kUpgradeItem);
        snprintf(out.itemName, sizeof(out.itemName), "%d", spent);
        snprintf(out.store, sizeof(out.store), "%s", path.c_str());
        net.SendToHost(CH_WORLD, out, true);
        s_pendingUntilMs = EngineBridge::NowMs() + kPendingMs;
        s_pendingCredits = after;
        std::string ownedLine;
        const int owned = OwnedBoolOf(ref, ownedLine);
        const int has = owned >= 0 ? eb.GetPlotBool(owned) : -1;
        Note("we bought the upgrade " + path + " for " + std::to_string(spent) + " credits: asking the host to buy it for the party (" +
             ownedLine + (has == 1 ? ": already set here, from the host's plot?" : has == 0 ? ": clear here" : "") + ")");
    } else if (net.IsHost()) {
        Note("the host bought the upgrade " + (inRef ? path : eb.NameWithNumber(op)) + " for " + std::to_string(spent) + " credits; sending " + std::to_string(after));
        SendCredits(after);
    }
}

void WatchOps(int creditsNow) {
    EngineBridge& eb = EngineBridge::Get();
    const double now = EngineBridge::NowMs();
    if ((s_buyClass || s_resClass) && now >= s_nextScanMs) {
        s_nextScanMs = now + kScanMs;
        TArray<UObject*>* objs = eb.GObjects();
        for (int i = 0; objs && objs->Data && i < objs->Count; ++i) {
            UObject* o = objs->Data[i];
            if (!o) continue;
            void* c = Field<void*>(o, Object_Class);
            if (c != s_buyClass && c != s_resClass) continue;
            bool known = false;
            for (const Watched& w : s_ops) if (w.op == o) { known = true; break; }
            if (!known && s_ops.size() < 512) s_ops.push_back({ o, Field<int32_t>(o, SeqOp_ActivateCount), c == s_resClass });   // baseline: only new runs count
        }
    }
    for (size_t i = 0; i < s_ops.size();) {
        Watched& w = s_ops[i];
        if (!eb.IsLiveObject(w.op) || Field<void*>(w.op, Object_Class) != (w.resource ? s_resClass : s_buyClass)) { s_ops.erase(s_ops.begin() + i); continue; }
        const int32_t c = Field<int32_t>(w.op, SeqOp_ActivateCount);
        if (c != w.count) {
            w.count = c;
            if (w.resource) OnUpgradeRan(w.op, s_prevCredits, creditsNow); else OnBuyRan(w.op, s_prevCredits, creditsNow);
        }
        ++i;
    }
}

// v0.19.63: probe `store yes|no`'s wait (see Probe). Every 100 ms while armed: each message box and each running
// BioSeqAct_ShowMessage is logged once; a box whose input delegate is a running, unanswered ShowMessage is hidden and the op
// gets MessageInputPressed as the box's button does. A running Yes/No op that no box names is answered on the op alone.
std::string s_answerVerb;
double s_answerUntilMs = 0, s_answerNextMs = 0;
std::vector<UObject*> s_answerSeen;

void AnswerTick() {
    if (s_answerVerb.empty()) return;
    const double now = EngineBridge::NowMs();
    if (now < s_answerNextMs) return;
    s_answerNextMs = now + 100.0;
    EngineBridge& eb = EngineBridge::Get();
    TArray<UObject*>* objs = eb.GObjects();
    UClass* boxCls = eb.FindClass("BioSFHandler_MessageBox");
    UClass* msgCls = eb.FindClass("BioSeqAct_ShowMessage");
    auto firstSight = [](UObject* o) {
        for (UObject* s : s_answerSeen) if (s == o) return false;
        if (s_answerSeen.size() < 64) s_answerSeen.push_back(o);
        return true;
    };
    auto unanswered = [](UObject* op) {
        return (Field<uint32_t>(op, SeqOp_Flags) & 0x1u) && !(Field<uint32_t>(op, ShowMessage_Flags) & 0x2u) &&
               (Field<int32_t>(op, ShowMessage_AButton) != 0 || Field<int32_t>(op, ShowMessage_BButton) != 0);
    };
    int boxes = 0, running = 0;
    UObject* box = nullptr; UObject* op = nullptr; UObject* loneOp = nullptr;
    UObject* orphan = nullptr;   // v0.21.172 (me2-qa 003423): a box whose op is gone or no longer running
    std::vector<UObject*> named;   // ops some box answers to
    for (int i = 0; objs && objs->Data && i < objs->Count; ++i) {
        UObject* o = objs->Data[i];
        if (!o) continue;
        void* c = Field<void*>(o, Object_Class);
        if (boxCls && eb.IsA(o, boxCls) && strncmp(eb.Name(o), "Default__", 9) != 0) {   // v0.21.173: never the class default (003431); v0.21.177: subclasses too (BioSFHandler_PCMessageBox, 003445)
            ++boxes;
            UObject* in = nullptr; UObject* up = nullptr; FNameRaw fn{};
            memcpy(&in, reinterpret_cast<const uint8_t*>(o) + MessageBox_InputDelegateObject, sizeof(in));
            memcpy(&fn, reinterpret_cast<const uint8_t*>(o) + MessageBox_InputDelegateName, sizeof(fn));
            memcpy(&up, reinterpret_cast<const uint8_t*>(o) + MessageBox_UpdateDelegateObject, sizeof(up));
            const bool inLive = in && eb.IsLiveObject(in);
            if (firstSight(o))
                Log("StoreCredits: probe: message box " + eb.NameWithNumber(o) + ": input " +
                    (in ? (inLive ? eb.FullPath(in, 5) : std::string("a dead object")) + "." + eb.FNameToString(fn) : std::string("none")) +
                    ", update " + (up ? (eb.IsLiveObject(up) ? eb.NameWithNumber(up) : std::string("a dead object")) : std::string("none")));
            if (inLive && msgCls && Field<void*>(in, Object_Class) == msgCls) {
                named.push_back(in);
                if (!box && unanswered(in)) { box = o; op = in; }
                else if (!orphan && !(Field<uint32_t>(in, SeqOp_Flags) & 0x1u)) orphan = o;
            } else if (!orphan && !inLive) orphan = o;
        } else if (msgCls && c == msgCls && (Field<uint32_t>(o, SeqOp_Flags) & 0x1u)) {
            ++running;
            if (firstSight(o))
                Log("StoreCredits: probe: running " + eb.FullPath(o, 5) + ": A " + std::to_string(Field<int32_t>(o, ShowMessage_AButton)) +
                    ", B " + std::to_string(Field<int32_t>(o, ShowMessage_BButton)) + ", time " +
                    std::to_string(Field<float>(o, ShowMessage_DisplayTime)) + ", flags 0x" + [&] { char b[12]; std::snprintf(b, sizeof b, "%x", Field<uint32_t>(o, ShowMessage_Flags)); return std::string(b); }());
            if (!loneOp && unanswered(o)) loneOp = o;
        }
    }
    const bool yes = s_answerVerb == "yes";
    if (!op && loneOp) {
        bool isNamed = false;
        for (UObject* n : named) if (n == loneOp) isNamed = true;
        if (!isNamed) op = loneOp;
    }
    if (op) {
        bool hid = true;
        if (box) { Parms::HideMessageBox h{ 1u, 0u }; hid = eb.Call(box, "HideMessageBox", "BioSFHandler_MessageBox", &h); }
        Parms::MessageInputPressed m{ yes ? 1u : 0u, 0 };
        const bool ok = eb.Call(op, "MessageInputPressed", "BioSeqAct_ShowMessage", &m);
        Log("StoreCredits: probe: " + s_answerVerb + " on " + eb.FullPath(op, 5) + " (" + (box ? "box " + eb.NameWithNumber(box) : std::string("no box names it: the op alone")) +
            "): " + (ok ? "pressed" : "the call FAILED") + (hid ? "" : ", the box's hide FAILED") + "; " + std::to_string(boxes) + " box(es), " +
            std::to_string(running) + " running message op(s)");
        s_answerVerb.clear();
        return;
    }
    if (orphan) {   // v0.21.172: nothing waits on it: hidden, so the screens under it can be reached
        Parms::HideMessageBox h{ 1u, 0u };
        const bool hid = eb.Call(orphan, "HideMessageBox", "BioSFHandler_MessageBox", &h);
        Log("StoreCredits: probe: " + s_answerVerb + ": box " + eb.NameWithNumber(orphan) + " has no running op behind it: " + (hid ? "hidden" : "the hide FAILED"));
        s_answerVerb.clear();
        return;
    }
    if (now >= s_answerUntilMs && !boxes && !running) {
        // v0.21.173 (me2-qa 003431, EndGm2's 'MIN' box): drawn with no handler object and no running op: the GUI manager's own
        // BioSFManager.HideAllMessages (ME2 dump Engine.txt #8335, native) takes it down
        UObject* pc = eb.PC();
        Parms::ObjectReturn r{};
        UObject* gui = (pc && eb.IsLiveObject(pc) && eb.Call(pc, "GetScaleFormManager", "PlayerController", &r)) ? static_cast<UObject*>(r.ReturnValue) : nullptr;
        const bool ok = gui && eb.IsLiveObject(gui) && eb.Call(gui, "HideAllMessages", "BioSFManager", nullptr);
        Log("StoreCredits: probe: " + s_answerVerb + ": no box object and no running message op: the GUI manager's HideAllMessages " +
            (ok ? "called" : gui ? "FAILED" : "not called (no GUI manager)"));
        s_answerVerb.clear();
        return;
    }
    if (now >= s_answerUntilMs) {
        Log("StoreCredits: probe: " + s_answerVerb + ": no Yes/No box came (" + std::to_string(boxes) + " box(es), " + std::to_string(running) +
            " running message op(s) at the end): nothing answered");
        s_answerVerb.clear();
    }
}

// v0.19.59 (QA asked for a buy without the store's key): probe `store` lists the open choice screens and our credits;
// `store buy <index>` presses the screen's A on item <index> (0 = the first), `store back` its B, through the op's own
// ChoiceGUIInputPressed (what the screen's input callback calls), so the store's Kismet buys as for a real press.
void Probe(const std::string& arg) {
    EngineBridge& eb = EngineBridge::Get();
    std::string verb = arg, rest;
    const size_t sp = arg.find(' ');
    if (sp != std::string::npos) { verb = arg.substr(0, sp); rest = arg.substr(sp + 1); }
    UClass* cls = eb.FindClass("BioSeqAct_ShowChoiceGUI");
    TArray<UObject*>* objs = eb.GObjects();
    UObject* open = nullptr;
    int n = 0;
    for (int i = 0; cls && objs && objs->Data && i < objs->Count; ++i) {
        UObject* o = objs->Data[i];
        // v0.21.192 (me2-qa asked how to leave Mission Complete): subclasses too (BioSeqAct_ShowMissionCompletion; its A on item 0
        // and its B both go to the exit's black screen, PtyMtL_510CDResolution Sequence_167)
        if (!o || !eb.IsA(o, cls)) continue;
        UObject* h = Field<UObject*>(o, ShowChoiceGUI_Handler);
        if (!h) continue;
        ++n;
        if (!open) open = o;
        Log("StoreCredits: probe: open choice screen " + eb.FullPath(o, 6) + " (handler " + eb.NameWithNumber(h) + ", selection " +
            std::to_string(Field<int32_t>(o, ShowChoiceGUI_SelectionIndex)) + ")");
    }
    int* c = CreditsOf(eb.PlayerPawn());
    Log("StoreCredits: probe: " + std::to_string(n) + " open choice screen(s); our " + (eb.PlayerPawn() ? eb.NameWithNumber(eb.PlayerPawn()) : std::string("pawn none")) +
        " has " + (c ? std::to_string(*c) : std::string("no")) + " credits; the host's last number " + std::to_string(s_hostCredits));
    // v0.19.61 (000670): `store yes|no` answers the store's "Purchase X? Yes/No" box (a BioSeqAct_ShowMessage behind a
    // BioSFHandler_MessageBox) as its button does: the box is hidden and the op's MessageInputPressed runs.
    // v0.19.63 (000675: nothing found 1.5 s after the buy press): `store yes|no [s]` waits up to s seconds (default 10) for
    // the box, checking every tick (StoreCredits::Tick), and logs every message box and running ShowMessage op it sees.
    if (verb == "yes" || verb == "no") {
        const int secs = rest.empty() ? 10 : std::atoi(rest.c_str());
        s_answerVerb = verb;
        s_answerUntilMs = EngineBridge::NowMs() + 1000.0 * (secs > 0 && secs <= 120 ? secs : 10);
        s_answerSeen.clear();
        Log("StoreCredits: probe: " + verb + ": answering the next Yes/No box within " + std::to_string(secs > 0 && secs <= 120 ? secs : 10) + " s");
        AnswerTick();
        return;
    }
    if (verb != "buy" && verb != "back") return;
    if (!open) { Log("StoreCredits: probe: no open choice screen to press"); return; }
    Parms::ChoiceGUIInputPressed p{ verb == "buy" ? 1u : 0u, verb == "buy" ? std::atoi(rest.c_str()) : -1 };
    const bool ok = eb.Call(open, "ChoiceGUIInputPressed", "BioSeqAct_ShowChoiceGUI", &p);
    Log("StoreCredits: probe: " + verb + (verb == "buy" ? " item " + std::to_string(p.nContext) : std::string()) + " on " + eb.NameWithNumber(open) +
        ": " + (ok ? "pressed" : "the call FAILED"));
}

static double s_gainSinceMs = 0;          // v0.21.61: when our credits first rose above the party's number
constexpr double kGainWaitMs = 3000.0;
static void TickApply();
void Tick() {
    EngineBridge& eb = EngineBridge::Get();
    NetManager& net = NetManager::Get();
    if (!s_registered) Register();
    if (eb.WorldEpoch() != s_epoch) {
        s_epoch = eb.WorldEpoch(); s_logs = 0; s_buyClass = nullptr; s_resClass = nullptr; s_held.clear(); s_lastSet = -1; s_lastSetPawn = nullptr;
        s_ops.clear(); s_nextScanMs = 0; s_prevCredits = -1; s_prevPawn = nullptr;
    }
    if (!s_buyClass) s_buyClass = eb.FindClass("BioSeqAct_AwardTreasure");
    if (!s_resClass) s_resClass = eb.FindClass("SFXSeqAct_AwardResource");
    HeldTick();     // v0.19.64: transitions started for a client's upgrade get their outputs back
    AnswerTick();   // v0.19.63: probe `store yes|no`'s wait (with or without a session)
    if (!net.IsActive()) { s_sent = -1; s_hostCredits = -1; s_pendingUntilMs = 0; s_lastSet = -1; s_ops.clear(); s_prevCredits = -1; return; }
    {   // v0.19.62: the buy ops' runs since the last tick, against our credits then and now
        APawn* pawn = eb.PlayerPawn();
        int* c = CreditsOf(pawn);
        const int cur = c ? *c : -1;
        if (pawn != s_prevPawn) { s_prevPawn = pawn; s_prevCredits = -1; }
        WatchOps(cur);
        s_prevCredits = cur;
    }
    TickApply();
    {   // our own apply below changed the number: that's the next tick's "before"
        int* c = CreditsOf(eb.PlayerPawn());
        s_prevCredits = c ? *c : -1;
    }
}

static void TickApply() {
    EngineBridge& eb = EngineBridge::Get();
    NetManager& net = NetManager::Get();
    const double now = EngineBridge::NowMs();
    if (net.IsHost()) {
        if (now - s_lastCheckMs < kHostCheckMs) return;
        s_lastCheckMs = now;
        int* c = CreditsOf(eb.PlayerPawn());
        if (!c) return;
        if (*c != s_sent || now - s_lastSendMs >= kHostResendMs) {
            if (*c != s_sent) Note("the host's credits are " + std::to_string(*c) + (s_sent >= 0 ? " (were " + std::to_string(s_sent) + ")" : "") + ": sent");
            SendCredits(*c);
        }
        return;
    }
    if (!net.IsClient() || s_hostCredits < 0) return;
    if (now - s_lastApplyMs < kClientApplyMs) return;
    s_lastApplyMs = now;
    int want = s_hostCredits;
    if (s_pendingUntilMs > now) want = s_pendingCredits;   // our buy is on its way: keep what our store left
    // v0.21.60 (me2-qa 002121: after a salvage 'DIVERGE res.credits host=150520 client=135520' held to the end): the party's number
    // went only to the pawn we play (Jacob, whose inventory our store screens read); our copy of the host's Shepard, whose inventory
    // holds the party's minerals and which StateNet's res.* reads, kept the save's credits. It gets the party's number too.
    {
        APawn* shep = PortSquad::Get().LocalShepard();
        if (shep && shep != eb.PlayerPawn() && eb.IsLiveObject(shep) && !eb.IsPendingKill(shep)) {
            int* sc = CreditsOf(shep);
            static int s_shepLogs = 0;
            if (sc && *sc != s_hostCredits) {
                if (++s_shepLogs <= 10) Note("our copy of the host's " + eb.NameWithNumber(shep) + " had " + std::to_string(*sc) + " credits: set to the party's " + std::to_string(s_hostCredits));
                *sc = s_hostCredits;
            }
        }
    }
    int* c = CreditsOf(eb.PlayerPawn());
    if (!c) return;
    void* pawn = eb.PlayerPawn();
    if (*c == want) { s_lastSet = want; s_lastSetPawn = pawn; s_gainSinceMs = 0; return; }
    // v0.21.61 (me2-qa 002133: our own salvage credited our pawn 0.45 s before the host's word, and we pushed it back down, then
    // up again: a half-second flicker): a rise above the party's number waits up to kGainWaitMs for the host's word (it brings
    // the same rise; any other rise is still put back afterwards)
    if (*c > want && s_pendingUntilMs <= now) {
        if (s_gainSinceMs == 0) s_gainSinceMs = now;
        if (now - s_gainSinceMs < kGainWaitMs) return;
    }
    s_gainSinceMs = 0;
    static int s_applies = 0;
    // v0.19.60: a drop below what we set, with no buy op seen, is our own game spending credits some other way.
    const bool unseenSpend = s_lastSet >= 0 && pawn == s_lastSetPawn && *c < s_lastSet && s_pendingUntilMs <= now;
    if (++s_applies <= 20 || unseenSpend)
        Note("our " + eb.NameWithNumber(eb.PlayerPawn()) + " had " + std::to_string(*c) + " credits: set to the party's " + std::to_string(want) +
             (unseenSpend ? " (our game spent " + std::to_string(s_lastSet - *c) + " credits with NO buy op seen)" : std::string()));
    *c = want;
    s_lastSet = want;
    s_lastSetPawn = pawn;
}

} // namespace StoreCredits
} // namespace ME3Coop
