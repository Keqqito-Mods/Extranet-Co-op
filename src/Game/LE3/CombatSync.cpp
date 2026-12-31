#include "ClassScan.hpp"
#include "CombatSync.hpp"
#include "CutsceneWatch.hpp"

#include <algorithm>
#include <cmath>
#include <cstring>

#include "Core/Log.hpp"
#include "Network/NetManager.hpp"
#include "Util/Validation.hpp"
#include "EnemyCensus.hpp"
#include "PowerPets.hpp"
#include "ExtraEnemies.hpp"
#include "PuppetFx.hpp"
#include "SquadUpgrade.hpp"
#include "GameState.hpp"
#include "ShieldLayers.hpp"
#include "SquadManager.hpp"
#include "WalkBodies.hpp"
#include "WorldSync.hpp"

namespace ME3Coop {

using namespace Sdk;

namespace {
constexpr double kSnapshotIntervalMs = 100.0;   // 10 Hz
constexpr double kMovesIntervalMs = 45.0;       // v0.21.198 (C1): the moving ones again halfway (a frame may pass before it is due)
constexpr float kMovesMinSpeed = 20.0f;         // the speed from which InterpMeter counts one as moving
constexpr double kReconcileIntervalMs = 100.0;
constexpr double kOrphanGraceMs = 3000.0;
constexpr double kRebindAfterMs = 2000.0;     // v0.7.0: both sides unmatched this long before a proximity rebind
constexpr float kRebindDistance = 500.0f;
constexpr double kRebindNoClassMs = 6000.0;    // v0.21.143: the host never said what it is: position alone after this long
constexpr size_t kHostClassChars = sizeof(EnemyInfoPacket::cls) - 1;   // v0.21.143: the packet cuts longer class names
constexpr double kPowerHoldMs = 4000.0;       // v0.7.0 item 20: how long our damage near a cast target waits for the host
constexpr float kPowerHoldRadius = 500.0f;
constexpr double kAIRestoreDelayMs = 2500.0;
constexpr float kDamageEpsilon = 0.5f;
constexpr float kHitRoom = 2.0f;   // v0.21.182: client: the least health an enemy's copy is kept at (our floor is 1)

bool SameMapName(const std::string& a, const std::string& b) {
    if (a.size() != b.size() || a.empty()) return false;
    for (size_t i = 0; i < a.size(); ++i)
        if (tolower(static_cast<unsigned char>(a[i])) != tolower(static_cast<unsigned char>(b[i]))) return false;
    return true;
}
} // namespace

CombatSync& CombatSync::Get() {
    static CombatSync instance;
    return instance;
}

void CombatSync::Initialize() {
    // v0.17.0 (protocol 430, P3.3): host enemies fired; their copies here replay the shots (cosmetic).
    NetManager::Get().RegisterHandler(PacketType::EnemyFire, [this](uint8_t, const uint8_t* d, size_t) {
        if (!NetManager::Get().IsClient() || !GameState::Get().Settings().showRemoteFiring.load()) return;
        EnemyFirePacket p;
        memcpy(&p, d, sizeof(p));
        if (p.count > kMaxEnemyFire) return;
        // v0.18.17 (WORKLIST_2026-10-25b M9.4, 000300: "host enemy SFXPawn_Liara_0 fired 2 shot(s)" 4 times while the client loaded
        // the host's save): no replays into a world still loading, and none on a squadmate a player plays (its shots come as
        // that player's ShotFired) or on our own; an unclaimed squadmate's shots replay as the host's squadmate's
        EngineBridge& eb = EngineBridge::Get();
        if (!eb.InMission() || !eb.WorldSettled()) return;
        auto index = BuildLocalIndex();
        SquadManager& sm = SquadManager::Get();
        for (uint8_t i = 0; i < p.count; ++i) {
            const EnemyFireEntry& f = p.entries[i];
            if (!std::isfinite(f.hitX) || !std::isfinite(f.hitY) || !std::isfinite(f.hitZ) || !f.shots) continue;
            APawn* pawn = CopyOrStandIn(f.netID, index);
            if (!pawn) continue;
            bool squad = false;
            if (IsFriendly(pawn)) {
                if (pawn == sm.PossessedPawn()) continue;
                const SquadmateID who = sm.IdentifySquadmate(pawn);
                bool claimed = false;
                for (uint8_t s = 1; s < kMaxPlayers; ++s) if (who != SquadmateID::None && sm.ClaimOf(s) == who) claimed = true;
                if (claimed) continue;
                squad = true;
            }
            PuppetFx::Get().QueueEnemyShots(pawn, f.shots, FVector(f.hitX, f.hitY, f.hitZ), squad);
        }
    });
    auto& net = NetManager::Get();
    net.RegisterHandler(PacketType::EnemySnapshotSync, [this](uint8_t, const uint8_t* d, size_t n) {
        if (NetManager::Get().IsClient()) HandleSnapshot(d, n);
    });
    net.RegisterHandler(PacketType::DamageReport, [this](uint8_t slot, const uint8_t* d, size_t) {
        DamageReportPacket p; memcpy(&p, d, sizeof(p));
        if (NetManager::Get().IsHost()) HandleDamageReport(slot, p);
    });
    net.RegisterHandler(PacketType::PowerCastRequest, [this](uint8_t slot, const uint8_t* d, size_t) {
        PowerCastRequestPacket p; memcpy(&p, d, sizeof(p));
        if (NetManager::Get().IsHost()) HandlePowerRequest(slot, p);
    });
    net.RegisterHandler(PacketType::EnemyReaction, [this](uint8_t, const uint8_t* d, size_t) {   // v0.18.6 (T7.5)
        EnemyReactionPacket p; memcpy(&p, d, sizeof(p));
        if (NetManager::Get().IsClient()) HandleEnemyReaction(p);
    });
    net.RegisterHandler(PacketType::WeaponFireState, [this](uint8_t slot, const uint8_t* d, size_t) {
        WeaponFireStatePacket p; memcpy(&p, d, sizeof(p));
        HandleFireState(slot, p);
    });
    net.RegisterHandler(PacketType::PowerListSync, [this](uint8_t, const uint8_t* d, size_t) {
        PowerListPacket p; memcpy(&p, d, sizeof(p));
        if (!NetManager::Get().IsClient() || p.playerIndex != NetManager::Get().MySlot()) return;
        m_myPowers.clear();
        for (uint8_t i = 0; i < p.count && i < kMaxPowersListed; ++i) m_myPowers.push_back(SafeString(p.names[i]));
        Log("CombatSync: host sent " + std::to_string(m_myPowers.size()) + " powers for our companion");
    });
    net.RegisterHandler(PacketType::PowerCastResult, [this](uint8_t, const uint8_t* d, size_t) {
        PowerCastResultPacket p; memcpy(&p, d, sizeof(p));
        if (!NetManager::Get().IsClient() || p.playerIndex != NetManager::Get().MySlot()) return;
        m_lastPowerResult = SafeString(p.powerName) + (p.success ? ": cast" : ": " + SafeString(p.reason));
        OnPowerResult(p);
    });
}

void CombatSync::OnPlayerJoined(uint8_t slot) {
    if (slot < kMaxPlayers) m_sentPowerLists[slot].clear();
}

// ---------------------------------------------------------------------------
// Shared helpers
// ---------------------------------------------------------------------------
// v0.7.0 (roadmap item 19): an enemy from an SFXSeqAct_AIFactory2 is named by its spawner, not by
// its actor name. The actor name's instance number (SFXPawn_Geth_3) follows spawn order on each
// machine, so it mismatched whenever Kismet spawned in a different order. Key: the factory's path,
// the pawn's class, the factory spawn point nearest to where we first see the pawn, and how many
// such pawns we saw before. Placed pawns keep the path hash (their names come from the level).
bool CombatSync::FactoryKey(APawn* pawn, std::string& key) {
    EngineBridge& eb = EngineBridge::Get();
    AController* c = eb.ControllerOf(pawn);
    if (!c || !eb.IsA(c, "BioAiController")) return false;
    UObject* factory = Field<UObject*>(c, BioAiController_SpawnFactory);
    if (!factory || eb.IsPendingKill(factory) || !eb.IsA(factory, "SFXSeqAct_AIFactory2")) return false;
    int point = -1;
    float best = 0;
    const FVector at = eb.Location(pawn);
    auto& points = Field<TArray<AActor*>>(factory, AIFactory2_SpawnPoints);
    for (int i = 0; points.Data && i < std::min(points.Count, 256); ++i) {
        AActor* sp = points.Data[i];
        if (!sp || eb.IsPendingKill(sp)) continue;
        const float d = (eb.Location(sp) - at).Size();
        if (point < 0 || d < best) { point = i; best = d; }
    }
    std::string base = eb.FullPath(factory, 16) + "|" + eb.Name(eb.ClassOf(pawn)) + "|" + std::to_string(point);
    const int n = m_factorySeen[base]++;
    key = base + "#" + std::to_string(n);
    return true;
}

uint32_t CombatSync::NetIdOf(APawn* pawn) {
    auto it = m_idCache.find(pawn);
    if (it != m_idCache.end()) return it->second;
    EngineBridge& eb = EngineBridge::Get();
    std::string key;
    const bool fromFactory = FactoryKey(pawn, key);
    // Not cached while the pawn has no controller yet: the factory link may still appear.
    const bool cache = fromFactory || eb.ControllerOf(pawn) != nullptr;
    if (!fromFactory) key = eb.FullPath(pawn);
    uint32_t id = Fnv1a32(key.c_str());
    if (id == 0) id = 1;
    if (cache) {
        m_idCache.emplace(pawn, id);
        if (fromFactory) ExtraEnemies::Get().OnFactoryPawn(pawn);   // v0.8.0 item 30 (host only; queued)
        if (m_idLog) Log("CombatSync: id " + std::to_string(id) + " = " + key + " (" + eb.NameWithNumber(pawn) + ")");
    }
    return id;
}

void CombatSync::ProbeCopyWatch(const std::string& args) {
    const int sec = std::max(1, std::min(atoi(args.c_str()) > 0 ? atoi(args.c_str()) : 30, 600));
    m_copyWatchUntilMs = EngineBridge::NowMs() + sec * 1000.0;
    m_copyWatchLines = 0;
    m_copyWatch.clear();
    Log("CombatSync: copywatch for " + std::to_string(sec) + " s: our copies' health and shields at every change");
}

void CombatSync::ToggleIdLog() {
    m_idLog = !m_idLog;
    Log(std::string("CombatSync: enemy id log ") + (m_idLog ? "on (one line per new enemy)" : "off"));
    if (!m_idLog) return;
    for (auto& [pawn, id] : m_idCache)
        Log("CombatSync:   known " + std::to_string(id) + " = " + EngineBridge::Get().NameWithNumber(pawn));
}

// Client fallback (v0.7.0): a host enemy without a local pawn and a live local enemy the host doesn't
// have, both for 2 s and within 500 units of each other, are the same spawn under two ids (a spawn
// without a factory, or a different first-seen order). Our pawn takes the host's id.
// v0.21.143 (me3-qa 003746, SPNov's second wave: our Trooper_5 took the id of the host's Centurion_2 192 units away, our own
// Centurion stayed hidden and the host's Trooper got a stand-in; the same on 20 Dec, a Centurion for a Trooper): only the same
// class. The snapshot has no class, so EnemyCensus asks the host after 1 s; with no answer after 6 s the position alone decides.
void CombatSync::RebindOrphans(std::unordered_map<uint32_t, APawn*>& local, double now) {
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
        const bool dead = (Field<uint32_t>(pawn, BioPawn_FlagsE20) & BioPawn_bIsDead) != 0;
        if (hostHasIt || dead || oit == m_orphanSince.end() || now - oit->second < kRebindAfterMs) { ++lit; continue; }
        const FVector at = eb.Location(pawn);
        size_t pick = hostOnly.size();
        float best = kRebindDistance;
        for (size_t i = 0; i < hostOnly.size(); ++i) {
            const RemoteEnemy& r = m_remote[hostOnly[i]];
            const TransformSample* n = r.interp.Newest();
            if (!n) continue;
            const float d = (FVector(n->pos[0], n->pos[1], n->pos[2]) - at).Size();
            if (d >= best) continue;
            const std::string hostCls = EnemyCensus::Get().HostClassOf(hostOnly[i]);
            if (hostCls.empty()) {
                if (now - r.unmatchedSince < kRebindNoClassMs) continue;
            } else if (hostCls != std::string(eb.Name(eb.ClassOf(pawn))).substr(0, kHostClassChars)) {
                if (m_rebindClassLogs < 20 && m_rebindClassLogged.insert(lid ^ (hostOnly[i] * 31u)).second) {
                    ++m_rebindClassLogs;
                    Log("CombatSync: not matching " + eb.NameWithNumber(pawn) + " to host enemy " + std::to_string(hostOnly[i]) + " by position (" +
                        std::to_string(static_cast<int>(d)) + " units): the host's is a " + hostCls);
                }
                continue;
            }
            best = d; pick = i;
        }
        if (pick == hostOnly.size()) { ++lit; continue; }
        const uint32_t hid = hostOnly[pick];
        hostOnly.erase(hostOnly.begin() + static_cast<long>(pick));
        m_idCache[pawn] = hid;
        m_orphanSince.erase(lid);
        m_remote[hid].unmatchedSince = 0;
        ++m_rebinds;
        char line[200];
        snprintf(line, sizeof(line), "CombatSync: matched %s to host enemy %u by position (%.0f units; local id %u had no host match)",
                 eb.NameWithNumber(pawn).c_str(), hid, best, lid);
        Log(line);
        rebound.emplace_back(hid, pawn);
        lit = local.erase(lit);
    }
    for (auto& [hid, pawn] : rebound) local[hid] = pawn;
}

// v0.18.43 (WORKLIST_2026-10-31 H10, the 30 Oct session's Power_Tutorial vent: both clients' SFXSeqAct_AIFactory2_3 ran and
// spawned its 2 troopers, one took a host id, the other stayed "only ours (hidden)" while the host's Trooper_3 got a stand-in
// on the floor): FactoryKey keys a pawn by the spawn point nearest where we first see it, and the factory need not pick the same point on each machine, so one spawner's pawns can get other
// keys here, and RebindOrphans' 500 units don't reach once they have left different vents. A pawn from the same spawner of the
// same class is the same spawn whatever its point.
APawn* CombatSync::OwnOrphanFrom(UObject* spawner, const std::string& cls, const FVector& closeTo, float* dist, uint32_t* ownId) {
    if (!spawner) return nullptr;
    EngineBridge& eb = EngineBridge::Get();
    const double now = EngineBridge::NowMs();
    APawn* best = nullptr;
    float bestD = 0;
    for (auto& [id, pawn] : BuildLocalIndex()) {
        if (HostHas(id) || PowerPets::Get().IsOwnWaiting(pawn)) continue;
        auto oit = m_orphanSince.find(id);
        if (oit == m_orphanSince.end() || now - oit->second < 1000.0) continue;   // a fresh spawn may still match its own id
        if ((Field<uint32_t>(pawn, BioPawn_FlagsE20) & BioPawn_bIsDead) || eb.IsDownOrDead(pawn)) continue;
        if (EnemyCensus::SpawnerOf(pawn) != spawner || eb.Name(eb.ClassOf(pawn)) != cls) continue;
        const float d = (eb.Location(pawn) - closeTo).Size();
        if (!best || d < bestD) { best = pawn; bestD = d; if (ownId) *ownId = id; }
    }
    if (best && dist) *dist = bestD;
    return best;
}

void CombatSync::AdoptOrphan(APawn* pawn, uint32_t hostId) {
    const uint32_t old = NetIdOf(pawn);
    m_idCache[pawn] = hostId;
    m_orphanSince.erase(old);
    auto rit = m_remote.find(hostId);
    if (rit != m_remote.end()) rit->second.unmatchedSince = 0;
    ++m_rebinds;
}

bool CombatSync::DamageLogDue(uint32_t id) {
    const double now = EngineBridge::NowMs();
    double& last = m_dmgLogMs[id];
    if (now - last < 5000.0) return false;
    last = now;
    if (m_dmgLogMs.size() > 512) m_dmgLogMs.clear();
    return true;
}

// v0.21.272 (E659-1): what the game's own target choice asks about an enemy (SFXPowerCustomActionBase.ChooseTargetForPlayer)
static void LogAimedEnemy(EngineBridge& eb, APawn* caster, APawn* enemy, const char* when) {
    static int s_logs = 0;
    UObject* pc = eb.PC();
    if (!caster || !enemy || !pc || !eb.IsLiveObject(enemy) || s_logs >= 80) return;
    ++s_logs;
    auto team = [&](UObject* o) { uint8_t t[4] = { 254, 0, 0, 0 }; return o && eb.Call(o, "GetTeamNum", "Actor", t) ? static_cast<int>(t[0]) : -1; };
    auto ask = [&](UObject* o, const char* fn, const char* cls, void* about) {
        Parms::AskAboutActor a{ about, 0u };
        return std::string(!eb.Call(o, fn, cls, &a) ? "FAILED" : a.ReturnValue ? "yes" : "no");
    };
    auto control = [&](APawn* p) {
        UObject* c = eb.ControllerOf(p);
        if (!c || !eb.IsLiveObject(c)) return std::string("no controller");
        UObject* pri = Field<UObject*>(c, Controller_PlayerReplicationInfo);
        return eb.NameWithNumber(c) + (pri && eb.IsLiveObject(pri) ? "" : " without a PRI");
    };
    std::string flags = "none";
    auto& modules = Field<TArray<UObject*>>(enemy, Actor_Modules);
    for (int i = 0; modules.Data && i < std::min(modules.Count, 64); ++i)
        if (modules.Data[i] && eb.IsA(modules.Data[i], "SFXSelectionModule")) flags = std::to_string(Field<uint32_t>(modules.Data[i], SelectionModule_Flags) & 3u);
    Log(std::string("CombatSync: aimed enemy (") + when + "): " + eb.NameWithNumber(enemy) + " team " + std::to_string(team(enemy)) + " (" + control(enemy) + "), caster " +
        eb.NameWithNumber(caster) + " team " + std::to_string(team(caster)) + " (" + control(caster) + "); hostile " + ask(enemy, "IsHostile", "Pawn", caster) +
        ", valid target " + ask(enemy, "IsValidTargetFor", "Pawn", pc) + ", combat targetable " + ask(pc, "IsCombatTargetable", "BioPlayerController", enemy) +
        ", target flags " + flags + " (1 any, 2 combat)");
}

