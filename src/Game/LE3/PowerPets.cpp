#include "PowerPets.hpp"

#include <algorithm>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <vector>

#include "Core/Log.hpp"
#include "Network/NetManager.hpp"
#include "Util/Validation.hpp"
#include "CombatSync.hpp"
#include "SquadManager.hpp"

namespace ME3Coop {

using namespace Sdk;

namespace {
constexpr double kScanEveryMs = 250.0;
constexpr double kGoneAfterMs = 2500.0;      // a copy whose host pet is gone or dead this long is destroyed
constexpr double kOwnNoHostPetMs = 8000.0;   // v0.18.34 (H8): our own stopped pet with no host pet this long is removed
constexpr float kOwnPetRadius = 1500.0f;     // our own pet must be this near the host's to take its id
constexpr double kOwnPetWaitMs = 3000.0;    // v0.18.29 (B1): how long the host's info for our own cast waits for our pet
constexpr int kMaxLogsPerMap = 60;
constexpr int kCasterUnknown = -1;

// "pet|<power>|<duration>" (EnemyInfoFlags::Pet)
std::string PetField(const std::string& s, int index) {
    size_t start = 0;
    for (int i = 0; i < index; ++i) {
        start = s.find('|', start);
        if (start == std::string::npos) return "";
        ++start;
    }
    const size_t end = s.find('|', start);
    return s.substr(start, end == std::string::npos ? std::string::npos : end - start);
}
} // namespace

PowerPets& PowerPets::Get() {
    static PowerPets instance;
    return instance;
}

bool PowerPets::IsPet(APawn* pawn) {
    EngineBridge& eb = EngineBridge::Get();
    return pawn && eb.IsA(pawn, "SFXPawn") && (Field<uint32_t>(pawn, SFXPawn_Flags0FF4) & SFXPawn_bIsPet) != 0;
}

bool PowerPets::IsSquadPet(APawn* pawn) {
    if (!IsPet(pawn)) return false;
    for (const auto& kv : Get().m_copies) if (kv.second == pawn) return true;   // a copy whose caster has no copy here
    APawn* caster = Field<APawn*>(pawn, Actor_Instigator);
    EngineBridge& eb = EngineBridge::Get();
    return caster && eb.IsLiveObject(caster) && SquadManager::Get().IsPartyPawn(caster);
}

bool PowerPets::FillInfo(APawn* pet, EnemyInfoPacket& out) {
    EngineBridge& eb = EngineBridge::Get();
    APawn* caster = Field<APawn*>(pet, Actor_Instigator);
    if (!caster || !eb.IsLiveObject(caster)) return false;
    int code = kCasterUnknown;
    if (caster == eb.PlayerPawn()) code = 0;
    else if (SquadmateID id = SquadManager::Get().IdentifySquadmate(caster); id != SquadmateID::None) code = static_cast<int>(id);
    // The power that spawned it: the caster's power running now (the pet appears at the release)
    std::string power;
    if (eb.IsA(caster, "BioPawn")) {
        const int32_t running = Field<int32_t>(caster, BioPawn_CurrentPowerCustomAction);
        if (UObject* pm = Field<UObject*>(caster, BioPawn_PowerManager)) {
            auto& powers = Field<TArray<UObject*>>(pm, PowerManager_Powers);
            for (int i = 0; running > 0 && powers.Data && i < std::min(powers.Count, 32) && power.empty(); ++i)
                if (UObject* pw = powers.Data[i]; pw && Field<int32_t>(pw, PowerAction_PowerCustomActionID) == running)
                    power = eb.FNameToString(Field<FNameRaw>(pw, PowerAction_PowerName));
        }
    }
    // v0.18.29b (000430: the first cast's info said "pet|?|25.5"; the cast had already ended when the host saw the pet): the
    // power the pet's class belongs to
    if (power.empty()) {
        static const struct { const char* cls; const char* power; } kByClass[] = {
            { "SFXPawn_Decoy", "Decoy" }, { "SFXPawn_ProtectorDroneBase", "DefenseDrone" }, { "SFXPawn_CombatDroneBase", "CombatDrone" },
            { "SFXPawn_SentryTurret", "SentryTurret" },
        };
        for (const auto& k : kByClass) if (eb.IsA(pet, k.cls)) { power = k.power; break; }
    }
    float duration = 0.0f;
    if (eb.IsA(pet, "SFXPawn_Decoy")) {
        const int32_t off = eb.PropertyOffset(eb.ClassOf(pet), "Duration");
        if (off > 0) duration = Field<float>(pet, static_cast<size_t>(off));
    }
    out = EnemyInfoPacket{};
    out.netID = CombatSync::Get().NetIdOf(pet);
    out.flags = EnemyInfoFlags::Pet;
    out.spawnerActivations = code;
    const FVector at = eb.Location(pet);
    out.x = at.X; out.y = at.Y; out.z = at.Z;
    out.yaw = eb.Rotation(pet).Yaw;
    CopyToField(out.cls, eb.Name(eb.ClassOf(pet)));
    if (UObject* arch = Field<UObject*>(pet, Object_ObjectArchetype)) CopyToField(out.archetype, eb.FullPath(arch, 16));
    char src[96];
    snprintf(src, sizeof(src), "pet|%s|%.1f", power.empty() ? "?" : power.c_str(), duration);
    CopyToField(out.source, src);
    return true;
}

void PowerPets::Tick() {
    EngineBridge& eb = EngineBridge::Get();
    if (eb.WorldEpoch() != m_epoch) {
        m_epoch = eb.WorldEpoch();
        m_announced.clear();
        m_copies.clear();                     // the old world's pawns went with it
        m_goneSinceMs.clear();
        m_frozen.clear();
        m_failed.clear();
        m_pendingOwn.clear();
        m_frozenAtMs.clear();
        m_ownMatched.clear();
        m_ownGaveUp.clear();
        m_hostCasts.clear();
        m_announcedBy.clear();
        m_probeCopy = nullptr;
        m_logs = 0;
    }
    const double now = EngineBridge::NowMs();
    if (m_probeCopy && now >= m_probeUntilMs) {
        DestroyCopy(m_probeCopy, "the probe's 20 s are up");
        m_probeCopy = nullptr;
    }
    NetManager& net = NetManager::Get();
    if (!net.IsActive() || !eb.InGame() || !eb.InMission() || !eb.WorldSettled() || now < m_nextScanMs) return;
    m_nextScanMs = now + kScanEveryMs;
    if (net.IsHost()) HostTick(now); else ClientTick(now);
}

// ---------------------------------------------------------------------------
// Host: tell the clients about each new squad pet at once (EnemyCensus answers later asks the same way)
// ---------------------------------------------------------------------------
void PowerPets::HostTick(double now) {
    (void)now;
    NetManager& net = NetManager::Get();
    if (net.ConnectedClientCount() == 0) return;
    EngineBridge& eb = EngineBridge::Get();
    for (APawn* p : eb.CollectPawns()) {
        if (!IsSquadPet(p) || eb.IsDownOrDead(p)) continue;
        const uint32_t id = CombatSync::Get().NetIdOf(p);
        if (m_announced.count(id)) continue;
        EnemyInfoPacket out;
        if (!FillInfo(p, out)) continue;      // its caster isn't set yet: next scan
        m_announced.insert(id);
        ++m_announcedBy[Field<APawn*>(p, Actor_Instigator)];   // v0.18.34 (H8)
        net.Broadcast(CH_COMBAT, out, true);
        if (m_logs++ < kMaxLogsPerMap)
            Log("PowerPets: our " + eb.NameWithNumber(p) + " (id " + std::to_string(id) + ", cast by " +
                eb.NameWithNumber(Field<APawn*>(p, Actor_Instigator)) + ", " + SafeString(out.source) + ") told to the clients");
    }
    // v0.18.34 (WORKLIST_2026-10-31 H8, 30 Oct: 2 of Player 2's 7 Sentry Turret casts started on our Liara (custom action 132)
    // and made no pet here, and nothing said why): 3 s after such a cast, a caster with no new pet is logged with its state
    for (size_t i = 0; i < m_hostCasts.size();) {
        HostCast& c = m_hostCasts[i];
        if (now - c.atMs < 3000.0) { ++i; continue; }
        if (m_announcedBy[c.caster] <= c.announcedBefore && eb.IsLiveObject(c.caster) && !eb.IsPendingKill(c.caster)) {
            const FVector at = eb.Location(c.caster);
            char line[256];
            snprintf(line, sizeof(line), " (at %.0f, %.0f, %.0f, physics %u, custom action %d, %s)", at.X, at.Y, at.Z,
                     static_cast<unsigned>(Field<uint8_t>(c.caster, Actor_Physics)),
                     eb.IsA(c.caster, "BioPawn") ? Field<int32_t>(c.caster, BioPawn_CurrentCustomAction) : -1,
                     eb.IsDownOrDead(c.caster) ? "down or dead" : "standing");
            if (m_logs++ < kMaxLogsPerMap)
                Log("PowerPets: " + eb.NameWithNumber(c.caster) + "'s " + c.power + " cast made no pet here in 3 s" + line +
                    "; the client's own pet goes after 8 s");
        }
        m_hostCasts.erase(m_hostCasts.begin() + static_cast<long>(i));
    }
}

void PowerPets::NoteHostCast(APawn* caster, const std::string& power, const FVector* aim) {
    if (!caster || m_hostCasts.size() >= 16) return;
    if (power.find("Turret") == std::string::npos && power.find("Drone") == std::string::npos && power.find("Decoy") == std::string::npos) return;
    HostCast c;
    c.caster = caster; c.power = power; c.atMs = EngineBridge::NowMs(); c.announcedBefore = m_announcedBy[caster];
    if (aim) { c.hasAim = true; c.aim = *aim; }
    m_hostCasts.push_back(c);
    // v0.18.38 (L2): the turret power's class is loaded now (its power exists); resolved at every such cast (a reload frees it)
    if (power.find("SentryTurret") != std::string::npos)
        EngineHook::WatchTurretSpawn(EngineBridge::Get().FindFunction("DelayedSpawn", "SFXPowerCustomAction_SentryTurret"));
}

// v0.18.38 (L2): SFXPowerCustomAction_SentryTurret.DelayedSpawn (dump SFXPower_SentryTurret.txt) adds SpawnZOffset (150) to
// SpawnLocation (OnPowerDetonated's HitLocation), takes GetFloorLocation below it and spawns the turret 50 above that. In
// 000522 the host's turret for Player 2's cast went from its first Tick straight to FellOutOfWorld (Z under the world's
// KillZ), while the client's own cast at the same aim point landed and stood.
// v0.18.39 (WORKLIST_2026-11-01 L2b, 000529): the spot was the player's aim point (7061, -791, 3, KillZ -1200) and the turret
// came out at Z -19288: the host's GetFloorLocation found its "floor" 19 000 units down (nothing under that point here). So
// the floor is checked first with the same native: a spot with no floor within 1000 units below (or one under KillZ + 500)
// is walked back toward the caster in tenths until one has a floor, else the caster's own spot. After the call a turret
// still under KillZ + 500 is put in front of the caster. The client logs the same lines for its own cast (no change there).
namespace {
// The power's own floor trace (BioCustomAction.GetFloorLocation, native), as DelayedSpawn does it: from 150 above the spot.
bool TurretFloor(UObject* power, const FVector& spot, float killZ, FVector& floor) {
    Parms::GetFloorLocation g{ { spot.X, spot.Y, spot.Z + 150.0f }, { 0, 0, 0 }, 0u };
    if (!EngineBridge::Get().Call(power, "GetFloorLocation", "BioCustomAction", &g) || !g.ReturnValue) return false;
    floor = FVector(g.vFloorLocation.X, g.vFloorLocation.Y, g.vFloorLocation.Z);
    return floor.Z > killZ + 500.0f && spot.Z + 150.0f - floor.Z < 1150.0f;
}
std::string Vec(const FVector& v) {
    char b[64];
    snprintf(b, sizeof(b), "%.0f, %.0f, %.0f", v.X, v.Y, v.Z);
    return b;
}
} // namespace

void PowerPets::NoteOwnCast(const std::string& power) {
    if (power.find("SentryTurret") == std::string::npos) return;
    m_ownTurretUntilMs = EngineBridge::NowMs() + 5000.0;
    EngineHook::WatchTurretSpawn(EngineBridge::Get().FindFunction("DelayedSpawn", "SFXPowerCustomAction_SentryTurret"));
}

bool PowerPets::TurretSpawnWatched(UObject* power, bool* hostCast, const HostCast** cast) {
    EngineBridge& eb = EngineBridge::Get();
    if (!eb.IsOnGameThread() || !power || !NetManager::Get().IsActive() || !eb.IsA(power, "SFXPowerCustomAction_SentryTurret")) return false;
    APawn* caster = Field<APawn*>(power, CustomAction_Pawn);
    if (NetManager::Get().IsHost()) {
        const HostCast* found = nullptr;
        for (const HostCast& c : m_hostCasts)
            if (c.caster == caster && c.power.find("SentryTurret") != std::string::npos) found = &c;
        if (cast) *cast = found;
        *hostCast = true;
        return found != nullptr;   // else the game's own cast
    }
    *hostCast = false;
    return caster && caster == SquadManager::Get().PossessedPawn() && EngineBridge::NowMs() < m_ownTurretUntilMs;
}

void PowerPets::OnTurretDelayedSpawn(UObject* power) {
    if (m_turretRetrying) return;   // v0.18.42 (L2d): AfterTurretDelayedSpawn set the spot itself
    bool host = false;
    const HostCast* cast = nullptr;
    if (!TurretSpawnWatched(power, &host, &cast)) return;
    EngineBridge& eb = EngineBridge::Get();
    APawn* caster = Field<APawn*>(power, CustomAction_Pawn);
    const int32_t off = eb.PropertyOffset(eb.ClassOf(power), "SpawnLocation");
    if (off <= 0) { Log("PowerPets: turret spawn: SpawnLocation not found on " + eb.NameWithNumber(power)); return; }
    FVector& spot = *reinterpret_cast<FVector*>(reinterpret_cast<uint8_t*>(power) + off);
    UObject* wi = eb.WorldInfo();
    const float killZ = wi ? Field<float>(wi, ZoneInfo_KillZ) : -1.0e9f;
    const FVector aimAt = Field<FVector>(power, PowerAction_LocationToAimAt);
    UObject* target = Field<UObject*>(power, PowerAction_TargetToAimAt);
    const FVector from = caster ? eb.Location(caster) : FVector();
    FVector floor;
    Parms::GetFloorLocation probe{ { spot.X, spot.Y, spot.Z + 150.0f }, { 0, 0, 0 }, 0u };
    const bool traced = eb.Call(power, "GetFloorLocation", "BioCustomAction", &probe);
    const bool good = TurretFloor(power, spot, killZ, floor);
    std::string line = "spot " + Vec(spot) + "; its floor " +
        (!traced ? std::string("(no trace)") : probe.ReturnValue ? Vec(FVector(probe.vFloorLocation.X, probe.vFloorLocation.Y, probe.vFloorLocation.Z)) : std::string("none")) +
        "; KillZ " + std::to_string(static_cast<int>(killZ)) + "; aim " + Vec(aimAt) + "; target " + (target ? eb.NameWithNumber(target) : std::string("none")) +
        (cast ? "; asked " + (cast->hasAim ? Vec(cast->aim) : std::string("(none)")) : std::string()) + "; caster at " + Vec(from);
    std::string verdict = good ? " (a floor under it)" : " (no floor under it";
    // v0.18.41 (L2c): our own cast too, so both copies of one cast walk the same spot back the same way
    if (!good && caster) {
        bool moved = false;
        for (int i = 1; i <= 10 && !moved; ++i) {
            const float t = static_cast<float>(i) / 10.0f;
            const FVector p(spot.X + (from.X - spot.X) * t, spot.Y + (from.Y - spot.Y) * t, spot.Z + (from.Z - spot.Z) * t);
            FVector f;
            if (TurretFloor(power, p, killZ, f)) {
                verdict += ": moved " + std::to_string(i * 10) + "% of the way to the caster, to " + Vec(p) + ", floor " + Vec(f) + ")";
                spot = p;
                moved = true;
            }
        }
        if (!moved) { spot = from; verdict += ": none on the way to the caster either; moved to the caster's spot)"; }
    } else if (!good) {
        verdict += ")";
    }
    Log(std::string("PowerPets: ") + eb.NameWithNumber(caster) + "'s turret for " + (host ? "a co-op cast" : "our own cast") + " is about to spawn: " + line + verdict);
    m_turretSpot = spot;
    m_turretFrom = from;
}

void PowerPets::AfterTurretDelayedSpawn(UObject* power) {
    if (m_turretRetrying) return;
    bool host = false;
    if (!TurretSpawnWatched(power, &host, nullptr)) return;
    EngineBridge& eb = EngineBridge::Get();
    APawn* caster = Field<APawn*>(power, CustomAction_Pawn);
    const int32_t off = eb.PropertyOffset(eb.ClassOf(power), "Turret");
    APawn* turret = off > 0 ? *reinterpret_cast<APawn**>(reinterpret_cast<uint8_t*>(power) + off) : nullptr;
    // v0.18.42 (WORKLIST_2026-11-01 L2d, 000546: both copies walked 7617, -699 back to 6842, -272 (floor -175) and both made
    // no turret): SpawnTurret's Actor.Spawn has bNoCollisionFail off (dump SFXPower_SentryTurret.txt: `Spawn(..., , , TRUE)` =
    // bFindSafeLocation only), so a spot with a floor is still refused where the turret would touch something (the railing).
    // DelayedSpawn runs again from spots further toward the caster, then 200 in front of it, until the game spawns one.
    if ((!turret || !eb.IsLiveObject(turret)) && caster && off > 0) {
        const int32_t spotOff = eb.PropertyOffset(eb.ClassOf(power), "SpawnLocation");
        const UObject* wi0 = eb.WorldInfo();
        const float kz = wi0 ? Field<float>(wi0, ZoneInfo_KillZ) : -1.0e9f;
        const int32_t yaw = Field<int32_t>(caster, Actor_Rotation + 4);
        const float rad = static_cast<float>(yaw) * 3.14159265f / 32768.0f;
        const FVector start = m_turretSpot, from = eb.Location(caster);
        std::string tries;
        for (int i = 1; i <= 6 && spotOff > 0; ++i) {
            FVector p = i <= 5 ? FVector(start.X + (from.X - start.X) * i / 5.0f, start.Y + (from.Y - start.Y) * i / 5.0f, start.Z + (from.Z - start.Z) * i / 5.0f)
                               : FVector(from.X + 200.0f * std::cos(rad), from.Y + 200.0f * std::sin(rad), from.Z);
            FVector f;
            const bool floorOk = TurretFloor(power, p, kz, f);
            tries += (tries.empty() ? "" : "; ") + Vec(p) + (floorOk ? " (floor " + Vec(f) + ")" : std::string(" (no floor)"));
            if (!floorOk && i < 5) continue;   // the caster's own spot and the one in front are tried anyway
            *reinterpret_cast<FVector*>(reinterpret_cast<uint8_t*>(power) + spotOff) = p;
            m_turretRetrying = true;
            eb.Call(power, "DelayedSpawn", "SFXPowerCustomAction_SentryTurret", nullptr);
            m_turretRetrying = false;
            turret = *reinterpret_cast<APawn**>(reinterpret_cast<uint8_t*>(power) + off);
            if (turret && eb.IsLiveObject(turret)) { tries += ": spawned"; break; }
            tries += ": refused";
        }
        Log("PowerPets: " + eb.NameWithNumber(caster) + "'s DelayedSpawn made no turret at " + Vec(start) +
            " (the game's Spawn refused it: it collides there, or Spawn found no safe spot); tried again toward the caster: " + tries);
    }
    if (!turret || !eb.IsLiveObject(turret)) { Log("PowerPets: " + eb.NameWithNumber(caster) + "'s DelayedSpawn made no turret"); return; }
    const FVector at = eb.Location(turret);
    UObject* wi = eb.WorldInfo();
    const float killZ = wi ? Field<float>(wi, ZoneInfo_KillZ) : -1.0e9f;
    std::string extra;
    if (caster && at.Z < killZ + 500.0f) {   // v0.18.41 (L2c): our own cast too
        const FVector from = eb.Location(caster);
        const int32_t yaw = Field<int32_t>(caster, Actor_Rotation + 4);
        const float rad = static_cast<float>(yaw) * 3.14159265f / 32768.0f;
        Parms::SetLocation loc{ { from.X + 200.0f * std::cos(rad), from.Y + 200.0f * std::sin(rad), from.Z + 50.0f }, 0, 0 };
        const bool ok = eb.Call(turret, "SetLocation", "Actor", &loc) && loc.ReturnValue;
        extra = ok ? "; under KillZ: put in front of the caster, now at " + Vec(eb.Location(turret)) : "; under KillZ, and SetLocation in front of the caster failed";
    }
    char line[96];
    snprintf(line, sizeof(line), " at %s (physics %u)", Vec(at).c_str(), static_cast<unsigned>(Field<uint8_t>(turret, Actor_Physics)));
    Log("PowerPets: " + eb.NameWithNumber(caster) + "'s DelayedSpawn made " + eb.NameWithNumber(turret) + line + extra);
}

// ---------------------------------------------------------------------------
// Client
// ---------------------------------------------------------------------------
void PowerPets::ClientTick(double now) {
    EngineBridge& eb = EngineBridge::Get();
    CombatSync& cs = CombatSync::Get();
    std::vector<APawn*> pawns = eb.CollectPawns();
    // The pets of the squadmate we play are our real cast's: the host's re-cast is the one that fights. Ours stops (its
    // AI off, no collision) and takes the host pet's id when the host's info comes (ClientEnsure).
    APawn* me = SquadManager::Get().PossessedPawn();
    for (APawn* p : pawns) {
        if (!me || m_frozen.count(p) || !IsPet(p) || Field<APawn*>(p, Actor_Instigator) != me) continue;
        // v0.21.136 (me3-qa 003577): our copy of the host's pet of our cast has our squadmate as Instigator too (SpawnCopy);
        // it is the host's, not ours: not stopped, not counted as ours, not removed by the 8 s no-host-pet rule
        if (std::any_of(m_copies.begin(), m_copies.end(), [p](const std::pair<const uint32_t, APawn*>& c) { return c.second == p; })) continue;
        m_frozen.insert(p);
        m_frozenAtMs[p] = now;
        const bool ai = eb.SetAIEnabled(p, false);
        Parms::SetCollision sc{ 0, 0, 0 };
        eb.Call(p, "SetCollision", "Actor", &sc);
        if (m_logs++ < kMaxLogsPerMap)
            Log("PowerPets: our own " + eb.NameWithNumber(p) + " (our cast) stopped" + (ai ? "" : " (it has no AI to stop)") +
                "; the host's copy of our cast is the real one");
    }
    // v0.18.34 (WORKLIST_2026-10-31 H8): our own pet with no host pet's id 8 s after we stopped it: the host's cast made none
    // (its line says so), so ours goes too instead of standing there without AI.
    // v0.18.37 (WORKLIST_2026-11-01 L1, 000505: the turret stood for minutes and `pets` counted 0 pets): a stopped pet can drop
    // out of the pawn list / IsPet, so this walks our own list of stopped pets (live, still a pawn of this world: a freed
    // address can hold another object) and says whether the pawn list still had it
    std::vector<APawn*> stopped(m_frozen.begin(), m_frozen.end());
    for (APawn* p : stopped) {
        if (!eb.IsLiveObject(p) || eb.IsPendingKill(p) || !eb.IsA(p, "SFXPawn") ||
            Field<UObject*>(p, Actor_WorldInfo) != eb.WorldInfo()) {
            m_frozen.erase(p);
            m_frozenAtMs.erase(p);
            continue;
        }
        if (m_ownGaveUp.count(p)) continue;
        auto at = m_frozenAtMs.find(p);
        // v0.21.137 (me3-qa 003585): a pet that got the host's id before we stopped it never reached m_ownMatched, so its
        // removal said "got no host pet" although `pets` showed the host had it; any time the host has it counts
        if (cs.HostHas(cs.NetIdOf(p))) { m_ownMatched.insert(cs.NetIdOf(p)); continue; }
        if (at == m_frozenAtMs.end() || now - at->second < kOwnNoHostPetMs) continue;
        m_ownGaveUp.insert(p);
        const bool listed = std::find(pawns.begin(), pawns.end(), p) != pawns.end();
        const bool pet = IsPet(p);
        const bool down = eb.IsDownOrDead(p);
        const std::string name = eb.NameWithNumber(p);
        // v0.18.41 (000540): a pet that had the host pet's id lost it because the host's pet went (a new cast replaced it)
        const bool hadHostPet = m_ownMatched.count(cs.NetIdOf(p)) != 0;
        StopTurretEffects(p);
        Parms::ActorDestroy d{};
        eb.Call(p, "Destroy", "Actor", &d);
        m_frozen.erase(p);
        m_frozenAtMs.erase(p);
        if (m_logs++ < kMaxLogsPerMap)
            Log("PowerPets: our own " + name + (hadHostPet ? " lost its host pet (the host's is gone, e.g. a new cast replaced it)" :
                " got no host pet in 8 s (the host's cast made none)") + "; removed (" +
                (listed ? "in" : "not in") + " the pawn list, " + (pet ? "a pet" : "no longer a pet") + (down ? ", down or dead" : "") + ")");
    }
    // v0.18.29 (B1): host infos of our own cast that came before our pet: matched now that it may exist, or a copy once
    // they have waited kOwnPetWaitMs (ClientEnsure decides both)
    std::vector<EnemyInfoPacket> held;
    for (const auto& kv : m_pendingOwn) held.push_back(kv.second.info);
    for (const EnemyInfoPacket& info : held) ClientEnsure(info);
    // Copies whose host pet is gone or dead
    for (auto it = m_copies.begin(); it != m_copies.end();) {
        const uint32_t id = it->first;
        APawn* copy = it->second;
        if (std::find(pawns.begin(), pawns.end(), copy) == pawns.end()) { m_goneSinceMs.erase(id); it = m_copies.erase(it); continue; }
        bool dead = false;
        if (cs.HostHas(id, &dead) && !dead) { m_goneSinceMs.erase(id); ++it; continue; }
        double& since = m_goneSinceMs[id];
        if (since == 0) since = now;
        if (now - since < kGoneAfterMs) { ++it; continue; }
        DestroyCopy(copy, dead ? "the host's pet died" : "the host's pet is gone");
        m_goneSinceMs.erase(id);
        it = m_copies.erase(it);
    }
}

void PowerPets::ClientEnsure(const EnemyInfoPacket& info) {
    if (!NetManager::Get().IsClient() || !(info.flags & EnemyInfoFlags::Pet)) return;
    EngineBridge& eb = EngineBridge::Get();
    if (!eb.InMission() || !eb.WorldSettled()) return;
    CombatSync& cs = CombatSync::Get();
    const uint32_t id = info.netID;
    if (m_copies.count(id) || m_failed.count(id)) { m_pendingOwn.erase(id); return; }
    const double now = EngineBridge::NowMs();
    // v0.18.29 (B1): already ours some other way (CombatSync's orphan match by position): said once
    if (APawn* had = cs.PawnByNetId(id)) {
        m_pendingOwn.erase(id);
        if (m_frozen.count(had) && m_ownMatched.insert(id).second)
            Log("PowerPets: our own " + eb.NameWithNumber(had) + " already has the host's pet " + std::to_string(id) + " (matched by its spot)");
        return;
    }
    bool dead = false;
    if (!cs.HostHas(id, &dead) || dead) {                     // not in a snapshot yet (retried), or gone
        if (dead) m_pendingOwn.erase(id);
        else if (m_pendingOwn.count(id) && now - m_pendingOwn[id].sinceMs > 10000.0) m_pendingOwn.erase(id);
        return;
    }
    SquadManager& sm = SquadManager::Get();
    const int code = info.spawnerActivations;
    APawn* caster = nullptr;
    if (code == 0) caster = sm.PawnForSlot(0);
    else if (code > 0 && code < kSquadmateCount && GetSquadmateInfo(static_cast<SquadmateID>(code))) caster = sm.FindCompanion(static_cast<SquadmateID>(code));
    FVector at(info.x, info.y, info.z);
    int32_t yaw = info.yaw;
    for (const auto& u : cs.UnmatchedHostEnemies(0.0)) if (u.id == id) { at = u.pos; yaw = u.yaw; }
    const std::string cls = SafeString(info.cls);
    const std::string power = PetField(SafeString(info.source), 1);
    const float duration = static_cast<float>(std::atof(PetField(SafeString(info.source), 2).c_str()));

    // Our own cast's pet takes the host's id
    if (caster && caster == sm.PossessedPawn()) {
        APawn* best = nullptr;
        float bestD = kOwnPetRadius;
        for (APawn* p : eb.CollectPawns()) {
            if (!m_frozen.count(p) || eb.IsDownOrDead(p) || cls != eb.Name(eb.ClassOf(p))) continue;
            bool taken = false;
            const uint32_t mine = cs.NetIdOf(p);
            if (mine != id && cs.HostHas(mine)) taken = true;   // already the copy of another host pet
            const float d = (eb.Location(p) - at).Size();
            if (!taken && d < bestD) { best = p; bestD = d; }
        }
        auto pending = m_pendingOwn.find(id);
        if (best) {
            cs.AdoptNetId(best, id);
            m_ownMatched.insert(id);
            // v0.18.29 (B1): which came first, the host's info or our own pet
            const auto at0 = m_frozenAtMs.find(best);
            char line[200];
            if (pending != m_pendingOwn.end())
                snprintf(line, sizeof(line), " (%.0f units apart; the host's info came first and waited %.0f ms for it)", bestD, now - pending->second.sinceMs);
            else
                snprintf(line, sizeof(line), " (%.0f units apart; our pet came first, %.0f ms before the host's info)", bestD,
                         at0 != m_frozenAtMs.end() ? now - at0->second : -1.0);
            if (pending != m_pendingOwn.end()) m_pendingOwn.erase(pending);
            Log("PowerPets: our own " + eb.NameWithNumber(best) + " is now the host's pet " + std::to_string(id) + " (" + power + ")" + line);
            return;
        }
        if (pending == m_pendingOwn.end()) {
            PendingOwn& p = m_pendingOwn[id];
            p.info = info;
            p.sinceMs = now;
            Log("PowerPets: the host's pet " + std::to_string(id) + " (" + cls + ", " + power + ") is our cast's and came before our own: " +
                "held up to " + std::to_string(static_cast<int>(kOwnPetWaitMs / 1000.0)) + " s for ours to take its id");
            return;
        }
        if (now - pending->second.sinceMs < kOwnPetWaitMs) return;   // still waiting (ClientTick asks again)
        m_pendingOwn.erase(pending);
        Log("PowerPets: the host's pet " + std::to_string(id) + " (" + cls + ", " + power + ") is our cast's, but our game spawned none in " +
            std::to_string(static_cast<int>(kOwnPetWaitMs / 1000.0)) + " s: a copy instead");
    }
    std::string how;
    APawn* copy = SpawnCopy(caster, cls, at, yaw, duration, &how);
    if (!copy) {
        m_failed.insert(id);
        Log("PowerPets: no copy of the host's pet " + std::to_string(id) + " (" + cls + "): " + how);
        return;
    }
    cs.AdoptNetId(copy, id);
    m_copies[id] = copy;
    const std::string whose = code == 0 ? "the host's Shepard" : (caster ? eb.NameWithNumber(caster) : "caster " + std::to_string(code) + " (no copy of it here)");
    Log("PowerPets: copy " + eb.NameWithNumber(copy) + " of the host's pet " + std::to_string(id) + " (" + power + " by " + whose + "; " + how + ")");
}

// A pet's body and its own effect, with no AI: CombatSync moves it (the host's snapshots) and kills it (the host's death).
APawn* PowerPets::SpawnCopy(APawn* caster, const std::string& clsName, const FVector& at, int32_t yaw, float duration, std::string* how) {
    EngineBridge& eb = EngineBridge::Get();
    UClass* cls = eb.FindClass(clsName.c_str());
    APawn* spawner = eb.PlayerPawn();
    if (!cls) { if (how) *how = "class " + clsName + " not loaded here"; return nullptr; }
    if (!spawner) { if (how) *how = "no pawn to spawn it from"; return nullptr; }
    Parms::ActorSpawn s{};
    s.SpawnClass = cls;
    s.SpawnLocation = { at.X, at.Y, at.Z };
    s.SpawnRotation = { 0, yaw, 0 };
    s.bNoCollisionFail = 1;
    eb.Call(spawner, "Spawn", "Actor", &s);
    APawn* pawn = static_cast<APawn*>(s.ReturnValue);
    if (!pawn) { if (how) *how = "Actor.Spawn returned None"; return nullptr; }
    std::string done;
    if (AController* c = eb.ControllerOf(pawn)) {              // a default controller from its PostBeginPlay
        const bool off = eb.SetAIEnabled(pawn, false);
        done += std::string("its ") + eb.Name(eb.ClassOf(c)) + (off ? " off" : " (not stopped)") + ", ";
    } else {
        done += "no controller, ";
    }
    Parms::SetCollision sc{ 0, 0, 0 };
    eb.Call(pawn, "SetCollision", "Actor", &sc);
    Field<uint8_t>(pawn, Actor_Physics) = 0;                    // PHYS_None: only the snapshots move it (drones fly)
    Field<APawn*>(pawn, Actor_Instigator) = caster;
    Parms::PetSetupCaster setup{ caster, 0, 0 };
    if (eb.IsA(pawn, "SFXPawn_CombatDroneBase")) {              // SFXPawn_CombatDrone's starts its effect (StartDroneVFX)
        eb.Call(pawn, "SetupCasterAndReplication", "SFXPawn_CombatDroneBase", &setup);
        done += "drone effect";
    } else if (eb.IsA(pawn, "SFXPawn_ProtectorDroneBase")) {    // its PostBeginPlay started its effect
        eb.Call(pawn, "SetupCasterAndReplication", "SFXPawn_ProtectorDroneBase", &setup);
        done += "drone effect (at spawn)";
    } else if (eb.IsA(pawn, "SFXPawn_SentryTurret")) {
        eb.Call(pawn, "SetupCasterAndReplication", "SFXPawn_SentryTurret", &setup);
        eb.Call(pawn, "StartVFX", "SFXPawn_SentryTurret", nullptr);
        done += "turret effect";
    } else if (eb.IsA(pawn, "SFXPawn_Decoy")) {
        eb.Call(pawn, "SetupCasterAndReplication", "SFXPawn_Decoy", &setup);
        const int32_t off = eb.PropertyOffset(eb.ClassOf(pawn), "Duration");
        if (off > 0) Field<float>(pawn, static_cast<size_t>(off)) = duration > 0.0f ? duration : 30.0f;   // its effect's length
        eb.Call(pawn, "StartDecoyVFX", "SFXPawn_Decoy", nullptr);
        char d[48];
        snprintf(d, sizeof(d), "decoy effect, %.0f s", duration > 0.0f ? duration : 30.0f);
        done += d;
    } else {
        done += "no effect known for this class";
    }
    if (how) *how = done;
    return pawn;
}

void PowerPets::DestroyCopy(APawn* pawn, const char* why) {
    EngineBridge& eb = EngineBridge::Get();
    if (!pawn || !eb.IsLiveObject(pawn) || eb.IsPendingKill(pawn)) return;
    const std::string name = eb.NameWithNumber(pawn);
    StopTurretEffects(pawn);
    Parms::ActorDestroy d{};
    eb.Call(pawn, "Destroy", "Actor", &d);
    if (m_logs++ < kMaxLogsPerMap) Log("PowerPets: copy " + name + " removed (" + why + ")");
}

// v0.18.42 (L2d, 000546: a red turret-shaped box stayed by the railing after `pets` said 0): the turret's base and body are
// client effects (OnPowerDetonated's CE_TurretBase, handed over in SetupCurrentTurret; StartVFX's) that only
// SFXPawn_SentryTurret.PlayDying stops (dump SFXCharacterClass_Engineer.txt); Actor.Destroy alone leaves them standing.
void PowerPets::StopTurretEffects(APawn* pawn) {
    EngineBridge& eb = EngineBridge::Get();
    if (!pawn || !eb.IsLiveObject(pawn) || eb.IsPendingKill(pawn) || !eb.IsA(pawn, "SFXPawn_SentryTurret")) return;
    UClass* dt = eb.FindClass("SFXDamageType_Suicide");
    if (!dt) dt = eb.FindClass("DamageType");
    const FVector at = eb.Location(pawn);
    Parms::PlayDying pd{ dt, { at.X, at.Y, at.Z } };
    const bool ok = eb.Call(pawn, "PlayDying", "SFXPawn_SentryTurret", &pd);
    Log("PowerPets: " + eb.NameWithNumber(pawn) + ": its PlayDying " + (ok ? "ran (its effects stopped)" : "failed (its effects may stay)") + " before we remove it");
}

void PowerPets::OnSessionEnded() {
    EngineBridge& eb = EngineBridge::Get();
    for (auto& [id, copy] : m_copies) DestroyCopy(copy, "the session ended");
    m_copies.clear();
    m_goneSinceMs.clear();
    std::vector<APawn*> pawns = eb.CollectPawns();
    for (APawn* p : m_frozen)                                  // our own pets fight again
        if (std::find(pawns.begin(), pawns.end(), p) != pawns.end() && !eb.IsDownOrDead(p)) eb.SetAIEnabled(p, true);
    m_frozen.clear();
    m_announced.clear();
    m_pendingOwn.clear();
    m_frozenAtMs.clear();
    m_ownMatched.clear();
}

// ---------------------------------------------------------------------------
// Probes
// ---------------------------------------------------------------------------
void PowerPets::ProbeList() {
    EngineBridge& eb = EngineBridge::Get();
    CombatSync& cs = CombatSync::Get();
    int n = 0;
    for (APawn* p : eb.CollectPawns()) {
        if (!IsPet(p)) continue;
        ++n;
        APawn* caster = Field<APawn*>(p, Actor_Instigator);
        AController* c = eb.ControllerOf(p);
        const uint32_t id = cs.NetIdOf(p);
        bool dead = false;
        const bool hostHas = NetManager::Get().IsClient() && cs.HostHas(id, &dead);
        std::string kind = "real";
        for (const auto& kv : m_copies) if (kv.second == p) kind = "our copy";
        if (m_frozen.count(p)) kind = "our own cast's (stopped)";
        if (p == m_probeCopy) kind = "probe copy";
        const FVector at = eb.Location(p);
        char line[160];
        snprintf(line, sizeof(line), " at (%.0f, %.0f, %.0f), physics %d, role %d, id %u%s", at.X, at.Y, at.Z, Field<uint8_t>(p, Actor_Physics),
                 Field<uint8_t>(p, Actor_Role), id, NetManager::Get().IsClient() ? (hostHas ? (dead ? " (dead on the host)" : " (the host has it)") : " (not on the host)") : "");
        Log("PowerPets: pet " + eb.NameWithNumber(p) + ": " + kind + ", " + (IsSquadPet(p) ? "squad" : "not squad") + ", cast by " +
            (caster ? eb.NameWithNumber(caster) : std::string("none")) + ", controller " + (c ? eb.Name(eb.ClassOf(c)) : "none") +
            (eb.IsDownOrDead(p) ? ", dead" : "") + line);
    }
    Log("PowerPets: " + std::to_string(n) + " pets here; " + std::to_string(m_copies.size()) + " copies of the host's, " +
        std::to_string(m_frozen.size()) + " of our own casts stopped");
}

void PowerPets::ProbeCopy(APawn* caster, const std::string& cls) {
    EngineBridge& eb = EngineBridge::Get();
    if (!caster) { Log("PowerPets: petcopy: no such pawn"); return; }
    if (m_probeCopy) { DestroyCopy(m_probeCopy, "a new petcopy"); m_probeCopy = nullptr; }
    const double y = eb.Rotation(caster).Yaw * (6.283185307179586 / 65536.0);
    const FVector from = eb.Location(caster);
    const FVector at(from.X + static_cast<float>(std::cos(y)) * 200.0f, from.Y + static_cast<float>(std::sin(y)) * 200.0f, from.Z + 60.0f);
    std::string how;
    APawn* copy = SpawnCopy(caster, cls, at, eb.Rotation(caster).Yaw, 20.0f, &how);
    if (!copy) { Log("PowerPets: petcopy " + cls + ": FAILED: " + how); return; }
    m_probeCopy = copy;
    m_probeUntilMs = EngineBridge::NowMs() + 20000.0;
    Log("PowerPets: petcopy: " + eb.NameWithNumber(copy) + " beside " + eb.NameWithNumber(caster) + " for 20 s (" + how + ")");
}

} // namespace ME3Coop
