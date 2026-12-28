#include "PortCensus.hpp"

#include <algorithm>
#include <cctype>
#include <cmath>
#include <cstdio>
#include <cstring>
#include <map>
#include <vector>

#include "Core/GameInfo.hpp"
#include "Core/Log.hpp"
#include "Network/NetManager.hpp"
#include "Util/Validation.hpp"
#include "GameState.hpp"
#include "LevelData.hpp"
#include "PortCombat.hpp"
#include "PortGame.hpp"
#include "PortScenes.hpp"
#include "PortSquad.hpp"
#include "StateNet.hpp"

namespace ME3Coop {

using namespace Sdk;

namespace {
constexpr double kCensusEveryMs = 5000.0;
constexpr double kAskAfterMs = 3000.0;       // missing this long: ask the host what it is
// v0.20.62 (ME1 review O8, the 3 Nov session's F6.2: 18 enemies missing in Port Hanshan for ~6 s until the census showed their room):
// ME1 asks after 1 s, so the host's answer (and the room it names, ShowSourceLevel) comes ~2 s sooner. ME2 keeps 3 s.
constexpr double kAskAfterMsLE1 = 1000.0;
constexpr double kAskEveryMs = 1000.0;
#if ME_GAME == 2
constexpr double kCatchUpAfterMs = 10000.0;  // v0.21.269: missing this long: past a host start's own wait and its first tries here
constexpr int kMaxCatchUps = 4;              // per spawner and world
#endif
constexpr int kMaxStandInsPerMap = 30;
constexpr int kMaxLogsPerMap = 250;
}
#if ME_GAME == 2
bool g_joinSpawn = true;   // v0.21.269 (F4308-1): see CatchUp. Probe joinspawn 0|1
#endif

PortCensus& PortCensus::Get() {
    static PortCensus instance;
    return instance;
}

void PortCensus::Initialize() {
    NetManager& net = NetManager::Get();
    net.RegisterHandler(PacketType::EnemyInfoRequest, [this](uint8_t slot, const uint8_t* d, size_t) {
        EnemyInfoRequestPacket p; memcpy(&p, d, sizeof(p)); HandleRequest(slot, p);
    });
    net.RegisterHandler(PacketType::EnemyInfo, [this](uint8_t, const uint8_t* d, size_t) {
        EnemyInfoPacket p; memcpy(&p, d, sizeof(p)); HandleInfo(p);
    });
}

void PortCensus::OnSessionEnded() {
    m_asked.clear();
    m_info.clear();
    m_standIns.clear();   // they stay as ordinary (AI-run) enemies; the next map drops them
    m_standInFailed.clear();
    m_spawnersStarted.clear();
#if ME_GAME == 2
    m_catchUps.clear();
    m_catchUpLogged.clear();
#endif
    m_sourceLevelsLogged.clear();
    m_censusShown.clear();
    m_lastCensus.clear();
    m_orphanAsks.clear();
    m_roomAskLogged.clear();
    m_storedSquadLogged.clear();
}

bool PortCensus::IsCombatPawn(APawn* p) const {
    EngineBridge& eb = EngineBridge::Get();
    if (!p || p == eb.PlayerPawn() || !eb.IsA(p, "BioPawn") || !PortCombat::Get().IsAuthorityPawn(p)) return false;
    if (PortSquad::Get().Identify(p)) return false;      // squadmates
    return eb.ControllerOf(p) != nullptr;
}

void PortCensus::Tick() {
    EngineBridge& eb = EngineBridge::Get();
    if (eb.WorldEpoch() != m_epoch) {
        m_epoch = eb.WorldEpoch();
        m_asked.clear();
        m_info.clear();
        m_standIns.clear();
        m_standInFailed.clear();
    m_spawnersStarted.clear();
#if ME_GAME == 2
        m_catchUps.clear();
        m_catchUpLogged.clear();
#endif
        m_standInsThisMap = m_logs = 0;
        m_sourceLevelsLogged.clear();
        m_censusShown.clear();
        m_lastCensus.clear();
        m_orphanAsks.clear();
        m_roomAskLogged.clear();
        m_storedSquadLogged.clear();
        m_nextCensusMs = 0;
    }
    NetManager& net = NetManager::Get();
    if (!net.IsActive() || !eb.InGame() || !(eb.InMission() || PortGame::SoloCombatMap()) || !eb.WorldSettled()) return;   // v0.21.141
    const double now = EngineBridge::NowMs();
    if (net.IsHost()) HostTick(now); else ClientTick(now);
}

void PortCensus::HostTick(double now) {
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
    std::string line = "PortCensus: host has " + std::to_string(live) + " live enemies";
    std::string list;
    for (auto& [c, n] : classes) list += (list.empty() ? "" : ", ") + c + " x" + std::to_string(n);
    if (!list.empty()) line += " (" + list + ")";
    if (line != m_lastCensus) { m_lastCensus = line; Log(line); }
}

namespace PortGame {
static const StandInSupport*& StandInSlot() { static const StandInSupport* s = nullptr; return s; }
const StandInSupport* GetStandInSupport() { return StandInSlot(); }
void RegisterStandInSupport(const StandInSupport* support) { StandInSlot() = support; }
}

std::string PortCensus::InfoArchetype(APawn* pawn) {
    EngineBridge& eb = EngineBridge::Get();
    UObject* arch = pawn ? Field<UObject*>(pawn, Object_ObjectArchetype) : nullptr;
    if (GameInfo::kGameId == 1 && (!arch || strncmp(eb.Name(arch), "Default__", 9) == 0))
        if (UObject* type = PortGame::ActorTypeOf(pawn)) {
            std::string out = "type:" + eb.FullPath(type, 12);
            // v0.20.67: "|side:<faction>" where the game keeps sides on squads (fits in EnemyInfo.archetype's 160)
            const PortGame::StandInSupport* ss = PortGame::GetStandInSupport();
            const std::string side = ss && ss->side ? ss->side(pawn) : std::string();
            if (!side.empty() && out.size() + side.size() + 6 < 159) out += "|side:" + side;
            return out;
        }
    return arch ? eb.FullPath(arch, 12) : std::string();
}

void PortCensus::HandleRequest(uint8_t slot, const EnemyInfoRequestPacket& p) {
    NetManager& net = NetManager::Get();
    if (!net.IsHost() || slot == 0 || slot >= kMaxPlayers) return;
    EngineBridge& eb = EngineBridge::Get();
    const int n = std::min<int>(p.count, kMaxEnemyInfoIds);
    for (int i = 0; i < n; ++i) {
        EnemyInfoPacket out{};
        out.netID = p.ids[i];
        APawn* pawn = PortCombat::Get().PawnByNetId(p.ids[i]);
        if (!pawn || eb.IsPendingKill(pawn)) {
            // v0.20.103 (problem 9): an id we don't send can be a client's pawn it hid because our streaming took the room out
            // (loaded, not shown here): keep that room shown instead of "unknown"
            std::string what;
            const bool kept = PortCombat::Get().KeepRoomOfClientEnemy(slot, p.ids[i], EngineBridge::NowMs(), what);
            if (m_logs < kMaxLogsPerMap && m_roomAskLogged.insert(p.ids[i]).second) {
                ++m_logs;
                Log("PortCensus: Player " + std::to_string(slot + 1) + " has enemy " + std::to_string(p.ids[i]) + " in play, which we don't send: " +
                    what + (kept ? ": its room is kept shown" : ""));
            }
            if (kept) continue;
            // v0.21.130 (ME1 D2): a client kills a once-matched copy on this answer, so it goes only when our pawn is dead or gone,
            // not when it is alive in a room we don't have loaded (its room may come back)
            const bool deadOrGone = what == "no pawn of ours has that id" || (what.size() >= 13 && what.compare(what.size() - 13, 13, " is dead here") == 0);
            if (GameInfo::kGameId == 1 && !deadOrGone) continue;
            out.flags = EnemyInfoFlags::Unknown;
            net.SendToSlot(slot, CH_COMBAT, out, true);
            continue;
        }
        const FVector at = eb.Location(pawn);
        out.x = at.X; out.y = at.Y; out.z = at.Z;
        out.yaw = eb.Rotation(pawn).Yaw;
        CopyToField(out.cls, eb.Name(eb.ClassOf(pawn)));
        CopyToField(out.archetype, InfoArchetype(pawn));   // v0.20.65: ME1 sends the actor type
        if (IsCombatPawn(pawn)) out.flags |= EnemyInfoFlags::Combat;
        const std::string key = PortCombat::Get().FactoryKeyOf(pawn);
        if (!key.empty()) out.flags |= EnemyInfoFlags::FromSpawner;
        CopyToField(out.source, key.empty() ? eb.FullPath(pawn, 12) : key);
        // v0.20.75 (census WORKLIST_2026-11-07 E, ME3 v0.18.15 L5): how often our spawner ran, so a client whose run-once gate
        // read the plot bool PlotSync had already copied (and never spawned) can start its own
        if (!key.empty())
            if (UObject* f = eb.FindObjectByPath(key.substr(0, key.find('|')), "SequenceOp")) out.spawnerActivations = Field<int32_t>(f, SeqOp_ActivateCount);
        if (m_logs < kMaxLogsPerMap) {
            ++m_logs;
            Log("PortCensus: Player " + std::to_string(slot + 1) + " is missing our " + eb.NameWithNumber(pawn) + " (" +
                (key.empty() ? "placed " + eb.FullPath(pawn, 12) : "from spawner " + key) + ")");
        }
        net.SendToSlot(slot, CH_COMBAT, out, true);
    }
}

void PortCensus::ClientTick(double now) {
    PortCombat& pc = PortCombat::Get();
    if (!pc.ClientActive()) return;
    NetManager& net = NetManager::Get();
    if (now >= m_nextAskMs) {
        m_nextAskMs = now + kAskEveryMs;
        StandInUpkeep();
        if (!m_censusShown.empty()) ReleaseShownLevels();   // v0.21.179
        EnemyInfoRequestPacket q{};
        // v0.21.148 (me2-qa 003309, ME2 N7DriveBy): while the squad is stored (a vehicle section: PortGame::SoloCombatMap without a
        // mission squad), a host pawn that isn't a fighter is a squadmate the host's claim swap let go; its BioH level stays closed
        const bool squadStored = !EngineBridge::Get().InMission() && PortGame::SoloCombatMap();
        for (const auto& u : pc.UnmatchedHostEnemies(GameInfo::kGameId == 1 ? kAskAfterMsLE1 : kAskAfterMs)) {
            if (auto it = m_info.find(u.id); it != m_info.end()) {
                const bool fighter = (it->second.flags & EnemyInfoFlags::Combat) != 0;
                if (fighter || !squadStored) ShowSourceLevel(u.id, now);
                else if (m_logs < kMaxLogsPerMap && m_storedSquadLogged.insert(u.id).second) {
                    ++m_logs;
                    Log("PortCensus: the host's " + SafeString(it->second.cls) + " (" + std::to_string(u.id) +
                        ") is a squadmate, not a fighter, and our squad is stored here: its level stays closed");
                }
                TryStandIn(u.id);
                continue;
            }
            if (m_asked.count(u.id) || q.count >= kMaxEnemyInfoIds) continue;
            m_asked.insert(u.id);
            q.ids[q.count++] = u.id;
        }
        // v0.20.103 (problem 9, ME1): the pawns we hid because the host has no such pawn are named to the host every 5 s (each up to
        // 6 times in a world): the host keeps their room shown when its streaming had only hidden it
        if (GameInfo::kGameId == 1)
            for (uint32_t id : pc.HiddenOrphanIds()) {
                if (q.count >= kMaxEnemyInfoIds) break;
                OrphanAsk& a = m_orphanAsks[id];
                if (a.count >= 6 || (a.lastMs > 0 && now - a.lastMs < 5000.0)) continue;
                if (++a.count == 1 && m_logs < kMaxLogsPerMap) {
                    ++m_logs;
                    Log("PortCensus: asking the host to show the room of our hidden enemy " + std::to_string(id) + " (the host has no such pawn in play)");
                }
                a.lastMs = now;
                q.ids[q.count++] = id;
            }
        if (q.count) net.SendToHost(CH_COMBAT, q, true);
#if ME_GAME == 2
        if (g_joinSpawn && EngineBridge::Get().InMission())   // v0.21.269
            for (const auto& u : pc.UnmatchedHostEnemies(kCatchUpAfterMs))
                if (auto it = m_info.find(u.id); it != m_info.end()) CatchUp(it->second);
#endif
    }
    if (now >= m_nextCensusMs) {
        m_nextCensusMs = now + kCensusEveryMs;
        const PortCombat::Stats st = pc.GetStats();
        std::map<std::string, int> missing, others;
        int unknown = 0, total = 0, otherTotal = 0;
        for (const auto& u : pc.UnmatchedHostEnemies(0.0)) {
            auto it = m_info.find(u.id);
            // v0.21.148 (me2-qa 003309): a host pawn its answer doesn't call a fighter (an unclaimed squadmate; ME1: a pawn with no controller) is listed apart
            if (it != m_info.end() && !(it->second.flags & EnemyInfoFlags::Combat)) { ++otherTotal; ++others[SafeString(it->second.cls)]; continue; }
            ++total;
            if (it == m_info.end()) ++unknown; else ++missing[SafeString(it->second.cls)];
        }
        std::string line = "PortCensus: host enemies matched here " + std::to_string(st.tracked) + ", missing here " + std::to_string(total);
        std::string list;
        for (auto& [c, n] : missing) list += (list.empty() ? "" : ", ") + c + " x" + std::to_string(n);
        if (unknown) list += (list.empty() ? "" : ", ") + std::to_string(unknown) + " not asked yet";
        if (!list.empty()) line += " (" + list + ")";
        if (otherTotal) {
            std::string ol;
            for (auto& [c, n] : others) ol += (ol.empty() ? "" : ", ") + c + " x" + std::to_string(n);
            line += ", non-fighters not here " + std::to_string(otherTotal) + " (" + ol + ")";
        }
        line += ", only ours (hidden) " + std::to_string(st.orphaned) + ", stand-ins " + std::to_string(m_standIns.size());
        if (line != m_lastCensus) { m_lastCensus = line; Log(line); }
    }
}

#if ME_GAME == 2
// v0.21.269 (me2-qa 004308, 004309, F4308-1: two enemies alive at a join were missing on the joiner for 60 s, until the host killed them): the
// host's starts go to those connected at that moment, and since v0.21.267 our own chain can't run a spawner. So for a host enemy from
// a spawner, missing here for 10 s: first a pawn of ours from the same spawner that the host doesn't know takes its number; if there is
// none, the spawner is started here the way a host start is. A pawn too many (the host's is dead already) stays hidden, as any other.
void PortCensus::CatchUp(const EnemyInfoPacket& p) {
    if (!(p.flags & EnemyInfoFlags::FromSpawner) || !(p.flags & EnemyInfoFlags::Combat) || p.spawnerActivations <= 0) return;
    PortCombat& pc = PortCombat::Get();
    if (pc.PawnByNetId(p.netID)) return;
    const std::string key = SafeString(p.source);
    const std::string factory = key.substr(0, key.find('|'));
    if (const std::string taken = pc.TakeHostKey(key, p.netID); !taken.empty()) {
        Log("PortCensus: our " + taken + " is the host's enemy " + std::to_string(p.netID) + ", " + key);
        return;
    }
    UObject* f = EngineBridge::Get().FindObjectByPath(factory, "SequenceOp");
    if (!f) return;   // its level isn't here yet: asked for by ShowSourceLevel
    const int hostRuns = p.spawnerActivations, most = std::min(hostRuns, kMaxCatchUps);
    const uint32_t id = p.netID;
    int& runs = m_catchUps[factory];
    if (runs >= most) return;
    std::string why;
    if (!PortScenes::Get().CatchUpSpawner(f, why)) {
        if (m_catchUpLogged.insert(id).second)
            Log("PortCensus: the host's enemy " + std::to_string(p.netID) + " is missing here; its spawner " + factory + " isn't started now: " + why);
        return;
    }
    ++runs;
    Log("PortCensus: the host's enemy " + std::to_string(p.netID) + " (" + key + ") has been missing here for 10 s: its spawner is started here (" +
        std::to_string(runs) + " of at most " + std::to_string(most) + "; it ran " +
        std::to_string(hostRuns) + "x on the host)");
}
#endif

void PortCensus::HandleInfo(const EnemyInfoPacket& in) {
    if (!NetManager::Get().IsClient()) return;
    EnemyInfoPacket p = in;
    p.cls[sizeof(p.cls) - 1] = 0;
    p.archetype[sizeof(p.archetype) - 1] = 0;
    p.source[sizeof(p.source) - 1] = 0;
    if (!std::isfinite(p.x) || !std::isfinite(p.y) || !std::isfinite(p.z)) return;
    if (p.flags & EnemyInfoFlags::Unknown) {
        auto oa = m_orphanAsks.find(p.netID);
        if (oa != m_orphanAsks.end()) {   // v0.20.103: one of our hidden ones: the host has no live pawn with its id in a loaded room
            if (PortCombat::Get().KillOrphan(p.netID)) return;   // v0.21.130 (ME1 D2): it was the host's once, so the host's is dead
            if (oa->second.count == 1 && m_logs < kMaxLogsPerMap) {
                ++m_logs;
                Log("PortCensus: the host has no live enemy " + std::to_string(p.netID) + " in a loaded room: ours stays hidden");
            }
            return;
        }
        if (m_logs < kMaxLogsPerMap) { ++m_logs; Log("PortCensus: the host no longer has enemy " + std::to_string(p.netID)); }
        return;
    }
    m_info[p.netID] = p;
    if (m_logs < kMaxLogsPerMap) {
        ++m_logs;
        const std::string source = SafeString(p.source);
        std::string here;
        if (p.flags & EnemyInfoFlags::FromSpawner) {
            const std::string factory = source.substr(0, source.find('|'));
            here = EngineBridge::Get().FindObjectByPath(factory, "SequenceOp") ? "its spawner is here (it hasn't spawned it, or spawned it under another id)"
                                                                                : "its spawner isn't loaded here (its level isn't streamed in for us?)";
        } else {
            here = EngineBridge::Get().FindObjectByPath(source, "Pawn") ? "the placed pawn is here under another id or dead/hidden"
                                                                         : "no such placed pawn here (its level isn't loaded for us, or it was destroyed)";
        }
        Log("PortCensus: host enemy " + std::to_string(p.netID) + " (" + SafeString(p.cls) + ") comes from " + source + "; " + here);
    }
#if ME_GAME == 2
    if (!g_joinSpawn) StartGatedSpawner(p);   // v0.21.269: else CatchUp, from ClientTick
#else
    StartGatedSpawner(p);
#endif
    TryStandIn(p.netID);
}

// v0.20.79: our plot table's bool at index `idx` (0/1), -1 if the table can't be read
bool PortCensus::PlotBoolHere(uint32_t idx, int& bit) {
    bit = -1;
    UObject* t = PortGame::PlotTable();
    if (!t) return false;
    auto& b = Field<TArray<uint32_t>>(t, GlobalVars_BoolVariables);
    if (!b.Data || b.Count <= 0 || idx / 32 >= static_cast<uint32_t>(b.Count) || !IsValidReadPtr(b.Data, b.Count * 4u)) return false;
    bit = static_cast<int>((b.Data[idx / 32] >> (idx % 32)) & 1u);
    return true;
}

// v0.20.75 (census WORKLIST_2026-11-07 E; ME3 v0.18.15 L5, docs/research/census/LE1/gates.tsv: 705 run-once gates in ME1): a host
// enemy from a spawner the host ran while ours never did, with none of its pawns here, is usually behind a run-once gate whose plot
// bool PlotSync copied from the host before our chain reached it ("already done" here). Our spawner is started once (its chain follows).
void PortCensus::StartGatedSpawner(const EnemyInfoPacket& p) {
    if (!(p.flags & EnemyInfoFlags::FromSpawner) || p.spawnerActivations <= 0) return;
    EngineBridge& eb = EngineBridge::Get();
    const std::string source = SafeString(p.source);
    const std::string factory = source.substr(0, source.find('|'));
    if (factory.empty() || m_spawnersStarted.count(factory)) return;
    UObject* f = eb.FindObjectByPath(factory, "SequenceOp");
    if (!f) return;
    const int32_t here = Field<int32_t>(f, SeqOp_ActivateCount);
    int ours = 0;
    for (APawn* q : eb.CollectPawns()) {
        const std::string k = PortCombat::Get().FactoryKeyOf(q);
        if (!k.empty() && k.compare(0, factory.size(), factory) == 0 && (k.size() == factory.size() || k[factory.size()] == '|')) ++ours;
    }
    if (here != 0 || ours != 0) return;
    // v0.20.79 (census #3, user decisions 7 Nov ~23:10 (ME1) and 8 Nov ~00:15 (ME2), option A): start it only when the level
    // data names it as a run-once gate's target and our copy of that plot bool is already set (the gate here would say
    // "already done"). A client merely behind the host still has its own chain to come, so its spawner is left to it.
    {
        const std::string full = eb.FullPath(f, 32);
        const LevelData::Gate* gate = LevelData::GateTargeting(full);
        if (!gate) {
            m_spawnersStarted.insert(factory);
            Log("PortCensus: the host's spawner " + factory + " ran " + std::to_string(p.spawnerActivations) +
                "x there and never here; no run-once gate guards it (level data), so our own chain is left to start it");
            return;
        }
        int bit = -1;
        if (!PlotBoolHere(gate->plotBool, bit) || bit != 1) {
            Log("PortCensus: the host's spawner " + factory + " is guarded by plot bool " + std::to_string(gate->plotBool) + ", which is " +
                (bit < 0 ? std::string("unreadable") : std::string("not set")) + " here: our gate can still run it, not started");
            return;   // asked again with the next info for that enemy
        }
        Log("PortCensus: the host's spawner " + factory + " is the target of a run-once gate on plot bool " + std::to_string(gate->plotBool) +
            (gate->clearedElsewhere ? " (cleared elsewhere)" : "") + ", already set here (from the host)");
    }
    m_spawnersStarted.insert(factory);
    Parms::ForceActivateInput fi{ 0 };
    const bool ok = eb.Call(f, "ForceActivateInput", "SequenceOp", &fi);
    Log("PortCensus: started the host's spawner " + factory + " here: it ran " + std::to_string(p.spawnerActivations) +
        "x on the host and never here (a run-once gate whose plot bool came from the host first?): " + (ok ? "OK" : "FAILED"));
}

// v0.20.9 (ME1 000480): a client's streaming follows its own pawns, so a room the host's Shepard walked into can stay hidden
// (or unloaded) here, and the pawns placed in it never join our PawnList (BIOA_END80_14_DSG's BioPawn_25 and BioPawn_0 stayed
// "missing here" for 5 min). While the host has an enemy from a level that isn't shown here, ask that level loaded and shown
// (PortSquad::ShowLevel: gives up on a level our game hides again 6 times in 30 s).
APawn* PortCensus::NearestStandIn(const FVector& from, const std::string& classPart) const {
    EngineBridge& eb = EngineBridge::Get();
    APawn* best = nullptr;
    float bestD = 0.0f;
    auto lower = [](std::string s) { for (char& c : s) c = static_cast<char>(tolower(static_cast<unsigned char>(c))); return s; };
    const std::string want = lower(classPart);
    for (const auto& [id, p] : m_standIns) {
        if (!p || !eb.IsLiveObject(p) || eb.IsPendingKill(p)) continue;
        const std::string cls = lower(eb.Name(eb.ClassOf(p))) + " " + lower(eb.FNameToString(eb.TagOf(p)));
        UObject* type = PortGame::ActorTypeOf(p);
        const std::string all = cls + " " + (type ? lower(eb.Name(type)) : std::string());
        if (want.empty() ? all.find("turret") != std::string::npos : all.find(want) == std::string::npos) continue;
        const float d = (eb.Location(p) - from).Size();
        if (!best || d < bestD) { best = p; bestD = d; }
    }
    return best;
}

void PortCensus::ShowSourceLevel(uint32_t id, double now) {
    auto it = m_info.find(id);
    if (it == m_info.end()) return;
    if (m_holdRooms) {   // v0.20.70: the probe's hold
        if (!m_holdLogged) { m_holdLogged = true; Log("PortCensus: rooms of missing host enemies are held (cooptest census hold on): not shown"); }
        return;
    }
    EngineBridge& eb = EngineBridge::Get();
    const std::string source = SafeString(it->second.source);
    const std::string path = (it->second.flags & EnemyInfoFlags::FromSpawner) ? source.substr(0, source.find('|')) : source;
    const std::string pkg = path.substr(0, path.find('.'));
    if (pkg.empty() || pkg == path) return;
    const int state = eb.StreamingLevelState(pkg);
    if (state == -1) {   // the persistent level or no such streaming level here
        if (m_sourceLevelsLogged.insert(pkg).second)
            Log("PortCensus: host enemy " + std::to_string(id) + " comes from " + pkg + ", which is no streaming level here; nothing to show");
        return;
    }
    if (state == 2) {
        if (m_sourceLevelsLogged.insert(pkg).second)
            Log("PortCensus: host enemy " + std::to_string(id) + " comes from " + pkg + ", which is shown here; its pawn isn't ours to match " +
                "(dead, or not in the pawn list)");
        return;
    }
    if (PortSquad::Get().ShowLevel(pkg, "the host has its enemy " + std::to_string(id) + " (" + SafeString(it->second.cls) + ")", now))
        m_censusShown[pkg] = 0;
}

// v0.21.179 (me2-qa 003450): a level shown above follows the host's own unload of it. Each ask period: the host's streaming state
// for it (StateNet "stream.<pkg>", ME2 only so far); once it is out on the host (not loaded) for two checks in a row, the same here.
// No host value: left alone (and kept in the list).
void PortCensus::ReleaseShownLevels() {
    EngineBridge& eb = EngineBridge::Get();
    UObject* wi = eb.WorldInfo();
    UObject* pc = eb.PC();
    if (!wi || !pc) return;
    for (auto it = m_censusShown.begin(); it != m_censusShown.end();) {
        std::string lower = it->first;
        for (char& c : lower) c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
        int32_t host[3] = {};
        if (!StateNet::PeerValue(kSlotHost, "stream." + lower, StateNet::Field::Custom, host) || (host[0] & 1)) { it->second = 0; ++it; continue; }
        if (++it->second < 2) { ++it; continue; }
        auto& levels = Field<TArray<UObject*>>(wi, WorldInfo_StreamingLevels);
        UObject* ls = nullptr;
        for (int i = 0; levels.Data && i < levels.Count && i < 1024 && !ls; ++i)
            if (levels.Data[i] && _stricmp(eb.FNameToString(Field<FNameRaw>(levels.Data[i], LevelStreaming_PackageName)).c_str(), it->first.c_str()) == 0)
                ls = levels.Data[i];
        bool called = false;
        if (ls) {
            Parms::UpdateLevelStreaming u{ Field<FNameRaw>(ls, LevelStreaming_PackageName), 0u, 0u, 0u };
            called = eb.Call(pc, "ClientUpdateLevelStreamingStatus", "PlayerController", &u);
        }
        Log("PortCensus: " + it->first + " was shown here for the host's enemies; the host has it out now: the same here " +
            (!ls ? std::string("(no such streaming level)") : called ? std::string("(OK)") : std::string("FAILED")));
        it = m_censusShown.erase(it);
    }
}

APawn* PortCensus::SpawnCopy(UObject* archetype, UObject* actorType, const FVector& origin, int32_t yaw, std::string* how) {
    EngineBridge& eb = EngineBridge::Get();
    APawn* spawner = eb.PlayerPawn();
    UClass* cls = archetype ? eb.ClassOf(archetype) : nullptr;
    if (!archetype || !cls || !spawner) { if (how) *how = "no archetype/class"; return nullptr; }
    if (!actorType) { if (how) *how = "no actor type (a spawn without one crashed ME2, RUNT 000108)"; return nullptr; }
    const double y = yaw * (6.283185307179586 / 65536.0);
    const float offsets[3][2] = { { 0.0f, 0.0f }, { 0.0f, 140.0f }, { -160.0f, 0.0f } };   // the spot, right, behind
    APawn* pawn = nullptr;
    std::string tried;
    for (int i = 0; i < 4 && !pawn; ++i) {   // the fourth: the first spot ignoring collision
        const auto& o = offsets[i < 3 ? i : 0];
        const float fx = static_cast<float>(std::cos(y)), fy = static_cast<float>(std::sin(y));
        const FVector at(origin.X + fx * o[0] - fy * o[1], origin.Y + fy * o[0] + fx * o[1], origin.Z + (i == 3 ? 40.0f : 0.0f));
        Parms::ActorSpawn p{};
        p.SpawnClass = cls;
        p.SpawnLocation = { at.X, at.Y, at.Z };
        p.SpawnRotation = { 0, yaw, 0 };
        // v0.20.64 (ME1 QA's 000855: `cooptest spawncopy` of a krogan with its archetype as the template crashed ME1 at
        // MassEffect1.exe+0x409916, writing 0x100000008, under SFXPawn_Player.Spawn): ME1 spawns characters the way its
        // BioSPGame.SpawnPawn does, by class with no template and the look from pActorType (the probe shepcopy, v0.20.37).
        p.ActorTemplate = GameInfo::kGameId == 1 ? nullptr : archetype;
        p.pActorType = actorType;
        p.bNoCollisionFail = i == 3 ? 1 : 0;
        eb.Call(spawner, "Spawn", "Actor", &p);
        pawn = static_cast<APawn*>(p.ReturnValue);
        char spot[80];
        snprintf(spot, sizeof(spot), "%s(%.0f, %.0f, %.0f)%s", tried.empty() ? "" : ", ", at.X, at.Y, at.Z, i == 3 ? " ignoring collision" : "");
        tried += spot;
    }
    if (!pawn) { if (how) *how = "Actor.Spawn returned None at " + tried; return nullptr; }
    if (!eb.ControllerOf(pawn)) eb.Call(pawn, "SpawnDefaultController", "Pawn", nullptr);
    AController* c = eb.ControllerOf(pawn);
    if (how) *how = std::string("controller ") + (c ? eb.Name(eb.ClassOf(c)) : "NONE");
    return pawn;
}

void PortCensus::TryStandIn(uint32_t id) {
    if (!GameState::Get().Settings().enemyStandIns.load() || m_standIns.count(id) || m_standInFailed.count(id)) return;
    // v0.19.1: off in ME2. Actor.Spawn of a copy of a host enemy crashed ME2 inside the engine (RUNT 000108 and 000109,
    // MassEffect2.exe+0x58486b, with and without the pawn type); the census still says what is missing. v0.20.62 (user decision
    // D3, 6 Nov ~16:10: "try them in ME1, behind a setting, off by default"): ME1 tries them when the setting is on (its default is
    // off in the ports, GameState.hpp); never with a live actor as the template (ME1 v0.20.34) and only with an actor type.
    if (GameInfo::kGameId == 2) {
        m_standInFailed.insert(id);
        Log("PortCensus: no stand-in for host enemy " + std::to_string(id) + ": stand-ins are off in this game (spawning an enemy copy crashed ME2)");
        return;
    }
    auto it = m_info.find(id);
    if (it == m_info.end()) return;
    const EnemyInfoPacket& p = it->second;
    bool dead = false;
    PortCombat& pc = PortCombat::Get();
    if (!(p.flags & EnemyInfoFlags::Combat) || !pc.HostHas(id, &dead) || dead || pc.PawnByNetId(id)) return;
    if (m_standInsThisMap >= kMaxStandInsPerMap) {
        m_standInFailed.insert(id);
        Log("PortCensus: no stand-in for host enemy " + std::to_string(id) + ": " + std::to_string(kMaxStandInsPerMap) + " on this map already");
        return;
    }
    // v0.21.366: each costs some 57 ms in ME3, so one at a time; ClientTick takes the next one 150 ms later
    const double now = EngineBridge::NowMs();
    if (now < m_nextStandInMs) { m_nextAskMs = std::min(m_nextAskMs, m_nextStandInMs); return; }
    m_nextStandInMs = now + 150.0;
    EngineBridge& eb = EngineBridge::Get();
    FVector at(p.x, p.y, p.z);
    int32_t yaw = p.yaw;
    for (const auto& u : pc.UnmatchedHostEnemies(0.0)) if (u.id == id) { at = u.pos; yaw = u.yaw; }
    const std::string archPath = SafeString(p.archetype);
    UObject* arch = nullptr;
    UObject* type = nullptr;   // the actor type of a pawn of ours made from the same archetype
    std::string side;          // v0.20.67: the host's side for it (ME1: its squad's faction)
    if (archPath.compare(0, 5, "type:") == 0) {
        // v0.20.65 (ME1 QA's 000859: the stand-in took a friendly NPC's look and a plain BioAiController, "Geth Trooper / Talk"):
        // ME1's placed pawns share the archetype Default__BioPawn, so the host sends the enemy's own actor type; the class is its
        // class's default object (ME1 spawns by class with no template)
        const size_t bar = archPath.find("|side:");
        side = bar == std::string::npos ? std::string() : archPath.substr(bar + 6);
        type = eb.FindObjectByPath(archPath.substr(5, bar == std::string::npos ? std::string::npos : bar - 5), nullptr);
        UClass* cls = eb.FindClass(p.cls);
        arch = cls ? eb.FindDefaultObject(cls) : nullptr;
        if (!type) {
            m_standInFailed.insert(id);
            Log("PortCensus: no stand-in for host enemy " + std::to_string(id) + ": its actor type " + archPath.substr(5) + " isn't loaded here");
            return;
        }
    } else {
        arch = archPath.empty() ? nullptr : eb.FindObjectByPath(archPath, "Pawn");
        for (APawn* q : eb.CollectPawns()) if (arch && Field<UObject*>(q, Object_ObjectArchetype) == arch && (type = PortGame::ActorTypeOf(q))) break;
    }
    std::string how;
    APawn* standIn = arch ? SpawnCopy(arch, type, at, yaw, &how) : nullptr;
    if (!arch) how = "archetype " + archPath + " not loaded here";
    if (!standIn) {
        m_standInFailed.insert(id);
        Log("PortCensus: no stand-in for host enemy " + std::to_string(id) + " (" + SafeString(p.cls) + "): " + how);
        return;
    }
    pc.AdoptNetId(standIn, id);
    if (!side.empty())
        if (const PortGame::StandInSupport* ss = PortGame::GetStandInSupport(); ss && ss->join) how += "; " + ss->join(standIn, side);
    m_standIns[id] = standIn;
    ++m_standInsThisMap;
    Log("PortCensus: stand-in " + eb.NameWithNumber(standIn) + " for host enemy " + std::to_string(id) + " (" + SafeString(p.cls) + ", " + how +
        "; " + std::to_string(m_standInsThisMap) + " on this map)");
    if (const PortGame::StandInSupport* ss = PortGame::GetStandInSupport(); ss && ss->describe)   // v0.20.68
        Log("PortCensus: stand-in " + eb.NameWithNumber(standIn) + ": " + ss->describe(standIn));
}

// A real copy under the host's id replaces the stand-in; a stand-in whose host enemy is gone goes too.
void PortCensus::StandInUpkeep() {
    if (m_standIns.empty()) return;
    EngineBridge& eb = EngineBridge::Get();
    std::vector<APawn*> pawns = eb.CollectPawns();
    for (auto it = m_standIns.begin(); it != m_standIns.end();) {
        const uint32_t id = it->first;
        APawn* standIn = it->second;
        if (std::find(pawns.begin(), pawns.end(), standIn) == pawns.end()) { it = m_standIns.erase(it); continue; }
        APawn* real = nullptr;
        for (APawn* q : pawns)
            if (q != standIn && PortCombat::Get().IsAuthorityPawn(q) && PortCombat::Get().NetIdOf(q) == id) { real = q; break; }
        const bool hostHas = PortCombat::Get().HostHas(id, nullptr);
        const char* why = real ? "our own copy spawned" : (!hostHas ? "the host's enemy is gone" : nullptr);
        if (!why) { ++it; continue; }
        Parms::BoolReturn d{};
        eb.Call(standIn, "Destroy", "Actor", &d);
        Log("PortCensus: stand-in " + eb.NameWithNumber(standIn) + " for host enemy " + std::to_string(id) + " removed (" + why + ")");
        it = m_standIns.erase(it);
    }
}

void PortCensus::ProbeCensus() {
    m_lastCensus.clear();
    m_nextCensusMs = 0;
    EngineBridge& eb = EngineBridge::Get();
    int n = 0, keyed = 0;
    for (APawn* p : eb.CollectPawns()) {
        if (!IsCombatPawn(p)) continue;
        const std::string key = PortCombat::Get().FactoryKeyOf(p);
        if (!key.empty()) ++keyed;
        if (++n <= 40)
            Log("PortCensus:   " + eb.NameWithNumber(p) + " id " + std::to_string(PortCombat::Get().NetIdOf(p)) + (eb.IsDownOrDead(p) ? " (dead)" : "") +
                (key.empty() ? " placed" : " from " + key));
    }
    Log("PortCensus: " + std::to_string(n) + " fighting pawns here, " + std::to_string(keyed) + " with a spawner id; " +
        std::to_string(m_standIns.size()) + " stand-ins");
}

} // namespace ME3Coop
