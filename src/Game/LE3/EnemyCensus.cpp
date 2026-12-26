#include "EnemyCensus.hpp"

#include <algorithm>
#include <cmath>
#include <cstdio>
#include <cstring>
#include <map>

#include "Core/Log.hpp"
#include "Network/NetManager.hpp"
#include "Util/Validation.hpp"
#include "CombatSync.hpp"
#include "ExtraEnemies.hpp"
#include "PlotSync.hpp"
#include "PowerPets.hpp"
#include "GameState.hpp"
#include "SquadManager.hpp"
#include "WorldSync.hpp"

namespace ME3Coop {

using namespace Sdk;

namespace {
constexpr double kCensusEveryMs = 5000.0;
constexpr double kAskAfterMs = 1000.0;       // unmatched this long: ask the host what it is (v0.21.143: was 3 s; RebindOrphans needs the class at 2 s)
constexpr double kMissingAfterMs = 3000.0;   // unmatched this long: diagnose its spawner, make a stand-in
constexpr double kAskEveryMs = 1000.0;
constexpr int kMaxStandInsPerMap = 30;
constexpr int kMaxLogsPerMap = 250;
constexpr int kTraceDepth = 3;               // ops feeding a spawner, steps back
constexpr int kTraceEntries = 12;

std::string Path12(UObject* o) { return o ? EngineBridge::Get().FullPath(o, 12) : std::string(); }
}

EnemyCensus& EnemyCensus::Get() {
    static EnemyCensus instance;
    return instance;
}

void EnemyCensus::Initialize() {
    NetManager& net = NetManager::Get();
    net.RegisterHandler(PacketType::EnemyInfoRequest, [this](uint8_t slot, const uint8_t* d, size_t) {
        EnemyInfoRequestPacket p; memcpy(&p, d, sizeof(p)); HandleRequest(slot, p);
    });
    net.RegisterHandler(PacketType::EnemyInfo, [this](uint8_t, const uint8_t* d, size_t) {
        EnemyInfoPacket p; memcpy(&p, d, sizeof(p)); HandleInfo(p);
    });
}

void EnemyCensus::OnSessionEnded() {
    m_asked.clear();
    m_info.clear();
    m_diagnosed.clear();
    m_clientTraced.clear();
    m_spawnerStartedMs.clear();
    m_hostTraced.clear();
    m_standIns.clear();   // they stay in the world as ordinary (AI-run) enemies; the next map drops them
    m_standInFailed.clear();
    m_lastCensus.clear();
}

bool EnemyCensus::IsCombatPawn(APawn* pawn) {
    EngineBridge& eb = EngineBridge::Get();
    if (!pawn || pawn == eb.PlayerPawn() || !eb.IsA(pawn, "BioPawn") || SquadManager::Get().IsPartyPawn(pawn)) return false;
    AController* c = eb.ControllerOf(pawn);
    // v0.18.27 (PowerPets): a squad pet (drone, turret, decoy) fights for the players
    return c && eb.IsA(c, "SFXAI_Core") && !eb.IsA(pawn, "SFXPawn_Henchman") && !PowerPets::IsSquadPet(pawn);
}

UObject* EnemyCensus::SpawnerOf(APawn* pawn) {
    EngineBridge& eb = EngineBridge::Get();
    AController* c = eb.ControllerOf(pawn);
    if (!c || !eb.IsA(c, "BioAiController")) return nullptr;
    UObject* f = Field<UObject*>(c, BioAiController_SpawnFactory);
    return f && !eb.IsPendingKill(f) && eb.IsA(f, "SFXSeqAct_AIFactory2") ? f : nullptr;
}

// "activated 2, idle, all spawned, dead 3/0 pending, sequence Seq_Fight enabled; fed by: SeqAct_Gate_2 x0 <- SFXSeqEvt_Touch_1 x0 ..."
std::string EnemyCensus::SpawnerTrace(UObject* factory) {
    EngineBridge& eb = EngineBridge::Get();
    if (!factory || !IsValidReadPtr(factory, AIFactory2_Flags + 4)) return "no spawner";
    const uint32_t ff = Field<uint32_t>(factory, AIFactory2_Flags);
    const uint32_t opFlags = Field<uint32_t>(factory, SeqOp_Flags);
    auto& pending = Field<TArray<APawn*>>(factory, AIFactory2_PendingSpawnedPawns);
    char head[256];
    UObject* parent = Field<UObject*>(factory, SeqObj_ParentSequence);
    snprintf(head, sizeof(head), "activated %d, %s%s%s, dead %d, %d pending, sequence %s %s",
             Field<int32_t>(factory, SeqOp_ActivateCount), (opFlags & SeqOp_bActive) ? "running" : "idle",
             (ff & AIFactory2_bAllSpawned) ? ", all spawned" : "", (ff & AIFactory2_bAbortSpawns) ? ", ABORTED" : "",
             Field<int32_t>(factory, AIFactory2_DeadCount), pending.Data ? pending.Count : 0,
             parent ? eb.NameWithNumber(parent).c_str() : "None",
             parent ? ((Field<uint32_t>(parent, Sequence_Flags) & Sequence_bEnabled) ? "enabled" : "DISABLED") : "-");
    std::string out = head;
    if (!parent || !IsValidReadPtr(parent, Sequence_SequenceObjects + sizeof(TArray<UObject*>))) return out;
    // Ops in the same sequence whose outputs lead to `target`, kTraceDepth steps back.
    UClass* seqOp = eb.FindClass("SequenceOp");
    UClass* seqEvt = eb.FindClass("SequenceEvent");
    auto& objs = Field<TArray<UObject*>>(parent, Sequence_SequenceObjects);
    std::vector<UObject*> frontier{ factory }, seen{ factory };
    std::string chain;
    int entries = 0;
    for (int depth = 0; depth < kTraceDepth && !frontier.empty() && entries < kTraceEntries; ++depth) {
        std::vector<UObject*> next;
        for (int i = 0; objs.Data && i < std::min(objs.Count, 2048) && entries < kTraceEntries; ++i) {
            UObject* op = objs.Data[i];
            if (!op || (seqOp && !eb.IsA(op, seqOp)) || std::find(seen.begin(), seen.end(), op) != seen.end()) continue;
            auto& outs = Field<TArray<uint8_t>>(op, SeqOp_OutputLinks);
            bool feeds = false;
            for (int l = 0; outs.Data && l < std::min(outs.Count, 16) && !feeds; ++l) {
                auto& targets = Field<TArray<uint8_t>>(outs.Data + static_cast<size_t>(l) * SeqOutputLink_Stride, SeqOutputLink_Links);
                for (int k = 0; targets.Data && k < std::min(targets.Count, 16) && !feeds; ++k) {
                    UObject* to = Field<UObject*>(targets.Data + static_cast<size_t>(k) * SeqOutputInputLink_Stride, SeqOutputInputLink_LinkedOp);
                    feeds = std::find(frontier.begin(), frontier.end(), to) != frontier.end();
                }
            }
            if (!feeds) continue;
            seen.push_back(op);
            next.push_back(op);
            const bool isEvt = seqEvt && eb.IsA(op, seqEvt);
            char one[160];
            snprintf(one, sizeof(one), "%s%s x%d%s", chain.empty() ? "" : (depth == 0 ? ", " : " <- "), eb.NameWithNumber(op).c_str(),
                     isEvt ? Field<int32_t>(op, SeqEvent_TriggerCount) : Field<int32_t>(op, SeqOp_ActivateCount),
                     isEvt && !(Field<uint32_t>(op, SeqEvent_Flags) & SeqEvent_bEnabled) ? " (disabled)" : "");
            chain += one;
            ++entries;
        }
        frontier.swap(next);
    }
    out += chain.empty() ? "; fed from outside its sequence" : "; fed by: " + chain;
    return out;
}

void EnemyCensus::Tick() {
    EngineBridge& eb = EngineBridge::Get();
    if (eb.WorldEpoch() != m_epoch) {
        m_epoch = eb.WorldEpoch();
        m_asked.clear();
        m_info.clear();
        m_diagnosed.clear();
        m_clientTraced.clear();
        m_spawnerStartedMs.clear();
        m_hostTraced.clear();
        m_standIns.clear();
        m_standInFailed.clear();
        m_standInsThisMap = 0;
        m_logs = 0;
        m_lastCensus.clear();
        m_nextCensusMs = 0;
    }
    NetManager& net = NetManager::Get();
    if (!net.IsActive() || !eb.InGame() || !eb.InMission() || !eb.WorldSettled()) return;
    const double now = EngineBridge::NowMs();
    if (net.IsHost()) HostTick(now); else ClientTick(now);
}

// ---------------------------------------------------------------------------
// Host
// ---------------------------------------------------------------------------
void EnemyCensus::HostTick(double now) {
    if (NetManager::Get().ConnectedClientCount() == 0 || now < m_nextCensusMs) return;
    m_nextCensusMs = now + kCensusEveryMs;
    EngineBridge& eb = EngineBridge::Get();
    std::map<std::string, int> classes;
    int live = 0;
    for (APawn* p : eb.CollectPawns()) {
        if (!IsCombatPawn(p) || eb.IsDownOrDead(p)) continue;
        ++live;
        ++classes[eb.Name(eb.ClassOf(p))];
    }
    std::string line = "EnemyCensus: host has " + std::to_string(live) + " live enemies";
    std::string list;
    for (auto& [c, n] : classes) list += (list.empty() ? "" : ", ") + c + " x" + std::to_string(n);
    if (!list.empty()) line += " (" + list + ")";
    if (line != m_lastCensus) { m_lastCensus = line; Log(line); }
}

void EnemyCensus::HandleRequest(uint8_t slot, const EnemyInfoRequestPacket& p) {
    NetManager& net = NetManager::Get();
    if (!net.IsHost() || slot == 0 || slot >= kMaxPlayers) return;
    EngineBridge& eb = EngineBridge::Get();
    const int n = std::min<int>(p.count, kMaxEnemyInfoIds);
    for (int i = 0; i < n; ++i) {
        EnemyInfoPacket out{};
        out.netID = p.ids[i];
        APawn* pawn = CombatSync::Get().PawnByNetId(p.ids[i]);
        if (!pawn || eb.IsPendingKill(pawn)) {
            out.flags = EnemyInfoFlags::Unknown;
            net.SendToSlot(slot, CH_COMBAT, out, true);
            continue;
        }
        if (PowerPets::IsSquadPet(pawn)) {                    // v0.18.27: a drone, turret or decoy a player cast
            if (PowerPets::FillInfo(pawn, out)) net.SendToSlot(slot, CH_COMBAT, out, true);   // else PowerPets sends it unasked later
            continue;
        }
        const FVector at = eb.Location(pawn);
        out.x = at.X; out.y = at.Y; out.z = at.Z;
        out.yaw = eb.Rotation(pawn).Yaw;
        CopyToField(out.cls, eb.Name(eb.ClassOf(pawn)));
        if (UObject* arch = Field<UObject*>(pawn, Object_ObjectArchetype)) CopyToField(out.archetype, eb.FullPath(arch, 16));
        if (IsCombatPawn(pawn)) out.flags |= EnemyInfoFlags::Combat;
        UObject* spawner = SpawnerOf(pawn);
        if (spawner) {
            out.flags |= EnemyInfoFlags::FromSpawner;
            out.spawnerActivations = Field<int32_t>(spawner, SeqOp_ActivateCount);
            CopyToField(out.source, Path12(spawner));
            // Our side of the trace, once per spawner and map, to compare with the client's.
            const std::string path = Path12(spawner);
            if (m_hostTraced.insert(path).second && m_logs < kMaxLogsPerMap) {
                ++m_logs;
                Log("EnemyCensus: Player " + std::to_string(slot + 1) + " is missing our " + eb.NameWithNumber(pawn) + " from spawner " + path +
                    "; here: " + SpawnerTrace(spawner));
            }
        } else {
            CopyToField(out.source, Path12(pawn));
            if (m_logs < kMaxLogsPerMap) {
                ++m_logs;
                Log("EnemyCensus: Player " + std::to_string(slot + 1) + " is missing our placed " + Path12(pawn));
            }
        }
        net.SendToSlot(slot, CH_COMBAT, out, true);
    }
}

// ---------------------------------------------------------------------------
// Client
// ---------------------------------------------------------------------------
void EnemyCensus::ClientTick(double now) {
    CombatSync& cs = CombatSync::Get();
    if (!cs.ClientActive()) return;
    NetManager& net = NetManager::Get();
    if (now >= m_nextAskMs) {
        m_nextAskMs = now + kAskEveryMs;
        StandInUpkeep(now);
        EnemyInfoRequestPacket q{};
        // v0.18.27 (PowerPets): a pet's info often comes before the first snapshot that has it; tried again each second
        for (const auto& u : cs.UnmatchedHostEnemies(0.0)) {
            auto it = m_info.find(u.id);
            if (it != m_info.end() && (it->second.flags & EnemyInfoFlags::Pet)) PowerPets::Get().ClientEnsure(it->second);
        }
        for (const auto& u : cs.UnmatchedHostEnemies(kAskAfterMs)) {
            if (auto it = m_info.find(u.id); it != m_info.end()) {
                if (now - u.sinceMs < kMissingAfterMs) continue;     // v0.21.143: known early, but still time for our own copy
                if (!(it->second.flags & EnemyInfoFlags::Pet) && m_diagnosed.insert(u.id).second) Diagnose(it->second);
                // v0.21.190 (E4242-1, me3-qa 004242: 178 ms in one tick, three stand-ins at some 57 ms each): one a tick, the next 150 ms later
                const size_t had = m_standIns.size();
                TrySpawnStandIn(u.id, now);
                if (m_standIns.size() > had) { m_nextAskMs = now + 150.0; break; }
                continue;
            }
            if (m_asked.count(u.id) || q.count >= kMaxEnemyInfoIds) continue;
            m_asked.insert(u.id);
            q.ids[q.count++] = u.id;
        }
        if (q.count) net.SendToHost(CH_COMBAT, q, true);
    }

    if (now >= m_nextCensusMs) {
        m_nextCensusMs = now + kCensusEveryMs;
        const CombatSync::Stats st = cs.GetStats();
        std::map<std::string, int> missing;
        int unknown = 0;
        for (const auto& u : cs.UnmatchedHostEnemies(0.0)) {
            auto it = m_info.find(u.id);
            if (it == m_info.end()) ++unknown; else ++missing[SafeString(it->second.cls)];
        }
        // v0.21.82 (me3-qa 002993): live enemies only, as the host's "host has N live enemies"; the rest of the mirrored pawns apart
        std::string line = "EnemyCensus: host enemies matched here " + std::to_string(st.liveEnemies) + ", missing here " + std::to_string(st.unmatched);
        std::string list;
        for (auto& [c, n] : missing) list += (list.empty() ? "" : ", ") + c + " x" + std::to_string(n);
        if (unknown) list += (list.empty() ? "" : ", ") + std::to_string(unknown) + " not asked yet";
        if (!list.empty()) line += " (" + list + ")";
        line += ", only ours (hidden) " + std::to_string(st.orphaned) + ", stand-ins " + std::to_string(m_standIns.size());
        line += "; also mirrored: " + std::to_string(st.squadmates) + " host-run squadmates, " +
                std::to_string(std::max(0, st.tracked - st.liveEnemies - st.squadmates)) + " dead or pets";
        if (line != m_lastCensus) { m_lastCensus = line; Log(line); }
    }
}

void EnemyCensus::HandleInfo(const EnemyInfoPacket& in) {
    if (!NetManager::Get().IsClient()) return;
    EnemyInfoPacket p = in;
    p.cls[sizeof(p.cls) - 1] = 0;
    p.archetype[sizeof(p.archetype) - 1] = 0;
    p.source[sizeof(p.source) - 1] = 0;
    if (!std::isfinite(p.x) || !std::isfinite(p.y) || !std::isfinite(p.z)) return;
    if (p.flags & EnemyInfoFlags::Unknown) {
        if (m_logs < kMaxLogsPerMap) { ++m_logs; Log("EnemyCensus: the host no longer has enemy " + std::to_string(p.netID)); }
        return;
    }
    m_info[p.netID] = p;
    if (p.flags & EnemyInfoFlags::Pet) { PowerPets::Get().ClientEnsure(p); return; }   // v0.18.27 (sent unasked too)
    // v0.21.143: ClientTick diagnoses it and makes the stand-in once it has been missing for 3 s, as before
}

std::string EnemyCensus::HostClassOf(uint32_t id) const {
    auto it = m_info.find(id);
    return it == m_info.end() ? std::string() : SafeString(it->second.cls);
}

// Why our copy of the host's enemy didn't spawn: our copy of its spawner (or of the placed pawn).
void EnemyCensus::Diagnose(const EnemyInfoPacket& p) {
    EngineBridge& eb = EngineBridge::Get();
    const std::string source = SafeString(p.source);
    const std::string what = "host enemy " + std::to_string(p.netID) + " (" + SafeString(p.cls) + ")";
    if (m_logs >= kMaxLogsPerMap) return;
    if (p.flags & EnemyInfoFlags::FromSpawner) {
        if (!m_clientTraced.insert(source).second) return;    // one trace per spawner
        ++m_logs;
        UObject* f = eb.FindObjectByPath(source, "SFXSeqAct_AIFactory2");
        if (!f) {
            Log("EnemyCensus: " + what + " comes from spawner " + source + " (run " + std::to_string(p.spawnerActivations) +
                "x on the host), which isn't loaded here (its level isn't streamed in for us?)");
            return;
        }
        int ours = 0;
        for (APawn* q : eb.CollectPawns()) if (SpawnerOf(q) == f) ++ours;
        Log("EnemyCensus: " + what + " comes from spawner " + source + ": run " + std::to_string(p.spawnerActivations) +
            "x on the host; here " + SpawnerTrace(f) + "; " + std::to_string(ours) + " of its pawns alive here");
        // v0.18.15 (WORKLIST_2026-10-25 L5; docs/research/ME3_DUMP_FINDINGS_2026-10-25.md §4: the melee hall's troopers spawn
        // only through a run-once gate on a plot bool, which PlotSync had already set from the host, so our gate said "already
        // run"): a spawner the host ran and we never did is started here (its chain follows); stand-ins wait for it 15 s
        if (Field<int32_t>(f, SeqOp_ActivateCount) == 0 && p.spawnerActivations > 0 && ours == 0) {
            PlotSync::Get().ReleaseGates(source);   // v0.21.150: or our own gate, still open, would start this spawner a second time
            Parms::ForceActivateInput fi{ 0 };
            const bool ok = eb.Call(f, "ForceActivateInput", "SequenceOp", &fi);
            m_spawnerStartedMs[source] = EngineBridge::NowMs();
            Log("EnemyCensus: started the host's spawner " + source + " here (it never ran here): " + (ok ? "OK" : "FAILED"));
        }
        return;
    }
    ++m_logs;
    UObject* local = eb.FindObjectByPath(source, "Pawn");
    if (!local) { Log("EnemyCensus: " + what + " is placed (" + source + "); no such pawn here (its level isn't loaded for us, or it was destroyed)"); return; }
    APawn* lp = static_cast<APawn*>(local);
    std::string state;
    if (eb.IsDownOrDead(lp)) state += "dead, ";
    if (Field<uint32_t>(lp, Actor_Flags25C) & Actor_bHidden) state += "hidden, ";
    AController* c = eb.ControllerOf(lp);
    state += c ? std::string("controller ") + eb.Name(eb.ClassOf(c)) : std::string("NO controller (never spawned its AI)");
    const float d = (eb.Location(lp) - FVector(p.x, p.y, p.z)).Size();
    char line[96];
    snprintf(line, sizeof(line), ", %.0f units from the host's", d);
    Log("EnemyCensus: " + what + " is placed (" + source + "); here it is " + state + line + " (our id " +
        std::to_string(CombatSync::Get().NetIdOf(lp)) + ")");
}

void EnemyCensus::TrySpawnStandIn(uint32_t id, double now) {
    (void)now;
    if (!GameState::Get().Settings().enemyStandIns.load() || m_standIns.count(id) || m_standInFailed.count(id)) return;
    auto it = m_info.find(id);
    if (it == m_info.end()) return;
    const EnemyInfoPacket& p = it->second;
    if (p.flags & EnemyInfoFlags::Pet) { PowerPets::Get().ClientEnsure(p); return; }   // v0.18.27: never an enemy stand-in
    bool dead = false;
    if (!(p.flags & EnemyInfoFlags::Combat) || !CombatSync::Get().HostHas(id, &dead) || dead) return;
    if (CombatSync::Get().PawnByNetId(id)) return;            // matched meanwhile
    {                                                          // v0.18.43 (H10): our own pawn from its spawner first
        FVector at0(p.x, p.y, p.z);
        for (const auto& u : CombatSync::Get().UnmatchedHostEnemies(0.0)) if (u.id == id) at0 = u.pos;
        if (AdoptOwnSpawn(id, at0, nullptr)) return;
    }
    {                                                          // v0.18.15 (L5): its spawner was just started here
        auto st = m_spawnerStartedMs.find(SafeString(p.source));
        if (st != m_spawnerStartedMs.end() && EngineBridge::NowMs() - st->second < 15000.0) return;
    }
    if (m_standInsThisMap >= kMaxStandInsPerMap) {
        m_standInFailed.insert(id);
        Log("EnemyCensus: no stand-in for host enemy " + std::to_string(id) + ": " + std::to_string(kMaxStandInsPerMap) + " on this map already");
        return;
    }
    FVector at(p.x, p.y, p.z);
    int32_t yaw = p.yaw;
    for (const auto& u : CombatSync::Get().UnmatchedHostEnemies(0.0)) if (u.id == id) { at = u.pos; yaw = u.yaw; }
    // v0.18.4 (WORKLIST_2026-10-20d S8, X14 "some enemies take no damage, stand-ins' health bars don't work"): a stand-in
    // with no squad has no enemy faction here. It joins the squad of a live enemy copy (the nearest; the same class first).
    EngineBridge& eb = EngineBridge::Get();
    UObject* squad = nullptr;
    float bestD = 1e12f;
    bool bestSame = false;
    for (APawn* q : eb.CollectPawns()) {
        if (!q || SquadManager::Get().IsPartyPawn(q) || CombatSync::IsFriendly(q) || eb.IsDownOrDead(q) || !eb.IsA(q, "BioPawn") || eb.IsA(q, "SFXPawn_Player")) continue;
        UObject* sq = Field<UObject*>(q, BioPawn_Squad);
        if (!sq || !eb.IsLiveObject(sq) || eb.IsPendingKill(sq)) continue;
        const bool same = SafeString(p.cls) == eb.Name(eb.ClassOf(q));
        const float d = (eb.Location(q) - at).Size();
        if ((same && !bestSame) || (same == bestSame && d < bestD)) { squad = sq; bestD = d; bestSame = same; }
    }
    std::string how;
    APawn* standIn = ExtraEnemies::Get().SpawnStandIn(SafeString(p.archetype), at, yaw, &how, squad);
    if (!standIn) {
        m_standInFailed.insert(id);
        Log("EnemyCensus: no stand-in for host enemy " + std::to_string(id) + " (" + SafeString(p.cls) + "): " + how);
        return;
    }
    CombatSync::Get().AdoptNetId(standIn, id);
    m_standIns[id] = standIn;
    ++m_standInsThisMap;
    Log("EnemyCensus: stand-in " + eb.NameWithNumber(standIn) + " for host enemy " + std::to_string(id) + " (" +
        SafeString(p.cls) + ", " + how + (squad ? " (" + eb.NameWithNumber(squad) + ")" : std::string(" (no enemy squad here to join)")) + "; " +
        std::to_string(m_standInsThisMap) + " on this map)");
    MatchMaxHealth(id, standIn, true);
}

// v0.18.4 (S8, X14): a stand-in's max health is the host enemy's, so CombatSync's snapped health shows as the same bar.
// v0.18.15 (WORKLIST_2026-10-25 L5, "unable to damage" stand-ins, segments that blink and come back): only the spawn sets its
// health; the upkeep re-sent the host's health whenever the max hadn't taken, erasing our hits before CombatSync measured them.
void EnemyCensus::MatchMaxHealth(uint32_t id, APawn* standIn, bool setHealth) {
    EngineBridge& eb = EngineBridge::Get();
    float health = 0, healthMax = 0;
    if (!standIn || eb.IsDownOrDead(standIn) || !CombatSync::Get().HostVitals(id, health, healthMax)) return;
    const float mine = eb.GetMaxHealth(standIn);
    if (mine > 0.0f && std::fabs(mine - healthMax) <= 1.0f) return;
    const bool ok = eb.SetMaxHealth(standIn, healthMax);
    if (setHealth && health > 0.0f) eb.SetHealth(standIn, std::max(1.0f, health));
    if (m_standInMaxLogs++ < 12) {
        char line[200];
        snprintf(line, sizeof(line), "EnemyCensus: stand-in %s takes the host enemy %u's max health %.0f (was %.0f)%s", eb.NameWithNumber(standIn).c_str(), id,
                 healthMax, mine, ok ? "" : ": SetMaxHealth FAILED");
        Log(line);
    }
}

// v0.18.43 (WORKLIST_2026-10-31 H10, "enemies do not appear in vent": the Power_Tutorial's SFXSeqAct_AIFactory2_3 drops its
// troopers from the vents, each at one of its 3 spawn points (BioPathPoint_5/7/8, dump BioD_ProMar_210Parking.txt), so our
// spawn of it can be at another point than the host's and stay unmatched; the stand-in stood where the host's trooper was,
// on the floor, and our own trooper from the vent was hidden): our own pawn of the same class from the same spawner, alive
// and unmatched, is that spawn. It takes the host's id (and a stand-in for that id goes first).
bool EnemyCensus::AdoptOwnSpawn(uint32_t id, const FVector& at, APawn* standIn) {
    auto it = m_info.find(id);
    if (it == m_info.end() || !(it->second.flags & EnemyInfoFlags::FromSpawner)) return false;
    const EnemyInfoPacket& p = it->second;
    EngineBridge& eb = EngineBridge::Get();
    const std::string source = SafeString(p.source);
    UObject* f = eb.FindObjectByPath(source, "SFXSeqAct_AIFactory2");
    if (!f) return false;
    float d = 0;
    uint32_t ownId = 0;
    APawn* own = CombatSync::Get().OwnOrphanFrom(f, SafeString(p.cls), at, &d, &ownId);
    if (!own) return false;
    std::string gone;
    if (standIn) {
        gone = "; stand-in " + eb.NameWithNumber(standIn) + " removed";
        Parms::ActorDestroy dd{};
        eb.Call(standIn, "Destroy", "Actor", &dd);
    }
    CombatSync::Get().AdoptOrphan(own, id);
    char line[160];
    snprintf(line, sizeof(line), " (%.0f units from the host's; our id %u had no host match)", d, ownId);
    Log("EnemyCensus: host enemy " + std::to_string(id) + " (" + SafeString(p.cls) + ") is our own " + eb.NameWithNumber(own) +
        " from the same spawner " + source + ", spawned at another of its points" + line + ": it takes the host's id" + gone);
    return true;
}

// A real copy under the host's id replaces the stand-in; a stand-in whose host enemy is gone goes too.
void EnemyCensus::StandInUpkeep(double now) {
    (void)now;
    if (m_standIns.empty()) return;
    EngineBridge& eb = EngineBridge::Get();
    std::vector<APawn*> pawns = eb.CollectPawns();
    for (auto it = m_standIns.begin(); it != m_standIns.end();) {
        const uint32_t id = it->first;
        APawn* standIn = it->second;
        const bool alive = std::find(pawns.begin(), pawns.end(), standIn) != pawns.end();
        if (!alive) { it = m_standIns.erase(it); continue; }
        MatchMaxHealth(id, standIn, false);          // v0.18.4 (S8, X14): its bar reads like the host's; v0.18.15: never its health
        APawn* real = nullptr;
        for (APawn* q : pawns)
            if (q != standIn && !SquadManager::Get().IsPartyPawn(q) && eb.IsA(q, "BioPawn") && CombatSync::Get().NetIdOf(q) == id) { real = q; break; }
        bool dead = false;
        const bool hostHas = CombatSync::Get().HostHas(id, &dead);
        const char* why = real ? "our own copy spawned" : (!hostHas ? "the host's enemy is gone" : nullptr);
        // v0.18.43 (H10): our own pawn from the host enemy's spawner (hidden as "only ours") takes over from the stand-in
        if (!why && !dead && AdoptOwnSpawn(id, eb.Location(standIn), standIn)) { it = m_standIns.erase(it); continue; }
        if (!why) { ++it; continue; }
        Parms::ActorDestroy d{};
        eb.Call(standIn, "Destroy", "Actor", &d);
        Log("EnemyCensus: stand-in " + eb.NameWithNumber(standIn) + " for host enemy " + std::to_string(id) + " removed (" + why + ")");
        it = m_standIns.erase(it);
    }
}

// ---------------------------------------------------------------------------
// Probes
// ---------------------------------------------------------------------------
void EnemyCensus::ProbeCensus() {
    m_lastCensus.clear();
    m_nextCensusMs = 0;
    EngineBridge& eb = EngineBridge::Get();
    int n = 0;
    for (APawn* p : eb.CollectPawns()) {
        if (!IsCombatPawn(p)) continue;
        UObject* f = SpawnerOf(p);
        Log("EnemyCensus:   " + eb.NameWithNumber(p) + " id " + std::to_string(CombatSync::Get().NetIdOf(p)) + (eb.IsDownOrDead(p) ? " (dead)" : "") +
            (f ? " from " + Path12(f) : " placed"));
        if (++n >= 60) break;
    }
    Log("EnemyCensus: " + std::to_string(n) + " fighting pawns here; " + std::to_string(m_standIns.size()) + " stand-ins (census line follows within 5 s in a session)");
}

void EnemyCensus::ProbeTrace(const std::string& path) {
    UObject* f = EngineBridge::Get().FindObjectByPath(path, "SFXSeqAct_AIFactory2");
    Log("EnemyCensus: enemytrace " + path + ": " + (f ? SpawnerTrace(f) : std::string("no such spawner here")));
}

} // namespace ME3Coop
