#include "PortCombat.hpp"
#if ME_GAME == 2
#include "JokerWatchLE2.hpp"   // v0.21.302 (src/Game/LE2)
#endif

#include <algorithm>
#include <cctype>
#include <cmath>
#include <cstdio>
#include <cstring>
#include <map>

#include "Core/GameInfo.hpp"
#include "Core/Log.hpp"
#include "Network/NetManager.hpp"
#include "Util/Validation.hpp"
#include "GameState.hpp"
#include "PortCastFx.hpp"
#include "PortCensus.hpp"
#include "PortGame.hpp"
#include "PortScenes.hpp"
#include "PortReact.hpp"
#include "PortSquad.hpp"
#include "PortWorld.hpp"
#include "ClassScan.hpp"

namespace ME3Coop {

using namespace Sdk;

static constexpr double kSnapshotIntervalMs = 100.0;
static constexpr double kReconcileIntervalMs = 250.0;
// ME1 v0.21.383 (G6), ME2 v0.21.282
static constexpr double kSoonMs = 30.0;    // ReconcileSoon: a hit here is measured and reported this soon
static constexpr double kOwedMs = 700.0;   // the longest a copy keeps damage the host's numbers don't show
static constexpr double kDeathResendMs = 1500.0;       // v0.21.198: how long the host goes on sending a death whose body left the pawn list
static constexpr double kOrphanGraceMs = 3000.0;
static constexpr double kRebindAfterMs = 2000.0;
static constexpr float kRebindDistance = 500.0f;
static constexpr float kDamageEpsilon = 0.5f;
static constexpr float kHitRoom = 2.0f;   // v0.21.234: client: the least health an enemy's copy is kept at (our floor is 1); ME1 v0.21.362 too
static constexpr double kAIRestoreDelayMs = 1500.0;
static constexpr double kCastStartWaitMs = 1500.0;   // v0.21.15 (ME1 D4): an ordered power's cast event within this
static constexpr double kCastRetryWaitMs = 3000.0;   // v0.21.20 (001426): the retry with the AI on (it may turn or step first)
static constexpr double kToldFailedKeepMs = 10000.0;
// v0.19.22 (docs/LE2/WORKLIST_2026-10-31)
static constexpr double kMatchedGraceMs = 15000.0;     // a pawn the host had: how long its absence waits before we hide it
static constexpr double kFightLevelEveryMs = 1000.0;   // host: rooms the players' squadmates are in
static constexpr float kClientRoomReach = 8000.0f;     // v0.20.103: a room a client asked for is kept while its player is this near
static constexpr double kAllPawnsEveryMs = 10000.0;    // host: GObjects scan for pawns of loaded-but-hidden levels
static constexpr float kFightLevelReach = 2500.0f;     // a hidden room's pawn this near a player's squadmate: show the room
static constexpr float kSpawnPointReach = 600.0f;      // a factory's new pawn is this near one of its spawn points
static constexpr int kMaxLeftLogs = 60;
static constexpr double kFightRoomKeepMs = 20000.0;    // v0.19.24: a fight room is kept this long after the last player near it

#if ME_GAME == 2
// v0.19.94 (3 Nov session C2: "enemies seemed to regenerate too fast"): a co-op player's hit reaches the host as a damage report
// applied to the shield and health fields, never through TakeDamage, so SFXShield_Base.ApplyDamage (SFXGame.txt #31513) never
// restarted the shield's regen delay and an enemy a client shot began recharging at once. Restarted here the game's way.
static bool RestartShieldRegenDelay(APawn* victim) {
    EngineBridge& eb = EngineBridge::Get();
    if (!victim || !eb.IsA(victim, "BioPawn")) return false;
    Parms::ObjectReturn s{};
    if (!eb.Call(victim, "GetShields", "BioPawn", &s) || !s.ReturnValue) return false;
    UObject* shield = static_cast<UObject*>(s.ReturnValue);
    if (!eb.IsA(shield, "SFXShield_Base")) return false;
    Parms::FloatReturn d{};
    if (!eb.Call(shield, "GetShieldRegenDelay", "SFXShield_Base", &d)) return false;
    float& timer = Field<float>(shield, Shield_RegenTimer);
    timer = std::max(timer, d.ReturnValue);
    return true;
}
// v0.21.282: what BioPawn.GetCurrentHealth and GetCurrentShields add up (SFXGame.txt #8632, #8642), read from the fields: cheap enough for every tick
static bool RawVitals(APawn* p, float& health, float& shields) {
    EngineBridge& eb = EngineBridge::Get();
    if (!p || !eb.IsA(p, "BioPawn")) return false;
    auto& modules = Field<TArray<UObject*>>(p, Actor_Modules);
    UObject* dm = nullptr;
    for (int i = 0; modules.Data && i < modules.Count && i < 32 && !dm; ++i)
        if (modules.Data[i] && eb.IsA(modules.Data[i], "SFXModule_Damage")) dm = modules.Data[i];
    if (!dm) return false;
    health = Field<float>(dm, ModuleDamage_CurrentHealth);
    shields = 0.0f;
    UObject* inv = Field<UObject*>(p, Pawn_InvManager);
    if (!inv || !eb.IsLiveObject(inv)) return true;
    UObject* it = Field<UObject*>(inv, InvManager_InventoryChain);
    for (int i = 0; it && eb.IsLiveObject(it) && i < 64; ++i, it = Field<UObject*>(it, Inventory_Next))
        if (eb.IsA(it, "SFXShield_Base")) shields += Field<float>(it, Shield_CurrentShields);
    return true;
}
#endif

static PortCombat::HostileTest& HostileSlot() { static PortCombat::HostileTest t = nullptr; return t; }
void PortCombat::RegisterHostileTest(HostileTest test) { HostileSlot() = test; }

static std::string PackageOf(UObject* o) {
    const std::string path = EngineBridge::Get().FullPath(o, 12);
    const size_t dot = path.find('.');
    return dot == std::string::npos ? path : path.substr(0, dot);
}
static const char* LevelState(int st) {
    return st == 2 ? "shown" : st == 1 ? "loaded, not shown" : st == 0 ? "not loaded" : "not a streaming level";
}

PortCombat& PortCombat::Get() {
    static PortCombat instance;
    return instance;
}

void PortCombat::Initialize() {
    NetManager& net = NetManager::Get();
    net.RegisterHandler(PacketType::EnemySnapshotSync, [this](uint8_t, const uint8_t* d, size_t n) {
        if (NetManager::Get().IsClient()) HandleSnapshot(d, n);
    });
    net.RegisterHandler(PacketType::DamageReport, [this](uint8_t slot, const uint8_t* d, size_t) {
        if (!NetManager::Get().IsHost()) return;
        DamageReportPacket p; memcpy(&p, d, sizeof(p)); HandleDamageReport(slot, p);
    });
    net.RegisterHandler(PacketType::PowerCastRequest, [this](uint8_t slot, const uint8_t* d, size_t) {
        if (!NetManager::Get().IsHost()) return;
        PowerCastRequestPacket p; memcpy(&p, d, sizeof(p)); HandlePowerRequest(slot, p);
    });
    net.RegisterHandler(PacketType::PowerCastResult, [this](uint8_t, const uint8_t* d, size_t) {
        if (!NetManager::Get().IsClient()) return;
        PowerCastResultPacket p; memcpy(&p, d, sizeof(p));
        if (p.playerIndex != NetManager::Get().MySlot()) return;
        m_lastPowerResult = SafeString(p.powerName) + (p.success ? ": cast by the host" : ": " + SafeString(p.reason));
#if ME_GAME == 1
        if (PortGame::IsMeleePowerLE1(SafeString(p.powerName))) {   // the melee trial: a strike says nothing on screen, refused or not
            Log("PortCombat: melee: the host's answer: " + m_lastPowerResult);
            m_lastPowerResult.clear();
            PlayOwnOnYes(SafeString(p.powerName), p.success != 0);
            return;
        }
#endif
        GameState::Get().SetStatus(m_lastPowerResult);
#if ME_GAME == 1
        PlayOwnOnYes(SafeString(p.powerName), p.success != 0);
#endif
    });
}

// v0.19.142: this report added to the enemy's sum; the text names the sum when it holds more than this one report
std::string PortCombat::TakeReportSum(uint32_t id, float dh, float ds) {
    if (m_reportSums.size() > 512) m_reportSums.clear();
    ReportSum& r = m_reportSums[id];
    r.health += dh;
    r.shields += ds;
    ++r.count;
    if (r.count < 2) return {};
    char text[120];
    snprintf(text, sizeof(text), " [%d reports since the last line: -%.0f health -%.0f shields in all]", r.count, r.health, r.shields);
    return text;
}

bool PortCombat::DueLog(uint32_t id) {
    const double now = EngineBridge::NowMs();
    double& last = m_logMs[id];
    if (now - last < 5000.0) return false;
    last = now;
    if (m_logMs.size() > 512) m_logMs.clear();
    return true;
}

// R1.4 (ME3 item 19): object paths follow spawn order on each machine; a factory-spawned pawn is named by its factory,
// class and how many of that class it spawned before (the factory op is the same object on every machine). A pawn's
// path id is cached only once it is a second old, so a factory key found meanwhile wins.
// v0.21.160 (me2-qa 003355, N7Spdr2: the host's BioPawn_9 took BioPawn_4's key RespawnFactory_1|BioPawn#2 and its id 1888320143 after
// BioPawn_4 died; the factory's search skipped it as keyed and logged a miss): a pawn spawned at a dead pawn's freed address inherited
// every map keyed by the address (CLAUDE.md: never identify an engine object by its address alone). A pawn whose object name differs
// from the one we first saw there is a new pawn: its address's entries go
void PortCombat::ForgetIfReused(APawn* pawn) {
    const FNameRaw nm = Field<FNameRaw>(pawn, Object_Name);
    const uint64_t k = (static_cast<uint64_t>(static_cast<uint32_t>(nm.Number)) << 32) | nm.Index;
    auto [it, fresh] = m_pawnName.try_emplace(pawn, k);
    if (fresh || it->second == k) return;
    it->second = k;
    auto fk = m_factoryKey.find(pawn);
    if (fk != m_factoryKey.end() && m_reuseLogs < 20) {
        ++m_reuseLogs;
        Log("PortCombat: " + EngineBridge::Get().NameWithNumber(pawn) + " is a new pawn where a dead one was (its key " + fk->second + " was the old pawn's): forgotten");
    }
    m_idCache.erase(pawn);
    m_factoryKey.erase(pawn);
    m_firstSeenMs.erase(pawn);
    m_firstSeenAt.erase(pawn);
    m_allPawnIds.erase(pawn);
    m_rebindKeyLogged.erase(pawn);
}

#if ME_GAME == 2
// v0.21.244 (003676, 004062: the enemy engineer's combat drone was never on the client): an enemy's cast makes it, and that cast now reaches
// the client's copy of the enemy, whose own power script makes one there (PortCastFx). Its object name differs per machine, so both name it
// after its caster and a number: SpawnDrone sets the drone's own Caster (BioCombatDroneScript). An engineer has one drone, a geth
// prime up to three. A number is free again 6 s after its drone died, so the next one isn't taken for the dead one.
// v0.21.245 (004118, F4118-1: no drone was named): .244 read the drone's Owner, which is its AI by then (Pawn.PossessedBy sets it).
struct EnemyDrone { APawn* pawn; uint64_t name, epoch; uint32_t caster; int slot; double aliveMs; bool matched, ended; };
static std::vector<EnemyDrone> s_drones;
static uint64_t ObjectNameKey(const void* o) {
    const FNameRaw n = Field<FNameRaw>(o, Object_Name);
    return (static_cast<uint64_t>(static_cast<uint32_t>(n.Number)) << 32) | n.Index;
}
static void DroneTick(double now) {
    if (s_drones.empty()) return;
    EngineBridge& eb = EngineBridge::Get();
    for (EnemyDrone& d : s_drones) {
        if (d.epoch != eb.WorldEpoch() || !eb.IsLiveObject(d.pawn) || eb.IsPendingKill(d.pawn) || ObjectNameKey(d.pawn) != d.name || eb.IsDead(d.pawn)) continue;
        // v0.21.246 (004122: a drone that ended without dying kept its number until the engine cleaned it up, and each machine does that at its
        // own time, so the next drone could get two names): one without a controller, or one we ended, is over
        if (d.ended || !eb.ControllerOf(d.pawn)) continue;
        const float h = eb.GetHealth(d.pawn);
        if (h >= 1.0f || h == -1.0f) d.aliveMs = now;
    }
    s_drones.erase(std::remove_if(s_drones.begin(), s_drones.end(), [&](const EnemyDrone& d) { return d.epoch != eb.WorldEpoch() || now - d.aliveMs > 6000.0; }),
                   s_drones.end());
}
// The caster whose drone this is; null: no enemy's drone (a squad member's keeps its own way)
static APawn* DroneCaster(APawn* pawn) {
    EngineBridge& eb = EngineBridge::Get();
    if (!eb.IsA(pawn, "SFXPawn_EngineerCombatDrone")) return nullptr;
    static int32_t s_off = -1;                 // SFXPawn_EngineerCombatDrone.Caster (BioPawn): in no SDK, a content class
    static int s_tries = 0;
    if (s_off < 0) {
        if (s_tries >= 20) return nullptr;
        s_off = PropertyOffsetLE2(eb, eb.ClassOf(pawn), "Caster");
        ++s_tries;
        if (s_off >= 0 || s_tries == 20) Log("PortCombat: a combat drone's Caster is at offset " + std::to_string(s_off) + (s_off < 0 ? ": NOT found, drones keep their path ids" : ""));
        if (s_off < 0) return nullptr;
    }
    UObject* o = Field<UObject*>(pawn, s_off);
    if (!o || o == pawn || !eb.IsLiveObject(o) || eb.IsPendingKill(o) || !eb.IsA(o, "BioPawn")) return nullptr;
    APawn* by = static_cast<APawn*>(o);
    if (by == eb.PlayerPawn() || PortSquad::Get().IsPlayerPawn(by) || PortSquad::Get().Identify(by) != 0 || PortGame::IsPartyPawn(by) ||
        eb.IsA(by, "SFXPawn_Player") || eb.IsA(by, "SFXPawn_EngineerCombatDrone")) return nullptr;
    return by;
}
// v0.21.245 (004118, F4118-2: the host's drone went without dying, ours stood there for 15 s): a drone can end any moment (its time is up, its
// caster is gone), so ours goes as soon as the host stops sending it, the way the game ends one (DespawnDrone: 0.1 s left to live). Only one the
// host had, and only while the host's snapshots still come.
static double s_snapshotMs = 0;
static void DroneMatched(APawn* pawn) {
    for (EnemyDrone& d : s_drones) if (d.pawn == pawn) d.matched = true;
}
static bool EndDrone(APawn* pawn, double now) {
    EngineBridge& eb = EngineBridge::Get();
    for (EnemyDrone& d : s_drones) {
        if (d.pawn != pawn || !d.matched || d.epoch != eb.WorldEpoch() || ObjectNameKey(pawn) != d.name) continue;
        if (d.ended) return true;
        if (now - s_snapshotMs > 500.0) return false;
        d.ended = true;
        d.aliveMs = std::min(d.aliveMs, now - 1500.0);   // v0.21.246: the host's went 1.5 s ago, so its number comes free at about the same time
        Field<float>(pawn, Actor_LifeSpan) = 0.1f;
        static int s_logs = 0;
        if (s_logs < 40 && ++s_logs) Log("PortCombat: " + eb.NameWithNumber(pawn) + " (drone #" + std::to_string(d.slot) + " of " + std::to_string(d.caster) + "): the host's is gone, ours goes too");
        return true;
    }
    return false;
}
#endif

uint32_t PortCombat::NetIdOf(APawn* pawn) {
    ForgetIfReused(pawn);
    auto it = m_idCache.find(pawn);
    if (it != m_idCache.end()) return it->second;
    EngineBridge& eb = EngineBridge::Get();
#if ME_GAME == 2
    if (!m_factoryKey.count(pawn)) {   // v0.21.244
        if (APawn* by = DroneCaster(pawn)) {
            const uint32_t caster = NetIdOf(by);
            int slot = 0;
            for (bool taken = true; taken;) {
                taken = false;
                for (const EnemyDrone& d : s_drones) if (d.caster == caster && d.slot == slot && d.epoch == eb.WorldEpoch()) { taken = true; ++slot; break; }
            }
            s_drones.push_back({ pawn, ObjectNameKey(pawn), eb.WorldEpoch(), caster, slot, EngineBridge::NowMs(), false, false });
            m_factoryKey[pawn] = "drone|" + std::to_string(caster) + "#" + std::to_string(slot);
            static int s_logs = 0;
            if (s_logs < 40 && ++s_logs)
                Log("PortCombat: " + eb.NameWithNumber(pawn) + " is drone #" + std::to_string(slot) + " of " + eb.NameWithNumber(by) + " (id " + std::to_string(caster) +
                    "): named after it, the same on both machines");
        }
    }
#endif
    auto fk = m_factoryKey.find(pawn);
    const bool fromFactory = fk != m_factoryKey.end();
    uint32_t id = Fnv1a32(fromFactory ? fk->second.c_str() : eb.FullPath(pawn, 16).c_str());
    if (id == 0) id = 1;
    const double now = EngineBridge::NowMs();
    double& first = m_firstSeenMs[pawn];
    if (first == 0) { first = now; m_firstSeenAt[pawn] = eb.Location(pawn); }
    if (fromFactory || now - first >= 1000.0) m_idCache.emplace(pawn, id);
    return id;
}

#if ME_GAME == 2
// v0.21.235 (me2-qa 004015, F4015-1, Kasumi's RoadB: BioSeqAct_RespawnFactory_1 (the heavy mech) and _5 (a trooper) share their two spawn
// points, and on the client both pawns were new in one look: each took the other's name, so neither matched the host's and the mech was
// missing there): what the factory makes. A pawn's PawnType is the very object its factory holds (SFXGame.txt: PawnType =
// BioPawnType(ActorType)). null: not a BioActorFactory, or no type named
static UObject* FactoryMakes(UObject* f) {
    EngineBridge& eb = EngineBridge::Get();
    UObject* fac = Field<UObject*>(f, ActorFactory_Factory);
    if (!fac || !eb.IsLiveObject(fac) || !eb.IsA(fac, "BioActorFactory")) return nullptr;
    return Field<UObject*>(fac, BioActorFactory_ActorType);
}
#endif

void PortCombat::FactoryTick() {
    EngineBridge& eb = EngineBridge::Get();
#if ME_GAME == 2
    DroneTick(EngineBridge::NowMs());   // v0.21.244
#endif
    UClass* objVar = eb.FindClass("SeqVar_Object");
    if (!objVar) return;
    const double now = EngineBridge::NowMs();
    const double lastLookMs = m_factoryLookMs;   // v0.21.152: a pawn this activation spawned joined after that look
    m_factoryLookMs = now;
    for (UObject* f : PortScenes::Get().FactoryOps()) {
        const int32_t count = Field<int32_t>(f, ActorFactory_SpawnedCount);
        int32_t& seen = m_factoryCount[f];
        // v0.21.151 (me2-qa 003318, N7Spdr1: the host ran RespawnFactory_0 and _5 again 0.4 s after their first runs; a new run starts
        // SpawnedCount from 0, so it went 1 -> 0 -> 1 between two looks, no change was seen, and the second pawns kept a path id the
        // client's own copies don't have): a new activation whose count is not above the last one restarted the count
        const int32_t act = Field<int32_t>(f, SeqOp_ActivateCount);
        auto [ait, firstLook] = m_factoryActivations.try_emplace(f, act);
        bool restarted = false;
        if (!firstLook && ait->second != act) {
            ait->second = act;
            if (count <= seen) { restarted = count > 0; seen = 0; }   // count 0: seen before its spawn; the rise is then seen as usual
        }
        if (count != seen) {
            const int newOnes = count > seen ? count - seen : 0;
            seen = count;
            int keyedNow = 0;
            auto& links = Field<TArray<uint8_t>>(f, SeqOp_VariableLinks);
            for (int l = 0; links.Data && l < std::min(links.Count, 16); ++l) {
                uint8_t* link = links.Data + static_cast<size_t>(l) * SeqVarLink_Stride;
                if (EngineBridge::FStringToUtf8(Field<FStringRaw>(link, SeqVarLink_LinkDesc)) != "Spawned") continue;
                auto& vars = Field<TArray<UObject*>>(link, SeqVarLink_LinkedVariables);
                for (int v = 0; vars.Data && v < std::min(vars.Count, 16); ++v) {
                    UObject* var = vars.Data[v];
                    if (!var || !eb.IsA(var, objVar)) continue;
                    UObject* a = Field<UObject*>(var, SeqVarObject_ObjValue);
                    if (!a || eb.IsPendingKill(a) || !eb.IsA(a, "BioPawn")) continue;
                    APawn* p = static_cast<APawn*>(a);
                    ForgetIfReused(p);   // v0.21.160
                    // v0.21.152 (me1-code's review of v0.21.151): after a restart, a Spawned pawn that already has a key is the last run's,
                    // so this activation made nothing new (a non-spawn input, or a re-fire): accounted for, no search opened
                    if (m_factoryKey.count(p)) { if (restarted) ++keyedNow; continue; }
                    if (m_idCache.count(p)) continue;
                    const std::string base = eb.FullPath(f, 12) + "|" + eb.Name(eb.ClassOf(p));
                    m_factoryLastBase[f] = base;
                    m_factoryKey[p] = base + "#" + std::to_string(m_factoryOrdinal[base]++);
                    ++keyedNow;
                }
            }
            if (newOnes > keyedNow) {
                FactoryPending& pd = m_factoryPending[f];
                pd.n += newOnes - keyedNow;
                pd.untilMs = now + 3000.0;
                // v0.21.152: a restart seen only by the activation (no Spawned variable to confirm it) takes only a pawn first seen in the
                // last second, so a younger pawn of another spawner can't take this factory's key (and shift its numbering per machine)
                pd.maxAgeMs = restarted ? 1000.0 : 3000.0;
                // v0.21.152 (me1-code: ME1's waves fire two factories in one encounter): and no pawn first seen before the look that came
                // before this activation was noticed
                pd.notBeforeMs = restarted ? lastLookMs : 0.0;
            }
        }
        // v0.19.22 (docs/LE2/WORKLIST_2026-10-31 item 2): ME2's BioSeqAct_RespawnFactory (SFXSeqAct_AIFactory, a
        // SeqAct_ActorFactory) names its output "Last Spawned", and the Omega clinic's and the N7 room's link no variable
        // to it (E:\ME LE 2 Dump\BioD_OmgPrA_202Warzone.txt, Combat.BioSeqAct_RespawnFactory_1), so its pawns were sent
        // by path ("placed ...BioPawn_10"), which is spawn order and differs per machine. A new pawn (younger than 3 s, not
        // keyed) nearest one of the factory's SpawnPoints is the one it spawned; tried for 3 s (the pawn can join the pawn
        // list a few frames after the count goes up).
        auto pit = m_factoryPending.find(f);
        if (pit == m_factoryPending.end()) continue;
        FactoryPending& pd = pit->second;
        auto& points = Field<TArray<AActor*>>(f, ActorFactory_SpawnPoints);
        if (now > pd.untilMs) {
            // v0.21.159 (me2-qa 003344, N7Spdr2: RespawnFactory_15's and _1's first pawns were missed here and their next pawn took #0,
            // while the client keyed its copies by run, #0/#1: every later _1 key was two apart): a missed pawn still uses its number
            const auto lb = m_factoryLastBase.find(f);
            const std::string base = lb != m_factoryLastBase.end() ? lb->second : eb.FullPath(f, 12) + "|BioPawn";
            const int from = m_factoryOrdinal[base];
            m_factoryOrdinal[base] += pd.n;
            Log("PortCombat: " + eb.FullPath(f, 12) + " spawned " + std::to_string(pd.n) + " pawn(s) we couldn't find near its spawn points (sent by path; " +
                std::to_string(points.Count) + " spawn point(s); numbers #" + std::to_string(from) + (pd.n > 1 ? "-#" + std::to_string(from + pd.n - 1) : "") +
                " of " + base + " skipped so the next ones match the client's)");
            m_factoryPending.erase(pit);
            continue;
        }
#if ME_GAME == 2
        UObject* const makes = FactoryMakes(f);   // v0.21.235
#endif
        while (pd.n > 0 && points.Data && points.Count > 0) {
            APawn* best = nullptr;
            float bestD = kSpawnPointReach;
            for (APawn* p : eb.CollectPawns()) {
                if (!IsAuthorityPawn(p)) continue;
                ForgetIfReused(p);
                if (m_factoryKey.count(p)) continue;
                auto fs = m_firstSeenMs.find(p);
                if (fs != m_firstSeenMs.end() && fs->second > 0 && (now - fs->second > pd.maxAgeMs || fs->second < pd.notBeforeMs)) continue;
#if ME_GAME == 2
                // v0.21.235: a pawn of another type isn't this factory's. One that names no type is judged by place and age as before, and
                // after half a second so is one whose type no factory here holds (a level that changed it)
                if (UObject* type = makes ? PortGame::ActorTypeOf(p) : nullptr; type && type != makes) {
                    const std::vector<UObject*> all = PortScenes::Get().FactoryOps();
                    const bool anothers = std::any_of(all.begin(), all.end(), [&](UObject* o) { return FactoryMakes(o) == type; });
                    if (anothers || now < pd.untilMs - 2500.0) {
                        static int s_typeLogs = 0;
                        static std::unordered_set<std::string> s_typeSeen;
                        if (s_typeLogs < 20) {
                            const std::string line = eb.NameWithNumber(p) + " (" + eb.NameWithNumber(type) + ") isn't " + eb.FullPath(f, 12) + "'s, which makes " + eb.NameWithNumber(makes);
                            if (s_typeSeen.insert(line).second) { ++s_typeLogs; Log("PortCombat: " + line); }
                        }
                        continue;
                    }
                }
#endif
                const FVector at = eb.Location(p);
                // v0.21.159 (003344: the pawns joined our list 1-2 s after the spawn, running at 250-400 u/s): where it was first seen too
                const auto fa = m_firstSeenAt.find(p);
                for (int i = 0; i < std::min(points.Count, 64); ++i) {
                    AActor* sp = points.Data[i];
                    if (!sp || !eb.IsLiveObject(sp)) continue;
                    const FVector spAt = eb.Location(sp);
                    float d = (spAt - at).Size();
                    if (fa != m_firstSeenAt.end()) d = std::min(d, (spAt - fa->second).Size());
                    if (d < bestD) { bestD = d; best = p; }
                }
            }
            if (!best) break;   // not in the pawn list yet: next tick
            const std::string base = eb.FullPath(f, 12) + "|" + eb.Name(eb.ClassOf(best));
            const std::string key = base + "#" + std::to_string(m_factoryOrdinal[base]++);
            m_factoryLastBase[f] = base;
            m_factoryKey[best] = key;
            m_idCache.erase(best);   // a path id taken meanwhile gives way to the factory's
            --pd.n;
            if (m_factoryByPoint[base]++ < 3) {
                char line[96];
                snprintf(line, sizeof(line), " (no Spawned variable; %.0f units from one of its spawn points)", bestD);
                Log("PortCombat: " + eb.NameWithNumber(best) + " is " + key + line);
            }
        }
        if (pd.n <= 0) m_factoryPending.erase(pit);
    }
}

std::vector<PortCombat::Unmatched> PortCombat::UnmatchedHostEnemies(double minMs) const {
    std::vector<Unmatched> out;
    const double now = EngineBridge::NowMs();
    for (const auto& [id, r] : m_remote) {
        if (r.dead || r.unmatchedSince <= 0 || now - r.unmatchedSince < minMs || now - r.lastSeenMs > 1500.0) continue;
        const TransformSample* n = r.interp.Newest();
        if (!n) continue;
        out.push_back({ id, FVector(n->pos[0], n->pos[1], n->pos[2]), n->yaw });
    }
    return out;
}

#if ME_GAME == 2
int PortCombat::HostMissesFrom(UObject* factory) const {   // v0.21.269
    const auto lb = m_factoryLastBase.find(factory);
    if (lb == m_factoryLastBase.end()) return -1;
    const auto ord = m_factoryOrdinal.find(lb->second);
    const int upTo = (ord == m_factoryOrdinal.end() ? 0 : ord->second) + 32;   // a joiner's numbers are behind the host's
    const std::vector<Unmatched> missing = UnmatchedHostEnemies(0.0);
    for (int n = 0; n < upTo && !missing.empty(); ++n) {
        uint32_t id = Fnv1a32((lb->second + "#" + std::to_string(n)).c_str());
        if (id == 0) id = 1;   // as NetIdOf
        for (const Unmatched& u : missing) if (u.id == id) return 1;
    }
    return 0;
}

std::string PortCombat::TakeHostKey(const std::string& hostKey, uint32_t id) {   // v0.21.269
    EngineBridge& eb = EngineBridge::Get();
    const size_t cut = hostKey.rfind('#');
    if (cut == std::string::npos || PawnByNetId(id)) return {};
    const std::string base = hostKey.substr(0, cut);
    const double now = EngineBridge::NowMs();
    APawn* best = nullptr;
    int bestN = 0;
    for (const auto& [pawn, key] : m_factoryKey) {
        if (key.size() <= cut + 1 || key.compare(0, cut + 1, hostKey, 0, cut + 1) != 0) continue;
        if (!eb.IsLiveObject(pawn) || eb.IsPendingKill(pawn) || eb.IsDownOrDead(pawn)) continue;
        const auto cached = m_idCache.find(pawn);
        if (cached == m_idCache.end() || HostHas(cached->second, nullptr)) continue;
        const auto since = m_orphanSince.find(cached->second);
        if (since == m_orphanSince.end() || since->second <= 0 || now - since->second < kRebindAfterMs) continue;   // the host's may be about to come
        const int n = std::atoi(key.c_str() + cut + 1);
        if (!best || n < bestN) { best = pawn; bestN = n; }
    }
    if (!best) return {};
    m_orphanSince.erase(m_idCache[best]);
    m_factoryKey[best] = hostKey;
    m_idCache[best] = id;
    if (auto r = m_remote.find(id); r != m_remote.end()) r->second.unmatchedSince = 0;
    int& next = m_factoryOrdinal[base];
    next = std::max(next, std::atoi(hostKey.c_str() + cut + 1) + 1);   // the host's next one of this spawner has a higher number
    return eb.NameWithNumber(best) + " (was #" + std::to_string(bestN) + ")";
}
#endif

bool PortCombat::HostHas(uint32_t id, bool* dead) const {
    auto it = m_remote.find(id);
    if (it == m_remote.end() || EngineBridge::NowMs() - it->second.lastSeenMs > 1500.0) return false;
    if (dead) *dead = it->second.dead;
    return true;
}

// Every BioPawn but the players' own pawns: enemies, NPCs, and squadmates nobody controls (they follow the host's
// Shepard on the host; clients mirror them like enemies, ME3 v0.4.7).
#if ME_GAME == 1
// v0.21.7 (the 13 Nov session's D10, ME1 QA: END80's marauders are placed inactive and woken one at a time on the host as the last
// one dies (combat_SpawnMarauders: GetFromObjectList, Teleport, ModifyPropertyPawn Active -> SetActive, AttachToEvent of its
// death). That chain hangs on an attached death event the clients never get, so their copies stayed inactive and unseen while the
// host fought them). A copy the host shows, alive, whose behavior is inactive here is woken as the host's was (BioActorBehavior.
// SetActive(true)), its AI off again (a puppet). Three tries per pawn.
void PortCombat::WakeCopy(APawn* pawn) {
    EngineBridge& eb = EngineBridge::Get();
    UObject* beh = eb.IsA(pawn, "BioPawn") ? Field<UObject*>(pawn, BioPawn_Behavior) : nullptr;
    if (!beh || !eb.IsLiveObject(beh) || !eb.IsA(beh, "BioActorBehavior")) return;
    // v0.21.360 (E4054-1, me1-qa 004178): our own scene put Saren's flyer to sleep a moment before the host's did, and we woke it for good.
    // A copy that was active here less than 1.5 s ago waits: the host's may be about to sleep too
    const double now = EngineBridge::NowMs();
    if (Field<uint32_t>(beh, Behavior_Flags274) & Behavior_bActive) { m_activeHereMs[pawn] = now; return; }
    if (eb.IsDownOrDead(pawn)) return;
    if (auto it = m_activeHereMs.find(pawn); it != m_activeHereMs.end() && now - it->second < 1500.0) return;
    int& tries = m_wakeTries[pawn];
    if (tries >= 3) return;
    ++tries;
    Parms::BehaviorSetActive a{ 1u };
    const bool called = eb.Call(beh, "SetActive", "BioActorBehavior", &a);
    eb.SetAIEnabled(pawn, false);
    const bool awake = (Field<uint32_t>(beh, Behavior_Flags274) & Behavior_bActive) != 0;
    if (m_wakeLogs < 60 && ++m_wakeLogs)
        Log("PortCombat: " + eb.NameWithNumber(pawn) + " is active and shown on the host, inactive here: SetActive(true) " +
            (called ? (awake ? "took" : "ran, still inactive") : "FAILED") + " (try " + std::to_string(tries) + "; AI off again)");
}
#endif
// v0.21.348 (E4031-1, me1-qa 004031: our shot took Saren's copy from 1.1 to -42.8 health, his death event ran here and we saw his last scene 21.5 s
// before the host, whose Saren lived on; 004025 the same, 1 s): the level turns the 1-health floor off after his first scene
// (BioSeqAct_ModifyPropertyPawn, m_bMin1Health), here too, and ours was set only when the copy became a puppet. A copy the host has alive keeps it;
// Kismet's own question still gets the host's answer (HostMin1Health)
// ME2 v0.21.239 (me1-code's warning): the same there, e.g. the gunship of Kasumi's mission after its landing scene (BioD_PtyMtL_410Gunship,
// Combat.BioSeqAct_ModifyPropertyPawn_0)
#if ME_GAME == 1
// v0.21.388 (F74-1, me1-qa RUNT2 000076): a krogan's copy heals between a hit that ends at our floor and its measurement 24-31 ms later, so no hit
// was ever sent as lethal and a client alone couldn't kill it. The measurement takes the health seen right after the hit.
void PortCombat::NoteHitLow(APawn* pawn, uint32_t id, float health) {
    auto it = m_remote.find(id);
    if (it == m_remote.end() || health < 0 || !it->second.haveApplied || it->second.appliedPawn != pawn) return;
    float& low = it->second.hitLow;
    low = low >= 0 ? std::min(low, health) : health;
}
#endif

void PortCombat::KeepFloor(APawn* pawn) {
    EngineBridge& eb = EngineBridge::Get();
    UObject* beh = eb.IsA(pawn, "BioPawn") ? Field<UObject*>(pawn, BioPawn_Behavior) : nullptr;
    if (!beh || !eb.IsA(beh, "BioActorBehavior") || eb.IsDownOrDead(pawn)) return;
    const uint32_t bits = Behavior_bMin1Health | Behavior_bMin1HealthOverride;
#if ME_GAME == 1
    if ((Field<uint32_t>(beh, Behavior_Flags274) & bits) == bits) return;
#else
    if ((Field<uint32_t>(beh, Behavior_Flags14C) & bits) == bits) return;
#endif
    eb.SetMin1Health(pawn, true);
    static int s_logs = 0;
    if (s_logs < 40 && ++s_logs) Log("PortCombat: " + eb.NameWithNumber(pawn) + " had lost its 1-health floor here (the level's doing): on again, only the host's word kills it");
}
#if ME_GAME == 2
// v0.21.247 (F4127-1, me2-qa 004127: a client that loaded during wave 3 had the last Vasir in sight, no name plate, no enemy): her own entrance
// didn't run there, and our SetActive gives no side: no FactionClass, no squad. Such a copy takes the faction of an enemy we have here (the same
// class of pawn first), else the game's BioFaction_Hostile1. A copy that has a side of its own keeps it.
static UObject* FactionOf(APawn* pawn) {
    EngineBridge& eb = EngineBridge::Get();
    if (!pawn || !eb.IsA(pawn, "BioPawn")) return nullptr;
    if (UObject* f = Field<UObject*>(pawn, BioPawn_FactionClass)) return f;
    UObject* squad = Field<UObject*>(pawn, BioPawn_Squad);
    return squad && eb.IsLiveObject(squad) && eb.IsA(squad, "BioBaseSquad") ? Field<UObject*>(squad, BioBaseSquad_SquadFaction) : nullptr;
}
static bool GiveHostileFaction(APawn* pawn, std::string& how) {
    EngineBridge& eb = EngineBridge::Get();
    if (UObject* has = FactionOf(pawn)) { how = std::string("it has a faction, ") + (eb.IsLiveObject(has) ? eb.Name(has) : "gone") + ": left alone"; return false; }
    const PortCombat::HostileTest t = HostileSlot();
    UObject* best = nullptr;
    std::string from;
    for (APawn* p : eb.CollectPawns()) {
        if (!t || p == pawn || !eb.IsA(p, "BioPawn") || eb.IsDownOrDead(p) || t(p) != 1) continue;
        UObject* f = FactionOf(p);
        if (!f || !eb.IsLiveObject(f)) continue;
        const bool same = eb.ClassOf(p) == eb.ClassOf(pawn);
        if (best && !same) continue;
        best = f;
        from = eb.NameWithNumber(p) + "'s";
        if (same) break;
    }
    if (!best) { best = eb.FindClass("BioFaction_Hostile1"); from = "the game's"; }
    if (!best) { how = "no hostile faction here"; return false; }
    Field<UObject*>(pawn, BioPawn_FactionClass) = best;
    how = "it had no faction and takes " + from + " " + eb.Name(best);
    return true;
}
#endif
#if ME_GAME == 1 || ME_GAME == 2   // ME2 v0.21.247
// v0.21.347 (E4025-1, me1-qa 004028: the geth the host dropped into Saren's fight showed 'Talk' and no health bar here): the level moves a geth from
// its inactive squad to the active combat squad after its drop, and each game picks that geth itself, so ours changed another one's squad.
// A living copy, shown on both, that fights the players on the host and has been on no hostile side here for 1 s joins a hostile squad (3 tries).
// Never the other way round: one hostile only here is left alone.
void PortCombat::KeepSide(APawn* pawn, RemoteEnemy& r, double now) {
    if (now < r.sideCheckMs || r.sideTries >= 3) return;
    r.sideCheckMs = now + 250.0;
    EngineBridge& eb = EngineBridge::Get();
    const HostileTest t = HostileSlot();
    if (!r.hostile || r.hidden || !t || (Field<uint32_t>(pawn, Actor_HiddenFlags) & Actor_bHidden) || Field<uint8_t>(pawn, Actor_Physics) == Physics_Interpolating ||
        eb.IsDownOrDead(pawn) || t(pawn) != 0) { r.sideOffMs = 0; return; }
    if (r.sideOffMs <= 0) r.sideOffMs = now;
    if (now - r.sideOffMs < 1000.0) return;
#if ME_GAME == 1
    const PortGame::StandInSupport* ss = PortGame::GetStandInSupport();
    if (!ss || !ss->joinHostile) return;
#endif
    ++r.sideTries;
    r.sideOffMs = 0;
    r.sideCheckMs = now + 2000.0;
    std::string how;
#if ME_GAME == 1
    ss->joinHostile(pawn, how);
#else
    GiveHostileFaction(pawn, how);
#endif
    if (m_sideLogs < 60 && ++m_sideLogs)
        Log("PortCombat: " + eb.NameWithNumber(pawn) + " fights the players on the host, not here: " + how + "; hostile now " + std::to_string(t(pawn)) +
            " (try " + std::to_string(r.sideTries) + ")");
}
#endif
#if ME_GAME == 2
static bool IsPlotProtected(APawn* pawn) {
    EngineBridge& eb = EngineBridge::Get();
    UObject* beh = eb.IsA(pawn, "BioPawn") ? Field<UObject*>(pawn, BioPawn_Behavior) : nullptr;
    if (!beh || !eb.IsLiveObject(beh) || !eb.IsA(beh, "BioActorBehavior")) return false;
    Parms::BoolReturn m{ 0 };
    return eb.Call(beh, "IsPlotProtected", "BioActorBehavior", &m) && m.ReturnValue;
}
// v0.21.248 (F4127-1, me2-qa 004144: the last Vasir was an enemy on the client at last, and no hit took anything off her): the level places its
// Vasirs plot protected, and only her entrance (Spectre_Entrance, 'Turn on Spectre') ends that; it didn't run on that client. A living copy that
// fights the players on the host, shown on both, protected here for 1 s and not on the host, loses it the way the level does it (5 tries).
// Never the other way round: a hit on one the host's game protects does nothing there.
void PortCombat::DropProtection(APawn* pawn, RemoteEnemy& r, double now) {
    if (now < r.guardCheckMs || r.guardTries >= 5) return;
    r.guardCheckMs = now + 250.0;
    EngineBridge& eb = EngineBridge::Get();
    if (!r.hostile || r.plotProtected || r.hidden || (Field<uint32_t>(pawn, Actor_HiddenFlags) & Actor_bHidden) ||
        Field<uint8_t>(pawn, Actor_Physics) == Physics_Interpolating || eb.IsDownOrDead(pawn) || !IsPlotProtected(pawn)) { r.guardedMs = 0; return; }
    if (r.guardedMs <= 0) r.guardedMs = now;
    if (now - r.guardedMs < 1000.0) return;
    ++r.guardTries;
    r.guardedMs = 0;
    uint32_t& f = Field<uint32_t>(Field<UObject*>(pawn, BioPawn_Behavior), Behavior_Flags14C);
    const uint32_t was = f;
    f = (f | Behavior_bPlotProtectedOverride) & ~Behavior_bPlotProtected;
    static int s_logs = 0;
    if (s_logs < 60 && ++s_logs) {
        char b[160];
        snprintf(b, sizeof b, " is plot protected here, not on the host: protection off (flags 0x%X -> 0x%X); protected now %d (try %d)", was, f, IsPlotProtected(pawn) ? 1 : 0, r.guardTries);
        Log("PortCombat: " + eb.NameWithNumber(pawn) + b);
    }
}
#endif
// v0.21.350 (E4054-1, me1-qa 004054: Saren's flyer stayed in the air on the client through his own end scene; with it 4 geth, and in 004028-004054
// every 'hidden' difference was host=1 client=0): the host's game puts an enemy to sleep (its behavior inactive, no ticks), which hides it; ours is a
// puppet, so it never sleeps. An enemy the host has kept hidden for 1 s and that is shown here is hidden here too; the mirror shows it again as
// soon as the host's is shown. Only one that fights the players: a bystander near us may sleep on the host only because Shepard is far away.
// ME2 v0.21.240 (me2-qa 003901, 004008: Vasir's pawn of wave 3B, hidden on the host as the wave ended, stayed in sight on the client, 15 s and longer):
// the same there. She ends her wave in a matinee that ours may still be held by (physics interpolating), so that one waits 3 s instead of never; and she
// counts as no enemy once her wave is over, so it is enough that the copy was one while the host showed it.
void PortCombat::KeepHidden(APawn* pawn, RemoteEnemy& r, double now) {
    EngineBridge& eb = EngineBridge::Get();
    const HostileTest t = HostileSlot();
    const bool matinee = Field<uint8_t>(pawn, Actor_Physics) == Physics_Interpolating;
#if ME_GAME == 2
    if (r.foughtPawn != pawn) { r.foughtPawn = pawn; r.fought = false; r.foughtAskMs = 0; }
    if (!r.hidden && !r.fought && !r.dead && now >= r.foughtAskMs) {
        r.foughtAskMs = now + 1000.0;
        r.fought = t && t(pawn) == 1;
    }
    const bool fought = r.fought;
    const double holdMs = matinee ? 3000.0 : 1000.0;
#else
    // v0.21.360 (E4054-1 again, 004178, 004140, 004148, 004077: the host's flyer hidden, ours never): as in ME2, what counts is that the host's
    // was an enemy while shown, and a copy held by a matinee of ours waits 5 s (our scenes run up to 4 s behind) instead of for ever
    if (r.foughtPawn != pawn) { r.foughtPawn = pawn; r.fought = false; }
    if (r.hostile && !r.hidden) r.fought = true;
    const bool fought = r.fought || r.hostile;
    const double holdMs = matinee ? 5000.0 : 1000.0;
#endif
    if (!r.hidden || r.dead || (Field<uint32_t>(pawn, Actor_HiddenFlags) & Actor_bHidden)) {
        r.shownHereMs = 0;
        return;
    }
    if (r.shownHereMs <= 0) { r.shownHereMs = now; return; }
    if (now - r.shownHereMs < holdMs || r.hideTries >= 10) return;
    r.shownHereMs = now;   // asked again after the same time
    if (eb.IsDownOrDead(pawn) || PortSquad::Get().Identify(pawn) != 0 || PortGame::IsPartyPawn(pawn) || !(fought || (t && t(pawn) == 1))) {
#if ME_GAME == 1
        static int s_left = 0;
        if (m_leftShown.insert(pawn).second && s_left < 40 && ++s_left)
            Log("PortCombat: " + eb.NameWithNumber(pawn) + " in " + PackageOf(pawn) + " is hidden on the host, left shown here: " +
                (eb.IsDownOrDead(pawn) ? "down or dead here" : PortSquad::Get().Identify(pawn) != 0 || PortGame::IsPartyPawn(pawn) ? "a squadmate" : "never an enemy of ours"));
#endif
        return;
    }
    ++r.hideTries;
    r.shownHereMs = 0;
    Hide(pawn, true);
    m_hidden.insert(pawn);
    static int s_logs = 0;
    if (s_logs < 60 && ++s_logs)
        Log("PortCombat: hid " + eb.NameWithNumber(pawn) + " in " + PackageOf(pawn) + ": hidden on the host for " + std::to_string(static_cast<int>(holdMs / 1000.0)) + " s, shown here (time " + std::to_string(r.hideTries) + (matinee ? "; a matinee has ours" : "") + ")");
}
#if ME_GAME == 1
// v0.21.345 (E4018-1, me1-qa 004018: four of Saren's geth and Saren himself ran their own AI here for 11 to 37 s and shot the host's Shepard's
// copy): a copy's AI was switched off once, when the mirror took it; as the matinee that drops a geth into the arena ended, the game gave it its
// own controller back, and nothing looked again. A living copy (never a squadmate's: PortSquad and the casts switch those) with an AI of its
// own for 0.3 s, out of a matinee, is switched off again; more slowly after 10 times, should something here keep giving it back.
void PortCombat::KeepAIOff(APawn* pawn, double now) {
    EngineBridge& eb = EngineBridge::Get();
    AController* ai = eb.ControllerOf(pawn);
    if (!ai || !eb.IsA(ai, "BioAiController") || eb.IsA(ai, "BioAI_Inactive") || eb.IsDownOrDead(pawn) ||
        Field<uint8_t>(pawn, Actor_Physics) == Physics_Interpolating) {
        auto it = m_aiBack.find(pawn);
        if (it != m_aiBack.end()) it->second.sinceMs = 0;
        return;
    }
    AIBack& a = m_aiBack[pawn];
    if (a.sinceMs <= 0) a.sinceMs = now;
    if (now - a.sinceMs < 300.0 || now < a.nextMs) return;
    const std::string was = eb.Name(eb.ClassOf(ai));
    const bool ok = eb.SetAIEnabled(pawn, false);
    ++a.times;
    a.sinceMs = 0;
    a.nextMs = now + (a.times < 10 ? 300.0 : 5000.0);
    if (m_aiBackLogs < 80 && ++m_aiBackLogs)
        Log("PortCombat: " + eb.NameWithNumber(pawn) + " had its own AI back here (" + was + "): " + (ok ? "off again" : "could NOT be switched off") +
            " (time " + std::to_string(a.times) + ")");
}
// v0.21.339 (E3963-1, me1-qa 003970: the drones' ticks were off and their physics none on the client, on and flying on the host): the game
// puts a pawn that stands in no streaming trigger it knows of into stasis, and a copy's touches of those triggers are skipped here
// (StreamTouchAllowed; .300 mended this for the host only). A copy in stasis isn't posed and its mesh doesn't follow it. So a living copy
// out of a scene whose tick is off for 0.3 s while the host moves it (50+ units) or its mesh lies far off: SetTickIsDisabled(false)
void PortCombat::OutOfStasis(APawn* pawn, double now) {
    EngineBridge& eb = EngineBridge::Get();
    if (!eb.IsA(pawn, "BioPawn")) return;
    const uint8_t phys = Field<uint8_t>(pawn, Actor_Physics);
    if (!(Field<uint32_t>(pawn, Actor_HiddenFlags) & Actor_bTickIsDisabled) || phys == Physics_Interpolating || phys == Physics_RigidBody) {
        if (auto it = m_stasis.find(pawn); it != m_stasis.end()) it->second.sinceMs = 0;
        return;
    }
    const FVector at = eb.Location(pawn);
    StasisSeen& k = m_stasis[pawn];
    if (k.sinceMs == 0) { k.sinceMs = now; k.at[0] = at.X; k.at[1] = at.Y; k.at[2] = at.Z; return; }
    if (now - k.sinceMs < 300.0 || k.tries >= 10) return;
    const float moved = (at - FVector(k.at[0], k.at[1], k.at[2])).Size();
    float off = 0;
    if (UObject* m = Field<UObject*>(pawn, Pawn_Mesh); m && eb.IsLiveObject(m)) {
        const float* b = &Field<float>(m, PrimComp_Bounds);
        off = (FVector(b[0], b[1], b[2]) - at).Size();
    }
    // v0.21.372 (E4286-1, me1-qa 004298: the husks on PRO10_07's spikes): one held in an action station doesn't move, and its mesh stays where
    // it was before it was put there (88 to 262 units off)
    const float farOff = PortGame::InActionStation(pawn) ? 40.0f : 2000.0f;
    if (moved < 50.0f && off < farOff) return;
    ++k.tries;
    k.sinceMs = 0;
    Parms::BoolParm p{ 0u };
    const bool ok = eb.Call(pawn, "SetTickIsDisabled", "Actor", &p);
    char line[240];
    snprintf(line, sizeof line, " was in stasis here (tick off, physics %u; moved %.0f units, mesh %.0f units off): tick %s (try %d)", phys, moved, off,
             !ok ? "call FAILED" : (Field<uint32_t>(pawn, Actor_HiddenFlags) & Actor_bTickIsDisabled) ? "still off" : "on", k.tries);
    if (m_wakeLogs < 60 && ++m_wakeLogs) Log("PortCombat: " + eb.NameWithNumber(pawn) + line);
}
// v0.21.339 (me1-qa E3963-1, 003963 and 003967: after Eden Prime's ambush scene the client neither saw nor hit the drones): in such a scene
// the actors stand at the world's origin and the animation holds the world positions. The host's drones go back to their places when its
// scene ends; ours went there too while our scene, a moment behind, still posed them, so their meshes lay at twice the place, turned by
// their yaw. Out of view a mesh's pose isn't updated, so there they stayed. A living copy no scene moves (physics) whose mesh lies over
// 2000 units from it for 0.3 s: bUpdateSkelWhenNotRendered on and ForceUpdate each tick until it is back for 0.5 s; then the flag as it was.
void PortCombat::BringMeshBack(APawn* pawn, double now) {
    EngineBridge& eb = EngineBridge::Get();
    if (!eb.IsA(pawn, "BioPawn")) return;
    std::vector<UObject*> meshes;
    if (UObject* m = Field<UObject*>(pawn, Pawn_Mesh); m && eb.IsLiveObject(m)) meshes.push_back(m);
    if (meshes.empty()) return;
    auto it = m_meshBack.find(pawn);
    const uint8_t phys = Field<uint8_t>(pawn, Actor_Physics);
    const bool scene = phys == Physics_Interpolating || phys == Physics_RigidBody;
    const FVector at = eb.Location(pawn);
    const float* b = &Field<float>(meshes[0], PrimComp_Bounds);
    const float off = (FVector(b[0], b[1], b[2]) - at).Size();
    if (it == m_meshBack.end()) {
        if (scene || off < 2000.0f) return;
        it = m_meshBack.emplace(pawn, MeshBack{}).first;
    }
    MeshBack& k = it->second;
    auto& arr = Field<TArray<UObject*>>(pawn, BioPawn_Meshes);
    for (int i = 0; arr.Data && i < arr.Count && i < 16; ++i)
        if (UObject* m = arr.Data[i]; m && eb.IsLiveObject(m) && eb.IsA(m, "SkeletalMeshComponent") && std::find(meshes.begin(), meshes.end(), m) == meshes.end()) meshes.push_back(m);
    auto stop = [&](const char* how) {
        for (UObject* m : meshes)
            for (const auto& [was, on] : k.flags)
                if (was == m && !on) Field<uint32_t>(m, SkelMeshComp_Flags438) &= ~SkelMeshComp_bUpdateSkelWhenNotRendered;
        char line[200];
        snprintf(line, sizeof line, "'s mesh %s after %.0f ms (%.0f units from the pawn, physics %u)", how, now - k.startMs, off, phys);
        if (m_wakeLogs < 60 && ++m_wakeLogs) Log("PortCombat: " + eb.NameWithNumber(pawn) + line);
        k.flags.clear();
        k.startMs = k.farSinceMs = k.nearSinceMs = 0;
    };
    if (k.startMs == 0) {
        if (scene || off < 2000.0f || k.tries >= 5) { k.farSinceMs = 0; return; }
        if (k.farSinceMs == 0) k.farSinceMs = now;
        if (now - k.farSinceMs < 300.0) return;
        ++k.tries;
        k.startMs = now;
        for (UObject* m : meshes) {
            uint32_t& f = Field<uint32_t>(m, SkelMeshComp_Flags438);
            k.flags.emplace_back(m, (f & SkelMeshComp_bUpdateSkelWhenNotRendered) != 0);
            f |= SkelMeshComp_bUpdateSkelWhenNotRendered;
        }
        char line[260];
        snprintf(line, sizeof line, "'s mesh lies %.0f units from the pawn (a scene's pose left on it; actor (%.0f, %.0f, %.0f), mesh (%.0f, %.0f, %.0f), physics %u): updated although not drawn (try %d)",
                 off, at.X, at.Y, at.Z, b[0], b[1], b[2], phys, k.tries);
        if (m_wakeLogs < 60 && ++m_wakeLogs) Log("PortCombat: " + eb.NameWithNumber(pawn) + line);
    }
    if (scene) { stop("left to a scene"); return; }
    for (UObject* m : meshes) { Parms::ForceUpdate u{ 0 }; eb.Call(m, "ForceUpdate", "ActorComponent", &u); }
    if (off >= 500.0f) k.nearSinceMs = 0;
    else if (k.nearSinceMs == 0) k.nearSinceMs = now;
    else if (now - k.nearSinceMs >= 500.0) { stop("is back"); return; }
    if (now - k.startMs > 10000.0) stop("did NOT come back");
}
#endif

bool PortCombat::IsAuthorityPawn(APawn* pawn) {
    EngineBridge& eb = EngineBridge::Get();
    if (!pawn || pawn == eb.PlayerPawn() || !eb.IsA(pawn, "BioPawn")) return false;
#if ME_GAME == 1
    // v0.20.10 (ME1 000493): ME1's thrown tech powers (Damping, EMP, Sabotage, mines) are BioPawns of their own
    // (BioSpawnBeacon.SpawnBeacon sets Tag 'TechBeacon'; each game spawns its own), never an enemy to match.
    static FNameRaw s_beacon{};
    static bool s_haveBeacon = false;
    static double s_lookedMs = -1e9;
    if (!s_haveBeacon) {
        const double now = EngineBridge::NowMs();
        if (now - s_lookedMs > 5000.0) { s_lookedMs = now; s_haveBeacon = eb.FindName("TechBeacon", s_beacon); }
    }
    if (s_haveBeacon) {
        const FNameRaw tag = eb.TagOf(pawn);
        if (tag.Index == s_beacon.Index && tag.Number == s_beacon.Number) return false;
    }
    // v0.21.176 (me1-qa 002158, the UNC52 Mako launch): with the host in the Mako its PlayerPawn is the Mako, so its own Shepard
    // (SFXPawn_Player_2) went out as a host pawn and the client matched it to its own Shepard SFXPawn_Player_4 (0 units), which PortSquad
    // already mirrors. In ME1 an SFXPawn_Player is always a Shepard (the player's, a mirror or the host body; the SDK has no subclass, no
    // enemy uses it), never a host pawn to match.
    if (eb.IsA(pawn, "SFXPawn_Player")) return false;
#endif
    // v0.21.174 (me1-qa 002149, the UNC52 landing: the client's host body SFXPawn_Player_5, spawned 10 s before for the host's Shepard,
    // was matched by position (85 units) to the host's squadmate BioPawn_4; 'DIVERGE pawn#d648bd4d hidden' for 40 s): the host body (ME1's
    // stand-in for the host on a client; ME2 has none) is never a host pawn to match. (Not IsHubBody: in ME1 that is true for any
    // identified squadmate with a controller, the host's real mission squadmates included.)
    if (APawn* hb = PortGame::HostBody(); hb && pawn == hb) return false;
    return !PortSquad::Get().IsPlayerPawn(pawn);
}

float PortCombat::HostMaxHealth(APawn* pawn) const {
    const auto it = m_idCache.find(pawn);
    if (it == m_idCache.end()) return -1.0f;
    const auto r = m_remote.find(it->second);
    return r == m_remote.end() ? -1.0f : r->second.healthMax;
}

APawn* PortCombat::PawnByNetId(uint32_t id) const {
    for (const auto& [pawn, pid] : m_idCache) if (pid == id) return pawn;
    return nullptr;
}

// v0.21.302: the Collector attack on the Normandy, while the host plays Joker (ME2)
static bool JokerFight() {
#if ME_GAME == 2
    return JokerWatchLE2::FightHere();
#else
    return false;
#endif
}
static bool NotInJokerFight(APawn* p) {
#if ME_GAME == 2
    return JokerWatchLE2::OthersPawn(p);
#else
    (void)p;
    return false;
#endif
}
// a pawn of the attack's levels never gets its AI back on a client: its fight is the host's
static bool StaysStill(APawn* p) {
#if ME_GAME == 2
    return JokerWatchLE2::InAttackLevel(EngineBridge::Get().FullPath(p, 6));
#else
    (void)p;
    return false;
#endif
}
std::unordered_map<uint32_t, APawn*> PortCombat::BuildLocalIndex() {
    std::unordered_map<uint32_t, APawn*> out;
    std::unordered_map<APawn*, uint32_t> keep;
    for (APawn* p : EngineBridge::Get().CollectPawns()) {
        if (!IsAuthorityPawn(p)) continue;
        const uint32_t id = NetIdOf(p);
        keep.emplace(p, id);
        out.emplace(id, p);
    }
    m_idCache.swap(keep);   // forget pointers that left the world
    return out;
}

#if ME_GAME == 2
// v0.21.212 (me2-qa 003882: our game got the squadmate up within 1.5 s, three times out of three). BioPawn's state Downed, once it has laid
// the pawn down, sends its AI to SFXAI_Henchman.Dying, which waits only while that AI has enemies (a client's has none), then runs
// Resurrecting -> Resurrect (SFXGame.txt #8614, #13236, #13240). With no Controller on the pawn it skips the AI and just lies there. So the
// copy goes without its AI from Died until the pawn's own bIsDead says that step is over (at most 3 s); the AI stays switched off by our bit.
struct HeldAI { APawn* pawn; AController* ai; double sinceMs; decltype(EngineBridge::Get().WorldEpoch()) epoch; };
static std::vector<HeldAI> s_heldAI;
static void GiveAIBack(APawn* only, bool force) {
    if (s_heldAI.empty()) return;
    EngineBridge& eb = EngineBridge::Get();
    const double now = EngineBridge::NowMs();
    for (size_t i = 0; i < s_heldAI.size();) {
        const HeldAI h = s_heldAI[i];
        if (only && h.pawn != only) { ++i; continue; }
        const bool gone = h.epoch != eb.WorldEpoch() || !eb.IsLiveObject(h.pawn) || !eb.IsLiveObject(h.ai);
        const bool dead = !gone && eb.IsDead(h.pawn);
        if (!gone && !dead && !force && now - h.sinceMs < 3000.0) { ++i; continue; }
        s_heldAI.erase(s_heldAI.begin() + i);
        if (gone) continue;
        const bool empty = !Field<AController*>(h.pawn, Pawn_Controller);
        if (empty) Field<AController*>(h.pawn, Pawn_Controller) = h.ai;
        Log("PortCombat: " + eb.NameWithNumber(h.pawn) + " has its AI again " + std::to_string(static_cast<int>(now - h.sinceMs)) + " ms after Died: " +
            (dead ? "it lies" : force ? "the host's is up or the session ended" : "its bIsDead never came") + (empty ? "" : " (NOT put back: it has another controller)"));
    }
}
#endif

void PortCombat::OnSessionEnded() {
    EngineBridge& eb = EngineBridge::Get();
#if ME_GAME == 2
    GiveAIBack(nullptr, true);
#endif
#if ME_GAME == 1
    if (m_epoch == eb.WorldEpoch() && !m_early.empty()) EndEarlyHold(BuildLocalIndex(), "the session ended");
#endif
    if (m_epoch == eb.WorldEpoch()) Unpuppet(BuildLocalIndex());
    m_remote.clear();
    m_lastWordAlive.clear();
    m_aliveOrphanLogged.clear();
    m_orphanSince.clear();
    m_aiRestores.clear();
    m_pendingCasts.clear();
    m_toldFailed.clear();
    m_myPowers.clear();
    m_lastPowerResult.clear();
    m_firstSnapshotMs = 0;
    m_stats = {};
}

void PortCombat::Tick() {
    EngineBridge& eb = EngineBridge::Get();
#if ME_GAME == 2
    GiveAIBack(nullptr, false);
#endif
    if (eb.WorldEpoch() != m_epoch) {
        m_epoch = eb.WorldEpoch();
        m_idCache.clear();
#if ME_GAME == 1
        m_wakeTries.clear(); m_activeHereMs.clear(); m_meshBack.clear(); m_stasis.clear(); m_aiBack.clear();
        m_early.clear(); m_earlyFloor.clear();   // v0.21.341
#endif
        m_factoryKey.clear();
        m_rebindKeyLogged.clear();
        m_factoryOrdinal.clear();
        m_factoryCount.clear();
        m_factoryActivations.clear();
        m_firstSeenMs.clear();
        m_firstSeenAt.clear();
        m_pawnName.clear();
        m_factoryLastBase.clear();
        m_remote.clear();
        m_lastWordAlive.clear();
        m_aliveOrphanLogged.clear();
        m_puppets.clear();
        m_hostMin1.clear();
        m_hidden.clear();
        m_preHidden.clear();
        m_hiddenHereMs.clear();
        m_hostShown.clear();
        m_shownHereMs.clear();
        m_orphanSince.clear();
        m_everMatched.clear();
        m_keptLogged.clear();
        m_keepCache.clear();
        m_allPawns.clear();
        m_allPawnsMs = m_lastFightLevelMs = 0;
        m_fightLevelShows.clear();
        m_fightRooms.clear();
        m_clientRooms.clear();
        m_allPawnIds.clear();
        m_lastSent.clear();
        m_leftLogged.clear();
        m_recentDeaths.clear();
        m_factoryByPoint.clear();
        m_factoryPending.clear();
        m_aiRestores.clear();
        m_pendingCasts.clear();
        m_toldFailed.clear();
        m_firstSnapshotMs = 0;
        m_rebinds = 0;
        m_stats = {};
    }
    NetManager& net = NetManager::Get();
    if (!net.IsActive() || !eb.InGame()) return;
    const double now = EngineBridge::NowMs();
    if (eb.InMission() || PortGame::SoloCombatMap() || JokerFight()) FactoryTick();   // before any id is asked for this frame; v0.21.141: Arrival too
    if (net.IsHost()) HostTick(now); else ClientTick(now);
}

// ===============================================================================================================
// Host
// ===============================================================================================================
#if ME_GAME == 2
static void DyingTick(double now);   // v0.21.236
static bool AnyDying();
#endif
void PortCombat::HostTick(double now) {
    EngineBridge& eb = EngineBridge::Get();
    for (auto it = m_aiRestores.begin(); it != m_aiRestores.end();) {
        if (now < it->atMs) { ++it; continue; }
        if (it->epoch == eb.WorldEpoch() && PortSquad::Get().IsPuppet(it->pawn)) eb.SetAIEnabled(it->pawn, false);
        it = m_aiRestores.erase(it);
    }
    if (!m_pendingCasts.empty()) PendingCastTick(now);   // v0.21.15 (ME1 D4; only ME1 adds any)
#if ME_GAME == 2
    if (AnyDying()) DyingTick(now);   // v0.21.236
#endif
    if (NetManager::Get().ConnectedClientCount() == 0) return;
    const bool fight = eb.InMission() || PortGame::SoloCombatMap();   // v0.21.141 (PortGame::SoloCombatMap)
    if (fight) KeepFightLevelsShown(now);   // v0.19.22 (WORKLIST_2026-10-31 item 1)
    if ((fight || JokerFight()) && now - m_lastSnapshotMs >= kSnapshotIntervalMs) {
        m_lastSnapshotMs = now;
        SendSnapshot(now);
    }
}

// The game's own 1-health floor (BioActorBehavior.IsMin1Health: Saren until his scenes, some placed pawns; ME2: gunships, the Oculus,
// Overlord's VI core). On the host none of ours is on an enemy: we floor a client's copies and the players' own bodies only.
static bool GameHoldsAtOneHealth(APawn* pawn) {
    EngineBridge& eb = EngineBridge::Get();
    UObject* beh = eb.IsA(pawn, "BioPawn") ? Field<UObject*>(pawn, BioPawn_Behavior) : nullptr;
    if (!beh || !eb.IsA(beh, "BioActorBehavior")) return false;
    Parms::BoolReturn m{ 0 };
    return eb.Call(beh, "IsMin1Health", "BioActorBehavior", &m) && m.ReturnValue;
}

#if ME_GAME == 2
// v0.21.241 (me2-qa 004062, F4062-2; 003901): a rocket drone's death can end without the game's own mark. Its explosion ends state Downed, the squad
// and SeqEvent_Death have had the death, and the pawn stays at 0 health or below, out of Downed, with bIsDead 0 (SFXGame.txt #8614: 'Auto' comes
// before bIsDead = TRUE). It is dead all the same: the clients are told so, and no late report kills it a second time.
// v0.21.242 (004067, 004069): its health is 0.2 of 1.0 afterwards, not 0, so .241's 'health <= 0' never held. The sign is now its death power
// (m_bDeathPowerUsed, or seen in Downed by us) with less than 1 health; one the game really got up again has more.
static std::unordered_map<const void*, uint64_t> s_seenDowned;   // pawn -> the world epoch it was seen in state Downed in
static std::string DeathMarks(APawn* p) {
    EngineBridge& eb = EngineBridge::Get();
    Parms::NameReturn r{};
    const bool named = eb.Call(p, "GetStateName", "Object", &r);
    const auto seen = s_seenDowned.find(p);
    char t[160];
    snprintf(t, sizeof(t), "health %.2f of %.1f, death power used %d, seen dying %d, state ", eb.GetHealth(p), eb.GetMaxHealth(p),
             (Field<uint32_t>(p, BioPawn_FlagsA94) & BioPawn_bDeathPowerUsed) ? 1 : 0, seen != s_seenDowned.end() && seen->second == eb.WorldEpoch() ? 1 : 0);
    return t + (named ? eb.FNameToString(r.ReturnValue) : std::string("?"));
}
static bool DiedUnmarked(APawn* p) {
    EngineBridge& eb = EngineBridge::Get();
    if (!p || !eb.IsA(p, "BioPawn") || eb.IsDownOrDead(p)) return false;
    const float h = eb.GetHealth(p);
    if (h >= 1.0f || h == -1.0f || eb.GetMaxHealth(p) <= 0.0f) return false;   // -1: no health known
    if (p == eb.PlayerPawn() || PortSquad::Get().IsPlayerPawn(p) || PortSquad::Get().Identify(p) != 0 || PortGame::IsPartyPawn(p)) return false;
    Parms::NameReturn r{};
    if (!eb.Call(p, "GetStateName", "Object", &r)) return false;
    if (s_seenDowned.size() > 512) s_seenDowned.clear();
    if (eb.FNameToString(r.ReturnValue) == "Downed") { s_seenDowned[p] = eb.WorldEpoch(); return false; }
    if (h <= 0.0f || (Field<uint32_t>(p, BioPawn_FlagsA94) & BioPawn_bDeathPowerUsed)) return true;
    const auto seen = s_seenDowned.find(p);
    return seen != s_seenDowned.end() && seen->second == eb.WorldEpoch();
}

// v0.21.241 (me2-qa 004062, F4062-1: the last Vasir came in with half her armour): the level sets her barrier to 0 on every screen
// (SFXSeqAct_SetCurrentShieldValue); ours lost 2500 by it, that was measured as our hit, and the host took it off her armour. What a level's op
// changes on a copy moves the measure with it; a hit of ours since the last measure still counts. (The ops that deal damage are skipped here.)
void PortCombat::OnLevelOp(UObject* op, bool after) {
    if (!op || !NetManager::Get().IsClient()) return;
    EngineBridge& eb = EngineBridge::Get();
    if (!eb.IsOnGameThread()) return;
    if (!after) {
        m_opBefore.clear();
        UObject* cls = eb.ClassOf(op);
        if (!cls) return;
        static std::unordered_map<const void*, std::pair<uint32_t, bool>> s_classes;   // class -> (its name's index, one of ours)
        const uint32_t name = static_cast<uint32_t>(Field<FNameRaw>(cls, Object_Name).Index);
        auto c = s_classes.find(cls);
        if (c == s_classes.end() || c->second.first != name) {
            const std::string n = eb.Name(cls);
            c = s_classes.insert_or_assign(cls, std::make_pair(name, n == "SFXSeqAct_SetCurrentShieldValue" || n == "SFXSeqAct_SetShieldStrength" ||
                                                                         n == "SeqAct_UNC_Pack01_SetHealth")).first;
        }
        if (!c->second.second) return;
        for (auto& [id, r] : m_remote) {
            APawn* p = static_cast<APawn*>(const_cast<void*>(r.appliedPawn));
            if (r.haveApplied && p && eb.IsLiveObject(p) && !eb.IsPendingKill(p)) m_opBefore.push_back({ id, p, eb.GetHealth(p), eb.GetShields(p) });
        }
        return;
    }
    if (m_opBefore.empty()) return;
    for (const OpBefore& b : m_opBefore) {
        auto it = m_remote.find(b.id);
        if (it == m_remote.end() || it->second.appliedPawn != b.pawn) continue;
        const float h = eb.GetHealth(b.pawn), s = eb.GetShields(b.pawn);
        const float dh = (h >= 0 && b.health >= 0) ? h - b.health : 0.0f, ds = (s >= 0 && b.shields >= 0) ? s - b.shields : 0.0f;
        if (std::fabs(dh) < 0.01f && std::fabs(ds) < 0.01f) continue;
        it->second.appliedHealth += dh;
        it->second.appliedShields += ds;
        it->second.rawLow = it->second.rawLast = -1;   // v0.21.283
        static int s_logs = 0;
        if (s_logs < 40 && ++s_logs) {
            char line[200];
            snprintf(line, sizeof(line), " (host %u): %+.0f health, %+.0f shields by the level's ", b.id, dh, ds);
            Log("PortCombat: " + eb.NameWithNumber(b.pawn) + line + eb.Name(eb.ClassOf(op)) + ", not a hit of ours: the measure moves with it");
        }
    }
    m_opBefore.clear();
}
#endif

void PortCombat::FillEntry(uint32_t id, APawn* pawn, EnemySnapshotEntry& e) const {
    EngineBridge& eb = EngineBridge::Get();
    e.netID = id;
    const FVector l = eb.Location(pawn), v = eb.Velocity(pawn);
    e.posX = l.X; e.posY = l.Y; e.posZ = l.Z;
    e.velX = v.X; e.velY = v.Y; e.velZ = v.Z;
    e.yaw = eb.Rotation(pawn).Yaw;
    e.health = eb.GetHealth(pawn);
    e.healthMax = eb.GetMaxHealth(pawn);
    e.shields = eb.GetShields(pawn);
    e.shieldsMax = eb.GetMaxShields(pawn);
    if (eb.IsDownOrDead(pawn)) e.flags |= EnemyFlags::Dead;
#if ME_GAME == 2
    else if (e.health < 1.0f && e.health != -1.0f) {   // v0.21.241: for 0.3 s, so a moment at 0 kills no copy
        struct AtZero { double ms; uint64_t epoch; bool logged; };
        static std::unordered_map<const void*, AtZero> s_atZero;
        const double now = EngineBridge::NowMs();
        if (s_atZero.size() > 256) s_atZero.clear();
        if (!DiedUnmarked(pawn)) s_atZero.erase(pawn);
        else {
            AtZero& z = s_atZero.try_emplace(pawn, AtZero{ now, eb.WorldEpoch(), false }).first->second;
            if (z.epoch != eb.WorldEpoch()) z = AtZero{ now, eb.WorldEpoch(), false };
            if (now - z.ms >= 300.0) {
                e.flags |= EnemyFlags::Dead;
                if (!z.logged) Log("PortCombat: " + eb.NameWithNumber(pawn) + " is dead here without the game's mark (" + DeathMarks(pawn) + "): the clients are told it is dead");
                z.logged = true;
            }
        }
    }
#endif
    if (Field<uint8_t>(pawn, Actor_Physics) == Physics_RigidBody) e.flags |= EnemyFlags::Ragdoll;
    // v0.21.240 (ME2; ME1 too): the photo mode's 'hide enemies' (SFXGameModePhoto.SetEnemiesHidden) hides them on the host's screen only: while that mode
    // is on (EGameModes 11 in both games), what we last said before it counts
    static std::unordered_map<const void*, bool> s_hiddenBefore;
    static uint64_t s_hiddenEpoch = 0;
    if (s_hiddenEpoch != eb.WorldEpoch() || s_hiddenBefore.size() > 1000) { s_hiddenEpoch = eb.WorldEpoch(); s_hiddenBefore.clear(); }
    bool hidden = (Field<uint32_t>(pawn, Actor_HiddenFlags) & Actor_bHidden) != 0;
    if (eb.CurrentGameMode() == 11) {
        if (auto it = s_hiddenBefore.find(pawn); it != s_hiddenBefore.end()) hidden = it->second;
    } else s_hiddenBefore[pawn] = hidden;
    if (hidden) e.flags |= EnemyFlags::Hidden;
#if ME_GAME == 1
    if (GameHoldsAtOneHealth(pawn)) e.flags |= EnemyFlags::Min1Health;   // v0.21.330
#endif
#if ME_GAME == 1 || ME_GAME == 2   // ME2 v0.21.247
    // v0.21.347 (E4025-1): asked twice a second per pawn
    struct Side { double ms = -1e12; bool hostile = false, guarded = false; };
    static std::unordered_map<const void*, Side> s_sides;
    static uint64_t s_sidesEpoch = 0;
    if (s_sidesEpoch != eb.WorldEpoch() || s_sides.size() > 1000) { s_sidesEpoch = eb.WorldEpoch(); s_sides.clear(); }
    Side& side = s_sides[pawn];
    if (const double now = EngineBridge::NowMs(); now - side.ms > 500.0) {
        side.ms = now;
        const HostileTest t = HostileSlot();
        side.hostile = t && t(pawn) == 1;
#if ME_GAME == 2
        side.guarded = IsPlotProtected(pawn);   // v0.21.248
#endif
    }
    if (side.hostile) e.flags |= EnemyFlags::Hostile;
    if (side.guarded) e.flags |= EnemyFlags::PlotProtected;   // ME2 v0.21.248
#endif
}

// v0.21.198 (me1-qa 002351: BioPawn_13 stayed alive on the client for 17 s): the game takes a dead pawn out of WorldInfo.PawnList 49-214 ms
// after its death (27 host kills in the logs), so a death rode on one or two unreliable snapshots, or on none when it came right after one.
// A pawn of our last snapshot that is gone from this one and dead is sent as dead for kDeathResendMs more, from what it was when it left
// (the body isn't read again: it may be destroyed meanwhile).
void PortCombat::NoteDeaths(const std::unordered_map<uint32_t, APawn*>& index, double now) {
    EngineBridge& eb = EngineBridge::Get();
    PortSquad& sq = PortSquad::Get();
    for (auto it = m_recentDeaths.begin(); it != m_recentDeaths.end();)
        it = (now >= it->second.untilMs || index.count(it->first)) ? m_recentDeaths.erase(it) : std::next(it);
    for (const auto& [p, id] : m_lastSent) {
        if (index.count(id) || m_recentDeaths.count(id)) continue;
        if (!p || !eb.IsLiveObject(p) || !eb.IsA(p, "BioPawn")) continue;
        const bool going = eb.IsPendingKill(p);   // being destroyed: fields only, no script on it (me2-code)
#if ME_GAME == 2
        if (going ? !eb.IsDead(p) : !(eb.IsDownOrDead(p) || DiedUnmarked(p))) continue;   // v0.21.241
#else
        if (going ? !eb.IsDead(p) : !eb.IsDownOrDead(p)) continue;
#endif
        if (p == eb.PlayerPawn() || sq.IsPlayerPawn(p) || sq.Identify(p) != 0 || PortGame::IsPartyPawn(p)) continue;   // the squad has its own sync
        RecentDeath d;
        if (going) {
            const FVector l = eb.Location(p);
            d.entry.netID = id;
            d.entry.posX = l.X; d.entry.posY = l.Y; d.entry.posZ = l.Z;
            d.entry.yaw = eb.Rotation(p).Yaw;
        } else {
            FillEntry(id, p, d.entry);
        }
        d.entry.flags |= EnemyFlags::Dead;
        d.untilMs = now + kDeathResendMs;
        m_recentDeaths.emplace(id, d);
    }
}

void PortCombat::SendSnapshot(double now) {
    auto index = BuildLocalIndex();
    if (JokerFight()) for (auto it = index.begin(); it != index.end();) it = NotInJokerFight(it->second) ? index.erase(it) : std::next(it);   // v0.21.302
    NoteDeaths(index, now);   // v0.21.198: before LogLeftSnapshot renews m_lastSent
    LogLeftSnapshot(index);   // v0.19.22: why a pawn left it
    std::vector<EnemySnapshotEntry> entries;
    entries.reserve(index.size());
    for (auto& [id, pawn] : index) {
        EnemySnapshotEntry e{};
        FillEntry(id, pawn, e);
        entries.push_back(e);
    }
    for (const auto& [id, d] : m_recentDeaths) entries.push_back(d.entry);   // v0.21.198 (none is in the index)
    m_stats.tracked = static_cast<int>(entries.size());
    const uint32_t seq = ++m_snapshotSeq;
    const size_t chunks = std::max<size_t>(1, (entries.size() + kMaxEnemiesPerPacket - 1) / kMaxEnemiesPerPacket);
    for (size_t c = 0; c < chunks; ++c) {
        const size_t off = c * kMaxEnemiesPerPacket;
        const size_t n = entries.empty() ? 0 : std::min<size_t>(kMaxEnemiesPerPacket, entries.size() - off);
        std::vector<uint8_t> buf(sizeof(EnemySnapshotHeader) + n * sizeof(EnemySnapshotEntry));
        EnemySnapshotHeader h{};
        h.sequence = seq;
        h.hostTimeMs = static_cast<uint32_t>(static_cast<uint64_t>(now));
        h.chunkIndex = static_cast<uint8_t>(c);
        h.chunkCount = static_cast<uint8_t>(chunks);
        h.count = static_cast<uint8_t>(n);
        memcpy(buf.data(), &h, sizeof(h));
        if (n) memcpy(buf.data() + sizeof(h), entries.data() + off, n * sizeof(EnemySnapshotEntry));
        NetManager::Get().BroadcastRaw(CH_TRANSFORM, buf.data(), buf.size(), false);
    }
}

// A lethal report: through TakeDamage first (XP, Kismet death events, the squad's reactions). Some pawns ignore damage
// while their script holds them (run 000075: a Freedom's Progress mech took the 7,000-point hit and stayed at 400): then
// health and shields are zeroed and the pawn's own Died runs.
// WORKLIST_2026-10-20 R4: what a kill gave the game: the squad's XP (ME1) and the victim's SeqEvent_Death triggers.
static int DeathEventCount(APawn* victim) {
    EngineBridge& eb = EngineBridge::Get();
    auto& evs = Field<TArray<UObject*>>(victim, Actor_GeneratedEvents);
    int n = 0;
    for (int i = 0; evs.Data && i < std::min(evs.Count, 32); ++i)
        if (evs.Data[i] && eb.IsLiveObject(evs.Data[i]) && eb.IsA(evs.Data[i], "SeqEvent_Death")) n += 1 + 1000 * Field<int32_t>(evs.Data[i], SeqEvent_TriggerCount);
    return n;   // (events) + 1000 x (their triggers)
}
static std::string KillCredit(int xp0, int ev0, APawn* victim) {
    const int xp1 = PortGame::SquadXP(), ev1 = DeathEventCount(victim);
    std::string s = "; squad XP " + (xp0 < 0 ? std::string("n/a") : std::to_string(xp0) + " -> " + std::to_string(xp1));
    if (ev0 % 1000 == 0) return s + ", no SeqEvent_Death on it";
    return s + ", SeqEvent_Death x" + std::to_string(ev0 % 1000) + " triggers " + std::to_string(ev0 / 1000) + " -> " + std::to_string(ev1 / 1000);
}

#if ME_GAME == 2
// v0.21.236 (me2-qa 004020: a client's last hit on the heavy mech 'ignored the lethal damage; BioPawn.Died: it is down now'): an enemy with
// a death power (heavy mechs, combat drones...) doesn't die in the hit. BioPawn.Died sends it to state Downed, which casts the power (the
// mech's explosion) and ends in Died itself (SFXGame.txt #8544, #8614). Our own Died, called on it there, finished it at once and skipped
// that. So such a pawn is left to the game; still in Downed after 15 s, it is finished the old way, so no fight waits for it.
struct DyingPawn { APawn* pawn; int32_t index; FNameRaw name; uint64_t epoch; double sinceMs; UObject* killer; };
static std::vector<DyingPawn> s_dying;
static bool AnyDying() { return !s_dying.empty(); }
static bool InDeathPower(APawn* p) {
    EngineBridge& eb = EngineBridge::Get();
    if (!p || !eb.IsA(p, "BioPawn") || eb.IsDownOrDead(p) || eb.GetHealth(p) > 0.0f) return false;
    Parms::NameReturn r{};
    return eb.Call(p, "GetStateName", "Object", &r) && eb.FNameToString(r.ReturnValue) == "Downed";
}
static void DyingTick(double now) {
    EngineBridge& eb = EngineBridge::Get();
    for (auto it = s_dying.begin(); it != s_dying.end();) {
        APawn* p = it->pawn;
        const bool same = it->epoch == eb.WorldEpoch() && eb.IsLiveAt(p, it->index) && !eb.IsPendingKill(p) &&
                          Field<FNameRaw>(p, Object_Name).Index == it->name.Index && Field<FNameRaw>(p, Object_Name).Number == it->name.Number;
        if (same && InDeathPower(p) && now - it->sinceMs < 15000.0) { ++it; continue; }
        if (same) {
            char secs[24];
            snprintf(secs, sizeof(secs), "%.1f s", (now - it->sinceMs) / 1000.0);
            const std::string nm = "PortCombat: " + eb.NameWithNumber(p);
            if (eb.IsDownOrDead(p)) Log(nm + " finished dying by itself after " + secs);
            else if (!InDeathPower(p)) Log(nm + " left its dying state alive after " + secs + ", health " + std::to_string(static_cast<int>(eb.GetHealth(p))));
            else {
                Parms::Died d{};
                d.Killer = it->killer && eb.IsLiveObject(it->killer) && eb.IsA(it->killer, "Controller") ? it->killer : nullptr;
                d.DamageType = eb.FindClass("SFXDamageType_Default");
                const FVector l = eb.Location(p);
                d.HitLocation = { l.X, l.Y, l.Z };
                eb.Call(p, "Died", "BioPawn", &d);
                Log(nm + " was still dying after " + secs + ": BioPawn.Died called, " + (eb.IsDownOrDead(p) ? "dead now" : "still alive"));
            }
        }
        it = s_dying.erase(it);
    }
}
#endif

#if ME_GAME == 1
// v0.21.389 (E4483-1, me1-qa 004483): BioPawnBehavior.ProxyTakeDamage (SFXGame.txt ~23940): the first deadly hit on a krogan casts its KRO_Regen, sets its
// health to 0, makes it invulnerable for 2 s and returns; only the next one kills it.
static UObject* DeathPowerBehavior(APawn* p) {
    EngineBridge& eb = EngineBridge::Get();
    UObject* beh = p && eb.IsA(p, "BioPawn") ? Field<UObject*>(p, BioPawn_Behavior) : nullptr;
    return beh && eb.IsLiveObject(beh) && eb.IsA(beh, "BioPawnBehavior") ? beh : nullptr;
}
static bool HasDeathPower(APawn* p) {
    UObject* beh = DeathPowerBehavior(p);
    return beh && (Field<uint32_t>(beh, PawnBehavior_Flags578) & PawnBehavior_bCanUseDeathCapabilities);
}
struct DeathPowerRun { APawn* pawn; int32_t index; uint64_t epoch; double untilMs, lastsMs; };
static std::vector<DeathPowerRun> s_deathPowers;   // host
static bool RunsDeathPower(APawn* p) {
    EngineBridge& eb = EngineBridge::Get();
    const double now = EngineBridge::NowMs();
    s_deathPowers.erase(std::remove_if(s_deathPowers.begin(), s_deathPowers.end(), [&](const DeathPowerRun& r) {
        return now > r.untilMs || r.epoch != eb.WorldEpoch(); }), s_deathPowers.end());
    for (auto it = s_deathPowers.begin(); it != s_deathPowers.end(); ++it) {
        if (it->pawn != p || it->index != Field<int32_t>(p, Object_Index)) continue;
        // v0.21.393 (me1-qa RUNT2 000096): the 2 s are the game's fallback; the power ends the invulnerability itself as it lands
        // (BioRegenBurstScript.OnImpact), and the host's squad can hurt it from then on. So the game is asked
        UObject* beh = DeathPowerBehavior(p);
        Parms::BoolReturn r{ 0 };
        if (beh && eb.Call(beh, "IsInvulnerable", "BioActorBehavior", &r) && r.ReturnValue) return true;
        if (static int s_logs = 0; s_logs < 40 && ++s_logs)
            Log("PortCombat: " + eb.NameWithNumber(p) + " can be hurt again, seen at a player's hit " +
                std::to_string(static_cast<int>(now - (it->untilMs - it->lastsMs))) + " ms after its death power began; health " + std::to_string(static_cast<int>(eb.GetHealth(p))));
        s_deathPowers.erase(it);
        return false;
    }
    return false;
}
#endif

bool PortCombat::Kill(APawn* victim, APawn* instigator, float amount) {
    EngineBridge& eb = EngineBridge::Get();
    const int xp0 = PortGame::SquadXP(), ev0 = DeathEventCount(victim);
#if ME_GAME == 1
    if (RunsDeathPower(victim)) return false;   // v0.21.389: invulnerable, for the host's own shots too
    const bool hadDeathPower = HasDeathPower(victim);
#endif
    eb.ApplyDamage(victim, amount, instigator);
    if (eb.IsDownOrDead(victim)) {
        Log("PortCombat: " + eb.NameWithNumber(victim) + " died from the lethal hit" + KillCredit(xp0, ev0, victim));
        return true;
    }
#if ME_GAME == 2
    if (InDeathPower(victim)) {   // v0.21.236
        s_dying.push_back({ victim, Field<int32_t>(victim, Object_Index), Field<FNameRaw>(victim, Object_Name), eb.WorldEpoch(), EngineBridge::NowMs(),
                            instigator ? eb.ControllerOf(instigator) : nullptr });
        Log("PortCombat: " + eb.NameWithNumber(victim) + " is dying from the lethal hit: the game plays its death power first");
        return true;
    }
#endif
#if ME_GAME == 1
    // v0.21.389: the hit set off its death power: the game's own rule for the host's shots, so for a player's too (Died here killed it at once)
    auto leftToDeathPower = [&]() {
        // v0.21.390: the flag is on for every BioPawn, power or not; only a power that ran leaves the health at exactly 0
        if (!hadDeathPower || HasDeathPower(victim) || std::fabs(eb.GetHealth(victim)) > 0.01f) return false;
        const float secs = std::clamp(Field<float>(DeathPowerBehavior(victim), PawnBehavior_DeathCapabilityTime), 0.5f, 10.0f);
        s_deathPowers.push_back({ victim, Field<int32_t>(victim, Object_Index), eb.WorldEpoch(), EngineBridge::NowMs() + secs * 1000.0, secs * 1000.0 });
        if (static int s_logs = 0; s_logs < 40 && ++s_logs)
            Log("PortCombat: " + eb.NameWithNumber(victim) + " uses its death power after the lethal hit, as after the host's own: it lives, can't be hurt until the power lands (" +
                std::to_string(static_cast<int>(secs + 0.5f)) + " s at most), and the next lethal hit kills it");
        return true;
    };
    if (leftToDeathPower()) return false;
#endif
    // ME1 (run 000077): with the frozen squadmate (its BioAI_Inactive controller) as instigator the hit did nothing; the
    // host's Shepard is the squad's other instigator.
    APawn* shep = PortSquad::Get().LocalShepard();
    if (shep && shep != instigator) {
        eb.ApplyDamage(victim, amount, shep);
#if ME_GAME == 1
        if (!eb.IsDownOrDead(victim) && leftToDeathPower()) return false;
#endif
        if (eb.IsDownOrDead(victim)) {
            Log("PortCombat: " + eb.NameWithNumber(victim) + " died from the lethal hit with the host's Shepard as instigator" + KillCredit(xp0, ev0, victim));
            return true;
        }
    }
    // v0.21.342 (me1-qa 004006, E4006-1): a pawn the game keeps at 1 health outlives any hit, the host's own too; that isn't "ignored the
    // damage", and Died here killed it (it could have been Saren before his scene). It stays at 1 until the level lets it die.
    // ME2 v0.21.232: its BioPawn.Died sets bIsDead even when Pawn.Died was refused (PreventDeath), so such a boss would be half dead.
    if (GameHoldsAtOneHealth(victim)) {
        const float hit = eb.GetHealth(victim);
        if (hit > 1.0f) {   // the game refused both hits: the report counts as any other one does, down to the floor
            if (eb.GetShields(victim) > 0.0f) eb.SetShields(victim, 0.0f);
            eb.SetHealth(victim, 1.0f);
        }
        if (static int s_logs = 0; s_logs < 40 && ++s_logs) {
            char line[200];
            snprintf(line, sizeof(line), "PortCombat: %s took the lethal hit and lives: the game keeps it at 1 health (%.1f after the hit%s)",
                     eb.NameWithNumber(victim).c_str(), hit, hit > 1.0f ? ", set to 1" : "");
            Log(line);
        }
        return false;
    }
    Parms::Died d{};
    d.Killer = instigator ? eb.ControllerOf(instigator) : nullptr;
    d.DamageType = eb.FindClass(GameInfo::kGameId == 1 ? "BioDamageType" : "SFXDamageType_Default");
    const FVector l = eb.Location(victim);
    d.HitLocation = { l.X, l.Y, l.Z };
    // v0.19.1 (R4): Died first with the victim's numbers as they are: ME1's BioPawn.Died runs ReactToDeath (kill XP,
    // SeqEvent_Death, the kill count) only `if (IsDead() == FALSE)`, and a pawn at 0 health may already count as dead.
    bool called = eb.Call(victim, "Died", "BioPawn", &d);
    if (eb.IsDownOrDead(victim)) {
        Log("PortCombat: " + eb.NameWithNumber(victim) + " ignored the lethal damage; BioPawn.Died: it is down now" + KillCredit(xp0, ev0, victim));
        return true;
    }
    const float h0 = eb.GetHealth(victim), s0 = eb.GetShields(victim);
    eb.SetShields(victim, 0.0f);
    eb.SetHealth(victim, 0.0f);
    called = eb.Call(victim, "Died", "BioPawn", &d) || called;
    const bool dead = eb.IsDownOrDead(victim);
    if (!dead) {   // protected: its numbers go back to what they were (a living pawn at 0 health confuses the game)
        if (h0 >= 0) eb.SetHealth(victim, h0);
        if (s0 >= 0) eb.SetShields(victim, s0);
    }
    Log("PortCombat: " + eb.NameWithNumber(victim) + " ignored the lethal damage; BioPawn.Died " + (called ? "called" : "NOT found") +
        (dead ? ": it is down now (health 0 first)" + KillCredit(xp0, ev0, victim) : ": still alive (its script protects it), health and shields put back"));
    return dead;
}

void PortCombat::HandleDamageReport(uint8_t slot, const DamageReportPacket& p) {
    if (slot == 0 || slot >= kMaxPlayers) return;
    if (!std::isfinite(p.healthDamage) || !std::isfinite(p.shieldDamage)) return;
    EngineBridge& eb = EngineBridge::Get();
    auto index = BuildLocalIndex();
    auto it = index.find(p.victimNetID);
    const std::string who = "Player " + std::to_string(slot + 1);
    if (it == index.end()) {
        if (DueLog(p.victimNetID)) Log("PortCombat: damage report from " + who + " for " + std::to_string(p.victimNetID) + " dropped: no such pawn here");
        return;
    }
    APawn* victim = it->second;
    if (eb.IsDownOrDead(victim)) return;
#if ME_GAME == 2
    if (DiedUnmarked(victim)) {   // v0.21.241 (F4062-2): Died a second time fired its SeqEvent_Death again
        if (DueLog(p.victimNetID)) Log("PortCombat: damage report from " + who + " for " + eb.NameWithNumber(victim) + " dropped: it has died here already (" +
                                       DeathMarks(victim) + ")");
        return;
    }
    if (eb.IsA(victim, "BioPawn") && eb.GetHealth(victim) < 1.0f && DueLog(p.victimNetID))
        Log("PortCombat: damage report from " + who + " for " + eb.NameWithNumber(victim) + " taken with less than 1 health here: " + DeathMarks(victim));
#endif
    // v0.19.47 (000597): after the game over the client's fight runs on for a while behind its screen and its reports
    // kept killing host enemies behind ours. A dead host Shepard means the game is over: nothing more counts.
    if (APawn* shep = eb.PlayerPawn(); shep && eb.IsDead(shep)) {
        if (DueLog(p.victimNetID)) Log("PortCombat: damage report from " + who + " for " + eb.NameWithNumber(victim) + " dropped: the host's Shepard is dead (game over)");
        return;
    }
#if ME_GAME == 1
    if (RunsDeathPower(victim)) {   // v0.21.390: the host's own shots do nothing then either
        if (static int s_logs = 0; s_logs < 40 && ++s_logs) Log("PortCombat: damage report from " + who + " for " + eb.NameWithNumber(victim) + " dropped: its death power is starting, nothing hurts it until it lands");
        return;
    }
#endif
    const float h = eb.GetHealth(victim), hMax = eb.GetMaxHealth(victim);
    const float s = eb.GetShields(victim), sMax = eb.GetMaxShields(victim);
    if (h < 0) return;
    // At most what the target can lose (limits double counting and abuse).
    const float dh = std::clamp(p.healthDamage, 0.0f, std::max(hMax, 1.0f) * 1.5f);
    const float ds = std::clamp(p.shieldDamage, 0.0f, std::max(sMax, 0.0f) * 1.5f);
    APawn* instigator = PortSquad::Get().FindCompanion(PortSquad::Get().ClaimOf(slot));
    const float newH = h - dh;
    const bool kill = p.lethal || newH <= kDamageEpsilon;
    bool killed = false, regenRestarted = false;
    if (kill) killed = Kill(victim, instigator, h + std::max(s, 0.0f) + 1000.0f);
    else {
        if (ds > 0 && s >= 0) eb.SetShields(victim, std::max(0.0f, s - ds));
        if (dh > 0) eb.SetHealth(victim, newH);
#if ME_GAME == 2
        if (dh + ds > 0) regenRestarted = RestartShieldRegenDelay(victim);   // v0.19.94
#endif
        PortReact::Get().OnReportedHit(victim, instigator, dh + ds, slot);   // v0.20.24 (ME1): the hit's reaction here and on other screens
    }
    ++m_stats.reportsApplied;
    const std::string sum = TakeReportSum(p.victimNetID, dh, ds);
    if (DueLog(p.victimNetID) || kill) {
        char line[220];
        snprintf(line, sizeof(line), "PortCombat: damage from %s applied to %s: -%.0f health -%.0f shields (was %.0f/%.0f)%s",
                 who.c_str(), eb.NameWithNumber(victim).c_str(), dh, ds, h, s, kill ? (killed ? ", killed" : ", lethal but it lives")
                                                                                     : regenRestarted ? ", its shield regen delay restarted" : "");
        Log(line + sum);
        m_reportSums.erase(p.victimNetID);
    }
}

void PortCombat::HandlePowerRequest(uint8_t slot, const PowerCastRequestPacket& p) {
    if (slot == 0 || slot >= kMaxPlayers) return;
    EngineBridge& eb = EngineBridge::Get();
    PowerCastResultPacket res{};
    res.playerIndex = slot;
    memcpy(res.powerName, p.powerName, sizeof(res.powerName));
    res.powerName[sizeof(res.powerName) - 1] = 0;
    auto reply = [&](bool ok, const std::string& why) {
        res.success = ok ? 1 : 0;
        CopyToField(res.reason, why);
        NetManager::Get().SendToSlot(slot, CH_COMBAT, res, true);
        Log("PortCombat: Player " + std::to_string(slot + 1) + " power " + SafeString(p.powerName) + (ok ? " cast (" : " refused (") + why + ")");
    };
    APawn* comp = PortSquad::Get().FindCompanion(PortSquad::Get().ClaimOf(slot));
    if (!comp) return reply(false, "your squadmate is not here");
    if (eb.IsDownOrDead(comp)) return reply(false, "you are down");
    const std::string want = SafeString(p.powerName);
    const PortGame::PowerInfo* found = nullptr;
    const auto powers = PortGame::PowersOf(comp);
    for (const auto& pw : powers) if (pw.label == want) { found = &pw; break; }
    if (!found) return reply(false, "power not available");
#if ME_GAME == 1
    if (PortGame::IsMeleePowerLE1(want)) {   // the melee trial (E312-1)
        static double s_ms[kMaxPlayers] = {};
        const double now = EngineBridge::NowMs();
        if (now - s_ms[slot] < 700.0) return reply(false, "too soon");
        s_ms[slot] = now;
        APawn* at = nullptr;
        if (p.targetNetID) {
            auto index = BuildLocalIndex();
            auto it = index.find(p.targetNetID);
            if (it != index.end() && !eb.IsDownOrDead(it->second)) at = it->second;
        }
        std::string did;
        const bool started = PortGame::MeleeLE1(comp, found->name, at, did);
        return reply(started, did + (at ? ", " + eb.NameWithNumber(at) + " " + std::to_string(static_cast<int>((eb.Location(at) - eb.Location(comp)).Size())) + " units away" : std::string(", nobody in reach")));
    }
    // v0.21.15 (D4, the 13 Nov host log: Shield Boost asked again and again, each "cast", none ever started): the host's own
    // copy of the power still recharging can't start; the player is told how long
    if (found->cooldown > 0.05f) {
        char cd[48];
        std::snprintf(cd, sizeof cd, "still recharging (%.1f s)", found->cooldown);
        return reply(false, cd);
    }
    // v0.21.21: a power the game holds off (an enemy's Suppression) can't start either
    if (found->suppressed) return reply(false, "held off by an enemy's suppression for now");
    // v0.21.170 (me1-qa 002126: a double press 0.5 s apart was 'cast' twice; the first hadn't started yet, so its recharge didn't refuse
    // the second, whose wait then ran out and retried with the copy's AI on): one order of a power per player at a time
    for (const PendingCast& pc : m_pendingCasts)
        if (pc.slot == slot && pc.label == want && pc.epoch == eb.WorldEpoch()) return reply(false, "already being cast");
    // v0.21.172 (me1-qa 002137, E2270-1 FAIL: the first Throw started 0.4 s before the second press, so nothing was pending, and Throw's
    // recharge isn't counted yet right after StartPhase; the second order never started, the client played a cast with none behind it):
    // a power accepted for this player less than 3 s ago is refused too (ME1's recharges are far longer)
    const std::string orderKey = std::to_string(slot) + "|" + want;
    if (auto lo = m_lastOrderMs.find(orderKey); lo != m_lastOrderMs.end() && EngineBridge::NowMs() - lo->second < 3000.0)
        return reply(false, "already being cast");
    // v0.21.20 (001424/001426: AR_ShieldBoost never started): the game's BioShieldBoostScript.CanStartPower is false while the
    // caster's shields are full (SFXGameContent_Powers.txt #1132)
    {
        std::string l = want;
        for (char& ch : l) ch = static_cast<char>(tolower(static_cast<unsigned char>(ch)));
        if (l.find("shieldboost") != std::string::npos) {
            const float sh = eb.GetShields(comp), mx = eb.GetMaxShields(comp);
            if (mx > 0.0f && sh >= mx - 0.5f) return reply(false, "your shields are full (Shield Boost needs them down)");
        }
    }
#endif
    APawn* target = nullptr;
    if (p.targetNetID) {
        auto index = BuildLocalIndex();
        auto it = index.find(p.targetNetID);
        if (it != index.end() && !eb.IsDownOrDead(it->second)) target = it->second;
    }
    // The squad-order path needs the squadmate's AI awake for a moment (ME2's Disabled state casts on its own).
    const bool wasPuppet = PortSquad::Get().IsPuppet(comp);
    std::string how;
    bool ok = PortGame::OrderPower(comp, found->name, target, &how);
    if (!ok && wasPuppet) {
        eb.SetAIEnabled(comp, true);
        ok = PortGame::OrderPower(comp, found->name, target, &how);
        m_aiRestores.push_back({ comp, EngineBridge::NowMs() + kAIRestoreDelayMs, eb.WorldEpoch() });
    }
    // ME2 v0.21.68 (me2-qa 002269, V267-2): a request with no target logs its spot's distance from our copy of the caster (ME1 v0.21.189
    // moved far camera spots to the caster's front: 1500 units, or a camera spot within 3000)
    // (a log line of its own: the reply's reason shows on the client)
    if (!target) {
        const FVector at(p.targetX, p.targetY, p.targetZ);
        char sb[200];
        std::snprintf(sb, sizeof sb, "PortCombat: Player %d power %s has no target here; its spot is %.0f units from %s",
                      static_cast<int>(slot) + 1, want.c_str(), (at - eb.Location(comp)).Size(), eb.NameWithNumber(comp).c_str());
        Log(sb);
    }
    reply(ok, how + (target ? " on " + eb.NameWithNumber(target) + " [id " + std::to_string(p.targetNetID) + "]"
                            : p.targetNetID ? " [asked for id " + std::to_string(p.targetNetID) + ", not here or down]" : std::string()));
#if ME_GAME == 1
    if (ok) m_lastOrderMs[std::to_string(slot) + "|" + want] = EngineBridge::NowMs();   // v0.21.172
    if (ok) m_pendingCasts.push_back({ comp, slot, found->name, want, target, EngineBridge::NowMs() + kCastStartWaitMs, !wasPuppet || (!m_aiRestores.empty() && m_aiRestores.back().pawn == comp), eb.WorldEpoch() });
#endif
}

// v0.21.15 (ME1 D4): the game's cast event for a pawn: a pending order of that power (or, failing that, of any) is done
void PortCombat::NoteCastStarted(APawn* pawn, const std::string& power) {
    for (auto it = m_pendingCasts.begin(); it != m_pendingCasts.end(); ++it) {
        if (it->comp != pawn || it->label != power) continue;
        m_pendingCasts.erase(it);
        return;
    }
    // v0.21.20: a cast we told its player had not started: it did after all
    const double now = EngineBridge::NowMs();
    for (auto it = m_toldFailed.begin(); it != m_toldFailed.end(); ++it) {
        if (it->comp != pawn || it->label != power || now > it->untilMs) continue;
        PowerCastResultPacket res{};
        res.playerIndex = it->slot;
        CopyToField(res.powerName, power);
        res.success = 1;
        CopyToField(res.reason, "started late");
        NetManager::Get().SendToSlot(it->slot, CH_COMBAT, res, true);
        Log("PortCombat: Player " + std::to_string(it->slot + 1) + "'s " + power + " started late on " + EngineBridge::Get().NameWithNumber(pawn) + "; the player is told");
        m_toldFailed.erase(it);
        return;
    }
    for (auto it = m_pendingCasts.begin(); it != m_pendingCasts.end(); ++it) {
        if (it->comp != pawn) continue;
        m_pendingCasts.erase(it);
        return;
    }
}

void PortCombat::PendingCastTick(double now) {
    EngineBridge& eb = EngineBridge::Get();
    for (size_t i = 0; i < m_pendingCasts.size();) {
        PendingCast& pc = m_pendingCasts[i];
        if (now < pc.dueMs) { ++i; continue; }
        const bool live = pc.epoch == eb.WorldEpoch() && PortSquad::Get().IsLivePawn(pc.comp) && !eb.IsDownOrDead(pc.comp);
        if (live && !pc.retried && PortSquad::Get().IsPuppet(pc.comp)) {
            // the puppet's AI-off controller didn't run the order: once more with its AI on for a moment
            pc.retried = true;
            pc.dueMs = now + kCastRetryWaitMs;
            eb.SetAIEnabled(pc.comp, true);
            std::string how;
            AActor* t = pc.target && PortSquad::Get().IsLivePawn(pc.target) && !eb.IsDownOrDead(pc.target) ? reinterpret_cast<AActor*>(pc.target) : nullptr;
            const bool ok = PortGame::OrderPower(pc.comp, pc.name, t, &how);
            m_aiRestores.push_back({ pc.comp, now + kAIRestoreDelayMs, eb.WorldEpoch() });
            Log("PortCombat: Player " + std::to_string(pc.slot + 1) + "'s " + pc.label + " didn't start on " + eb.NameWithNumber(pc.comp) +
                " in " + std::to_string(static_cast<int>(kCastStartWaitMs)) + " ms; ordered again with its AI on (" + std::to_string(static_cast<int>(kCastRetryWaitMs)) +
                " ms more): " + (ok ? how : "REFUSED (" + how + ")"));
            if (ok) { ++i; continue; }
        }
        Log("PortCombat: Player " + std::to_string(pc.slot + 1) + "'s " + pc.label + " never started on " + (live ? eb.NameWithNumber(pc.comp) : std::string("its squadmate (gone)")) + "; the player is told");
        PowerCastResultPacket res{};
        res.playerIndex = pc.slot;
        CopyToField(res.powerName, pc.label);
        res.success = 0;
        CopyToField(res.reason, "the host's game didn't start it");
        NetManager::Get().SendToSlot(pc.slot, CH_COMBAT, res, true);
        if (m_toldFailed.size() >= 16) m_toldFailed.erase(m_toldFailed.begin());
        m_toldFailed.push_back({ pc.comp, pc.slot, pc.label, now + kToldFailedKeepMs });
        m_pendingCasts.erase(m_pendingCasts.begin() + static_cast<long>(i));
    }
}

// ===============================================================================================================
// Client
// ===============================================================================================================
void PortCombat::HandleSnapshot(const uint8_t* data, size_t size) {
    (void)size;
    EnemySnapshotHeader h;
    memcpy(&h, data, sizeof(h));
    const double now = EngineBridge::NowMs();
    if (m_firstSnapshotMs == 0) m_firstSnapshotMs = now;
#if ME_GAME == 2
    s_snapshotMs = now;   // v0.21.245
#endif
    for (uint8_t i = 0; i < h.count; ++i) {
        EnemySnapshotEntry e;
        memcpy(&e, data + sizeof(h) + i * sizeof(EnemySnapshotEntry), sizeof(e));
        if (!std::isfinite(e.posX) || !std::isfinite(e.posY) || !std::isfinite(e.posZ)) continue;
        RemoteEnemy& r = m_remote[e.netID];
        TransformSample s;
        s.sequence = h.sequence;
        s.senderTimeMs = h.hostTimeMs;
        s.pos[0] = e.posX; s.pos[1] = e.posY; s.pos[2] = e.posZ;
        s.vel[0] = e.velX; s.vel[1] = e.velY; s.vel[2] = e.velZ;
        s.yaw = e.yaw;
        r.interp.FollowConnection((e.flags & EnemyFlags::Hostile) != 0);   // C1 step 2: enemies' delay follows the connection
        const bool fresh = m_clientActive && !(e.flags & (EnemyFlags::Dead | EnemyFlags::Ragdoll | EnemyFlags::Hidden))   // C1: measured
            ? r.interp.PushMeasured(s, now, (e.flags & EnemyFlags::Hostile) ? m_meterFight : m_meterRest)
            : r.interp.Push(s, now);
        if (!fresh) { r.lastSeenMs = now; continue; }   // C1 step 2: overtaken by a newer one, which has its health and state already
        {   // ME1 v0.21.383 (G6), ME2 v0.21.282: the host's fall pays off what we reported, oldest first
            float fellH = r.health >= 0 && e.health >= 0 ? r.health - e.health : 0.0f, fellS = r.shields >= 0 && e.shields >= 0 ? r.shields - e.shields : 0.0f;
            if (std::fabs(fellH) > kDamageEpsilon || std::fabs(fellS) > kDamageEpsilon) m_reconcileSoon = true;
            for (auto& o : r.owed) {
                const float ph = std::clamp(fellH, 0.0f, o.health), ps = std::clamp(fellS, 0.0f, o.shields);
                o.health -= ph; fellH -= ph;
                o.shields -= ps; fellS -= ps;
            }
        }
        r.health = e.health; r.healthMax = e.healthMax;
        r.shields = e.shields; r.shieldsMax = e.shieldsMax;
        r.dead = (e.flags & EnemyFlags::Dead) != 0;
        r.ragdoll = (e.flags & EnemyFlags::Ragdoll) != 0;
        r.hidden = (e.flags & EnemyFlags::Hidden) != 0;   // v0.21.7 (ME1 D10)
#if ME_GAME == 2
        if (!r.hidden) m_hostShown.insert(e.netID);   // v0.21.225
        if (!r.dead && r.health > 0) r.shownAlive = !r.hidden;   // v0.21.238
#endif
        r.min1 = (e.flags & EnemyFlags::Min1Health) != 0;   // v0.21.330 (ME1)
        r.hostile = (e.flags & EnemyFlags::Hostile) != 0;   // v0.21.347 (ME1)
        r.plotProtected = (e.flags & EnemyFlags::PlotProtected) != 0;   // v0.21.248 (ME2)
        r.lastSeenMs = now;
        m_lastWordAlive[e.netID] = !r.dead && e.health > 0;   // v0.21.284
    }
}

// v0.19.22 (docs/LE2/WORKLIST_2026-10-31 items 1, 3, 4): a pawn of ours the host doesn't send that we keep anyway, and
// why. The session of 30 Oct hid Mordin, a released Grunt, Omega's hub characters and live enemies whose room the host's
// game hid for a moment (its pawns leave the pawn list until it is shown again).
bool PortCombat::KeepVisible(APawn* pawn, uint32_t id, double missingMs, std::string& why) {
    const double now = EngineBridge::NowMs();
    auto c = m_keepCache.find(pawn);
    if (c != m_keepCache.end() && now - c->second.first < 2000.0) { why = c->second.second; return true; }   // checked < 2 s ago
    bool keep = true;
    if (PortSquad::Get().Identify(pawn)) why = "a squadmate";
    else {
        bool inSquad = false;
        for (APawn* p : PortGame::SquadMembers()) if (p == pawn) inSquad = true;
        HostileTest t = HostileSlot();
        if (inSquad) why = "in our squad";
        else if (t && t(pawn) == 0) why = "not hostile to us";
        else if (m_everMatched.count(id) && missingMs < kMatchedGraceMs)
            why = "the host had it; it waits " + std::to_string(static_cast<int>(kMatchedGraceMs / 1000.0)) + " s for it as a puppet";
        else keep = false;
    }
    if (keep) m_keepCache[pawn] = { now, why };
    else m_keepCache.erase(pawn);
    return keep;
}

// v0.19.22 (docs/LE2/WORKLIST_2026-10-31 item 1, the Omega clinic): the host's game streams the rooms around the host's
// Shepard, and a room it lets go takes its pawns out of the world: the enemies a client fights elsewhere stopped on the
// host and left its snapshot, and the clients hid them.
// v0.19.24 (me2-qa's 000475): the rooms weren't hidden but unloaded. ME2's BioTriggerStream.Touch runs the native DoTouch
// when the host's Shepard enters a trigger, and its new state drops "should be loaded" and "should be visible" at once, so
// the 1 s check for loaded-but-hidden rooms never saw them. Now the rooms the players fight in are remembered while they
// are loaded (every second: a player's squadmate stands on it, or one of its pawns is within 2500 units of one; pawns from
// a GObjects scan every 10 s) and, every tick for 20 s after the last such second, a remembered room the host's streaming
// lets go is asked back loaded and shown (KeepFightRooms) before the engine unloads it. A room already gone is loaded
// again only when a player's squadmate stands on it: a reload brings back the room's placed enemies alive. A room our
// game lets go again more than 6 times in 30 s is left to the game in this world (as PortSquad::KeepBodyLevelsShown does
// for ME1's hubs).
void PortCombat::KeepFightLevelsShown(double now) {
    KeepFightRooms(now);
    if (now - m_lastFightLevelMs < kFightLevelEveryMs) return;
    m_lastFightLevelMs = now;
    EngineBridge& eb = EngineBridge::Get();
    NetManager& net = NetManager::Get();
    PortSquad& sq = PortSquad::Get();
    UObject* wi = eb.WorldInfo();
    if (!wi || !eb.PC() || !eb.WorldSettled()) return;
    std::vector<std::pair<std::string, FVector>> players;   // whose squadmate, where
    std::map<std::string, std::string> want;                // level -> why
    std::unordered_set<std::string> floors;                 // levels a player's squadmate stands on
    for (uint8_t s = 1; s < kMaxPlayers; ++s) {
        if (!net.IsSlotReady(s) || !sq.ClaimOf(s)) continue;
        APawn* p = sq.FindCompanion(sq.ClaimOf(s));
        if (!p || !sq.IsLivePawn(p)) continue;
        const std::string who = "Player " + std::to_string(s + 1) + "'s " + eb.NameWithNumber(p);
        players.emplace_back(who, eb.Location(p));
        if (AActor* base = Field<AActor*>(p, Actor_Base)) {
            if (eb.IsLiveObject(base) && !eb.IsA(base, "Pawn")) {
                const std::string pkg = PackageOf(base);
                if (eb.StreamingLevelState(pkg) >= 1) { want.emplace(pkg, who + " stands on it"); floors.insert(pkg); }
            }
        }
    }
    if (players.empty()) return;
    if (now - m_allPawnsMs > kAllPawnsEveryMs) ScanAllPawns(now);
    HostileTest hostile = HostileSlot();
    for (UObject* o : m_allPawns) {
        if (!eb.IsLiveObject(o) || eb.IsPendingKill(o)) continue;
        const std::string pkg = PackageOf(o);
        if (want.count(pkg) || eb.StreamingLevelState(pkg) < 1) continue;   // loaded rooms, shown or not
        // v0.19.94 (3 Nov session B1, the host log: Omega hub townspeople kept BioD_OmgHub_100Dock, 450Market, 400Alley,
        // 460MwL_Victim ... shown against the host's own streaming, and left the snapshot again and again): a room is a fight
        // room for a squadmate or a hostile, live pawn only
        APawn* op = static_cast<APawn*>(o);
        if (!sq.Identify(op) && (eb.IsDownOrDead(op) || (hostile && hostile(op) == 0))) continue;
        const FVector at = eb.Location(static_cast<AActor*>(o));
        for (const auto& [who, pos] : players) {
            const float d = (at - pos).Size();
            if (d > (m_clientRooms.count(pkg) ? kClientRoomReach : kFightLevelReach)) continue;
            char line[64];
            snprintf(line, sizeof(line), " is %.0f units from its ", d);
            want.emplace(pkg, eb.NameWithNumber(o) + line + who);
            break;
        }
    }
    auto& levels = Field<TArray<UObject*>>(wi, WorldInfo_StreamingLevels);
    for (const auto& [pkg, why] : want) {
        UObject* ls = nullptr;
        for (int i = 0; levels.Data && i < levels.Count && i < 1024 && !ls; ++i)
            if (levels.Data[i] && _stricmp(eb.FNameToString(Field<FNameRaw>(levels.Data[i], LevelStreaming_PackageName)).c_str(), pkg.c_str()) == 0)
                ls = levels.Data[i];
        if (!ls) continue;
        FightRoom& room = m_fightRooms[pkg];
        if (room.neededMs == 0) Log("PortCombat: keeping " + pkg + " (" + LevelState(eb.StreamingLevelState(pkg)) + " here) while the players fight in it: " + why);
        room.level = ls;
        room.neededMs = now;
        room.why = why;
        room.floor = floors.count(pkg) != 0;
    }
    KeepFightRooms(now);   // the loaded-but-hidden ones at once
}

void PortCombat::ScanAllPawns(double now) {
    EngineBridge& eb = EngineBridge::Get();
    m_allPawnsMs = now;
    m_allPawns.clear();
    m_allPawnIds.clear();
    UClass* bioPawn = eb.FindClass("BioPawn");
    TArray<UObject*>* objs = eb.GObjects();
    ClassScan pawns(bioPawn);   // v0.21.253
    for (int32_t i = 0; bioPawn && objs && objs->Data && i < objs->Count; ++i) {
        UObject* o = objs->Data[i];
        if (!o || !pawns.Is(o) || eb.IsPendingKill(o) || strncmp(eb.Name(o), "Default__", 9) == 0) continue;
        m_allPawns.push_back(o);
    }
}

// v0.20.103 (8 Nov session problem 9, D6: "the geth missing on the host's screen"): the host's streaming hid BIOA_END80_14_DSG
// (its Shepard was elsewhere) while Player 2 fought its geth: the host's BioPawn_0/_25 left the snapshot ("loaded, not shown")
// and the client hid its own copies 3 s later ("the host has no such pawn"), again and again from 19:37 to 19:44; the fight-room
// keeper never took the room (its pawns were beyond 2500 units of the client's squadmate copy here). A client now names the
// pawns it hides (EnemyInfoRequest with their ids; a placed pawn's id is its path's hash on both machines): one we still have
// in a loaded room keeps that room shown, and the room stays kept while that player is within 8000 units of its live pawns.
bool PortCombat::KeepRoomOfClientEnemy(uint8_t slot, uint32_t id, double now, std::string& what) {
    EngineBridge& eb = EngineBridge::Get();
    UObject* wi = eb.WorldInfo();
    if (!wi || !eb.PC() || !eb.WorldSettled()) { what = "our world isn't settled"; return false; }
    if (m_allPawns.empty() || now - m_allPawnsMs > 2000.0) ScanAllPawns(now);
    APawn* found = nullptr;
    for (UObject* o : m_allPawns) {
        if (!eb.IsLiveObject(o) || eb.IsPendingKill(o)) continue;
        auto it = m_allPawnIds.find(o);
        if (it == m_allPawnIds.end()) {
            APawn* p = static_cast<APawn*>(o);
            auto fk = m_factoryKey.find(p);
            uint32_t h = Fnv1a32(fk != m_factoryKey.end() ? fk->second.c_str() : eb.FullPath(p, 16).c_str());
            if (h == 0) h = 1;
            it = m_allPawnIds.emplace(o, h).first;
        }
        if (it->second == id) { found = static_cast<APawn*>(o); break; }
    }
    if (!found) { what = "no pawn of ours has that id"; return false; }
    const std::string pkg = PackageOf(found);
    const int st = eb.StreamingLevelState(pkg);
    what = eb.NameWithNumber(found) + " (" + pkg + ", " + LevelState(st) + " here)";
    if (eb.IsDownOrDead(found)) { what += " is dead here"; return false; }
    if (st < 1) { what += ": its room isn't loaded here"; return false; }
    auto& levels = Field<TArray<UObject*>>(wi, WorldInfo_StreamingLevels);
    UObject* ls = nullptr;
    for (int i = 0; levels.Data && i < levels.Count && i < 1024 && !ls; ++i)
        if (levels.Data[i] && _stricmp(eb.FNameToString(Field<FNameRaw>(levels.Data[i], LevelStreaming_PackageName)).c_str(), pkg.c_str()) == 0)
            ls = levels.Data[i];
    if (!ls) { what += ": not a streaming level"; return false; }
    const bool first = m_clientRooms.find(pkg) == m_clientRooms.end();
    m_clientRooms[pkg] = now;
    FightRoom& room = m_fightRooms[pkg];
    const std::string why = "Player " + std::to_string(slot + 1) + "'s game has our " + eb.NameWithNumber(found) + " in play";
    if (room.neededMs == 0 || first)
        Log("PortCombat: keeping " + pkg + " (" + LevelState(st) + " here) while the players fight in it: " + why + " (asked by that player)");
    room.level = ls;
    room.neededMs = now;
    room.why = why;
    KeepFightRooms(now);
    return true;
}

// v0.21.244 (ME1, 15 Dec people session note 4, "enemies killed from the Mako (Geth, turrets) did not appear dead" on the clients:
// Therum's Armatures and turret BioPawn_14 took the client's lethal hit with no drop, "damage 30380.0 by nobody: health 8.5 -> 8.5",
// and KillOrphan retried it every 5 s, showing the copy each time): a copy the host's game says is dead gets the lethal hit; in ME1,
// one the hit leaves alive gets BioPawn.Died as PortCombat::Kill does on the host (first as it is, then at health 0; put back if
// it still lives). ME2 keeps the hit alone.
#if ME_GAME == 2
// v0.21.226 (me2-qa 003973, BioD_Exp1Lvl2_220Enemies: BioPawn_29, _30 and _31, who came by truck, lay ~4900 units from the host's in the air
// after their death here): the level ties a crew to its truck (SeqAct_AttachToActor, physics Interpolating) and lets it go with ops of its
// own; a copy still tied stands right only because we place it every tick, and a corpse isn't placed any more. So a copy about to die lets
// go of what carries it, at the host's last place for it.
// v0.21.227 (me2-qa 003977: BioPawn_37 let go at the host's place, with no base, and lay 6384 units off on its truck's way 6 s later): the
// level's crews don't tick (bNoTick, bHardAttach) until its script wakes them, which a client whose level picked another truck never does.
// Whether the ragdoll starts from a pose left on the truck's way isn't known: a mesh found away from its pawn is updated before the hit,
// and CorpseTrace says where pawn and mesh are over the 10 s after the death.
struct Corpse { APawn* pawn; std::string name; FVector host; double diedMs; int step; };
static std::vector<Corpse> s_corpses;
static std::string CorpseState(APawn* pawn, const FVector& host) {
    EngineBridge& eb = EngineBridge::Get();
    const FVector at = eb.Location(pawn);
    const float* v = &Field<float>(pawn, Actor_Velocity);
    UObject* base = Field<UObject*>(pawn, Actor_Base);
    float b[3] = { 0, 0, 0 };
    UObject* m = Field<UObject*>(pawn, Pawn_Mesh);
    if (m && eb.IsLiveObject(m)) { const float* o = &Field<float>(m, PrimComp_Bounds); b[0] = o[0]; b[1] = o[1]; b[2] = o[2]; }
    const uint32_t f = Field<uint32_t>(pawn, Actor_HiddenFlags);
    char line[320];
    snprintf(line, sizeof line, "at (%.0f, %.0f, %.0f), %.0f from the host's; mesh (%.0f, %.0f, %.0f), %.0f from the pawn; physics %u, velocity %.0f, no tick %d, tick off %d, hidden %d, base ",
             at.X, at.Y, at.Z, (at - host).Size(), b[0], b[1], b[2], (FVector(b[0], b[1], b[2]) - at).Size(), static_cast<unsigned>(Field<uint8_t>(pawn, Actor_Physics)),
             FVector(v[0], v[1], v[2]).Size(), (Field<uint32_t>(pawn, Actor_Flags280) & Actor_bNoTick) != 0, (f & Actor_bTickIsDisabled) != 0, (f & Actor_bHidden) != 0);
    return line + (base && eb.IsLiveObject(base) ? eb.NameWithNumber(base) : std::string("none"));
}
static void CorpseTrace(double now) {
    static const double kAt[] = { 50, 200, 500, 1000, 2000, 3000, 4500, 6000, 10000 };
    EngineBridge& eb = EngineBridge::Get();
    for (size_t i = 0; i < s_corpses.size();) {
        Corpse& c = s_corpses[i];
        if (c.step >= 9 || !eb.IsLiveObject(c.pawn) || eb.NameWithNumber(c.pawn) != c.name) { s_corpses.erase(s_corpses.begin() + i); continue; }
        if (now - c.diedMs >= kAt[c.step]) {
            while (c.step < 9 && now - c.diedMs >= kAt[c.step]) ++c.step;
            char t[40];
            snprintf(t, sizeof t, " %.0f ms after its death here: ", now - c.diedMs);
            Log("PortCombat: " + c.name + t + CorpseState(c.pawn, c.host));
        }
        ++i;
    }
}
// v0.21.228 (me2-qa 003982: BioPawn_15 stood right, pawn and mesh, and lay 2112 units off 63 ms after its hit, on the ground; it had no tick
// here, as BioPawn_12; _8 and _9, which ticked, fell where they stood): without a tick the engine's bodies stay where the last one left
// them, and the ragdoll starts there. The host's was woken by the level's script (SetActive); so is ours, its AI off again.
static bool Asleep(APawn* pawn) { return (Field<uint32_t>(pawn, Actor_Flags280) & Actor_bNoTick) != 0; }
static bool WakeSleeper(APawn* pawn, const char* why) {
    EngineBridge& eb = EngineBridge::Get();
    Parms::BoolParm on{ 1u };
    const bool called = eb.Call(pawn, "SetActive", "Actor", &on);
    const bool byCall = !Asleep(pawn);
    if (!byCall) Field<uint32_t>(pawn, Actor_Flags280) &= ~Actor_bNoTick;
    eb.SetAIEnabled(pawn, false);
    static int s_logs = 0;
    if (s_logs++ < 80)
        Log("PortCombat: " + eb.NameWithNumber(pawn) + " had no tick here (" + why + "): SetActive " +
            (!called ? "FAILED, tick set by us" : byCall ? "took" : "ran, tick set by us") + "; physics " +
            std::to_string(static_cast<int>(Field<uint8_t>(pawn, Actor_Physics))) + ", AI off again");
    return called;
}
// v0.21.328 (E305-1, RUNT2 000307: Hock's gunship swung up to 126 degrees on the client and was found at 244118 u/s, about 6000 units a tick): the level
// flies it by matinees (Gunship_Movement: Hovers, Move_Left...), which run in the client's own chain too, late or as another one than the host's; physics
// Interpolating puts it on that track every tick and our apply back at the host's place. In normal play the host's place counts: where the two disagree
// (over 150 units or 10 degrees) the copy leaves Interpolating, so the matinee no longer moves it. Its other tracks go on
// v0.21.329 (000309: 53 times in 77 s, each new scene of the level's and each one PortScenes starts for the host pulled it for 3 ticks): at the first
// apply, and once more after Camera.UpdateCamera, when the world's ticks are done: back to the place of our last apply before the frame is drawn
static bool s_flyHost = true;   // probe `flyhost on|off`
std::atomic<bool> g_gunshipFlies{ false };
// v0.21.331 (RUNT2 000311: 59 of 60 found only by the next apply): as soon as our copy's physics says Interpolating, at whatever event of the game comes
// first, it leaves the scene again, so before the scene has moved it. Where it is found away all the same, the log says at which event and whether in the
// world tick of our apply (that frame shows it) or in the next one, before our next apply (no frame shows it)
enum class FlyAt { Apply, Camera, Event };
static struct { APawn* pawn; int32_t slot; FVector at; int32_t yaw; double ms; float world; bool armed, camera, away, looked; } s_flown{};
static struct { double sinceMs; uint32_t applies, early, sameTick, afterCamera, nextTick; } s_flySum{};
static float WorldTime() { UObject* wi = EngineBridge::Get().WorldInfo(); return wi ? Field<float>(wi, WorldInfo_TimeSeconds) : 0.0f; }
static bool KeepOnHostsFlight(APawn* pawn, const FVector& at, int32_t yaw, FlyAt when) {   // true: it was in a flight scene of ours and is out
    EngineBridge& eb = EngineBridge::Get();
    if (!s_flyHost || !eb.IsA(pawn, "SFXPawn_Gunship")) return false;
    if (when == FlyAt::Apply) {
        s_flown = { pawn, Field<int32_t>(pawn, Object_Index), at, yaw, EngineBridge::NowMs(), WorldTime(), false, false, false, false };
        g_gunshipFlies.store(true, std::memory_order_relaxed);
        ++s_flySum.applies;
        if (s_flySum.sinceMs <= 0) s_flySum.sinceMs = s_flown.ms;
        if (s_flown.ms - s_flySum.sinceMs >= 5000.0) {
            if (s_flySum.early + s_flySum.sameTick + s_flySum.afterCamera + s_flySum.nextTick)
                Log("PortCombat: " + eb.NameWithNumber(pawn) + " in " + std::to_string(s_flySum.applies) + " applies: out of our own flight scene " + std::to_string(s_flySum.early) +
                    " times before it had moved; found away " + std::to_string(s_flySum.sameTick) + " times in our apply's tick before the camera, " + std::to_string(s_flySum.afterCamera) +
                    " after the camera, " + std::to_string(s_flySum.nextTick) + " in the next tick before our apply");
            s_flySum = {};
            s_flySum.sinceMs = s_flown.ms;
        }
    }
    if (Field<uint8_t>(pawn, Actor_Physics) != Physics_Interpolating) return false;
    const auto mode = eb.CurrentGameMode();
    if (PortGame::IsConversationMode(mode) || PortGame::IsCinematicMode(mode) || eb.IsDownOrDead(pawn)) return false;
    const float off = (eb.Location(pawn) - at).Size();
    const int turn = static_cast<int16_t>(static_cast<uint16_t>(eb.Rotation(pawn).Yaw - yaw));
    const bool away = off >= 150.0f || turn <= -1820 || turn >= 1820;
    const bool armed = s_flown.armed;
    s_flown.armed = false;   // our own calls below aren't looked at
    Parms::SetPhysics ph{ Parms::PHYS_Flying, {} };
    const bool ok = eb.Call(pawn, "SetPhysics", "Actor", &ph);
    if (away && when != FlyAt::Apply) {   // the apply does it otherwise
        Parms::SetLocation l{ { at.X, at.Y, at.Z }, 0 };
        eb.Call(pawn, "SetLocation", "Actor", &l);
        Parms::SetRotation r{ { 0, yaw, 0 }, 0 };
        eb.Call(pawn, "SetRotation", "Actor", &r);
    }
    s_flown.armed = armed;
    if (!away) ++s_flySum.early;
    static int s_lines = 0;
    if (s_lines < 60 && (away || !ok)) {
        ++s_lines;
        char line[220];
        snprintf(line, sizeof line, " taken off our own flight scene (%s): %.0f units and %.1f degrees from the host's; %s, now %.0f units; physics now %u", ok ? "SetPhysics" : "FAILED", off,
                 turn * 360.0 / 65536.0, when == FlyAt::Apply ? "our apply follows" : when == FlyAt::Camera ? "put back after the camera" : "put back at once",
                 (eb.Location(pawn) - at).Size(), static_cast<unsigned>(Field<uint8_t>(pawn, Actor_Physics)));
        Log("PortCombat: " + eb.NameWithNumber(pawn) + line);
    }
    return true;
}
static void GunshipPlaced(APawn* pawn) {   // after our apply: from here on every event looks
    if (s_flown.pawn != pawn) return;
    s_flown.at = EngineBridge::Get().Location(pawn);   // where it could be put
    s_flown.armed = true;
}
namespace PortGame {
void GunshipAtEvent(UObject* object, const FNameRaw& event) {   // LE2's detour, before every event, only while g_gunshipFlies
    if (!s_flown.armed || (s_flown.away && s_flown.looked)) return;
    EngineBridge& eb = EngineBridge::Get();
    if (!eb.IsOnGameThread() || !eb.IsLiveAt(s_flown.pawn, s_flown.slot)) return;
    if (!s_flown.away && (eb.Location(s_flown.pawn) - s_flown.at).Size() >= 150.0f) {
        const auto mode = eb.CurrentGameMode();
        if (PortGame::IsConversationMode(mode) || PortGame::IsCinematicMode(mode)) { s_flown.armed = false; return; }   // a scene moves it: until the next apply
        s_flown.away = true;
        const float world = WorldTime();
        const bool same = world == s_flown.world;
        ++(!same ? s_flySum.nextTick : s_flown.camera ? s_flySum.afterCamera : s_flySum.sameTick);
        static int s_lines = 0;
        if (s_lines < 40) {
            ++s_lines;
            s_flown.armed = false;
            Log("PortCombat: " + eb.NameWithNumber(s_flown.pawn) + " is " + std::to_string(static_cast<int>((eb.Location(s_flown.pawn) - s_flown.at).Size())) + " units from our apply, first seen at " +
                eb.NameWithNumber(object) + "." + eb.FNameToString(event) + ", " + (same ? (s_flown.camera ? "same tick, after the camera" : "same tick, before the camera") : "the next tick") +
                "; physics " + std::to_string(static_cast<int>(Field<uint8_t>(s_flown.pawn, Actor_Physics))));
            s_flown.armed = true;
        }
    }
    if (!s_flown.looked && Field<uint8_t>(s_flown.pawn, Actor_Physics) == Physics_Interpolating) {
        s_flown.looked = true;   // once between two applies: in a scene it stays Interpolating
        KeepOnHostsFlight(s_flown.pawn, s_flown.at, s_flown.yaw, FlyAt::Event);
    }
}
void GunshipAfterCamera() {   // LE2's detour, after Camera.UpdateCamera, only while g_gunshipFlies
    EngineBridge& eb = EngineBridge::Get();
    if (!eb.IsOnGameThread()) return;
    if (!NetManager::Get().IsClient() || !s_flown.pawn || EngineBridge::NowMs() - s_flown.ms > 200.0 || !eb.IsLiveAt(s_flown.pawn, s_flown.slot)) {
        s_flown = {};
        g_gunshipFlies.store(false, std::memory_order_relaxed);
        return;
    }
    KeepOnHostsFlight(s_flown.pawn, s_flown.at, s_flown.yaw, FlyAt::Camera);
    s_flown.camera = true;
}
void FlyHostProbe(const std::string& arg) {
    if (arg.rfind("on", 0) == 0) s_flyHost = true; else if (arg.rfind("off", 0) == 0) s_flyHost = false;
    Log(std::string("Probe: flyhost ") + (s_flyHost ? "on: a gunship's copy follows the host's flight" : "off: our own flight scene pulls at it, as before v0.21.328"));
}
} // namespace PortGame
static void LetGoOfMover(APawn* pawn, const TransformSample* host, bool slept) {
    EngineBridge& eb = EngineBridge::Get();
    const uint8_t phys = Field<uint8_t>(pawn, Actor_Physics);
    UObject* base = Field<UObject*>(pawn, Actor_Base);   // a floor is left alone unless it is carried
    if (base && (!eb.IsLiveObject(base) || !(phys == Physics_Interpolating || eb.IsA(base, "SkeletalMeshActor") || eb.IsA(base, "InterpActor") || eb.IsA(base, "Vehicle")))) base = nullptr;
    if (!base && phys != Physics_Interpolating && !slept) return;
    static int s_traced = 0;
    const FVector hostAt = host ? FVector(host->pos[0], host->pos[1], host->pos[2]) : eb.Location(pawn);
    const std::string before = CorpseState(pawn, hostAt);
    const FVector at = eb.Location(pawn);
    float off = -1.0f;
    if (base) {
        Parms::SetBase b{};
        eb.Call(pawn, "SetBase", "Actor", &b);
    }
    if (phys == Physics_Interpolating) {
        Parms::SetPhysics ph{ Parms::PHYS_Falling, {} };
        eb.Call(pawn, "SetPhysics", "Actor", &ph);
    }
    if (host) {
        const FVector to(host->pos[0], host->pos[1], host->pos[2]);
        off = (to - at).Size();
        if (off > 200.0f) eb.ApplyPuppetTransform(pawn, to, eb.Rotation(pawn), FVector(0, 0, 0));
    }
    if (UObject* m = Field<UObject*>(pawn, Pawn_Mesh); m && eb.IsLiveObject(m)) {   // v0.21.227
        const float* o = &Field<float>(m, PrimComp_Bounds);
        if ((FVector(o[0], o[1], o[2]) - eb.Location(pawn)).Size() > 200.0f) {
            Field<uint32_t>(m, SkelMeshComp_Flags440) |= 0x4u;   // bUpdateSkelWhenNotRendered
            Parms::ForceUpdate u{ 0 };
            eb.Call(m, "ForceUpdate", "ActorComponent", &u);
        }
    }
    if (s_traced++ < 40 && s_corpses.size() < 16) {
        s_corpses.push_back({ pawn, eb.NameWithNumber(pawn), hostAt, EngineBridge::NowMs(), 0 });
        Log("PortCombat: " + eb.NameWithNumber(pawn) + " about to die here: " + before);
        Log("PortCombat: " + eb.NameWithNumber(pawn) + " let go: " + CorpseState(pawn, hostAt));
    }
    static int s_logs = 0;
    if (s_logs++ < 60) {
        char line[120];
        snprintf(line, sizeof(line), ", physics %u, %.0f units from the host's", static_cast<unsigned>(phys), off);
        Log("PortCombat: " + eb.NameWithNumber(pawn) + " dies here: let go of " + (base ? eb.NameWithNumber(base) : std::string("no base")) + line);
    }
}
#endif

#if ME_GAME == 2
// v0.21.237 (me2-qa 004023: the host's heavy mech exploded and was hidden, our copy 'dead by BioPawn.Died' beside it, not hidden): KillCopy's
// Died ends state Downed at once, before the death power (see InDeathPower). So our copy goes into Downed when the host's does (its health at
// 0 or less, not dead yet) and plays the power itself, with the no-damage flag and its impacts swallowed: the host's blast is the real one
// (the mech's deals 10000 in 750 units, and a copy it hurt here would be reported). The drone's OnImpact is only its look: let through.
static bool StartDeathPower(APawn* pawn, float amount) {
    EngineBridge& eb = EngineBridge::Get();
    if (!eb.IsA(pawn, "BioPawn") || PortSquad::Get().Identify(pawn) != 0) return false;
    if (Asleep(pawn)) return false;   // no tick, so its state code wouldn't run: the old way wakes it first
    UObject* beh = Field<UObject*>(pawn, BioPawn_Behavior);
    if (!beh || !eb.IsA(beh, "BioPawnBehavior") || !(Field<uint32_t>(beh, PawnBehavior_Flags33C) & PawnBehavior_bCanUseDeathCapabilities)) return false;
    UObject* pm = Field<UObject*>(pawn, BioPawn_PowerManager);
    if (!pm || !eb.IsLiveObject(pm)) return false;
    struct Death { UObject* script; UObject* old; std::string name; bool look; };
    std::vector<Death> powers;
    auto& all = Field<TArray<UObject*>>(pm, PowerManager_Powers);
    for (int i = 0; all.Data && i < all.Count && i < 32; ++i) {
        UObject* pw = all.Data[i];
        if (!pw || !eb.IsLiveObject(pw) || !eb.IsA(pw, "SFXPower") || Field<uint8_t>(pw, Power_CapabilityType) != BioCaps_Death) continue;
        UObject* old = Field<UObject*>(pw, Power_OldPower);
        UObject* script = old && eb.IsLiveObject(old) && eb.IsA(old, "BioPower") ? Field<UObject*>(old, BioPower_Script) : nullptr;
        if (!script || !eb.IsLiveObject(script)) return false;   // its impacts couldn't be swallowed: the old way
        powers.push_back({ script, old, eb.FNameToString(Field<FNameRaw>(pw, Power_PowerName)), strcmp(eb.Name(eb.ClassOf(pw)), "SFXPower_CombatDroneDeath") == 0 });
    }
    if (powers.empty()) return false;
    std::string names;
    for (const Death& d : powers) {
        if (!d.look) Field<uint32_t>(d.old, BioPower_Flags) |= BioPower_bDisableDamageAndEffects;
        PortCastFx::Get().TrackDeathPower(pawn, d.script, d.old, d.name, !d.look);
        names += (names.empty() ? "" : ", ") + d.name;
    }
    eb.ApplyDamage(pawn, amount, nullptr);
    const bool dying = InDeathPower(pawn);
    if (dying) s_dying.push_back({ pawn, Field<int32_t>(pawn, Object_Index), Field<FNameRaw>(pawn, Object_Name), eb.WorldEpoch(), EngineBridge::NowMs(), nullptr });
    static int s_logs = 0;
    if (s_logs++ < 40)
        Log("PortCombat: " + eb.NameWithNumber(pawn) + " is dying on the host: " + (dying ? "ours plays its death power without damage (" + names + ")"
            : eb.IsDownOrDead(pawn) ? "ours is dead at once" : "ours isn't in state Downed after the hit: killed as others are once the host's is dead"));
    return dying;
}
static bool PlaysDeathPower(APawn* pawn) {
    for (const DyingPawn& d : s_dying) if (d.pawn == pawn) return InDeathPower(pawn);
    return false;
}
#endif

static bool KillCopy(APawn* pawn, float amount, std::string& how) {
    EngineBridge& eb = EngineBridge::Get();
#if ME_GAME == 1
    // v0.21.389 (E4483-1): the host's krogan has used its death power, our copy only played a fake of it: the hit set it off here and Died left the body
    // standing. The host says it is dead, so ours has none any more
    const bool deathPower = HasDeathPower(pawn);
    if (deathPower) Field<uint32_t>(DeathPowerBehavior(pawn), PawnBehavior_Flags578) &= ~PawnBehavior_bCanUseDeathCapabilities;
#endif
    eb.ApplyDamage(pawn, amount, nullptr);
    if (eb.IsDownOrDead(pawn)) { how = "dead now"; return true; }
    std::string gate;
#if ME_GAME == 2
    // v0.21.154 (me2-qa 003325, N7Spdr3: 8 copies the host's squad killed took the lethal hit here with 'health 30.3 -> 30.3', each
    // after the host's hit reaction played on it (Knockback, OnFire); the host ended with 0 fighters, the client with 4 alive for
    // 400+ s): a copy whose damage gate is shut (AActor.bCanBeDamaged off: BioCustomAction.bIgnoreDamage, SFXGameEffect_DamageImmunity,
    // SFXSeqAct_PreventDamage, SFXGame.txt) gets the hit again with it open, then BioPawn.Died as ME1's (v0.21.244)
    uint32_t& af = Field<uint32_t>(pawn, Actor_Flags27C);
    if (!(af & Actor_bCanBeDamaged)) {
        af |= Actor_bCanBeDamaged;
        eb.ApplyDamage(pawn, amount, nullptr);
        if (eb.IsDownOrDead(pawn)) { how = "its damage gate was shut (bCanBeDamaged off): opened, dead now"; return true; }
        af &= ~Actor_bCanBeDamaged;
        gate = "its damage gate was shut and the hit did nothing with it open; ";
    } else gate = "the hit did nothing with its damage gate open; ";
#endif
    if (GameInfo::kGameId != 1 && GameInfo::kGameId != 2) { how = "still alive after the damage"; return false; }
    Parms::Died d{};
    d.DamageType = eb.FindClass("BioDamageType");
    const FVector l = eb.Location(pawn);
    d.HitLocation = { l.X, l.Y, l.Z };
    bool called = eb.Call(pawn, "Died", "BioPawn", &d);
    if (eb.IsDownOrDead(pawn)) { how = gate + "the hit did nothing; dead by BioPawn.Died"; return true; }
    const float h0 = eb.GetHealth(pawn), s0 = eb.GetShields(pawn);
    eb.SetShields(pawn, 0.0f);
    eb.SetHealth(pawn, 0.0f);
    called = eb.Call(pawn, "Died", "BioPawn", &d) || called;
    if (eb.IsDownOrDead(pawn)) { how = gate + "the hit did nothing; dead by BioPawn.Died at health 0"; return true; }
    if (h0 >= 0) eb.SetHealth(pawn, h0);
    if (s0 >= 0) eb.SetShields(pawn, s0);
#if ME_GAME == 1
    if (deathPower && HasDeathPower(pawn) == false && DeathPowerBehavior(pawn))
        Field<uint32_t>(DeathPowerBehavior(pawn), PawnBehavior_Flags578) |= PawnBehavior_bCanUseDeathCapabilities;
#endif
    how = gate + std::string("still alive after the damage and BioPawn.Died (") + (called ? "called" : "NOT found") + "; health and shields put back)";
    return false;
}

#if ME_GAME == 2
// v0.21.210 (me2-qa 003870 and 003875, Liara; Kasumi on 21 Dec: a squadmate nobody plays who died on the host stood on the client, and at
// the host's First Aid 'Resurrect refused here'): the lethal hit only took its shields, and BioPawn.Died sends a member of the player's
// squad to state Downed, whose code lays it down and sets bIsDead over the next frames (SFXGame.txt #8614): KillCopy saw nobody dead at
// once and put the health back. So as SFXModule_Damage.ProcessHit does it (#7302): health 0, the module's bIsDead, then Died.
static bool DownSquadCopy(APawn* pawn, std::string& how) {
    EngineBridge& eb = EngineBridge::Get();
    GiveAIBack(pawn, true);
    eb.SetAIEnabled(pawn, false);   // the puppet's moves may have it on
    eb.SetShields(pawn, 0.0f);
    eb.SetHealth(pawn, 0.0f);
    bool marked = false;
    auto& modules = Field<TArray<UObject*>>(pawn, Actor_Modules);
    for (int i = 0; modules.Data && i < modules.Count && i < 32 && !marked; ++i)
        if (modules.Data[i] && eb.IsLiveObject(modules.Data[i]) && eb.IsA(modules.Data[i], "SFXModule_Damage")) {
            Field<uint32_t>(modules.Data[i], ModuleDamage_Flags128) |= ModuleDamage_bIsDead;
            marked = true;
        }
    Parms::Died d{};
    d.DamageType = eb.FindClass("SFXDamageType_Default");
    const FVector l = eb.Location(pawn);
    d.HitLocation = { l.X, l.Y, l.Z };
    const bool called = eb.Call(pawn, "Died", "BioPawn", &d);
    AController* ai = eb.ControllerOf(pawn);
    const bool held = called && ai && eb.IsA(ai, "SFXAI_NativeBase");
    if (held) {   // v0.21.212: see HeldAI
        s_heldAI.push_back({ pawn, ai, EngineBridge::NowMs(), eb.WorldEpoch() });
        Field<AController*>(pawn, Pawn_Controller) = nullptr;
    }
    how = std::string("squadmate laid down (Died ") + (called ? "called" : "NOT found") + (marked ? "" : ", no damage module") + (held ? ", its AI kept out of it" : ", no AI on it") + ")";
    return called && marked;
}
#endif

bool PortCombat::HostSaysDead(APawn* pawn) {
    if (!pawn || !NetManager::Get().IsClient()) return false;
    auto it = m_remote.find(NetIdOf(pawn));
    return it != m_remote.end() && it->second.dead;
}

std::string PortCombat::CopyState(APawn* pawn) {
    if (!pawn) return "no pawn";
    if (!NetManager::Get().IsClient()) return "not a client";
    std::string s = m_hidden.count(pawn) ? "hidden by us" : "not hidden by us";
    if (m_preHidden.count(pawn)) s += " (hidden by the game before)";
    s += m_puppets.count(pawn) ? ", puppet" : ", no puppet";
#if ME_GAME == 1
    if (auto w = m_wakeTries.find(pawn); w != m_wakeTries.end()) s += ", woken " + std::to_string(w->second) + "x";
#endif
    const uint32_t id = NetIdOf(pawn);
    auto it = m_remote.find(id);
    if (it == m_remote.end()) return s + ", host id " + std::to_string(id) + " not in its snapshots";
    return s + ", host id " + std::to_string(id) + ": " + (it->second.hidden ? "hidden" : "shown") + (it->second.dead ? ", dead" : ", alive") + ", " +
           std::to_string(static_cast<int>(EngineBridge::NowMs() - it->second.lastSeenMs)) + " ms ago";
}

bool PortCombat::KillOrphan(uint32_t id) {
    EngineBridge& eb = EngineBridge::Get();
    // v0.21.132 (me1-qa 001802: two drones the host killed during our load were never sent in this world, so the 'once matched'
    // test refused them): the host's answer itself says dead or gone (it isn't given for a pawn alive in a room it hasn't loaded);
    // a copy the host never had is ours alone, not the host's
    if (!NetManager::Get().IsClient()) return false;
    APawn* pawn = PawnByNetId(id);
    if (!pawn || !eb.IsLiveObject(pawn) || eb.IsPendingKill(pawn) || eb.IsDownOrDead(pawn)) return false;
    // never a squad pawn (001802: the client asked about its own Kaidan too; a downed squadmate reads dead on the host)
    if (PortGame::IsPartyPawn(pawn) || pawn == eb.PlayerPawn() || PortSquad::Get().Identify(pawn) != 0) return false;
    // v0.21.284 (me1-qa 003425, 003437: Ilos landing geth, inactive at full health, were killed here after the host's streaming took their
    // room out, which destroys the host's copies with no death): a copy whose host entry was last seen alive went with its room on the
    // host, not by a death, so it stays hidden; the 001802 case (killed during our load, never sent alive in this world) still dies here
    if (auto la = m_lastWordAlive.find(id); la != m_lastWordAlive.end() && la->second) {
        if (m_aliveOrphanLogged.insert(id).second && m_aliveOrphanLogged.size() <= 20)
            Log("PortCombat: " + eb.NameWithNumber(pawn) + " (host " + std::to_string(id) + ") is gone on the host, but the host's last word on it "
                "was alive (its room went out there, no death): ours stays hidden, not killed");
        return false;
    }
    if (m_hidden.erase(pawn)) Hide(pawn, false);
    m_preHidden.erase(pawn);
    eb.SetMin1Health(pawn, false);
    const float hm = std::max(eb.GetMaxHealth(pawn), 100.0f);
    std::string how;
    KillCopy(pawn, hm * 10.0f + 10000.0f, how);
    RemoteEnemy& r = m_remote[id];
    r.dead = true;
    r.killedLocally = true;
    Log("PortCombat: " + eb.NameWithNumber(pawn) + " (host " + std::to_string(id) + ") is dead on the host but missed its death here: shown and killed (" + how + ")");
    return true;
}

std::vector<uint32_t> PortCombat::HiddenOrphanIds() const {
    std::vector<uint32_t> out;
    EngineBridge& eb = EngineBridge::Get();
    const double now = EngineBridge::NowMs();
    for (APawn* p : m_hidden) {
        if (!eb.IsLiveObject(p) || eb.IsPendingKill(p) || eb.IsDead(p)) continue;
        // v0.21.156 (me1-qa 001968): a copy the game had hidden already isn't in play here, so its room isn't asked for; nor one the
        // host sends (kept hidden only because the host's is)
        if (m_preHidden.count(p)) continue;
        auto it = m_idCache.find(p);
        if (it == m_idCache.end()) continue;
        auto rit = m_remote.find(it->second);
        if (rit != m_remote.end() && now - rit->second.lastSeenMs < 1500.0) continue;
        out.push_back(it->second);
    }
    return out;
}

// v0.19.24: every tick, a remembered fight room the host's streaming let go is asked back loaded and shown (see above).
#if ME_GAME == 1
void PortCombat::HoldRoom(const std::string& pkg, const std::string& why, double now) {
    EngineBridge& eb = EngineBridge::Get();
    auto it = m_fightRooms.find(pkg);
    if (it == m_fightRooms.end() || !it->second.level) {
        UObject* wi = eb.WorldInfo();
        if (!wi) return;
        auto& levels = Field<TArray<UObject*>>(wi, WorldInfo_StreamingLevels);
        UObject* ls = nullptr;
        for (int i = 0; levels.Data && i < levels.Count && i < 1024 && !ls; ++i)
            if (levels.Data[i] && _stricmp(eb.FNameToString(Field<FNameRaw>(levels.Data[i], LevelStreaming_PackageName)).c_str(), pkg.c_str()) == 0)
                ls = levels.Data[i];
        if (!ls) return;
        FightRoom& room = m_fightRooms[pkg];
        room.level = ls;
        room.why = why;
        Log("PortCombat: holding " + pkg + " (" + LevelState(eb.StreamingLevelState(pkg)) + " here) shown: " + why);
        it = m_fightRooms.find(pkg);
    }
    it->second.neededMs = now;
    it->second.floor = true;   // asked for by a player's use: loaded again too
    it->second.held = true;    // v0.21.384 (004439): the talk can have moved the host into it, so the game's wish from before is out of date
}
#endif

void PortCombat::KeepFightRooms(double now) {
    if (m_fightRooms.empty()) return;
    EngineBridge& eb = EngineBridge::Get();
    if (!eb.PC() || !eb.WorldInfo()) return;
    for (auto it = m_fightRooms.begin(); it != m_fightRooms.end();) {
        FightRoom& room = it->second;
        const std::string& pkg = it->first;
        if (now - room.neededMs > kFightRoomKeepMs || !room.level || !eb.IsLiveObject(room.level)) {
            // v0.21.59 (me2-qa 002112: the host kept BioA_Nor_100SndStageCIC, the squad screen's stage, for a client's Garrus that stood
            // on it at the launch; 20 s later the keep ended but the level stayed loaded and shown for the rest of the mission, 'DIVERGE
            // stream.bioa_nor_100sndstagecic host=3,1 client=0'): a room we kept against the game's streaming gets the game's own
            // wish back (as it was when we first overrode it), unless something has changed its state since
            std::string back;
            if (room.held) back = "; left as it is for the game's own streaming";
            if (!room.held && room.overrode && room.level && eb.IsLiveObject(room.level) && eb.PC()) {
                const uint32_t f = Field<uint32_t>(room.level, LevelStreaming_Flags);
                if ((f & LevelStreaming_bShouldBeLoaded) && (f & LevelStreaming_bShouldBeVisible) && (!room.wantLoad || !room.wantShow)) {
                    Parms::UpdateLevelStreaming u{ Field<FNameRaw>(room.level, LevelStreaming_PackageName), room.wantLoad ? 1u : 0u,
                                                   (room.wantLoad && room.wantShow) ? 1u : 0u, 0u };
                    const bool called = eb.Call(eb.PC(), "ClientUpdateLevelStreamingStatus", "PlayerController", &u);
                    back = std::string("; the game's own ") + (room.wantLoad ? "hide" : "unload") + " put back" + (called ? "" : " FAILED");
                }
            }
            Log("PortCombat: no longer keeping " + pkg + " (no player has fought in it for " +
                std::to_string(static_cast<int>((now - room.neededMs) / 1000.0)) + " s)" + back);
            m_clientRooms.erase(pkg);
            it = m_fightRooms.erase(it);
            continue;
        }
        ++it;
        const uint32_t f = Field<uint32_t>(room.level, LevelStreaming_Flags);
        if ((f & LevelStreaming_bShouldBeVisible) && (f & LevelStreaming_bShouldBeLoaded)) continue;   // kept, or on its way in
        const bool loaded = Field<UObject*>(room.level, LevelStreaming_LoadedLevel) != nullptr;
        if (!loaded && !room.floor) {   // already gone: a reload would bring its placed enemies back alive
            if (!room.goneLogged) {
                room.goneLogged = true;
                Log("PortCombat: " + pkg + " was unloaded before we could keep it (" + room.why + "); not loaded again");
            }
            continue;
        }
        LevelShows& b = m_fightLevelShows[pkg];
        if (b.gaveUp) continue;
        if (now - b.windowMs > 30000.0) { b.windowMs = now; b.inWindow = 0; }
        if (++b.inWindow > 6) {
            b.gaveUp = true;
            Log("PortCombat: our game let " + pkg + " go again 6 times in 30 s; it is left to the game in this world");
            continue;
        }
        if (!room.overrode) {   // v0.21.59: the game's wish, put back at the release
            room.overrode = true;
            room.wantLoad = (f & LevelStreaming_bShouldBeLoaded) != 0;
            room.wantShow = (f & LevelStreaming_bShouldBeVisible) != 0;
        }
        Parms::UpdateLevelStreaming u{ Field<FNameRaw>(room.level, LevelStreaming_PackageName), 1u, 1u, 0u };
        const bool called = eb.Call(eb.PC(), "ClientUpdateLevelStreamingStatus", "PlayerController", &u);
        if (++b.total <= 20) {
            const char* was = !loaded ? "unloaded" : !(f & LevelStreaming_bShouldBeLoaded) ? "to be unloaded" : "to be hidden";
            Log("PortCombat: keeping " + pkg + " loaded and shown (the host's streaming had it " + was + "): " + room.why + ": " +
                (called ? "OK" : "FAILED") + (b.total > 1 ? " (" + std::to_string(b.total) + " times in this world)" : ""));
        }
    }
}

// v0.19.22: why a pawn of our last snapshot isn't in this one (once per pawn, the first 60 in a world): its level and the
// level's state, whether it is still a live object with our WorldInfo, hidden, with a controller.
void PortCombat::LogLeftSnapshot(const std::unordered_map<uint32_t, APawn*>& index) {
    EngineBridge& eb = EngineBridge::Get();
    std::unordered_map<APawn*, uint32_t> now;
    for (const auto& [id, p] : index) now.emplace(p, id);
    for (const auto& [p, id] : m_lastSent) {
        if (now.count(p) || m_leftLogged.size() >= static_cast<size_t>(kMaxLeftLogs)) continue;
        if (eb.IsLiveObject(p) && PortSquad::Get().IsPlayerPawn(p)) continue;   // claimed by a player: not ours to send
        if (!m_leftLogged.insert(p).second) continue;
        if (!eb.IsLiveObject(p)) { Log("PortCombat: our pawn " + std::to_string(id) + " left the snapshot: destroyed"); continue; }
        const std::string pkg = PackageOf(p);
        // v0.19.24 (000475): an unloaded room's actors keep their WorldInfo until garbage collection, so that alone says
        // nothing; a room that isn't loaded has taken them out of the world
        const int st = eb.StreamingLevelState(pkg);
        const bool inWorld = Field<UObject*>(p, Actor_WorldInfo) == eb.WorldInfo() && st != 0;
        Log("PortCombat: " + eb.NameWithNumber(p) + " (" + eb.Name(eb.ClassOf(p)) + ") left the snapshot: in " + pkg + " (" +
            LevelState(st) + "), " + (eb.IsPendingKill(p) ? "being destroyed" : inWorld ? "still in the world" :
                                      st == 0 ? "out of the world (its room was unloaded; the object waits for garbage collection)" : "out of the world") +
            ((Field<uint32_t>(p, Actor_HiddenFlags) & Actor_bHidden) ? ", hidden" : "") +
            (inWorld && eb.ControllerOf(p) ? "" : ", no controller") +
            (m_recentDeaths.count(id) ? ", dead: sent as dead for 1.5 s more" : ""));
    }
    m_lastSent.swap(now);
}

void PortCombat::Hide(APawn* pawn, bool hide) {
    EngineBridge& eb = EngineBridge::Get();
    Parms::SetHidden sh{ hide ? 1u : 0u };
    eb.Call(pawn, "SetHidden", "Actor", &sh);
    Parms::SetCollision sc{ hide ? 0u : 1u, hide ? 0u : 1u, 0u };
    eb.Call(pawn, "SetCollision", "Actor", &sc);
}

void PortCombat::Unpuppet(const std::unordered_map<uint32_t, APawn*>& local) {
    EngineBridge& eb = EngineBridge::Get();
    auto live = [&](APawn* p) { for (auto& kv : local) if (kv.second == p) return true; return false; };
    for (APawn* p : m_puppets) {
        if (!live(p)) continue;
        eb.SetMin1Health(p, false);
        if (!StaysStill(p)) eb.SetAIEnabled(p, true);
    }
    for (APawn* p : m_hidden) if (live(p) && !m_preHidden.count(p)) Hide(p, false);   // v0.21.156: the game's own hidden ones stay so
    m_puppets.clear();
    m_hostMin1.clear();
    m_hidden.clear();
    m_preHidden.clear();
}

// A host pawn with no local match and a local pawn the host doesn't have, both for 2 s and within 500 units: the same
// pawn under two ids (spawn order differed). Ours takes the host's id.
void PortCombat::RebindOrphans(std::unordered_map<uint32_t, APawn*>& local, double now) {
    EngineBridge& eb = EngineBridge::Get();
    std::vector<uint32_t> hostOnly;
    for (auto& [hid, r] : m_remote) {
        if (local.count(hid) || r.dead || now - r.lastSeenMs > 1500.0) { r.unmatchedSince = 0; continue; }
        if (r.unmatchedSince == 0) r.unmatchedSince = now;
        if (now - r.unmatchedSince >= kRebindAfterMs) hostOnly.push_back(hid);
    }
    if (hostOnly.empty()) return;
    std::vector<std::pair<uint32_t, APawn*>> rebound;
    for (auto lit = local.begin(); lit != local.end() && !hostOnly.empty();) {
        const uint32_t lid = lit->first;
        APawn* pawn = lit->second;
        auto rit = m_remote.find(lid);
        const bool hostHasIt = rit != m_remote.end() && now - rit->second.lastSeenMs < 1500.0;
        auto oit = m_orphanSince.find(lid);
        if (hostHasIt || eb.IsDead(pawn) || oit == m_orphanSince.end() || now - oit->second < kRebindAfterMs) { ++lit; continue; }
#if ME_GAME == 2
        // v0.21.157 (me2-qa 003334, N7Spdr3: our BioPawn_5, Outdoor_Combat RespawnFactory_3|BioPawn#1, waited 2 s for the host's and was
        // matched by position (451 units) to the host's Cinematics.SeqAct_ActorFactory_0|BioPawn#0, whose own copy here (BioPawn_8) took
        // that id too; the host's death of #1 never reached ours: 'health host=0 client=101' for 440 s): a pawn keyed by its spawner's
        // run (the same key on both machines, v0.21.151) is never another pawn; it waits for the host's of that key
        if (m_factoryKey.count(pawn)) {
            if (m_rebindKeyLogged.insert(pawn).second)
                Log("PortCombat: not matching " + eb.NameWithNumber(pawn) + " by position: it is " + m_factoryKey[pawn] + ", the same key on the host's");
            ++lit;
            continue;
        }
#endif
        const FVector at = eb.Location(pawn);
        size_t pick = hostOnly.size();
        float best = kRebindDistance;
        for (size_t i = 0; i < hostOnly.size(); ++i) {
            const TransformSample* n = m_remote[hostOnly[i]].interp.Newest();
            if (!n) continue;
            const float d = (FVector(n->pos[0], n->pos[1], n->pos[2]) - at).Size();
            if (d < best) { best = d; pick = i; }
        }
        if (pick == hostOnly.size()) { ++lit; continue; }
        const uint32_t hid = hostOnly[pick];
        hostOnly.erase(hostOnly.begin() + static_cast<long>(pick));
        m_idCache[pawn] = hid;
        m_orphanSince.erase(lid);
        m_remote[hid].unmatchedSince = 0;
        ++m_rebinds;
        char line[200];
        snprintf(line, sizeof(line), "PortCombat: matched %s to host pawn %u by position (%.0f units)", eb.NameWithNumber(pawn).c_str(), hid, best);
        Log(line);
        rebound.emplace_back(hid, pawn);
        lit = local.erase(lit);
    }
    for (auto& [hid, pawn] : rebound) local[hid] = pawn;
}

#if ME_GAME == 1
// v0.21.341 (E3994-1, me1-qa 003994: a client that joined into Therum's last fight had its own game's enemies at work from 5.4 s after its
// load, 2.7 s before its world settled and the mirror took them; they killed its Ashley and most likely shut the fight's gates here). The
// host's snapshots come all the while: every pawn it has alive is kept still here (AI off, 1-HP floor) until then. The level's own chain
// may hand out an AI again: looked at every tick.
void PortCombat::HoldEarly(const std::unordered_map<uint32_t, APawn*>& local, double now) {
    EngineBridge& eb = EngineBridge::Get();
    if (!GameState::Get().Settings().enemyAuthority.load() || !(eb.InMission() || PortGame::SoloCombatMap()) || !PortWorld::Get().SameMapAsHost()) return;
    int fresh = 0;
    std::string names;
    for (auto& [id, pawn] : local) {
        auto r = m_remote.find(id);
        if (r == m_remote.end() || r->second.dead || now - r->second.lastSeenMs > 1500.0 || eb.IsDownOrDead(pawn)) continue;
        AController* ai = eb.ControllerOf(pawn);
        if (!ai || !eb.IsA(ai, "BioAiController") || eb.IsA(ai, "BioAI_Inactive")) continue;   // still already
        const std::string was = eb.Name(eb.ClassOf(ai));
        if (!eb.SetAIEnabled(pawn, false)) continue;
        if (!m_early.insert(pawn).second) continue;
        UObject* beh = Field<UObject*>(pawn, BioPawn_Behavior);
        if (beh && eb.IsA(beh, "BioActorBehavior") && !(Field<uint32_t>(beh, Behavior_Flags274) & Behavior_bMin1Health)) {
            m_earlyFloor.insert(pawn);
            eb.SetMin1Health(pawn, true);
        }
        if (++fresh <= 8) names += (names.empty() ? "" : ", ") + eb.NameWithNumber(pawn) + " (" + was + ")";
    }
    if (fresh) Log("PortCombat: our world hasn't settled yet: " + std::to_string(fresh) + " of the host's pawns kept still here: " + names + (fresh > 8 ? ", ..." : ""));
}

// Those the mirror took, or a player plays, are theirs now; the others get their AI back
void PortCombat::EndEarlyHold(const std::unordered_map<uint32_t, APawn*>& local, const char* why) {
    EngineBridge& eb = EngineBridge::Get();
    PortSquad& sq = PortSquad::Get();
    int back = 0;
    for (auto& [id, pawn] : local) {
        if (!m_early.count(pawn) || m_puppets.count(pawn) || m_hidden.count(pawn) || pawn == sq.PossessedPawn() || sq.IsPuppet(pawn)) continue;
        if (m_earlyFloor.count(pawn)) eb.SetMin1Health(pawn, false);
        eb.SetAIEnabled(pawn, true);
        ++back;
    }
    Log("PortCombat: the early hold of " + std::to_string(m_early.size()) + " pawns ends (" + why + "); " + std::to_string(back) + " got their AI back");
    m_early.clear();
    m_earlyFloor.clear();
}

// v0.21.341 (E3994-1: Ashley, dead only here, was claimed: a body on the ground that never fired)
bool PortCombat::ReviveIfDeadOnlyHere(APawn* pawn, const char* when, bool instant) {
    EngineBridge& eb = EngineBridge::Get();
    bool dead = true;
    if (!pawn || !NetManager::Get().IsClient() || !eb.IsDownOrDead(pawn) || !HostHas(NetIdOf(pawn), &dead) || dead) return false;
    Parms::Resurrect rr{ 1.0f, instant ? 1u : 0u, 0 };
    eb.Call(pawn, "Resurrect", "BioPawn", &rr);
    const bool up = !eb.IsDownOrDead(pawn);
    Log("PortCombat: " + eb.NameWithNumber(pawn) + " was dead here only (" + when + "): " + (rr.ReturnValue ? "revived here" : "Resurrect refused here") +
        ", now " + (up ? "up" : "still down"));
    return up;
}
#endif

void PortCombat::ClientTick(double now) {
    EngineBridge& eb = EngineBridge::Get();
    auto& settings = GameState::Get().Settings();
    // Our squadmate's powers for the overlay and Alt+1..4.
    if (now - m_lastPowerListMs > 1000.0) {
        m_lastPowerListMs = now;
        m_myPowers.clear();
        if (APawn* me = PortSquad::Get().PossessedPawn())
            for (const auto& pw : PortGame::PowersOf(me)) if (!pw.passive && pw.rank >= 1.0f) m_myPowers.push_back(pw.label);
    }
    const bool active = settings.enemyAuthority.load() && (eb.InMission() || PortGame::SoloCombatMap() || JokerFight()) && eb.WorldSettled() &&
                        PortWorld::Get().SameMapAsHost() && m_firstSnapshotMs > 0 && now - m_firstSnapshotMs > 500.0;
    auto local = BuildLocalIndex();
    m_clientActive = active;
#if ME_GAME == 1
    if (!eb.WorldSettled()) HoldEarly(local, now);
    else if (!active && !m_early.empty() && !PortWorld::Get().SameMapAsHost()) EndEarlyHold(local, "we aren't on the host's map");
#endif
    if (!active) { if (!m_puppets.empty() || !m_hidden.empty()) Unpuppet(local); return; }
    if (JokerFight()) for (auto it = local.begin(); it != local.end();) it = NotInJokerFight(it->second) ? local.erase(it) : std::next(it);   // v0.21.302

    for (auto it = m_remote.begin(); it != m_remote.end();) it = (now - it->second.lastSeenMs > 5000.0) ? m_remote.erase(it) : std::next(it);
    // ME1 v0.21.383 (G6), ME2 v0.21.282: at once (30 ms) after a hit here or a change of the host's numbers; the rest of its work keeps the old beat
    const bool reconcile = now - m_lastReconcileMs >= (m_reconcileSoon ? kSoonMs : kReconcileIntervalMs);
    if (reconcile) { m_lastReconcileMs = now; m_reconcileSoon = false; }
    if (now - m_lastRebindMs >= kReconcileIntervalMs) { m_lastRebindMs = now; RebindOrphans(local, now); }

    int matched = 0, orphaned = 0;
    std::unordered_set<APawn*> still;
#if ME_GAME == 1
    std::unordered_map<const void*, bool> min1;   // v0.21.330
#endif
#if ME_GAME == 2
    CorpseTrace(now);   // v0.21.227
#endif
#if ME_GAME == 2
    if (AnyDying()) DyingTick(now);   // v0.21.237
#endif
    for (auto& [id, pawn] : local) {
        auto rit = m_remote.find(id);
        const bool hostHasIt = rit != m_remote.end() && now - rit->second.lastSeenMs < 1500.0;
        if (!hostHasIt) {
#if ME_GAME == 2
            if (PlaysDeathPower(pawn)) { still.insert(pawn); continue; }   // v0.21.237: the host's is gone already; ours ends by itself
            if (!s_drones.empty() && !eb.IsDead(pawn) && EndDrone(pawn, now)) { still.insert(pawn); continue; }   // v0.21.245
#endif
            double& since = m_orphanSince[id];
            if (since == 0) since = now;
            const double missing = now - since;
            // v0.19.22: a pawn the host had (its room hidden on the host for a moment) stays a puppet where it is (AI off)
            // while it waits, instead of fighting on its own here.
            if (m_everMatched.count(id) && m_puppets.count(pawn) && missing < kMatchedGraceMs && !m_hidden.count(pawn)) still.insert(pawn);
            if (!m_hidden.count(pawn) && !eb.IsDead(pawn) && missing > kOrphanGraceMs) {
                std::string why;
                if (KeepVisible(pawn, id, missing, why)) {
                    if (m_keptLogged.insert(pawn).second)
                        Log("PortCombat: not hiding " + eb.NameWithNumber(pawn) + " (" + eb.Name(eb.ClassOf(pawn)) + " in " + PackageOf(pawn) +
                            "): " + why);
                } else if (settings.hideOrphanEnemies.load()) {
                    const bool already = (Field<uint32_t>(pawn, Actor_HiddenFlags) & Actor_bHidden) != 0;
                    eb.SetAIEnabled(pawn, false);
                    Hide(pawn, true);
                    m_hidden.insert(pawn);
                    if (already) m_preHidden.insert(pawn);
                    char secs[64];
                    snprintf(secs, sizeof(secs), "%.1f s", missing / 1000.0);
                    Log("PortCombat: hid " + eb.NameWithNumber(pawn) + " (" + eb.Name(eb.ClassOf(pawn)) + " in " + PackageOf(pawn) +
                        "; the host has no such pawn for " + secs + (m_everMatched.count(id) ? ", it had one before" : "") +
                        (already ? "; already hidden by the game)" : ")"));
                }
            }
            if (m_hidden.count(pawn)) ++orphaned;
            continue;
        }
        m_orphanSince.erase(id);
        m_everMatched.insert(id);
#if ME_GAME == 2
        if (!s_drones.empty()) DroneMatched(pawn);   // v0.21.245
#endif
        m_keptLogged.erase(pawn);
        // v0.21.156 (me1-qa 001968, n10: BIOA_PRO10_03_DSG's BioPawn_1-3, hidden on both screens, were shown here once the host sent them
        // after our room request, still hidden there): a copy we hid stays hidden while the host's is hidden
        if (m_hidden.count(pawn) && !rit->second.hidden) {
            m_hidden.erase(pawn);
            const bool pre = m_preHidden.erase(pawn) != 0;
            Hide(pawn, false);
            if (pre) Log("PortCombat: showed " + eb.NameWithNumber(pawn) + " (hidden by the game here, shown on the host)");
        }
        RemoteEnemy& r = rit->second;
#if ME_GAME == 2
        if (r.sleepPawn != pawn) { r.sleepPawn = pawn; r.sleepSinceMs = r.sleptDeadMs = 0; r.wakeTries = 0; }   // v0.21.228
        // v0.21.126 (the 15 Dec people session, ME2 #6: Purgatory's YMIR mech invisible on both clients to its death, 'DIVERGE pawn#531fbd51
        // hidden host=0 client=1'): the host's Arm_Falling_Event SeqAct_ToggleHidden_2 UnHide ran here 1.5 s before our SFXSeqAct_AIFactory_3
        // made the mech, so it showed nothing. A matched enemy the game keeps hidden here while the host's is shown is shown after 3 s.
        if (!m_hidden.count(pawn) && !r.hidden && !r.dead && (Field<uint32_t>(pawn, Actor_HiddenFlags) & Actor_bHidden) &&
            PortSquad::Get().Identify(pawn) == 0) {
            double& since = m_hiddenHereMs[pawn];
            if (since == 0) since = now;
            else if (now - since > 3000.0) {
                Hide(pawn, false);
                m_hiddenHereMs.erase(pawn);
                Log("PortCombat: showed " + eb.NameWithNumber(pawn) + " (" + eb.Name(eb.ClassOf(pawn)) + "): hidden here for 3 s, shown on the host");
            }
        } else m_hiddenHereMs.erase(pawn);
        // v0.21.225 (me2-qa 003962, BioD_Exp1Lvl2_200Parking: 'DIVERGE pawn#2a97a780 hidden host=1 client=0' for BioPawn_8-11, 122 s): the
        // level picks a wave's truck by the player's distance and direction, here our squadmate's, so our game brought another truck's
        // crew than the host's (their transitions 3 and 4). A copy the host has never shown in this world isn't in play yet: hidden after
        // 2 s; the test above shows it once the host's is shown. One the host has shown before (cloaked, hidden by a scene) is left alone
        if (r.hidden && !r.dead && !m_hostShown.count(id) && !(Field<uint32_t>(pawn, Actor_HiddenFlags) & Actor_bHidden) &&
            !eb.IsDownOrDead(pawn) && PortSquad::Get().Identify(pawn) == 0 && !PortGame::IsPartyPawn(pawn)) {
            double& since = m_shownHereMs[pawn];
            if (since == 0) since = now;
            else if (now - since > 2000.0) {
                Hide(pawn, true);
                m_hidden.insert(pawn);
                m_shownHereMs.erase(pawn);
                Log("PortCombat: hid " + eb.NameWithNumber(pawn) + " (" + eb.Name(eb.ClassOf(pawn)) + "): shown here, never shown on the host yet");
            }
        } else m_shownHereMs.erase(pawn);
#endif
        ++matched;
        still.insert(pawn);
        KeepHidden(pawn, r, now);   // v0.21.350; ME2 v0.21.240
#if ME_GAME == 1
        if (UObject* beh = eb.IsA(pawn, "BioPawn") ? Field<UObject*>(pawn, BioPawn_Behavior) : nullptr) min1[beh] = r.min1;   // v0.21.330
#endif
        if (m_puppets.insert(pawn).second) {
            eb.SetAIEnabled(pawn, false);
            eb.SetMin1Health(pawn, true);
        }
        const bool friendly = PortSquad::Get().Identify(pawn) != 0;
#if ME_GAME == 2
        // v0.21.237: -1 is "no health known", not a dying enemy. v0.21.238 (me2-qa 004026: the mech's Downed took 0.1 s on the host, one
        // snapshot, and its power hides it at the end): the first word of it can be 'dead and hidden', so what counts is that the host showed
        // it when it last said it alive. One already dead when we joined is never seen alive: no blast from an old wreck.
        if (!r.deathPowerTried && !r.killedLocally && !friendly && r.shownAlive && (r.dead || (r.healthMax > 0 && r.health != -1.0f && r.health <= 0)) &&
            !eb.IsDownOrDead(pawn)) {
            r.deathPowerTried = true;
            eb.SetMin1Health(pawn, false);
            if (!StartDeathPower(pawn, (std::max(r.healthMax, 100.0f) + std::max(r.shieldsMax, 0.0f)) * 10.0f + 10000.0f) && !eb.IsDownOrDead(pawn))
                eb.SetMin1Health(pawn, true);
        }
        if (PlaysDeathPower(pawn)) continue;   // the game moves it now; DyingTick sees to its end
#endif
        if (friendly && !r.dead && r.killedLocally) {
            // The host revived this squadmate: bring ours back up too.
#if ME_GAME == 2
            GiveAIBack(pawn, true);
#endif
            const bool wasDown = eb.IsDownOrDead(pawn);   // ME1 v0.21.336 (003942 'refused here': was our copy up already?): log only
            const float hpBefore = eb.GetHealth(pawn);
            Parms::Resurrect rr{ 1.0f, 0, 0 };
            eb.Call(pawn, "Resurrect", "BioPawn", &rr);
            const bool nowDown = eb.IsDownOrDead(pawn);
            eb.SetAIEnabled(pawn, false);
            eb.SetMin1Health(pawn, true);
            r.killedLocally = false;
            r.downHereMs = 0; r.downTries = 0;
            Log("PortCombat: " + eb.NameWithNumber(pawn) + " is up again on the host: " + (rr.ReturnValue ? "revived here" : "Resurrect refused here") +
                " (ours was " + (wasDown ? "down" : "up already") + ", health " + std::to_string(static_cast<int>(hpBefore)) + "; now " + (nowDown ? "down" : "up") + ")");
        }
#if ME_GAME == 1
        if (friendly && !r.dead && r.health > 0 && eb.IsDownOrDead(pawn)) {   // v0.21.341: for 1 s (the host's own word may be on its way); 3 tries
            if (r.downHereMs <= 0) r.downHereMs = now;
            else if (now - r.downHereMs > 1000.0 && r.downTries < 3) {
                ++r.downTries;
                r.downHereMs = now + 2000.0;
                if (ReviveIfDeadOnlyHere(pawn, "for 1 s", false)) { eb.SetAIEnabled(pawn, false); eb.SetMin1Health(pawn, true); }
            }
        } else if (friendly) r.downHereMs = 0;
        if (!r.dead && !r.hidden) WakeCopy(pawn);   // v0.21.7 (D10)
        if (!r.dead && !friendly) KeepAIOff(pawn, now);   // v0.21.345
#endif
        if (!r.dead && !friendly) KeepSide(pawn, r, now);   // v0.21.347; ME2 v0.21.247
#if ME_GAME == 2
        if (!r.dead && !friendly) DropProtection(pawn, r, now);   // v0.21.248
#endif
        if (!r.dead && !friendly) KeepFloor(pawn);   // v0.21.348; ME2 v0.21.239
        if (r.dead) {
#if ME_GAME == 2
            if (friendly) {   // v0.21.210: DownSquadCopy; again when our game got it up while the host's still lies (at most 3 times)
                const bool up = !eb.IsDownOrDead(pawn);
                if (r.downHereMs > 0 && now - r.downHereMs >= 1500.0 && r.downTries < 100) {   // once per time: what it came to
                    Log("PortCombat: " + eb.NameWithNumber(pawn) + " 1.5 s after we laid it down: " + (up ? "up again" : "down") + ", physics " +
                        std::to_string(static_cast<int>(Field<uint8_t>(pawn, Actor_Physics))));
                    r.downTries += 100;
                }
                if (up && (r.downHereMs == 0 || now - r.downHereMs >= 5000.0) && r.downTries % 100 < 3) {
                    eb.SetMin1Health(pawn, false);
                    std::string how;
                    DownSquadCopy(pawn, how);
                    r.downHereMs = now;
                    r.downTries = r.downTries % 100 + 1;
                    Log("PortCombat: " + eb.NameWithNumber(pawn) + " (host " + std::to_string(id) + ") died on the host: " + how);
                }
                r.killedLocally = true;
                continue;
            }
#endif
            if (!r.killedLocally && !eb.IsDownOrDead(pawn)) {
#if ME_GAME == 2
                if (r.sleptDeadMs == 0 && !r.hidden && Asleep(pawn)) {   // v0.21.228: 300 ms of ticks before the hit
                    WakeSleeper(pawn, "dead on the host");
                    r.sleptDeadMs = now;
                }
                if (r.sleptDeadMs > 0 && now - r.sleptDeadMs < 300.0) {
                    if (const TransformSample* n = r.interp.Newest())
                        eb.ApplyPuppetTransform(pawn, FVector(n->pos[0], n->pos[1], n->pos[2]), eb.Rotation(pawn), FVector(0, 0, 0));
                    continue;
                }
#endif
                eb.SetMin1Health(pawn, false);
                const float hm = std::max(r.healthMax, 100.0f), sm = std::max(r.shieldsMax, 0.0f);
                std::string how;
#if ME_GAME == 2
                LetGoOfMover(pawn, r.interp.Newest(), r.sleptDeadMs > 0 || r.wakeTries > 0);   // v0.21.226
#endif
                const bool died = KillCopy(pawn, (hm + sm) * 10.0f + 10000.0f, how);   // v0.21.244 (note 4)
                static int s_deadLogs = 0;
                if ((!died || how != "dead now") && s_deadLogs++ < 30)
                    Log("PortCombat: " + eb.NameWithNumber(pawn) + " (host " + std::to_string(id) + ") died on the host: " + how);
            }
#if ME_GAME == 2
            // v0.21.303 (E194-1, 000194: the scout, killed on the host by BioSeqAct_KillPawn, counted as dead here and stood upright to the end): dead by
            // its health but not by the game's own mark never went through Died; now as the level's op does it
            if (!r.killedLocally && JokerFight()) {
                char was[160], b[160];
                snprintf(was, sizeof was, "health %.1f of %.1f, dead by the game's mark %d, physics %d", eb.GetHealth(pawn), eb.GetMaxHealth(pawn), eb.IsDead(pawn) ? 1 : 0,
                         static_cast<int>(Field<uint8_t>(pawn, Actor_Physics)));
                bool called = false;
                if (!eb.IsDead(pawn)) {
                    Parms::Died d{};
                    d.DamageType = eb.FindClass("BioDamageType");
                    const FVector l = eb.Location(pawn);
                    d.HitLocation = { l.X, l.Y, l.Z };
                    called = eb.Call(pawn, "Died", "BioPawn", &d);
                }
                snprintf(b, sizeof b, "; %s; now the mark is %d, physics %d", called ? "BioPawn.Died called" : "nothing more to do", eb.IsDead(pawn) ? 1 : 0,
                         static_cast<int>(Field<uint8_t>(pawn, Actor_Physics)));
                Log("PortCombat: " + eb.NameWithNumber(pawn) + " (host " + std::to_string(id) + ") is dead in the attack: " + was + b);
            }
#endif
            r.killedLocally = true;
            continue;   // corpses ragdoll here
        }
        TransformSample s;
        const bool localRagdoll = Field<uint8_t>(pawn, Actor_Physics) == Physics_RigidBody;
        bool sampled = !localRagdoll && r.interp.Sample(now, s);
#if ME_GAME == 2
        // v0.21.273 (F4378-1): held by a cutscene of ours that isn't level with the host's: our scene places it
        if (sampled && Field<uint8_t>(pawn, Actor_Physics) == Physics_Interpolating && PortScenes::Get().OurSceneApart()) sampled = false;
#endif
        if (sampled) {
            if (!r.hidden && !r.ragdoll) r.interp.NoteShown(now, r.hostile ? m_meterFight : m_meterRest);
            FRotator rot = eb.Rotation(pawn);
            rot.Yaw = s.yaw;
            bool stands = false;
#if ME_GAME == 2
            stands = JokerFight() && (eb.Location(pawn) - FVector(s.pos[0], s.pos[1], s.pos[2])).Size() < 2.0f && eb.Rotation(pawn).Yaw == rot.Yaw &&
                     FVector(s.vel[0], s.vel[1], s.vel[2]).Size() < 1.0f;   // v0.21.304 (E199-2): there already; a refused move would lift it
#endif
#if ME_GAME == 2
            KeepOnHostsFlight(pawn, FVector(s.pos[0], s.pos[1], s.pos[2]), rot.Yaw, FlyAt::Apply);   // v0.21.328 (E305-1)
#endif
            if (!stands) eb.ApplyPuppetTransform(pawn, FVector(s.pos[0], s.pos[1], s.pos[2]), rot, FVector(s.vel[0], s.vel[1], s.vel[2]));
#if ME_GAME == 2
            GunshipPlaced(pawn);   // v0.21.331
            if (JokerFight()) JokerWatchLE2::PutThere(pawn, s.pos[0], s.pos[1], s.pos[2]);   // v0.21.303 (E194-2)
#endif
        }
#if ME_GAME == 2
        // v0.21.228: awake on the host as it moved 100+ units there while ours, tied to nothing that moves, has had no tick for 0.5 s
        if (sampled && !r.hidden && r.wakeTries < 3 && Asleep(pawn) && PortSquad::Get().Identify(pawn) == 0) {
            UObject* base = Field<UObject*>(pawn, Actor_Base);
            const bool carried = base && (!eb.IsLiveObject(base) || eb.IsA(base, "InterpActor") || eb.IsA(base, "SkeletalMeshActor") || eb.IsA(base, "Vehicle"));
            const FVector at(s.pos[0], s.pos[1], s.pos[2]);
            if (carried) r.sleepSinceMs = 0;
            else if (r.sleepSinceMs == 0) { r.sleepSinceMs = now; r.sleepAt = at; }
            else if (now - r.sleepSinceMs >= 500.0 && (at - r.sleepAt).Size() >= 100.0f) {
                ++r.wakeTries;
                r.sleepSinceMs = 0;
                WakeSleeper(pawn, "the host's moves about");
            }
        }
#endif
#if ME_GAME == 1
        if (!r.hidden) {   // v0.21.339 (E3963-1)
            if (PortSquad::Get().Identify(pawn) == 0) OutOfStasis(pawn, now);
            BringMeshBack(pawn, now);
        }
#endif
        if (PortCensus::Get().IsStandIn(pawn)) {
            // ME1 v0.21.2 (DECISIONS 2683d765 item 1; ME1 QA's 000898: a stand-in stood still 30 s and the log couldn't say whether its
            // host enemy moved): every 5 s, the host's position for it, where it stands after our write, and how far each moved
            static std::unordered_map<const void*, std::pair<double, FVector>> s_trace;   // pawn -> (last log, the host's position then)
            static int s_traceLogs = 0;
            if (s_trace.size() > 256) s_trace.clear();
            auto& tr = s_trace[pawn];
            if (s_traceLogs < 120 && now - tr.first >= 5000.0) {
                const bool first = tr.first == 0;
                tr.first = now;
                ++s_traceLogs;
                const FVector here = eb.Location(pawn);
                char line[260];
                if (sampled) {
                    const FVector host(s.pos[0], s.pos[1], s.pos[2]);
                    snprintf(line, sizeof(line), " (host %u): the host's at (%.0f, %.0f, %.0f), %s%.0f units in 5 s; ours at (%.0f, %.0f, %.0f), %.0f off; physics %u",
                             id, host.X, host.Y, host.Z, first ? "first sample, " : "moved ", first ? 0.0f : (host - tr.second).Size(), here.X, here.Y, here.Z,
                             (here - host).Size(), static_cast<unsigned>(Field<uint8_t>(pawn, Actor_Physics)));
                    tr.second = host;
                } else {
                    snprintf(line, sizeof(line), " (host %u): no host sample to follow (%s); ours at (%.0f, %.0f, %.0f)", id,
                             localRagdoll ? "ragdoll here" : "interpolation buffer empty", here.X, here.Y, here.Z);
                }
                Log("PortCombat: stand-in " + eb.NameWithNumber(pawn) + line);
            }
        }
        if (reconcile && r.health >= 0) {
            // v0.20.71 (ME1 QA's 000892: seven new stand-ins each sent a damage report as they spawned, e.g. -208 health -300 shields,
            // and the host applied them to its real enemies, four of which died): the applied values belong to the pawn they were
            // set on. Another pawn under this host id (a stand-in, our own copy replacing one, a respawned copy) starts from the
            // host's numbers, not a "drop" from the last pawn's.
            if (r.appliedPawn != pawn) {
                static int s_newPawnLogs = 0;   // v0.20.72: its own cap, so the id's report line (DueLog) isn't used up (000895)
                if (r.haveApplied && s_newPawnLogs < 80 && ++s_newPawnLogs)
                    Log("PortCombat: " + eb.NameWithNumber(pawn) + " (host " + std::to_string(id) + ") is a new pawn for that enemy: its health is taken from the host, no damage report");
                r.haveApplied = false;
                r.owed.clear();
            }
            const float h = eb.GetHealth(pawn);
            const float sh = eb.GetShields(pawn);
            // v0.21.234 (me2-qa 004013, F4013-1: a minute of the client's hits on Hock's gunship at 0 shields, health 1 of 1, and no report):
            // our 1-health floor hides a hit on a copy that has 1 health already, and a weapon's TakeDamage never reaches ProcessEvent
            // here. A hostile copy is kept at 2 or more (kHitRoom), its maximum too when that is lower, so a hit takes it to 1 and is sent as
            // lethal; the host's game decides (GameHoldsAtOneHealth). If the maximum fell back, the drop is the game's own clamp, no hit.
            // ME1 v0.21.362 (E4194-1, me3-qa 004194: an enemy left between 1 and 1.5 health: no later drop is over kDamageEpsilon) as well,
            // except a pawn the host's game itself keeps at 1 health (r.min1) and one whose maximum is below 2 (me2-code's review).
            const bool clamped = !friendly && r.haveApplied && r.appliedPawn == pawn && r.appliedHealth >= kHitRoom && h >= 1.0f && eb.GetMaxHealth(pawn) < kHitRoom;
            if (clamped) r.appliedHealth = h;
            float low = h;   // the health a hit left it with
#if ME_GAME == 2
            float healRoom = 0.0f;   // v0.21.283 (F74-1)
            if (!clamped && !friendly && r.appliedPawn == pawn && r.rawHealth >= 0) {
                if (r.rawLow >= 0) low = std::min(h, r.rawLow);
                healRoom = std::min(3.0f, r.healPerMs * 1.5f * static_cast<float>(std::clamp(now - r.rawMs, 0.0, 100.0)));
            }
            const double owedMs = std::clamp(NetManager::Get().RoundTripMs() + 250.0, 300.0, kOwedMs);
#else
            const float healRoom = 0.0f;
            // v0.21.391 (me1-qa RUNT2 000091): as ME2's; at 700 ms the next hit's fall paid for one the host had dropped, and the copy stood too low
            const double owedMs = std::clamp(NetManager::Get().RoundTripMs() + 250.0, 300.0, kOwedMs);
            if (!clamped && !friendly && r.appliedPawn == pawn && r.hitLow >= 0) low = std::min(h, r.hitLow);   // v0.21.388 (F74-1)
            r.hitLow = -1;
#endif
            if (r.haveApplied && h >= 0 && !friendly) {
                const float dh = r.appliedHealth - low;
                const float ds = (sh >= 0) ? r.appliedShields - sh : 0.0f;
                std::string fakeWhy;
                if ((dh > kDamageEpsilon || ds > kDamageEpsilon) && PortCastFx::Get().FakeMayHurt(pawn, &fakeWhy)) {
                    // v0.19.45 (000593): another player's cast played here as a fake hurt it; that player's game counted it
                    if (DueLog(id)) {
                        char line[120];
                        snprintf(line, sizeof(line), " (host %u) -%.0f health -%.0f shields", id, std::max(0.0f, dh), std::max(0.0f, ds));
                        Log("PortCombat: no damage report for " + eb.NameWithNumber(pawn) + line + ": " + fakeWhy + " (its caster's game counts it)");
                    }
                } else if ((dh > kDamageEpsilon || ds > kDamageEpsilon) && (pawn == eb.PlayerPawn() || eb.ControllerOf(pawn) == eb.PC() ||
                           // v0.19.183 (ME2 QA 001307: sent anyway while our PC drove our Hammerhead with the copy as its driver)
                           (eb.PlayerPawn() && eb.IsA(eb.PlayerPawn(), "Vehicle") && Field<APawn*>(eb.PlayerPawn(), Vehicle_Driver) == pawn))) {
                    // v0.19.182 (ME2 QA 001302: in the Hammerhead section the client's own pawn is its copy of the host's Shepard; its own
                    // death there went to the host as damage to the real Shepard): a pawn our own PlayerController drives is ours, not
                    // the host's to be hurt by our game
                    if (DueLog(id)) Log("PortCombat: no damage report for " + eb.NameWithNumber(pawn) + " (host " + std::to_string(id) + "): our own PlayerController drives it here");
                } else if ((dh > kDamageEpsilon || ds > kDamageEpsilon) && now < m_holdReportsUntilMs) {
                    // ME1 v0.21.2 (DECISIONS 2683d765 item 2): the host's Mako shots played on our copy for our gunner (their damage is the host's)
                    if (DueLog(id)) Log("PortCombat: no damage report for " + eb.NameWithNumber(pawn) + " (host " + std::to_string(id) + "): the host's Mako shots for our gunner play here");
#if ME_GAME == 2
                } else if ((dh > kDamageEpsilon || ds > kDamageEpsilon) && r.deathPowerTried && r.health < 1.0f) {   // v0.21.241 (F4062-2); .242: < 1
                    if (DueLog(id)) Log("PortCombat: no damage report for " + eb.NameWithNumber(pawn) + " (host " + std::to_string(id) + "): it is dying on the host already");
#endif
                } else if (dh > kDamageEpsilon || ds > kDamageEpsilon) {
                    DamageReportPacket rep{};
                    rep.playerIndex = NetManager::Get().MySlot();
                    rep.victimNetID = id;
                    rep.healthDamage = std::max(0.0f, dh);
                    rep.shieldDamage = std::max(0.0f, ds);
                    rep.lethal = (low <= 1.01f + healRoom && dh > 0.0f) ? 1 : 0;
                    NetManager::Get().SendToHost(CH_COMBAT, rep, true);
                    ++m_stats.reportsSent;
                    if (r.owed.size() < 64) r.owed.push_back({ now, rep.healthDamage, rep.shieldDamage, rep.healthDamage + rep.shieldDamage });
#if ME_GAME == 2
                    {   // v0.21.282: the first hits one by one, so a log shows whether the next starts where this one ended
                        static int s_hitLogs = 0;
                        if (s_hitLogs < 60 && ++s_hitLogs) {
                            char line[200];
                            snprintf(line, sizeof(line), " (host %u): %.1f -> %.1f health, %.1f -> %.1f shields; the host's last word %.1f / %.1f; heals %.1f a second%s", id,
                                     r.appliedHealth, low, r.appliedShields, sh, r.health, r.shields, r.healPerMs * 1000.0f, rep.lethal ? ", lethal" : "");
                            Log("PortCombat: our hit on " + eb.NameWithNumber(pawn) + line);
                        }
                    }
#endif
                    const std::string sum = TakeReportSum(id, rep.healthDamage, rep.shieldDamage);
                    if (DueLog(id) || rep.lethal) {
                        char line[200];
                        snprintf(line, sizeof(line), "PortCombat: damage report sent: %s (host %u) -%.0f health -%.0f shields%s",
                                 eb.NameWithNumber(pawn).c_str(), id, rep.healthDamage, rep.shieldDamage, rep.lethal ? ", lethal" : "");
#if ME_GAME == 1
                        if (rep.lethal && h > 1.01f) {   // v0.21.388 (F74-1)
                            char healed[80];
                            snprintf(healed, sizeof(healed), " (the hit left it at %.2f, it healed to %.2f since)", low, h);
                            Log(line + std::string(healed) + sum);
                        } else
#endif
                        Log(line + sum);
                        m_reportSums.erase(id);
                    }
                }
            }
            const HostileTest hostileTo = HostileSlot();
            float hostH = r.health, hostS = r.shields;   // what the copy is set to
            for (const auto& o : r.owed) {   // v0.21.282: what the host never took off
                static int s_refusedLogs = 0;
                if (now - o.ms <= owedMs || o.health + o.shields <= std::max(1.0f, o.all * 0.5f) || s_refusedLogs >= 40) continue;   // v0.21.283: most of it
                ++s_refusedLogs;
                char line[200];
                snprintf(line, sizeof(line), " (host %u): %.1f health %.1f shields of our hits never showed in the host's numbers (%.1f / %.1f): given back",
                         id, o.health, o.shields, r.health, r.shields);
                Log("PortCombat: " + eb.NameWithNumber(pawn) + line);
            }
            // ME1 v0.21.383 (G6), ME2 v0.21.282: the copy keeps the damage we reported until the host's numbers show it; the host refused it: back after owedMs
            r.owed.erase(std::remove_if(r.owed.begin(), r.owed.end(), [&](const RemoteEnemy::Owed& o) {
                return now - o.ms > owedMs || (o.health <= kDamageEpsilon && o.shields <= kDamageEpsilon); }), r.owed.end());
            for (const auto& o : r.owed) { hostH -= o.health; hostS -= o.shields; }
            hostH = std::max(hostH, std::min(r.health, 1.0f));
            if (r.shields >= 0) hostS = std::max(hostS, 0.0f);
            if (!r.owed.empty()) m_reconcileSoon = m_reconcileSoon || now - r.owed.front().ms > owedMs - 50.0;
            bool room = !friendly && hostH < kHitRoom && hostileTo && hostileTo(pawn) == 1;   // never a bystander's
#if ME_GAME == 1
            if (room && (r.min1 || eb.GetMaxHealth(pawn) < kHitRoom)) room = false;   // SetMaxHealth does nothing in ME1, so 2 wouldn't hold there
#endif
            const float targetH = std::max(room ? kHitRoom : 1.0f, hostH);
            if (room) {
                if (const float mh = eb.GetMaxHealth(pawn); mh > 0.0f && mh < kHitRoom && eb.SetMaxHealth(pawn, kHitRoom)) {
                    static std::unordered_set<const void*> s_roomLogged;   // once per pawn
                    if (s_roomLogged.size() < 60 && s_roomLogged.insert(pawn).second)
                        Log("PortCombat: " + eb.NameWithNumber(pawn) + " (host " + std::to_string(id) + ") has at most 1 health: our copy is kept at 2 of 2, so our hits show");
                }
            }
            const bool setH = h < 0 || std::fabs(h - targetH) > kDamageEpsilon;
            const bool setS = r.shields >= 0 && (sh < 0 || std::fabs(sh - hostS) > kDamageEpsilon);
            if (setH) eb.SetHealth(pawn, targetH);
            if (setS) eb.SetShields(pawn, hostS);
            // v0.20.72 (ME1 QA's 000895: a stand-in geth holds at most 54 health and the host's had 114, so the write clamped to 54
            // and the next tick reported the 60 as damage; four host enemies died of it): the baseline is what the pawn holds after
            // our write, read back, not what we asked for
            const float gotH = setH ? eb.GetHealth(pawn) : h, gotS = setS ? eb.GetShields(pawn) : sh;
            r.appliedHealth = gotH >= 0 ? gotH : targetH;
            r.appliedShields = gotS >= 0 ? gotS : std::max(0.0f, hostS);
            if ((setH && gotH >= 0 && std::fabs(gotH - targetH) > 1.0f) || (setS && gotS >= 0 && std::fabs(gotS - hostS) > 1.0f)) {
                static std::unordered_set<const void*> s_clampLogged;   // once per pawn (000898: every 5 s)
                if (s_clampLogged.size() > 512) s_clampLogged.clear();
                if (s_clampLogged.insert(pawn).second) {
                    char line[200];
                    snprintf(line, sizeof(line), " (host %u) holds %.0f health / %.0f shields of the host's %.0f / %.0f (its own maximum); measured from there",
                             id, gotH, gotS, targetH, hostS);
                    Log("PortCombat: " + eb.NameWithNumber(pawn) + line);
                }
            }
            r.haveApplied = true;
            r.appliedPawn = pawn;
#if ME_GAME == 2
            if (friendly || !RawVitals(pawn, r.rawHealth, r.rawShields)) r.rawHealth = r.rawShields = -1;
            r.rawLow = r.rawLast = r.rawHealth;
            r.rawMs = now;
#endif
        }
#if ME_GAME == 2
        else if (!friendly && r.haveApplied && r.appliedPawn == pawn && r.rawHealth >= 0) {   // v0.21.282: a hit landed here
            float rh = 0, rs = 0;
            if (RawVitals(pawn, rh, rs)) {
                if (r.rawHealth - rh > kDamageEpsilon || r.rawShields - rs > kDamageEpsilon) m_reconcileSoon = true;
                const float dt = static_cast<float>(now - r.rawMs);   // v0.21.283 (F74-1)
                r.healPerMs *= 0.95f;
                if (r.rawLast >= 0 && rh > r.rawLast && dt > 0.0f && dt < 200.0f) r.healPerMs = std::max(r.healPerMs, (rh - r.rawLast) / dt);
                r.rawLow = r.rawLow >= 0 ? std::min(r.rawLow, rh) : rh;
                r.rawLast = rh;
                r.rawMs = now;
            }
        }
#endif
#if ME_GAME == 1
        // ME1 v0.21.193 (me1-qa 002288: the host sent 0 shields for an END80 krogan and we applied 0, yet our copy read 4.5-16.8 between
        // the 250 ms writes; the host's shield stayed down (an Overload there knocks it offline; ours never had that cast), ours regrew
        // each tick, and a client hit on it was measured as shield damage the host's 0 shields couldn't take): every tick between the
        // writes, a copy whose shields rose above the host's last value and above what we applied is put back to the host's value. The
        // baseline moves with it, so it isn't read as damage or as a gain.
        else if (r.haveApplied && r.appliedPawn == pawn && r.shields >= 0 && !friendly) {
            const float shNow = eb.GetShields(pawn);
            if (shNow > r.shields + kDamageEpsilon && shNow > r.appliedShields + kDamageEpsilon) {
                eb.SetShields(pawn, r.shields);
                const float got = eb.GetShields(pawn);
                r.appliedShields = got >= 0 ? got : r.shields;
                static int s_regenLogs = 0;
                if (s_regenLogs < 20 && DueLog(id)) {
                    ++s_regenLogs;
                    char line[200];
                    snprintf(line, sizeof(line), " (host %u): its shields regrew here to %.1f while the host's are %.1f: put back (now %.1f)", id, shNow, r.shields, got);
                    Log("PortCombat: " + eb.NameWithNumber(pawn) + line);
                }
            }
        }
#endif
    }
#if ME_GAME == 1
    m_hostMin1.swap(min1);   // v0.21.330
    if (!m_early.empty()) EndEarlyHold(local, "the mirror runs");   // v0.21.341
#endif
    for (auto it = m_puppets.begin(); it != m_puppets.end();) {
        if (still.count(*it)) { ++it; continue; }
        // Still here but not mirrored any more (a player claimed it): its AI and health floor are its own again, unless
        // we control it or PortSquad drives it for another player.
        APawn* p = *it;
        PortSquad& sq = PortSquad::Get();
        if (sq.IsLivePawn(p) && p != sq.PossessedPawn() && !sq.IsPuppet(p)) { eb.SetMin1Health(p, false); if (!StaysStill(p)) eb.SetAIEnabled(p, true); }
        it = m_puppets.erase(it);
    }
    int unmatched = 0;
    for (auto& [id, r] : m_remote) if (!local.count(id) && !r.dead && now - r.lastSeenMs < 1500.0) ++unmatched;
    m_stats.tracked = matched;
    m_stats.orphaned = orphaned;
    m_stats.unmatched = unmatched;
    MeterTick(now, matched);
}

// C1 (DECISIONS 26 Dec 2026), measuring only: how well the host's moving pawns are shown here
void PortCombat::MeterTick(double now, int matched) {
    if (m_meterSinceMs == 0) m_meterSinceMs = now;
    if (now - m_meterSinceMs < 60000.0) return;
    const std::string over = " over " + std::to_string(static_cast<int>((now - m_meterSinceMs) / 1000.0)) + " s (" + std::to_string(matched) + " copies now): ";
    if (m_meterFight.shown) Log("PortCombat: movement of enemies" + over + m_meterFight.Line());
    if (m_meterRest.shown) Log("PortCombat: movement of the others" + over + m_meterRest.Line());
    m_meterFight = {};
    m_meterRest = {};
    m_meterSinceMs = now;
}

std::vector<APawn*> PortCombat::LivingHostiles() {
    std::vector<APawn*> out;
    EngineBridge& eb = EngineBridge::Get();
    for (const auto& [pawn, id] : m_idCache) {
        auto it = m_remote.find(id);
        if (it == m_remote.end() || !it->second.hostile || it->second.dead || it->second.hidden) continue;
        if (!PortSquad::Get().IsLivePawn(pawn) || eb.IsDownOrDead(pawn) || PortSquad::Get().Identify(pawn)) continue;
        out.push_back(pawn);
    }
    return out;
}

#if ME_GAME == 1
// The melee trial (E312-1): TryMelee (SFXGame.txt #26477) wants an SFXPawn_Player, so the melee key does nothing for a squadmate. Every
// squadmate has the same two powers. Asked like any power; the host starts it as the game does for Shepard (PortGame::MeleeLE1)
void PortCombat::RequestMelee() {
    NetManager& net = NetManager::Get();
    EngineBridge& eb = EngineBridge::Get();
    APawn* me = PortSquad::Get().PossessedPawn();
    const double now = EngineBridge::NowMs();
    static double s_lastMs = 0;
    if (!net.IsClient() || !net.IsHandshaken() || !me || eb.IsDownOrDead(me) || now - s_lastMs < 900.0) return;
    s_lastMs = now;
    const FVector at = eb.Location(me);
    const double yaw = eb.Rotation(me).Yaw * (3.14159265358979 / 32768.0);
    APawn* target = nullptr;
    float best = 350.0f;
    for (APawn* p : LivingHostiles()) {
        const FVector to = eb.Location(p) - at;
        const float d = to.Size();
        if (d >= best || (to.X * std::cos(yaw) + to.Y * std::sin(yaw)) < 0.3 * d) continue;
        best = d;
        target = p;
    }
    PowerCastRequestPacket p{};
    p.playerIndex = net.MySlot();
    const std::string power = PortGame::MeleePowerLE1(me);
    CopyToField(p.powerName, power);
    const FVector t = target ? eb.Location(target) : FVector(at.X + static_cast<float>(std::cos(yaw)) * 100.0f, at.Y + static_cast<float>(std::sin(yaw)) * 100.0f, at.Z);
    if (target) if (auto it = m_idCache.find(target); it != m_idCache.end()) p.targetNetID = it->second;
    p.targetX = t.X; p.targetY = t.Y; p.targetZ = t.Z;
    net.SendToHost(CH_COMBAT, p, true);
    if (m_ownWaits.size() >= 8) m_ownWaits.erase(m_ownWaits.begin());
    m_ownWaits.push_back({ power, target, eb.WorldEpoch(), now + 1500.0 });
    Log("PortCombat: melee: asked the host for " + power + (target ? " on " + eb.NameWithNumber(target) + ", " + std::to_string(static_cast<int>(best)) + " units" : std::string(", nobody in reach")));
}
#endif

uint32_t PortCombat::TargetUnderCrosshair(FVector& outLoc) {
    EngineBridge& eb = EngineBridge::Get();
    const double k = 2.0 * 3.14159265358979 / 65536.0;
    auto dirOf = [&](const FRotator& r) {
        const double pitch = r.Pitch * k, yaw = r.Yaw * k;
        return FVector(static_cast<float>(std::cos(pitch) * std::cos(yaw)), static_cast<float>(std::cos(pitch) * std::sin(yaw)),
                       static_cast<float>(std::sin(pitch)));
    };
    const auto index = BuildLocalIndex();
    // The enemy the host sends nearest a ray's line within 12 degrees, 50-6000 units out
    auto pick = [&](const FVector& from, const FVector& dir, FVector& at) {
        uint32_t best = 0;
        float bestDot = std::cos(12.0f * 3.14159265f / 180.0f);
        for (auto& [id, pawn] : index) {
            auto rit = m_remote.find(id);
            if (rit == m_remote.end() || rit->second.dead || PortSquad::Get().Identify(pawn)) continue;
            const FVector to = eb.Location(pawn) - from;
            const float dist = to.Size();
            if (dist < 50.0f || dist > 6000.0f) continue;
            const float dot = (to.X * dir.X + to.Y * dir.Y + to.Z * dir.Z) / dist;
            if (dot > bestDot) { bestDot = dot; best = id; at = eb.Location(pawn); }
        }
        return best;
    };
    FVector camLoc; FRotator camRot; float fov = 70.0f;
    const bool cam = eb.GetCameraPOV(camLoc, camRot, fov);
    uint32_t best = 0;
    if (cam) {
        outLoc = camLoc + dirOf(camRot) * 1500.0f;
        best = pick(camLoc, dirOf(camRot), outLoc);
    }
    // ME1 v0.21.189 (me1-qa 002258: 'asked the host (no target)' with the krogan 155 units in front of our Garrus after `face`, and the
    // host's spot 9523 units from its copy of Garrus; the deferred far own-cast spots, 3.9-5.9 km): the camera need not be where our pawn
    // is or look where it faces. Without a camera pick, our possessed pawn's own facing picks; a camera spot more than 3000 units from our
    // pawn becomes the spot 1500 units in front of the pawn
    APawn* me = PortSquad::Get().PossessedPawn();
    if (me && eb.IsLiveObject(me)) {
        const FVector at = eb.Location(me);
        const FVector fwd = dirOf(eb.Rotation(me));
        if (!best) {
            FVector hit = outLoc;
            if (const uint32_t id = pick(at, fwd, hit)) { best = id; outLoc = hit; }
        }
        if (!best && (!cam || (outLoc - at).Size() > 3000.0f)) outLoc = at + fwd * 1500.0f;
    }
    return best;
}

// Alt+1..4: the host casts that power from its copy of our squadmate at the enemy under our crosshair (its world is the
// real one: the power's damage and physics happen there and reach us through the snapshots).
// v0.19.26 (me2-qa's 000489): `target` is the game's own pick (ME2's wheel order names one); used when the host has it,
// else the crosshair's. The id is logged on both sides (pawn names differ between the two games).
void PortCombat::RequestPower(int index, APawn* target) {
    NetManager& net = NetManager::Get();
    if (!net.IsClient() || !net.IsHandshaken()) return;
    if (!GameState::Get().Settings().powerHotkeys.load()) return;
    if (!PortSquad::Get().PossessedPawn()) { m_lastPowerResult = "Powers work while you control your squadmate"; return; }
    if (index < 0 || index >= static_cast<int>(m_myPowers.size())) { m_lastPowerResult = "No power on that key"; return; }
    PowerCastRequestPacket p{};
    p.playerIndex = net.MySlot();
    CopyToField(p.powerName, m_myPowers[static_cast<size_t>(index)]);
    FVector at;
    p.targetNetID = TargetUnderCrosshair(at);
    std::string aim;
    if (target) {
        EngineBridge& eb = EngineBridge::Get();
        uint32_t picked = 0;
        for (auto& [id, pawn] : BuildLocalIndex()) if (pawn == target) { picked = id; break; }
        auto rit = picked ? m_remote.find(picked) : m_remote.end();
        if (rit != m_remote.end() && !rit->second.dead) {
            aim = " at the game's pick " + eb.NameWithNumber(target) + (picked == p.targetNetID ? " (= the crosshair's)" : " (not the crosshair's)");
            p.targetNetID = picked;
            at = eb.Location(target);
        } else {
            aim = std::string(" (the game's pick ") + eb.NameWithNumber(target) + " isn't one the host sends; the crosshair's instead)";
        }
    }
    p.targetX = at.X; p.targetY = at.Y; p.targetZ = at.Z;
    net.SendToHost(CH_COMBAT, p, true);
    m_lastPowerResult = m_myPowers[static_cast<size_t>(index)] + ": asked the host" + (p.targetNetID ? "" : " (no target)");
    Log("PortCombat: Alt+" + std::to_string(index + 1) + " " + m_lastPowerResult + aim +
        (p.targetNetID ? " [target id " + std::to_string(p.targetNetID) + "]" : std::string()));
    // v0.19.53 (ME2, the 3 Nov session's C3): the look of the cast on our own screen (the game layer's ownCast; ME1 has none)
    APawn* lookAt = target;
    if (!lookAt && p.targetNetID)
        for (auto& [id, pawn] : BuildLocalIndex()) if (id == p.targetNetID) { lookAt = pawn; break; }
#if ME_GAME == 1
    // v0.21.169 (me1-qa 002115, n14: the host refused four casts 'still recharging (0.8 s)' while our squadmate had already played
    // each here; a press during our own recharge even queued a cast that played 1 s later): the look waits for the host's yes
    if (m_ownWaits.size() >= 8) m_ownWaits.erase(m_ownWaits.begin());
    m_ownWaits.push_back({ m_myPowers[static_cast<size_t>(index)], lookAt, EngineBridge::Get().WorldEpoch(), EngineBridge::NowMs() + 3000.0 });
#else
    PortCastFx::Get().PlayOwn(PortSquad::Get().PossessedPawn(), m_myPowers[static_cast<size_t>(index)], lookAt);
#endif
}

#if ME_GAME == 1
void PortCombat::PlayOwnOnYes(const std::string& power, bool success) {
    EngineBridge& eb = EngineBridge::Get();
    const double now = EngineBridge::NowMs();
    m_ownWaits.erase(std::remove_if(m_ownWaits.begin(), m_ownWaits.end(), [&](const OwnCastWait& w) { return now > w.untilMs || w.epoch != eb.WorldEpoch(); }),
                     m_ownWaits.end());
    auto it = std::find_if(m_ownWaits.begin(), m_ownWaits.end(), [&](const OwnCastWait& w) { return w.power == power; });
    if (it == m_ownWaits.end()) return;   // a late 'started late' or a result for a press we no longer wait on: nothing plays
    const OwnCastWait w = *it;
    m_ownWaits.erase(it);
    static int s_logs = 0;
    if (!success) {
        if (s_logs < 40 && ++s_logs) Log("PortCombat: our own " + power + " not played: the host refused it");
        return;
    }
    APawn* me = PortSquad::Get().PossessedPawn();
    if (!me || eb.IsDownOrDead(me)) return;
    // our own copy still recharging: the game would queue the order and cast when it ends (002115: 1 s late), so nothing plays
    for (const auto& pw : PortGame::PowersOf(me))
        if (pw.label == power && pw.cooldown > 0.05f) {
            if (s_logs < 40 && ++s_logs) Log("PortCombat: our own " + power + " not played: it still recharges here (" + std::to_string(pw.cooldown).substr(0, 4) + " s)");
            return;
        }
    APawn* lookAt = w.lookAt && PortSquad::Get().IsLivePawn(w.lookAt) && !eb.IsDownOrDead(w.lookAt) ? w.lookAt : nullptr;
    PortCastFx::Get().PlayOwn(me, power, lookAt);
}
#endif

// ME1 v0.21.192 (me1-qa 002280: the client's copy of an END80 krogan held 10.7 shields for 73 s while the host's had 0, though the
// reconcile writes the host's shields every 250 ms): the id, the host's last values for it and their age, what we last applied, puppet
std::string PortCombat::NetHealthLine(APawn* pawn) {
    if (!pawn) return "no pawn";
    const uint32_t id = NetIdOf(pawn);
    char b[300];
    auto it = m_remote.find(id);
    if (it == m_remote.end()) {
        snprintf(b, sizeof(b), "id %u: no host entry (%s)", id, IsAuthorityPawn(pawn) ? "a host pawn" : "not a host pawn");
        return b;
    }
    const RemoteEnemy& r = it->second;
    snprintf(b, sizeof(b), "id %u: host %.1f/%.1f health, %.1f/%.1f shields, %.0f ms ago%s%s; applied %s%.1f health %.1f shields%s; %s",
             id, r.health, r.healthMax, r.shields, r.shieldsMax, EngineBridge::NowMs() - r.lastSeenMs, r.dead ? ", dead" : "", r.hidden ? ", hidden" : "",
             r.haveApplied ? "" : "(none yet) ", r.appliedHealth, r.appliedShields, r.appliedPawn == pawn ? "" : " (to another pawn)",
             m_puppets.count(pawn) ? "puppet" : m_hidden.count(pawn) ? "hidden by us" : "not a puppet");
    return b;
}

void PortCombat::ProbeList() {
    EngineBridge& eb = EngineBridge::Get();
    auto index = BuildLocalIndex();
    std::string line = "PortCombat: " + std::to_string(index.size()) + " host-authoritative pawns here:";
    int n = 0;
    for (auto& [id, pawn] : index) {
        if (++n > 24) { line += " ..."; break; }
        char b[160];
        snprintf(b, sizeof(b), " %s [%u%s%s, %.0f/%.0f hp]", eb.NameWithNumber(pawn).c_str(), id, m_remote.count(id) ? ", host has it" : "",
                 m_puppets.count(pawn) ? ", puppet" : m_hidden.count(pawn) ? ", hidden" : "", eb.GetHealth(pawn), eb.GetMaxHealth(pawn));
        line += b;
    }
    Log(line);
    Log("PortCombat: host entries known " + std::to_string(m_remote.size()) + ", matched " + std::to_string(m_stats.tracked) +
        ", unmatched " + std::to_string(m_stats.unmatched) + ", hidden " + std::to_string(m_stats.orphaned) + ", rebinds " +
        std::to_string(m_rebinds) + ", reports sent " + std::to_string(m_stats.reportsSent) + ", applied " + std::to_string(m_stats.reportsApplied));
}

} // namespace ME3Coop