// v0.21.274 (E659-1, me3-qa 004663): client: a copy of an enemy hostile to the host's Shepard that has no team here (one we spawned joined no squad of
// the level's) gets the enemies' team, so the game counts it as hostile too. A copy with a team keeps it
void CombatSync::CopyTeam(uint32_t id, APawn* pawn, RemoteEnemy& r, double now) {
    if (!r.hostile || r.dead || now < r.teamNextMs) return;
    r.teamNextMs = now + 1000.0;
    EngineBridge& eb = EngineBridge::Get();
    uint8_t t[4] = { 254, 0, 0, 0 };
    if (!eb.Call(pawn, "GetTeamNum", "Actor", t) || t[0] != 255) return;
    UObject* c = eb.ControllerOf(pawn);
    if (!c || !eb.IsLiveObject(c) || !eb.IsA(c, "AIController") || eb.IsA(c, "SFXAI_Henchman")) return;
    Parms::SetTeam st{ 1 };
    const bool called = eb.Call(c, "SetTeam", "AIController", &st);
    uint8_t after[4] = { 254, 0, 0, 0 };
    eb.Call(pawn, "GetTeamNum", "Actor", after);
    static int s_logs = 0;
    if (s_logs++ < 60) Log("CombatSync: our " + eb.NameWithNumber(pawn) + " (host enemy " + std::to_string(id) + ") had no team here, the host's is hostile: team " +
                           std::to_string(static_cast<int>(after[0])) + (!called ? " (SetTeam FAILED)" : after[0] != 1 ? " (not taken)" : ""));
}

// v0.18.0 (P3.2, census "only ours (hidden) 1-2": outlines and health bars of enemies that aren't there): a hidden orphan
// can't be targeted either. The pawn's SFXSelectionModule keeps the flags; the old ones come back when it is shown.
void CombatSync::SetTargetableHere(APawn* pawn, bool on) {
    EngineBridge& eb = EngineBridge::Get();
    auto& modules = Field<TArray<UObject*>>(pawn, Actor_Modules);
    UObject* sel = nullptr;
    for (int i = 0; modules.Data && i < std::min(modules.Count, 64) && !sel; ++i)
        if (modules.Data[i] && eb.IsA(modules.Data[i], "SFXSelectionModule")) sel = modules.Data[i];
    if (!sel) return;
    uint32_t want = SelectionModule_bTargetable | SelectionModule_bCombatTargetable;
    if (!on) {
        m_targetSave[pawn] = Field<uint32_t>(sel, SelectionModule_Flags);
        want = 0;
    } else {
        auto it = m_targetSave.find(pawn);
        if (it == m_targetSave.end()) return;          // we never changed it
        want = it->second;
        m_targetSave.erase(it);
    }
    Parms::SetTargetable t{ (want & SelectionModule_bTargetable) ? 1u : 0u, 0u };
    eb.Call(sel, "SetTargetable", "SFXSelectionModule", &t);
    Parms::SetTargetable c{ (want & SelectionModule_bCombatTargetable) ? 1u : 0u, 0u };
    eb.Call(sel, "SetCombatTargetable", "SFXSelectionModule", &c);
}

bool CombatSync::IsAuthorityPawn(APawn* pawn) {
    EngineBridge& eb = EngineBridge::Get();
    if (!pawn || pawn == eb.PlayerPawn()) return false;
    if (!eb.IsA(pawn, "BioPawn")) return false;
    SquadManager& sm = SquadManager::Get();
    if (!sm.IsPartyPawn(pawn)) return true;
    // v0.4.7. Stage 3 run 7: with two players the second squadmate (Liara) ran its own AI on
    // each machine and wandered on the client. Squadmates nobody controls are the host's: they
    // follow the host's Shepard there, and clients mirror them like enemies.
    if (pawn == sm.PossessedPawn() || !eb.IsA(pawn, "SFXPawn_Henchman")) return false;
    return !sm.IsClaimed(sm.IdentifySquadmate(pawn));
}

bool CombatSync::IsFriendly(APawn* pawn) {
    return pawn && EngineBridge::Get().IsA(pawn, "SFXPawn_Henchman");
}

std::unordered_map<uint32_t, APawn*> CombatSync::BuildLocalIndex() {
    std::unordered_map<uint32_t, APawn*> out;
    std::unordered_map<APawn*, uint32_t> keep;
    for (APawn* p : EngineBridge::Get().CollectPawns()) {
        if (!IsAuthorityPawn(p) || WalkBodies::Get().IsBody(p)) continue;   // v0.21.251: the Shepard copy in London's forward base
        uint32_t id = NetIdOf(p);
        keep.emplace(p, id);
        out.emplace(id, p);
    }
    m_idCache.swap(keep);   // forget pointers that left the world (they may be reused after GC)
    return out;
}

// ---------------------------------------------------------------------------
// Tick
// ---------------------------------------------------------------------------
void CombatSync::Tick() {
    EngineBridge& eb = EngineBridge::Get();
    if (m_hudTraceUntilMs > 0) HudTraceTick(EngineBridge::NowMs());   // v0.18.12 (G2)
    if (eb.WorldEpoch() != m_epoch) {
        m_epoch = eb.WorldEpoch();
        m_enemyShotCount.clear();   // v0.17.0
        m_idCache.clear();
        m_factorySeen.clear();
        m_hudNames.clear();          // v0.18.10 (B2): the old world's pawns
        m_hitMs.clear();
        m_aimPawn = nullptr; m_aimId = 0; m_hudOurs = false; m_hudHandler = nullptr;
        m_rebinds = 0;
        m_ragdollLogs = 0;
        m_casts.clear();
        m_castWatchPawn = nullptr;
        m_remote.clear();
        m_puppets.clear();
        m_hidden.clear();
        m_orphanSince.clear();
        m_aiRestores.clear();
        m_castChecks.clear();
        m_fieldWatches.clear();
        m_reactTrigger.clear();
        m_reactRequestMs.clear();
        m_reactSentMs.clear();
        m_hudPawn = nullptr;
        m_hudId = 0;
        m_latestSnapshotSeq = 0;
        m_firstSnapshotMs = 0;
        m_c1 = InterpMeter{};
        m_c1Ids.clear();
        m_c1SinceMs = 0;
        m_stats = {};
    }
    if (!NetManager::Get().IsActive() || !eb.InGame()) return;
    const double now = EngineBridge::NowMs();
    if (NetManager::Get().IsHost()) HostTick(now); else ClientTick(now);
}

void CombatSync::OnLocalFireInput(bool started, uint8_t fireMode) {
    auto& net = NetManager::Get();
    if (!net.IsActive()) return;
    if (net.IsClient() && !SquadManager::Get().IsPossessing()) return;
    if (m_localFiring == started) return;
    m_localFiring = started;
    WeaponFireStatePacket p{};
    p.playerIndex = net.MySlot();
    p.firing = started ? 1 : 0;
    p.fireMode = fireMode;
    if (net.IsHost()) net.Broadcast(CH_COMBAT, p, true);
    else net.SendToHost(CH_COMBAT, p, true);
}

void CombatSync::HandleFireState(uint8_t slot, const WeaponFireStatePacket& in) {
    WeaponFireStatePacket p = in;
    auto& net = NetManager::Get();
    if (net.IsHost()) {
        if (slot == 0 || slot >= kMaxPlayers) return;
        p.playerIndex = slot;
        net.Broadcast(CH_COMBAT, p, true, slot);
    }
    if (p.playerIndex < kMaxPlayers) m_remoteFiring[p.playerIndex] = p.firing != 0;
}

// ===========================================================================
// Host
// ===========================================================================
void CombatSync::HostTick(double now) {
    EngineBridge& eb = EngineBridge::Get();

    // Re-disable companion AI that we briefly enabled to execute a power order.
    for (auto it = m_aiRestores.begin(); it != m_aiRestores.end();) {
        if (now >= it->atMs) {
            if (it->epoch == eb.WorldEpoch() && SquadManager::Get().IsPuppet(it->pawn)) eb.SetAIEnabled(it->pawn, false);
            it = m_aiRestores.erase(it);
        } else {
            ++it;
        }
    }
    FieldWatchTick(now);   // v0.18.84
    for (auto it = m_castChecks.begin(); it != m_castChecks.end();) {   // v0.18.6 (T7.1)
        if (now < it->atMs) { ++it; continue; }
        if (it->epoch == eb.WorldEpoch() && eb.IsLiveObject(it->pawn) && !eb.IsPendingKill(it->pawn)) {
            const int32_t trigger = Field<int32_t>(reinterpret_cast<const uint8_t*>(it->pawn) + BioPawn_ReplicatedCustomActionInfo, RCA_TriggerCounter);
            if (trigger == it->trigger && Field<int32_t>(it->pawn, BioPawn_CurrentCustomAction) != BioPawn_CustomActionPower)
                Log("CombatSync: " + it->what + " started no cast (custom action 132) on " + eb.NameWithNumber(it->pawn) + " within 1 s");
        }
        it = m_castChecks.erase(it);
    }

    if (eb.WorldEpoch() != m_scaleEpoch) {
        m_scaleEpoch = eb.WorldEpoch();
        m_scaledEnemies.clear();
        m_aiHaveBase = m_aiHaveWritten = false;
        m_scaleLogs = 0;
    }
    ApplyDamageScale();

    if (NetManager::Get().ConnectedClientCount() == 0) return;
    if (now - m_lastPowerListMs > 3000.0) { m_lastPowerListMs = now; SendPowerLists(false); }
    if (eb.InMission() && now - m_lastSnapshotMs >= kSnapshotIntervalMs) {
        m_lastSnapshotMs = m_lastMovesMs = now;
        SendSnapshot(now);
    } else if (eb.InMission() && now - m_lastMovesMs >= kMovesIntervalMs) {
        m_lastMovesMs = now;
        SendMoves(now);
    }
}

// v0.6.0 (roadmap stage 1 item 11), host only, setting "Scale enemies" (off by default).
// Health: the first time the host indexes a hostile enemy, its max health becomes max x health% (the
// damage module's own InitializeMaxHealth), keeping its current health ratio. Clients get health and
// max from the snapshots. Enemies indexed while the setting was off keep their values.
void CombatSync::ScaleEnemyHealth(APawn* pawn) {
    const auto& c = GameState::Get().Settings();
    if (!c.enemyScaling.load() || !pawn || m_scaledEnemies.count(pawn)) return;
    m_scaledEnemies.insert(pawn);                 // once per pawn, scaled or not
    EngineBridge& eb = EngineBridge::Get();
    const float mult = c.enemyHealthPct.load() / 100.0f;
    if (IsFriendly(pawn) || PowerPets::IsSquadPet(pawn) || eb.IsDead(pawn) || mult <= 0.0f || std::fabs(mult - 1.0f) < 0.01f) return;
    const float maxH = eb.GetMaxHealth(pawn), cur = eb.GetHealth(pawn);
    if (maxH <= 0.0f || cur <= 0.0f) return;
    const float ratio = std::min(1.0f, cur / maxH);
    if (!eb.SetMaxHealth(pawn, maxH * mult)) return;
    const float newMax = eb.GetMaxHealth(pawn);
    if (ratio < 0.999f) eb.SetHealth(pawn, std::max(1.0f, newMax * ratio));
    if (m_scaleLogs++ < 12) {
        char line[192];
        snprintf(line, sizeof(line), "CombatSync: scaled %s max health %.0f -> %.0f (x%.2f)",
                 eb.NameWithNumber(pawn).c_str(), maxH, newMax, mult);
        Log(line);
    }
}

// Damage to players: SFXDifficultyHandler.OutAIDamageScale is the difficulty BONUS on damage dealt by
// any non-player, non-henchman pawn: SFXDamageType uses DifficultyBonus = 1 + it (BioDifficulty ranges:
// Narrative -0.9..-0.8, Normal -0.25..0.25, Insanity 1.25..1.5; it can be negative). We scale the
// factor: bonus' = (1 + bonus) x damage% - 1. (Cowork single-PC run of v0.6.0: multiplying the bonus
// itself turned 0.04 into 0.05, i.e. no real change, and would have lowered damage on easy levels.)
// The handler recomputes it on Update() (difficulty changes), so a value we didn't write is the game's.
// v0.21.204 (me3-qa 004204, 004222, 004229, 004304: EDI stood 2170 units off here for 8 to 60 s after the clone mission's crawl): the
// host's game leaves her at z -42 in the tunnel's end, 33 units into the floor (its floor holds pawns at -9). SetLocation fits the
// cylinder at the new spot, so ours was refused every frame and stayed at the tunnel's start until the host's moved. Players' copies
// have had this since v0.21.92 (SquadManager::PuppetMoveRefused). Here: first a little above the spot with the collision on, so ours
// stands on the floor; then the exact spot with world collision off for the move, then with actor collision off too.
// v0.21.212 (me3-qa 004408): our copy of an enemy, or of a squadmate nobody plays, crouches and stands as the host's does (the game's own way, as
// SquadManager::PuppetCrouch). Until then it stood: 33 units too high behind low cover, and a client's shots were measured on that body.
void CombatSync::CopyCrouch(uint32_t id, APawn* pawn, RemoteEnemy& r, double now) {
    EngineBridge& eb = EngineBridge::Get();
    const bool have = (Field<uint32_t>(pawn, Pawn_Flags574) & Pawn_bIsCrouched) != 0;
    if (have == r.crouched || r.dead || r.ragdoll || r.hidden || !eb.IsA(pawn, "BioPawn") || eb.IsDownOrDead(pawn) ||
        Field<int32_t>(pawn, BioPawn_CurrentCustomAction) != 0 || CutsceneWatch::Get().PlayingHolding(pawn)) { r.crouchOffMs = 0; return; }
    if (r.crouchOffMs <= 0) { r.crouchOffMs = now; return; }
    if (now - r.crouchOffMs < 100.0 || now < r.crouchTryMs) return;
    const float before = eb.Location(pawn).Z;
    Parms::BoolParm p{ r.crouched ? 1u : 0u };
    eb.Call(pawn, "ShouldCrouch", "Pawn", &p);
    eb.Call(pawn, "SetCrouchStateInstantly", "BioPawn", &p);
    const bool ok = ((Field<uint32_t>(pawn, Pawn_Flags574) & Pawn_bIsCrouched) != 0) == r.crouched;
    r.crouchTryMs = now + (ok ? 250.0 : 2000.0);   // refused: no room to stand, or a kind of pawn that can't crouch
    if (m_copyCrouchLogs++ < 300) {   // v0.21.213: 30 were used up before the sample that mattered (004413)
        char line[220];
        snprintf(line, sizeof(line), "CombatSync: our %s (host pawn %u) %s as the host's: %s, height %.0f -> %.0f", eb.NameWithNumber(pawn).c_str(), id,
                 r.crouched ? "crouches" : "stands up", ok ? "OK" : "REFUSED", before, eb.Location(pawn).Z);
        Log(line);
    }
}

void CombatSync::CopyMoveRefused(uint32_t id, APawn* pawn, RemoteEnemy& r, const FVector& want, bool moved, double now) {
    EngineBridge& eb = EngineBridge::Get();
    const FVector at = eb.Location(pawn);
    const float off = (want - at).Size();
    if (moved || off < 100.0f || r.dead || r.ragdoll || r.hidden || CutsceneWatch::Get().PlayingHolding(pawn)) { r.refusedSinceMs = 0; return; }
    if (r.refusedSinceMs == 0) { r.refusedSinceMs = now; return; }
    const double held = now - r.refusedSinceMs;
    if (held < 1000.0) return;
    r.refusedSinceMs = 0;
    auto put = [&](float up) {
        Parms::SetLocation loc{ { want.X, want.Y, want.Z + up }, 0, 0 };
        eb.Call(pawn, "SetLocation", "Actor", &loc);
        return loc.ReturnValue != 0;
    };
    std::string how;
    for (float up : { 20.0f, 40.0f, 60.0f })
        if (put(up)) { how = "put " + std::to_string(static_cast<int>(up)) + " units above it"; break; }
    if (how.empty()) {
        uint32_t& flags = Field<uint32_t>(pawn, Actor_Flags260);
        const uint32_t before = flags;
        flags &= ~Actor_bCollideWorld;
        if (put(0.0f)) how = "put there with world collision off for the move";
        else {
            flags &= ~Actor_bCollideActors;
            how = put(0.0f) ? "put there with world and actor collision off for the move" : "still REFUSED";
        }
        flags = (flags & ~(Actor_bCollideWorld | Actor_bCollideActors)) | (before & (Actor_bCollideWorld | Actor_bCollideActors));
    }
    if (m_refusedLogs++ < 40) {
        const FVector got = eb.Location(pawn);
        char buf[260];
        snprintf(buf, sizeof(buf), " (host pawn %u) was refused the host's spot (%.0f, %.0f, %.0f) for %.1f s, %.0f units off; now at (%.0f, %.0f, %.0f): ",
                 id, want.X, want.Y, want.Z, held / 1000.0, off, got.X, got.Y, got.Z);
        Log("CombatSync: our " + eb.NameWithNumber(pawn) + buf + how);
    }
}

// v0.18.8b (WORKLIST_2026-10-22c C1: "enemies do not make reaction noises or flinch, no hit marker"; one hit reaction
// in 45 minutes, since troopers' flinches aren't custom actions the host can send): when the host's numbers for an enemy
// drop, our copy plays the game's own hit, BioPawn/SFXPawn.PlayHit with no damage: the weapon reaction (our copy is
// authority here), pain vocalisation and voice, the wound. Every client, the one whose shot it was included (its hit
// comes back in the host's numbers); at most every 0.3 s per enemy.
void CombatSync::PlayHostHit(APawn* pawn, RemoteEnemy& r, double now) {
    EngineBridge& eb = EngineBridge::Get();
    const float sh = std::max(0.0f, r.shields);
    if (r.fxHealth < 0) { r.fxHealth = r.health; r.fxShields = sh; return; }
    const float dh = r.fxHealth - r.health, ds = r.fxShields - sh;
    if (dh <= 1.0f && ds <= 1.0f) {                       // no hit: follow regeneration up
        r.fxHealth = std::max(r.fxHealth, r.health);
        r.fxShields = std::max(r.fxShields, sh);
        return;
    }
    if (now - r.hitFxMs < 300.0) return;
    r.hitFxMs = now;
    r.fxHealth = r.health;
    r.fxShields = sh;
    if (eb.IsDownOrDead(pawn) || !eb.IsA(pawn, "SFXPawn") || Field<uint8_t>(pawn, Actor_Physics) == Physics_RigidBody) return;
    static UObject* s_dmg = nullptr;
    if (!s_dmg) s_dmg = eb.FindClass("SFXDamageType_Weapon");
    UObject* pc = eb.PC();
    if (!s_dmg || !pc) return;
    const FVector at = eb.Location(pawn);
    FVector from = at;
    if (APawn* shooter = SquadManager::Get().PossessedPawn() ? SquadManager::Get().PossessedPawn() : eb.PlayerPawn()) from = eb.Location(shooter);
    FVector dir = at - from;
    const float len = dir.Size();
    if (len > 1.0f) { dir.X /= len; dir.Y /= len; dir.Z /= len; }
    Parms::PlayHit p{};
    p.Damage = std::max(dh, ds);
    p.instigatedBy = pc;
    p.HitLocation = { at.X, at.Y, at.Z + 40.0f };
    p.DamageType = s_dmg;
    p.Momentum = { dir.X * 100.0f, dir.Y * 100.0f, dir.Z * 100.0f };
    const bool ok = eb.Call(pawn, "PlayHit", "SFXPawn", &p);
    if (m_hitFxLogs++ < 20)
        Log("CombatSync: " + eb.NameWithNumber(pawn) + " was hit on the host (-" + std::to_string(static_cast<int>(dh > 0 ? dh : 0)) + " health, -" +
            std::to_string(static_cast<int>(ds > 0 ? ds : 0)) + " shields): played its hit here: " + (ok ? "PlayHit OK" : "PlayHit not found"));
}

