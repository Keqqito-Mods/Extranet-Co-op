#include "PortReact.hpp"

#include <algorithm>
#include <cctype>
#include <cmath>
#include <cstdio>
#include <cstring>
#include <sstream>

#include "Core/Log.hpp"
#include "Network/NetManager.hpp"
#include "PortCombat.hpp"
#include "PortGame.hpp"
#include "PortHooks.hpp"
#include "PortSquad.hpp"

namespace ME3Coop {

namespace PortHooks {
std::atomic<uint32_t> g_hitEventName{ 0xFFFFFFFFu };
std::atomic<bool> g_reactArmed{ false };
void OnHitBefore(UObject* object) { PortReact::Get().OnHitBefore(object); }
void OnHitAfter(UObject* object, const void* parms) { PortReact::Get().OnHitAfter(object, parms); }
}

namespace PortGame {
static const ReactSupport*& ReactSlot() { static const ReactSupport* s = nullptr; return s; }
const ReactSupport* GetReactSupport() { return ReactSlot(); }
void RegisterReactSupport(const ReactSupport* support) { ReactSlot() = support; }
}

using namespace Sdk;

namespace {
constexpr double kSendGapMs = 300.0;      // one reaction per pawn per this (v0.20.24, was 200: 000603's "not taken" came 0.2-0.3 s after the last)
constexpr double kWatchMs = 500.0;        // a client looks again this long after playing one
constexpr int kLogFirst = 30;             // then every 25th line
std::string Lower(std::string s) {
    for (char& c : s) c = static_cast<char>(tolower(static_cast<unsigned char>(c)));
    return s;
}
}

PortReact& PortReact::Get() {
    static PortReact instance;
    return instance;
}

void PortReact::Initialize() {
    NetManager::Get().RegisterHandler(PacketType::EnemyReaction, [this](uint8_t, const uint8_t* d, size_t) {
        if (!NetManager::Get().IsClient()) return;
        EnemyReactionPacket p; memcpy(&p, d, sizeof(p));
        Handle(p);
    });
}

void PortReact::OnSessionEnded() {
    PortHooks::g_reactArmed.store(false);
    m_before.clear();
    m_lastSent.clear();
    m_watch.clear();
    m_polled.clear();
}

void PortReact::Tick() {
    const PortGame::ReactSupport* rs = PortGame::GetReactSupport();
    if (!rs) { PortHooks::g_reactArmed.store(false); return; }
    EngineBridge& eb = EngineBridge::Get();
    const double now = EngineBridge::NowMs();
    if (!m_resolved && now >= m_nextResolveMs) {
        m_nextResolveMs = now + 2000.0;
        FNameRaw n{};
        if (eb.FindName(rs->hitEvent, n)) {
            PortHooks::g_hitEventName.store(n.Index);
            m_resolved = true;
            Log(std::string("PortReact: watching ") + rs->hitEvent + " for the host's hit reactions");
        }
    }
    if (eb.WorldEpoch() != m_epoch) {
        m_epoch = eb.WorldEpoch();
        m_before.clear();
        m_lastSent.clear();
        m_watch.clear();
        m_polled.clear();
    }
    NetManager& net = NetManager::Get();
    // v0.20.27 (000619): armed on a client in a mission too, for a line about each hit on one of the host's copies here
    PortHooks::g_reactArmed.store(m_resolved && eb.InMission() && ((net.IsHost() && net.ConnectedClientCount() > 0) || net.IsClient()));
    if (rs->pollHost && eb.InMission() && net.IsHost() && net.ConnectedClientCount() > 0 && now >= m_nextPollMs) {
        m_nextPollMs = now + 50.0;
        PollTick(rs, now);
    }
    // Client (and the probe): did the copy's anim tree take the reaction (its flag went down)? v0.20.25: looked at every tick, not
    // once at 0.5 s (000608: a newer reaction 0.3-0.5 s later raised the flag again and the earlier one was counted "not taken").
    for (size_t i = 0; i < m_watch.size();) {
        Watch& w = m_watch[i];
        const bool live = eb.IsLiveObject(w.copy);
        const bool down = live && !rs->pending(w.copy);
        if (live && !down && now < w.atMs) { ++i; continue; }
        if (live) {
            if (down) ++m_stats.taken; else ++m_stats.notTaken;
            const uint32_t n = m_stats.taken + m_stats.notTaken;
            char b[64];
            snprintf(b, sizeof(b), " after %.0f ms", now - (w.atMs - kWatchMs));
            if (n <= static_cast<uint32_t>(kLogFirst) || n % 25 == 0)
                Log("PortReact: " + eb.NameWithNumber(w.copy) + (down ? ": its anim tree took the reaction" + std::string(b)
                                                                      : std::string(": the reaction is still waiting 0.5 s on (its anim tree didn't play it)")) +
                    " (taken " + std::to_string(m_stats.taken) + ", not " + std::to_string(m_stats.notTaken) + ", replaced " +
                    std::to_string(m_stats.replaced) + ")");
        }
        m_watch.erase(m_watch.begin() + static_cast<long>(i));
    }
}

// ---- Host -----------------------------------------------------------------------------------------------------------

void PortReact::OnHitBefore(UObject* object) {
    const PortGame::ReactSupport* rs = PortGame::GetReactSupport();
    EngineBridge& eb = EngineBridge::Get();
    if (!rs || !eb.IsA(object, "BioPawn")) return;
    if (m_before.size() >= 8) m_before.erase(m_before.begin());
    APawn* pawn = reinterpret_cast<APawn*>(object);
    float h = -1.0f, s = -1.0f;
    if (NetManager::Get().IsClient()) { h = eb.GetHealth(pawn); s = eb.GetShields(pawn); }
    m_before.push_back({ object, rs->pending(pawn), h, s });
}

void PortReact::OnHitAfter(UObject* object, const void* parms) {
    const PortGame::ReactSupport* rs = PortGame::GetReactSupport();
    if (!rs) return;
    size_t i = m_before.size();
    while (i > 0 && m_before[i - 1].pawn != object) --i;
    if (i == 0) return;                                  // not a pawn (terrain, meshes), or armed mid-call
    const Before before = m_before[i - 1];
    const bool wasUp = before.pending;
    m_before.erase(m_before.begin() + static_cast<long>(i - 1));
    APawn* pawn = reinterpret_cast<APawn*>(object);
    if (NetManager::Get().IsClient()) { OnCopyHit(pawn, before, parms); return; }
    ++m_stats.hits;
    if (rs->pollHost) return;                            // v0.19.73: the poll sends it
    if (wasUp || !rs->pending(pawn)) return;             // no new reaction (dead, ragdolled, or one already waiting)
    EngineBridge& eb = EngineBridge::Get();
    PortCombat& pc = PortCombat::Get();
    if (pawn == eb.PlayerPawn() || !pc.IsAuthorityPawn(pawn)) return;   // a player's own body reacts on its own screen
    const double now = EngineBridge::NowMs();
    auto last = std::find_if(m_lastSent.begin(), m_lastSent.end(), [&](const LastSent& ls) { return ls.pawn == pawn; });
    if (last != m_lastSent.end() && now - last->ms < kSendGapMs) return;
    uint8_t code = 0;
    std::string what;
    if (!rs->read(pawn, parms, code, what)) return;
    if (last == m_lastSent.end()) m_lastSent.push_back({ pawn, now }); else last->ms = now;
    Send(pawn, code, what, kSlotNone);
}

// v0.19.73 (ME2): a host pawn whose reaction changed since the last poll (none -> one, or one -> another) sends it once
void PortReact::PollTick(const PortGame::ReactSupport* rs, double now) {
    EngineBridge& eb = EngineBridge::Get();
    PortCombat& pc = PortCombat::Get();
    for (Polled& p : m_polled) p.seen = false;
    APawn* me = eb.PlayerPawn();
    for (APawn* pawn : eb.CollectPawns()) {
        if (pawn == me || !pc.IsAuthorityPawn(pawn)) continue;
        uint8_t code = 0;
        std::string what;
        const bool in = rs->pending(pawn) && rs->read(pawn, nullptr, code, what);
        auto it = std::find_if(m_polled.begin(), m_polled.end(), [&](const Polled& p) { return p.pawn == pawn; });
        if (it == m_polled.end()) { m_polled.push_back({ pawn, 0, false }); it = m_polled.end() - 1; }
        it->seen = true;
        const uint8_t was = it->code;
        it->code = in ? code : 0;
        if (!in || code == was) continue;
        ++m_stats.polled;
        auto last = std::find_if(m_lastSent.begin(), m_lastSent.end(), [&](const LastSent& ls) { return ls.pawn == pawn; });
        if (last != m_lastSent.end() && now - last->ms < kSendGapMs) continue;
        if (last == m_lastSent.end()) m_lastSent.push_back({ pawn, now }); else last->ms = now;
        Send(pawn, code, what, kSlotNone);
    }
    m_polled.erase(std::remove_if(m_polled.begin(), m_polled.end(), [](const Polled& p) { return !p.seen; }), m_polled.end());
}

void PortReact::Send(APawn* pawn, uint8_t code, const std::string& what, uint8_t except) {
    EngineBridge& eb = EngineBridge::Get();
    const uint32_t id = PortCombat::Get().NetIdOf(pawn);
    if (!id) return;
    EnemyReactionPacket p{};
    p.netID = id;
    p.action = code;
    NetManager::Get().Broadcast(CH_COMBAT, p, false, except);
    ++m_stats.sent;
    if (m_stats.sent <= static_cast<uint32_t>(kLogFirst) || m_stats.sent % 25 == 0)
        Log("PortReact: sent " + eb.NameWithNumber(pawn) + "'s hit reaction (" + what +
            (except != kSlotNone ? ", not to Player " + std::to_string(except + 1) + ", whose hit it was" : std::string()) +
            ", sent " + std::to_string(m_stats.sent) + ")");
}

// v0.20.27 (000619: Garrus fired at the turret for 10 s, no damage report): a hit on one of the host's copies here. The
// damage report is PortCombat's measured drop (every 250 ms); this line says whether the game hurt the copy at all.
void PortReact::OnCopyHit(APawn* pawn, const Before& before, const void* parms) {
    const PortGame::ReactSupport* rs = PortGame::GetReactSupport();
    EngineBridge& eb = EngineBridge::Get();
    PortCombat& pc = PortCombat::Get();
    if (!eb.IsLiveObject(pawn) || pawn == eb.PlayerPawn() || pawn == PortSquad::Get().PossessedPawn()) return;
    const uint32_t id = pc.NetIdOf(pawn);
    ++m_stats.copyHits;
    const float h = eb.GetHealth(pawn), s = eb.GetShields(pawn);
    // v0.20.28 (000622): a kill copied from the host takes health below 0, which is a drop too (GetHealth's -1 means unread)
    const bool dropped = (before.health >= 0 && h != -1.0f && before.health - h > 0.01f) || (before.shields >= 0 && s != -1.0f && before.shields - s > 0.01f);
    if (dropped) ++m_stats.copyHitsDropped;
#if ME_GAME == 1
    if (dropped && pc.IsAuthorityPawn(pawn)) pc.ReconcileSoon();   // v0.21.383 (G6)
#endif
    // v0.19.134 (ME1 session 8 Nov, item 5): a hit of ours that moved nothing here (the copy's health is the host's) is reported
    // by its own damage, shields first as the copy shows them; the host clamps it and decides a kill as for any report
    std::string reported;
    // ME1 v0.21.6 (session 13 Nov: the gunner's copy reported its Mako hits this way and the host crashed on the first): while
    // PortCombat holds reports (our Mako gunner seat), no hit is reported by its damage either
    // ME1 v0.21.332 (E3873-1, me1-qa 003873: Tali's shot at Saren met Garrus; her game let it do nothing, and this report took 45 health
    // and 116 shields from him on the host): never for anyone in the squad. ME1's own rule there is BioActorBehavior.TakeDamage ->
    // IsFriendlyFire (SFXGame.txt #1460, #3246), and the host's own shot at a squadmate does nothing (003884)
    PortSquad& sq = PortSquad::Get();
    const bool squad = PortGame::IsPartyPawn(pawn) || sq.IsPlayerPawn(pawn) || sq.Identify(pawn) != 0;
#if ME_GAME == 1
    // v0.21.348 (E4031-1): two drops PortCombat's measure can't send: below 0 (it reads those as no health), and one of under half a point that ends
    // at the floor. Reported here by the hit's own damage; the first as lethal, as a hit that ends at the floor is
    const bool killedHere = before.health > 0 && h < 0 && h != -1.0f;
    const bool atFloor = h >= 0 && h <= 1.01f && before.health - h <= 0.5f && !(before.shields >= 0 && s != -1.0f && before.shields - s > 0.5f);
#else
    const bool killedHere = false, atFloor = false;
#endif
#if ME_GAME == 1
    if (dropped && !killedHere && !atFloor && !squad && h >= 0 && rs && rs->hitDamage && parms && id && pc.IsAuthorityPawn(pawn) && !pc.ReportsHeld()) {
        float dmg = 0.0f;   // v0.21.388 (F74-1): our own hit: what it left counts, not what the copy has healed to when it is measured
        UObject* by = nullptr;
        APawn* ours = sq.PossessedPawn();
        if (rs->hitDamage(parms, dmg, by) && by && (by == eb.PC() || (ours && (by == ours || eb.ControllerOf(ours) == by)))) pc.NoteHitLow(pawn, id, h);
    }
#endif
    if ((!dropped || killedHere || atFloor) && !squad && rs && rs->hitDamage && parms && id && pc.IsAuthorityPawn(pawn) && !pc.ReportsHeld()) {
        float dmg = 0.0f;
        UObject* inst = nullptr;
        APawn* mine = PortSquad::Get().PossessedPawn();
        if (rs->hitDamage(parms, dmg, inst) && std::isfinite(dmg) && dmg > 0.0f && inst &&
            (inst == eb.PC() || (mine && (inst == mine || eb.ControllerOf(mine) == inst)))) {
            DamageReportPacket r{};
            r.playerIndex = NetManager::Get().MySlot();
            r.victimNetID = id;
            r.shieldDamage = std::min(dmg, std::max(0.0f, s));
            r.healthDamage = dmg - r.shieldDamage;
            r.lethal = killedHere ? 1 : 0;
            NetManager::Get().SendToHost(CH_COMBAT, r, true);
            ++m_stats.copyHitsReported;
            char t[64];
            snprintf(t, sizeof(t), "its damage %.0f reported", dmg);
            reported = t;
        }
    }
    const uint32_t n = m_stats.copyHits;
    if (n > static_cast<uint32_t>(kLogFirst) && n % 25 != 0) return;
    std::string what;
    if (rs && rs->describe && parms) rs->describe(parms, what);
    char b[160];
    snprintf(b, sizeof(b), "health %.1f -> %.1f, shields %.1f -> %.1f", before.health, h, before.shields, s);
    Log("PortReact: a hit on " + eb.NameWithNumber(pawn) + " here (" + (id ? "the host's id " + std::to_string(id) : std::string("not one of the host's pawns")) +
        (pc.IsAuthorityPawn(pawn) ? "" : ", not host-authoritative") + (what.empty() ? "" : ", " + what) + "): " + b +
        (dropped ? (reported.empty() ? std::string() : " (" + reported + (killedHere ? ", lethal: it died here first)" : ", at the floor)")) : squad ? " (no drop: one of the squad, not reported)" : reported.empty() ? " (no drop: nothing to report)" : " (no drop: " + reported + ")") + " (hits on copies " + std::to_string(n) +
        ", with a drop " + std::to_string(m_stats.copyHitsDropped) + ", reported by damage " + std::to_string(m_stats.copyHitsReported) + ")");
}

// A client's hit arrives as a damage report, applied as health (PortCombat), so no TakeDamage runs here: start the game's
// own reaction with the reported damage, pushed from that player's squadmate. The reporter's copy reacted to its own hit.
void PortReact::OnReportedHit(APawn* victim, APawn* from, float damage, uint8_t reporterSlot) {
    const PortGame::ReactSupport* rs = PortGame::GetReactSupport();
    if (!rs || !rs->apply || !victim || damage <= 0.0f) return;
    EngineBridge& eb = EngineBridge::Get();
    if (rs->pending(victim)) return;                     // one is already waiting to play
    const double now = EngineBridge::NowMs();
    auto last = std::find_if(m_lastSent.begin(), m_lastSent.end(), [&](const LastSent& ls) { return ls.pawn == victim; });
    if (last != m_lastSent.end() && now - last->ms < kSendGapMs) return;
    FVector push{ 0, 0, 0 };
    if (from && eb.IsLiveObject(from)) { const FVector d = eb.Location(victim) - eb.Location(from); push = FVector{ d.X, d.Y, 0.0f }; }
    std::string what;
    const bool ok = rs->apply(victim, damage, push, what);
    ++m_stats.reported;
    if (m_stats.reported <= static_cast<uint32_t>(kLogFirst) || m_stats.reported % 25 == 0)
        Log("PortReact: Player " + std::to_string(reporterSlot + 1) + "'s hit on " + eb.NameWithNumber(victim) + ": " +
            (ok ? "reacts here (" : "no reaction here (") + what + ")");
    if (!ok || rs->pollHost) return;                     // v0.19.73: the poll sends it (to the reporter too; its copy refuses a repeat)
    uint8_t code = 0;
    std::string read;
    if (!rs->read(victim, nullptr, code, read)) return;
    if (last == m_lastSent.end()) m_lastSent.push_back({ victim, now }); else last->ms = now;
    if (NetManager::Get().ConnectedClientCount() > 1) Send(victim, code, read, reporterSlot);
}

// ---- Client ---------------------------------------------------------------------------------------------------------

void PortReact::Handle(const EnemyReactionPacket& p) {
    EngineBridge& eb = EngineBridge::Get();
    APawn* copy = PortCombat::Get().PawnByNetId(p.netID);
    const bool log = m_stats.played + m_stats.refused < static_cast<uint32_t>(kLogFirst) || (m_stats.played + m_stats.refused) % 25 == 0;
    if (!copy || !eb.IsLiveObject(copy)) {
        ++m_stats.refused;
        if (log) Log("PortReact: a hit reaction for id " + std::to_string(p.netID) + ": no pawn of ours has it");
        return;
    }
    if (copy == PortSquad::Get().PossessedPawn() || copy == eb.PlayerPawn()) return;
    Play(copy, p.action, "the host's");
}

void PortReact::Play(APawn* copy, uint8_t code, const char* why) {
    const PortGame::ReactSupport* rs = PortGame::GetReactSupport();
    EngineBridge& eb = EngineBridge::Get();
    const bool log = m_stats.played + m_stats.refused < static_cast<uint32_t>(kLogFirst) || (m_stats.played + m_stats.refused) % 25 == 0;
    if (!rs) { ++m_stats.refused; if (log) Log("PortReact: this game plays no hit reactions"); return; }
    // an earlier reaction still watched on this copy: taken if its flag is down now, else this one replaces it before its anim
    // tree read it (counted apart from "not taken")
    for (size_t i = 0; i < m_watch.size();) {
        if (m_watch[i].copy != copy) { ++i; continue; }
        if (rs->pending(copy)) ++m_stats.replaced; else ++m_stats.taken;
        m_watch.erase(m_watch.begin() + static_cast<long>(i));
    }
    std::string what;
    if (!rs->play(copy, code, what)) {
        ++m_stats.refused;
        if (log) Log("PortReact: " + eb.NameWithNumber(copy) + ": " + why + " hit reaction not played (" + what + ")");
        return;
    }
    ++m_stats.played;
    if (log) Log("PortReact: " + eb.NameWithNumber(copy) + " plays " + why + " hit reaction (" + what + ", played " + std::to_string(m_stats.played) + ")");
    if (rs->watchTaken && m_watch.size() < 32) m_watch.push_back({ copy, EngineBridge::NowMs() + kWatchMs, code });
}

// cooptest react                       : counts
// cooptest react <tag|name> [code]     : play a reaction on that pawn here (default: a full-size hit from our Shepard's side)
void PortReact::Probe(const std::string& args) {
    EngineBridge& eb = EngineBridge::Get();
    std::istringstream in(args);
    std::string who;
    int code = -1;
    in >> who >> code;
    if (who.empty()) {
        Log("PortReact: support " + std::string(PortGame::GetReactSupport() ? "yes" : "no") + ", name " + (m_resolved ? "resolved" : "not resolved") +
            ", armed " + (PortHooks::g_reactArmed.load() ? "yes" : "no") + "; host: polled " + std::to_string(m_stats.polled) + ", hits " + std::to_string(m_stats.hits) + ", reported hits " +
            std::to_string(m_stats.reported) + ", sent " +
            std::to_string(m_stats.sent) + "; client: played " + std::to_string(m_stats.played) + ", refused " + std::to_string(m_stats.refused) +
            ", taken " + std::to_string(m_stats.taken) + ", not taken " + std::to_string(m_stats.notTaken) +
            ", replaced before read " + std::to_string(m_stats.replaced) + ", hits on copies " + std::to_string(m_stats.copyHits) +
            " (with a drop " + std::to_string(m_stats.copyHitsDropped) + ")");
        return;
    }
    const std::string want = Lower(who);
    APawn* pawn = nullptr;
    for (APawn* p : eb.CollectPawns())
        if (Lower(eb.FNameToString(eb.TagOf(p))) == want || Lower(eb.NameWithNumber(p)) == want) { pawn = p; break; }
    if (!pawn) { Log("PortReact: probe: no pawn tagged or named " + who); return; }
    if (code < 0 || code > 255) {
        // from our Shepard toward the pawn (the push of a shot fired from there), full size
        const FVector d = eb.Location(pawn) - eb.Location(eb.PlayerPawn());
        double yaw = std::atan2(static_cast<double>(d.Y), static_cast<double>(d.X));
        if (yaw < 0) yaw += 2.0 * 3.14159265358979;
        code = (static_cast<int>(std::lround(yaw / (2.0 * 3.14159265358979) * 32.0)) & 31) | (7 << 5);   // size 7/7
    }
    Play(pawn, static_cast<uint8_t>(code), "the probe's");
}

} // namespace ME3Coop
