#include "PortCombat.hpp"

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

namespace ME3Coop {

using namespace Sdk;

static constexpr double kSnapshotIntervalMs = 100.0;
static constexpr double kReconcileIntervalMs = 250.0;
static constexpr double kDeathResendMs = 1500.0;       // v0.21.198: how long the host goes on sending a death whose body left the pawn list
static constexpr double kOrphanGraceMs = 3000.0;
static constexpr double kRebindAfterMs = 2000.0;
static constexpr float kRebindDistance = 500.0f;
static constexpr float kDamageEpsilon = 0.5f;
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

uint32_t PortCombat::NetIdOf(APawn* pawn) {
    ForgetIfReused(pawn);
    auto it = m_idCache.find(pawn);
    if (it != m_idCache.end()) return it->second;
    EngineBridge& eb = EngineBridge::Get();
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

void PortCombat::FactoryTick() {
    EngineBridge& eb = EngineBridge::Get();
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
        while (pd.n > 0 && points.Data && points.Count > 0) {
            APawn* best = nullptr;
            float bestD = kSpawnPointReach;
            for (APawn* p : eb.CollectPawns()) {
                if (!IsAuthorityPawn(p)) continue;
                ForgetIfReused(p);
                if (m_factoryKey.count(p)) continue;
                auto fs = m_firstSeenMs.find(p);
                if (fs != m_firstSeenMs.end() && fs->second > 0 && (now - fs->second > pd.maxAgeMs || fs->second < pd.notBeforeMs)) continue;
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
    if (Field<uint32_t>(beh, Behavior_Flags274) & Behavior_bActive) return;
    if (eb.IsDownOrDead(pawn)) return;
    int& tries = m_wakeTries[pawn];
    if (tries >= 3) return;
    ++tries;
    Parms::BehaviorSetActive a{ 1u };
    const bool called = eb.Call(beh, "SetActive", "BioActorBehavior", &a);
    eb.SetAIEnabled(pawn, false);
    const bool now = (Field<uint32_t>(beh, Behavior_Flags274) & Behavior_bActive) != 0;
    if (m_wakeLogs < 60 && ++m_wakeLogs)
        Log("PortCombat: " + eb.NameWithNumber(pawn) + " is active and shown on the host, inactive here: SetActive(true) " +
            (called ? (now ? "took" : "ran, still inactive") : "FAILED") + " (try " + std::to_string(tries) + "; AI off again)");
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

void PortCombat::OnSessionEnded() {
    EngineBridge& eb = EngineBridge::Get();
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
    if (eb.WorldEpoch() != m_epoch) {
        m_epoch = eb.WorldEpoch();
        m_idCache.clear();
#if ME_GAME == 1
        m_wakeTries.clear();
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
        m_hidden.clear();
        m_preHidden.clear();
        m_hiddenHereMs.clear();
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
    if (eb.InMission() || PortGame::SoloCombatMap()) FactoryTick();   // before any id is asked for this frame; v0.21.141: Arrival too
    if (net.IsHost()) HostTick(now); else ClientTick(now);
}

// ===============================================================================================================
// Host
// ===============================================================================================================
void PortCombat::HostTick(double now) {
    EngineBridge& eb = EngineBridge::Get();
    for (auto it = m_aiRestores.begin(); it != m_aiRestores.end();) {
        if (now < it->atMs) { ++it; continue; }
        if (it->epoch == eb.WorldEpoch() && PortSquad::Get().IsPuppet(it->pawn)) eb.SetAIEnabled(it->pawn, false);
        it = m_aiRestores.erase(it);
    }
    if (!m_pendingCasts.empty()) PendingCastTick(now);   // v0.21.15 (ME1 D4; only ME1 adds any)
    if (NetManager::Get().ConnectedClientCount() == 0) return;
    const bool fight = eb.InMission() || PortGame::SoloCombatMap();   // v0.21.141 (PortGame::SoloCombatMap)
    if (fight) KeepFightLevelsShown(now);   // v0.19.22 (WORKLIST_2026-10-31 item 1)
    if (fight && now - m_lastSnapshotMs >= kSnapshotIntervalMs) {
        m_lastSnapshotMs = now;
        SendSnapshot(now);
    }
}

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
    if (Field<uint8_t>(pawn, Actor_Physics) == Physics_RigidBody) e.flags |= EnemyFlags::Ragdoll;
    if (Field<uint32_t>(pawn, Actor_HiddenFlags) & Actor_bHidden) e.flags |= EnemyFlags::Hidden;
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
        if (going ? !eb.IsDead(p) : !eb.IsDownOrDead(p)) continue;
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

bool PortCombat::Kill(APawn* victim, APawn* instigator, float amount) {
    EngineBridge& eb = EngineBridge::Get();
    const int xp0 = PortGame::SquadXP(), ev0 = DeathEventCount(victim);
    eb.ApplyDamage(victim, amount, instigator);
    if (eb.IsDownOrDead(victim)) {
        Log("PortCombat: " + eb.NameWithNumber(victim) + " died from the lethal hit" + KillCredit(xp0, ev0, victim));
        return true;
    }
    // ME1 (run 000077): with the frozen squadmate (its BioAI_Inactive controller) as instigator the hit did nothing; the
    // host's Shepard is the squad's other instigator.
    APawn* shep = PortSquad::Get().LocalShepard();
    if (shep && shep != instigator) {
        eb.ApplyDamage(victim, amount, shep);
        if (eb.IsDownOrDead(victim)) {
            Log("PortCombat: " + eb.NameWithNumber(victim) + " died from the lethal hit with the host's Shepard as instigator" + KillCredit(xp0, ev0, victim));
            return true;
        }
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
    // v0.19.47 (000597): after the game over the client's fight runs on for a while behind its screen and its reports
    // kept killing host enemies behind ours. A dead host Shepard means the game is over: nothing more counts.
    if (APawn* shep = eb.PlayerPawn(); shep && eb.IsDead(shep)) {
        if (DueLog(p.victimNetID)) Log("PortCombat: damage report from " + who + " for " + eb.NameWithNumber(victim) + " dropped: the host's Shepard is dead (game over)");
        return;
    }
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
        r.interp.Push(s, now);
        r.health = e.health; r.healthMax = e.healthMax;
        r.shields = e.shields; r.shieldsMax = e.shieldsMax;
        r.dead = (e.flags & EnemyFlags::Dead) != 0;
        r.ragdoll = (e.flags & EnemyFlags::Ragdoll) != 0;
        r.hidden = (e.flags & EnemyFlags::Hidden) != 0;   // v0.21.7 (ME1 D10)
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
    for (int32_t i = 0; bioPawn && objs && objs->Data && i < objs->Count; ++i) {
        UObject* o = objs->Data[i];
        if (!o || !eb.IsA(o, bioPawn) || eb.IsPendingKill(o) || strncmp(eb.Name(o), "Default__", 9) == 0) continue;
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
static bool KillCopy(APawn* pawn, float amount, std::string& how) {
    EngineBridge& eb = EngineBridge::Get();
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
    how = gate + std::string("still alive after the damage and BioPawn.Died (") + (called ? "called" : "NOT found") + "; health and shields put back)";
    return false;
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
            if (room.overrode && room.level && eb.IsLiveObject(room.level) && eb.PC()) {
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
        eb.SetAIEnabled(p, true);
    }
    for (APawn* p : m_hidden) if (live(p) && !m_preHidden.count(p)) Hide(p, false);   // v0.21.156: the game's own hidden ones stay so
    m_puppets.clear();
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
    const bool active = settings.enemyAuthority.load() && (eb.InMission() || PortGame::SoloCombatMap()) && eb.WorldSettled() &&
                        PortWorld::Get().SameMapAsHost() && m_firstSnapshotMs > 0 && now - m_firstSnapshotMs > 500.0;
    auto local = BuildLocalIndex();
    m_clientActive = active;
    if (!active) { if (!m_puppets.empty() || !m_hidden.empty()) Unpuppet(local); return; }

    for (auto it = m_remote.begin(); it != m_remote.end();) it = (now - it->second.lastSeenMs > 5000.0) ? m_remote.erase(it) : std::next(it);
    const bool reconcile = now - m_lastReconcileMs >= kReconcileIntervalMs;
    if (reconcile) { m_lastReconcileMs = now; RebindOrphans(local, now); }

    int matched = 0, orphaned = 0;
    std::unordered_set<APawn*> still;
    for (auto& [id, pawn] : local) {
        auto rit = m_remote.find(id);
        const bool hostHasIt = rit != m_remote.end() && now - rit->second.lastSeenMs < 1500.0;
        if (!hostHasIt) {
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
#endif
        ++matched;
        still.insert(pawn);
        if (m_puppets.insert(pawn).second) {
            eb.SetAIEnabled(pawn, false);
            eb.SetMin1Health(pawn, true);
        }
        const bool friendly = PortSquad::Get().Identify(pawn) != 0;
        if (friendly && !r.dead && r.killedLocally) {
            // The host revived this squadmate: bring ours back up too.
            Parms::Resurrect rr{ 1.0f, 0, 0 };
            eb.Call(pawn, "Resurrect", "BioPawn", &rr);
            eb.SetAIEnabled(pawn, false);
            eb.SetMin1Health(pawn, true);
            r.killedLocally = false;
            Log("PortCombat: " + eb.NameWithNumber(pawn) + " is up again on the host: " + (rr.ReturnValue ? "revived here" : "Resurrect refused here"));
        }
#if ME_GAME == 1
        if (!r.dead && !r.hidden) WakeCopy(pawn);   // v0.21.7 (D10)
#endif
        if (r.dead) {
            if (!r.killedLocally && !eb.IsDownOrDead(pawn)) {
                eb.SetMin1Health(pawn, false);
                const float hm = std::max(r.healthMax, 100.0f), sm = std::max(r.shieldsMax, 0.0f);
                std::string how;
                const bool died = KillCopy(pawn, (hm + sm) * 10.0f + 10000.0f, how);   // v0.21.244 (note 4)
                static int s_deadLogs = 0;
                if ((!died || how != "dead now") && s_deadLogs++ < 30)
                    Log("PortCombat: " + eb.NameWithNumber(pawn) + " (host " + std::to_string(id) + ") died on the host: " + how);
            }
            r.killedLocally = true;
            continue;   // corpses ragdoll here
        }
        TransformSample s;
        const bool localRagdoll = Field<uint8_t>(pawn, Actor_Physics) == Physics_RigidBody;
        const bool sampled = !localRagdoll && r.interp.Sample(now, s);
        if (sampled) {
            FRotator rot = eb.Rotation(pawn);
            rot.Yaw = s.yaw;
            eb.ApplyPuppetTransform(pawn, FVector(s.pos[0], s.pos[1], s.pos[2]), rot, FVector(s.vel[0], s.vel[1], s.vel[2]));
        }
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
            }
            const float h = eb.GetHealth(pawn);
            const float sh = eb.GetShields(pawn);
            if (r.haveApplied && h >= 0 && !friendly) {
                const float dh = r.appliedHealth - h;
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
                } else if (dh > kDamageEpsilon || ds > kDamageEpsilon) {
                    DamageReportPacket rep{};
                    rep.playerIndex = NetManager::Get().MySlot();
                    rep.victimNetID = id;
                    rep.healthDamage = std::max(0.0f, dh);
                    rep.shieldDamage = std::max(0.0f, ds);
                    rep.lethal = (h <= 1.01f && dh > 0.0f) ? 1 : 0;
                    NetManager::Get().SendToHost(CH_COMBAT, rep, true);
                    ++m_stats.reportsSent;
                    const std::string sum = TakeReportSum(id, rep.healthDamage, rep.shieldDamage);
                    if (DueLog(id) || rep.lethal) {
                        char line[200];
                        snprintf(line, sizeof(line), "PortCombat: damage report sent: %s (host %u) -%.0f health -%.0f shields%s",
                                 eb.NameWithNumber(pawn).c_str(), id, rep.healthDamage, rep.shieldDamage, rep.lethal ? ", lethal" : "");
                        Log(line + sum);
                        m_reportSums.erase(id);
                    }
                }
            }
            const float targetH = std::max(1.0f, r.health);
            const bool setH = h < 0 || std::fabs(h - targetH) > kDamageEpsilon;
            const bool setS = r.shields >= 0 && (sh < 0 || std::fabs(sh - r.shields) > kDamageEpsilon);
            if (setH) eb.SetHealth(pawn, targetH);
            if (setS) eb.SetShields(pawn, r.shields);
            // v0.20.72 (ME1 QA's 000895: a stand-in geth holds at most 54 health and the host's had 114, so the write clamped to 54
            // and the next tick reported the 60 as damage; four host enemies died of it): the baseline is what the pawn holds after
            // our write, read back, not what we asked for
            const float gotH = setH ? eb.GetHealth(pawn) : h, gotS = setS ? eb.GetShields(pawn) : sh;
            r.appliedHealth = gotH >= 0 ? gotH : targetH;
            r.appliedShields = gotS >= 0 ? gotS : std::max(0.0f, r.shields);
            if ((setH && gotH >= 0 && std::fabs(gotH - targetH) > 1.0f) || (setS && gotS >= 0 && std::fabs(gotS - r.shields) > 1.0f)) {
                static std::unordered_set<const void*> s_clampLogged;   // once per pawn (000898: every 5 s)
                if (s_clampLogged.size() > 512) s_clampLogged.clear();
                if (s_clampLogged.insert(pawn).second) {
                    char line[200];
                    snprintf(line, sizeof(line), " (host %u) holds %.0f health / %.0f shields of the host's %.0f / %.0f (its own maximum); measured from there",
                             id, gotH, gotS, targetH, r.shields);
                    Log("PortCombat: " + eb.NameWithNumber(pawn) + line);
                }
            }
            r.haveApplied = true;
            r.appliedPawn = pawn;
        }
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
    for (auto it = m_puppets.begin(); it != m_puppets.end();) {
        if (still.count(*it)) { ++it; continue; }
        // Still here but not mirrored any more (a player claimed it): its AI and health floor are its own again, unless
        // we control it or PortSquad drives it for another player.
        APawn* p = *it;
        PortSquad& sq = PortSquad::Get();
        if (sq.IsLivePawn(p) && p != sq.PossessedPawn() && !sq.IsPuppet(p)) { eb.SetMin1Health(p, false); eb.SetAIEnabled(p, true); }
        it = m_puppets.erase(it);
    }
    int unmatched = 0;
    for (auto& [id, r] : m_remote) if (!local.count(id) && !r.dead && now - r.lastSeenMs < 1500.0) ++unmatched;
    m_stats.tracked = matched;
    m_stats.orphaned = orphaned;
    m_stats.unmatched = unmatched;
}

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