void CombatSync::ApplyDamageScale() {
    EngineBridge& eb = EngineBridge::Get();
    const auto& c = GameState::Get().Settings();
    float cur = 0.0f;
    if (!eb.GetAIDamageScale(cur)) return;
    if (!m_aiHaveWritten || std::fabs(cur - m_aiScaleWritten) > 1e-4f) { m_aiScaleBase = cur; m_aiHaveBase = true; }
    const bool on = c.enemyScaling.load() && NetManager::Get().ConnectedClientCount() > 0;
    const float target = on ? (1.0f + m_aiScaleBase) * (c.enemyDamagePct.load() / 100.0f) - 1.0f : m_aiScaleBase;
    if (std::fabs(cur - target) < 1e-4f) { m_aiScaleWritten = cur; m_aiHaveWritten = true; return; }
    if (!eb.SetAIDamageScale(target)) return;
    m_aiScaleWritten = target;
    m_aiHaveWritten = true;
    char line[192];
    snprintf(line, sizeof(line), "CombatSync: enemy damage factor x%.2f -> x%.2f (bonus %.2f -> %.2f, %s)",
             1.0f + cur, 1.0f + target, cur, target, on ? "scaling on" : "game value");
    Log(line);
}

void CombatSync::RestoreDamageScale() {
    EngineBridge& eb = EngineBridge::Get();
    if (!m_aiHaveWritten || !m_aiHaveBase || m_scaleEpoch != eb.WorldEpoch()) return;
    float cur = 0.0f;
    if (eb.GetAIDamageScale(cur) && std::fabs(cur - m_aiScaleBase) > 1e-4f && eb.SetAIDamageScale(m_aiScaleBase)) {
        char line[128];
        snprintf(line, sizeof(line), "CombatSync: enemy damage factor back to x%.2f (session ended)", 1.0f + m_aiScaleBase);
        Log(line);
    }
    m_aiHaveWritten = false;
}

// v0.21.152 (003815: a drop pod's three enemies stayed hidden on the host for the rest of the run). The game hides a spawned enemy and
// shows it when its AI runs the entrance command (SFXGame.txt BioPawn.PlaySpawnEntrance, SFXAICmd_CustomAction): log what its AI does.
void CombatSync::WatchHostHidden(uint32_t id, APawn* pawn, bool hidden) {
    EngineBridge& eb = EngineBridge::Get();
    const double now = EngineBridge::NowMs();
    if (m_hostHiddenEpoch != eb.WorldEpoch()) { m_hostHiddenEpoch = eb.WorldEpoch(); m_hostHidden.clear(); m_hostHiddenLogs = 0; }
    auto it = m_hostHidden.find(id);
    if (!hidden) {
        if (it == m_hostHidden.end()) return;
        if (it->second.logged) Log("CombatSync: our enemy " + eb.NameWithNumber(pawn) + " (" + std::to_string(id) + ") is no longer hidden, after " +
                                   std::to_string(static_cast<int>((now - it->second.sinceMs) / 1000.0)) + " s");
        m_hostHidden.erase(it);
        return;
    }
    if (it == m_hostHidden.end()) { m_hostHidden[id] = HiddenHere{ now, false }; return; }
    if (it->second.logged || now - it->second.sinceMs < 5000.0 || m_hostHiddenLogs >= 20) return;
    it->second.logged = true;
    ++m_hostHiddenLogs;
    std::string ai = "no controller";
    AController* c = eb.ControllerOf(pawn);
    if (c && eb.IsA(c, "SFXAI_NativeBase")) {
        char fl[32];
        snprintf(fl, sizeof(fl), "0x%X", static_cast<unsigned>(Field<int32_t>(c, SFXAINative_EnabledFlags)));
        ai = std::string(eb.Name(eb.ClassOf(c))) + ", off flags " + fl + ", commands";
        UObject* cmd = Field<UObject*>(c, GameAIController_CommandList);
        if (!cmd) ai += " none";
        for (int k = 0; cmd && k < 6 && IsValidReadPtr(cmd, GameAICommand_ChildCommand + 8); ++k) {
            ai += std::string(k ? " > " : " ") + eb.Name(eb.ClassOf(cmd));
            cmd = Field<UObject*>(cmd, GameAICommand_ChildCommand);
        }
        if (UObject* f = Field<UObject*>(c, BioAiController_SpawnFactory)) ai += ", from " + eb.FullPath(f);
    } else if (c) {
        ai = std::string(eb.Name(eb.ClassOf(c)));
    }
    const FVector l = eb.Location(pawn);
    char at[80];
    snprintf(at, sizeof(at), " at (%.0f, %.0f, %.0f)", l.X, l.Y, l.Z);
    Log("CombatSync: our enemy " + eb.NameWithNumber(pawn) + " (" + std::to_string(id) + ")" + at + " has been hidden here for 5 s: custom action " +
        std::to_string(Field<int32_t>(pawn, BioPawn_CurrentCustomAction)) + ", AI " + ai);
}

void CombatSync::SendSnapshot(double now) {
    EngineBridge& eb = EngineBridge::Get();
    auto index = BuildLocalIndex();
    std::vector<EnemySnapshotEntry> entries;
    entries.reserve(index.size());
    EnemyFirePacket fire{};   // v0.17.0 (P3.3): shots since the last snapshot
    for (auto& [id, pawn] : index) {
        {
            const int32_t sc = Field<int32_t>(pawn, Pawn_ShotCount);
            auto it = m_enemyShotCount.find(id);
            if (it != m_enemyShotCount.end() && sc > it->second && sc - it->second < 1000 && fire.count < kMaxEnemyFire) {
                EnemyFireEntry& f = fire.entries[fire.count++];
                f.netID = id;
                f.shots = static_cast<uint8_t>(std::min(sc - it->second, 32));
                const FVector hit = Field<FVector>(pawn, Pawn_FlashLocation);
                f.hitX = hit.X; f.hitY = hit.Y; f.hitZ = hit.Z;
                if (!IsFriendly(pawn) && NetManager::Get().ConnectedClientCount() > 0) PuppetFx::Get().NoteShotEnd(PuppetFx::EnemySent, pawn, hit);   // v0.21.206
            }
            m_enemyShotCount[id] = sc;
        }
        // v0.18.6 (T7.5): a damage reaction (flinch, stagger) that started since the last snapshot goes to the clients
        if (!IsFriendly(pawn) && !PowerPets::IsSquadPet(pawn) && eb.IsA(pawn, "BioPawn")) {   // v0.18.27: no pet reactions
            const uint8_t* rca = reinterpret_cast<const uint8_t*>(pawn) + BioPawn_ReplicatedCustomActionInfo;
            const int32_t trigger = *reinterpret_cast<const int32_t*>(rca + RCA_TriggerCounter);
            auto rt = m_reactTrigger.find(id);
            const bool fresh = rt != m_reactTrigger.end() && rt->second != trigger;
            m_reactTrigger[id] = trigger;
            const int32_t action = *reinterpret_cast<const int32_t*>(rca + RCA_CustomActionType);
            if (fresh && action > 0 && action < 256 && action != BioPawn_CustomActionPower && now - m_reactSentMs[id] > 150.0) {
                Parms::GetCurrentCustomAction g{};
                if (eb.Call(pawn, "GetCurrentCustomAction", "BioPawn", &g) && g.ReturnValue && g.pAction &&
                    eb.IsA(static_cast<UObject*>(g.pAction), "SFXCustomAction_DamageReaction")) {
                    m_reactSentMs[id] = now;
                    // v0.21.121 (003477: host "StaggerImpactII, custom action 133", the client's copy slot 133 = TrooperMelee): the
                    // replicated type isn't always the reaction that plays. The slot of the playing action's class in this pawn's
                    // CustomActionClasses (fixed per pawn class, so the copy's table matches); the replicated type only if not found.
                    UObject* playing = eb.ClassOf(static_cast<UObject*>(g.pAction));
                    int slot = -1;
                    auto& table = Field<TArray<UObject*>>(pawn, BioPawn_CustomActionClasses);
                    for (int k = 0; table.Data && k < std::min(table.Count, 256); ++k)
                        if (table.Data[k] == playing) { slot = k; break; }
                    const int sent = slot > 0 ? slot : action;
                    EnemyReactionPacket r{};
                    r.netID = id;
                    r.action = static_cast<uint8_t>(sent);
                    NetManager::Get().Broadcast(CH_COMBAT, r, false);
                    if (m_reactLogs++ < 15) Log("CombatSync: " + eb.NameWithNumber(pawn) + " (host enemy " + std::to_string(id) + ") reacts to a hit (" +
                                                eb.Name(playing) + ", custom action " + std::to_string(sent) +
                                                (sent != action ? " (replicated type " + std::to_string(action) + ")" : std::string()) +
                                                (slot < 0 ? " (not in its table)" : std::string()) + "); told the clients");
                }
            }
        }
        ScaleEnemyHealth(pawn);
        EnemySnapshotEntry e{};
        e.netID = id;
        FVector l = eb.Location(pawn), v = eb.Velocity(pawn);
        e.posX = l.X; e.posY = l.Y; e.posZ = l.Z;
        e.velX = v.X; e.velY = v.Y; e.velZ = v.Z;
        e.yaw = eb.Rotation(pawn).Yaw;
        e.health = eb.GetHealth(pawn);
        e.healthMax = eb.GetMaxHealth(pawn);
        e.shields = eb.GetShields(pawn);
        e.shieldsMax = eb.GetMaxShields(pawn);
        // v0.18.84 (6 Nov session, problem 4: after the Mars cafeteria's decompression the host counted 0 live enemies at 21:46:03,
        // the client still matched 4, and the trooper our Singularity held stayed in the air): an enemy the story takes out has
        // no health left (Pawn.IsDead) before bIsDead is set, if ever; the census already counted that as dead, the snapshot
        // didn't, so the clients' copies stayed alive on their 1-health floor
        if (eb.IsDead(pawn) || eb.IsDownOrDead(pawn)) e.flags |= EnemyFlags::Dead;
        if (Field<uint8_t>(pawn, Actor_Physics) == Physics_RigidBody) e.flags |= EnemyFlags::Ragdoll;   // v0.7.0 item 20
        if (Field<uint32_t>(pawn, Actor_Flags25C) & Actor_bHidden) e.flags |= EnemyFlags::Hidden;       // v0.21.139 (003650)
        if (Field<uint32_t>(pawn, Pawn_Flags574) & Pawn_bIsCrouched) e.flags |= kEnemyCrouched;         // v0.21.212 (004408)
        if (APawn* shepard = eb.PlayerPawn(); shepard && !(e.flags & EnemyFlags::Dead)) {                // v0.21.274 (E659-1)
            Parms::AskAboutActor ask{ shepard, 0u };
            if (eb.Call(pawn, "IsHostile", "Pawn", &ask) && ask.ReturnValue) e.flags |= EnemyFlags::Hostile;
        }
        WatchHostHidden(id, pawn, (e.flags & EnemyFlags::Hidden) && !(e.flags & EnemyFlags::Dead));     // v0.21.152
        entries.push_back(e);
    }
    m_stats.tracked = static_cast<int>(entries.size());
    m_sentEntries.clear();
    for (const EnemySnapshotEntry& e : entries) m_sentEntries[e.netID] = e;
    SendEntries(entries, now);
    if (fire.count) NetManager::Get().Broadcast(CH_COMBAT, fire, false);   // v0.17.0 (P3.3)
}

// v0.21.198 (C1; me3-qa 004270, no netsim: snapshots 110 ms apart against a shown delay of 100 ms, so a tenth of the frames showed an
// enemy past its newest place): halfway between two snapshots the moving enemies' places go out again, in the same packet. Health,
// shields and flags are the last snapshot's (no script calls here); a client takes each enemy by itself, so the others may be missing.
void CombatSync::SendMoves(double now) {
    if (m_sentEntries.empty()) return;
    EngineBridge& eb = EngineBridge::Get();
    const auto moving = [](const EnemySnapshotEntry& e) {
        return e.velX * e.velX + e.velY * e.velY + e.velZ * e.velZ >= kMovesMinSpeed * kMovesMinSpeed;
    };
    std::vector<EnemySnapshotEntry> entries;
    for (auto& [id, pawn] : BuildLocalIndex()) {
        auto it = m_sentEntries.find(id);
        if (it == m_sentEntries.end() || (it->second.flags & (EnemyFlags::Dead | EnemyFlags::Ragdoll | EnemyFlags::Hidden))) continue;
        if (Field<uint8_t>(pawn, Actor_Physics) == Physics_RigidBody) continue;   // the next snapshot tells it
        EnemySnapshotEntry& e = it->second;
        const bool wasMoving = moving(e);   // one that just stopped goes out once more
        const FVector l = eb.Location(pawn), v = eb.Velocity(pawn);
        e.posX = l.X; e.posY = l.Y; e.posZ = l.Z;
        e.velX = v.X; e.velY = v.Y; e.velZ = v.Z;
        e.yaw = eb.Rotation(pawn).Yaw;
        if (wasMoving || moving(e)) entries.push_back(e);
    }
    if (!entries.empty()) SendEntries(entries, now);
}

