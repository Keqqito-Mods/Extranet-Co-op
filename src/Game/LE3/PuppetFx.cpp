#include "PuppetFx.hpp"

#include <algorithm>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>

#include "Core/Log.hpp"
#include "Network/NetManager.hpp"
#include "GameState.hpp"
#include "SquadManager.hpp"
#include "CombatSync.hpp"
#include "PowerCastFx.hpp"

namespace ME3Coop {

using namespace Sdk;

static constexpr double kSendIntervalMs = 50.0;    // batch shots: at most 20 packets per second
static constexpr double kReplayIntervalMs = 70.0;  // spacing of replayed shots on a puppet

PuppetFx& PuppetFx::Get() {
    static PuppetFx instance;
    return instance;
}

void PuppetFx::Initialize() {
    NetManager::Get().RegisterHandler(PacketType::ShotFired, [this](uint8_t slot, const uint8_t* d, size_t) {
        ShotFiredPacket p; memcpy(&p, d, sizeof(p));
        HandleShot(slot, p);
    });
}

void PuppetFx::OnSessionEnded() {
    for (auto& q : m_queue) q = Queue{};
    m_pendingShots = 0;
}

APawn* PuppetFx::LocalShooter() const {
    NetManager& net = NetManager::Get();
    if (net.IsClient()) return SquadManager::Get().PossessedPawn();
    return EngineBridge::Get().PlayerPawn();                 // host, or single player (shotwatch)
}

// One replayed shot on a puppet: the remote-shooter path of BioPawn.
bool PuppetFx::PlayShot(APawn* pawn, const FVector& hitIn, const char* why) {
    EngineBridge& eb = EngineBridge::Get();
    if (!pawn || eb.IsPendingKill(pawn) || !eb.IsA(pawn, "BioPawn")) return false;
    UObject* weapon = Field<UObject*>(pawn, Pawn_Weapon);
    if (!weapon || eb.IsPendingKill(weapon)) return false;
    // v0.18.113 (me2-code's correction of its v0.19.140 claim; ME3 dump checked): heavy-weapon shots are replayed again, as
    // effects only. The replay never calls FireAmmunition/ProjectileFire, where the projectiles come from (Blackstar, Titan and
    // Flamethrower override FireAmmunition, Titan ProjectileFire). BioPawn.FlashLocationUpdated -> SFXWeapon.WeaponFired ->
    // PlayFireEffects (muzzle flash, tracer, sound) plus CalcRemoteImpactEffects -> ProcessInstantHit, whose TakeDamage is gated
    // by bSuppressDamage below; the Arc Projector's ProcessInstantHit_Internal only plays its beam (PlayBeam). SFXGame.txt
    // #11017, #35169, #34787, #35157, #34723; SFXWeapon_Heavy_*.txt.
    if (eb.IsA(weapon, "SFXHeavyWeapon")) {
        static int s_heavyLogs = 0;
        if (s_heavyLogs++ < 5) Log("PuppetFx: " + eb.NameWithNumber(weapon) + " on " + eb.NameWithNumber(pawn) + " is a heavy weapon: its shots are replayed as effects only");
    }
    FVector hit = hitIn;
    if (hit.X == 0.0f && hit.Y == 0.0f && hit.Z == 0.0f) {   // a zero location means "stopped firing" to the game
        const FVector l = eb.Location(pawn);
        const double yaw = eb.Rotation(pawn).Yaw * (6.283185307179586 / 65536.0);
        hit = FVector(l.X + static_cast<float>(std::cos(yaw) * 2000.0), l.Y + static_cast<float>(std::sin(yaw) * 2000.0), l.Z);
    }
    Field<FVector>(pawn, Pawn_FlashLocation) = hit;
    Field<uint8_t>(pawn, Pawn_FlashCount) = static_cast<uint8_t>(Field<uint8_t>(pawn, Pawn_FlashCount) + 1);
    Parms::FlashLocationUpdated p{ weapon, { hit.X, hit.Y, hit.Z }, 1u };
    // v0.18.44 (000557: every client damage report came 50-180 ms after a host hit on the same trooper, about the same size,
    // and the host applied it on top): with bViaReplication the game's SFXWeapon.CalcRemoteImpactEffects traces the shot and
    // calls ProcessInstantHit, whose TakeDamage is real in our standalone world, so a replayed shot of the host's squadmate
    // hurt our copy of its target and CombatSync reported that as ours. The shot is the host's; its damage comes from there.
    // v0.18.45 (000563: 3 echoed reports still): SFXWeapon.ProcessInstantHit hands the hit to SFXPreAsyncWorkTicker (native),
    // which runs ProcessInstantHit_Internal later in the frame, and shotguns fire their pellets by timer (PollLatentFire), so the
    // flag must outlive the call: it stays on until 1.5 s after this weapon's last replayed shot (SuppressTick).
    // v0.18.48 (000584, W47-2a): SFXWeapon.PlayFireEffects shakes the camera of Instigator.Controller when that is a local
    // BioPlayerController, and the host's Shepard copy still names our PC while we play our squadmate, so each replayed host shot
    // shook our camera with his gun's FiringShake; bSuppressCameraShake is held with bSuppressDamage.
    if (eb.IsA(weapon, "SFXWeapon")) {
        uint32_t& wflags = Field<uint32_t>(weapon, SFXWeapon_Flags10B4);
        auto sit = m_suppressed.find(weapon);
        if (sit == m_suppressed.end()) {
            sit = m_suppressed.emplace(weapon, Suppressed{ pawn, 0.0, wflags & (SFXWeapon_bSuppressDamage | SFXWeapon_bSuppressCameraShake) }).first;
            if (m_suppressLogs < 8) { ++m_suppressLogs; Log("PuppetFx: " + eb.NameWithNumber(weapon) + " on " + eb.NameWithNumber(pawn) + " deals no damage and shakes no camera here while it replays shots"); }
        }
        sit->second.pawn = pawn;
        sit->second.lastMs = EngineBridge::NowMs();
        wflags |= SFXWeapon_bSuppressDamage | SFXWeapon_bSuppressCameraShake;
    }
    m_replayMs[pawn] = EngineBridge::NowMs();                   // v0.18.46
    const bool ok = eb.Call(pawn, "FlashLocationUpdated", "BioPawn", &p);
    if (ok) BeamTo(pawn, weapon, hit);                          // v0.21.11 (A3)
    if (m_playLogs < 6 || !ok) {
        ++m_playLogs;
        char line[200];
        snprintf(line, sizeof(line), "PuppetFx: shot on %s with %s at (%.0f, %.0f, %.0f) (%s)%s", eb.NameWithNumber(pawn).c_str(),
                 eb.Name(eb.ClassOf(weapon)), hit.X, hit.Y, hit.Z, why, ok ? "" : " - FlashLocationUpdated FAILED");
        Log(line);
    }
    return ok;
}

// v0.21.11 (people session 13 Nov A3: Player 2 saw no flame from Player 3's flamethrower; the shots were replayed): a beam
// weapon's flame is its PSC_MuzFlashEmitter, which SFXWeapon_Heavy_Beam_Base.PlayMuzzleFlashEffect starts with both ends at
// the muzzle ('Impact' = GetMuzzleLoc). Only its Tick -> UpdateBeam moves the end out to vLastHitLocation, and only while its
// own bIsFiring is on, which StartFire sets: a replayed shot never calls it, so the flame stayed zero long. Each replayed
// shot sets the end itself (the shooter's FlashLocation, the hit its own flame ends at). ME3 dump
// SFXWeapon_Heavy_Flamethrower_Player.txt #33, #49, #51, #69.
void PuppetFx::BeamTo(APawn* pawn, UObject* weapon, const FVector& hit) {
    EngineBridge& eb = EngineBridge::Get();
    if (!weapon || !eb.IsA(weapon, "SFXWeapon_Heavy_Beam_Base")) return;
    UObject* psc = Field<UObject*>(weapon, SFXWeapon_PSC_MuzFlashEmitter);
    if (!psc || !eb.IsLiveObject(psc) || eb.IsPendingKill(psc) || !eb.IsA(psc, "ParticleSystemComponent")) {
        if (m_beamLogs < 4) { ++m_beamLogs; Log("PuppetFx: " + eb.NameWithNumber(weapon) + " on " + eb.NameWithNumber(pawn) + " has no flame emitter; its replayed flame can't be aimed"); }
        return;
    }
    static FNameRaw s_impact{}, s_lag{};
    static bool s_have = false;
    static double s_nextTryMs = 0;
    const double now = EngineBridge::NowMs();
    if (!s_have && now >= s_nextTryMs) {
        s_nextTryMs = now + 2000.0;
        s_have = eb.FindName("Impact", s_impact) && eb.FindName("Impact_lag", s_lag);
        if (!s_have && m_beamLogs < 4) { ++m_beamLogs; Log("PuppetFx: the names Impact/Impact_lag aren't in the name table; replayed flames stay at the muzzle"); }
    }
    if (!s_have) return;
    Parms::SetVectorParameter a{ s_impact, { hit.X, hit.Y, hit.Z } };
    Parms::SetVectorParameter b{ s_lag, { hit.X, hit.Y, hit.Z } };
    const bool ok = eb.Call(psc, "SetVectorParameter", "ParticleSystemComponent", &a) &&
                    eb.Call(psc, "SetVectorParameter", "ParticleSystemComponent", &b);
    if (m_beamLogs < 6 || !ok) {
        if (m_beamLogs < 12) {
            ++m_beamLogs;
            const FVector l = eb.Location(pawn);
            char line[220];
            snprintf(line, sizeof(line), "PuppetFx: %s on %s: its replayed flame now reaches (%.0f, %.0f, %.0f), %.0f units out%s",
                     eb.NameWithNumber(weapon).c_str(), eb.NameWithNumber(pawn).c_str(), hit.X, hit.Y, hit.Z, (hit - l).Size(),
                     ok ? "" : " - SetVectorParameter FAILED");
            Log(line);
        }
    }
}

// v0.18.46 (000571, ME3 QA: at the start of each of the client's Garrus bursts our camera also shook with SFXPawn_PlayerSentinel_0's
// shotgun FiringShake, which SFXWeapon.PlayFireEffects adds only when the shooter's Controller is our PC; the host's Shepard
// didn't fire and we replayed nothing). Shepard here is the host's copy, and PlayerController.Possess never unpossesses its old
// pawn, so the copy still names our PC. Every shot of the copy we didn't replay is logged with what could have driven it.
void PuppetFx::ShepardShotTick(double now) {
    EngineBridge& eb = EngineBridge::Get();
    SquadManager& sm = SquadManager::Get();
    APawn* shep = sm.LocalShepard();
    if (shep && (shep == sm.PossessedPawn() || !eb.IsLiveObject(shep) || eb.IsPendingKill(shep) || !eb.IsA(shep, "BioPawn"))) shep = nullptr;
    if (shep != m_shepWatch) { m_shepWatch = shep; m_shepHave = false; }
    if (!shep) return;
    const int32_t count = Field<int32_t>(shep, Pawn_ShotCount);
    const int32_t last = m_shepCount;
    const bool had = m_shepHave;
    m_shepCount = count;
    m_shepHave = true;
    if (!had || count <= last || count - last >= 1000) return;
    auto rit = m_replayMs.find(shep);
    if (rit != m_replayMs.end() && now - rit->second < 500.0) return;   // ours
    if (m_shepLogs >= 10) return;
    ++m_shepLogs;
    UObject* w = Field<UObject*>(shep, Pawn_Weapon);
    std::string wstate = "none";
    if (w && eb.IsLiveObject(w) && !eb.IsPendingKill(w)) {
        Parms::NameReturn st{};
        eb.Call(w, "GetStateName", "Object", &st);
        wstate = eb.NameWithNumber(w) + " in state " + eb.FNameToString(st.ReturnValue);
    }
    AController* c = eb.ControllerOf(shep);
    APawn* pcPawn = eb.PlayerPawn();
    const FVector fl = Field<FVector>(shep, Pawn_FlashLocation);
    char line[160];
    snprintf(line, sizeof(line), "; FlashLocation (%.0f, %.0f, %.0f), FlashCount %u", fl.X, fl.Y, fl.Z, static_cast<unsigned>(Field<uint8_t>(shep, Pawn_FlashCount)));
    Log("PuppetFx: the host's Shepard here, " + eb.NameWithNumber(shep) + ", fired " + std::to_string(count - last) +
        " shot(s) we didn't replay (ShotCount " + std::to_string(count) + "): weapon " + wstate + "; its Controller " +
        (c ? eb.NameWithNumber(c) + (c == eb.PC() ? " (our PC)" : "") : std::string("none")) + "; our PC's pawn " +
        (pcPawn ? eb.NameWithNumber(pcPawn) : std::string("none")) + "; our fire input " + (CombatSync::Get().IsLocalFiring() ? "on" : "off") + line);
}

// v0.18.45: a weapon's damage comes back 1.5 s after its last replayed shot, or at once when its pawn is the one we drive
// (a claim of the host's squadmate: our own shots must hurt here, CombatSync reports them).
void PuppetFx::SuppressTick(double now, bool newWorld) {
    if (newWorld) { m_suppressed.clear(); m_suppressLogs = 0; return; }   // the old world's weapons are gone
    if (m_suppressed.empty()) return;
    EngineBridge& eb = EngineBridge::Get();
    APawn* mine = LocalShooter();
    for (auto it = m_suppressed.begin(); it != m_suppressed.end();) {
        UObject* w = it->first;
        // a reused address can be another object: check the class too (as MissionIntro's cached ops, v0.18.34)
        if (!eb.IsLiveObject(w) || eb.IsPendingKill(w) || !eb.IsA(w, "SFXWeapon")) { it = m_suppressed.erase(it); continue; }
        const bool ours = mine && it->second.pawn == mine;
        if (!ours && now - it->second.lastMs < 1500.0) { ++it; continue; }
        Field<uint32_t>(w, SFXWeapon_Flags10B4) &= ~((SFXWeapon_bSuppressDamage | SFXWeapon_bSuppressCameraShake) & ~it->second.wasBits);
        it = m_suppressed.erase(it);
    }
}

void PuppetFx::StopShots(APawn* pawn) {
    EngineBridge& eb = EngineBridge::Get();
    if (!pawn || !eb.IsLiveObject(pawn) || eb.IsPendingKill(pawn) || !eb.IsA(pawn, "BioPawn")) return;
    UObject* weapon = Field<UObject*>(pawn, Pawn_Weapon);
    if (!weapon || eb.IsPendingKill(weapon)) return;
    Field<FVector>(pawn, Pawn_FlashLocation) = FVector();
    Parms::FlashLocationUpdated p{ weapon, { 0.0f, 0.0f, 0.0f }, 1u };   // zero = WeaponStoppedFiring
    eb.Call(pawn, "FlashLocationUpdated", "BioPawn", &p);
}

// v0.21.206 (C2): the same measure as ME1's and ME2's (PortFx NoteLand): the nearest living, shown pawn the shot can be meant for (the party
// for an enemy's shot, everyone else for a player's), flat distance, within 130 units of height: 60 = at it, 250 = beside it.
void PuppetFx::NoteShotEnd(ShotEnd kind, const APawn* shooter, const FVector& hit) {
    if (hit.SizeSquared() < 1.0f) return;   // no hit point sent
    EngineBridge& eb = EngineBridge::Get();
    const bool party = kind == EnemySent || kind == EnemyShown;
    float best = 1.0e9f;
    bool any = false;
    for (APawn* t : eb.CollectPawns()) {
        if (t == shooter || (Field<uint32_t>(t, Actor_Flags25C) & Actor_bHidden) || SquadManager::Get().IsPartyPawn(t) != party || eb.IsDownOrDead(t)) continue;
        any = true;
        const FVector d = eb.Location(t) - hit;
        if (std::fabs(d.Z) <= 130.0f) best = std::min(best, std::sqrt(d.X * d.X + d.Y * d.Y));
    }
    if (!any) return;                       // nobody to hit
    EndCounts& c = m_shotEnds[kind];
    c.lastMs = EngineBridge::NowMs();
    if (c.firstMs <= 0) c.firstMs = c.lastMs;
    if (best < 60.0f) ++c.at;
    else if (best < 250.0f) ++c.beside;
    else ++c.elsewhere;
}

APawn* PuppetFx::ShotTarget(const APawn* shooter, const FVector& hit) {
    if (hit.SizeSquared() < 1.0f) return nullptr;
    EngineBridge& eb = EngineBridge::Get();
    APawn* best = nullptr;
    float bestD = 100.0f;
    for (APawn* t : eb.CollectPawns()) {
        if (t == shooter || (Field<uint32_t>(t, Actor_Flags25C) & Actor_bHidden) || SquadManager::Get().IsPartyPawn(t) || eb.IsDownOrDead(t)) continue;
        const FVector d = hit - eb.Location(t);
        if (std::fabs(d.Z) <= 130.0f && d.Size2D() < bestD) { bestD = d.Size2D(); best = t; }
    }
    return best;
}

FVector PuppetFx::ShownHit(const ShotFiredPacket& p) {
    const FVector world(p.hitX, p.hitY, p.hitZ);
    if (!p.targetNetID || std::abs(p.relX) > kShotRelMax || std::abs(p.relY) > kShotRelMax || std::abs(p.relZ) > kShotRelMax) return world;
    EngineBridge& eb = EngineBridge::Get();
    APawn* t = CombatSync::Get().PawnByNetId(p.targetNetID);
    if (!t || !eb.IsLiveObject(t) || eb.IsPendingKill(t) || SquadManager::Get().IsPartyPawn(t)) { ++m_shotsNoTarget; return world; }
    const FVector on = eb.Location(t) + FVector(p.relX, p.relY, p.relZ);
    if ((on - world).SizeSquared() > 600.0f * 600.0f) { ++m_shotsTooFar; return world; }
    ++m_shotsMoved;
    return on;
}

void PuppetFx::ShotEndTick(double now) {
    static const char* const kNames[ShotEndKinds] = { "enemies' shots as sent", "enemies' shots as shown here", "our shots as sent", "other players' shots as shown here" };
    for (int k = 0; k < ShotEndKinds; ++k) {
        EndCounts& c = m_shotEnds[k];
        if (c.firstMs <= 0 || (now - c.lastMs < 10000.0 && now - c.firstMs < 60000.0)) continue;
        Log(std::string("PuppetFx: shot ends, ") + kNames[k] + ": " + std::to_string(c.at) + " at a target (within 60), " + std::to_string(c.beside) +
            " beside one (60 to 250), " + std::to_string(c.elsewhere) + " elsewhere" +
            (k != PlayerShown ? std::string() : "; " + std::to_string(m_shotsMoved) + " put on our copy of their target, " + std::to_string(m_shotsNoTarget) +
             " whose target isn't here, " + std::to_string(m_shotsTooFar) + " whose target stands over 600 units off here"));
        if (k == PlayerShown) m_shotsMoved = m_shotsNoTarget = m_shotsTooFar = 0;
        c = EndCounts{};
    }
}

void PuppetFx::QueueEnemyShots(APawn* pawn, int shots, const FVector& hit, bool squadmate) {
    if (!squadmate) NoteShotEnd(EnemyShown, pawn, hit);   // v0.21.206
    Queue& q = m_enemyQueue[pawn];
    q.shots = std::min(q.shots + std::min(shots, 32), 64);
    q.hit = hit;
    if (m_enemyShotLogs < 10) {
        ++m_enemyShotLogs;
        Log(std::string("PuppetFx: ") + (squadmate ? "the host's squadmate " : "host enemy ") + EngineBridge::Get().NameWithNumber(pawn) + " fired " +
            std::to_string(shots) + " shot(s); replayed here");
    }
}

void PuppetFx::HandleShot(uint8_t fromSlot, const ShotFiredPacket& in) {
    NetManager& net = NetManager::Get();
    ShotFiredPacket p = in;
    if (!std::isfinite(p.hitX) || !std::isfinite(p.hitY) || !std::isfinite(p.hitZ) || p.shots == 0) return;
    if (net.IsHost()) {
        if (fromSlot == 0 || fromSlot >= kMaxPlayers) return;
        p.playerIndex = fromSlot;                      // never trust the claimed slot
        net.Broadcast(CH_COMBAT, p, false, fromSlot);
    } else if (p.playerIndex >= kMaxPlayers || p.playerIndex == net.MySlot()) {
        return;
    }
    if (!GameState::Get().Settings().showRemoteFiring.load()) return;
    // v0.7.1 (Cowork): a new burst after 3 s of quiet gets its own log lines.
    const double nowMs = EngineBridge::NowMs();
    m_lastRemoteShotMs[p.playerIndex] = nowMs;   // v0.11.0: firing from cover pops up / leans out like aiming
    if (nowMs - m_lastBurstMs > 3000.0) {
        m_playLogs = 0;
        Log("PuppetFx: Player " + std::to_string(p.playerIndex + 1) + " is firing (" + std::to_string(p.shots) + " shots in the first packet)");
    }
    m_lastBurstMs = nowMs;
    Queue& q = m_queue[p.playerIndex];
    q.shots = std::min(q.shots + static_cast<int>(std::min<uint8_t>(p.shots, 32)), 64);
    q.hit = EngineBridge::Get().InMission() ? ShownHit(p) : FVector(p.hitX, p.hitY, p.hitZ);   // v0.21.233 (C2)
    if (EngineBridge::Get().InMission()) NoteShotEnd(PlayerShown, SquadManager::Get().PawnForSlot(p.playerIndex), q.hit);   // v0.21.206
}

void PuppetFx::Tick() {
    EngineBridge& eb = EngineBridge::Get();
    NetManager& net = NetManager::Get();
    if (eb.WorldEpoch() != m_epoch) {
        m_epoch = eb.WorldEpoch();
        m_watchPawn = nullptr;
        m_haveCount = false;
        m_probePawn = nullptr;
        m_probeShots = 0;
        for (auto& q : m_queue) q = Queue{};
        m_enemyQueue.clear();
        m_enemyShotLogs = 0;
        m_shakeLogs = 0;                        // v0.18.4 (X11): per world
        m_shakeCount = 0;
        m_reloadEnds.clear();
        SuppressTick(0, true);
        m_quietGuns.clear();                    // v0.21.215: the old world's weapons are gone
        m_quietLogs = 0;
        m_reloadLogs = 0;
        m_gunFxEnded = nullptr;                 // v0.21.230
        m_jamPawn = nullptr;
        m_replayMs.clear();
        m_shepWatch = nullptr;
        m_shepHave = false;
        m_shepLogs = 0;
        m_beamLogs = 0;                         // v0.21.11 (A3)
    }
    const double now = EngineBridge::NowMs();
    SuppressTick(now, false);
    HiddenGunFxTick(now);
    QuietGunsTick(now);
    JamTick(now);
    ShotEndTick(now);   // v0.21.206
    if (net.IsClient()) ShepardShotTick(now);
    ReloadEndTick();

    // Our own shots.
    APawn* me = LocalShooter();
    if (me != m_watchPawn) { m_watchPawn = me; m_haveCount = false; m_pendingShots = 0; }
    if (me && !eb.IsPendingKill(me)) {
        const int32_t count = Field<int32_t>(me, Pawn_ShotCount);
        if (m_haveCount && count > m_lastShotCount && count - m_lastShotCount < 1000) {
            const int delta = count - m_lastShotCount;
            m_pendingShots += delta;
            m_lastHit = Field<FVector>(me, Pawn_FlashLocation);
            APawn* t = net.IsActive() && eb.InMission() ? ShotTarget(me, m_lastHit) : nullptr;   // v0.21.233 (C2)
            m_ownTargetId = t ? CombatSync::Get().NetIdOf(t) : 0;
            m_ownRel = t ? m_lastHit - eb.Location(t) : FVector();
            if (m_shotWatch) {
                char line[160];
                snprintf(line, sizeof(line), "PuppetFx: shotwatch +%d (ShotCount %d, FlashLocation %.0f, %.0f, %.0f, FlashCount %u)", delta, count,
                         m_lastHit.X, m_lastHit.Y, m_lastHit.Z, static_cast<unsigned>(Field<uint8_t>(me, Pawn_FlashCount)));
                Log(line);
            }
        }
        m_lastShotCount = count;
        m_haveCount = true;
    }
    if (m_pendingShots > 0 && now - m_lastSendMs >= kSendIntervalMs) {
        if (net.IsActive() && (net.IsHost() || SquadManager::Get().IsPossessing())) {
            ShotFiredPacket p{};
            p.playerIndex = net.MySlot();
            p.shots = static_cast<uint8_t>(std::min(m_pendingShots, 32));
            p.hitX = m_lastHit.X; p.hitY = m_lastHit.Y; p.hitZ = m_lastHit.Z;
            p.targetNetID = m_ownTargetId;
            p.relX = static_cast<int16_t>(m_ownRel.X); p.relY = static_cast<int16_t>(m_ownRel.Y); p.relZ = static_cast<int16_t>(m_ownRel.Z);
            if (net.IsHost()) net.Broadcast(CH_COMBAT, p, false);
            else net.SendToHost(CH_COMBAT, p, false);
            if (net.ConnectedClientCount() > 0 || net.IsClient()) NoteShotEnd(PlayerSent, me, m_lastHit);   // v0.21.206
        }
        m_pendingShots = 0;
        m_lastSendMs = now;
    }

    // Replay other players' shots on their puppets.
    for (uint8_t slot = 0; slot < kMaxPlayers; ++slot) {
        Queue& q = m_queue[slot];
        // v0.18.0 (P3.5): a burst is over: end the muzzle flash (it stayed on).
        if (q.shots <= 0) { if (q.firing && now - q.lastShotMs > 250.0) { StopShots(q.firing); q.firing = nullptr; } continue; }
        if (now < q.nextMs) continue;
        APawn* pawn = SquadManager::Get().PawnForSlot(slot);
        // v0.18.0 (P3.1, P3 20:23 and the lend: the host's and another player's shots played on the pawn our PlayerController
        // drives, with its recoil and camera shake): never on the pawn we control, and another player's only on a squadmate.
        std::string drop;
        if (!pawn) drop = "no pawn for that player here";
        else if (pawn == me || pawn == eb.PlayerPawn()) drop = "that is the pawn we control";
        else if (slot != 0 && eb.IsA(pawn, "SFXPawn_Player")) drop = "its squadmate isn't here";
        if (!drop.empty()) {
            if (m_dropShotLogs < 6) { ++m_dropShotLogs; Log("PuppetFx: Player " + std::to_string(slot + 1) + "'s shots not replayed: " + drop); }
            q.shots = 0;
            continue;
        }
        if (q.firing && q.firing != pawn) StopShots(q.firing);
        PlayShot(pawn, q.hit, "remote player");
        m_lastPlayerReplayMs = now;              // v0.18.4 (X11)
        m_lastPlayerReplay = "Player " + std::to_string(slot + 1) + " on " + eb.NameWithNumber(pawn);
        q.firing = pawn;
        q.lastShotMs = now;
        --q.shots;
        q.nextMs = now + kReplayIntervalMs;
    }

    // v0.17.0 (P3.3): host enemies' shots on our copies of them.
    for (auto it = m_enemyQueue.begin(); it != m_enemyQueue.end();) {
        Queue& q = it->second;
        if (eb.IsPendingKill(it->first)) { it = m_enemyQueue.erase(it); continue; }
        if (q.shots <= 0) {                     // v0.18.0 (P3.5): stop firing once the burst is over
            if (now - q.lastShotMs > 250.0) { StopShots(it->first); it = m_enemyQueue.erase(it); continue; }
            ++it;
            continue;
        }
        if (now >= q.nextMs) {
            PlayShot(it->first, q.hit, "host enemy");
            m_lastEnemyReplayMs = now;           // v0.18.4 (X11)
            m_lastEnemyReplay = eb.NameWithNumber(it->first);
            m_lastEnemyShooter = it->first;      // v0.18.6 (T7.4)
            q.lastShotMs = now;
            --q.shots;
            q.nextMs = now + kReplayIntervalMs;
        }
        ++it;
    }

    AimTick(me);
    if (net.IsClient()) ShakeWatchTick(now);     // v0.18.4 (X11)
    HeadTick();
    CoverHoldTick();
    CoverInfoTick();

    // Probe replay.
    if (m_probeShots > 0 && now >= m_probeNextMs) {
        if (!m_probePawn || eb.IsPendingKill(m_probePawn)) { m_probeShots = 0; return; }
        FVector loc; FRotator rot; float fov = 70.0f;
        FVector hit;
        if (eb.GetCameraPOV(loc, rot, fov)) {   // aim at what we look at, 20 m out
            const double P = rot.Pitch * (6.283185307179586 / 65536.0), Y = rot.Yaw * (6.283185307179586 / 65536.0);
            hit = FVector(loc.X + static_cast<float>(std::cos(P) * std::cos(Y) * 2000.0),
                          loc.Y + static_cast<float>(std::cos(P) * std::sin(Y) * 2000.0), loc.Z + static_cast<float>(std::sin(P) * 2000.0));
        }
        PlayShot(m_probePawn, hit, "probe");
        --m_probeShots;
        m_probeNextMs = now + 80.0;
    }
}

void PuppetFx::ShakeWatchTick(double now) {
    if (now < m_nextShakeMs) return;
    m_nextShakeMs = now + 100.0;
    EngineBridge& eb = EngineBridge::Get();
    UObject* cam = eb.PC() ? Field<UObject*>(eb.PC(), PC_PlayerCamera) : nullptr;
    if (!cam || !eb.IsLiveObject(cam)) { m_shakeCount = 0; return; }
    UClass* camShake = eb.FindClass("CameraModifier_CameraShake");
    UClass* screenShake = eb.FindClass("SFXCameraModifier_ScreenShake");
    auto& mods = Field<TArray<UObject*>>(cam, Camera_ModifierList);
    int count = 0;
    std::string names;
    for (int i = 0; mods.Data && i < std::min(mods.Count, 32); ++i) {
        UObject* m = mods.Data[i];
        if (!m || !eb.IsLiveObject(m)) continue;
        if (camShake && eb.IsA(m, camShake)) {
            auto& act = Field<TArray<uint8_t>>(m, CameraShakeMod_ActiveShakes);
            if (!act.Data || act.Count <= 0 || act.Count > 64) continue;
            count += act.Count;
            UObject* src = *reinterpret_cast<UObject* const*>(act.Data + CameraShakeInst_SourceShake);   // the first one's source
            names += (names.empty() ? "" : ", ") + (src && eb.IsLiveObject(src) ? eb.FullPath(src, 6) : std::string("a camera shake"));
        } else if (screenShake && eb.IsA(m, screenShake)) {
            auto& sh = Field<TArray<uint8_t>>(m, ScreenShakeMod_Shakes);
            if (!sh.Data || sh.Count <= 0 || sh.Count > 64) continue;
            count += sh.Count;
            for (int k = 0; k < std::min(sh.Count, 4); ++k)
                names += (names.empty() ? "" : ", ") + eb.FNameToString(*reinterpret_cast<const FNameRaw*>(sh.Data + static_cast<size_t>(k) * ScreenShake_Stride + ScreenShake_ShakeName));
        }
    }
    if (count > m_shakeCount && m_shakeLogs < 40) {
        ++m_shakeLogs;
        auto ago = [&](double t) { return t > 0 ? std::to_string(static_cast<int>(now - t)) + " ms ago" : std::string("never"); };
        Log("PuppetFx: our camera shakes (" + std::to_string(count) + ": " + (names.empty() ? std::string("?") : names) + "); last replayed player shot " +
            ago(m_lastPlayerReplayMs) + (m_lastPlayerReplay.empty() ? "" : " (" + m_lastPlayerReplay + ")") + ", last host-enemy shot " + ago(m_lastEnemyReplayMs) +
            (m_lastEnemyReplay.empty() ? "" : " (" + m_lastEnemyReplay + ")") + "; " + ShakeSources(mods));
    }
    m_shakeCount = count;
}

// v0.18.6 (WORKLIST_2026-10-21 T7.6, d15 "Shepard's weapon recoil shakes the client's screen": the unnamed screen shakes
// carry no source): an unnamed shake is a copy of a weapon's FiringShake or a player pawn's HitShake (SFXWeapon.PlayFireEffects,
// SFXPawn_Player.PlayHit); each one is matched by its rotation amplitude and duration against the weapons and pawns that
// could have played it here, and the pawns whose controller is ours are named.
std::string PuppetFx::ShakeSources(const TArray<UObject*>& mods) {
    EngineBridge& eb = EngineBridge::Get();
    SquadManager& sm = SquadManager::Get();
    struct Cand { std::string name; const uint8_t* shake; };
    std::vector<Cand> cands;
    auto addProp = [&](UObject* obj, const char* prop, const std::string& label) {
        if (!obj || !eb.IsLiveObject(obj)) return;
        const int32_t off = eb.PropertyOffset(eb.ClassOf(obj), prop);
        if (off > 0) cands.push_back(Cand{ label + "." + prop, reinterpret_cast<const uint8_t*>(obj) + off });
    };
    std::string ours;
    for (APawn* p : eb.CollectPawns()) {
        if (!eb.IsA(p, "SFXPawn")) continue;
        const bool party = p == sm.PossessedPawn() || p == sm.LocalShepard() || sm.IsPartyPawn(p);
        if (eb.ControllerOf(p) == eb.PC()) ours += (ours.empty() ? "" : ", ") + eb.NameWithNumber(p);
        if (!party) continue;
        UObject* w = Field<UObject*>(p, Pawn_Weapon);
        addProp(w, "FiringShake", eb.NameWithNumber(p) + "'s " + (w ? eb.NameWithNumber(w) : std::string()));
        addProp(w, "TightAimFiringShake", eb.NameWithNumber(p) + "'s " + (w ? eb.NameWithNumber(w) : std::string()));
        if (eb.IsA(p, "SFXPawn_Player")) { addProp(p, "HitShake", eb.NameWithNumber(p)); addProp(p, "ZoomHitShake", eb.NameWithNumber(p)); }
    }
    UClass* screenShake = eb.FindClass("SFXCameraModifier_ScreenShake");
    std::string out;
    for (int i = 0; mods.Data && i < std::min(mods.Count, 32); ++i) {
        UObject* m = mods.Data[i];
        if (!m || !eb.IsLiveObject(m) || !screenShake || !eb.IsA(m, screenShake)) continue;
        auto& sh = Field<TArray<uint8_t>>(m, ScreenShakeMod_Shakes);
        for (int k = 0; sh.Data && k < std::min(sh.Count, 4); ++k) {
            const uint8_t* s = sh.Data + static_cast<size_t>(k) * ScreenShake_Stride;
            const FVector amp = *reinterpret_cast<const FVector*>(s + ScreenShake_RotAmplitude);
            const float dur = *reinterpret_cast<const float*>(s + ScreenShake_TimeDuration);
            std::string match;
            for (const Cand& c : cands) {
                const FVector ca = *reinterpret_cast<const FVector*>(c.shake + ScreenShake_RotAmplitude);
                const float cd = *reinterpret_cast<const float*>(c.shake + ScreenShake_TimeDuration);
                if (std::fabs(cd - dur) < 0.01f && (ca - amp).Size() < 1.0f) { match = c.name; break; }
            }
            char b[96];
            snprintf(b, sizeof(b), "shake %d rot amp %.0f/%.0f/%.0f for %.2f s = ", k + 1, amp.X, amp.Y, amp.Z, dur);
            out += (out.empty() ? "" : "; ") + std::string(b) + (match.empty() ? std::string("no weapon or hit shake here") : match);
        }
    }
    return (out.empty() ? std::string("no screen shakes") : out) + "; our controller drives " + (ours.empty() ? std::string("no pawn") : ours);
}

// ---------------------------------------------------------------------------
// Aiming
// ---------------------------------------------------------------------------
bool PuppetFx::SetZoomedOn(APawn* pawn, bool zoomed) {
    EngineBridge& eb = EngineBridge::Get();
    UObject* w = pawn ? Field<UObject*>(pawn, Pawn_Weapon) : nullptr;
    if (!w || eb.IsPendingKill(w) || !eb.IsA(w, "SFXWeapon")) return false;
    Parms::SetZoomed p{ zoomed ? 1u : 0u };
    const bool ok = eb.Call(w, "SetZoomed", "SFXWeapon", &p);
    if (m_aimLogs < 8) {
        ++m_aimLogs;
        Log("PuppetFx: " + eb.NameWithNumber(pawn) + (zoomed ? " aims" : " lowers its weapon") + " (SetZoomed " + (ok ? "ok" : "FAILED") +
            ", bIsZoomed now " + ((Field<uint32_t>(w, SFXWeapon_Flags3BC) & SFXWeapon_bIsZoomed) ? "1" : "0") + ")");
    }
    return ok;
}

bool PuppetFx::AimOffsetOn(APawn* pawn, float x, float y, float dt) {
    EngineBridge& eb = EngineBridge::Get();
    if (!pawn || eb.IsPendingKill(pawn) || !eb.IsA(pawn, "BioPawn")) return false;
    Parms::UpdateAimOffset p{ std::max(-1.0f, std::min(1.0f, x)), std::max(-1.0f, std::min(1.0f, y)), dt };
    return eb.Call(pawn, "UpdateAimOffset", "BioPawn", &p);
}

// Each other player's puppet: tight-aim pose when their weapon is zoomed (MovementFlags::Aiming),
// and the upper body turned toward their aim (aim yaw/pitch relative to the puppet's facing).
void PuppetFx::AimTick(APawn* me) {
    EngineBridge& eb = EngineBridge::Get();
    NetManager& net = NetManager::Get();
    const float dt = eb.DeltaSeconds();
    if (m_probeAimPawn && EngineBridge::NowMs() < m_probeAimUntilMs) AimOffsetOn(m_probeAimPawn, m_probeAimX, m_probeAimY, dt);
    if (!net.IsActive() || !eb.InMission() || !GameState::Get().Settings().showRemoteFiring.load()) return;
    for (uint8_t slot = 0; slot < kMaxPlayers; ++slot) {
        if (slot == net.MySlot()) continue;
        TransformSample s;
        APawn* pawn = SquadManager::Get().PawnForSlot(slot);
        if (!pawn || pawn == me || !SquadManager::Get().RemoteSample(slot, s)) { m_zoomPawn[slot] = nullptr; continue; }
        if (pawn != m_zoomPawn[slot]) { m_zoomPawn[slot] = pawn; m_zoomState[slot] = false; m_reloadState[slot] = false; }
        const bool zoom = (s.flags & MovementFlags::Aiming) != 0;
        if (zoom != m_zoomState[slot] && SetZoomedOn(pawn, zoom)) m_zoomState[slot] = zoom;
        // Reload: start the puppet's reload when the sender's starts, end it when theirs ends (v0.7.1: on a
        // puppet it never ended by itself, Cowork S2.16f).
        // v0.10.0: cover; aiming from cover pops up (mid-level) or leans (standing). v0.10.3 (Cowork G2a/G2b):
        // the pose needs a CoverLink slot (IsInCover() follows the link), so the copy enters cover the game's
        // way at the slot nearest to it (EnterCoverAt), retried at most once a second when there is none.
        // v0.18.84 (6 Nov session, problem 3: the host's four Throws from cover played no cast on Player 2's copy, "didn't release
        // by itself in 1.5 s (in cover, custom action 0)"): PowerCastFx takes the copy out of cover to cast standing, and the
        // cover sync here put it straight back at the nearest slot, which ended the cast; it waits while the cast plays
        if (GameState::Get().Settings().showRemoteCover.load() && pawn != m_coverHold.pawn &&   // v0.10.1: not while coverfx holds it
            !PowerCastFx::Get().CastingOn(pawn)) {
            // v0.18.0 (P3 dump 16552: the game's cover-action code read bCanBlindUp of a null weapon, 0x3BC): a copy
            // without a weapon in hand never stays in cover.
            const bool armed = Field<UObject*>(pawn, Pawn_Weapon) != nullptr;
            const bool inCover = armed && (s.flags & MovementFlags::InCover) != 0;
            if (!armed && (s.flags & MovementFlags::InCover) && m_unarmedCoverLogs < 4) {
                ++m_unarmedCoverLogs;
                Log("PuppetFx: " + eb.NameWithNumber(pawn) + " has no weapon in hand; it stays out of cover (the game's cover code needs one)");
            }
            const uint8_t wantType = !inCover ? 0 : (s.flags & MovementFlags::Crouched) ? CoverType_MidLevel : CoverType_Standing;
            const bool linked = Field<UObject*>(pawn, BioPawn_CurrentLink) != nullptr;
            const double now = EngineBridge::NowMs();
            // v0.21.208 (me3-qa 004370: the host in standing cover, its copy low at CoverLink_97 slot 0 for 25 s): a linked copy has its
            // slot's type. After 500 ms of another type it moves to a slot of its player's type, if one is in reach.
            const bool typeOff = wantType && linked && Field<uint8_t>(pawn, BioPawn_CoverType) != wantType;
            if (!typeOff) m_coverOffMs[slot] = 0;
            else if (m_coverOffMs[slot] <= 0) m_coverOffMs[slot] = now;
            if (typeOff && now - m_coverOffMs[slot] >= 500.0 && now >= m_coverRetryMs[slot]) {
                m_coverRetryMs[slot] = now + 1000.0;
                const uint8_t had = Field<uint8_t>(pawn, BioPawn_CoverType);
                BuildCoverSlots();
                float d = 0.0f;
                const CoverSlotRef* to = NearestCoverSlot(pawn, wantType, d);
                const bool found = to && !(to->link == Field<UObject*>(pawn, BioPawn_CurrentLink) && to->slot == Field<int32_t>(pawn, BioPawn_CurrentSlotIdx));
                if (found) {
                    LeaveCoverOn(pawn);
                    EnterCoverAt(pawn, wantType, CoverAction_Default, "its player's cover type");
                }
                if (m_coverTypeLogs++ < 30)
                    Log("PuppetFx: " + eb.NameWithNumber(pawn) + " was in cover of type " + std::to_string(had) + ", its player in " + std::to_string(wantType) +
                        " (1 standing, 2 low): " + (found ? "moved to a slot " + std::to_string(static_cast<int>(d)) + " units away, now type " +
                        std::to_string(Field<uint8_t>(pawn, BioPawn_CoverType)) : std::string("no such slot in reach; left there")));
            } else if (wantType && !linked && now >= m_coverRetryMs[slot]) {
                m_coverRetryMs[slot] = now + 1000.0;
                EnterCoverAt(pawn, wantType, CoverAction_Default, "remote player");
                // v0.21.211 (me3-qa 004402: low for 1.0 s at the corner of CoverLink_96 and 97, the copy still on its way there): looked at again after 250 ms
                if (Field<UObject*>(pawn, BioPawn_CurrentLink) && Field<uint8_t>(pawn, BioPawn_CoverType) != wantType) {
                    m_coverRetryMs[slot] = now + 250.0;
                    m_coverOffMs[slot] = now - 250.0;
                }
            } else if (!wantType && (linked || Field<uint8_t>(pawn, BioPawn_CoverType) != 0)) {
                LeaveCoverOn(pawn);
                m_coverRetryMs[slot] = 0;
                if (m_aimLogs < 8) { ++m_aimLogs; Log("PuppetFx: " + eb.NameWithNumber(pawn) + " leaves cover"); }
            }
            const uint8_t type = Field<uint8_t>(pawn, BioPawn_CoverType);   // the slot's own type when linked
            // v0.21.210 (me3-qa 004392): the player's own cover action. Until then aiming or firing popped the copy up (low) or leaned it right
            // (standing), so a player who fired blind from behind its cover, crouched, stood up on the other screens, the host's too.
            const uint8_t sent = static_cast<uint8_t>((s.flags & MovementFlags::CoverActionMask) >> MovementFlags::CoverActionShift);
            const uint8_t wantAction = (!type || !wantType || (sent > CoverAction_PeekUp && sent != CoverAction_Aimback)) ? CoverAction_Default : sent;
            if (type && Field<uint8_t>(pawn, BioPawn_CoverAction) != wantAction) {
                const uint8_t dir = wantAction == CoverAction_BlindLeft || wantAction == CoverAction_LeanLeft || wantAction == CoverAction_PeekLeft ? 1
                                  : wantAction == CoverAction_BlindRight || wantAction == CoverAction_LeanRight || wantAction == CoverAction_PeekRight ? 2 : 0;
                if (dir && Field<uint8_t>(pawn, BioPawn_CoverDirection) != dir) {
                    Parms::SetCoverByte d{ dir, {} };
                    eb.Call(pawn, "SetCoverDirection", "BioPawn", &d);
                }
                Parms::SetCoverByte c{ wantAction, {} };
                eb.Call(pawn, "SetCoverAction", "BioPawn", &c);
                if (wantAction >= CoverAction_BlindLeft && wantAction <= CoverAction_BlindUp && m_coverActionLogs++ < 30)
                    Log("PuppetFx: " + eb.NameWithNumber(pawn) + " cover action " + std::to_string(wantAction) +
                        " as its player's (1 2 6 blind left right up, 3 4 lean left right, 5 pop up)");
            }
        }
        QuietWeapon(pawn);   // v0.21.214: before any reload of it
        const bool reload = (s.flags & MovementFlags::Reloading) != 0;
        if (reload && !m_reloadState[slot]) ReloadOn(pawn, "remote player");
        if (!reload && m_reloadState[slot]) EndReloadSoon(pawn, 0.0);   // v0.7.1: the sender finished
        m_reloadState[slot] = reload;
        const int16_t dyaw = static_cast<int16_t>(s.aimYaw - eb.Rotation(pawn).Yaw);    // wraps to -32768..32767
        const int16_t pitch = static_cast<int16_t>(s.aimPitch);
        const float yawDeg = dyaw * (360.0f / 65536.0f), pitchDeg = pitch * (360.0f / 65536.0f);
        AimOffsetOn(pawn, yawDeg / m_aimScaleDeg, pitchDeg / m_aimScaleDeg, dt);
    }
}

// v0.21.214 (E4416-1): a copy's shots and reloads are its player's, replayed; its own weapon must never want a reload. With a trigger held
// (InventoryManager.PendingFire) and an empty magazine it does, and together with our replayed reload (custom action 9) the game's script
// goes Reloading -> Active -> Reloading without end. Either half alone breaks that circle; both are kept off every tick.
void PuppetFx::QuietWeapon(APawn* pawn) {
    EngineBridge& eb = EngineBridge::Get();
    if (m_guardOff) return;                      // probe copyguard off
    if (m_jamRaw && pawn == m_jamPawn) return;   // probe copyjam raw: the state as it was before v0.21.214
    UObject* w = Field<UObject*>(pawn, Pawn_Weapon);
    if (!w || !eb.IsLiveObject(w) || eb.IsPendingKill(w) || !eb.IsA(w, "SFXWeapon")) return;
    // v0.21.215: SFXWeapon.CanReload is false without this flag, so Active.BeginState never goes on to Reloading, also for a gun with one shot
    uint32_t& flags = Field<uint32_t>(w, SFXWeapon_Flags10B4);
    if (flags & SFXWeapon_bWeaponCanBeReloaded) {
        flags &= ~SFXWeapon_bWeaponCanBeReloaded;
        m_quietGuns[w] = { pawn, EngineBridge::NowMs() };
    } else {
        auto it = m_quietGuns.find(w);   // not there: the game's own setting (a gun that never reloads), left alone
        if (it != m_quietGuns.end()) it->second = { pawn, EngineBridge::NowMs() };
    }
    int32_t& used = Field<int32_t>(w, SFXWeapon_AmmoUsedCount);
    const int32_t wasUsed = used;
    if (used > 0) used = 0;
    int held = -1;
    UObject* im = Field<UObject*>(pawn, Pawn_InvManager);
    if (im && eb.IsLiveObject(im) && !eb.IsPendingKill(im) && eb.IsA(im, "InventoryManager")) {
        int32_t* data = Field<int32_t*>(im, InventoryManager_PendingFire);
        const int32_t n = Field<int32_t>(im, InventoryManager_PendingFire + 8);
        if (data && n > 0 && n <= 16)
            for (int32_t i = 0; i < n; ++i) if (data[i]) { held = i; data[i] = 0; }
    }
    if ((held >= 0 || wasUsed > 0) && m_quietLogs < 40) {
        ++m_quietLogs;
        Log("PuppetFx: " + eb.NameWithNumber(pawn) + "'s own " + eb.NameWithNumber(w) + " had " +
            (held >= 0 ? "fire mode " + std::to_string(held) + " held" : std::string("no trigger held")) + " and " + std::to_string(wasUsed) +
            " shot(s) used (cover action " + std::to_string(Field<uint8_t>(pawn, BioPawn_CoverAction)) + "); released and full again");
    }
}

// v0.21.230 (E4506-1): the Adas rifle's electric effect ran on at the hand of our copy of Shepard while a talk hid the rifle itself
void PuppetFx::HiddenGunFxTick(double now) {
    if (now < m_gunFxNextMs || !NetManager::Get().IsClient()) return;
    m_gunFxNextMs = now + 500.0;
    EngineBridge& eb = EngineBridge::Get();
    APawn* shep = SquadManager::Get().HostShepardPuppet();
    if (!shep || !eb.IsLiveObject(shep) || eb.IsPendingKill(shep) || !eb.IsA(shep, "SFXPawn")) return;
    UObject* w = Field<UObject*>(shep, Pawn_Weapon);
    if (!w || !eb.IsLiveObject(w) || eb.IsPendingKill(w) || eb.Name(eb.ClassOf(w)) != std::string("SFXWeapon_AssaultRifle_Quarian")) return;
    UObject* mesh = Field<UObject*>(w, Weapon_Mesh);
    const bool hidden = (Field<uint32_t>(w, Actor_Flags25C) & Actor_bHidden) != 0 ||
                        (mesh && eb.IsLiveObject(mesh) && (Field<uint32_t>(mesh, PrimComp_HiddenFlags) & PrimComp_bHidden));
    if (!hidden) { m_gunFxEnded = nullptr; return; }
    const bool ok = eb.Call(w, "EndWeaponCrust", "SFXWeapon_AssaultRifle_Quarian", nullptr);   // does nothing when it isn't on
    if (m_gunFxEnded == w) return;
    m_gunFxEnded = w;
    if (m_gunFxLogs++ < 20) Log("PuppetFx: " + eb.NameWithNumber(w) + " of the host's Shepard is hidden: its electric effect " + (ok ? "is off too" : "could not be ended"));
}

void PuppetFx::QuietGunsTick(double now) {
    if (m_quietGuns.empty()) return;
    EngineBridge& eb = EngineBridge::Get();
    APawn* mine = LocalShooter();   // v0.21.217 (E4426-1): not PlayerPawn(): with no squadmate that is the host's copy, still a copy
    for (auto it = m_quietGuns.begin(); it != m_quietGuns.end();) {
        UObject* w = it->first;
        if (!eb.IsLiveObject(w) || eb.IsPendingKill(w) || !eb.IsA(w, "SFXWeapon")) { it = m_quietGuns.erase(it); continue; }
        if (!m_guardOff && it->second.pawn != mine && now - it->second.lastMs < 500.0) { ++it; continue; }
        Field<uint32_t>(w, SFXWeapon_Flags10B4) |= SFXWeapon_bWeaponCanBeReloaded;
        if (m_reloadLogs < 200) {   // v0.21.216
            ++m_reloadLogs;
            Log("PuppetFx: " + eb.NameWithNumber(w) + " can be reloaded by the game again (" + (it->second.pawn == mine ? "we play its owner" : "its owner is no copy now") + ")");
        }
        it = m_quietGuns.erase(it);
    }
}

// v0.21.215 (me3-qa 004419: the hang doesn't come every time): the state of 004416's dump made on purpose on a copy: magazine used up, custom
// action 9 running, trigger held. `copyjam <tag>` as the mod runs now (the game must go on); `copyjam <tag> raw` with the guard off for 4 s:
// expected to hang this game for good, tests only.
// v0.21.216: the gun's mode and the held trigger (-1: none), for copyjam's lines: without a held trigger a run says nothing about the hang
static std::string TriggerText(APawn* pawn, UObject* w) {
    EngineBridge& eb = EngineBridge::Get();
    int held = -1;
    UObject* im = Field<UObject*>(pawn, Pawn_InvManager);
    if (im && eb.IsLiveObject(im) && !eb.IsPendingKill(im) && eb.IsA(im, "InventoryManager")) {
        const int32_t* data = Field<int32_t*>(im, InventoryManager_PendingFire);
        const int32_t n = Field<int32_t>(im, InventoryManager_PendingFire + 8);
        if (data && n > 0 && n <= 16) for (int32_t i = 0; i < n; ++i) if (data[i]) held = i;
    }
    return "trigger held " + std::to_string(held) + ", fire mode " + std::to_string(Field<uint8_t>(w, Weapon_CurrentFireMode));
}

void PuppetFx::ProbeCopyJam(const std::string& args) {
    EngineBridge& eb = EngineBridge::Get();
    char tag[64] = {0}, mode[16] = {0};
    if (sscanf(args.c_str(), "%63s %15s", tag, mode) < 1) { Log("PuppetFx: copyjam <tag> [raw]"); return; }
    APawn* p = FindTagged(tag);
    UObject* w = p ? Field<UObject*>(p, Pawn_Weapon) : nullptr;
    if (!p || p == eb.PlayerPawn() || !w || !eb.IsLiveObject(w) || eb.IsPendingKill(w) || !eb.IsA(w, "SFXWeapon")) {
        Log(std::string("PuppetFx: copyjam: '") + tag + "' is no copy with a weapon in hand");
        return;
    }
    m_jamPawn = p;
    m_jamRaw = std::string(mode) == "raw";
    m_jamUntilMs = EngineBridge::NowMs() + 4000.0;
    m_jamTicks = 0;
    if (m_jamRaw) {
        auto it = m_quietGuns.find(w);
        if (it != m_quietGuns.end()) { Field<uint32_t>(w, SFXWeapon_Flags10B4) |= SFXWeapon_bWeaponCanBeReloaded; m_quietGuns.erase(it); }
    }
    Parms::BoolReturn mag{};   // an int here: SFXWeapon.GetMagazineSize
    eb.Call(w, "GetMagazineSize", "SFXWeapon", &mag);
    const int32_t size = static_cast<int32_t>(mag.ReturnValue);
    Field<int32_t>(w, SFXWeapon_AmmoUsedCount) = size > 0 ? size : 1;
    Log("PuppetFx: copyjam: " + eb.NameWithNumber(p) + "'s " + eb.NameWithNumber(w) + " (magazine " + std::to_string(size) + ") emptied, reload and trigger next, guard " +
        (m_jamRaw ? "OFF: this game is expected to hang now" : "on"));
    ReloadOn(p, "copyjam");
    Field<uint8_t>(w, Weapon_CurrentFireMode) = 0;   // v0.21.216: as in 004416's dump
    Parms::PCFire f{ Field<uint8_t>(w, SFXWeapon_DefaultFireMode) };
    eb.Call(p, "StartFire", "Pawn", &f);
    Log("PuppetFx: copyjam: after StartFire(" + std::to_string(f.FireModeNum) + "): " + TriggerText(p, w) + ", " +
        std::to_string(Field<int32_t>(w, SFXWeapon_AmmoUsedCount)) + " shot(s) used, custom action " + std::to_string(Field<int>(p, BioPawn_CurrentCustomAction)));
}

// v0.21.217 (me3-qa): the whole guard of the copies' guns (QuietWeapon) off and on, to show the hang and the fix in one build. Off can hang
// this game for good at the host's first blind fire from low cover; tests only.
void PuppetFx::ProbeCopyGuard(const std::string& args) {
    char mode[16] = {0};
    sscanf(args.c_str(), "%15s", mode);
    const std::string m = mode;
    if (m == "on" || m == "off") m_guardOff = m == "off";
    else if (!m.empty()) { Log("copyguard: on|off expected, not '" + m + "'"); return; }
    if (!m.empty()) m_quietLogs = 0;
    Log(std::string("copyguard: ") + (m_guardOff ? "OFF: copies' guns may hold a trigger, run empty and reload (this game can hang)" : "on") +
        "; guns held back now: " + std::to_string(m_quietGuns.size()));
}

void PuppetFx::JamTick(double now) {
    if (!m_jamPawn) return;
    EngineBridge& eb = EngineBridge::Get();
    const bool live = eb.IsLiveObject(m_jamPawn) && !eb.IsPendingKill(m_jamPawn);
    UObject* w = live ? Field<UObject*>(m_jamPawn, Pawn_Weapon) : nullptr;
    const bool gun = w && eb.IsLiveObject(w) && !eb.IsPendingKill(w) && eb.IsA(w, "SFXWeapon");
    ++m_jamTicks;
    if (gun && (m_jamTicks <= 20 || now >= m_jamUntilMs)) {
        Parms::NameReturn st{};
        eb.Call(w, "GetStateName", "Object", &st);
        Log("PuppetFx: copyjam: tick " + std::to_string(m_jamTicks) + ": the gun in state " + eb.FNameToString(st.ReturnValue) + ", custom action " +
            std::to_string(Field<int>(m_jamPawn, BioPawn_CurrentCustomAction)) + ", " + std::to_string(Field<int32_t>(w, SFXWeapon_AmmoUsedCount)) + " shot(s) used, " + TriggerText(m_jamPawn, w));
    }
    if (live && now < m_jamUntilMs) return;
    Log(std::string("PuppetFx: copyjam: DONE, the game goes on (guard ") + (m_jamRaw ? "off)" : "on)"));
    if (live) {
        Parms::PawnStopFire sf{ gun ? Field<uint8_t>(w, SFXWeapon_DefaultFireMode) : uint8_t{0} };
        eb.Call(m_jamPawn, "StopFire", "Pawn", &sf);
    }
    m_jamPawn = nullptr;
    m_jamRaw = false;
}

bool PuppetFx::ReloadOn(APawn* pawn, const char* why) {
    EngineBridge& eb = EngineBridge::Get();
    if (!pawn || eb.IsPendingKill(pawn) || !eb.IsA(pawn, "BioPawn")) return false;
    if (pawn != LocalShooter()) QuietWeapon(pawn);
    Parms::NoParms p{};
    const bool ok = eb.Call(pawn, "ReloadWeapon", "BioPawn", &p);
    if (ok) EndReloadSoon(pawn, std::string(why) == "probe" ? 2500.0 : 4000.0);   // safety net
    if (m_reloadLogs < 200) {   // v0.21.215: its own count (the 8 shared with the aim lines hid 004419's last rounds)
        ++m_reloadLogs;
        Log("PuppetFx: " + eb.NameWithNumber(pawn) + " reloads (" + why + ", ReloadWeapon " + (ok ? "ok" : "FAILED") +
            ", custom action now " + std::to_string(Field<int>(pawn, BioPawn_CurrentCustomAction)) + ")");
    }
    return ok;
}

void PuppetFx::EndReloadSoon(APawn* pawn, double inMs) {
    const double at = EngineBridge::NowMs() + inMs;
    for (ReloadEnd& e : m_reloadEnds) if (e.pawn == pawn) { e.atMs = std::min(e.atMs, at); return; }
    m_reloadEnds.push_back({ pawn, at, EngineBridge::Get().WorldEpoch() });
}

// A puppet's reload doesn't end by itself (Cowork S2.16f: custom action 9 two minutes later), so end
// it when the sender's ends or after a few seconds: BioPawn.EndCustomAction() = DoCustomAction(0).
void PuppetFx::ReloadEndTick() {
    EngineBridge& eb = EngineBridge::Get();
    const double now = EngineBridge::NowMs();
    for (auto it = m_reloadEnds.begin(); it != m_reloadEnds.end();) {
        if (now < it->atMs) { ++it; continue; }
        APawn* p = it->pawn;
        const bool live = it->epoch == eb.WorldEpoch() && SquadManager::Get().IsLivePawn(p) && !eb.IsPendingKill(p);
        if (live && Field<int>(p, BioPawn_CurrentCustomAction) == BioPawn_CustomActionReload) {
            Parms::NoParms np{};
            eb.Call(p, "EndCustomAction", "BioPawn", &np);
            if (m_reloadLogs < 200) {
                ++m_reloadLogs;
                Log("PuppetFx: " + eb.NameWithNumber(p) + " reload ended (EndCustomAction; custom action now " +
                    std::to_string(Field<int>(p, BioPawn_CurrentCustomAction)) + ")");
            }
        }
        it = m_reloadEnds.erase(it);
    }
}

void PuppetFx::ProbeReload(const std::string& args) {
    APawn* p = FindTagged(args);
    if (!p) { Log("PuppetFx: reloadfx: no pawn '" + args + "'"); return; }
    m_aimLogs = 0;
    ReloadOn(p, "probe");
}

APawn* PuppetFx::FindTagged(const std::string& tag) {
    EngineBridge& eb = EngineBridge::Get();
    if (tag == "player") return eb.PlayerPawn();   // v0.10.2: our own Shepard (coverinfo in real cover)
    for (APawn* p : eb.CollectPawns())
        if (eb.FNameToString(eb.TagOf(p)) == tag || eb.NameWithNumber(p) == tag) return p;
    return nullptr;
}

void PuppetFx::ProbeAimPose(const std::string& args) {
    char tag[64] = {0};
    int on = 1;
    if (sscanf(args.c_str(), "%63s %d", tag, &on) < 1) { Log("PuppetFx: aimpose <tag> <0|1>"); return; }
    APawn* p = FindTagged(tag);
    if (!p) { Log(std::string("PuppetFx: aimpose: no pawn '") + tag + "'"); return; }
    m_aimLogs = 0;
    SetZoomedOn(p, on != 0);
}

void PuppetFx::ProbeAimOffset(const std::string& args) {
    char tag[64] = {0};
    float x = 0, y = 0;
    if (sscanf(args.c_str(), "%63s %f %f", tag, &x, &y) < 3) { Log("PuppetFx: aimoffset <tag> <x -1..1> <y -1..1>"); return; }
    APawn* p = FindTagged(tag);
    if (!p) { Log(std::string("PuppetFx: aimoffset: no pawn '") + tag + "'"); return; }
    m_probeAimPawn = p;
    m_probeAimX = x;
    m_probeAimY = y;
    m_probeAimUntilMs = EngineBridge::NowMs() + 5000.0;
    const bool ok = AimOffsetOn(p, x, y, 0.016f);
    char line[160];
    snprintf(line, sizeof(line), "PuppetFx: aimoffset %s (%.2f, %.2f) held 5 s: UpdateAimOffset %s", EngineBridge::Get().NameWithNumber(p).c_str(),
             x, y, ok ? "ok" : "FAILED");
    Log(line);
}

void PuppetFx::ProbeAimScale(const std::string& args) {
    const float d = static_cast<float>(atof(args.c_str()));
    if (d >= 10.0f && d <= 360.0f) m_aimScaleDeg = d;
    Log("PuppetFx: aim offset 1.0 = " + std::to_string(static_cast<int>(m_aimScaleDeg)) + " degrees");
}


// ---------------------------------------------------------------------------
// Head look-at (v0.10.0 item 6.6)
// ---------------------------------------------------------------------------
UObject* PuppetFx::LookAtModule(APawn* pawn) {
    EngineBridge& eb = EngineBridge::Get();
    if (!pawn || eb.IsPendingKill(pawn)) return nullptr;
    auto& mods = Field<TArray<UObject*>>(pawn, Actor_Modules);
    if (!mods.Data || mods.Count <= 0 || mods.Count > 64) return nullptr;
    for (int32_t i = 0; i < mods.Count; ++i) {
        UObject* m = mods.Data[i];
        if (m && !eb.IsPendingKill(m) && eb.IsA(m, "SFXModule_LookAt")) return m;
    }
    return nullptr;
}

// Clear the look-at flags and target (Kismet's BioSeqAct_SetLookAtTarget path: ChangeTarget with the
// default rank). oldFlags receives the flags word before the change.
bool PuppetFx::StillHead(APawn* pawn, uint32_t* oldFlags, const char* why) {
    EngineBridge& eb = EngineBridge::Get();
    UObject* m = LookAtModule(pawn);
    if (!m) return false;
    uint32_t& flags = Field<uint32_t>(m, LookAtModule_Flags);
    if (oldFlags) *oldFlags = flags;
    UObject* had = Field<UObject*>(m, LookAtModule_Target);
    flags &= ~(LookAt_bEnableTargeting | LookAt_bAutoLookAtPlayer);
    Parms::ChangeLookAtTarget p{ nullptr, 0, {}, 99999 };
    const bool ok = eb.Call(m, "ChangeTarget", "SFXModule_LookAt", &p);
    if (m_headLogs < 8) {
        ++m_headLogs;
        Log("PuppetFx: " + eb.NameWithNumber(pawn) + " head stops tracking (" + why + "; target was " +
            (had ? eb.NameWithNumber(had) : std::string("none")) + ", ChangeTarget(None) " + (ok ? "ok" : "FAILED") + ")");
    }
    return ok;
}

void PuppetFx::RestoreHeads() {
    EngineBridge& eb = EngineBridge::Get();
    for (auto& h : m_heads) {
        if (h.pawn && h.epoch == eb.WorldEpoch() && SquadManager::Get().IsLivePawn(h.pawn) && LookAtModule(h.pawn) == h.module) {
            Field<uint32_t>(h.module, LookAtModule_Flags) |= h.oldFlags & (LookAt_bEnableTargeting | LookAt_bAutoLookAtPlayer);
            Log("PuppetFx: " + eb.NameWithNumber(h.pawn) + " head look-at restored");
        }
        h = StillHeadState{};
    }
}

// Every 250 ms: each other player's character keeps a still head (something may set a target again,
// e.g. Kismet or the module's own auto look-at; that is logged and cleared).
void PuppetFx::HeadTick() {
    EngineBridge& eb = EngineBridge::Get();
    NetManager& net = NetManager::Get();
    const double now = EngineBridge::NowMs();
    if (now < m_nextHeadMs) return;
    m_nextHeadMs = now + 250.0;
    if (!net.IsActive() || !GameState::Get().Settings().stillRemoteHeads.load()) {
        for (const auto& h : m_heads) if (h.pawn) { RestoreHeads(); break; }
        return;
    }
    for (uint8_t slot = 0; slot < kMaxPlayers; ++slot) {
        StillHeadState& h = m_heads[slot];
        APawn* pawn = slot == net.MySlot() ? nullptr : SquadManager::Get().PawnForSlot(slot);
        if (pawn == SquadManager::Get().PossessedPawn() || pawn == eb.PlayerPawn()) pawn = nullptr;   // never our own
        if (pawn != h.pawn || h.epoch != eb.WorldEpoch()) {
            h = StillHeadState{};
            if (!pawn) continue;
            uint32_t old = 0;
            if (!StillHead(pawn, &old, "other player's character")) continue;
            h.pawn = pawn; h.module = LookAtModule(pawn); h.oldFlags = old; h.epoch = eb.WorldEpoch();
            continue;
        }
        if (h.module && Field<UObject*>(h.module, LookAtModule_Target)) StillHead(pawn, nullptr, "a look-at target came back");
    }
}

void PuppetFx::ProbeLookAt(const std::string& args) {
    EngineBridge& eb = EngineBridge::Get();
    char tag[64] = {0}, mode[16] = {0};
    if (sscanf(args.c_str(), "%63s %15s", tag, mode) < 1) { Log("PuppetFx: lookat <tag> [still|restore]"); return; }
    APawn* p = FindTagged(tag);
    if (!p) { Log(std::string("PuppetFx: lookat: no pawn '") + tag + "'"); return; }
    UObject* m = LookAtModule(p);
    if (!m) { Log("PuppetFx: lookat: " + eb.NameWithNumber(p) + " has no SFXModule_LookAt in Actor.Modules"); return; }
    if (!strcmp(mode, "still")) { m_headLogs = 0; StillHead(p, nullptr, "probe"); }
    else if (!strcmp(mode, "restore")) Field<uint32_t>(m, LookAtModule_Flags) |= LookAt_bEnableTargeting | LookAt_bAutoLookAtPlayer;
    const uint32_t f = Field<uint32_t>(m, LookAtModule_Flags);
    UObject* t = Field<UObject*>(m, LookAtModule_Target);
    char line[256];
    snprintf(line, sizeof(line), "PuppetFx: lookat %s: module %s, target %s, bEnableLookAtTargeting %d, bAutoLookAtPlayer %d, controllers %d",
             eb.NameWithNumber(p).c_str(), eb.NameWithNumber(m).c_str(), t ? eb.NameWithNumber(t).c_str() : "none",
             (f & LookAt_bEnableTargeting) ? 1 : 0, (f & LookAt_bAutoLookAtPlayer) ? 1 : 0, Field<TArray<UObject*>>(m, LookAtModule_Controllers).Count);
    Log(line);
}



// ---------------------------------------------------------------------------
// Cover through a CoverLink slot (v0.10.3)
// ---------------------------------------------------------------------------
static constexpr float kCoverSlotReach = 150.0f;   // a slot this close to the copy is "where the player is in cover"
static constexpr float kCoverSpanReach = 100.0f;   // v0.21.233: with none, the wall between two slots, this far beside their line

// Every slot of every CoverLink in this world (WorldInfo.CoverList), rebuilt per world and at most every
// 10 s (streaming levels add links).
void PuppetFx::BuildCoverSlots() {
    EngineBridge& eb = EngineBridge::Get();
    const double now = EngineBridge::NowMs();
    if (m_coverSlotsEpoch == eb.WorldEpoch() && now - m_coverSlotsBuiltMs < 10000.0) return;
    m_coverSlotsEpoch = eb.WorldEpoch();
    m_coverSlotsBuiltMs = now;
    m_coverSlots.clear();
    UObject* wi = eb.WorldInfo();
    if (!wi) return;
    int links = 0;
    for (UObject* link = Field<UObject*>(wi, WorldInfo_CoverList); link && links < 4000; link = Field<UObject*>(link, CoverLink_NextCoverLink), ++links) {
        if (eb.IsPendingKill(link)) continue;
        const TArrayRaw& slots = Field<TArrayRaw>(link, CoverLink_Slots);
        for (int32_t i = 0; i < slots.Count && i < 64 && m_coverSlots.size() < 20000; ++i) {
            Parms::GetSlotLocation g{ i, 0u, {} };
            if (!eb.Call(link, "GetSlotLocation", "CoverLink", &g)) break;
            CoverSlotRef r;
            r.link = link;
            r.slot = i;
            r.at = FVector(g.ReturnValue.X, g.ReturnValue.Y, g.ReturnValue.Z);
            if (slots.Data) r.type = reinterpret_cast<const uint8_t*>(slots.Data)[static_cast<size_t>(i) * CoverSlot_Stride + CoverSlot_CoverType];   // v0.21.208
            m_coverSlots.push_back(r);
        }
    }
    if (m_coverLogs < 12) {
        ++m_coverLogs;
        Log("PuppetFx: " + std::to_string(m_coverSlots.size()) + " cover slots on " + std::to_string(links) + " cover links in this world");
    }
}

// v0.21.210 (me3-qa 004386): a pawn's cover type isn't its slot's: BioPawn.SetCoverInfoFromLocation takes the span from the slot to the next
// one (the last slot: from the one before), and FindCoverType the type of the end the pawn stands at (within 10 %), between them the lower
// cover (the higher ECoverType). A link's slots stand in m_coverSlots one after the other (BuildCoverSlots).
uint8_t PuppetFx::CoverTypeAt(size_t i, const FVector& at) const {
    const CoverSlotRef& r = m_coverSlots[i];
    const bool next = i + 1 < m_coverSlots.size() && m_coverSlots[i + 1].link == r.link;
    const bool prev = i > 0 && m_coverSlots[i - 1].link == r.link;
    if (!next && !prev) return r.type;
    const CoverSlotRef& left = next ? r : m_coverSlots[i - 1];
    const CoverSlotRef& right = next ? m_coverSlots[i + 1] : r;
    const FVector span = right.at - left.at, to = at - left.at;
    const float len = span.Size(), flat = span.Size2D();
    if (len < 1.0f || flat < 1.0f) return r.type;
    const float pct = (to.X * span.X + to.Y * span.Y + to.Z * span.Z) / len / flat;
    if (pct <= 0.1f) return left.type;
    if (pct >= 0.9f) return right.type;
    return std::max(left.type, right.type);
}

const PuppetFx::CoverSlotRef* PuppetFx::NearestCoverSlot(APawn* pawn, uint8_t type, float& dist) {
    const FVector at = EngineBridge::Get().Location(pawn);
    const CoverSlotRef* best = nullptr;
    dist = kCoverSlotReach;
    for (size_t i = 0; i < m_coverSlots.size(); ++i) {
        const CoverSlotRef& r = m_coverSlots[i];
        const FVector d = r.at - at;
        if (std::fabs(d.Z) > 120.0f) continue;
        const float d2 = d.Size2D();
        if (d2 >= dist || (type && CoverTypeAt(i, at) != type)) continue;
        dist = d2; best = &r;
    }
    if (best) return best;
    // v0.21.233 (E4517-1): the middle of a long wall. The left slot stands for the span (SetCoverInfoFromLocation goes from it to the next)
    dist = kCoverSpanReach;
    for (size_t i = 0; i + 1 < m_coverSlots.size(); ++i) {
        const CoverSlotRef& l = m_coverSlots[i];
        const CoverSlotRef& r = m_coverSlots[i + 1];
        if (l.link != r.link || r.slot != l.slot + 1) continue;
        const FVector span = r.at - l.at, to = at - l.at;
        const float len2 = span.X * span.X + span.Y * span.Y;
        if (len2 < 1.0f) continue;
        const float pct = (to.X * span.X + to.Y * span.Y) / len2;
        if (pct <= 0.0f || pct >= 1.0f || std::fabs(to.Z - span.Z * pct) > 120.0f) continue;
        const float side = std::fabs(to.X * span.Y - to.Y * span.X) / std::sqrt(len2);
        if (side >= dist || (type && CoverTypeAt(i, at) != type)) continue;
        dist = side; best = &l;
    }
    return best;
}

bool PuppetFx::EnterCoverAt(APawn* pawn, uint8_t type, uint8_t action, const char* why) {
    EngineBridge& eb = EngineBridge::Get();
    BuildCoverSlots();
    float bestD = 0.0f;
    const CoverSlotRef* best = NearestCoverSlot(pawn, type, bestD);   // v0.21.208: its own cover type first
    if (!best) best = NearestCoverSlot(pawn, 0, bestD);
    if (!best || eb.IsPendingKill(best->link)) {
        SetCover(pawn, type, action);   // the v0.10.0 fallback: the bytes only (the pose may not change)
        if (m_coverLogs < 12) {
            ++m_coverLogs;
            Log("PuppetFx: " + eb.NameWithNumber(pawn) + " (" + why + "): no cover slot or wall between two within " + std::to_string(static_cast<int>(kCoverSlotReach)) +
                " units; set CoverType " + std::to_string(type) + " only");
        }
        return false;
    }
    Parms::SetCoverInfoFromLocation s{ best->link, best->slot };
    eb.Call(pawn, "SetCoverInfoFromLocation", "BioPawn", &s);
    Parms::SetCoverByte a{ action, {} };
    eb.Call(pawn, "SetCoverAction", "BioPawn", &a);
    Parms::CoverLinkClaim c{ pawn, best->slot, 0u };
    eb.Call(best->link, "Claim", "CoverLink", &c);
    Parms::BoolReturn in{};
    eb.Call(pawn, "IsInCover", "BioPawn", &in);
    const bool between = (best->at - eb.Location(pawn)).Size2D() >= kCoverSlotReach;   // v0.21.233
    if (m_coverLogs < 12 || (between && m_coverSpanLogs++ < 12)) {
        ++m_coverLogs;
        Log("PuppetFx: " + eb.NameWithNumber(pawn) + " (" + why + ") enters cover " + (between ? "between two slots, from " : "at ") + eb.NameWithNumber(best->link) + " slot " +
            std::to_string(best->slot) + " (" + std::to_string(static_cast<int>(bestD)) + " units away, the slot's type " + std::to_string(best->type) +
            ", asked " + std::to_string(type) + "): CoverType " +
            std::to_string(Field<uint8_t>(pawn, BioPawn_CoverType)) + ", Claim " + (c.ReturnValue ? "ok" : "refused") +
            ", IsInCover() " + (in.ReturnValue ? "1" : "0"));
    }
    return true;
}

void PuppetFx::LeaveCoverOn(APawn* pawn) {
    EngineBridge& eb = EngineBridge::Get();
    if (Field<UObject*>(pawn, BioPawn_CurrentLink)) eb.Call(pawn, "LeaveCover", "BioPawn", nullptr);   // unclaims, clears link/type/action
    if (Field<uint8_t>(pawn, BioPawn_CoverType) != 0 || Field<uint8_t>(pawn, BioPawn_CoverAction) != 0) SetCover(pawn, 0, 0);
}
// ---------------------------------------------------------------------------
// Cover probe (v0.10.1)
// ---------------------------------------------------------------------------
void PuppetFx::SetCover(APawn* pawn, uint8_t type, uint8_t action) {
    EngineBridge& eb = EngineBridge::Get();
    Parms::SetCoverByte t{ type, {} };
    eb.Call(pawn, "SetCoverType", "BioPawn", &t);
    Parms::SetCoverByte a{ action, {} };
    eb.Call(pawn, "SetCoverAction", "BioPawn", &a);
}

void PuppetFx::EndCoverHold(const char* why) {
    EngineBridge& eb = EngineBridge::Get();
    CoverHold h = m_coverHold;
    m_coverHold = CoverHold{};
    if (!h.pawn) return;
    if (h.epoch != eb.WorldEpoch() || eb.IsPendingKill(h.pawn)) { Log(std::string("PuppetFx: coverfx hold ended (") + why + "; pawn gone)"); return; }
    if (h.oldType == 0) LeaveCoverOn(h.pawn);   // v0.10.3: unclaims the slot coverfx took
    else SetCover(h.pawn, h.oldType, h.oldAction);
    Log("PuppetFx: coverfx " + eb.NameWithNumber(h.pawn) + " hold ended (" + why + "; re-applied " + std::to_string(h.reapplied) +
        " times): back to CoverType " + std::to_string(Field<uint8_t>(h.pawn, BioPawn_CoverType)) + ", CoverAction " +
        std::to_string(Field<uint8_t>(h.pawn, BioPawn_CoverAction)));
}

void PuppetFx::CoverHoldTick() {
    if (!m_coverHold.pawn) return;
    EngineBridge& eb = EngineBridge::Get();
    if (EngineBridge::NowMs() >= m_coverHold.untilMs || m_coverHold.epoch != eb.WorldEpoch() || eb.IsPendingKill(m_coverHold.pawn)) {
        EndCoverHold("time is up");
        return;
    }
    APawn* p = m_coverHold.pawn;
    if (Field<uint8_t>(p, BioPawn_CoverType) != m_coverHold.type || Field<uint8_t>(p, BioPawn_CoverAction) != m_coverHold.action) {
        if (m_coverHold.reapplied++ == 0)
            Log("PuppetFx: coverfx " + eb.NameWithNumber(p) + ": something set CoverType " + std::to_string(Field<uint8_t>(p, BioPawn_CoverType)) +
                " / CoverAction " + std::to_string(Field<uint8_t>(p, BioPawn_CoverAction)) + "; re-applying every frame while held");
        if (m_coverHold.type && !Field<UObject*>(p, BioPawn_CurrentLink)) EnterCoverAt(p, m_coverHold.type, m_coverHold.action, "coverfx again");
        else SetCover(p, m_coverHold.type, m_coverHold.action);
        if (Field<uint8_t>(p, BioPawn_CoverType)) m_coverHold.type = Field<uint8_t>(p, BioPawn_CoverType);   // the slot decides the type
    }
}

void PuppetFx::ProbeCover(const std::string& args) {
    EngineBridge& eb = EngineBridge::Get();
    char tag[64] = {0}, type[16] = {0};
    int action = 0;
    float secs = 5.0f;
    if (sscanf(args.c_str(), "%63s %15s %d %f", tag, type, &action, &secs) < 2) { Log("PuppetFx: coverfx <tag> <type 0-2|off> [action] [seconds 5]"); return; }
    if (!strcmp(type, "off")) {
        if (m_coverHold.pawn) EndCoverHold("coverfx off");
        else Log("PuppetFx: coverfx: nothing held");
        return;
    }
    APawn* p = FindTagged(tag);
    if (!p || !eb.IsA(p, "BioPawn")) { Log(std::string("PuppetFx: coverfx: no pawn '") + tag + "'"); return; }
    if (m_coverHold.pawn) EndCoverHold("new coverfx");
    CoverHold h;
    h.pawn = p;
    h.type = static_cast<uint8_t>(std::max(0, std::min(atoi(type), 2)));
    h.action = static_cast<uint8_t>(std::max(0, std::min(action, 10)));
    h.oldType = Field<uint8_t>(p, BioPawn_CoverType);
    h.oldAction = Field<uint8_t>(p, BioPawn_CoverAction);
    h.untilMs = EngineBridge::NowMs() + std::max(1.0f, std::min(secs, 60.0f)) * 1000.0;
    h.epoch = eb.WorldEpoch();
    m_coverHold = h;
    if (h.type) EnterCoverAt(p, h.type, h.action, "coverfx");   // v0.10.3: through the nearest cover slot
    else LeaveCoverOn(p);
    m_coverHold.type = Field<uint8_t>(p, BioPawn_CoverType);
    m_coverHold.action = Field<uint8_t>(p, BioPawn_CoverAction);
    Log("PuppetFx: coverfx " + eb.NameWithNumber(p) + ": CoverType " + std::to_string(Field<uint8_t>(p, BioPawn_CoverType)) + ", CoverAction " +
        std::to_string(Field<uint8_t>(p, BioPawn_CoverAction)) + " held " + std::to_string(static_cast<int>(std::max(1.0f, std::min(secs, 60.0f)))) +
        " s (was " + std::to_string(h.oldType) + "/" + std::to_string(h.oldAction) + "). Does the pose change?");
}


// v0.10.2: one line with every cover input we know of, so a pawn the AI put in cover can be compared
// with a coverfx hold (Cowork F7: the property alone leaves the copy standing).
std::string PuppetFx::CoverState(APawn* pawn) {
    EngineBridge& eb = EngineBridge::Get();
    char head[200];
    UObject* link = Field<UObject*>(pawn, BioPawn_CurrentLink);
    const uint32_t flags = Field<uint32_t>(pawn, BioPawn_CoverFlags);
    Parms::BoolReturn inCover{};
    const bool called = eb.Call(pawn, "IsInCover", "BioPawn", &inCover);
    snprintf(head, sizeof(head), "type %u action %u dir %u slot %d stationary %d wasInCover %d IsInCover() %s link ",
             Field<uint8_t>(pawn, BioPawn_CoverType), Field<uint8_t>(pawn, BioPawn_CoverAction), Field<uint8_t>(pawn, BioPawn_CoverDirection),
             Field<int32_t>(pawn, BioPawn_CurrentSlotIdx), (flags & BioPawn_bIsInStationaryCover) ? 1 : 0, (flags & BioPawn_bWasInCover) ? 1 : 0,
             called ? (inCover.ReturnValue ? "1" : "0") : "?");
    std::string s = head;
    s += link && !eb.IsPendingKill(link) ? eb.NameWithNumber(link) : std::string("none");
    AController* c = eb.ControllerOf(pawn);
    if (c && !eb.IsPendingKill(c)) {
        Parms::NameReturn st{};
        eb.Call(c, "GetStateName", "Object", &st);
        s += " | " + std::string(eb.Name(eb.ClassOf(c))) + " state " + eb.FNameToString(st.ReturnValue);
    } else {
        s += " | no controller";
    }
    Parms::NameReturn pst{};
    eb.Call(pawn, "GetStateName", "Object", &pst);
    s += ", pawn state " + eb.FNameToString(pst.ReturnValue);
    // Anim nodes whose class names cover, posture or combat mode, with the active child of blend lists.
    UObject* mesh = Field<UObject*>(pawn, Pawn_Mesh);
    if (mesh && !eb.IsPendingKill(mesh) && eb.IsA(mesh, "SkeletalMeshComponent")) {
        const TArray<uint8_t>& ticks = Field<TArray<uint8_t>>(mesh, SkelComp_AnimTickArray);
        int shown = 0;
        s += " | nodes:";
        for (int32_t i = 0; ticks.Data && i < ticks.Count && i < 2000 && shown < 10; ++i) {
            const uint8_t* e = ticks.Data + static_cast<size_t>(i) * AnimTickEntry_Stride;
            UObject* node = *reinterpret_cast<UObject* const*>(e);
            if (!node) continue;
            const std::string cls = eb.Name(eb.ClassOf(node));
            if (cls.find("Cover") == std::string::npos && cls.find("Posture") == std::string::npos && cls.find("CombatMode") == std::string::npos) continue;
            char part[160];
            const float w = *reinterpret_cast<const float*>(e + AnimTickEntry_TotalWeight);
            const std::string name = eb.FNameToString(Field<FNameRaw>(node, AnimNode_NodeName));
            if (eb.IsA(node, "AnimNodeBlendList"))
                snprintf(part, sizeof(part), " %s(%s) child %d w %.2f;", cls.c_str(), name.c_str(), Field<int32_t>(node, AnimBlendList_ActiveChildIndex), w);
            else
                snprintf(part, sizeof(part), " %s(%s) w %.2f;", cls.c_str(), name.c_str(), w);
            s += part;
            ++shown;
        }
        if (!shown) s += " (no cover/posture nodes in AnimTickArray, " + std::to_string(ticks.Count) + " nodes)";
    }
    return s;
}

void PuppetFx::CoverInfoTick() {
    if (!m_coverInfoPawn) return;
    EngineBridge& eb = EngineBridge::Get();
    const double now = EngineBridge::NowMs();
    if (now >= m_coverInfoUntilMs || m_coverInfoEpoch != eb.WorldEpoch() || eb.IsPendingKill(m_coverInfoPawn)) {
        Log("PuppetFx: coverinfo done");
        m_coverInfoPawn = nullptr;
        return;
    }
    if (now < m_coverInfoNextMs) return;
    m_coverInfoNextMs = now + 250.0;
    std::string line = CoverState(m_coverInfoPawn);
    if (line == m_coverInfoLast) return;   // log changes only
    m_coverInfoLast = line;
    Log("PuppetFx: coverinfo " + eb.NameWithNumber(m_coverInfoPawn) + ": " + line);
}

void PuppetFx::ProbeCoverInfo(const std::string& args) {
    char tag[64] = {0};
    float secs = 10.0f;
    if (sscanf(args.c_str(), "%63s %f", tag, &secs) < 1) { Log("PuppetFx: coverinfo <tag> [seconds 10]"); return; }
    APawn* p = FindTagged(tag);
    if (!p || !EngineBridge::Get().IsA(p, "BioPawn")) { Log(std::string("PuppetFx: coverinfo: no pawn '") + tag + "'"); return; }
    m_coverInfoPawn = p;
    m_coverInfoEpoch = EngineBridge::Get().WorldEpoch();
    m_coverInfoUntilMs = EngineBridge::NowMs() + std::max(1.0f, std::min(secs, 120.0f)) * 1000.0;
    m_coverInfoNextMs = 0;
    m_coverInfoLast.clear();
    Log("PuppetFx: coverinfo " + EngineBridge::Get().NameWithNumber(p) + " for " + std::to_string(static_cast<int>(std::max(1.0f, std::min(secs, 120.0f)))) +
        " s (logs each change)");
}

void PuppetFx::ToggleShotWatch() {
    m_shotWatch = !m_shotWatch;
    Log(std::string("PuppetFx: shotwatch ") + (m_shotWatch ? "on (fire your weapon)" : "off"));
}

void PuppetFx::ProbeFire(const std::string& args) {
    EngineBridge& eb = EngineBridge::Get();
    char tag[64] = {0};
    int shots = 5;
    if (sscanf(args.c_str(), "%63s %d", tag, &shots) < 1) { Log("PuppetFx: firefx <tag> [shots]"); return; }
    APawn* found = nullptr;
    for (APawn* p : eb.CollectPawns())
        if (eb.FNameToString(eb.TagOf(p)) == tag || eb.NameWithNumber(p) == tag) { found = p; break; }
    if (!found) { Log(std::string("PuppetFx: firefx: no pawn tagged or named '") + tag + "'"); return; }
    m_probePawn = found;
    m_probeShots = std::max(1, std::min(shots, 50));
    m_probeNextMs = 0;
    m_playLogs = 0;
    Log("PuppetFx: firefx: " + std::to_string(m_probeShots) + " shots on " + eb.NameWithNumber(found));
}

} // namespace ME3Coop
