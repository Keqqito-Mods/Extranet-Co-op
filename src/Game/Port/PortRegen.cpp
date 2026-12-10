#include "PortRegen.hpp"

#include <algorithm>
#include <cmath>
#include <cstdio>
#include <cstring>
#include <sstream>

#include "Core/Log.hpp"
#include "Network/NetManager.hpp"
#include "GameState.hpp"
#include "PortGame.hpp"
#include "PortSquad.hpp"

namespace ME3Coop {

PortRegen& PortRegen::Get() {
    static PortRegen instance;
    return instance;
}

void PortRegen::Initialize() {
    NetManager::Get().RegisterHandler(PacketType::SquadRegenRules, [this](uint8_t, const uint8_t* d, size_t) {
        if (!NetManager::Get().IsClient()) return;
        SquadRegenRulesPacket p; memcpy(&p, d, sizeof(p));
        HandleRules(p);
    });
}

void PortRegen::HandleRules(const SquadRegenRulesPacket& p) {
    const int delay = std::min<int>(p.delaySec, 60), refill = std::min<int>(p.refillSec, 60);
    const bool first = !m_gotRules;
    m_gotRules = true;
    if (!first && delay == m_delaySec && refill == m_refillSec) return;
    m_delaySec = delay;
    m_refillSec = refill;
    Log("PortRegen: the host's rule for players' squadmates: health comes back " + std::to_string(delay) + " s after the last hit, refilling over " +
        std::to_string(refill) + " s");
}

// Host: the squadmates connected players claimed. Client: the one we control.
std::vector<APawn*> PortRegen::Targets() {
    std::vector<APawn*> out;
    NetManager& net = NetManager::Get();
    PortSquad& sq = PortSquad::Get();
    if (net.IsHost()) {
        for (uint8_t s = 1; s < kMaxPlayers; ++s) {
            if (!net.IsSlotReady(s) || !sq.ClaimOf(s)) continue;
            if (APawn* p = sq.FindCompanion(sq.ClaimOf(s))) out.push_back(p);
        }
    } else if (net.IsClient()) {
        if (APawn* p = sq.PossessedPawn()) out.push_back(p);
    }
    return out;
}

void PortRegen::Restore(Applied& a, const char* why) {
    if (a.effectHeld) { PortGame::HoldEffectRegen(a.pawn, false); a.effectHeld = false; }   // v0.19.13 (Q1)
    if (PortGame::WriteRegen(a.module, a.origRate, a.origRegen))
        Log("PortRegen: " + EngineBridge::Get().NameWithNumber(a.pawn) + ": the game's health regen back (" + why + ")");
}

void PortRegen::RestoreAll(const char* why) {
    for (Applied& a : m_applied) Restore(a, why);
    m_applied.clear();
}

void PortRegen::OnSessionEnded() {
    RestoreAll("the session ended");
    m_sentDelay = m_sentRefill = -1;
    m_delaySec = m_refillSec = 0;
    m_gotRules = false;
}

void PortRegen::Tick() {
    EngineBridge& eb = EngineBridge::Get();
    NetManager& net = NetManager::Get();
    if (eb.WorldEpoch() != m_epoch) { m_epoch = eb.WorldEpoch(); m_applied.clear(); }   // the old world's modules are gone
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
    } else if (net.IsClient() && !m_gotRules) {
        // v0.19.12 (Cowork's v0.19.10 note 1): until the host's rule comes, our own settings' numbers (not 0 / 0, which
        // would be the game's 2 s refill).
        const CoopSettings& c = GameState::Get().Settings();
        m_delaySec = std::max(0, std::min(c.squadRegenDelaySec.load(), 60));
        m_refillSec = std::max(0, std::min(c.squadRegenRefillSec.load(), 60));
    }
    PortSquad& sq = PortSquad::Get();
    const std::vector<APawn*> targets = (eb.InGame() && eb.WorldSettled()) ? Targets() : std::vector<APawn*>{};
    // Pawns that aren't targets any more: the game's values back.
    for (auto it = m_applied.begin(); it != m_applied.end();) {
        if (std::find(targets.begin(), targets.end(), it->pawn) != targets.end()) { ++it; continue; }
        if (eb.IsLiveObject(it->pawn)) Restore(*it, "no player's squadmate now");
        it = m_applied.erase(it);
    }
    for (APawn* p : targets) {
        PortGame::RegenState st;
        if (!PortGame::ReadRegen(p, st)) {
            if (!m_loggedUnsupported) {
                m_loggedUnsupported = true;
                Log("PortRegen: " + eb.NameWithNumber(p) + " has no health regen the mod can steer here (ME1: none of that kind); the game's own stays");
            }
            continue;
        }
        auto it = std::find_if(m_applied.begin(), m_applied.end(), [&](const Applied& a) { return a.pawn == p; });
        const float h = eb.GetHealth(p), maxH = std::max(eb.GetMaxHealth(p), 1.0f);
        if (it == m_applied.end() || it->module != st.module) {
            if (it != m_applied.end()) m_applied.erase(it);
            Applied a;
            a.pawn = p;
            a.module = st.module;
            a.origRate = st.rate > 0 ? st.rate : 0.5f;
            a.origRegen = st.regenerates;
            a.lastHealth = h;
            a.lastHurtTime = st.timeLastHurt;
            m_applied.push_back(a);
            it = m_applied.end() - 1;
            char line[240];
            snprintf(line, sizeof(line), "PortRegen: %s: health comes back %d s after the last hit, refilling over %d s (the game's: rate %.2f of the max a second%s)",
                     eb.NameWithNumber(p).c_str(), m_delaySec, m_refillSec, a.origRate, a.origRegen ? "" : ", regen off");
            Log(line);
        }
        Applied& a = *it;
        // ME2 v0.21.54 (me2-qa's G5 question; every n01 run since 001916: 'DIVERGE player2 health host=769/1000 client=1000/1000' for
        // the claimed Jacob after the host's Jacob talk, never converging): after the talk the host's copy took its saved record
        // ("JacobPassive 0 -> 3", 002058 00:10:53), SFXGameEffect_PassiveHealthBonus 1.30 raised its maximum 200 -> 260 and its health
        // stayed 200, a 77% bar on the host's screen with no hit. A maximum that rises now carries the health along (the same share).
        if (a.lastMax > 1.0f && maxH > a.lastMax + 1.0f && h > 0.0f && !eb.IsDownOrDead(p)) {
            const float want = std::min(maxH, h * maxH / a.lastMax);
            const bool ok = eb.SetHealth(p, want);
            if (m_logs++ < 30) {
                char line[220];
                snprintf(line, sizeof(line), "PortRegen: %s's maximum health rose %.0f -> %.0f (no hit): health %.0f -> %.0f, the same share%s",
                         eb.NameWithNumber(p).c_str(), a.lastMax, maxH, h, want, ok ? "" : " (SetHealth FAILED)");
                Log(line);
            }
            a.lastMax = maxH;
            a.lastHealth = want;
            continue;   // the next tick goes on from the new numbers
        }
        a.lastMax = maxH;
        // v0.19.33 (me2-qa 000519): a downed squadmate gets no regen and no refill (the host started a refill on a Garrus
        // at -4 health, and the client's copy, its regen still on, climbed to 103 while the host's lay at -4). Host: its
        // pawn; client: also the host's vitals (our copy never goes down itself).
        const bool down = eb.IsDownOrDead(p) || (net.IsClient() && sq.MyVitals().downed != 0);
        if (down) {
            if (!a.down && m_logs++ < 30) Log("PortRegen: " + eb.NameWithNumber(p) + " is down: no health regen until it is up again");
            a.down = true;
            a.rampRate = -1.0f;
            a.hurtMs = now;   // up again: the delay first, then the refill
            a.waiting = true;
            if (st.regenerates) PortGame::WriteRegen(a.module, st.rate, false);
            if (!a.effectHeld && PortGame::HoldEffectRegen(p, true) > 0) a.effectHeld = true;
            a.lastHealth = h;
            a.lastHurtTime = st.timeLastHurt;
            continue;
        }
        if (a.down) { a.down = false; if (m_logs++ < 30) Log("PortRegen: " + eb.NameWithNumber(p) + " is up again"); }
        // A hit: health dropped (here, or in the host's vitals) or the game's TimeLastHurt moved.
        const bool hurt = (a.lastHealth >= 0 && h >= 0 && h < a.lastHealth - 1.0f) || std::fabs(st.timeLastHurt - a.lastHurtTime) > 0.001f;
        a.lastHurtTime = st.timeLastHurt;
        if (hurt) {
            if (a.rampRate >= 0 && m_logs++ < 30) Log("PortRegen: " + eb.NameWithNumber(p) + " was hit during its refill; it waits again");
            a.hurtMs = now;
            a.rampRate = -1.0f;
        }
        bool regen = a.origRegen;
        float rate = a.origRate;
        if (m_delaySec > 0 || m_refillSec > 0) {
            const bool waiting = m_delaySec > 0 && a.hurtMs > 0 && now - a.hurtMs < m_delaySec * 1000.0;
            if (waiting) regen = false;
            else if (m_refillSec > 0) {
                const float missing = std::max(0.0f, 1.0f - std::max(h, 0.0f) / maxH);
                if (a.rampRate >= 0 && missing <= 0.001f) a.rampRate = -1.0f;   // v0.19.12 (O3): full again: no refill under way
                if ((a.rampRate < 0 && missing > 0.001f) || (a.waiting && !waiting)) {   // the delay just ended (or hurt at a first look): one ramp to full
                    a.rampRate = std::max(0.01f, missing / static_cast<float>(m_refillSec));
                    if (missing > 0.01f && a.hurtMs > 0 && m_logs++ < 30) {
                        char line[200];
                        snprintf(line, sizeof(line), "PortRegen: %s's health comes back: %.0f -> %.0f over %d s (rate %.3f, the game's %.2f)",
                                 eb.NameWithNumber(p).c_str(), h, maxH, m_refillSec, a.rampRate, a.origRate);
                        Log(line);
                    }
                }
                if (a.rampRate >= 0) rate = a.rampRate;
            }
            a.waiting = waiting;
        }
        if (std::fabs(st.rate - rate) > 0.0001f || st.regenerates != regen) PortGame::WriteRegen(a.module, rate, regen);
        // v0.19.13 (Cowork's WORKLIST_0400 Q1): a regen talent (Grunt's) heals outside the module: held while we wait or refill.
        const bool holdFx = (m_delaySec > 0 || m_refillSec > 0) && (a.waiting || a.rampRate >= 0);
        if (holdFx) {
            const int n = PortGame::HoldEffectRegen(p, true);
            if (n > 0 && !a.effectHeld && m_logs++ < 30) Log("PortRegen: " + eb.NameWithNumber(p) + ": its own regeneration effect (" + std::to_string(n) + ") held during the co-op wait and refill");
            a.effectHeld = a.effectHeld || n > 0;
        } else if (a.effectHeld) {
            const int n = PortGame::HoldEffectRegen(p, false);
            a.effectHeld = false;
            if (m_logs++ < 30) Log("PortRegen: " + eb.NameWithNumber(p) + ": its own regeneration effect back (" + std::to_string(n) + ")");
        }
        a.lastHealth = h;
    }
    if (m_watchUntilMs > 0 && now >= m_watchNextMs) {     // cooptest regen watch
        m_watchNextMs = now + 1000.0;
        if (now > m_watchUntilMs) { m_watchUntilMs = 0; Log("PortRegen: watch done"); }
        else for (const Applied& a : m_applied) {
            PortGame::RegenState now2;
            const bool ok = PortGame::ReadRegen(a.pawn, now2);
            char line[300];
            snprintf(line, sizeof(line), "PortRegen: watch %s health %.0f / %.0f, shields %.0f / %.0f, %s (module now: regen %s, rate %.3f; %.1f s since the hit)",
                     eb.NameWithNumber(a.pawn).c_str(), eb.GetHealth(a.pawn), eb.GetMaxHealth(a.pawn), eb.GetShields(a.pawn), eb.GetMaxShields(a.pawn),
                     a.waiting ? "waiting after a hit" : a.rampRate >= 0 ? "refilling" : "the game's regen", !ok ? "n/a" : now2.regenerates ? "on" : "OFF",
                     ok ? now2.rate : -1.0f, a.hurtMs > 0 ? (now - a.hurtMs) / 1000.0 : -1.0);
            Log(line);
        }
    }
}