void CombatSync::SendEntries(const std::vector<EnemySnapshotEntry>& entries, double now) {
    const uint32_t seq = ++m_snapshotSeq;
    const size_t chunks = std::max<size_t>(1, (entries.size() + kMaxEnemiesPerPacket - 1) / kMaxEnemiesPerPacket);
    for (size_t c = 0; c < chunks; ++c) {
        size_t off = c * kMaxEnemiesPerPacket;
        size_t n = entries.empty() ? 0 : std::min<size_t>(kMaxEnemiesPerPacket, entries.size() - off);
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

APawn* CombatSync::CopyOrStandIn(uint32_t id, const std::unordered_map<uint32_t, APawn*>& index) {
    auto it = index.find(id);
    if (it != index.end()) return it->second;
    return EnemyCensus::Get().StandInFor(id);
}

std::vector<std::string> CombatSync::PowersOf(APawn* pawn, std::vector<FNameRaw>* names) {
    std::vector<std::string> out;
    if (!pawn) return out;
    EngineBridge& eb = EngineBridge::Get();
    UObject* mgr = Field<UObject*>(pawn, BioPawn_PowerManager);
    if (!mgr) return out;
    auto& powers = Field<TArray<UObject*>>(mgr, PowerManager_Powers);
    for (int i = 0; powers.Data && i < powers.Count && i < 16; ++i) {
        UObject* action = powers.Data[i];
        if (!action) continue;
        FNameRaw n = Field<FNameRaw>(action, PowerAction_PowerName);
        std::string s = eb.FNameToString(n);
        if (s.empty() || s == "None") continue;
        out.push_back(s);
        if (names) names->push_back(n);
    }
    return out;
}

void CombatSync::SendPowerLists(bool force) {
    for (uint8_t s = 1; s < kMaxPlayers; ++s) {
        if (!NetManager::Get().IsSlotReady(s)) continue;
        APawn* comp = SquadManager::Get().FindCompanion(SquadManager::Get().ClaimOf(s));
        std::vector<std::string> list = UsablePowersOf(comp);
        if (!force && list == m_sentPowerLists[s]) continue;
        m_sentPowerLists[s] = list;
        PowerListPacket p{};
        p.playerIndex = s;
        for (const auto& name : list) {
            if (p.count >= kMaxPowersListed) break;
            CopyToField(p.names[p.count++], name);
        }
        NetManager::Get().SendToSlot(s, CH_COMBAT, p, true);
    }
}

// v0.21.174 (me3-qa 004063; ME2's v0.19.94): a co-op player's hit is written into the shield and health fields here, so the
// SFXShield_Base.ApplyDamage (SFXGame.txt #46736) that restarts the refill delay never ran. Below MaxEnemyShieldRecharge (30% for that
// Centurion) the shield's Tick refilled it between two shots: a burst of 7 hits of 13 took 36 instead of 91. Restarted the game's way, on
// every shield and for a hit on health too, as SFXInventoryManager.ProcessDamage does. Returns the longest delay now running, -1 none.
static float RestartShieldRefillDelay(EngineBridge& eb, APawn* victim) {
    float longest = -1.0f;
    for (UObject* shield : ShieldLayers(eb, victim))
        if (eb.Call(shield, "ResetShieldRegenTimer", "SFXShield_Base", nullptr)) longest = std::max(longest, Field<float>(shield, Shield_RegenTimer));
    return longest;
}

void CombatSync::HandleDamageReport(uint8_t slot, const DamageReportPacket& p) {
    if (slot == 0 || slot >= kMaxPlayers) return;
    if (!std::isfinite(p.healthDamage) || !std::isfinite(p.shieldDamage)) return;
    EngineBridge& eb = EngineBridge::Get();
    auto index = BuildLocalIndex();
    auto it = index.find(p.victimNetID);
    const std::string who = "Player " + std::to_string(slot + 1);
    if (it == index.end()) {   // v0.18.0 (P3.3)
        if (DamageLogDue(p.victimNetID)) Log("CombatSync: damage report from " + who + " for enemy " + std::to_string(p.victimNetID) + " dropped: no such enemy here");
        return;
    }
    APawn* victim = it->second;
    if (eb.IsDead(victim)) {
        if (DamageLogDue(p.victimNetID)) Log("CombatSync: damage report from " + who + " for " + eb.NameWithNumber(victim) + " dropped: dead here");
        return;
    }

    const float h = eb.GetHealth(victim), hMax = eb.GetMaxHealth(victim);
    const float s = eb.GetShields(victim), sMax = eb.GetMaxShields(victim);
    if (h < 0) return;
    // Clamp to what is physically possible for this target (limits abuse and double-counting).
    const float dh = std::clamp(p.healthDamage, 0.0f, std::max(hMax, 1.0f) * 1.5f);
    const float ds = std::clamp(p.shieldDamage, 0.0f, std::max(sMax, 0.0f) * 1.5f);
    APawn* instigator = SquadManager::Get().FindCompanion(SquadManager::Get().ClaimOf(slot));

    // v0.21.182: an enemy the game itself holds at 1 health (none of ours is floored on the host) and that is there already can't be
    // killed by a hit; a client's copy has room for hits now, so its reports go on. They count on the shields only, as before.
    const bool held = h <= 1.01f && eb.IsA(victim, "BioPawn") && (Field<uint32_t>(victim, BioPawn_FlagsE1C) & BioPawn_bMin1Health);
    const float newH = held ? h : h - dh;
    const bool kill = !held && (p.lethal || newH <= kDamageEpsilon);
    float refillDelay = -1.0f;
    if (kill) {
        // Kill through the normal damage path so XP, Kismet death events and reactions fire.
        eb.ApplyDamage(victim, h + std::max(s, 0.0f) + 1000.0f, instigator);
    } else {
        if (ds > 0 && s >= 0) eb.SetShields(victim, std::max(0.0f, s - ds));
        if (dh > 0 && !held) eb.SetHealth(victim, newH);
        if (dh + ds > 0) refillDelay = RestartShieldRefillDelay(eb, victim);   // v0.21.174
        // v0.18.6 (WORKLIST_2026-10-21 T7.5, d14): health set directly plays no hit reaction; the enemy reacts the game's
        // way (BioPawn.RequestReaction: light, or the shield breach when its shields just broke), at most every 0.6 s, and
        // the reaction reaches every client with the next snapshot (EnemyReaction).
        double& last = m_reactRequestMs[victim];
        const double nowMs = EngineBridge::NowMs();
        if (nowMs - last > 600.0 && eb.IsA(victim, "BioPawn") && Field<int32_t>(victim, BioPawn_CurrentCustomAction) == 0) {
            last = nowMs;
            Parms::RequestReaction rr{};
            rr.ReactionType = (ds > 0 && s > 0 && s - ds <= 0.0f) ? Parms::kReactionShieldBreach : Parms::kReactionLight;
            rr.instigatedBy = instigator ? eb.ControllerOf(instigator) : nullptr;
            eb.Call(victim, "RequestReaction", "BioPawn", &rr);
            if (m_reactLogs < 15 && rr.ReturnValue) { ++m_reactLogs; Log("CombatSync: " + eb.NameWithNumber(victim) + " reacts to " + who + "'s hit (" + (rr.ReactionType == Parms::kReactionShieldBreach ? "shield breach" : "light") + ")"); }
        }
    }
    ++m_stats.reportsApplied;
    static int s_killLogs = 0;   // v0.21.182: a kill is logged past the per-enemy pause too
    if (DamageLogDue(p.victimNetID) || (kill && s_killLogs++ < 200)) {   // v0.18.0 (P3.3)
        char line[220];
        snprintf(line, sizeof(line), "CombatSync: damage report from %s applied to %s: -%.0f health -%.0f shields (was %.0f/%.0f)%s",
                 who.c_str(), eb.NameWithNumber(victim).c_str(), dh, ds, h, s, kill ? ", killed" : held ? ", the game holds it at 1 health" : "");
        if (refillDelay >= 0.0f) {
            char more[64];
            snprintf(more, sizeof(more), ", its shield refills in %.1f s at the soonest", refillDelay);
            Log(std::string(line) + more);
        } else Log(line);
    }
}

void CombatSync::FieldWatchTick(double now) {
    EngineBridge& eb = EngineBridge::Get();
    for (auto it = m_fieldWatches.begin(); it != m_fieldWatches.end();) {
        FieldWatch& w = *it;
        if (w.epoch != eb.WorldEpoch() || !eb.IsLiveObject(w.power) || eb.IsPendingKill(w.power) || !eb.IsA(w.power, "SFXPowerCustomAction_Singularity")) {
            it = m_fieldWatches.erase(it);
            continue;
        }
        const int32_t offT = eb.PropertyOffset(eb.ClassOf(w.power), "m_fSingularityTimer");
        const int32_t offL = eb.PropertyOffset(eb.ClassOf(w.power), "m_vSingularityLocation");
        if (offT <= 0) { Log("CombatSync: " + w.what + ": m_fSingularityTimer not found; field not watched"); it = m_fieldWatches.erase(it); continue; }
        const float t = Field<float>(w.power, offT);
        if (t != w.last) {
            if (!w.started && (t < w.t0 - 0.001f || (w.t0 <= 0.001f && t > 0.0f))) w.started = true;
            w.last = t;
            w.lastChangeMs = now;
        }
        const bool ended = w.started && now - w.lastChangeMs > 400.0;
        const bool never = !w.started && now - (w.untilMs - 30000.0) > 4000.0;
        if (!ended && !never && now < w.untilMs) { ++it; continue; }
        std::string where;
        if (offL > 0) {
            const FVector at = Field<FVector>(w.power, offL);
            char b[200];
            APawn* me = eb.PlayerPawn();
            const FVector m = me ? eb.Location(me) : FVector();
            const float d = me ? std::sqrt((m.X - at.X) * (m.X - at.X) + (m.Y - at.Y) * (m.Y - at.Y) + (m.Z - at.Z) * (m.Z - at.Z)) : -1.0f;
            snprintf(b, sizeof(b), " at %.0f,%.0f,%.0f; our Shepard %.0f units from it", at.X, at.Y, at.Z, d);
            where = b;
        }
        char line[300];
        if (never) snprintf(line, sizeof(line), "CombatSync: %s on %s made no field here within 4 s (the projectile never detonated?)%s", w.what.c_str(), eb.NameWithNumber(w.caster).c_str(), where.c_str());
        else snprintf(line, sizeof(line), "CombatSync: %s's field on the host lasted %.1f s%s", w.what.c_str(), w.last, where.c_str());
        Log(line);
        it = m_fieldWatches.erase(it);
    }
}

void CombatSync::HandlePowerRequest(uint8_t slot, const PowerCastRequestPacket& p) {
    if (slot == 0 || slot >= kMaxPlayers) return;
    EngineBridge& eb = EngineBridge::Get();
    PowerCastResultPacket res{};
    res.playerIndex = slot;
    memcpy(res.powerName, p.powerName, sizeof(res.powerName));
    res.powerName[sizeof(res.powerName) - 1] = 0;
    auto reply = [&](bool ok, const char* why) {
        res.success = ok ? 1 : 0;
        CopyToField(res.reason, why);
        NetManager::Get().SendToSlot(slot, CH_COMBAT, res, true);
        if (!ok) Log("CombatSync: Player " + std::to_string(slot + 1) + " power " + SafeString(p.powerName) + " refused: " + why);   // v0.7.1
    };

    APawn* comp = SquadManager::Get().FindCompanion(SquadManager::Get().ClaimOf(slot));
    if (!comp) return reply(false, "Your companion is not in this mission");
    if (eb.IsDownOrDead(comp)) return reply(false, "You are down");   // v0.21.165: IsDownOrDead (was IsDead)
    UObject* pc = eb.PC();
    if (!pc || !eb.IsA(pc, "BioPlayerController")) return reply(false, "Host controller unavailable");

    std::vector<FNameRaw> names;
    std::vector<std::string> list = PowersOf(comp, &names);
    const std::string want = SafeString(p.powerName);
    int found = -1;
    for (size_t i = 0; i < list.size(); ++i) if (list[i] == want) { found = static_cast<int>(i); break; }
    if (found < 0) {
        std::string have;
        for (const auto& n : list) have += " " + n;
        Log("CombatSync: power " + want + " unknown on " + eb.NameWithNumber(comp) + "; it has:" + have);
        return reply(false, "Power not available");
    }

    APawn* target = nullptr;
    if (p.targetNetID) {
        auto index = BuildLocalIndex();
        auto it = index.find(p.targetNetID);
        if (it != index.end() && !eb.IsDead(it->second)) target = it->second;
    }
    if (target) LogAimedEnemy(eb, comp, target, "a player's cast, here on the host");   // v0.21.272

    const int32_t triggerBefore = eb.IsA(comp, "BioPawn") ? Field<int32_t>(reinterpret_cast<const uint8_t*>(comp) + BioPawn_ReplicatedCustomActionInfo, RCA_TriggerCounter) : 0;
    // v0.18.6 (WORKLIST_2026-10-21 T7.1, D18: the host never saw a client's cast; the squad order made its puppet copy
    // "use" the power without a visible cast): our copy casts it itself, as the AI's own casts do: custom action 132 with
    // the target, so the host sees the animation, release and projectile, and the cast goes to the other clients
    // (PowerCastFx) like any cast here. The squad order stays the fallback.
    if (UObject* power = eb.IsA(comp, "BioPawn") ? SquadUpgrade::Get().FindPower(comp, want) : nullptr) {
        if (eb.IsA(power, "SFXPowerCustomAction")) {
            const int32_t idx = Field<int32_t>(power, PowerAction_PowerCustomActionID);
            // v0.18.14 (K2: the host's Barrier stayed off after a co-op player's cast): a buff's release impacts only its
            // target (SFXPowerCustomAction.ReleaseBuffPower does nothing without m_oTargetToAimAt), and the game's own
            // casts aim a buff at the caster; so does ours
            const bool buff = Field<uint8_t>(power, eb.IsA(comp, "SFXPawn_Henchman") ? PowerAction_HenchmanPowerType : PowerAction_PowerType) == PowerType_Buff;
            APawn* castAt = buff ? comp : target;
            const FVector aim = castAt ? eb.Location(castAt) : FVector(p.targetX, p.targetY, p.targetZ);
            Parms::StartPowerCustomAction s{ idx, castAt, { aim.X, aim.Y, aim.Z }, 0u, 0u };
            FlagPlayerOrdered(comp);   // v0.18.12 (G3) / v0.18.14: Barrier & co. on a henchman, in both lists (as on the client)
            bool started = eb.Call(comp, "StartPowerCustomAction", "BioPawn", &s) && s.ReturnValue;
            std::string retry;
            if (!started) {
                // v0.18.15 (WORKLIST_2026-10-25 L8.3: "our copy's cast was refused (busy or cooling down)", then the squad order
                // "started no cast"): the player's own game allowed this cast, so our copy's cooldown (its own, the shared one) and
                // whatever action it is stuck in don't count; cleared, and tried once more
                const float cd = Field<float>(power, PowerAction_CurrentCooldownTime);
                const int32_t ca = Field<int32_t>(comp, BioPawn_CurrentCustomAction);
                Field<float>(power, PowerAction_CurrentCooldownTime) = 0.0f;
                if (UObject* pm = Field<UObject*>(comp, BioPawn_PowerManager)) {
                    Parms::SetSharedCooldown z{ 0.0f };
                    eb.Call(pm, "SetSharedCooldown", "SFXPowerManager", &z);
                }
                if (ca != 0) {
                    Parms::GetCurrentCustomAction g{};
                    if (eb.Call(comp, "GetCurrentCustomAction", "BioPawn", &g) && g.ReturnValue && g.pAction) {
                        uint32_t none[2] = { 0u, 0u };
                        eb.Call(static_cast<UObject*>(g.pAction), "InterruptThisCustomAction", "BioCustomAction", none);
                    }
                }
                Parms::StartPowerCustomAction s2{ idx, castAt, { aim.X, aim.Y, aim.Z }, 1u, 0u };
                started = eb.Call(comp, "StartPowerCustomAction", "BioPawn", &s2) && s2.ReturnValue;
                char why[160];
                snprintf(why, sizeof(why), "; refused at first (cooldown %.1f s, custom action %d): cleared, %s", cd, ca, started ? "started on the second try" : "refused again");
                retry = why;
            }
            if (started) {
                Log("CombatSync: Player " + std::to_string(slot + 1) + " power " + want + (target ? " on " + eb.NameWithNumber(target) : "") +
                    " cast by our " + eb.NameWithNumber(comp) + " (custom action 132" + (buff ? ", a buff on itself)" : ")") + retry);
                m_castChecks.push_back(CastCheck{ comp, triggerBefore, EngineBridge::NowMs() + 1000.0, "Player " + std::to_string(slot + 1) + "'s " + want, eb.WorldEpoch() });
                if (eb.IsA(power, "SFXPowerCustomAction_Singularity")) {   // v0.18.84 (problem 4)
                    const int32_t off = eb.PropertyOffset(eb.ClassOf(power), "m_fSingularityTimer");
                    const float t0 = off > 0 ? Field<float>(power, off) : 0.0f;
                    m_fieldWatches.push_back(FieldWatch{ comp, power, t0, t0, EngineBridge::NowMs(), EngineBridge::NowMs() + 30000.0, false,
                                                         "Player " + std::to_string(slot + 1) + "'s Singularity", eb.WorldEpoch() });
                }
                PowerPets::Get().NoteHostCast(comp, want, &aim);   // v0.18.34 (H8); v0.18.38 (L2): with the aim point
                if (GameState::Get().Settings().squadVoices.load()) eb.TriggerVocalization(kVocUsingPower, comp, target);
                return reply(true, "");
            }
            Log("CombatSync: Player " + std::to_string(slot + 1) + " power " + want + ": our copy's cast was refused (busy or cooling down)" + retry + "; trying the squad order");
        }
    }
    // The game's squad-order path needs the companion's AI awake for a moment.
    const bool wasPuppet = SquadManager::Get().IsPuppet(comp);
    if (wasPuppet) eb.SetAIEnabled(comp, true);
    Parms::SquadOrderUsePower o{};
    o.nmPower = names[found];
    o.pPawn = comp;
    o.nQueue = 0;
    o.bShowIndicator = 0;
    o.pDesiredSelectionTarget = target;
    o.eInputMethod = 0;
    o.pDesiredTarget = target;
    o.vDesiredTargetLocation = { p.targetX, p.targetY, p.targetZ };
    const bool called = eb.Call(pc, "SquadOrderUsePower", "BioPlayerController", &o);
    if (wasPuppet) m_aiRestores.push_back({ comp, EngineBridge::NowMs() + kAIRestoreDelayMs, eb.WorldEpoch() });

    const bool ok = called && o.ReturnValue != 0;
    Log("CombatSync: Player " + std::to_string(slot + 1) + " power " + want + (target ? " on " + eb.NameWithNumber(target) : "") +
        (ok ? " ordered" : " refused by game"));
    if (ok) m_castChecks.push_back(CastCheck{ comp, triggerBefore, EngineBridge::NowMs() + 1000.0, "Player " + std::to_string(slot + 1) + "'s ordered " + want, eb.WorldEpoch() });
    if (ok) { const FVector asked(p.targetX, p.targetY, p.targetZ); PowerPets::Get().NoteHostCast(comp, want, &asked); }   // v0.18.34 (H8)
    // v0.8.0 item 31: the squadmate calls out its power (the AI would; a puppet does not).
    if (ok && GameState::Get().Settings().squadVoices.load()) eb.TriggerVocalization(kVocUsingPower, comp, target);
    reply(ok, ok ? "" : "Refused (cooldown, no line of sight or invalid target)");
}

// ===========================================================================
// Client
// ===========================================================================
void CombatSync::HandleSnapshot(const uint8_t* data, size_t size) {
    (void)size;
    EnemySnapshotHeader h;
    memcpy(&h, data, sizeof(h));
    const double now = EngineBridge::NowMs();
    if (static_cast<int32_t>(h.sequence - m_latestSnapshotSeq) > 0) m_latestSnapshotSeq = h.sequence;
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
        // v0.21.197 (C1, measuring only): live, shown, standing ones, as ME1 and ME2 count them
        r.interp.FollowConnection(true);   // v0.21.199 (C1): the shown clock moves gradually (004274: the jumps left at netsim 60 40 1)
        const bool newer = (e.flags & (EnemyFlags::Dead | EnemyFlags::Ragdoll | EnemyFlags::Hidden)) ? r.interp.Push(s, now)
                                                                                                    : r.interp.PushMeasured(s, now, m_c1);
        if (!newer) continue;   // v0.21.198: a message overtaken by a newer one no longer puts its old health and dead mark back
        // v0.21.273 (F2-14): the host's fall pays off what we reported, oldest first
        float fellH = r.health >= 0 && e.health >= 0 ? r.health - e.health : 0.0f, fellS = r.shields >= 0 && e.shields >= 0 ? r.shields - e.shields : 0.0f;
        for (auto& o : r.owed) {
            const float ph = std::clamp(fellH, 0.0f, o.health), ps = std::clamp(fellS, 0.0f, o.shields);
            o.health -= ph; fellH -= ph;
            o.shields -= ps; fellS -= ps;
        }
        r.health = e.health; r.healthMax = e.healthMax;
        r.shields = e.shields; r.shieldsMax = e.shieldsMax;
        r.dead = (e.flags & EnemyFlags::Dead) != 0;
        r.ragdoll = (e.flags & EnemyFlags::Ragdoll) != 0;
        r.hidden = (e.flags & EnemyFlags::Hidden) != 0;   // v0.21.139
        r.crouched = (e.flags & kEnemyCrouched) != 0;     // v0.21.212
        r.hostile = (e.flags & EnemyFlags::Hostile) != 0; // v0.21.274
        r.lastSnapshotSeq = h.sequence;
        r.lastSeenMs = now;
    }
}

void CombatSync::ClientTick(double now) {
    EngineBridge& eb = EngineBridge::Get();
    auto& settings = GameState::Get().Settings();
    const bool sameMap = SameMapName(eb.MapName(), WorldSync::Get().HostMap());
    const bool active = settings.enemyAuthority.load() && eb.InMission() && sameMap && eb.WorldSettled() &&
                        m_firstSnapshotMs > 0 && now - m_firstSnapshotMs > 500.0;

    auto local = BuildLocalIndex();
    m_clientActive = active;   // v0.15.0 (EnemyCensus)

    if (!active) {
        // Hand everything back to the local simulation.
        for (APawn* p : m_puppets) {
            bool live = false;
            for (auto& kv : local) if (kv.second == p) { live = true; break; }
            if (!live || p == SquadManager::Get().PossessedPawn()) continue;
            eb.SetMin1Health(p, false);
            eb.SetAIEnabled(p, true);
        }
        for (APawn* p : m_hidden) {
            bool live = false;
            for (auto& kv : local) if (kv.second == p) { live = true; break; }
            if (!live) continue;
            Parms::SetHidden sh{ 0 };
            eb.Call(p, "SetHidden", "Actor", &sh);
            Parms::SetCollision sc{ 1, 1, 0 };
            eb.Call(p, "SetCollision", "Actor", &sc);
            SetTargetableHere(p, true);
        }
        m_puppets.clear();
        m_hidden.clear();
        m_targetSave.clear();
        if (m_hudOurs) ClearHudTarget("enemies are not mirrored now");
        return;
    }
    if (now < m_copyWatchUntilMs)                    // v0.21.275 (F2-14)
        for (auto& kv : local) {
            auto it = m_remote.find(kv.first);
            if (it == m_remote.end() || !it->second.hostile || !kv.second || !eb.IsLiveObject(kv.second)) continue;
            const float hp = eb.GetHealth(kv.second), sh = eb.GetShields(kv.second);
            auto was = m_copyWatch.find(kv.first);
            if (was != m_copyWatch.end() && std::fabs(was->second.first - hp) < 0.5f && std::fabs(was->second.second - sh) < 0.5f) continue;
            if (m_copyWatchLines++ < 600) {
                char b[200];
                snprintf(b, sizeof(b), "copywatch %08X health %.0f shields %.0f (the host's %.0f / %.0f%s)%s", kv.first, hp, sh, it->second.health, it->second.shields,
                         it->second.dead ? ", dead" : "", was != m_copyWatch.end() && (hp > was->second.first + 0.5f || sh > was->second.second + 0.5f) ? " UP" : "");
                Log(b);
            }
            m_copyWatch[kv.first] = { hp, sh };
        }

    // Drop host entries we have not heard about for a while (destroyed on the host).
    for (auto it = m_remote.begin(); it != m_remote.end();) {
        if (now - it->second.lastSeenMs > 5000.0) it = m_remote.erase(it); else ++it;
    }

    const bool reconcile = now - m_lastReconcileMs >= kReconcileIntervalMs;
    if (reconcile) m_lastReconcileMs = now;
    if (reconcile) RebindOrphans(local, now);   // v0.7.0: same spawn under two ids
    PowerCastWatch(now);                        // v0.7.0 item 20: our casts -> host re-cast

    // v0.21.197 (C1, measuring only): once a minute, how far this screen had to guess where the host's enemies are
    if (m_c1SinceMs <= 0) m_c1SinceMs = now;
    if (now - m_c1SinceMs >= 60000.0) {
        if (m_c1.shown) Log("CombatSync: host enemies here over " + std::to_string(static_cast<int>((now - m_c1SinceMs) / 1000.0)) + " s: " +
                            std::to_string(m_c1Ids.size()) + " characters; " + m_c1.Line());
        m_c1 = InterpMeter{};
        m_c1Ids.clear();
        m_c1SinceMs = now;
    }

    int matched = 0, orphaned = 0, liveEnemies = 0, squadmates = 0;
    std::unordered_set<APawn*> stillPuppets;
    for (auto& [id, pawn] : local) {
        auto rit = m_remote.find(id);
        const bool hostHasIt = rit != m_remote.end() && now - rit->second.lastSeenMs < 1500.0;
        if (!hostHasIt) {
            // v0.18.34 (WORKLIST_2026-10-31 H8: Player 2's own Sentry Turret vanished): our own cast's pet waits for the host's
            // id shown (PowerPets removes it if none comes)
            if (PowerPets::Get().IsOwnWaiting(pawn)) continue;
            // v0.18.53 (3 Nov session D5: a trooper lifted by our own Singularity stayed in the air here after the host killed it;
            // the host's dead pawn left its list before a snapshot with the Dead flag reached us): a puppet whose host enemy is
            // gone while its last host state was a ragdoll (a lift, a pull) or a quarter of its health dies here too
            if (rit != m_remote.end() && m_puppets.count(pawn) && !rit->second.dead && !eb.IsDead(pawn)) {
                const RemoteEnemy& gone = rit->second;
                const bool likelyDied = gone.ragdoll || (gone.healthMax > 0 && gone.health >= 0 && gone.health <= 0.25f * gone.healthMax);
                if (likelyDied) {
                    eb.SetMin1Health(pawn, false);
                    const float hm = std::max(gone.healthMax, 100.0f), sm = std::max(gone.shieldsMax, 0.0f);
                    eb.ApplyDamage(pawn, (hm + sm) * 10.0f + 10000.0f, nullptr);
                    rit->second.dead = true;
                    rit->second.killedLocally = true;
                    if (m_goneKillLogs++ < 20) {
                        char line[220];
                        snprintf(line, sizeof(line), "CombatSync: host enemy %u (%s) left the host's list (last seen %s, health %.0f of %.0f); it dies here too: %s",
                                 id, eb.NameWithNumber(pawn).c_str(), gone.ragdoll ? "as a ragdoll" : "nearly dead", gone.health, gone.healthMax,
                                 eb.IsDead(pawn) ? "dead" : "still alive");
                        Log(line);
                    }
                }
            }
            if (eb.IsDead(pawn)) continue;   // v0.18.53: a corpse stays where it fell (no hiding)
            // Orphan: exists here but not on the host.
            double& since = m_orphanSince[id];
            if (since == 0) since = now;
            if (settings.hideOrphanEnemies.load() && now - since > kOrphanGraceMs && !m_hidden.count(pawn)) {
                eb.SetAIEnabled(pawn, false);
                Parms::SetHidden sh{ 1 };
                eb.Call(pawn, "SetHidden", "Actor", &sh);
                Parms::SetCollision sc{ 0, 0, 0 };
                eb.Call(pawn, "SetCollision", "Actor", &sc);
                SetTargetableHere(pawn, false);       // v0.18.0 (P3.2): no outline or health bar for it
                m_hidden.insert(pawn);
                LogDebug("CombatSync: hid orphan " + eb.FullPath(pawn));
            }
            if (m_hidden.count(pawn)) {
                ++orphaned;
                // v0.18.22 (WORKLIST_2026-10-27 S12.3: Just an Atlas couldn't hit enemies in some areas while its game had up
                // to 10 enemies of its own, hidden): the game's own script can turn a hidden enemy's collision back on, and
                // then it stops our shots; it goes off again at each reconcile
                if (reconcile && (Field<uint32_t>(pawn, Actor_Flags260) & Actor_bCollideActors)) {
                    Parms::SetCollision sc{ 0, 0, 0 };
                    eb.Call(pawn, "SetCollision", "Actor", &sc);
                    if (m_hiddenCollideLogs++ < 20)
                        Log("CombatSync: our hidden enemy " + eb.NameWithNumber(pawn) + " (only ours) had its collision back on; off again (it would stop our shots)");
                }
            }
            continue;
        }
        m_orphanSince.erase(id);
        if (m_hidden.erase(pawn)) {
            Parms::SetHidden sh{ 0 };
            eb.Call(pawn, "SetHidden", "Actor", &sh);
            Parms::SetCollision sc{ 1, 1, 0 };
            eb.Call(pawn, "SetCollision", "Actor", &sc);
            SetTargetableHere(pawn, true);
        }

        RemoteEnemy& r = rit->second;
        // v0.21.139 (me3-qa 003650, Rannoch's Orbital_DropOff: three host geth fought for 133 s while our copies stayed hidden,
        // 'hidden host=0 client=1'): the game keeps a dropped enemy hidden until its own scene shows it, and our copy of that
        // scene may never. A matched enemy hidden here (not by us) while the host's is shown is shown after 3 s (ME2's rule,
        // PortCombat v0.21.126)
        // v0.21.173: not in our own photo mode (14), whose "hide enemies" it undid after 3 s
        if (!r.dead && !r.hidden && !eb.IsDead(pawn) && !SquadManager::Get().IsPartyPawn(pawn) && eb.CurrentGameMode() != 14 &&
            (Field<uint32_t>(pawn, Actor_Flags25C) & Actor_bHidden)) {
            if (r.hiddenHereMs == 0) r.hiddenHereMs = now;
            else if (now - r.hiddenHereMs > 3000.0) {
                r.hiddenHereMs = 0;
                Parms::SetHidden sh{ 0 };
                eb.Call(pawn, "SetHidden", "Actor", &sh);
                Parms::SetCollision sc{ 1, 1, 0 };
                eb.Call(pawn, "SetCollision", "Actor", &sc);
                if (m_shownLogs++ < 20)
                    Log("CombatSync: showed " + eb.NameWithNumber(pawn) + " (host enemy " + std::to_string(id) +
                        "): hidden here for 3 s, shown on the host");
            }
        } else r.hiddenHereMs = 0;
        ++matched;
        stillPuppets.insert(pawn);
        if (!m_puppets.count(pawn)) {
            eb.SetAIEnabled(pawn, false);
            eb.SetMin1Health(pawn, true);
            m_puppets.insert(pawn);
        }

        const bool friendly = IsFriendly(pawn);
        const bool pet = PowerPets::IsSquadPet(pawn);   // v0.18.27: a drone/turret/decoy a player cast: no hits, no reports
        // v0.21.82 (me3-qa 002993, Palaven: 'host enemies matched here 1' while the host had 0 live enemies; the 1 was the
        // unclaimed Garrus the host runs): the census counts live enemies as the host's census does, squadmates apart
        if (friendly) ++squadmates; else if (!pet && !r.dead) ++liveEnemies;
        if (friendly && !r.dead && r.killedLocally) {
            // The host revived this squadmate: bring our copy back up too.
            Parms::Resurrect rr{ 1.0f, 0, 0 };
            eb.Call(pawn, "Resurrect", "SFXPawn_Henchman", &rr);
            eb.SetAIEnabled(pawn, false);
            eb.SetMin1Health(pawn, true);
            r.killedLocally = false;
            Log("CombatSync: " + eb.NameWithNumber(pawn) + " was revived on the host: " + (rr.ReturnValue ? "revived here" : "Resurrect refused here"));
        }
        if (r.dead) {
            if (!r.killedLocally && !eb.IsDead(pawn)) {
                eb.SetMin1Health(pawn, false);
                float hm = std::max(r.healthMax, 100.0f), sm = std::max(r.shieldsMax, 0.0f);
                eb.ApplyDamage(pawn, (hm + sm) * 10.0f + 10000.0f, nullptr);
            }
            r.killedLocally = true;
            continue;   // corpses ragdoll locally
        }

        // v0.7.0 item 20: lifts, pulls and knockdowns follow the host (PHYS_RigidBody there -> InitRagdoll
        // here); while our copy is a ragdoll, its physics moves it, not the snapshots.
        const bool localRagdoll = Field<uint8_t>(pawn, Actor_Physics) == Physics_RigidBody;
        if (settings.powerSync.load()) {
            if (r.ragdoll && !localRagdoll && !r.ragdolledByUs) {
                Parms::BoolReturn rr{};
                eb.Call(pawn, "InitRagdoll", "BioPawn", &rr);
                r.ragdolledByUs = true;
                if (m_ragdollLogs < 10) { ++m_ragdollLogs; Log("CombatSync: " + eb.NameWithNumber(pawn) + " ragdolls like the host's (InitRagdoll " + (rr.ReturnValue ? "ok)" : "refused)")); }
            } else if (!r.ragdoll && r.ragdolledByUs) {
                r.ragdolledByUs = false;
                if (localRagdoll) eb.EndRagdoll(pawn);   // v0.7.1: TermRagdoll, then ForceEndRagdoll
            }
        }
        TransformSample s;
        if (!localRagdoll && r.interp.Sample(now, s)) {
            if (!r.dead && !r.ragdoll && !r.hidden) { r.interp.NoteShown(now, m_c1); m_c1Ids.insert(id); }   // v0.21.197
            FRotator rot = eb.Rotation(pawn);
            rot.Yaw = s.yaw;
            const FVector want(s.pos[0], s.pos[1], s.pos[2]);
            CopyCrouch(id, pawn, r, now);   // v0.21.212: before the move, which its height decides
            const bool moved = eb.ApplyPuppetTransform(pawn, want, rot, FVector(s.vel[0], s.vel[1], s.vel[2]));
            CopyMoveRefused(id, pawn, r, want, moved, now);   // v0.21.204
        } else r.refusedSinceMs = 0;

        if (r.health >= 0 && !friendly && !pet) PlayHostHit(pawn, r, now);   // v0.18.8b (22c C1)
        if (!friendly && !pet) CopyTeam(id, pawn, r, now);   // v0.21.274 (E659-1)
        if (reconcile && r.health >= 0) {
            const float h = eb.GetHealth(pawn);
            const float sh = eb.GetShields(pawn);
            if (r.haveApplied && h >= 0 && !friendly && !pet) {    // our squadmates never take damage from us
                const float dh = r.appliedHealth - h;
                const float ds = (sh >= 0) ? r.appliedShields - sh : 0.0f;
                if (dh > kDamageEpsilon || ds > kDamageEpsilon) {
                    DamageReportPacket rep{};
                    rep.playerIndex = NetManager::Get().MySlot();
                    rep.victimNetID = id;
                    rep.healthDamage = std::max(0.0f, dh);
                    rep.shieldDamage = std::max(0.0f, ds);
                    // v0.21.182 (E4194-1, me3-qa 004194: a Centurion at 1 health lived through four bursts): a hit that left 1.01 to 1.5
                    // wasn't lethal, and with our floor of 1 every later one dropped less than kDamageEpsilon, so none was ever sent
                    rep.lethal = (h <= 1.0f + kDamageEpsilon && dh > 0.0f) ? 1 : 0;
                    if (!HoldReport(id, pawn, rep, now)) {      // v0.7.0 item 20: our power's damage comes from the host's cast
                        NetManager::Get().SendToHost(CH_COMBAT, rep, true);
                        ++m_stats.reportsSent;
                        if (r.owed.size() < 64) r.owed.push_back({ now, rep.healthDamage, rep.shieldDamage });   // v0.21.273 (F2-14)
                        m_hitMs[id] = now;                        // v0.18.10 (B2): the target bar lingers after a hit
                        const bool standIn = EnemyCensus::Get().StandInFor(id) == pawn;   // v0.18.4 (S8, X14): always logged
                        static int s_lethalLogs = 0;
                        if (standIn || DamageLogDue(id) || (rep.lethal && s_lethalLogs++ < 200)) {        // v0.18.0 (P3.3)
                            char line[200];
                            snprintf(line, sizeof(line), "CombatSync: damage report sent: %s (host enemy %u%s) -%.0f health -%.0f shields%s",
                                     eb.NameWithNumber(pawn).c_str(), id, standIn ? ", our stand-in" : "", rep.healthDamage, rep.shieldDamage, rep.lethal ? ", lethal" : "");
                            Log(line);
                        }
                    } else if (DamageLogDue(id)) {
                        Log("CombatSync: damage on " + eb.NameWithNumber(pawn) + " (host enemy " + std::to_string(id) + ") held: our power's cast on the host deals it");
                    }
                }
            }
            // Snap to the host's numbers (shield regen, other players' damage, etc.).
            // v0.21.182 (E4194-1; ME2's v0.21.234): a live enemy the host has below 2 is kept at 2 here, so the next hit shows as a drop
            // to our floor and goes out as lethal, whoever took it down that far. The host decides.
            // v0.21.273 (F2-14; ME1's G6, ME2's v0.21.282): less what we reported and the host's numbers don't show yet. The host refused it: back
            // after the round trip and a margin
            const double owedMs = std::clamp(NetManager::Get().RoundTripMs() + 250.0, 300.0, 700.0);
            float hostH = r.health, hostS = r.shields;
            for (const auto& o : r.owed) {
                static int s_backLogs = 0;
                if (now - o.ms <= owedMs || o.health + o.shields <= 1.0f || s_backLogs >= 40) continue;
                ++s_backLogs;
                char line[200];
                snprintf(line, sizeof(line), " (host enemy %u): %.1f health %.1f shields of our hits never showed in the host's numbers (%.1f / %.1f): given back",
                         id, o.health, o.shields, r.health, r.shields);
                Log("CombatSync: " + eb.NameWithNumber(pawn) + line);
            }
            r.owed.erase(std::remove_if(r.owed.begin(), r.owed.end(), [&](const RemoteEnemy::Owed& o) {
                return now - o.ms > owedMs || (o.health <= kDamageEpsilon && o.shields <= kDamageEpsilon); }), r.owed.end());
            for (const auto& o : r.owed) { hostH -= o.health; hostS -= o.shields; }
            hostH = std::max(hostH, std::min(r.health, 1.0f));
            if (r.shields >= 0) hostS = std::max(hostS, 0.0f);
            const bool room = !friendly && !pet && r.health > 0.01f && hostH < kHitRoom;
            const float targetH = room ? kHitRoom : std::max(1.0f, hostH);
            if (h < 0 || std::fabs(h - targetH) > (room ? 0.01f : kDamageEpsilon)) {
                eb.SetHealth(pawn, targetH);
                static int s_roomLogs = 0;
                if (room && r.health < kHitRoom && s_roomLogs < 60 && ++s_roomLogs) {
                    char line[200];
                    snprintf(line, sizeof(line), "CombatSync: %s (host enemy %u) has %.2f health on the host: our copy is kept at %.2f, so our next hit counts",
                             eb.NameWithNumber(pawn).c_str(), id, r.health, eb.GetHealth(pawn));
                    Log(line);
                }
            }
            if (r.shields >= 0 && (sh < 0 || std::fabs(sh - hostS) > kDamageEpsilon)) {
                eb.SetShields(pawn, hostS);
                // v0.21.177 (E4078-1, me3-qa 004078: "-205 shields" with nobody shooting): a copy that is refilling and is lifted past its
                // refill mark is cut back to the mark by its own next tick, which read as our hit. Its refill waits its delay again
                if (hostS > sh + kDamageEpsilon) {
                    for (UObject* shield : ShieldLayers(eb, pawn)) {
                        const float share = Field<float>(shield, Shield_MaxEnemyRecharge);
                        if (share <= 0.0f || Field<float>(shield, Shield_CurrentShields) <= share * Field<float>(shield, Shield_MaxShieldsValue)) continue;
                        RestartShieldRefillDelay(eb, pawn);
                        break;
                    }
                }
            }
            // v0.18.15 (WORKLIST_2026-10-25 L5, the cable cars: "-1 health" reports for six stand-ins every 0.11 s, applied on the
            // host each time): a snap that can't take (a copy whose max health is below the host's health) left a gap that read
            // as our damage on the next check. The baseline is what the copy really has after the snap.
            const float hNow = eb.GetHealth(pawn), sNow = eb.GetShields(pawn);
            r.appliedHealth = hNow >= 0 ? hNow : targetH;
            r.appliedShields = sNow >= 0 ? sNow : std::max(0.0f, hostS);
            r.haveApplied = true;
        }
    }

    // Puppets that left the local world need no cleanup; forget them.
    for (auto it = m_puppets.begin(); it != m_puppets.end();) {
        if (!stillPuppets.count(*it)) it = m_puppets.erase(it); else ++it;
    }
    int unmatched = 0;
    for (auto& [id, r] : m_remote) if (!local.count(id) && !r.dead && now - r.lastSeenMs < 1500.0) ++unmatched;
    m_stats.tracked = matched;
    m_stats.liveEnemies = liveEnemies;
    m_stats.squadmates = squadmates;
    m_stats.orphaned = orphaned;
    m_stats.unmatched = unmatched;
    HudTargetTick(now, local);   // v0.18.10 (B2)
}

uint32_t CombatSync::PickTargetUnderCrosshair(FVector& outLoc) {
    EngineBridge& eb = EngineBridge::Get();
    FVector camLoc; FRotator camRot; float fov = 70.0f;
    if (!eb.GetCameraPOV(camLoc, camRot, fov)) return 0;
    const double k = 2.0 * 3.14159265358979 / 65536.0;
    const double pitch = camRot.Pitch * k, yaw = camRot.Yaw * k;
    const FVector dir(static_cast<float>(std::cos(pitch) * std::cos(yaw)),
                      static_cast<float>(std::cos(pitch) * std::sin(yaw)),
                      static_cast<float>(std::sin(pitch)));
    outLoc = camLoc + dir * 1500.0f;

    uint32_t best = 0;
    float bestDot = std::cos(12.0f * 3.14159265f / 180.0f);
    for (auto& [id, pawn] : BuildLocalIndex()) {
        auto rit = m_remote.find(id);
        if (rit == m_remote.end() || rit->second.dead) continue;
        if (PowerPets::IsPet(pawn)) continue;   // v0.18.41 (000540: a cast aimed at the copy of the host's turret)
        if (eb.IsA(pawn, "SFXPawn_PlayerParty")) continue;   // v0.18.112 (QA 001064: a pad cast aimed at the host's Garrus)
        FVector to = eb.Location(pawn) - camLoc;
        float dist = to.Size();
        if (dist < 50.0f || dist > 6000.0f) continue;
        float dot = (to.X * dir.X + to.Y * dir.Y + to.Z * dir.Z) / dist;
        if (dot > bestDot) { bestDot = dot; best = id; outLoc = eb.Location(pawn); }
    }
    return best;
}

// v0.4.7. Stage 3 run 7: powers ordered on the host's copy of the squadmate didn't show on the
// client, while the client's own power wheel worked. Alt+1..4 now do what the wheel does
// (SFXGameModeDefault.UsePower): BioPlayerController.SquadOrderUsePower on our own pawn, then
// ApplyTacticalOrders. The effect on the host's enemies arrives through damage reports.
void CombatSync::RequestPower(int index) {
    auto& net = NetManager::Get();
    if (!net.IsClient() || !net.IsHandshaken()) return;
    APawn* me = SquadManager::Get().PossessedPawn();
    if (!me) {
        m_lastPowerResult = "Powers are available while you control your companion in a mission";
        return;
    }
    std::vector<FNameRaw> names;
    std::vector<std::string> list = UsablePowersOf(me, &names);
    if (index < 0 || index >= static_cast<int>(list.size())) {
        m_lastPowerResult = "No power in slot " + std::to_string(index + 1);
        return;
    }
    CastOwnPower(names[static_cast<size_t>(index)], list[static_cast<size_t>(index)], ("Alt+" + std::to_string(index + 1)).c_str());
}

// What the power wheel does (SFXGameModeDefault.UsePower) for one power of our own pawn.
bool CombatSync::CastOwnPower(const FNameRaw& power, const std::string& label, const char* why) {
    EngineBridge& eb = EngineBridge::Get();
    APawn* me = SquadManager::Get().PossessedPawn();
    UObject* pc = eb.PC();
    if (!me || !pc || !eb.IsA(pc, "BioPlayerController")) { m_lastPowerResult = "No controlled squadmate"; return false; }
    if (SquadManager::Get().DownHere()) {   // v0.21.165 (E3955-1)
        m_lastPowerResult = label + ": you are down";
        Log(std::string("CombatSync: ") + why + " " + m_lastPowerResult);
        return false;
    }
    Parms::SquadOrderUsePower o{};
    o.nmPower = power;
    o.pPawn = me;
    o.nQueue = 0;
    o.bShowIndicator = 0;
    // v0.18.110 (ME3 QA 001053/001054: the pad's RB Warp and Y Stasis "refused (cooldown or no target)" with a trooper in
    // front): with no desired target the order takes the PC's selection, which is empty for a possessed squadmate, so every
    // power that needs a target was refused (Singularity takes an aim point). The enemy under our crosshair is the target.
    {
        FVector aim;
        const uint32_t id = PickTargetUnderCrosshair(aim);
        if (id) {
            const auto local = BuildLocalIndex();
            auto it = local.find(id);
            if (it != local.end() && it->second && eb.IsLiveObject(it->second)) {
                o.pDesiredTarget = it->second;
                o.pDesiredSelectionTarget = it->second;
                o.vDesiredTargetLocation = { aim.X, aim.Y, aim.Z };
            }
        }
    }
    const bool called = eb.Call(pc, "SquadOrderUsePower", "BioPlayerController", &o);
    // v0.18.12 (WORKLIST_2026-10-23c G3: a client's Barrier started nothing): our squadmate is a henchman, and Barrier, Tech
    // Armor, Fortification and the other DefensiveShield powers refuse a henchman's cast that isn't "player ordered" (the
    // squad power profile option off). The order is ours, so the power says so until ApplyTacticalOrders has started it.
    UObject* powerObj = nullptr;
    if (UObject* pm = Field<UObject*>(me, BioPawn_PowerManager)) {
        auto& list = Field<TArray<UObject*>>(pm, PowerManager_Powers);
        for (int i = 0; list.Data && i < std::min(list.Count, 48) && !powerObj; ++i)
            if (list.Data[i] && eb.IsLiveObject(list.Data[i]) && Field<FNameRaw>(list.Data[i], PowerAction_PowerName).Index == power.Index &&
                Field<FNameRaw>(list.Data[i], PowerAction_PowerName).Number == power.Number) powerObj = list.Data[i];
    }
    FlagPlayerOrdered(me);   // v0.18.13 (J3): the power and the custom action the cast really runs (PowerCustomActions[id])
    Parms::GetSaveGamePowerState stBefore{};
    if (powerObj) eb.Call(powerObj, "GetSaveGamePowerState", "SFXPowerCustomAction", &stBefore);
    const uint8_t* rca = reinterpret_cast<const uint8_t*>(me) + BioPawn_ReplicatedCustomActionInfo;
    const int32_t trigBefore = *reinterpret_cast<const int32_t*>(rca + RCA_TriggerCounter);
    Parms::NoParms np{};
    if (called) eb.Call(pc, "ApplyTacticalOrders", "BioPlayerController", &np);
    const bool ok = called && o.ReturnValue != 0;
    if (o.pDesiredTarget) LogAimedEnemy(eb, me, static_cast<APawn*>(o.pDesiredTarget), "our cast");   // v0.21.272
    m_lastPowerResult = label + (ok ? ": cast" : ": refused (cooldown or no target)") + (o.pDesiredTarget ? " at " + eb.NameWithNumber(static_cast<APawn*>(o.pDesiredTarget)) : std::string(""));
    Log(std::string("CombatSync: ") + why + " " + m_lastPowerResult);
    if (ok && powerObj) {   // reported once custom action 132 runs it, or as "not started" (CastStartCheck)
        // v0.18.13 (J3): a retry keeps its mark until it is reported
        const bool retry = m_castCheckRetried && m_castCheckPower.Index == power.Index && m_castCheckPower.Number == power.Number && m_castCheckWhy == why;
        m_castCheckLabel = std::string(why) + " " + label;
        m_castCheckWhy = why;
        m_castCheckPower = power;
        m_castCheckRetried = retry;
        m_castCheckState = stBefore.ReturnValue;
        m_castCheckId = Field<int32_t>(powerObj, PowerAction_PowerCustomActionID);
        m_castCheckUntilMs = EngineBridge::NowMs() + 1500.0;
        const int action = Field<int32_t>(me, BioPawn_CurrentCustomAction);
        int started = action == BioPawn_CustomActionPower ? Field<int32_t>(me, BioPawn_CurrentPowerCustomAction) : 0;
        // v0.18.13 (J3): started and already over inside ApplyTacticalOrders (no cast animation)
        if (started == 0 && *reinterpret_cast<const int32_t*>(rca + RCA_TriggerCounter) != trigBefore &&
            *reinterpret_cast<const int32_t*>(rca + RCA_CustomActionType) == BioPawn_CustomActionPower)
            started = *reinterpret_cast<const int32_t*>(rca + RCA_PowerCustomActionType);
        CastStartCheck(EngineBridge::NowMs(), started);
    } else {
        m_castCheckRetried = false;
    }
    return ok;
}

// v0.18.12 (G3) / v0.18.13 (J3): every power of the squadmate we play is "player ordered", in the power manager's list and in
// PowerCustomActions (the objects custom action 132 runs; BioPawn.VerifyCAHasBeenInstanced makes them on first use)
void CombatSync::FlagPlayerOrdered(APawn* me) {
    EngineBridge& eb = EngineBridge::Get();
    if (UObject* pm = Field<UObject*>(me, BioPawn_PowerManager)) {
        auto& list = Field<TArray<UObject*>>(pm, PowerManager_Powers);
        for (int i = 0; list.Data && i < std::min(list.Count, 48); ++i)
            if (list.Data[i] && eb.IsLiveObject(list.Data[i])) Field<uint32_t>(list.Data[i], PowerAction_bEnabledFlags) |= PowerAction_bPlayerOrderedPowerUse;
    }
    auto& cas = Field<TArray<UObject*>>(me, BioPawn_PowerCustomActions);
    for (int i = 0; cas.Data && i < std::min(cas.Count, 256); ++i)
        if (cas.Data[i] && eb.IsLiveObject(cas.Data[i]) && eb.IsA(cas.Data[i], "SFXPowerCustomActionBase"))
            Field<uint32_t>(cas.Data[i], PowerAction_bEnabledFlags) |= PowerAction_bPlayerOrderedPowerUse;
}

void CombatSync::LogWheelPress(APawn* me, UObject* target, const char* what) {
    EngineBridge& eb = EngineBridge::Get();
    if (!me || !eb.IsLiveObject(me) || m_wheelPressLogs >= 60) return;
    if (++m_wheelPressLogs == 60) Log("CombatSync: no more power-wheel press lines this session");
    std::string line = std::string("CombatSync: ") + what + " on our " + eb.NameWithNumber(me) + ":";
    if (UObject* pm = Field<UObject*>(me, BioPawn_PowerManager)) {
        Parms::GetSharedCooldown sc{};
        Parms::IsInForcedCooldown fc{};
        const bool okS = eb.Call(pm, "GetSharedCooldown", "SFXPowerManager", &sc);
        const bool okF = eb.Call(pm, "IsInForcedCooldown", "SFXPowerManager", &fc);
        char buf[96];
        snprintf(buf, sizeof(buf), " shared cooldown %s, forced cooldown %s;", okS ? std::to_string(sc.ReturnValue).c_str() : "?",
                 okF ? (fc.ReturnValue ? "YES" : "no") : "?");
        line += buf;
    } else line += " no power manager;";
    auto& cas = Field<TArray<UObject*>>(me, BioPawn_PowerCustomActions);
    int n = 0;
    for (int i = 0; cas.Data && i < std::min(cas.Count, 256); ++i) {
        UObject* ca = cas.Data[i];
        if (!ca || !eb.IsLiveObject(ca) || !eb.IsA(ca, "SFXPowerCustomAction")) continue;
        const uint32_t fl = Field<uint32_t>(ca, PowerAction_bEnabledFlags);
        Parms::CanUsePower cu{ target, 0u };
        const bool okC = eb.Call(ca, "CanUsePower", "SFXPowerCustomAction", &cu);
        char buf[200];
        snprintf(buf, sizeof(buf), " [%d %s: enabled %s, ordered %s, cooldown %.1f, CanUsePower %s]", i, eb.Name(eb.ClassOf(ca)),
                 (fl & 1u) ? "yes" : "NO", (fl & PowerAction_bPlayerOrderedPowerUse) ? "yes" : "NO",
                 Field<float>(ca, PowerAction_CurrentCooldownTime), okC ? (cu.ReturnValue ? "yes" : "NO") : "?");
        line += buf;
        if (++n >= 8) break;
    }
    if (!n) line += " no power custom action instanced";
    char tail[64];
    snprintf(tail, sizeof(tail), "; our custom action %d", Field<int32_t>(me, BioPawn_CurrentCustomAction));
    Log(line + tail + "; target " + (target ? eb.NameWithNumber(target) : std::string("none")));
}

void CombatSync::CastStartCheck(double now, int currentPower) {
    if (m_castCheckUntilMs <= 0) return;
    if (currentPower > 0 && currentPower == m_castCheckId) {
        Log("CombatSync: " + m_castCheckLabel + ": started (custom action 132, power id " + std::to_string(m_castCheckId) + ")" +
            (m_castCheckRetried ? " on the second try" : ""));
        m_castCheckUntilMs = 0;
        m_castCheckRetried = false;
    } else if (now > m_castCheckUntilMs) {
        // v0.18.13 (J3): what the power looked like, then one more try (the next cast always worked in 000252/000257)
        EngineBridge& eb = EngineBridge::Get();
        APawn* me = SquadManager::Get().PossessedPawn();
        std::string state;
        if (me && eb.IsLiveObject(me)) {
            auto& cas = Field<TArray<UObject*>>(me, BioPawn_PowerCustomActions);
            UObject* ca = cas.Data && m_castCheckId > 0 && m_castCheckId < cas.Count ? cas.Data[m_castCheckId] : nullptr;
            if (!ca || !eb.IsLiveObject(ca)) {
                state = "; its custom action is not instanced";
            } else {
                const uint32_t fl = Field<uint32_t>(ca, PowerAction_bEnabledFlags);
                char buf[160];
                snprintf(buf, sizeof(buf), "; enabled %s, player ordered %s, cooldown %.1f s, our custom action now %d",
                         (fl & 1u) ? "yes" : "NO", (fl & PowerAction_bPlayerOrderedPowerUse) ? "yes" : "NO",
                         Field<float>(ca, PowerAction_CurrentCooldownTime), Field<int32_t>(me, BioPawn_CurrentCustomAction));
                state = buf;
            }
        }
        // a buff whose saved state changed did act (Barrier's armour went on or off) even though no start was seen: no retry,
        // which would undo it
        if (me && eb.IsLiveObject(me)) {
            auto& cas = Field<TArray<UObject*>>(me, BioPawn_PowerCustomActions);
            UObject* ca = cas.Data && m_castCheckId > 0 && m_castCheckId < cas.Count ? cas.Data[m_castCheckId] : nullptr;
            Parms::GetSaveGamePowerState st{};
            if (ca && eb.IsLiveObject(ca) && eb.Call(ca, "GetSaveGamePowerState", "SFXPowerCustomAction", &st) && st.ReturnValue != m_castCheckState) {
                Log("CombatSync: " + m_castCheckLabel + ": started (no custom action 132 seen, but the power's saved state went " +
                    std::to_string(m_castCheckState) + " -> " + std::to_string(st.ReturnValue) + ")");
                m_castCheckUntilMs = 0;
                m_castCheckRetried = false;
                return;
            }
        }
        const bool retry = !m_castCheckRetried && me;
        Log("CombatSync: " + m_castCheckLabel + ": NOT started (no custom action 132 with power id " + std::to_string(m_castCheckId) +
            " within 1.5 s: the power refused it, e.g. its CanUsePower)" + state + (retry ? "; trying once more" : ""));
        m_castCheckUntilMs = 0;
        if (retry) {
            m_castCheckRetried = true;
            const std::string label = m_castCheckLabel.substr(std::min(m_castCheckLabel.size(), m_castCheckWhy.size() + 1));
            const std::string why = m_castCheckWhy;
            const FNameRaw power = m_castCheckPower;
            CastOwnPower(power, label, why.c_str());
        } else {
            m_castCheckRetried = false;
        }
    }
}

// ---------------------------------------------------------------------------
// v0.7.0 item 20 (client): power casts re-cast by the host
// ---------------------------------------------------------------------------
// A power cast is our pawn running custom action 132 with BioPawn.CurrentPowerCustomAction = that power's
// PowerCustomActionID (the wheel, the game's hotkeys and Alt+1..4 all end there). The target is the
// one the game's power targeting uses (BioPlayerController.PlayerSelection), else the enemy under the
// crosshair. The host casts the same power from its copy of our squadmate (HandlePowerRequest).
void CombatSync::PowerCastWatch(double now) {
    EngineBridge& eb = EngineBridge::Get();
    for (auto it = m_casts.begin(); it != m_casts.end();) {          // expired windows
        if (now < it->untilMs) { ++it; continue; }
        if (it->result == -1) FlushCast(*it, "no answer from the host");
        it = m_casts.erase(it);
    }
    APawn* me = SquadManager::Get().PossessedPawn();
    if (!me || !eb.IsA(me, "BioPawn")) { m_castWatchPawn = nullptr; CastStartCheck(now, 0); return; }
    // v0.8.0 fix: a power runs as custom action 132 with the power in CurrentPowerCustomAction (v0.7.0
    // compared CurrentCustomAction with the power ID and could never match). Key = the power index
    // while action 132 runs, else 0; a cast is the key turning non-zero (or changing).
    const int action = Field<int32_t>(me, BioPawn_CurrentCustomAction);
    const int cur = action == BioPawn_CustomActionPower ? Field<int32_t>(me, BioPawn_CurrentPowerCustomAction) : 0;
    // v0.18.13 (J3): a cast that started and ended between two ticks shows only as the trigger counter moving with action
    // 132 while no power ran on either tick (an interruption moves it too, but then a power was running the tick before)
    const uint8_t* rca = reinterpret_cast<const uint8_t*>(me) + BioPawn_ReplicatedCustomActionInfo;
    const int32_t trig = *reinterpret_cast<const int32_t*>(rca + RCA_TriggerCounter);
    int quick = 0;
    if (me == m_castWatchPawn && trig != m_lastCastTrigger && cur == 0 && m_lastCustomAction == 0 &&
        *reinterpret_cast<const int32_t*>(rca + RCA_CustomActionType) == BioPawn_CustomActionPower)
        quick = *reinterpret_cast<const int32_t*>(rca + RCA_PowerCustomActionType);
    m_lastCastTrigger = trig;
    CastStartCheck(now, quick > 0 ? quick : cur);
    // v0.18.12 (G3): every cast of the squadmate we play is the player's order (the wheel and the game's own hotkeys too)
    FlagPlayerOrdered(me);
    if (!GameState::Get().Settings().powerSync.load()) { m_castWatchPawn = nullptr; return; }
    if (me != m_castWatchPawn) { m_castWatchPawn = me; m_lastCustomAction = cur; return; }
    if (quick > 0) {
        Log("CombatSync: a cast of power id " + std::to_string(quick) + " started and ended between two ticks");
    } else {
        if (cur == m_lastCustomAction) return;
        m_lastCustomAction = cur;
    }
    const int castId = quick > 0 ? quick : cur;
    if (castId <= 0) return;
    // v0.21.165 (E3955-1, me3-qa 003955: the game's own quick power key cast Singularity while we were down; the host refused it, so
    // it ran on our screen only): the game starts it natively, so it is broken off here, a frame later and before its release
    if (SquadManager::Get().DownHere()) {
        bool cut = false;
        Parms::GetCurrentCustomAction g{};
        if (quick <= 0 && eb.Call(me, "GetCurrentCustomAction", "BioPawn", &g) && g.ReturnValue && g.pAction) {
            uint32_t none[2] = { 0u, 0u };
            cut = eb.Call(static_cast<UObject*>(g.pAction), "InterruptThisCustomAction", "BioCustomAction", none);
        }
        Log("CombatSync: we are down: our cast of power id " + std::to_string(castId) + (cut ? " broken off" : " was already over") + "; not sent to the host (custom action now " +
            std::to_string(Field<int32_t>(me, BioPawn_CurrentCustomAction)) + ")");
        return;
    }
    UObject* pm = Field<UObject*>(me, BioPawn_PowerManager);
    if (!pm) return;
    auto& powers = Field<TArray<UObject*>>(pm, PowerManager_Powers);
    std::string name;
    for (int i = 0; powers.Data && i < std::min(powers.Count, 32) && name.empty(); ++i) {
        UObject* pw = powers.Data[i];
        if (pw && Field<int32_t>(pw, PowerAction_PowerCustomActionID) == castId)
            name = eb.FNameToString(Field<FNameRaw>(pw, PowerAction_PowerName));
    }
    if (name.empty()) return;                                         // melee, a scripted action, ...
    // v0.11.0 (two-PC: "Player 2 power Unity refused: Power not available"): Unity is the medi-gel revive,
    // which SquadRevive sends as its own request; never forward it as an ordinary power.
    if (_stricmp(name.c_str(), "Unity") == 0) return;
    FVector at;
    uint32_t target = 0;
    // v0.18.41 (WORKLIST_2026-11-01 L2c, ME3 QA 000540): the host was asked for the crosshair's point, 486 and 900 units
    // from where our own game cast it (its turret's DelayedSpawn spot), so the host's turret stood elsewhere or fell. The
    // cast's own target and point come first: BioPawn.StartPowerCustomAction sets the power's m_oTargetToAimAt and
    // m_vLocationToAimAt before custom action 132 starts (dump SFXGame.txt), so they hold this cast's aim now.
    UObject* ownTarget = nullptr;
    FVector ownAim;
    bool hasOwnAim = false, instant = false;
    {
        auto& cas = Field<TArray<UObject*>>(me, BioPawn_PowerCustomActions);
        UObject* ca = cas.Data && castId < cas.Count ? cas.Data[castId] : nullptr;
        if (ca && eb.IsLiveObject(ca)) {
            ownTarget = Field<UObject*>(ca, PowerAction_TargetToAimAt);
            ownAim = Field<FVector>(ca, PowerAction_LocationToAimAt);
            hasOwnAim = ownAim.X != 0.0f || ownAim.Y != 0.0f || ownAim.Z != 0.0f;
            instant = Field<uint8_t>(ca, eb.IsA(me, "SFXPawn_Henchman") ? PowerAction_HenchmanPowerType : PowerAction_PowerType) == PowerType_Instant;   // v0.21.272
        }
    }
    auto usable = [&](UObject* t) {
        return t && eb.IsLiveObject(t) && !eb.IsPendingKill(t) && eb.IsA(t, "BioPawn") && IsAuthorityPawn(static_cast<APawn*>(t)) &&
               !PowerPets::IsPet(static_cast<APawn*>(t)) && NetIdOf(static_cast<APawn*>(t)) != 0;
    };
    UObject* sel = nullptr;
    if (UObject* pc = eb.PC())
        if (eb.IsA(pc, "BioPlayerController"))
            if (UObject* ps = Field<UObject*>(pc, BioPC_PlayerSelection)) sel = Field<UObject*>(ps, PlayerSelection_CurrentTarget);
    const char* aimFrom = "the crosshair";
    if (usable(ownTarget)) {
        target = NetIdOf(static_cast<APawn*>(ownTarget));
        at = eb.Location(static_cast<APawn*>(ownTarget));
        aimFrom = "the cast's own target";
    } else if (usable(sel)) {
        target = NetIdOf(static_cast<APawn*>(sel));
        at = eb.Location(static_cast<APawn*>(sel));
        aimFrom = "the game's target selection";
    } else if (hasOwnAim) {
        at = ownAim;
        aimFrom = "the cast's own aim point";
        // v0.21.272 (E659-1): an instant power hits its target only, and the game gave ours none although it went off at an enemy: the host
        // gets that enemy. A wall between leaves the aim point on the wall
        if (instant) {
            float best = 90.0f;
            for (auto& [id, pawn] : BuildLocalIndex()) {
                auto rit = m_remote.find(id);
                if (rit == m_remote.end() || rit->second.dead || m_hidden.count(pawn) || IsFriendly(pawn) || !usable(pawn) || eb.IsDead(pawn)) continue;
                const FVector to = eb.Location(pawn) - ownAim;
                const float flat = std::sqrt(to.X * to.X + to.Y * to.Y);
                if (flat < best && std::fabs(to.Z) < 130.0f) { best = flat; target = id; aimFrom = "the enemy where the cast went off; the game gave it no target"; }
            }
        }
    } else {
        target = PickTargetUnderCrosshair(at);
    }
    PowerCastRequestPacket req{};
    CopyToField(req.powerName, name);
    req.targetNetID = target;
    req.targetX = at.X; req.targetY = at.Y; req.targetZ = at.Z;
    NetManager::Get().SendToHost(CH_COMBAT, req, true);
    PowerPets::Get().NoteOwnCast(name);   // v0.18.39 (L2b): our own turret's spawn spot is logged for comparison
    PendingCast c;
    c.power = name;
    c.targetId = target;
    c.at = at;
    c.untilMs = now + kPowerHoldMs;
    m_casts.push_back(std::move(c));
    char aimLine[96];
    snprintf(aimLine, sizeof(aimLine), " at %.0f, %.0f, %.0f (from %s)", at.X, at.Y, at.Z, aimFrom);
    Log("CombatSync: we cast " + name + (target ? " at enemy " + std::to_string(target) : std::string(" (no enemy target)")) +
        "; asked the host to cast it too" + aimLine);
}

// Damage our copy of an enemy took near a pending cast is the power's: hold it until the host answers.
void CombatSync::DropReportsNear(uint32_t targetId, const FVector& at, double ms) {
    PendingCast c;
    c.power = "(host combo)";
    c.targetId = targetId;
    c.at = at;
    c.untilMs = EngineBridge::NowMs() + ms;
    c.result = 1;                                     // the host already dealt it: drop, never send
    m_casts.push_back(std::move(c));
}

// v0.15.0 (EnemyCensus): host enemies we have had no local pawn for (RebindOrphans keeps unmatchedSince).
std::vector<CombatSync::UnmatchedHostEnemy> CombatSync::UnmatchedHostEnemies(double minMs) const {
    std::vector<UnmatchedHostEnemy> out;
    const double now = EngineBridge::NowMs();
    std::unordered_set<uint32_t> localIds;
    for (const auto& kv : m_idCache) localIds.insert(kv.second);
    for (const auto& [id, r] : m_remote) {
        if (r.dead || now - r.lastSeenMs > 1500.0 || localIds.count(id) || r.unmatchedSince <= 0 || now - r.unmatchedSince < minMs) continue;
        UnmatchedHostEnemy u;
        u.id = id;
        u.sinceMs = r.unmatchedSince;
        if (const TransformSample* n = r.interp.Newest()) { u.pos = FVector(n->pos[0], n->pos[1], n->pos[2]); u.yaw = n->yaw; }
        out.push_back(u);
    }
    return out;
}

std::vector<FVector> CombatSync::LivingHostiles() {
    std::vector<FVector> out;
    EngineBridge& eb = EngineBridge::Get();
    const double now = EngineBridge::NowMs();
    for (const auto& kv : BuildLocalIndex()) {
        auto it = m_remote.find(kv.first);
        if (it == m_remote.end() || !it->second.hostile || it->second.dead || it->second.hidden || now - it->second.lastSeenMs > 1500.0) continue;
        if (kv.second && eb.IsLiveObject(kv.second)) out.push_back(eb.Location(kv.second));
    }
    return out;
}

bool CombatSync::HostHas(uint32_t id, bool* dead) const {
    auto it = m_remote.find(id);
    if (it == m_remote.end() || EngineBridge::NowMs() - it->second.lastSeenMs > 1500.0) return false;
    if (dead) *dead = it->second.dead;
    return true;
}

bool CombatSync::HostVitals(uint32_t id, float& health, float& healthMax) const {
    auto it = m_remote.find(id);
    if (it == m_remote.end() || it->second.healthMax <= 0.0f) return false;
    health = it->second.health;
    healthMax = it->second.healthMax;
    return true;
}

// v0.18.6 (T7.5): the copy plays the host enemy's damage reaction as a simulated proxy (cosmetic; the host's numbers stay).
void CombatSync::HandleEnemyReaction(const EnemyReactionPacket& p) {
    EngineBridge& eb = EngineBridge::Get();
    if (!eb.InMission() || !eb.WorldSettled()) return;
    APawn* pawn = PawnByNetId(p.netID);
    if (!pawn || !eb.IsA(pawn, "BioPawn") || eb.IsPendingKill(pawn) || eb.IsDead(pawn) || Field<uint8_t>(pawn, Actor_Physics) == Physics_RigidBody) return;
    if (Field<int32_t>(pawn, BioPawn_CurrentCustomAction) != 0) return;            // busy (a reaction already plays)
    auto& classes = Field<TArray<UObject*>>(pawn, BioPawn_CustomActionClasses);
    if (!classes.Data || p.action >= classes.Count || !classes.Data[p.action]) return;
    const uint8_t oldRole = Field<uint8_t>(pawn, Actor_Role);
    Field<uint8_t>(pawn, Actor_Role) = kRoleSimulatedProxy;
    Parms::StartCustomAction s{ p.action, nullptr, 1u, 0, 0u };
    eb.Call(pawn, "StartCustomAction", "BioPawn", &s);
    Field<uint8_t>(pawn, Actor_Role) = oldRole;
    if (m_reactLogs++ < 15)
        Log("CombatSync: the host's " + eb.NameWithNumber(pawn) + " reacts to a hit: custom action " + std::to_string(p.action) + " (" +
            eb.Name(classes.Data[p.action]) + ") here: " + (s.ReturnValue ? "playing" : "refused"));
}

bool CombatSync::OnHudTarget(void* parms) {
    EngineBridge& eb = EngineBridge::Get();
    NetManager& net = NetManager::Get();
    if (m_hudTraceUntilMs > 0 && parms && eb.IsOnGameThread()) HudTraceCall("UpdateTargetStatusDisplay", static_cast<const uint8_t*>(parms) + Parms::HudTarget_HealthPct, static_cast<const uint8_t*>(parms));
    if (!eb.IsOnGameThread() || !net.IsClient() || !eb.InMission() || !parms) return true;
    if (m_hudSelfCall) return true;   // v0.18.10 (B2): our own call, filled already
    UObject* sel = eb.PC() ? Field<UObject*>(eb.PC(), BioPC_PlayerSelection) : nullptr;
    UObject* target = sel && eb.IsLiveObject(sel) ? Field<UObject*>(sel, PlayerSelection_CurrentTarget) : nullptr;
    if (!target || !eb.IsLiveObject(target) || !eb.IsA(target, "BioPawn")) {
        m_hudPawn = nullptr; m_hudId = 0;
        if (target && m_hudOurs) { ClearHudTarget("the game selected something to use"); return true; }   // its label wins
        // v0.18.13 (WORKLIST_2026-10-24 J4, 000257: while our bar was on the native called this every frame with zeros and the
        // HUD's target None, so m_pCurrentTarget was None for all but our 10 Hz updates and the box showed the name only):
        // each of those empty calls is answered at once with our own full update, which sets the target back first
        if (m_hudOurs && m_aimPawn && eb.IsLiveObject(m_aimPawn)) {
            ++m_hudReplaced;
            if (!m_hudReplacedLogged) {
                m_hudReplacedLogged = true;
                Log("CombatSync: the game's own target bar updates are empty while our bar shows " + eb.NameWithNumber(m_aimPawn) +
                    "; each is answered with ours (logged once)");
            }
            // v0.18.14 (K3.2: TargetChanged ran 402 times in 10 s, the native's reset and our answer each frame): the answer runs
            // inside the native's own call, so no frame is drawn between the two (no flicker at any frame rate); its cost is
            // measured and logged after the first 600 answers and in hudtrace's summary
            const double t0 = EngineBridge::NowMs();
            ShowHudTarget(m_aimPawn, m_aimId);
            m_hudReplacedMs += EngineBridge::NowMs() - t0;
            if (m_hudReplaced == 600) {
                char line[200];
                snprintf(line, sizeof(line), "CombatSync: the first 600 answers to the game's empty bar updates took %.2f ms in all (%.1f us each)",
                         m_hudReplacedMs, m_hudReplacedMs * 1000.0 / 600.0);
                Log(line);
            }
            return false;
        }
        return !m_hudOurs;            // B2: the native's empty call would hide our bar
    }
    if (m_hudOurs) ClearHudTarget("the game has a target of its own");
    if (target != m_hudPawn) { m_hudPawn = target; m_hudId = NetIdOf(static_cast<APawn*>(target)); }
    auto it = m_hudId ? m_remote.find(m_hudId) : m_remote.end();
    if (it == m_remote.end()) return true;
    const RemoteEnemy& r = it->second;
    uint8_t* info = static_cast<uint8_t*>(parms);
    const uint32_t flags = *reinterpret_cast<const uint32_t*>(info + Parms::HudTarget_ResFlags);
    float& healthPct = *reinterpret_cast<float*>(info + Parms::HudTarget_HealthPct);
    float& shieldPct = *reinterpret_cast<float*>(info + Parms::HudTarget_ShieldPct);
    const float was = healthPct, wasS = shieldPct;
    // armour and barriers are layers of their own on the HUD; the host's health number is the plain health layer
    if (r.healthMax > 0.0f && r.health >= 0.0f && !(flags & Parms::HudTarget_bHasArmour)) healthPct = std::max(0.0f, std::min(1.0f, r.health / r.healthMax));
    if ((flags & Parms::HudTarget_bHasShield) && r.shieldsMax > 0.0f && r.shields >= 0.0f) shieldPct = std::max(0.0f, std::min(1.0f, r.shields / r.shieldsMax));
    if ((std::fabs(was - healthPct) > 0.02f || std::fabs(wasS - shieldPct) > 0.02f) && m_hudLogs < 20) {
        ++m_hudLogs;
        char line[240];
        snprintf(line, sizeof(line), "CombatSync: target bar of %s (host enemy %u): ours said health %.2f shields %.2f, the host's %.2f / %.2f%s",
                 eb.NameWithNumber(target).c_str(), m_hudId, was, wasS, healthPct, shieldPct, (flags & Parms::HudTarget_bHasArmour) ? " (armour layer kept)" : "");
        Log(line);
    }
    return true;
}

// v0.18.11 (WORKLIST_2026-10-23b F4: the client's target box showed the name and "Health" but no segments): the bars are
// drawn by UpdateResistanceDisplay, which the native HUD also raises on its own between our UpdateTargetStatusDisplay calls,
// with the values it reads from the local copy. While the HUD's target is a host enemy (ours or the game's own), those
// calls get the host's numbers as well.
void CombatSync::OnHudResistances(UObject* hud, void* parms) {
    EngineBridge& eb = EngineBridge::Get();
    if (m_hudTraceUntilMs > 0 && parms && eb.IsOnGameThread()) HudTraceCall("UpdateResistanceDisplay", static_cast<const uint8_t*>(parms), nullptr);
    if (m_hudSelfCall || !eb.IsOnGameThread() || !NetManager::Get().IsClient() || !eb.InMission()) return;
    const bool ours = m_hudOurs && m_aimPawn;
    const uint32_t id = ours ? m_aimId : m_hudId;
    UObject* pawn = ours ? m_aimPawn : m_hudPawn;
    if (!id || !pawn) return;
    AActor*& cur = Field<AActor*>(hud, HUD_CurrentTarget);
    if (cur != pawn) {
        if (!ours) return;
        // v0.18.12 (WORKLIST_2026-10-23c G2: W11-8's box showed the name only, with no bar and no "Health" label, and no
        // "the HUD's own bar update" line): the native moved the HUD's target off our enemy between our updates and then
        // emptied the bars; while our aim holds an enemy, the target and its numbers stay ours
        if (m_hudKeptLogs < 10) {
            ++m_hudKeptLogs;
            Log("CombatSync: the HUD's target was " + (cur ? "moved to " + eb.NameWithNumber(cur) : std::string("cleared")) +
                " by the game while our bar shows " + eb.NameWithNumber(pawn) + "; set back");
        }
        cur = pawn;
    }
    auto it = m_remote.find(id);
    if (it == m_remote.end()) return;
    const RemoteEnemy& r = it->second;
    uint8_t* res = static_cast<uint8_t*>(parms);
    uint32_t& flags = *reinterpret_cast<uint32_t*>(res + Parms::HudResist_Flags);
    float& healthPct = *reinterpret_cast<float*>(res + Parms::HudResist_HealthPct);
    float& shieldPct = *reinterpret_cast<float*>(res + Parms::HudResist_ShieldPct);
    const float was = healthPct, wasS = shieldPct;
    if (ours) {   // as ShowHudTarget fills it
        if (r.healthMax > 0.0f && r.health >= 0.0f) { healthPct = std::max(0.01f, std::min(1.0f, r.health / r.healthMax)); flags |= Parms::HudTarget_bHasHealth; }
        if (r.shieldsMax > 0.0f) { shieldPct = std::max(0.0f, std::min(1.0f, r.shields / r.shieldsMax)); flags |= Parms::HudTarget_bHasShield; }
    } else {      // as OnHudTarget corrects the game's own target
        if (r.healthMax > 0.0f && r.health >= 0.0f && !(flags & Parms::HudTarget_bHasArmour)) healthPct = std::max(0.0f, std::min(1.0f, r.health / r.healthMax));
        if ((flags & Parms::HudTarget_bHasShield) && r.shieldsMax > 0.0f && r.shields >= 0.0f) shieldPct = std::max(0.0f, std::min(1.0f, r.shields / r.shieldsMax));
    }
    // v0.18.17 (WORKLIST_2026-10-25b M9.3, 000301: 20 of these in 0.3 s): the first 3 are logged, then a count every 30 s
    if (std::fabs(was - healthPct) > 0.02f || std::fabs(wasS - shieldPct) > 0.02f) {
        const double now = EngineBridge::NowMs();
        if (m_resistLogs < 3) {
            ++m_resistLogs;
            m_resistSumMs = now;
            char line[260];
            snprintf(line, sizeof(line), "CombatSync: the HUD's own bar update for %s (host enemy %u, %s) said health %.2f shields %.2f; the host's %.2f / %.2f%s",
                     eb.NameWithNumber(static_cast<APawn*>(pawn)).c_str(), id, ours ? "our aim" : "the game's target", was, wasS, healthPct, shieldPct,
                     m_resistLogs == 3 ? " (more are counted)" : "");
            Log(line);
        } else if (++m_resistQuiet > 0 && now - m_resistSumMs > 30000.0) {
            Log("CombatSync: " + std::to_string(m_resistQuiet) + " more of the HUD's own bar updates set to the host's numbers in the last " +
                std::to_string(static_cast<int>((now - m_resistSumMs) / 1000.0)) + " s");
            m_resistQuiet = 0;
            m_resistSumMs = now;
        }
    }
}

// ---------------------------------------------------------------------------------------------------------------
// v0.18.10 (WORKLIST_2026-10-23 B2, e11/e12/d14): clients saw no enemy bar for the squadmate they play. The HUD shows
// SFXSFHandler_HUD.m_pCurrentTarget's bar, which the native fills from the player selection (empty when a squadmate is
// possessed). Here the enemy nearest our camera's aim (a 5 degree cone, 50 m, in sight) becomes the HUD's target: we
// write m_pCurrentTarget, raise TargetChanged, and call UpdateTargetStatusDisplay with its name and the host's numbers
// ten times a second; the native's empty calls are swallowed meanwhile. The bar stays 1.5 s after the aim leaves the
// enemy (3 s after one of our hits). Stand-ins carry the host's id, so they get a bar too.
// ---------------------------------------------------------------------------------------------------------------
namespace {
struct HudStr {   // an FString the game reads (ProcessEvent copies the parms; the caller keeps them)
    std::wstring w;
    FStringRaw raw{};
    explicit HudStr(const std::string& s) : w(s.begin(), s.end()) {
        w.push_back(L'\0');
        raw = { w.data(), static_cast<int32_t>(w.size()), static_cast<int32_t>(w.size()) };
    }
};
constexpr double kHudLingerMs = 1500.0, kHudHitLingerMs = 3000.0, kHudTickMs = 100.0;
constexpr float kHudConeDeg = 5.0f, kHudRange = 5000.0f;
}

UObject* CombatSync::HudHandler() {
    EngineBridge& eb = EngineBridge::Get();
    const double now = EngineBridge::NowMs();
    if (m_hudHandler && eb.IsLiveObject(m_hudHandler) && !eb.IsPendingKill(m_hudHandler)) return m_hudHandler;
    if (now - m_hudScanMs < 2000.0) return nullptr;
    m_hudScanMs = now;
    m_hudHandler = nullptr;
    UClass* cls = eb.FindClass("SFXSFHandler_HUD");
    TArray<UObject*>* objs = eb.GObjects();
    ClassScan is(cls);   // v0.21.189
    for (int i = 0; cls && objs && objs->Data && i < objs->Count; ++i) {
        UObject* o = objs->Data[i];
        if (o && is.Is(o) && !eb.IsPendingKill(o) && strncmp(eb.Name(o), "Default__", 9) != 0) { m_hudHandler = o; break; }
    }
    return m_hudHandler;
}

void CombatSync::HudTargetTick(double now, const std::unordered_map<uint32_t, APawn*>& local) {
    if (now - m_aimTickMs < kHudTickMs) return;
    m_aimTickMs = now;
    EngineBridge& eb = EngineBridge::Get();
    APawn* me = SquadManager::Get().PossessedPawn();
    if (!me || !eb.IsLiveObject(me)) {
        if (m_hudOurs) ClearHudTarget("not playing a squadmate");
        return;
    }
    // the game's own target wins
    UObject* sel = eb.PC() ? Field<UObject*>(eb.PC(), BioPC_PlayerSelection) : nullptr;
    UObject* own = sel && eb.IsLiveObject(sel) ? Field<UObject*>(sel, PlayerSelection_CurrentTarget) : nullptr;
    if (own && eb.IsLiveObject(own)) { if (m_hudOurs) ClearHudTarget("the game has a target of its own"); return; }

    FVector camLoc; FRotator camRot; float fov = 70.0f;
    APawn* best = nullptr;
    uint32_t bestId = 0;
    if (eb.GetCameraPOV(camLoc, camRot, fov)) {
        const double k = 6.283185307179586 / 65536.0;
        const double P = camRot.Pitch * k, Y = camRot.Yaw * k;
        const FVector dir(static_cast<float>(std::cos(P) * std::cos(Y)), static_cast<float>(std::cos(P) * std::sin(Y)), static_cast<float>(std::sin(P)));
        float bestDot = std::cos(kHudConeDeg * 3.14159265f / 180.0f);
        for (auto& [id, pawn] : local) {
            auto rit = m_remote.find(id);
            if (rit == m_remote.end() || rit->second.dead || rit->second.health <= 0.0f || IsFriendly(pawn) || PowerPets::IsSquadPet(pawn) || eb.IsPendingKill(pawn)) continue;
            if (m_hidden.count(pawn)) continue;   // a hidden orphan
            const FVector at = eb.Location(pawn) + FVector(0.0f, 0.0f, 40.0f);
            const FVector to = at - camLoc;
            const float dist = to.Size();
            if (dist < 100.0f || dist > kHudRange) continue;
            const float dot = (to.X * dir.X + to.Y * dir.Y + to.Z * dir.Z) / dist;
            if (dot <= bestDot) continue;
            // in sight: a world trace from past our own squadmate to the enemy hits nothing well before it
            const float meDist = (eb.Location(me) - camLoc).Size() + 60.0f;
            const FVector from = camLoc + dir * std::min(meDist, dist * 0.5f);
            Parms::ActorTrace t{};
            t.TraceStart = { from.X, from.Y, from.Z };
            t.TraceEnd = { at.X, at.Y, at.Z };
            t.bTraceActors = 0;
            const bool blocked = eb.Call(eb.PC(), "Trace", "Actor", &t) && t.ReturnValue &&
                                 (FVector(t.HitLocation.X, t.HitLocation.Y, t.HitLocation.Z) - at).Size() > 120.0f;
            if (blocked) continue;
            bestDot = dot; best = pawn; bestId = id;
        }
    }
    if (!best && m_aimPawn && now < m_aimForcedUntilMs) { best = m_aimPawn; bestId = m_aimId; }   // the hudtarget probe
    if (best) {
        if (best != m_aimPawn && m_aimLogs < 40) {
            ++m_aimLogs;
            Log("CombatSync: HUD target is now " + eb.NameWithNumber(best) + " (host enemy " + std::to_string(bestId) + ", our aim)");
        }
        m_aimPawn = best; m_aimId = bestId; m_aimSeenMs = now;
    } else if (m_aimPawn) {
        auto hit = m_hitMs.find(m_aimId);
        const double hitMs = hit != m_hitMs.end() ? hit->second : 0.0;
        const double linger = now - hitMs < kHudHitLingerMs ? kHudHitLingerMs : kHudLingerMs;
        auto rit = m_remote.find(m_aimId);
        const bool gone = !eb.IsLiveObject(m_aimPawn) || eb.IsPendingKill(m_aimPawn) || rit == m_remote.end() || rit->second.dead;
        if (gone || now - std::max(m_aimSeenMs, hitMs) > linger) {
            ClearHudTarget(gone ? "the target is gone or dead" : "the aim left it");
            return;
        }
    }
    if (m_aimPawn) ShowHudTarget(m_aimPawn, m_aimId);
}

// hudtarget [nearest|off] (client, one PC): the HUD bar for the host enemy nearest our squadmate, kept 10 s whatever we aim
// at, to check the bar without aiming by hand
void CombatSync::ProbeHudTarget(const std::string& arg) {
    EngineBridge& eb = EngineBridge::Get();
    if (arg == "off") { m_aimForcedUntilMs = 0; ClearHudTarget("the hudtarget probe"); return; }
    APawn* me = SquadManager::Get().PossessedPawn();
    if (!me || !NetManager::Get().IsClient()) { Log("CombatSync: hudtarget: only a client playing a squadmate"); return; }
    APawn* best = nullptr;
    uint32_t bestId = 0;
    float bestD = 1e12f;
    for (auto& [id, pawn] : BuildLocalIndex()) {
        auto rit = m_remote.find(id);
        if (rit == m_remote.end() || rit->second.dead || IsFriendly(pawn) || PowerPets::IsSquadPet(pawn) || eb.IsPendingKill(pawn)) continue;
        const float d = (eb.Location(pawn) - eb.Location(me)).Size();
        if (d < bestD) { bestD = d; best = pawn; bestId = id; }
    }
    if (!best) { Log("CombatSync: hudtarget: no live host enemy mirrored here"); return; }
    m_aimPawn = best; m_aimId = bestId; m_aimSeenMs = EngineBridge::NowMs();
    m_aimForcedUntilMs = m_aimSeenMs + 10000.0;
    m_aimTickMs = 0;
    Log("CombatSync: hudtarget: " + eb.NameWithNumber(best) + " (host enemy " + std::to_string(bestId) + ", " + std::to_string(static_cast<int>(bestD)) + " units) for 10 s");
}

// v0.18.12 (WORKLIST_2026-10-23c G2): hudtrace [seconds] (host or client)
void CombatSync::ProbeHudTrace(const std::string& arg) {
    EngineBridge& eb = EngineBridge::Get();
    double secs = arg.empty() ? 5.0 : atof(arg.c_str());
    if (secs <= 0.0) { m_hudTraceUntilMs = 0; Log("CombatSync: hudtrace off"); return; }
    secs = std::min(secs, 30.0);
    m_hudTraceUntilMs = EngineBridge::NowMs() + secs * 1000.0;
    m_hudTraceLines = 0;
    m_hudTraceOurs = 0;
    UObject* hud = HudHandler();
    m_hudTraceTarget = hud ? Field<UObject*>(hud, HUD_CurrentTarget) : nullptr;
    Log("CombatSync: hudtrace for " + std::to_string(static_cast<int>(secs)) + " s as " + (NetManager::Get().IsClient() ? "client" : "host") +
        "; HUD " + (hud ? eb.NameWithNumber(hud) : std::string("not found")) + ", its target " +
        (m_hudTraceTarget ? eb.NameWithNumber(m_hudTraceTarget) : std::string("none")) + (m_hudOurs ? " (our bar is on)" : ""));
    // which of the HUD handler's events run at all. v0.18.13 (J4): functrace matches "<object's class>.<function>", and the
    // HUD is an SFXSFHandler_PCHUD, so the filter is that class's name (v0.18.12's "sfxsfhandler_hud" matched nothing)
    std::string filter = hud ? eb.Name(eb.ClassOf(hud)) : "sfxsfhandler_";
    for (auto& ch : filter) ch = static_cast<char>(tolower(static_cast<unsigned char>(ch)));
    eb.StartFuncTrace(secs, filter.c_str());
}

void CombatSync::HudTraceCall(const char* fn, const uint8_t* res, const uint8_t* info) {
    if (EngineBridge::NowMs() > m_hudTraceUntilMs) return;
    if (m_hudSelfCall) { ++m_hudTraceOurs; return; }   // our own 10 Hz bar updates: counted, not logged
    if (m_hudTraceLines >= 120) return;
    ++m_hudTraceLines;
    EngineBridge& eb = EngineBridge::Get();
    UObject* hud = HudHandler();
    UObject* cur = hud ? Field<UObject*>(hud, HUD_CurrentTarget) : nullptr;
    char line[320];
    snprintf(line, sizeof(line), "CombatSync: hudtrace %s: health %.2f armour %.2f biotic %.2f shields %.2f flags 0x%X",
             fn, *reinterpret_cast<const float*>(res), *reinterpret_cast<const float*>(res + 4),
             *reinterpret_cast<const float*>(res + 8), *reinterpret_cast<const float*>(res + Parms::HudResist_ShieldPct),
             *reinterpret_cast<const uint32_t*>(res + Parms::HudResist_Flags));
    std::string s = line;
    if (info) {
        const FStringRaw& name = *reinterpret_cast<const FStringRaw*>(info);
        s += ", name '" + (name.Data && name.Count > 0 ? EngineBridge::FStringToUtf8(name) : std::string()) + "'";
        char bits[32];
        snprintf(bits, sizeof(bits), ", bits 0x%X", *reinterpret_cast<const uint32_t*>(info + Parms::HudTarget_Bits));
        s += bits;
    }
    s += "; the HUD's target " + (cur ? eb.NameWithNumber(cur) : std::string("none"));
    Log(s);
}

void CombatSync::HudTraceTick(double now) {
    EngineBridge& eb = EngineBridge::Get();
    if (now > m_hudTraceUntilMs) {
        m_hudTraceUntilMs = 0;
        Log("CombatSync: hudtrace done (" + std::to_string(m_hudTraceLines) + " lines logged; our own bar updates: " + std::to_string(m_hudTraceOurs) +
            "; the game's empty ones answered with ours so far: " + std::to_string(m_hudReplaced) +
            (m_hudReplaced ? ", " + std::to_string(static_cast<int>(m_hudReplacedMs * 1000.0 / m_hudReplaced)) + " us each" : std::string()) + ")");
        return;
    }
    UObject* hud = HudHandler();
    UObject* cur = hud ? Field<UObject*>(hud, HUD_CurrentTarget) : nullptr;
    if (cur == m_hudTraceTarget || m_hudTraceLines >= 120) return;
    ++m_hudTraceLines;
    m_hudTraceTarget = cur;
    UObject* sel = eb.PC() ? Field<UObject*>(eb.PC(), BioPC_PlayerSelection) : nullptr;
    UObject* own = sel && eb.IsLiveObject(sel) ? Field<UObject*>(sel, PlayerSelection_CurrentTarget) : nullptr;
    Log("CombatSync: hudtrace the HUD's target is now " + (cur ? eb.NameWithNumber(cur) : std::string("none")) + " (the player selection's: " +
        (own && eb.IsLiveObject(own) ? eb.NameWithNumber(own) : std::string("none")) + ")");
}

void CombatSync::ShowHudTarget(APawn* pawn, uint32_t id) {
    EngineBridge& eb = EngineBridge::Get();
    UObject* hud = HudHandler();
    auto rit = m_remote.find(id);
    if (!hud || rit == m_remote.end()) return;
    const RemoteEnemy& r = rit->second;
    AActor*& cur = Field<AActor*>(hud, HUD_CurrentTarget);
    if (cur != pawn) {
        Parms::HudTargetChanged c{ cur, pawn, nullptr };
        eb.Call(hud, "TargetChanged", "SFXSFHandler_HUD", &c);
        cur = pawn;
    }
    auto nit = m_hudNames.find(pawn);
    if (nit == m_hudNames.end()) {   // the game's own name for it ("Assault Trooper"); the string is the engine's
        Parms::StringReturn g{};
        std::string name;
        if (eb.Call(pawn, "GetActorGameName", "BioPawn", &g)) name = EngineBridge::FStringToUtf8(g.ReturnValue);
        nit = m_hudNames.emplace(pawn, name).first;
    }
    HudStr name(nit->second), status("");
    Parms::HudTargetDisplay d{};
    d.sName = name.raw;
    d.sStatus = status.raw;
    if (r.healthMax > 0.0f && r.health >= 0.0f) { d.fHealthPct = std::max(0.01f, std::min(1.0f, r.health / r.healthMax)); d.resFlags |= Parms::HudTarget_bHasHealth; }
    if (r.shieldsMax > 0.0f) { d.fShieldPct = std::max(0.0f, std::min(1.0f, r.shields / r.shieldsMax)); d.resFlags |= Parms::HudTarget_bHasShield; }
    d.bits = Parms::HudTarget_bHostile | Parms::HudTarget_bInRange;
    m_hudSelfCall = true;
    const bool ok = eb.Call(hud, "UpdateTargetStatusDisplay", "SFXSFHandler_HUD", &d);
    m_hudSelfCall = false;
    if (!m_hudOurs && m_aimLogs < 40) {
        ++m_aimLogs;
        char line[240];
        snprintf(line, sizeof(line), "CombatSync: HUD target bar for %s ('%s', host enemy %u): health %.2f shields %.2f: %s",
                 eb.NameWithNumber(pawn).c_str(), nit->second.c_str(), id, d.fHealthPct, d.fShieldPct, ok ? "shown" : "UpdateTargetStatusDisplay FAILED");
        Log(line);
    }
    m_hudOurs = ok;
}

void CombatSync::ClearHudTarget(const char* why) {
    EngineBridge& eb = EngineBridge::Get();
    const bool was = m_hudOurs;
    APawn* old = m_aimPawn;
    m_hudOurs = false;
    m_aimPawn = nullptr; m_aimId = 0;
    UObject* hud = was ? HudHandler() : nullptr;
    if (!hud) return;
    AActor*& cur = Field<AActor*>(hud, HUD_CurrentTarget);
    if (cur && cur == old) {
        Parms::HudTargetChanged c{ cur, nullptr, nullptr };
        eb.Call(hud, "TargetChanged", "SFXSFHandler_HUD", &c);
        cur = nullptr;
    }
    HudStr empty("");
    Parms::HudTargetDisplay d{};
    d.sName = empty.raw;
    d.sStatus = empty.raw;
    m_hudSelfCall = true;
    eb.Call(hud, "UpdateTargetStatusDisplay", "SFXSFHandler_HUD", &d);   // m_pCurrentTarget None: hides the bar
    m_hudSelfCall = false;
    if (m_aimLogs < 40) { ++m_aimLogs; Log(std::string("CombatSync: HUD target bar off (") + why + ")"); }
}

bool CombatSync::DropHudTargetOf(UObject* actor, const char* why) {
    EngineBridge& eb = EngineBridge::Get();
    if (!actor || !eb.IsOnGameThread()) return false;
    UObject* pc = eb.PC();
    UObject* sel = pc && eb.IsLiveObject(pc) && eb.IsA(pc, "BioPlayerController") ? Field<UObject*>(pc, BioPC_PlayerSelection) : nullptr;
    if (sel && !eb.IsLiveObject(sel)) sel = nullptr;
    UObject* own = sel ? Field<UObject*>(sel, PlayerSelection_CurrentTarget) : nullptr;
    UObject* hud = HudHandler();
    UObject* cur = hud ? Field<UObject*>(hud, HUD_CurrentTarget) : nullptr;
    const bool selHad = own == actor, hudHad = cur == actor;
    static int s_dropLogs = 0;
    if (s_dropLogs < 40) {
        ++s_dropLogs;
        auto nameOf = [&](UObject* o) { return o ? (eb.IsLiveObject(o) ? eb.NameWithNumber(o) : std::string("(not live)")) : std::string("none"); };
        Log(std::string("CombatSync: ") + why + ": the HUD's target " + nameOf(cur) + ", the player selection's " + nameOf(own) +
            (selHad || hudHad ? "; it was " + eb.NameWithNumber(actor) + ": cleared, bar hidden" : std::string("; not ") + eb.NameWithNumber(actor)));
    }
    if (selHad) Field<UObject*>(sel, PlayerSelection_CurrentTarget) = nullptr;
    if (hudHad) {
        AActor*& c = Field<AActor*>(hud, HUD_CurrentTarget);
        Parms::HudTargetChanged ch{ c, nullptr, nullptr };
        eb.Call(hud, "TargetChanged", "SFXSFHandler_HUD", &ch);
        c = nullptr;
        if (m_aimPawn == actor) { m_hudOurs = false; m_aimPawn = nullptr; m_aimId = 0; }
        HudStr empty("");
        Parms::HudTargetDisplay d{};
        d.sName = empty.raw;
        d.sStatus = empty.raw;
        m_hudSelfCall = true;
        eb.Call(hud, "UpdateTargetStatusDisplay", "SFXSFHandler_HUD", &d);   // m_pCurrentTarget None: hides the bar
        m_hudSelfCall = false;
    }
    return selHad || hudHad;
}

APawn* CombatSync::PawnByNetId(uint32_t id) {
    if (!id) return nullptr;
    auto index = BuildLocalIndex();
    auto it = index.find(id);
    return it == index.end() ? nullptr : it->second;
}

bool CombatSync::HoldReport(uint32_t id, APawn* pawn, const DamageReportPacket& rep, double now) {
    for (PendingCast& c : m_casts) {
        if (now >= c.untilMs || c.result == 0) continue;
        const bool nearby = id == c.targetId || (EngineBridge::Get().Location(pawn) - c.at).Size() < kPowerHoldRadius;
        if (!nearby) continue;
        if (c.result == 1) return true;                               // the host's cast deals it
        DamageReportPacket& h = c.held[id];
        if (h.victimNetID == 0) h = rep;
        else { h.healthDamage += rep.healthDamage; h.shieldDamage += rep.shieldDamage; h.lethal |= rep.lethal; }
        return true;
    }
    return false;
}

void CombatSync::FlushCast(PendingCast& c, const char* why) {
    for (auto& [id, rep] : c.held) {
        NetManager::Get().SendToHost(CH_COMBAT, rep, true);
        ++m_stats.reportsSent;
    }
    if (!c.held.empty()) Log("CombatSync: " + c.power + ": " + why + "; sent " + std::to_string(c.held.size()) + " held damage reports");
    c.held.clear();
}

void CombatSync::OnPowerResult(const PowerCastResultPacket& p) {
    const std::string name = SafeString(p.powerName);
    for (PendingCast& c : m_casts) {
        if (c.result != -1 || c.power != name) continue;
        c.result = p.success ? 1 : 0;
        if (p.success) {
            if (!c.held.empty()) Log("CombatSync: " + name + ": the host cast it; dropped " + std::to_string(c.held.size()) + " held reports");
            c.held.clear();
        } else {
            FlushCast(c, "the host refused");
            c.untilMs = 0;
        }
        return;
    }
}

std::vector<std::string> CombatSync::UsablePowersOf(APawn* pawn, std::vector<FNameRaw>* names) {
    std::vector<FNameRaw> all;
    std::vector<std::string> list = PowersOf(pawn, &all), out;
    for (size_t i = 0; i < list.size(); ++i) {
        if (list[i].find("Passive") != std::string::npos) continue;   // not castable
        out.push_back(list[i]);
        if (names) names->push_back(all[i]);
    }
    return out;
}

} // namespace ME3Coop
