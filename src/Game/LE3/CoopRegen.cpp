#include "CoopRegen.hpp"

#include <algorithm>
#include <cmath>
#include <cstdio>
#include <cstring>
#include <sstream>

#include "Core/Log.hpp"
#include "Network/NetManager.hpp"
#include "GameState.hpp"
#include "SquadManager.hpp"

namespace ME3Coop {

using namespace Sdk;

CoopRegen& CoopRegen::Get() {
    static CoopRegen instance;
    return instance;
}

void CoopRegen::Initialize() {
    NetManager::Get().RegisterHandler(PacketType::SquadRegenRules, [this](uint8_t, const uint8_t* d, size_t) {
        if (!NetManager::Get().IsClient()) return;
        SquadRegenRulesPacket p; memcpy(&p, d, sizeof(p));
        HandleRules(p);
    });
}

void CoopRegen::HandleRules(const SquadRegenRulesPacket& p) {
    const int delay = std::min<int>(p.delaySec, 60), refill = std::min<int>(p.refillSec, 60);
    if (delay == m_delaySec && refill == m_refillSec) return;
    m_delaySec = delay;
    m_refillSec = refill;
    Log("CoopRegen: the host's rule for players' squadmates: health comes back " + std::to_string(delay) + " s after the last hit, refilling over " +
        std::to_string(refill) + " s");
}

// Host: the squadmates connected players claimed. Client: the one we control.
std::vector<APawn*> CoopRegen::Targets() {
    std::vector<APawn*> out;
    NetManager& net = NetManager::Get();
    SquadManager& sm = SquadManager::Get();
    if (net.IsHost()) {
        for (uint8_t s = 1; s < kMaxPlayers; ++s) {
            if (!net.IsSlotReady(s) || sm.ClaimOf(s) == SquadmateID::None) continue;
            if (APawn* p = sm.FindCompanion(sm.ClaimOf(s))) out.push_back(p);
        }
    } else if (net.IsClient()) {
        if (APawn* p = sm.PossessedPawn()) out.push_back(p);
    }
    return out;
}

UObject* CoopRegen::DamageModuleOf(APawn* pawn) {
    EngineBridge& eb = EngineBridge::Get();
    if (!pawn || !eb.IsLiveObject(pawn)) return nullptr;
    auto& mods = Field<TArray<UObject*>>(pawn, Actor_Modules);
    for (int i = 0; mods.Data && i < std::min(mods.Count, 64); ++i)
        if (mods.Data[i] && eb.IsLiveObject(mods.Data[i]) && eb.IsA(mods.Data[i], "SFXModule_DamageParty")) return mods.Data[i];
    return nullptr;
}

// v0.21.181 (E4117-4, the host's crashes of 004117 and 004181): a squadmate that went with its level leaves a module address that a
// new object can have by the next tick. IsLiveObject says yes to that one too, and the delay (3.0) went into a mesh component's
// UmbraObjectHandle (+0x214): the game's Umbra thread crashed when that component was detached (exe+0xDFB550, +0xDFE812).
bool CoopRegen::OwnModule(APawn* pawn, const UObject* module) {
    return module && SquadManager::Get().IsLivePawn(pawn) && EngineBridge::Get().IsA(pawn, "BioPawn") && DamageModuleOf(pawn) == module;
}

void CoopRegen::RestoreAll(const char* why) {
    int n = 0;
    for (const Applied& a : m_applied)
        if (OwnModule(a.pawn, a.module)) { Field<float>(a.module, DamageParty_HealthRegenDelay) = a.origDelay; ++n; }
    if (!m_applied.empty()) Log(std::string("CoopRegen: the game's health regen back on ") + std::to_string(n) + " of " + std::to_string(m_applied.size()) + " squadmate(s) (" + why + ")");
    m_applied.clear();
    m_ramps.clear();
}

void CoopRegen::OnSessionEnded() {
    RestoreAll("the session ended");
    m_sentDelay = m_sentRefill = -1;
    m_delaySec = m_refillSec = 0;
}

void CoopRegen::Tick() {
    EngineBridge& eb = EngineBridge::Get();
    NetManager& net = NetManager::Get();
    if (eb.WorldEpoch() != m_epoch) { m_epoch = eb.WorldEpoch(); m_applied.clear(); m_ramps.clear(); }   // the old world's modules are gone
    if (!net.IsActive()) { if (!m_applied.empty()) RestoreAll("no session"); return; }
    const double now = EngineBridge::NowMs();
    if (net.IsHost()) {
        const CoopSettings& c = GameState::Get().Settings();
        m_delaySec = std::max(0, std::min(c.squadRegenDelaySec.load(), 60));
        m_refillSec = std::max(0, std::min(c.squadRegenRefillSec.load(), 60));
        if (net.ConnectedClientCount() > 0 && (m_delaySec != m_sentDelay || m_refillSec != m_sentRefill || now - m_sentMs > 5000.0)) {
            m_sentDelay = m_delaySec;
            m_sentRefill = m_refillSec;
            m_sentMs = now;
            SquadRegenRulesPacket p{};
            p.delaySec = static_cast<uint8_t>(m_delaySec);
            p.refillSec = static_cast<uint8_t>(m_refillSec);
            net.Broadcast(CH_LOBBY, p, true);
        }
    }
    // The delay on each target's own module; back to its value on the pawns that aren't targets any more.
    const std::vector<APawn*> targets = (eb.InGame() && eb.WorldSettled()) ? Targets() : std::vector<APawn*>{};
    for (auto it = m_applied.begin(); it != m_applied.end();) {
        if (std::find(targets.begin(), targets.end(), it->pawn) != targets.end()) { ++it; continue; }
        if (OwnModule(it->pawn, it->module)) {
            Field<float>(it->module, DamageParty_HealthRegenDelay) = it->origDelay;
            Log("CoopRegen: " + eb.NameWithNumber(it->pawn) + " is no player's squadmate now: the game's regen delay back (" + std::to_string(it->origDelay) + " s)");
        } else if (m_goneLogs++ < 40) {
            Log(std::string("CoopRegen: a player's squadmate left this world; nothing put back (its module's address is ") +
                (eb.IsLiveObject(it->module) ? "another object's now" : "free") + ")");
        }
        m_ramps.erase(std::remove_if(m_ramps.begin(), m_ramps.end(), [&](const Ramp& r) { return r.pawn == it->pawn; }), m_ramps.end());
        it = m_applied.erase(it);
    }
    const bool look = now >= m_timerLookMs;
    if (look) m_timerLookMs = now + 1000.0;
    for (APawn* p : targets) {
        UObject* mod = DamageModuleOf(p);
        if (!mod) continue;
        auto it = std::find_if(m_applied.begin(), m_applied.end(), [&](const Applied& a) { return a.pawn == p; });
        if (it == m_applied.end()) {
            m_applied.push_back(Applied{ p, mod, Field<float>(mod, DamageParty_HealthRegenDelay) });
            it = m_applied.end() - 1;
            if (m_delaySec > 0)
                Log("CoopRegen: " + eb.NameWithNumber(p) + ": health comes back " + std::to_string(m_delaySec) + " s after the last hit (the game's " +
                    std::to_string(static_cast<int>(it->origDelay)) + " s), refilling over " + std::to_string(m_refillSec) + " s");
        }
        const float want = m_delaySec > 0 ? static_cast<float>(m_delaySec) : it->origDelay;
        float& delay = Field<float>(mod, DamageParty_HealthRegenDelay);
        if (std::fabs(delay - want) > 0.01f) delay = want;
        if (net.IsHost() && look) StartMissingTimer(p, mod);
    }
    // The refills under way
    for (auto it = m_ramps.begin(); it != m_ramps.end();) {
        Ramp& r = *it;
        if (!OwnModule(r.pawn, r.module) || eb.IsPendingKill(r.pawn) || eb.IsDead(r.pawn)) { it = m_ramps.erase(it); continue; }
        const float h = eb.GetHealth(r.pawn), maxH = eb.GetMaxHealth(r.pawn);
        if (h < r.lastSet - 1.0f) {                       // hit again: the game's timer starts over
            if (m_logs++ < 20) Log("CoopRegen: " + eb.NameWithNumber(r.pawn) + " was hit during its refill; it waits for the next one");
            it = m_ramps.erase(it);
            continue;
        }
        const double t = std::min(1.0, (now - r.startMs) / r.durMs);
        const float target = static_cast<float>(r.from + (maxH - r.from) * t);
        if (target > h) { eb.SetHealth(r.pawn, target); r.lastSet = target; }
        else r.lastSet = h;
        if (t >= 1.0) {
            if (m_logs++ < 20) Log("CoopRegen: " + eb.NameWithNumber(r.pawn) + " refilled to " + std::to_string(static_cast<int>(maxH)));
            it = m_ramps.erase(it);
            continue;
        }
        ++it;
    }
    if (m_watchUntilMs > 0 && now >= m_watchNextMs) {     // probe `regen watch`
        m_watchNextMs = now + 1000.0;
        if (now > m_watchUntilMs) { m_watchUntilMs = 0; Log("CoopRegen: watch done"); }
        else for (APawn* p : targets) {
            char line[160];
            UObject* mod = DamageModuleOf(p);
            snprintf(line, sizeof(line), "CoopRegen: watch %s health %.0f / %.0f, shields %.0f / %.0f, gate %d%s", eb.NameWithNumber(p).c_str(), eb.GetHealth(p),
                     eb.GetMaxHealth(p), eb.GetShields(p), eb.GetMaxShields(p), mod ? Field<uint8_t>(mod, DamageParty_CurrentBleedoutState) : -1,
                     std::any_of(m_ramps.begin(), m_ramps.end(), [&](const Ramp& r) { return r.pawn == p; }) ? " (refilling)" : "");
            Log(line);
        }
    }
}

// v0.21.279 (E4727-1): the game stands a fallen squadmate up at 20 % and starts its regen timer only with the next hit: a player's stayed there, its
// screen red. Wounded, up, no refill and no timer under way: the timer starts as after a hit.
void CoopRegen::StartMissingTimer(APawn* pawn, UObject* module) {
    EngineBridge& eb = EngineBridge::Get();
    if (!OwnModule(pawn, module) || eb.IsPendingKill(pawn) || eb.IsDead(pawn)) return;
    const float h = eb.GetHealth(pawn), maxH = eb.GetMaxHealth(pawn);
    if (h <= 1.0f || h >= maxH - 1.0f) return;   // 1 = downed
    if (std::any_of(m_ramps.begin(), m_ramps.end(), [&](const Ramp& r) { return r.pawn == pawn; })) return;
    FNameRaw regen{};
    if (!eb.FindName("RegenFullHealth", regen)) return;
    Parms::IsTimerActive on{};
    on.inTimerFunc = regen;
    on.inObj = module;
    if (!eb.Call(pawn, "IsTimerActive", "Actor", &on) || on.ReturnValue) return;
    uint8_t none[8] = {};
    const bool ok = eb.Call(module, "ResetRegenTimer", "SFXModule_DamageParty", none);
    if (m_timerLogs++ < 20)
        Log("CoopRegen: " + eb.NameWithNumber(pawn) + " stands at " + std::to_string(static_cast<int>(h)) + " of " + std::to_string(static_cast<int>(maxH)) +
            " health with no regen timer (the game's own revive starts none): started " + (ok ? "OK" : "FAILED"));
}

bool CoopRegen::OnRegenFullHealth(UObject* module) {
    EngineBridge& eb = EngineBridge::Get();
    if (!eb.IsOnGameThread() || !module || m_refillSec <= 0) return true;
    auto it = std::find_if(m_applied.begin(), m_applied.end(), [&](const Applied& a) { return a.module == module; });
    if (it == m_applied.end() || !OwnModule(it->pawn, module)) return true;   // an AI squadmate: the game's own
    // Downed (a revive sets its own health) or already full: the game's own. CurrentBleedoutState is not "downed": every
    // shield breach puts it in InBleedOut (OnShieldBreached) until RegenFullHealth clears it (one-PC run 000149).
    const float h = eb.GetHealth(it->pawn), maxH = eb.GetMaxHealth(it->pawn);
    if (h <= 1.0f || h >= maxH) return true;
    Field<uint8_t>(module, DamageParty_CurrentBleedoutState) = 0;   // as RegenFullHealth does: the shield gate works again
    m_ramps.erase(std::remove_if(m_ramps.begin(), m_ramps.end(), [&](const Ramp& r) { return r.module == module; }), m_ramps.end());
    m_ramps.push_back(Ramp{ it->pawn, module, h, EngineBridge::NowMs(), m_refillSec * 1000.0, h });
    if (m_logs++ < 20)
        Log("CoopRegen: " + eb.NameWithNumber(it->pawn) + "'s health comes back: " + std::to_string(static_cast<int>(h)) + " -> max over " +
            std::to_string(m_refillSec) + " s (instead of at once)");
    return false;
}

void CoopRegen::ProbeRegen(const std::string& args) {
    EngineBridge& eb = EngineBridge::Get();
    std::istringstream in(args);
    std::string cmd;
    double v = 0;
    in >> cmd >> v;
    const std::vector<APawn*> targets = Targets();
    if (cmd == "watch") { m_watchUntilMs = EngineBridge::NowMs() + std::max(1.0, std::min(v > 0 ? v : 30.0, 120.0)) * 1000.0; m_watchNextMs = 0; }
    if (cmd == "hurt" && !targets.empty()) {
        // <amount> off the health as a hit that got through does it (ApplyDamageToHealth: ResetRegenTimer, and the shield
        // breach before it left the gate state InBleedOut). TakeDamage can't be used here: a squadmate's damage is scaled
        // and its shield gate swallows what a broken shield lets through (one-PC runs 000149/000152).
        APawn* p = targets[0];
        UObject* mod = DamageModuleOf(p);
        const float before = eb.GetHealth(p);
        const float after = std::max(1.0f, before - static_cast<float>(v > 0 ? v : 100.0));
        eb.SetHealth(p, after);
        uint8_t none[8] = {};
        const bool timer = mod && eb.Call(mod, "ResetRegenTimer", "SFXModule_DamageParty", none);
        if (mod) Field<uint8_t>(mod, DamageParty_CurrentBleedoutState) = 1;
        Log("CoopRegen: hurt " + eb.NameWithNumber(p) + ": health " + std::to_string(static_cast<int>(before)) + " -> " + std::to_string(static_cast<int>(after)) +
            ", the game's regen timer " + (timer ? "restarted" : "NOT restarted") + " (as a hit does)");
    }
    for (APawn* p : targets) {
        UObject* mod = DamageModuleOf(p);
        char line[240];
        snprintf(line, sizeof(line), "CoopRegen: %s health %.0f / %.0f, shields %.0f / %.0f, regen delay %.1f s, rule %d s + %d s refill", eb.NameWithNumber(p).c_str(),
                 eb.GetHealth(p), eb.GetMaxHealth(p), eb.GetShields(p), eb.GetMaxShields(p), mod ? Field<float>(mod, DamageParty_HealthRegenDelay) : -1.0f,
                 m_delaySec, m_refillSec);
        Log(line);
    }
    if (targets.empty()) Log("CoopRegen: no player's squadmate here (host: a claim by a connected player; client: the squadmate you control)");
}

} // namespace ME3Coop
