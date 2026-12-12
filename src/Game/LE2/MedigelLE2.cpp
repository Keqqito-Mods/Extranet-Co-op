// ME2 v0.21.83 (user decision 11 Dec ~09:15: "yes the numbers should match"): one medi-gel number, the host's, on every screen.
//
// The game (E:\ME LE 2 Dump): the count is SFXInventoryManager.Medigel of a pawn's InvManager. The power wheel's First Aid icon and the
// power itself read the squad's m_playerPawn (SFXPowerScript_FirstAid.CountMediGel), the other displays the local player's pawn. So a
// client has two counts: its copy of the host's Shepard and the squadmate it plays. Neither followed the host between two loads.
//
// Now: every client writes the host's count (the vitals packet's hostMedigel, 4 a second, PortRevive::HostMedigelSeen) into both. The
// field is written, not AdjustResource called: that caps at this game's own maximum and raises the treasure hint. A rise of our own (a
// pickup's copy) waits up to 2 s for the host's word, as StoreCredits' does, so the number doesn't jump back and forth.
//
// First Aid is Shepard's power only. A player with a squadmate can't order it (PowerWheelRoute cancels orders for the hidden Shepard). A
// player with no squadmate plays Shepard's copy and may use it: that spent only our own count and healed only our own copies. Such a use
// is seen by the drop of our count and asked of the host (PurchaseRequest, itemType kItemTypeMedigel; no new packet), whose game uses
// First Aid with its own checks, takes the medi-gel and revives or heals the squad for real. One order at a time.

#include "MedigelLE2.hpp"

#include <cstdlib>
#include <string>

#include "Core/Log.hpp"
#include "Network/NetManager.hpp"
#include "Util/Validation.hpp"
#include "EngineBridge.hpp"
#include "GameState.hpp"
#include "PortGame.hpp"
#include "PortRevive.hpp"
#include "PortSquad.hpp"
#include "SdkLayout.hpp"

