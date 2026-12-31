// PortRejoin: see the header.
#include "PortRejoin.hpp"

#include <algorithm>
#include <cmath>
#include <vector>

#include "Core/Log.hpp"
#include "Network/NetManager.hpp"
#include "Util/KeyNames.hpp"
#include "GameState.hpp"
#include "Gamepad.hpp"
#include "PortCombat.hpp"
#include "PortFx.hpp"
#include "PortGame.hpp"
#include "PortPad.hpp"
#include "PortRevive.hpp"
#include "PortScenes.hpp"
#include "PortSquad.hpp"
#include "SdkLayout.hpp"

namespace ME3Coop {
using namespace Sdk;

namespace {
constexpr double kCheckMs = 250.0;
constexpr double kHoldMs = 10000.0;        // the case must hold this long before the offer
constexpr double kFightMs = 10000.0;       // a fight's last sign, and our own last part in one
constexpr double kLoseMs = 1500.0;         // an offer goes once the case is over this long
constexpr float kFar = 1500.0f;            // from the host's Shepard
constexpr float kEnemyNearHost = 4000.0f;
constexpr float kCloser = 300.0f;          // so much nearer than when the wait began: we are on our way
constexpr size_t kMaxLines = 12;           // enemies looked at, the nearest first

// Something of the level (a wall, a closed door) stands between the two; pawns don't count
bool Blocked(APawn* me, const FVector& from, const FVector& to) {
    Parms::ActorTrace t{};
    t.TraceStart = { from.X, from.Y, from.Z + 50.0f };
    t.TraceEnd = { to.X, to.Y, to.Z + 50.0f };
    t.bTraceActors = 1;
    if (!EngineBridge::Get().Call(me, "Trace", "Actor", &t)) return false;
    UObject* hit = static_cast<UObject*>(t.ReturnValue);
    return hit && !EngineBridge::Get().IsA(hit, "Pawn");
}
}

PortRejoin& PortRejoin::Get() { static PortRejoin s; return s; }

void PortRejoin::OnSessionEnded() {
    m_offered = false;
    m_sinceMs = m_okMs = m_forcedUntilMs = m_failMs = m_hostHurtMs = m_activeMs = 0;
    m_hostHp = m_myHp = -1;
    m_fail.clear();
}

void PortRejoin::Drop(const std::string& why) {
    if (m_offered && m_logs++ < 200) Log("PortRejoin: the offer is gone: " + why);
    m_offered = false;
    m_sinceMs = 0;
}

void PortRejoin::Tick() {
    NetManager& net = NetManager::Get();
    EngineBridge& eb = EngineBridge::Get();
    if (eb.WorldEpoch() != m_epoch) { m_epoch = eb.WorldEpoch(); Drop("a new world"); OnSessionEnded(); }
    const CoopSettings& c = GameState::Get().Settings();
    const bool down = Gamepad::KeyDown(c.keyHubAccept.load()) || PortPad::Down(PortPad::kUp);
    const bool pressed = down && !m_keyDown;
    m_keyDown = down;
    if (!net.IsClient() || !net.IsHandshaken() || !eb.InGame() || !eb.InMission() || !eb.WorldSettled()) { Drop("no mission"); return; }
    const double now = EngineBridge::NowMs();

    PortSquad& sq = PortSquad::Get();
    if (const PlayerVitalsEntry* v = sq.HostVitals()) {
        const float hp = std::max(0.0f, v->health) + std::max(0.0f, v->shields);
        if (m_hostHp >= 0 && hp < m_hostHp - 1.0f) m_hostHurtMs = now;
        m_hostHp = hp;
    }
    const PlayerVitalsEntry& mine = sq.MyVitals();
    const float my = std::max(0.0f, mine.health) + std::max(0.0f, mine.shields);
    const uint32_t reports = PortCombat::Get().GetStats().reportsSent;
    if ((m_myHp >= 0 && my < m_myHp - 1.0f) || reports != m_reports || PortCombat::Get().LastPowerResult() != m_cast) m_activeMs = now;
    m_myHp = my;
    m_reports = reports;
    m_cast = PortCombat::Get().LastPowerResult();

    if (now - m_checkMs >= kCheckMs) {
        m_checkMs = now;
        APawn* me = sq.PossessedPawn();
        APawn* host = sq.LocalShepard();
        std::string why;
        const bool forced = now < m_forcedUntilMs;
        if (me && host && me != host && (forced || ShutOut(me, host, now, why))) {
            const float d = (eb.Location(me) - eb.Location(host)).Size();
            if (m_sinceMs <= 0 || (!m_offered && d < m_startDist - kCloser)) { m_sinceMs = now; m_startDist = d; }
            m_okMs = now;
            if (!m_offered && (forced || now - m_sinceMs >= kHoldMs)) {
                m_offered = true;
                if (m_logs++ < 200) Log("PortRejoin: offered: the host fights " + std::to_string(static_cast<int>(d)) + " units from us, out of our reach");
            }
        } else {
            if (!me || !host) why = "no squadmate of ours, or no host's Shepard here";
            if (!m_offered) m_sinceMs = 0;
            else if (now - m_okMs >= kLoseMs) Drop(why);
        }
        m_why = why;
    }
    if (pressed && m_offered && !GameState::Get().chatOpen.load() && !GameState::Get().overlayVisible.load()) Press(KeyName(c.keyHubAccept.load()).c_str(), now);
}

bool PortRejoin::ShutOut(APawn* me, APawn* host, double now, std::string& why) {
    EngineBridge& eb = EngineBridge::Get();
    PortSquad& sq = PortSquad::Get();
    auto no = [&](const char* w) { why = w; return false; };
    if (eb.CurrentGameMode() != 0) return no("a menu, talk or scene here");
    if (sq.HostInCinematic() || PortScenes::Get().HubWatching()) return no("a scene");
    if (sq.HostSpecialMode() != 0 || sq.HostPlaysJoker()) return no("the host is in a special section");
    if (!eb.IsA(me, "BioPawn") || !eb.IsA(host, "BioPawn")) return no("a vehicle");
    if (eb.IsDownOrDead(me) || sq.MyDownSeen()) return no("we are down");   // v0.21.419 (E4682-1): on a client our own body never dies, the host's vitals say it
    if (PortRevive::Get().HostDownSeen()) return no("the host is down");
    if (now - std::max(m_hostHurtMs, PortFx::Get().LastEnemyFireMs()) > kFightMs) return no("no sign of a fight at the host");
    if (now - std::max(m_activeMs, PortFx::Get().LastOwnShotMs()) < kFightMs) return no("we are fighting ourselves");
    if (const PortGame::CoverSupport* cs = PortGame::GetCoverSupport(); cs && cs->flags && (cs->flags(me) & MovementFlags::InCover)) return no("we are in cover");
    const FVector mine = eb.Location(me), his = eb.Location(host);
    if ((mine - his).Size() <= kFar) return no("the host is near");
    std::vector<std::pair<float, FVector>> foes;
    bool nearHost = false;
    for (APawn* p : PortCombat::Get().LivingHostiles()) {
        const FVector at = eb.Location(p);
        nearHost = nearHost || (at - his).Size() <= kEnemyNearHost;
        foes.push_back({ (at - mine).Size(), at });
    }
    if (!nearHost) return no("no enemy near the host");
    if (!Blocked(me, mine, his)) return no("a clear line to the host");
    std::sort(foes.begin(), foes.end(), [](const auto& a, const auto& b) { return a.first < b.first; });
    for (size_t i = 0; i < foes.size() && i < kMaxLines; ++i)
        if (!Blocked(me, mine, foes[i].second)) return no("a clear line to an enemy");
    return true;
}

// Spots around the host's Shepard, behind him first: nothing of the level between him and it, and a floor at about his height
bool PortRejoin::Place(APawn* me, APawn* host, std::string& how) {
    EngineBridge& eb = EngineBridge::Get();
    const PortGame::SoloSupport* su = PortGame::GetSoloSupport();
    if (!su || !su->halfHeight) { how = "this game has no way to place us"; return false; }
    const FVector at = eb.Location(host);
    if (std::fabs(at.X) < 300.0f && std::fabs(at.Y) < 300.0f && std::fabs(at.Z) < 300.0f) { how = "the host's Shepard isn't in place here"; return false; }
    const float hh = su->halfHeight(me);
    const double a = eb.Rotation(host).Yaw * (3.14159265358979 / 32768.0);
    static const float kSpots[][2] = { { -150, 0 }, { -120, 110 }, { -120, -110 }, { 0, 150 }, { 0, -150 }, { -80, 0 }, { 0, 80 }, { 0, -80 }, { -250, 0 }, { 0, 250 }, { 0, -250 }, { 150, 0 } };
    int tried = 0;
    for (const auto& k : kSpots) {
        const FVector c(at.X + static_cast<float>(std::cos(a) * k[0] - std::sin(a) * k[1]), at.Y + static_cast<float>(std::sin(a) * k[0] + std::cos(a) * k[1]), at.Z);
        Parms::ActorTrace line{};
        line.TraceStart = { at.X, at.Y, at.Z };
        line.TraceEnd = { c.X, c.Y, c.Z };
        line.bTraceActors = 1;
        if (!eb.Call(host, "Trace", "Actor", &line) || line.ReturnValue) continue;
        Parms::ActorTrace f{};
        f.TraceStart = { c.X, c.Y, c.Z + 20.0f };
        f.TraceEnd = { c.X, c.Y, c.Z - 250.0f };
        f.Extent = { 15.0f, 15.0f, 15.0f };
        if (!eb.Call(host, "Trace", "Actor", &f) || !f.ReturnValue || f.HitLocation.Z > c.Z + 19.0f) continue;
        const float z = f.HitLocation.Z - 15.0f;
        if (std::fabs(z + hh - at.Z) > 120.0f) continue;
        ++tried;
        Parms::SetLocation loc{ { c.X, c.Y, z + hh + 2.0f }, 0 };
        if (!eb.Call(me, "SetLocation", "Actor", &loc) || !loc.ReturnValue) continue;
        Field<FVector>(me, Actor_Velocity) = FVector();
        how = "spot " + std::to_string(tried);
        return true;
    }
    how = tried ? "refused at " + std::to_string(tried) + " spots" : std::string("no spot with a floor and a clear way beside him here");
    return false;
}

void PortRejoin::Press(const char* how, double now) {
    if (now - m_pressMs < 500.0) return;
    m_pressMs = now;
    EngineBridge& eb = EngineBridge::Get();
    APawn* me = PortSquad::Get().PossessedPawn();
    APawn* host = PortSquad::Get().LocalShepard();
    if (!me || !host || me == host || eb.IsDownOrDead(me) || PortSquad::Get().MyDownSeen()) { Log("PortRejoin: pressed, but there is no squadmate of ours up, or no host's Shepard here"); return; }
    const float d = (eb.Location(me) - eb.Location(host)).Size();
    std::string what;
    const bool ok = Place(me, host, what);
    Log("PortRejoin: " + std::string(how) + " pressed: " + eb.NameWithNumber(me) + " to the host's Shepard, " + std::to_string(static_cast<int>(d)) + " units away: " +
        (ok ? "OK, " : "NOT placed: ") + what);
    if (ok) {
        m_forcedUntilMs = 0;
        m_offered = false;
        m_sinceMs = 0;
        m_fail.clear();
        GameState::Get().SetStatus("You joined the host.");
    } else {
        m_fail = "There is no room beside the host right now. Try again in a moment.";
        m_failMs = now;
    }
}

void PortRejoin::FillSnapshot(GameSnapshot& s) const {
    s.rejoinLine.clear();
    if (!m_offered) return;
    s.rejoinLine = !m_fail.empty() && EngineBridge::NowMs() - m_failMs < 4000.0 ? m_fail : "The host is in a fight you can't reach.";
    s.rejoinKey = KeyName(GameState::Get().Settings().keyHubAccept.load()) + " / Back+Up";
}

void PortRejoin::Probe(const std::string& args) {
    const double now = EngineBridge::NowMs();
    if (!NetManager::Get().IsClient()) { Log("PortRejoin: only on a client"); return; }
    if (args == "offer") { m_forcedUntilMs = now + 60000.0; Log("PortRejoin: offered for 60 s, whatever the case (probe)"); return; }
    if (args == "press") { if (m_offered) Press("probe", now); else Log("PortRejoin: nothing is offered: " + m_why); return; }
    Log(std::string("PortRejoin: ") + (m_offered ? "offered" : m_sinceMs > 0 ? "waiting, " + std::to_string(static_cast<int>((now - m_sinceMs) / 1000.0)) + " of 10 s" : "not offered: " + m_why));
}

} // namespace ME3Coop
