#include "PortFx.hpp"

#include <algorithm>
#include <cmath>
#include <cstdio>
#include <cstring>
#include <vector>

#include "Core/Log.hpp"
#include "Network/NetManager.hpp"
#include "GameState.hpp"
#include "PortCombat.hpp"
#include "PortGame.hpp"
#include "PortSquad.hpp"

namespace ME3Coop {
namespace {
struct EnemyFireCounts {
    int packets = 0, entries = 0, shots = 0, replayed = 0, noPawn = 0, pawns = 0, noCount = 0; double sinceMs = 0;
    double lastPacketMs = 0;     // v0.21.298: a client's last enemy-fire packet
    std::string noCountWho;      // v0.21.298: host: up to 8 of the pawns whose held weapon gave no shot count (class, weapon, hidden)
    int noCountListed = 0;
#if ME_GAME == 1
    std::unordered_map<uint32_t, double> noCountAskMs;   // v0.21.300: per pawn, when we last asked whether it fights
    std::string noCountFight;    // hostile and shown with no weapon in hand: their fire (if any) isn't sent
#endif
};
EnemyFireCounts s_efc;

#if ME_GAME == 1
// v0.21.300 (me1-qa 003609: the no-count list held npch_ambushdrone_1/_3, hostile geth drones that own a ranged weapon item): whether
// such a pawn ever fights while its held weapon reads none; asked every 2 s per pawn
// next build (me1-qa 003613: the scripted drones read IsInCombat 0 in every sample while they fired): every hostile, living pawn that
// is shown counts, in combat or not; the ones the game says are in combat are marked
void NoteNoCountFight(APawn* pawn, uint32_t id, double now) {
    double& asked = s_efc.noCountAskMs[id];
    if (now - asked < 2000.0) return;
    asked = now;
    EngineBridge& eb = EngineBridge::Get();
    AController* c = eb.ControllerOf(pawn);
    APawn* me = PortSquad::Get().LocalShepard();
    if (!c || !me || s_efc.noCountFight.size() > 400) return;
    Sdk::Parms::IsInCombat ic{};
    const bool fights = eb.Call(c, "IsInCombat", "Controller", &ic) && ic.ReturnValue;
    if (eb.IsDead(pawn) || (Field<uint32_t>(pawn, Sdk::Actor_HiddenFlags) & Sdk::Actor_bHidden)) return;
    Sdk::Parms::IsHostile h{ pawn, 0 };
    if (!eb.Call(me, "IsHostile", "Pawn", &h) || !h.ReturnValue) return;
    const std::string n = eb.NameWithNumber(pawn) + " " + eb.FNameToString(eb.TagOf(pawn)) + (fights ? " (in combat)" : "");
    if (s_efc.noCountFight.find(n) == std::string::npos) s_efc.noCountFight += (s_efc.noCountFight.empty() ? "" : ", ") + n;
}
#endif
}

namespace PortGame {
static const HitFeelSupport*& HitFeelSlot() { static const HitFeelSupport* s = nullptr; return s; }
const HitFeelSupport* GetHitFeelSupport() { return HitFeelSlot(); }
void RegisterHitFeelSupport(const HitFeelSupport* support) { HitFeelSlot() = support; }
static const ShotSupport*& ShotSlot() { static const ShotSupport* s = nullptr; return s; }
const ShotSupport* GetShotSupport() { return ShotSlot(); }
void RegisterShotSupport(const ShotSupport* support) { ShotSlot() = support; }
}

using namespace Sdk;

// v0.21.374 (C2, LESSONS_other_mod_2026-12-26): where shots land against the pawns on this screen, so a moving target's miss on
// the other screen can be measured before the wire carries a target. Kinds: enemies' shots (against the party) and players' shots
// (against everyone else), each as sent and as shown here. Diagnostic only.
namespace {
constexpr float kLandAtUnits = 60.0f, kLandBesideUnits = 250.0f, kLandHeight = 130.0f;
enum LandKind { kLandEnemySent, kLandEnemyShown, kLandPlayerSent, kLandPlayerShown, kLandKinds };
struct LandCounts { int at = 0, beside = 0, elsewhere = 0; double firstMs = 0, lastMs = 0; };
LandCounts s_land[kLandKinds];

// The living, shown pawns a shot of that kind can be meant for
std::vector<APawn*> LandTargets(bool party) {
    EngineBridge& eb = EngineBridge::Get();
    std::vector<APawn*> out;
    for (APawn* t : eb.CollectPawns()) {
        if ((Field<uint32_t>(t, Actor_HiddenFlags) & Actor_bHidden) || PortGame::IsPartyPawn(t) != party || eb.IsDead(t)) continue;
        out.push_back(t);
    }
    return out;
}

void NoteLand(LandKind kind, const std::vector<APawn*>& targets, const APawn* shooter, const FVector& hit) {
    if (hit.SizeSquared() < 1.0f || targets.empty()) return;   // no hit point sent, or nobody to hit
    EngineBridge& eb = EngineBridge::Get();
    float best = 1.0e9f;
    for (APawn* t : targets) {
        if (t == shooter) continue;
        const FVector d = eb.Location(t) - hit;
        if (std::fabs(d.Z) > kLandHeight) continue;
        best = std::min(best, std::sqrt(d.X * d.X + d.Y * d.Y));
    }
    LandCounts& c = s_land[kind];
    c.lastMs = EngineBridge::NowMs();
    if (c.firstMs <= 0) c.firstMs = c.lastMs;
    if (best < kLandAtUnits) ++c.at;
    else if (best < kLandBesideUnits) ++c.beside;
    else ++c.elsewhere;
}

// C2 (ME1 528, ME2 522): the one of `targets` a shot of ours landed at or right beside, nullptr if none
constexpr float kShotTargetUnits = 100.0f, kShotTargetMoved = 600.0f;
APawn* ShotTarget(const std::vector<APawn*>& targets, const APawn* shooter, const FVector& hit) {
    if (hit.SizeSquared() < 1.0f) return nullptr;
    EngineBridge& eb = EngineBridge::Get();
    APawn* best = nullptr;
    float bestD = kShotTargetUnits;
    for (APawn* t : targets) {
        if (t == shooter) continue;
        const FVector d = hit - eb.Location(t);
        const float flat = std::sqrt(d.X * d.X + d.Y * d.Y);
        if (std::fabs(d.Z) <= kLandHeight && flat < bestD) { bestD = flat; best = t; }
    }
    return best;
}

int s_movedShots = 0, s_noTargetHere = 0, s_tooFar = 0;
// Where a received shot is shown: on our own copy of its target, or at the world point
FVector ShownHit(const ShotFiredPacket& p) {
    const FVector world(p.hitX, p.hitY, p.hitZ);
    if (!p.targetNetID || std::abs(p.relX) > kShotRelMax || std::abs(p.relY) > kShotRelMax || std::abs(p.relZ) > kShotRelMax) return world;
    EngineBridge& eb = EngineBridge::Get();
    APawn* t = PortCombat::Get().PawnByNetId(p.targetNetID);
    if (!t || !PortSquad::Get().IsLivePawn(t) || eb.IsPendingKill(t)) { ++s_noTargetHere; return world; }
    const FVector on = eb.Location(t) + FVector(p.relX, p.relY, p.relZ);
    if ((on - world).SizeSquared() > kShotTargetMoved * kShotTargetMoved) { ++s_tooFar; return world; }
    ++s_movedShots;
    return on;
}

void LandTick(double now) {
    static const char* const kNames[kLandKinds] = { "enemies' shots as sent", "enemies' shots as shown here", "our shots as sent", "other players' shots as shown here" };
    for (int k = 0; k < kLandKinds; ++k) {
        LandCounts& c = s_land[k];
        if (c.firstMs <= 0 || (now - c.lastMs < 10000.0 && now - c.firstMs < 60000.0)) continue;
        Log(std::string("PortFx: shot ends, ") + kNames[k] + ": " + std::to_string(c.at) + " at a target (within 60), " + std::to_string(c.beside) +
            " beside one (60 to 250), " + std::to_string(c.elsewhere) + " elsewhere" +
            (k == kLandPlayerShown ? "; " + std::to_string(s_movedShots) + " put on our copy of their target, " + std::to_string(s_noTargetHere) + " whose target isn't here, " + std::to_string(s_tooFar) + " whose target is over 600 units off" : std::string()));
        if (k == kLandPlayerShown) s_movedShots = s_noTargetHere = s_tooFar = 0;
        c = LandCounts{};
    }
}
}

static constexpr double kHitFeelGapMs = 350.0;     // v0.19.115: at most one hit feedback per this (ME3's HitFlash gap)
static constexpr double kShooterKeepMs = 1500.0;   // a shot that landed near us names its enemy for this long
static constexpr float kNearUsUnits = 250.0f;      // a replayed hit point this close to our squadmate counts as at us

static constexpr double kSendIntervalMs = 50.0;
static constexpr double kEnemyIntervalMs = 100.0;
static constexpr double kStopAfterMs = 350.0;   // no shot for this long: the replayed weapon stops its fire effects

PortFx& PortFx::Get() {
    static PortFx instance;
    return instance;
}

void PortFx::Initialize() {
    NetManager& net = NetManager::Get();
    net.RegisterHandler(PacketType::ShotFired, [this](uint8_t slot, const uint8_t* d, size_t) {
        ShotFiredPacket p; memcpy(&p, d, sizeof(p));
        NetManager& n = NetManager::Get();
        if (n.IsHost()) {
            if (slot == 0 || slot >= kMaxPlayers) return;
            p.playerIndex = slot;                          // never trust the packet's slot
            n.Broadcast(CH_COMBAT, p, false, slot);        // the other clients see it too
        } else if (p.playerIndex >= kMaxPlayers || p.playerIndex == n.MySlot()) {
            return;
        }
        if (!GameState::Get().Settings().showRemoteFiring.load()) return;
        if (!std::isfinite(p.hitX) || !std::isfinite(p.hitY) || !std::isfinite(p.hitZ)) return;
        const bool vehicleShot = (p.shots & kShotOwnVehicle) != 0;   // v0.19.182 (ME2 513)
        p.shots &= kShotCountMask;
        if (vehicleShot) {   // v0.19.182: that player's own vehicle fired; its copy here shows it
            const PortGame::RemoteVehicleSupport* rv = PortGame::GetRemoteVehicleSupport();
            APawn* v = rv && rv->vehicleFor ? rv->vehicleFor(p.playerIndex) : nullptr;
            if (v && v != EngineBridge::Get().PlayerPawn()) Replay(v, std::min<int>(p.shots, 8), FVector(p.hitX, p.hitY, p.hitZ), true);
            return;
        }
        APawn* pawn = PortSquad::Get().PawnForSlot(p.playerIndex);
        if (pawn && pawn != PortSquad::Get().PossessedPawn() && pawn != EngineBridge::Get().PlayerPawn()) {
            const FVector hit = ShownHit(p);   // C2
            NoteLand(kLandPlayerShown, LandTargets(false), pawn, hit);   // v0.21.374
            Replay(pawn, std::min<int>(p.shots, 8), hit);
        }
    });
    net.RegisterHandler(PacketType::EnemyFire, [this](uint8_t, const uint8_t* d, size_t) {
        if (!NetManager::Get().IsClient() || !GameState::Get().Settings().showRemoteFiring.load()) return;
        EnemyFirePacket p; memcpy(&p, d, sizeof(p));
        ++s_efc.packets;
        s_efc.lastPacketMs = EngineBridge::NowMs();
        m_enemyFireMs = s_efc.lastPacketMs;
        EnemyFireCountTick(false);
        const std::vector<APawn*> landTargets = LandTargets(true);   // v0.21.374
        for (uint8_t i = 0; i < p.count && i < kMaxEnemyFire; ++i) {
            const EnemyFireEntry& e = p.entries[i];
            if (!std::isfinite(e.hitX) || !std::isfinite(e.hitY) || !std::isfinite(e.hitZ)) continue;
            APawn* pawn = PortCombat::Get().PawnByNetId(e.netID);
            ++s_efc.entries;
            if (pawn && PortSquad::Get().IsLivePawn(pawn)) { NoteLand(kLandEnemyShown, landTargets, pawn, FVector(e.hitX, e.hitY, e.hitZ)); Replay(pawn, std::min<int>(e.shots, 8), FVector(e.hitX, e.hitY, e.hitZ)); ++s_efc.replayed; s_efc.shots += e.shots; }
            else ++s_efc.noPawn;
            // v0.19.115 (O6): a shot that lands by our squadmate names who is shooting at us, for the hit feedback
            APawn* own = PortSquad::Get().PossessedPawn();
            if (pawn && own && PortSquad::Get().IsLivePawn(own)) {
                const FVector d = EngineBridge::Get().Location(own) - FVector(e.hitX, e.hitY, e.hitZ);
                if (d.SizeSquared() < kNearUsUnits * kNearUsUnits) { m_lastShooter = pawn; m_lastShotAtUsMs = EngineBridge::NowMs(); }
            }
        }
    });
}

void PortFx::OnOwnHit(APawn* own, float drop) {
    const PortGame::HitFeelSupport* sup = PortGame::GetHitFeelSupport();
    if (!sup || !sup->play || !own || drop < 1.0f) return;
    const double now = EngineBridge::NowMs();
    if (now - m_lastHitFeelMs < kHitFeelGapMs) return;
    m_lastHitFeelMs = now;
    EngineBridge& eb = EngineBridge::Get();
    APawn* from = (m_lastShooter && now - m_lastShotAtUsMs < kShooterKeepMs && PortSquad::Get().IsLivePawn(m_lastShooter) &&
                   !eb.IsPendingKill(m_lastShooter)) ? m_lastShooter : nullptr;
    std::string what;
    const bool ok = sup->play(own, from, &what);
    if (m_hitFeelLogs < 40) {
        ++m_hitFeelLogs;
        char buf[48];
        std::snprintf(buf, sizeof(buf), "%.0f", drop);
        Log(std::string("PortFx: our squadmate lost ") + buf + " on the host; hit feedback " + (ok ? "played" : "not played") +
            (from ? " (from " + eb.NameWithNumber(from) + ")" : std::string(" (no shooter seen)")) + (what.empty() ? "" : ": " + what));
    }
}

void PortFx::OnSessionEnded() {
    m_ownPawn = nullptr;
    m_lastShooter = nullptr;
    m_lastShotAtUsMs = m_lastHitFeelMs = 0;
    m_ownPending = 0;
    m_enemyCounts.clear();
    m_enemyWeapons.clear();
    m_firingUntil.clear();
}

void PortFx::Replay(APawn* pawn, int shots, const FVector& hit, bool vehicle) {
    EngineBridge& eb = EngineBridge::Get();
    UObject* weapon = Field<UObject*>(pawn, Pawn_Weapon);
    if (!weapon || !eb.IsLiveObject(weapon) || shots <= 0) return;
#if ME_GAME == 2
    if (eb.IsA(pawn, "SFXPawn_Gunship")) {   // v0.21.328 (E305-1, row 2): the 6 lines below are used up before it fires; its own count every 5 s
        static int s_shots = 0, s_lines = 0;
        static double s_logMs = 0;
        s_shots += shots;
        const double now = EngineBridge::NowMs();
        if (now - s_logMs >= 5000.0 && s_lines < 100) {
            s_logMs = now; ++s_lines;
            Log("PortFx: the host's shots for " + eb.NameWithNumber(pawn) + " so far: " + std::to_string(s_shots) + " (" + eb.Name(eb.ClassOf(weapon)) + ")");
        }
    }
#endif
    if (const PortGame::WeaponSupport* ws = PortGame::GetWeaponSupport(); !vehicle && ws && ws->replayable && !ws->replayable(weapon)) {   // v0.19.140
        static int s_logs = 0;
        if (s_logs < 6 && ++s_logs) Log("PortFx: " + std::to_string(shots) + " shot(s) of " + eb.Name(eb.ClassOf(weapon)) + " on " + eb.NameWithNumber(pawn) +
                                        " not replayed (it fires real projectiles; the damage comes from its player's reports)");
        return;
    }
    // v0.21.12 (ME1 D1/D8): the game's own cosmetic replay
    if (const PortGame::ShotSupport* ss = PortGame::GetShotSupport(); !vehicle && ss && ss->play) {
        std::string what;
        const bool ok = ss->play(pawn, shots, hit, &what);
        m_firingUntil[pawn] = EngineBridge::NowMs() + kStopAfterMs;
        if (m_replayLogs < 12) {
            ++m_replayLogs;
            Log("PortFx: " + std::to_string(shots) + " shot(s) of " + eb.Name(eb.ClassOf(weapon)) + " on " + eb.NameWithNumber(pawn) +
                (ok ? " replayed" : " NOT replayed") + (what.empty() ? "" : ": " + what));
        }
        return;
    }
    FVector at = hit;
    if (at.SizeSquared() < 1.0f) {   // no hit point: straight ahead (a zero location means "stopped firing" to the game)
        const double yaw = eb.Rotation(pawn).Yaw * (6.283185307179586 / 65536.0);
        at = eb.Location(pawn) + FVector(static_cast<float>(std::cos(yaw)) * 2000.0f, static_cast<float>(std::sin(yaw)) * 2000.0f, 40.0f);
    }
    Parms::FlashLocationUpdated p{ weapon, { at.X, at.Y, at.Z }, 1u };
    bool ok = true;
    for (int i = 0; i < shots && ok; ++i) ok = eb.Call(pawn, "FlashLocationUpdated", "Pawn", &p);
    m_firingUntil[pawn] = EngineBridge::NowMs() + kStopAfterMs;
    if (m_replayLogs < 6) {
        ++m_replayLogs;
        char line[260];   // v0.19.146 (ME2 QA 001074's question): the point the replay aims at, and whether the shot named one
        snprintf(line, sizeof(line), "PortFx: %d shot(s) of %s replayed on %s at (%.0f, %.0f, %.0f)%s%s", shots, eb.Name(eb.ClassOf(weapon)),
                 eb.NameWithNumber(pawn).c_str(), at.X, at.Y, at.Z, hit.SizeSquared() < 1.0f ? " (no hit point sent: 2000 units ahead of the pawn)" : "",
                 ok ? "" : " - FlashLocationUpdated FAILED");
        Log(line);
    }
}

void PortFx::StopIdle(double now) {
    EngineBridge& eb = EngineBridge::Get();
    for (auto it = m_firingUntil.begin(); it != m_firingUntil.end();) {
        if (now < it->second) { ++it; continue; }
        APawn* pawn = it->first;
        it = m_firingUntil.erase(it);
        if (!PortSquad::Get().IsLivePawn(pawn)) continue;
        if (const PortGame::ShotSupport* ss = PortGame::GetShotSupport(); ss && ss->stop) { ss->stop(pawn); continue; }   // v0.21.12
        UObject* weapon = Field<UObject*>(pawn, Pawn_Weapon);
        if (!weapon || !eb.IsLiveObject(weapon)) continue;
        Parms::FlashLocationUpdated p{ weapon, { 0.0f, 0.0f, 0.0f }, 1u };   // zero = WeaponStoppedFiring
        eb.Call(pawn, "FlashLocationUpdated", "Pawn", &p);
    }
}

void PortFx::Tick() {
    EngineBridge& eb = EngineBridge::Get();
    if (eb.WorldEpoch() != m_epoch) { m_epoch = eb.WorldEpoch(); m_ownPawn = nullptr; m_ownPending = 0; m_enemyCounts.clear(); m_enemyWeapons.clear(); m_firingUntil.clear(); }
    NetManager& net = NetManager::Get();
    if (!net.IsActive() || !eb.InGame()) return;
    const double now = EngineBridge::NowMs();
    StopIdle(now);
    LandTick(now);   // v0.21.374
    SendOwnShots(now);
    if (net.IsHost()) HostEnemyFire(now);
    else EnemyFireCountTick(false, true);   // v0.21.298
}

// C2: who our latest shot landed at, and where on it, at the moment it fell
void PortFx::NoteOwnTarget(APawn* shooter) {
    APawn* t = ShotTarget(LandTargets(false), shooter, m_ownHit);
    m_ownTargetId = t ? PortCombat::Get().NetIdOf(t) : 0;
    m_ownRel = t ? m_ownHit - EngineBridge::Get().Location(t) : FVector();
}

// Our own pawn's shots (host: Shepard; client: the squadmate we control).
void PortFx::SendOwnShots(double now) {
    EngineBridge& eb = EngineBridge::Get();
    NetManager& net = NetManager::Get();
    // v0.19.182 (ME2 stage 2): a client driving its own vehicle sends that vehicle's shots, flagged, for the copies of it
    const PortGame::RemoteVehicleSupport* rv = PortGame::GetRemoteVehicleSupport();
    // v0.21.2 (ME2 people session 13 Nov, A3: clients never saw the host's Hammerhead fire): the host driving a vehicle flags
    // its shots too, so a client shows them on its copy of the host's vehicle (not on the hidden driver)
    const bool ownVehicle = rv && rv->vehicleFor && eb.PlayerPawn() &&
                            (net.IsHost() ? eb.IsA(eb.PlayerPawn(), "Vehicle") : PortGame::IsOwnVehicle(eb.PlayerPawn()));
    APawn* pawn = net.IsHost() ? eb.PlayerPawn() : (ownVehicle ? eb.PlayerPawn() : PortSquad::Get().PossessedPawn());
    const PortGame::ShotSupport* ss = PortGame::GetShotSupport();
    if (ss && ss->count && !ownVehicle) {
        // v0.21.12 (ME1 D1/D8): the game's own count (ME1: the held weapon's ShotCount, which FireOn sets back to 0)
        UObject* weapon = nullptr;
        const int32_t count = pawn ? ss->count(pawn, &weapon) : -1;
        if (pawn != m_ownPawn || weapon != m_ownWeapon || count < 0) {
            m_ownPawn = pawn; m_ownWeapon = weapon; m_ownLastCount = count < 0 ? 0 : count; m_ownPending = 0;
            return;
        }
        const int32_t added = count >= m_ownLastCount ? count - m_ownLastCount : count;   // a drop: counted again from 0
        if (added > 0 && added < 1000) {
            m_ownPending += added;
            FVector hit;
            m_ownHit = ss->aim && ss->aim(pawn, true, hit) ? hit : FVector();
            NoteOwnTarget(pawn);   // C2
        }
        m_ownLastCount = count;
    } else {
        if (pawn != m_ownPawn) { m_ownPawn = pawn; m_ownLastCount = pawn ? Field<int32_t>(pawn, Pawn_ShotCount) : 0; m_ownPending = 0; }
        if (!pawn) return;
        const int32_t count = Field<int32_t>(pawn, Pawn_ShotCount);
        if (count > m_ownLastCount && count - m_ownLastCount < 1000) {
            m_ownPending += count - m_ownLastCount;
            m_ownHit = Field<FVector>(pawn, Pawn_FlashLocation);
            if (!ownVehicle) NoteOwnTarget(pawn);   // C2
        }
        m_ownLastCount = count;                     // WeaponStoppedFiring resets it to 0: that drop is the new baseline
    }
    if (m_ownPending <= 0 || now - m_lastSendMs < kSendIntervalMs) return;
    m_lastSendMs = now;
    ShotFiredPacket p{};
    p.playerIndex = net.MySlot();
    p.shots = static_cast<uint8_t>(std::min(m_ownPending, 32));
    if (ownVehicle) p.shots |= kShotOwnVehicle;
    p.hitX = m_ownHit.X; p.hitY = m_ownHit.Y; p.hitZ = m_ownHit.Z;
    m_ownPending = 0;
    if (!ownVehicle) {
        APawn* t = m_ownTargetId ? PortCombat::Get().PawnByNetId(m_ownTargetId) : nullptr;
        if (t && PortSquad::Get().IsLivePawn(t) && !eb.IsPendingKill(t)) {   // C2
            p.targetNetID = m_ownTargetId;
            p.relX = static_cast<int16_t>(m_ownRel.X); p.relY = static_cast<int16_t>(m_ownRel.Y); p.relZ = static_cast<int16_t>(m_ownRel.Z);
        } else t = nullptr;
        NoteLand(kLandPlayerSent, LandTargets(false), pawn, t ? eb.Location(t) + m_ownRel : m_ownHit);   // v0.21.374; C2: as it was when the shot fell
    }
    if (net.IsHost()) net.Broadcast(CH_COMBAT, p, false);
    else net.SendToHost(CH_COMBAT, p, false);
    if (m_sendLogs < 4) {
        ++m_sendLogs;
        char line[220];
        snprintf(line, sizeof(line), "PortFx: sent %u shot(s) of %s, hit (%.0f, %.0f, %.0f)%s", static_cast<unsigned>(p.shots & kShotCountMask), eb.NameWithNumber(pawn).c_str(), p.hitX, p.hitY, p.hitZ,
                 (p.hitX == 0.0f && p.hitY == 0.0f && p.hitZ == 0.0f) ? " (none: no instant hit, e.g. a projectile weapon)" : "");
        Log(line);
    }
}

// v0.21.287 (ME1 people session 19 Dec, #6: the clients didn't see the enemies before Eden Prime's tram fire, and no log said
// whether the host sent their shots): every 60 s with any traffic, the host's enemy-fire packets, entries, shots and the pawns it
// looked at (and those whose held weapon gave no shot count); on a client the entries, those replayed and those with no live pawn
void PortFx::EnemyFireCountTick(bool host, bool idle) {
    const double now = EngineBridge::NowMs();
    if (idle) {   // v0.21.298: a client's counts once the fire has stopped for 10 s, before the 60 s are up
        if (s_efc.sinceMs <= 0 || !(s_efc.packets || s_efc.entries) || now - s_efc.lastPacketMs < 10000.0) return;
        Log("PortFx: enemy fire (" + std::to_string(static_cast<int>((now - s_efc.sinceMs) / 1000.0)) + " s, none for 10 s): " + std::to_string(s_efc.packets) +
            " packets, " + std::to_string(s_efc.entries) + " entries, " + std::to_string(s_efc.replayed) + " replayed (" + std::to_string(s_efc.shots) +
            " shots), " + std::to_string(s_efc.noPawn) + " with no live pawn here");
        s_efc = EnemyFireCounts{};
        return;
    }
    if (s_efc.sinceMs <= 0) { s_efc.sinceMs = now; return; }
    if (now - s_efc.sinceMs < 60000.0) return;
    if (s_efc.packets || s_efc.entries) {
        if (host)
            Log("PortFx: enemy fire (60 s): " + std::to_string(s_efc.packets) + " packets, " + std::to_string(s_efc.entries) + " entries, " +
                std::to_string(s_efc.shots) + " shots sent; " + std::to_string(s_efc.pawns) + " enemy looks, " + std::to_string(s_efc.noCount) +
                " with no shot count from the held weapon" +
                (s_efc.noCountWho.empty() ? std::string() : " (" + s_efc.noCountWho + ")")
#if ME_GAME == 1
                + "; hostile and shown with no weapon in hand: " + (s_efc.noCountFight.empty() ? std::string("none") : s_efc.noCountFight)
#endif
                );
        else
            Log("PortFx: enemy fire (60 s): " + std::to_string(s_efc.packets) + " packets, " + std::to_string(s_efc.entries) + " entries, " +
                std::to_string(s_efc.replayed) + " replayed (" + std::to_string(s_efc.shots) + " shots), " + std::to_string(s_efc.noPawn) + " with no live pawn here");
    }
    s_efc = EnemyFireCounts{};
    s_efc.sinceMs = now;
}

// The host's enemies' shots since the last check (enemies are AI-less puppets on clients, so they never fire there).
void PortFx::HostEnemyFire(double now) {
    if (now - m_lastEnemyMs < kEnemyIntervalMs || NetManager::Get().ConnectedClientCount() == 0) return;
    m_lastEnemyMs = now;
    EngineBridge& eb = EngineBridge::Get();
    if (!eb.InMission()) return;
    EnemyFirePacket p{};
    std::unordered_map<uint32_t, int32_t> counts;
    std::unordered_map<uint32_t, UObject*> weapons;
    const PortGame::ShotSupport* ss = PortGame::GetShotSupport();
    for (APawn* pawn : eb.CollectPawns()) {
        if (!PortCombat::Get().IsAuthorityPawn(pawn)) continue;
        const uint32_t id = PortCombat::Get().NetIdOf(pawn);
        if (ss && ss->count) {   // v0.21.12 (ME1): the held weapon's own count; a new weapon is a new baseline, a drop counts from 0
            UObject* weapon = nullptr;
            const int32_t wc = ss->count(pawn, &weapon);
            ++s_efc.pawns;
            if (wc < 0) {
                ++s_efc.noCount;
#if ME_GAME == 1
                NoteNoCountFight(pawn, id, now);
#endif
                if (s_efc.noCountListed < 8) {   // v0.21.298 (003603: 41% of the looks): who they are
                    const std::string n = eb.NameWithNumber(pawn);
                    if (s_efc.noCountWho.find(n + " ") == std::string::npos) {
                        UObject* held = Field<UObject*>(pawn, Pawn_Weapon);
                        ++s_efc.noCountListed;
                        s_efc.noCountWho += (s_efc.noCountWho.empty() ? "" : "; ") + n + " " + eb.Name(eb.ClassOf(pawn)) + " " + eb.FNameToString(eb.TagOf(pawn)) + ", held " +
                            (held && eb.IsLiveObject(held) ? eb.Name(eb.ClassOf(held)) : "none") +
                            ((Field<uint32_t>(pawn, Actor_HiddenFlags) & Actor_bHidden) ? ", hidden" : "");
                    }
                }
                continue;
            }
            counts[id] = wc;
            weapons[id] = weapon;
            auto it = m_enemyCounts.find(id);
            auto wt = m_enemyWeapons.find(id);
            if (it == m_enemyCounts.end() || wt == m_enemyWeapons.end() || wt->second != weapon || p.count >= kMaxEnemyFire) continue;
            const int32_t added = wc >= it->second ? wc - it->second : wc;
            if (added <= 0 || added >= 1000) continue;
            EnemyFireEntry& e = p.entries[p.count++];
            e.netID = id;
            e.shots = static_cast<uint8_t>(std::min(added, 32));
            FVector hit;
            if (!ss->aim || !ss->aim(pawn, false, hit)) hit = FVector();
            e.hitX = hit.X; e.hitY = hit.Y; e.hitZ = hit.Z;
            continue;
        }
        const int32_t sc = Field<int32_t>(pawn, Pawn_ShotCount);
        counts[id] = sc;
        auto it = m_enemyCounts.find(id);
        if (it == m_enemyCounts.end() || sc <= it->second || sc - it->second >= 1000 || p.count >= kMaxEnemyFire) continue;
        EnemyFireEntry& e = p.entries[p.count++];
        e.netID = id;
        e.shots = static_cast<uint8_t>(std::min(sc - it->second, 32));
        const FVector hit = Field<FVector>(pawn, Pawn_FlashLocation);
        e.hitX = hit.X; e.hitY = hit.Y; e.hitZ = hit.Z;
    }
    m_enemyCounts.swap(counts);
    m_enemyWeapons.swap(weapons);
    if (p.count) {
        const std::vector<APawn*> landTargets = LandTargets(true);   // v0.21.374
        for (uint8_t i = 0; i < p.count; ++i)
            NoteLand(kLandEnemySent, landTargets, PortCombat::Get().PawnByNetId(p.entries[i].netID), FVector(p.entries[i].hitX, p.entries[i].hitY, p.entries[i].hitZ));
        NetManager::Get().Broadcast(CH_COMBAT, p, false);
        ++s_efc.packets;
        s_efc.entries += p.count;
        for (uint8_t i = 0; i < p.count; ++i) s_efc.shots += p.entries[i].shots;
    }
    EnemyFireCountTick(true);
}

} // namespace ME3Coop