namespace ME3Coop {
namespace MedigelLE2 {

using namespace Sdk;

namespace {

constexpr double kApplyMs = 200.0;
constexpr double kRiseWaitMs = 2000.0;      // client: a rise of our own waits this long for the host's word
constexpr double kCheckMs = 1000.0;         // client: the game's own read of a number we wrote, this long after
constexpr double kUseStartMs = 4000.0;      // host: an ordered First Aid that took no medi-gel by then didn't start
constexpr double kAskTimeoutMs = 6000.0;    // client: no answer by then
constexpr int kMaxLogs = 40;                // per world

int s_logs = 0;
uint64_t s_epoch = 0;
double s_lastMs = 0;
void Note(const std::string& line) { if (++s_logs <= kMaxLogs) Log("MedigelLE2: " + line); }

// client: one of our two counts
struct Count { void* inv = nullptr; int seen = -1; int hostAtRise = -1; double riseMs = 0, checkMs = 0; };
Count s_shep, s_mine;
double s_askMs = 0;
// host: the one order that runs now
struct Order { bool active = false; uint8_t slot = 0; int before = 0; double sentMs = 0; };
Order s_order;

// v0.21.90 (me2-qa 002487: First Aid ordered with a dead squadmate there, and nothing happened): BioPlayerController.ApplyTacticalOrders
// (SFXGame.txt #13601) casts only when the pawn's action state isn't explore; in explore it draws the weapon, returns and keeps the order,
// and the next call casts (the `cast` probe learned it in v0.19.44). So the order is applied again every 0.4 s while our controller still
// holds it, and taken back when it never ran: a kept one would cast at the host's next power, long after the answer was no.
constexpr double kApplyAgainMs = 400.0;
constexpr double kApplyForMs = 3600.0;      // under kUseStartMs
struct Aid { bool active = false; APawn* caster = nullptr; FNameRaw power{}; double startMs = 0, nextMs = 0; int again = 0; };
Aid s_aid;

bool AskBool(UObject* o, const char* fn, const char* cls) {
    Parms::BoolReturn r{ 0 };
    return o && EngineBridge::Get().Call(o, fn, cls, &r) && (r.ReturnValue & 1u);
}
std::string OrderName(UObject* pc) {
    const FNameRaw& n = Field<FNameRaw>(pc, BioPC_CurrentOrder + PlayerOrder_Power);
    return n.Index == 0 && n.Number == 0 ? std::string("none") : EngineBridge::Get().FNameToString(n);
}
bool OrderHeld(UObject* pc, const FNameRaw& power) {
    const FNameRaw& n = Field<FNameRaw>(pc, BioPC_CurrentOrder + PlayerOrder_Power);
    return n.Index == power.Index && n.Number == power.Number;
}
// v0.21.94 (me2-qa 002525: ActivatePower refused every power, Tech Armor with all alive too, in Omega's clinic): the game allows no power
// where its squad's combat is off (BioPlayerInput.IsCombatEnabled, native: BioPlayerSquad.m_bCombatEnabled, set by Kismet's
// BioSeqAct_EnableCombat; SFXGameModeDefault.TryUsePower returns first thing when it is false; the Space wheel doesn't open there either).
bool CombatOn() {
    EngineBridge& eb = EngineBridge::Get();
    UObject* pc = eb.PC();
    UObject* input = pc ? Field<UObject*>(pc, PlayerController_PlayerInput) : nullptr;
    return input && eb.IsLiveObject(input) && eb.IsA(input, "BioPlayerInput") && AskBool(input, "IsCombatEnabled", "BioPlayerInput");
}
// The game's own answers on the way to a cast
std::string AidChecks(APawn* me, const FNameRaw& power) {
    EngineBridge& eb = EngineBridge::Get();
    UObject* pc = eb.PC();
    if (!me || !eb.IsLiveObject(me) || !eb.IsA(me, "BioPawn") || !pc || !eb.IsA(pc, "BioPlayerController")) return "no pawn or controller of ours";
    UObject* beh = Field<UObject*>(me, BioPawn_Behavior);
    const int act = beh && eb.IsLiveObject(beh) ? Field<uint8_t>(beh, BioPawnBehavior_ActionState) : -1;
    std::string t = std::string("combat enabled ") + (CombatOn() ? "yes" : "NO (no powers here)") + ", action state " + std::to_string(act) + (act == 0 ? " (explore)" : act == 1 ? " (combat)" : "") + ", animated transition " +
        (AskBool(me, "IsInAnimatedTransition", "BioPawn") ? "yes" : "no") + ", blocking action " + (AskBool(me, "IsPerformingBlockingAction", "BioPawn") ? "yes" : "no") +
        ", order " + (OrderHeld(pc, power) ? "still held" : "not held") + " (the controller's order: " + OrderName(pc) + ")";
    UObject* pm = Field<UObject*>(me, BioPawn_PowerManager);
    UObject* pw = nullptr;
    if (pm && eb.IsLiveObject(pm)) {
        auto& powers = Field<TArray<UObject*>>(pm, PowerManager_Powers);
        for (int i = 0; powers.Data && i < powers.Count && i < 32; ++i) {
            UObject* q = powers.Data[i];
            if (q && eb.IsLiveObject(q) && Field<FNameRaw>(q, Power_PowerName).Index == power.Index && Field<FNameRaw>(q, Power_PowerName).Number == power.Number) { pw = q; break; }
        }
    }
    if (!pw) return t + ", our Shepard has NO such power";
    Parms::FloatReturn cd{ -1 };
    eb.Call(pw, "GetCooldownRemaining", "SFXPower", &cd);
    t += std::string(", power enabled ") + (AskBool(pw, "IsEnabled", "SFXPower") ? "yes" : "no") + ", suppressed " + (AskBool(pw, "IsSuppressed", "SFXPower") ? "yes" : "no") +
        ", cooldown " + std::to_string(cd.ReturnValue) + " s";
    UObject* old = Field<UObject*>(pw, Power_OldPower);
    UObject* script = old && eb.IsLiveObject(old) ? Field<UObject*>(old, BioPower_Script) : nullptr;
    Parms::CanStartPower c{ me, 0 };
    if (!script || !eb.IsLiveObject(script) || !eb.Call(script, "CanStartPower", "BioPowerScript", &c)) return t + ", CanStartPower not asked (no script)";
    return t + ", CanStartPower " + ((c.ReturnValue & 1u) ? "yes" : "no");
}
std::string AidChecksNamed(APawn* me) {
    FNameRaw power{};
    return EngineBridge::Get().FindName("FirstAid", power) ? AidChecks(me, power) : std::string("no name FirstAid");
}
bool OrderAid(APawn* shep, const FNameRaw& power, std::string& how) {
    // v0.21.91 (me2-qa 002497: the order was never held, even right after SquadOrderUsePower, and nothing cast): First Aid is a self cast
    // (Default__SFXPower_FirstAid MaximumRange 1; SFXPowerScript_FirstAid.OnImpact acts only when the impacted actor is the caster), and
    // an order without a target was dropped. The caster is named as the target, as the `cast` probe's orders that fired named theirs.
    Log("MedigelLE2: First Aid before the order: " + AidChecks(shep, power));
    if (!PortGame::OrderPower(shep, power, shep, &how)) return false;
    how += ", Shepard himself as the target";
    const double now = EngineBridge::NowMs();
    s_aid = Aid{ true, shep, power, now, now + kApplyAgainMs, 0 };
    Log("MedigelLE2: First Aid right after it: " + AidChecks(shep, power));
    return true;
}
// v0.21.92 (me2-qa 002506: our order is dropped at once while the game's own Unity is lit on the wheel): every change of the host's
// controller order is logged (power, target, Shepard's stance), so a real wheel pick shows what the game itself puts there. 60 a world.
std::string s_orderSeen;
int s_orderLogs = 0;
void WatchOrder() {
    EngineBridge& eb = EngineBridge::Get();
    UObject* pc = eb.PC();
    if (!pc || !eb.IsA(pc, "BioPlayerController") || s_orderLogs >= 60) return;
    const std::string name = OrderName(pc);
    AActor* t = Field<AActor*>(pc, BioPC_CurrentOrder + PlayerOrder_Target);
    const std::string seen = name + " -> " + (name == "none" ? std::string("-") : !t ? std::string("no target") : eb.IsLiveObject(t) ? eb.NameWithNumber(t) : std::string("?"));
    if (seen == s_orderSeen) return;
    s_orderSeen = seen;
    ++s_orderLogs;
    Log("MedigelLE2: the controller's order now: " + seen + " (game mode " + std::to_string(eb.CurrentGameMode()) + ")");
}

void AidTick(double now) {
    if (!s_aid.active || now < s_aid.nextMs) return;
    EngineBridge& eb = EngineBridge::Get();
    UObject* pc = eb.PC();
    if (!pc || !eb.IsA(pc, "BioPlayerController") || eb.PlayerPawn() != s_aid.caster) { s_aid = Aid{}; return; }
    const bool held = OrderHeld(pc, s_aid.power);
    const bool late = now - s_aid.startMs >= kApplyForMs;
    Parms::NoParms n{};
    if (held && !late) {
        ++s_aid.again;
        s_aid.nextMs = now + kApplyAgainMs;
        eb.Call(pc, "ApplyTacticalOrders", "BioPlayerController", &n);
        return;
    }
    Log("MedigelLE2: First Aid: the order " + std::string(held ? "never ran; taken back" : "was taken by the game") + " after " + std::to_string(s_aid.again) +
        " more ApplyTacticalOrders: " + AidChecks(s_aid.caster, s_aid.power));
    if (held) eb.Call(pc, "ClearPlayerOrder", "BioPlayerController", &n);
    COOP_EXPECT_MSG(!held, "V290.firstaid", "our First Aid order was never taken");
    s_aid = Aid{};
}

UObject* InventoryOf(APawn* pawn) {
    EngineBridge& eb = EngineBridge::Get();
    if (!pawn || !eb.IsLiveObject(pawn) || eb.IsPendingKill(pawn)) return nullptr;
    if (eb.IsA(pawn, "Vehicle")) {   // as StoreCredits::CreditsOf
        APawn* drv = Field<APawn*>(pawn, Vehicle_Driver);
        if (!drv || drv == pawn || !eb.IsLiveObject(drv) || eb.IsA(drv, "Vehicle")) return nullptr;
        pawn = drv;
    }
    UObject* inv = Field<UObject*>(pawn, Pawn_InvManager);
    return inv && eb.IsLiveObject(inv) && eb.IsA(inv, "SFXInventoryManager") ? inv : nullptr;
}
int GameReads(UObject* inv) {
    Parms::GetResource g{};
    g.eInvResType = 1;   // INV_RESOURCE_MEDIGEL
    return inv && EngineBridge::Get().Call(inv, "GetResource", "SFXInventoryManager", &g) ? g.ReturnValue : -1;
}

void Answer(uint8_t slot, bool ok, int left, const std::string& why) {
    PurchaseResultPacket r{};
    r.ok = ok ? 1 : 0;
    r.itemType = kItemTypeMedigel;
    r.price = left;              // what is left; creditsAfter stays -1 (no credits changed)
    CopyToField(r.reason, why);
    NetManager::Get().SendToSlot(slot, CH_WORLD, r, true);
    Note("Player " + std::to_string(slot + 1) + "'s First Aid: " + (ok ? "used" : "refused (" + why + ")") + "; " + std::to_string(left) + " medi-gel left");
}

void HostTick(double now) {
    if (!s_order.active) return;
    UObject* inv = InventoryOf(EngineBridge::Get().PlayerPawn());
    const int have = inv ? Field<int32_t>(inv, SFXInvManager_Medigel) : -1;
    const uint8_t slot = s_order.slot;
    if (inv && have < s_order.before) { s_order = Order{}; Answer(slot, true, have, ""); return; }
    if (now - s_order.sentMs < kUseStartMs) return;
    s_order = Order{};
    Answer(slot, false, have, "nobody needs it, or it is recharging");
}

void Ask(const char* how) {
    const double now = EngineBridge::NowMs();
    if (s_askMs > 0 && now - s_askMs < kAskTimeoutMs) { Note(std::string(how) + ": our last request isn't answered yet; nothing sent"); return; }
    s_askMs = now;
    PurchaseRequestPacket q{};
    q.itemType = kItemTypeMedigel;
    CopyToField(q.item, std::string("medigel"));
    NetManager::Get().SendToHost(CH_WORLD, q, true);
    Note(std::string(how) + ": asked the host to use First Aid");
}

// Keeps one of our counts at the host's. `ours`: this is the Shepard we play ourselves (no squadmate): a drop is our own First Aid.
void Follow(Count& c, UObject* inv, int host, bool ours, const char* whose, double now) {
    if (!inv) { c = Count{}; return; }
    if (c.inv != inv) { c = Count{}; c.inv = inv; }   // a new pawn's or a new inventory's own number is no use and no pickup
    int32_t& have = Field<int32_t>(inv, SFXInvManager_Medigel);
    if (ours && c.seen >= 0 && have < c.seen) Ask("our own game used one");
    if (c.checkMs > 0 && now >= c.checkMs) {
        c.checkMs = 0;
        const int reads = GameReads(inv);
        COOP_EXPECT_MSG(reads == host || have != c.seen, "V283.medigel", std::string(whose) + " shows " + std::to_string(reads) + " medi-gel, the host has " + std::to_string(host));
    }
    if (have == host) { c.seen = host; c.riseMs = 0; return; }
    if (c.seen >= 0 && have > c.seen) {
        if (c.riseMs == 0) { c.riseMs = now; c.hostAtRise = host; }
        if (host == c.hostAtRise && now - c.riseMs < kRiseWaitMs) return;
    }
    c.riseMs = 0;
    Note(std::string(whose) + " had " + std::to_string(have) + " medi-gel: set to the host's " + std::to_string(host));
    have = host;
    c.seen = host;
    c.checkMs = now + kCheckMs;
}

void ClientTick(double now) {
    EngineBridge& eb = EngineBridge::Get();
    if (s_askMs > 0 && now - s_askMs > kAskTimeoutMs) { s_askMs = 0; Note("the host never answered our First Aid request"); }
    if (!eb.WorldSettled()) { s_shep = Count{}; s_mine = Count{}; return; }   // a load sets the count itself
    const int host = PortRevive::Get().HostMedigelSeen(now);
    if (host < 0) return;                                                     // unknown (the host drives the Hammerhead), or no vitals
    APawn* me = eb.PlayerPawn();
    APawn* shep = PortSquad::Get().LocalShepard();
    const bool playShepard = me && me == shep && !PortSquad::Get().PossessedPawn();
    UObject* shepInv = InventoryOf(shep);
    UObject* myInv = InventoryOf(me);
    Follow(s_shep, shepInv, host, playShepard, playShepard ? "our Shepard" : "our copy of the host's Shepard", now);
    Follow(s_mine, myInv == shepInv ? nullptr : myInv, host, false, "our squadmate", now);
}

} // namespace

void HostRequest(uint8_t slot) {
    EngineBridge& eb = EngineBridge::Get();
    APawn* shep = eb.PlayerPawn();
    UObject* inv = InventoryOf(shep);
    const int left = inv ? Field<int32_t>(inv, SFXInvManager_Medigel) : -1;
    if (!inv || !eb.WorldSettled()) return Answer(slot, false, left, "the host isn't in the game");
    if (left < 1) return Answer(slot, false, left, "no medi-gel left");
    if (PortRevive::Get().HostDowned()) return Answer(slot, false, left, "the host is down: revive him instead");
    if (s_order.active) return Answer(slot, false, left, "one is being used already");
    FNameRaw power{};
    if (!eb.IsA(shep, "SFXPawn_Player") || eb.IsDownOrDead(shep) || !eb.InMission()) return Answer(slot, false, left, "the host can't use it now");
    std::string how;
    if (!CombatOn()) return Answer(slot, false, left, "powers are off here");
    if (!eb.FindName("FirstAid", power) || !OrderAid(shep, power, how)) return Answer(slot, false, left, "the host's game didn't take the order");
    s_order = Order{ true, slot, left, EngineBridge::NowMs() };
    Note("Player " + std::to_string(slot + 1) + " uses First Aid: ordered on our " + eb.NameWithNumber(shep) + " (" + how + "; " + std::to_string(left) + " medi-gel before it)");
}

void ClientResult(const PurchaseResultPacket& r) {
    s_askMs = 0;
    const std::string why = SafeString(r.reason);
    Note("the host " + std::string(r.ok ? "used First Aid for us" : "refused our First Aid (" + why + ")") + "; " + std::to_string(r.price) + " medi-gel left");
    GameState::Get().SetStatus(r.ok ? "Medi-gel used; " + std::to_string(r.price) + " left for the squad." : "First Aid: " + why + ".");
}

// v0.21.86 (me2-qa 002467, probe `medigel kill` only): out of combat ME2 gets a downed squadmate up by itself (SFXAI_Henchman.Dying waits only
// `while (IsInCombat() && ...)`, then Resurrecting), so First Aid found nobody down. SFXGame.ToggleCombatOverride keeps the squad in combat meanwhile.
constexpr double kHoldCombatMs = 30000.0;
double s_combatOffMs = 0;
bool HoldCombat(bool on) {
    EngineBridge& eb = EngineBridge::Get();
    UObject* game = eb.WorldInfo() ? Field<UObject*>(eb.WorldInfo(), WorldInfo_Game) : nullptr;
    if (!game || !eb.IsLiveObject(game) || !eb.IsA(game, "SFXGame")) return false;
    Parms::ToggleCombatOverride t{ on ? 1u : 0u, 0, 0 };
    return eb.Call(game, "ToggleCombatOverride", "SFXGame", &t);
}

// v0.21.88 (me2-qa 002476): what First Aid sees (SFXPowerScript_FirstAid.ShouldUsePower: a squad member whose Pawn.IsDead is true), 1 s after a
// `medigel kill` and 4 s after a `medigel use`.
double s_reportMs = 0;
std::string s_reportWhat;
std::string SquadLook() {
    EngineBridge& eb = EngineBridge::Get();
    std::string t;
    for (APawn* q : eb.CollectPawns()) {
        if (!eb.IsA(q, "SFXPawn_Henchman")) continue;
        Parms::BoolReturn d{ 0 };
        const bool ok = eb.Call(q, "IsDead", "Pawn", &d);
        AController* c = eb.ControllerOf(q);   // First Aid looks at the squad's controllers and their pawns
        const bool led = c && eb.IsLiveObject(c) && !eb.IsPendingKill(c);
        t += (t.empty() ? "" : ", ") + eb.NameWithNumber(q) + (led ? "" : " [no controller]") + (ok && d.ReturnValue ? " DEAD" : " alive") + " (health " + std::to_string(static_cast<int>(eb.GetHealth(q))) + ")";
    }
    return t.empty() ? "no squadmates here" : t;
}
// SFXModule_Damage.ProcessHit (SFXGame.txt #7302) sets the module's bIsDead before it calls Died; Died alone leaves a squadmate lying there alive.
bool MarkDead(APawn* p) {
    EngineBridge& eb = EngineBridge::Get();
    auto& modules = Field<TArray<UObject*>>(p, Actor_Modules);
    for (int i = 0; modules.Data && i < modules.Count && i < 32; ++i)
        if (modules.Data[i] && eb.IsLiveObject(modules.Data[i]) && eb.IsA(modules.Data[i], "SFXModule_Damage")) {
            Field<uint32_t>(modules.Data[i], ModuleDamage_Flags128) |= ModuleDamage_bIsDead;
            return true;
        }
    return false;
}

void Tick() {
    EngineBridge& eb = EngineBridge::Get();
    NetManager& net = NetManager::Get();
    if (eb.WorldEpoch() != s_epoch) { s_epoch = eb.WorldEpoch(); s_combatOffMs = 0; s_reportMs = 0; s_logs = 0; s_shep = Count{}; s_mine = Count{}; s_order = Order{}; s_askMs = 0; s_aid = Aid{}; s_orderSeen.clear(); s_orderLogs = 0; }
    AidTick(EngineBridge::NowMs());
    if (NetManager::Get().IsHost() || !NetManager::Get().IsActive()) WatchOrder();
    if (s_reportMs > 0 && EngineBridge::NowMs() >= s_reportMs) {
        s_reportMs = 0;
        APawn* me = EngineBridge::Get().PlayerPawn();
        UObject* inv = me && EngineBridge::Get().IsA(me, "BioPawn") ? Field<UObject*>(me, Pawn_InvManager) : nullptr;
        Log("Probe: medigel " + s_reportWhat + ": " + SquadLook() + "; medi-gel " + (inv ? std::to_string(GameReads(inv)) : std::string("not read")) +
            (me && EngineBridge::Get().IsA(me, "SFXPawn_Player") ? "; checks (First Aid): " + AidChecksNamed(me) : std::string()));
    }
    if (s_combatOffMs > 0 && EngineBridge::NowMs() >= s_combatOffMs) {
        s_combatOffMs = 0;
        Log(std::string("Probe: medigel kill: the combat state held for it is ") + (HoldCombat(false) ? "off again" : "NOT off: no SFXGame"));
    }
    if (!net.IsActive()) { s_shep = Count{}; s_mine = Count{}; s_order = Order{}; s_askMs = 0; return; }
    const double now = EngineBridge::NowMs();
    if (now - s_lastMs < kApplyMs) return;
    s_lastMs = now;
    if (net.IsHost()) HostTick(now);
    else if (net.IsClient() && net.IsHandshaken()) ClientTick(now);
}

void Probe(const std::string& arg) {
    EngineBridge& eb = EngineBridge::Get();
    NetManager& net = NetManager::Get();
    APawn* me = eb.PlayerPawn();
    APawn* shep = net.IsClient() ? PortSquad::Get().LocalShepard() : me;
    UObject* si = InventoryOf(shep);
    UObject* mi = InventoryOf(me);
    if (arg == "use") {   // client: the request a use of our own makes
        if (net.IsClient() && net.IsHandshaken()) { Ask("probe"); return; }
        FNameRaw power{};   // the host (or no session): First Aid as the power wheel orders it; the game's own checks decide (me2-qa)
        std::string how;
        const bool ok = me && eb.IsA(me, "SFXPawn_Player") && eb.FindName("FirstAid", power) && OrderAid(me, power, how);
        s_reportMs = EngineBridge::NowMs() + 4000.0; s_reportWhat = "use, 4 s later";
        Log("Probe: medigel use: the squad before it: " + SquadLook());
        Log("Probe: medigel use: First Aid " + (ok ? "ordered (" + how + ")" : std::string("NOT ordered")) + ", " + std::to_string(GameReads(mi)) +
            " medi-gel before it; it needs a dead squadmate, or someone hurt and the healing upgrade");
        return;
    }
    // v0.21.93 (me2-qa 002506, 002516: no order is ever held, from our SquadOrderUsePower or from a Unity pick on the wheel): the step
    // ApplyTacticalOrders takes, BioPlayerInput.ActivatePower (native, returns whether it started), called straight, with its answer and
    // the checks before, right after and 1 s later. `medigel activate [power] [self|none]`, host: default FirstAid, Shepard as the target.
    // v0.21.95 (me2-qa 002534: combat stayed off after the goto out of Omega's clinic and after the fired NonCombatArea_0, whose m_bEnable
    // the probe's run doesn't fill from its variable): `medigel combat [on|off]`, host: reads, or sets, the squad's m_bCombatEnabled (what
    // BioSeqAct_NonCombatArea writes) and logs the game's IsCombatEnabled after it.
    if (arg == "combat" || arg == "combat on" || arg == "combat off") {
        if (net.IsClient()) { Log("Probe: medigel combat: only on the host"); return; }
        UObject* wi = eb.WorldInfo();
        UObject* sq = wi && eb.IsA(wi, "BioWorldInfo") ? Field<UObject*>(wi, BioWorldInfo_PlayerSquad) : nullptr;
        if (!sq || !eb.IsLiveObject(sq) || !eb.IsA(sq, "BioPlayerSquad")) { Log("Probe: medigel combat: no player squad"); return; }
        uint32_t& flags = Field<uint32_t>(sq, PlayerSquad_CombatFlags);
        const bool before = (flags & PlayerSquad_bCombatEnabled) != 0;
        if (arg == "combat on") flags |= PlayerSquad_bCombatEnabled;
        if (arg == "combat off") flags &= ~PlayerSquad_bCombatEnabled;
        Log("Probe: medigel " + arg + ": the squad's m_bCombatEnabled " + (before ? "on" : "off") + " -> " + ((flags & PlayerSquad_bCombatEnabled) ? "on" : "off") +
            "; the game's IsCombatEnabled now " + (CombatOn() ? "yes" : "NO"));
        return;
    }
    if (arg == "activate" || arg.rfind("activate ", 0) == 0) {
        std::string pw = "FirstAid", tgt = "self";
        const size_t a = arg.find(' ');
        if (a != std::string::npos) {
            const std::string rest = arg.substr(a + 1);
            const size_t b = rest.find(' ');
            pw = rest.substr(0, b);
            if (b != std::string::npos) tgt = rest.substr(b + 1);
        }
        if (net.IsClient()) { Log("Probe: medigel activate: only on the host"); return; }
        UObject* pc = eb.PC();
        UObject* input = pc ? Field<UObject*>(pc, PlayerController_PlayerInput) : nullptr;
        FNameRaw power{};
        if (!me || !eb.IsA(me, "SFXPawn_Player") || !input || !eb.IsLiveObject(input) || !eb.IsA(input, "BioPlayerInput") || !eb.FindName(pw.c_str(), power)) {
            Log("Probe: medigel activate " + pw + ": no Shepard, BioPlayerInput or such name here"); return;
        }
        Log("Probe: medigel activate " + pw + ": the squad before it: " + SquadLook() + "; checks: " + AidChecks(me, power));
        Parms::ActivatePower p{};
        p.nmPower = power;
        p.oTarget = tgt == "none" ? nullptr : me;
        const FVector l = eb.Location(me);
        p.vTargetLocation = { l.X, l.Y, l.Z };
        p.vOriginalCameraLocation = { l.X, l.Y, l.Z };
        const bool called = eb.Call(input, "ActivatePower", "BioPlayerInput", &p);
        Log("Probe: medigel activate " + pw + " (target " + (p.oTarget ? "Shepard" : "none") + "): ActivatePower " + (called ? ((p.ReturnValue & 1u) ? "returned 1 (started)" : "returned 0 (refused)") : std::string("NOT called")) +
            "; right after: " + AidChecks(me, power));
        s_reportMs = EngineBridge::NowMs() + 1000.0; s_reportWhat = "activate, 1 s later";
        return;
    }
    if (arg.rfind("kill ", 0) == 0) {   // the host: a squadmate nobody plays dies the game's own way (BioPawn.Died), for First Aid to revive (me2-qa)
        const std::string tag = arg.substr(5);
        if (net.IsClient()) { Log("Probe: medigel kill: only on the host"); return; }
        APawn* p = nullptr;
        for (APawn* q : eb.CollectPawns()) if (eb.IsA(q, "SFXPawn_Henchman") && _stricmp(eb.FNameToString(eb.TagOf(q)).c_str(), tag.c_str()) == 0) { p = q; break; }
        if (!p) { Log("Probe: medigel kill " + tag + ": no squadmate with that tag here"); return; }
        for (uint8_t s = 0; s < kMaxPlayers; ++s) if (PortSquad::Get().PawnForSlot(s) == p) { Log("Probe: medigel kill " + tag + ": Player " + std::to_string(s + 1) + " plays it: not killed"); return; }
        const bool held = HoldCombat(true);
        if (held) s_combatOffMs = EngineBridge::NowMs() + kHoldCombatMs;
        eb.SetMin1Health(p, false);
        eb.SetHealth(p, 0.0f);
        const bool marked = MarkDead(p);
        s_reportMs = EngineBridge::NowMs() + 1000.0; s_reportWhat = "kill, 1 s later";
        Parms::Died d{};
        d.DamageType = eb.FindClass("SFXDamageType_Default");
        const FVector l = eb.Location(p);
        d.HitLocation = { l.X, l.Y, l.Z };
        const bool ok = eb.Call(p, "Died", "BioPawn", &d);
        Log("Probe: medigel kill " + tag + ": " + eb.NameWithNumber(p) + " Died " + (ok ? "called" : "FAILED") + ": " + (eb.IsDownOrDead(p) ? "down" : "still up") + (marked ? "" : " (no damage module: not marked dead)") +
            (held ? "; the squad counts as in combat for 30 s, so the game doesn't get it up by itself" : "; the combat state could NOT be held: out of combat the game gets it up by itself"));
        return;
    }
    if (!arg.empty()) {   // the counts here, written straight: a wrong number to see corrected (client), or the party's (host)
        const int n = std::atoi(arg.c_str());
        if (n < 0 || n > 99) { Log("Probe: medigel: 0-99"); return; }
        if (si) Field<int32_t>(si, SFXInvManager_Medigel) = n;
        if (mi) Field<int32_t>(mi, SFXInvManager_Medigel) = n;
    }
    Log("Probe: medigel: Shepard " + (shep ? eb.NameWithNumber(shep) : std::string("none")) + " reads " + std::to_string(GameReads(si)) + ", our " +
        (me ? eb.NameWithNumber(me) : std::string("none")) + " reads " + std::to_string(GameReads(mi)) +
        (net.IsClient() ? ", the host's last word " + std::to_string(PortRevive::Get().HostMedigelSeen(EngineBridge::NowMs())) : std::string()));
}

} // namespace MedigelLE2
} // namespace ME3Coop
