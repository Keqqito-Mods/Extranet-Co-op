#include "PortFx.hpp"

#include <algorithm>
#include <cmath>
#include <cstdio>
#include <cstring>

#include "Core/Log.hpp"
#include "Network/NetManager.hpp"
#include "GameState.hpp"
#include "PortCombat.hpp"
#include "PortGame.hpp"
#include "PortSquad.hpp"

namespace ME3Coop {

namespace PortGame {
static const HitFeelSupport*& HitFeelSlot() { static const HitFeelSupport* s = nullptr; return s; }
const HitFeelSupport* GetHitFeelSupport() { return HitFeelSlot(); }
void RegisterHitFeelSupport(const HitFeelSupport* support) { HitFeelSlot() = support; }
static const ShotSupport*& ShotSlot() { static const ShotSupport* s = nullptr; return s; }
const ShotSupport* GetShotSupport() { return ShotSlot(); }
void RegisterShotSupport(const ShotSupport* support) { ShotSlot() = support; }
}

using namespace Sdk;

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
        if (pawn && pawn != PortSquad::Get().PossessedPawn() && pawn != EngineBridge::Get().PlayerPawn())
            Replay(pawn, std::min<int>(p.shots, 8), FVector(p.hitX, p.hitY, p.hitZ));
    });
    net.RegisterHandler(PacketType::EnemyFire, [this](uint8_t, const uint8_t* d, size_t) {
        if (!NetManager::Get().IsClient() || !GameState::Get().Settings().showRemoteFiring.load()) return;
        EnemyFirePacket p; memcpy(&p, d, sizeof(p));
        for (uint8_t i = 0; i < p.count && i < kMaxEnemyFire; ++i) {
            const EnemyFireEntry& e = p.entries[i];
            if (!std::isfinite(e.hitX) || !std::isfinite(e.hitY) || !std::isfinite(e.hitZ)) continue;
            APawn* pawn = PortCombat::Get().PawnByNetId(e.netID);
            if (pawn && PortSquad::Get().IsLivePawn(pawn)) Replay(pawn, std::min<int>(e.shots, 8), FVector(e.hitX, e.hitY, e.hitZ));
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
    SendOwnShots(now);
    if (net.IsHost()) HostEnemyFire(now);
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
        }
        m_ownLastCount = count;
    } else {
        if (pawn != m_ownPawn) { m_ownPawn = pawn; m_ownLastCount = pawn ? Field<int32_t>(pawn, Pawn_ShotCount) : 0; m_ownPending = 0; }
        if (!pawn) return;
        const int32_t count = Field<int32_t>(pawn, Pawn_ShotCount);
        if (count > m_ownLastCount && count - m_ownLastCount < 1000) {
            m_ownPending += count - m_ownLastCount;
            m_ownHit = Field<FVector>(pawn, Pawn_FlashLocation);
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
            if (wc < 0) continue;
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
    if (p.count) NetManager::Get().Broadcast(CH_COMBAT, p, false);
}

} // namespace ME3Coop
