// HostJoin: see the header.
#include "HostJoin.hpp"

#include <algorithm>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <vector>

#include "Core/Log.hpp"
#include "Network/NetManager.hpp"
#include "Util/KeyNames.hpp"
#include "CombatSync.hpp"
#include "CutsceneWatch.hpp"
#include "Gamepad.hpp"
#include "GameState.hpp"
#include "PadCombos.hpp"
#include "PuppetFx.hpp"
#include "SdkLayout.hpp"
#include "SquadManager.hpp"
#include "WalkBodies.hpp"
#include "WorldSync.hpp"

namespace ME3Coop {
using namespace Sdk;

namespace {
constexpr double kCheckMs = 250.0;
constexpr double kHoldMs = 10000.0;        // the case must hold this long before the offer
constexpr double kActiveMs = 10000.0;      // our own last part in a fight
constexpr double kLoseMs = 1500.0;         // an offer goes once the case is over this long
constexpr double kFailMs = 4000.0;
constexpr float kFar = 1500.0f;            // from the host's Shepard
constexpr float kEnemyNearHost = 4000.0f;
constexpr float kCloser = 300.0f;          // so much nearer than when the wait began: we are on our way
constexpr size_t kMaxLines = 12;           // enemies looked at, the nearest first
constexpr double kLiftStartMs = 8000.0;    // v0.21.280: after the host's use; a client's own lift may start up to 5 s late
constexpr double kLiftOverMs = 60000.0;
constexpr float kLiftHeight = 400.0f;
constexpr float kOnLift = 300.0f;          // so near its floor: on it; and so near where we stood: still there
constexpr bool kPutBack = true;
constexpr bool kOffer = true;              // the join key after a lift
constexpr double kFallMs = 3000.0, kUnderMs = 2000.0, kRescueRetryMs = 1000.0;   // v0.21.284 (E388-1)
constexpr float kFallUnits = 1000.0f, kFallSpeed = 300.0f;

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

// Anything of the level under us, down to where the world ends. Whatever stops the box counts: rather no rescue than a wrong one
static bool FloorBelow(APawn* me, const FVector& at, float killZ) {
    Parms::ActorTrace t{};
    t.TraceStart = { at.X, at.Y, at.Z };
    t.TraceEnd = { at.X, at.Y, killZ };
    t.bTraceActors = 1;
    t.Extent = { 20.0f, 20.0f, 20.0f };
    return !EngineBridge::Get().Call(me, "Trace", "Actor", &t) || t.ReturnValue;
}

HostJoin& HostJoin::Get() { static HostJoin s; return s; }

void HostJoin::NoteHostLift(const std::string& path) {
    m_liftMs = EngineBridge::NowMs();
    m_liftPath = path;
    if (m_logs++ < 200) Log("HostJoin: the host used the lift " + path);
}

void HostJoin::OnSessionEnded() {
    m_offered = false;
    m_sinceMs = m_okMs = m_forcedUntilMs = m_failMs = m_activeMs = 0;
    m_liftMs = m_hostMovedMs = m_liftScanMs = m_fallMs = m_underMs = m_rescueMs = 0;
    m_lifts.clear();
    m_byLift = false;
    m_myHp = -1;
}

void HostJoin::Drop(const std::string& why) {
    if (m_offered && m_logs++ < 200) Log("HostJoin: the offer is gone: " + why);
    m_offered = false;
    m_sinceMs = 0;
}

void HostJoin::Tick() {
    NetManager& net = NetManager::Get();
    EngineBridge& eb = EngineBridge::Get();
    if (eb.WorldEpoch() != m_epoch) { m_epoch = eb.WorldEpoch(); Drop("a new world"); OnSessionEnded(); }
    const CoopSettings& c = GameState::Get().Settings();
    const bool down = Gamepad::KeyDown(c.keyHubAccept.load()) || PadCombo::Down(PadCombo::kUp);
    const bool pressed = down && !m_keyDown;
    m_keyDown = down;
    if (net.IsHost() && eb.InGame() && eb.InMission() && eb.WorldSettled()) { HostTick(EngineBridge::NowMs()); return; }   // v0.21.281
    if (!net.IsClient() || !net.IsHandshaken() || !eb.InGame() || !eb.InMission() || !eb.WorldSettled()) { Drop("no mission"); return; }
    const double now = EngineBridge::NowMs();

    SquadManager& sq = SquadManager::Get();
    CombatSync& combat = CombatSync::Get();
    const PlayerVitalsEntry& mine = sq.MyVitals();
    const float my = std::max(0.0f, mine.health) + std::max(0.0f, mine.shields);
    const uint64_t reports = combat.GetStats().reportsSent;
    if ((m_myHp >= 0 && my < m_myHp - 1.0f) || reports != m_reports || combat.LastPowerResult() != m_cast) m_activeMs = now;
    m_myHp = my;
    m_reports = reports;
    m_cast = combat.LastPowerResult();

    if (now - m_checkMs >= kCheckMs) {
        m_checkMs = now;
        APawn* me = sq.PossessedPawn();
        APawn* host = sq.LocalShepard();
        std::string why;
        const bool forced = now < m_forcedUntilMs;
        LiftTick(me, host, now);
        FallTick(me, host, now);
        const bool lift = kOffer && me && host && me != host && LeftByLift(me, host, now, why);
        if (me && host && me != host && (forced || lift || ShutOut(me, host, now, why))) {
            m_byLift = lift;
            const float d = (eb.Location(me) - eb.Location(host)).Size();
            if (m_sinceMs <= 0 || (!m_offered && d < m_startDist - kCloser)) { m_sinceMs = now; m_startDist = d; }
            m_okMs = now;
            if (!m_offered && (forced || now - m_sinceMs >= kHoldMs)) {
                m_offered = true;
                if (m_logs++ < 200) Log("HostJoin: offered: the host " + (lift ? "left on the lift " + m_liftPath + " without us and is " : std::string("fights ")) + std::to_string(static_cast<int>(d)) + " units from us" + (lift ? "" : ", out of our reach"));
            }
        } else {
            if (!me || !host) why = "no squadmate of ours, or no host's Shepard here";
            if (!m_offered) m_sinceMs = 0;
            else if (now - m_okMs >= kLoseMs) Drop(why);
        }
        m_why = why;
    }
    if (pressed && m_offered && !GameState::Get().chatOpen.load() && !GameState::Get().overlayVisible.load()) Press(KeyName(c.keyHubAccept.load()), now);
}

// What speaks against moving us at all. fallen: we are out of the world; the host may be down, and cover doesn't matter
bool HostJoin::NotNow(APawn* me, APawn* host, std::string& why, bool fallen) {
    EngineBridge& eb = EngineBridge::Get();
    SquadManager& sq = SquadManager::Get();
    auto yes = [&](const char* w) { why = w; return true; };
    if (eb.CurrentGameMode() > 0) return yes("a menu, talk or scene here");
    if (WorldSync::Get().HostInCinematic() || WorldSync::Get().LocalCinematic() || WorldSync::Get().RemoteDialogue().active) return yes("a scene");
    if (sq.ClientLent() || WalkBodies::Get().MissionWalk()) return yes("our squadmate isn't ours to move");
    if (!sq.HostSpecialSection().empty()) return yes("the host is in a special section");
    if (!eb.IsA(me, "BioPawn") || !eb.IsA(host, "BioPawn")) return yes("a vehicle");
    if (eb.IsDownOrDead(me) || sq.DownHere()) return yes("we are down");
    if (fallen) return false;
    if (sq.HostDowned() || sq.HostShepardDead()) return yes("the host is down");
    if (Field<UObject*>(me, BioPawn_CurrentLink) || Field<uint8_t>(me, BioPawn_CoverType) != 0) return yes("we are in cover");
    return false;
}

// v0.21.280 (E383-1): the host rode a one-way lift and we didn't
bool HostJoin::LeftByLift(APawn* me, APawn* host, double now, std::string& why) {
    if (m_liftMs <= 0) return false;
    EngineBridge& eb = EngineBridge::Get();
    const float hz = eb.Location(host).Z, apart = std::fabs(hz - eb.Location(me).Z);
    if (std::fabs(hz - m_hostZ) > 100.0f) { m_hostZ = hz; m_hostMovedMs = now; }
    if (now - m_liftMs < kLiftStartMs) { why = "the host's lift has just started"; return false; }
    if (apart <= kLiftHeight) {
        if (now - m_liftMs > kLiftOverMs) m_liftMs = 0;   // together again, or it was only pressed
        why = "the host is on our floor";
        return false;
    }
    if (!m_offered && now - m_hostMovedMs < 1000.0) { why = "the host's lift still moves"; return false; }
    return !NotNow(me, host, why);
}

// v0.21.280 (E383-1, E415-1): the platforms of this level's one-way lifts, as they move on our screen
void HostJoin::LiftTick(APawn* me, APawn* host, double now) {
    EngineBridge& eb = EngineBridge::Get();
    if (now - m_liftScanMs >= 5000.0) {
        m_liftScanMs = now;
        std::vector<KismetSync::LiftSpot> spots;
        KismetSync::Get().LiftSpotsHere(spots);
        for (const auto& s : spots)
            if (std::none_of(m_lifts.begin(), m_lifts.end(), [&](const LiftWatch& w) { return w.spot.platform == s.platform && w.spot.path == s.path; })) {
                LiftWatch w;
                w.spot = s;
                m_lifts.push_back(w);
            }
    }
    m_lifts.erase(std::remove_if(m_lifts.begin(), m_lifts.end(), [&](const LiftWatch& w) { return !eb.IsLiveObject(w.spot.platform) || eb.IsPendingKill(w.spot.platform); }), m_lifts.end());
    const bool isHost = NetManager::Get().IsHost();   // then both are our own Shepard
    if (!me || !host || (!isHost && me == host)) { for (auto& w : m_lifts) w.aboard = false; return; }
    const FVector mine = eb.Location(me), his = eb.Location(host);
    for (auto& w : m_lifts) {
        const FVector at = eb.Location(static_cast<AActor*>(w.spot.platform));
        if (!w.seen) { w.seen = true; w.last = w.rest = at; w.stillMs = now; continue; }
        const bool still = (at - w.last).Size() < 2.0f;
        w.last = at;
        if (!still) { w.moving = true; w.stillMs = now; continue; }
        if (w.moving) {
            if (now - w.stillMs < 1000.0) continue;
            w.moving = false;
            w.by = at - w.rest;
            w.rest = at;
            w.refused = false;
            w.untilMs = std::fabs(w.by.Z) > kLiftHeight ? now + 20000.0 : 0;
        }
        if (w.untilMs > 0) {                          // it has gone; who was aboard and stayed below goes onto the same place of the platform, once
            const float fx = his.X - at.X, fy = his.Y - at.Y;
            const bool hostOn = std::fabs(his.Z - at.Z) < kOnLift && std::sqrt(fx * fx + fy * fy) < 1500.0f;   // a platform's origin can be its corner
            const FVector place = w.mine + w.by;      // our own place, on the platform as it stands now
            const float px = mine.X - place.X, py = mine.Y - place.Y;
            const bool under = w.aboard && place.Z - mine.Z > 100.0f && std::sqrt(px * px + py * py) < kOnLift;   // v0.21.282: taken along, but stuck below its floor
            const bool left = w.aboard && ((mine - w.mine).Size() < kOnLift || under);
            if (now > w.untilMs) {
                w.untilMs = 0;
                Log("HostJoin: the lift " + w.spot.path + " went " + std::to_string(static_cast<int>(w.by.Z)) + " units; " +
                    (left ? hostOn ? "we are still below: NOT moved" : "Shepard isn't on it, nor are we" : "not with us"));
                continue;
            }
            if (!isHost && !hostOn) continue;
            if (!left) {
                w.untilMs = 0;
                if (!isHost) {
                    NoteHostLift(w.spot.path);
                    if (w.aboard && std::fabs(mine.Z - place.Z) < kLiftHeight) m_liftMs = now - (kLiftOverMs - 10000.0);   // v0.21.284: together, so soon over
                }
                Log("HostJoin: the lift " + w.spot.path + " went " + std::to_string(static_cast<int>(w.by.Z)) + " units" + (isHost ? "" : " with the host") + "; we were " +
                    (w.aboard ? "aboard and came along" : "not aboard"));
                continue;
            }
            std::string why;
            if (!kPutBack || (isHost ? eb.CurrentGameMode() > 0 || WorldSync::Get().LocalCinematic() || !eb.IsA(me, "BioPawn") || eb.IsDownOrDead(me) : NotNow(me, host, why)) ||
                CutsceneWatch::Get().PlayingHolding(me)) continue;
            Parms::SetLocation loc{ { w.mine.X + w.by.X, w.mine.Y + w.by.Y, w.mine.Z + w.by.Z + 15.0f }, 0, 0 };
            eb.Call(me, "SetLocation", "Actor", &loc);
            bool ok = loc.ReturnValue != 0;
            std::string how = "its own place on it";
            if (!ok && !isHost) ok = SquadManager::PutBeside(me, his, eb.Rotation(host).Yaw, how, true);
            if (!ok) {                                // somebody stands there: tried again until the time is up
                if (!w.refused) Log("HostJoin: our " + eb.NameWithNumber(me) + " was left below by the lift " + w.spot.path + "; no room on it yet");
                w.refused = true;
                continue;
            }
            Field<FVector>(me, Actor_Velocity) = FVector();
            Parms::SetPhysics ph{ PHYS_Falling, {} };   // lands on the platform
            eb.Call(me, "SetPhysics", "Actor", &ph);
            w.untilMs = m_liftMs = 0;
            Log("HostJoin: the lift " + w.spot.path + " went " + std::to_string(static_cast<int>(w.by.Z)) + " units; we were aboard and are now " + std::to_string(static_cast<int>(place.Z - mine.Z)) + " units below our place on it: our " +
                eb.NameWithNumber(me) + " was left below by the lift: put onto it, " + how);
            continue;
        }
        w.rest = at;
        w.aboard = false;
        if (w.spot.box) w.aboard = mine.X > w.spot.lo.X && mine.X < w.spot.hi.X && mine.Y > w.spot.lo.Y && mine.Y < w.spot.hi.Y && mine.Z > w.spot.lo.Z && mine.Z < w.spot.hi.Z;
        UObject* base = me;
        for (int i = 0; !w.aboard && i < 8; ++i) {
            base = Field<UObject*>(base, Actor_Base);
            if (!base || !eb.IsLiveObject(base)) break;
            w.aboard = base == w.spot.platform;
        }
        w.mine = mine;
    }
}

// v0.21.281 (E440-1): the host's own Shepard can be left below too
void HostJoin::HostTick(double now) {
    if (now - m_checkMs < kCheckMs) return;
    m_checkMs = now;
    APawn* me = EngineBridge::Get().PlayerPawn();
    LiftTick(me, me, now);
}

// v0.21.284 (E388-1): out of the world: back beside the host by ourselves
void HostJoin::FallTick(APawn* me, APawn* host, double now) {
    EngineBridge& eb = EngineBridge::Get();
    std::string why;
    UObject* wi = eb.WorldInfo();
    if (!me || !host || me == host || !wi || NotNow(me, host, why, true) || CutsceneWatch::Get().PlayingHolding(me)) { m_fallMs = m_underMs = 0; return; }
    const FVector at = eb.Location(me);
    const float killZ = Field<float>(wi, ZoneInfo_KillZ);
    const uint8_t phys = Field<uint8_t>(me, Actor_Physics);
    if (at.Z >= killZ || phys == PHYS_Interpolating) m_underMs = 0;
    else if (m_underMs <= 0) m_underMs = now;
    if (phys != PHYS_Falling || eb.Velocity(me).Z > -kFallSpeed || Field<int32_t>(me, BioPawn_CurrentCustomAction) != 0) m_fallMs = 0;
    else if (m_fallMs <= 0) { m_fallMs = now; m_fallZ = at.Z; }
    const bool under = m_underMs > 0 && now - m_underMs >= kUnderMs;
    const bool falls = !under && m_fallMs > 0 && now - m_fallMs >= kFallMs && m_fallZ - at.Z >= kFallUnits;
    if ((!under && !falls) || now - m_rescueMs < kRescueRetryMs) return;
    m_rescueMs = now;
    if (falls && FloorBelow(me, at, killZ)) return;
    std::string how;
    const bool ok = SquadManager::PutBeside(me, eb.Location(host), eb.Rotation(host).Yaw, how, true);
    if (ok) {
        Field<FVector>(me, Actor_Velocity) = FVector();
        Parms::SetPhysics ph{ PHYS_Falling, {} };   // lands on the floor under it
        eb.Call(me, "SetPhysics", "Actor", &ph);
        m_fallMs = m_underMs = 0;
        GameState::Get().SetStatus("You fell out of the world and are back beside the host.");
    }
    if (ok || m_fallLogs++ < 60) {
        char b[160];
        snprintf(b, sizeof b, " out of the world at (%.0f, %.0f, %.0f), %s (KillZ %.0f, physics %u): beside the host: ", at.X, at.Y, at.Z,
                 under ? "under its end" : "falling with nothing below", killZ, static_cast<unsigned>(phys));
        Log("HostJoin: our " + eb.NameWithNumber(me) + b + how);
    }
}

bool HostJoin::ShutOut(APawn* me, APawn* host, double now, std::string& why) {
    EngineBridge& eb = EngineBridge::Get();
    SquadManager& sq = SquadManager::Get();
    auto no = [&](const char* w) { why = w; return false; };
    if (NotNow(me, host, why)) return false;
    if (!sq.HostFightsHere()) return no("the host isn't in a fight here");
    if (now - std::max(m_activeMs, PuppetFx::Get().LastOwnShotMs()) < kActiveMs) return no("we are fighting ourselves");
    const FVector mine = eb.Location(me), his = eb.Location(host);
    if ((mine - his).Size() <= kFar) return no("the host is near");
    std::vector<std::pair<float, FVector>> foes;
    bool nearHost = false;
    for (const FVector& at : CombatSync::Get().LivingHostiles()) {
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

void HostJoin::Press(const std::string& how, double now) {
    if (now - m_pressMs < 500.0) return;
    m_pressMs = now;
    EngineBridge& eb = EngineBridge::Get();
    APawn* me = SquadManager::Get().PossessedPawn();
    APawn* host = SquadManager::Get().LocalShepard();
    if (!me || !host || me == host || eb.IsDownOrDead(me)) { Log("HostJoin: pressed, but there is no squadmate of ours up, or no host's Shepard here"); return; }
    const FVector at = eb.Location(host);
    const float d = (eb.Location(me) - at).Size();
    std::string what;
    const bool ok = SquadManager::PutBeside(me, at, eb.Rotation(host).Yaw, what, true);
    if (ok) Field<FVector>(me, Actor_Velocity) = FVector();
    Log("HostJoin: " + how + " pressed: " + eb.NameWithNumber(me) + " to the host's Shepard, " + std::to_string(static_cast<int>(d)) + " units away: " + what);
    if (ok) {
        m_forcedUntilMs = m_failMs = 0;
        m_offered = false;
        m_sinceMs = 0;
        m_liftMs = 0;
        GameState::Get().SetStatus("You joined the host.");
    } else m_failMs = now;
}

void HostJoin::FillSnapshot(GameSnapshot& s) const {
    s.rejoinLine.clear();
    if (!m_offered) return;
    s.rejoinLine = m_failMs > 0 && EngineBridge::NowMs() - m_failMs < kFailMs ? "There is no room beside the host right now. Try again in a moment."
                                                                            : m_byLift ? "The host took the lift without you." : "The host is in a fight you can't reach.";
    s.rejoinKey = KeyName(GameState::Get().Settings().keyHubAccept.load()) + " / Back+Up";
}

void HostJoin::Probe(const std::string& args) {
    const double now = EngineBridge::NowMs();
    if (!NetManager::Get().IsClient()) { Log("HostJoin: only on a client"); return; }
    if (args == "offer") { m_forcedUntilMs = now + 60000.0; Log("HostJoin: offered for 60 s, whatever the case (probe)"); return; }
    if (args.rfind("drop", 0) == 0) {            // E388-1: us through the floor, as a lift that lets us go does
        EngineBridge& eb = EngineBridge::Get();
        APawn* me = SquadManager::Get().PossessedPawn();
        if (!me) { Log("HostJoin: drop: no squadmate of ours"); return; }
        const float units = args.size() > 5 ? std::max(50.0f, static_cast<float>(std::atof(args.c_str() + 5))) : 600.0f;
        const FVector at = eb.Location(me);
        uint32_t& flags = Field<uint32_t>(me, Actor_Flags260);
        const uint32_t keep = flags & (Actor_bCollideWorld | Actor_bCollideActors);
        flags &= ~(Actor_bCollideWorld | Actor_bCollideActors);
        Parms::SetLocation loc{ { at.X, at.Y, at.Z - units }, 0, 0 };
        eb.Call(me, "SetLocation", "Actor", &loc);
        flags = (flags & ~(Actor_bCollideWorld | Actor_bCollideActors)) | keep;
        Parms::SetPhysics ph{ PHYS_Falling, {} };
        eb.Call(me, "SetPhysics", "Actor", &ph);
        Log("HostJoin: drop: our " + eb.NameWithNumber(me) + " " + std::to_string(static_cast<int>(units)) + " units down: " + (loc.ReturnValue ? "OK" : "REFUSED"));
        return;
    }
    if (args == "press") { if (m_offered) Press("probe", now); else Log("HostJoin: nothing is offered: " + m_why); return; }
    Log(std::string("HostJoin: ") + (m_offered ? "offered" : m_sinceMs > 0 ? "waiting, " + std::to_string(static_cast<int>((now - m_sinceMs) / 1000.0)) + " of 10 s" : "not offered: " + m_why));
}

} // namespace ME3Coop