void PortRegen::Probe(const std::string& args) {
    EngineBridge& eb = EngineBridge::Get();
    std::istringstream in(args);
    std::string cmd, word;
    double v = 0, w = -1;
    in >> cmd >> v;
    if (cmd == "hurt") {   // v0.19.12 (O3): "hurt <n> [watch <s>]"
        in >> word;
        if (word == "watch") { in >> w; if (w <= 0) w = 30; }
    } else in >> w;
    if (cmd == "set") {   // host settings, as the overlay's numbers
        CoopSettings& c = GameState::Get().Settings();
        c.squadRegenDelaySec.store(std::max(0, std::min(static_cast<int>(v), 60)));
        if (w >= 0) c.squadRegenRefillSec.store(std::max(0, std::min(static_cast<int>(w), 60)));
        Log("PortRegen: settings now: delay " + std::to_string(c.squadRegenDelaySec.load()) + " s, refill " + std::to_string(c.squadRegenRefillSec.load()) +
            " s" + (NetManager::Get().IsHost() ? "" : " (only a host's count)"));
    }
    if (cmd == "watch") { m_watchUntilMs = EngineBridge::NowMs() + std::max(1.0, std::min(v > 0 ? v : 30.0, 120.0)) * 1000.0; m_watchNextMs = 0; }
    const std::vector<APawn*> targets = Targets();
    if (cmd == "hurt" && !targets.empty()) {   // <amount> off the health, as a hit that got through does it
        APawn* p = targets[0];
        const float before = eb.GetHealth(p);
        const float after = std::max(1.0f, before - static_cast<float>(v > 0 ? v : 100.0));
        eb.SetHealth(p, after);
        Log("PortRegen: hurt " + eb.NameWithNumber(p) + ": health " + std::to_string(static_cast<int>(before)) + " -> " + std::to_string(static_cast<int>(after)));
        if (word == "watch") {   // every second from now (the first line about 1 s after the hurt)
            m_watchUntilMs = EngineBridge::NowMs() + std::max(1.0, std::min(w, 120.0)) * 1000.0;
            m_watchNextMs = EngineBridge::NowMs() + 1000.0;
            Log("PortRegen: watching for " + std::to_string(static_cast<int>(std::min(w, 120.0))) + " s from the hurt");
        }
    }
    if (cmd == "down") {   // v0.19.35 (me2-qa 000527): "down [watch <s>]" host: Player 2's squadmate down as from a lethal hit (`hurt` stops at 1)
        std::istringstream again(args);
        std::string c2, w2;
        double ws = 0;
        again >> c2 >> w2 >> ws;
        if (!NetManager::Get().IsHost()) Log("PortRegen: down: host only (only the host downs a squadmate)");
        else if (targets.empty()) Log("PortRegen: down: no player's squadmate here");
        else {
            APawn* p = targets[0];
            const float before = eb.GetHealth(p);
            eb.SetMin1Health(p, false);
            // v0.19.37 (000537): ME2's shield gate ends a hit at the shields (375 -> 188, health untouched), so the
            // shields go to 0 first and the hit lands on health; a second hit if the first still left it up.
            const float shields = eb.GetShields(p);
            eb.SetShields(p, 0.0f);
            const float amount = (eb.GetMaxHealth(p) + eb.GetMaxShields(p)) * 10.0f + 10000.0f;
            bool sent = eb.ApplyDamage(p, amount, nullptr);
            int hits = 1;
            if (!eb.IsDownOrDead(p)) { eb.SetShields(p, 0.0f); sent = eb.ApplyDamage(p, amount, nullptr) || sent; hits = 2; }
            Log("PortRegen: down " + eb.NameWithNumber(p) + ": health " + std::to_string(static_cast<int>(before)) + " -> " +
                std::to_string(static_cast<int>(eb.GetHealth(p))) + ", shields " + std::to_string(static_cast<int>(shields)) + " -> 0 first, " +
                std::to_string(hits) + (hits == 1 ? " hit" : " hits") + (sent ? "" : " (ApplyDamage failed)") + (eb.IsDownOrDead(p) ? ", down" : ", NOT down"));
            if (w2 == "watch") {
                m_watchUntilMs = EngineBridge::NowMs() + std::max(1.0, std::min(ws > 0 ? ws : 30.0, 120.0)) * 1000.0;
                m_watchNextMs = EngineBridge::NowMs() + 1000.0;
            }
        }
    }
    for (APawn* p : targets) {
        PortGame::RegenState st;
        const bool ok = PortGame::ReadRegen(p, st);
        auto it = std::find_if(m_applied.begin(), m_applied.end(), [&](const Applied& a) { return a.pawn == p; });
        char line[300];
        snprintf(line, sizeof(line), "PortRegen: %s health %.0f / %.0f, shields %.0f / %.0f, regen %s rate %.3f (the game's %.2f), rule %d s + %d s refill%s",
                 eb.NameWithNumber(p).c_str(), eb.GetHealth(p), eb.GetMaxHealth(p), eb.GetShields(p), eb.GetMaxShields(p),
                 !ok ? "n/a" : st.regenerates ? "on" : "OFF", ok ? st.rate : -1.0f, it != m_applied.end() ? it->origRate : -1.0f, m_delaySec, m_refillSec,
                 it == m_applied.end() ? " (not steered yet)" : it->waiting ? " (waiting after a hit)" : it->rampRate >= 0 ? " (refilling)" : "");
        Log(line);
    }
    if (targets.empty()) Log("PortRegen: no player's squadmate here (host: a claim by a connected player; client: the squadmate you control)");
}

} // namespace ME3Coop
