#include "PortLoot.hpp"

#include <algorithm>
#include <cmath>
#include <cstdlib>
#include <cstdio>
#include <cstring>
#include <sstream>
#include <vector>

#include "Core/Log.hpp"
#include "Network/NetManager.hpp"
#include "Util/Validation.hpp"
#include "PortGame.hpp"
#include "PortSquad.hpp"
#include "PortStateNet.hpp"
#include "StateNet.hpp"

namespace ME3Coop {

using namespace Sdk;

namespace {
constexpr double kScanEveryMs = 3000.0;
constexpr double kPollEveryMs = 250.0;
constexpr double kResendEveryMs = 15000.0;
constexpr float kReach = 1200.0f;          // a player's squadmate this near the pickup may take it (Use range is 512 + slack)
constexpr float kNearMatch = 200.0f;       // a pickup found by position when the path differs
constexpr int kMaxLogs = 200;              // per world
constexpr size_t kMaxPickups = 2000;

float Dist(const FVector& a, const FVector& b) {
    const float dx = a.X - b.X, dy = a.Y - b.Y, dz = a.Z - b.Z;
    return std::sqrt(dx * dx + dy * dy + dz * dz);
}
std::string Pos(const FVector& v) {
    char b[64];
    snprintf(b, sizeof(b), "(%.0f, %.0f, %.0f)", v.X, v.Y, v.Z);
    return b;
}
}

PortLoot& PortLoot::Get() {
    static PortLoot instance;
    return instance;
}

void PortLoot::Initialize() {
    NetManager& net = NetManager::Get();
    net.RegisterHandler(PacketType::PickupRequest, [this](uint8_t slot, const uint8_t* d, size_t) {
        PickupRequestPacket p; memcpy(&p, d, sizeof(p)); HandleRequest(slot, p);
    });
    net.RegisterHandler(PacketType::PickupTaken, [this](uint8_t, const uint8_t* d, size_t) {
        PickupTakenPacket p; memcpy(&p, d, sizeof(p)); HandleTaken(p);
    });
}

void PortLoot::OnSessionEnded() {
    m_takenHashes.clear();
    for (Pickup& p : m_pickups) { p.asked = p.announced = p.hostSaidTaken = false; }
}

void PortLoot::ResetWorld() {
    m_pickups.clear();
    m_takenHashes.clear();
    m_nextScanMs = m_nextPollMs = 0;
    m_nextResendMs = EngineBridge::NowMs() + kResendEveryMs;
    m_logs = 0;
}

void PortLoot::Scan() {
    EngineBridge& eb = EngineBridge::Get();
    const char* clsName = PortGame::LootClassName();
    UClass* cls = clsName ? eb.FindClass(clsName) : nullptr;
    if (!cls) return;
    TArray<UObject*>* objs = eb.GObjects();
    if (!objs || !objs->Data) return;
    // Forget the ones that are gone (their level streamed out).
    m_pickups.erase(std::remove_if(m_pickups.begin(), m_pickups.end(), [&](const Pickup& p) { return !eb.IsLiveAt(p.module, p.gobjIndex); }),
                    m_pickups.end());
    int added = 0;
    for (int32_t i = 0; i < objs->Count && m_pickups.size() < kMaxPickups; ++i) {
        UObject* o = objs->Data[i];
        if (!o || eb.ClassOf(o) != cls || eb.IsPendingKill(o)) continue;
        if (std::any_of(m_pickups.begin(), m_pickups.end(), [&](const Pickup& p) { return p.module == o && p.gobjIndex == i; })) continue;
#if ME_GAME == 1
        PortGame::ForgetLoot(o);   // v0.21.372
#endif
        PortGame::LootInfo li;
        if (!PortGame::ReadLoot(o, li)) continue;          // the class default and orphans have no owner
        Pickup p;
        p.module = o;
        p.gobjIndex = i;
        const std::string path = eb.FullPath(o, 12);
        p.hash = Fnv1a32(path.c_str());
        p.name = eb.NameWithNumber(li.owner);
        p.at = eb.Location(li.owner);
        p.type = li.type;
        p.lastPercent = li.percent;
        // A late scan of a pickup the host already announced (client: the PickupTaken came before we saw it).
        if (m_takenHashes.count(p.hash)) p.hostSaidTaken = p.announced = true;
        m_pickups.push_back(p);
        ++added;
    }
    if (added && m_logs < kMaxLogs) {
        ++m_logs;
        int full = 0;
        for (const Pickup& p : m_pickups) if (p.lastPercent > 0) ++full;
        Log("PortLoot: " + std::to_string(added) + " new pickups seen (" + std::to_string(m_pickups.size()) + " in this world, " +
            std::to_string(full) + " still holding something)");
    }
}

PortLoot::Pickup* PortLoot::Find(uint32_t hash, const FVector& at) {
    for (Pickup& p : m_pickups) if (p.hash == hash) return &p;
    Pickup* best = nullptr;
    float bestD = kNearMatch;
    for (Pickup& p : m_pickups) {
        const float d = Dist(p.at, at);
        if (d < bestD) { bestD = d; best = &p; }
    }
    return best;
}

PortLoot::Pickup* PortLoot::ByListNumber(int n) {
    return (n >= 0 && n < static_cast<int>(m_pickups.size())) ? &m_pickups[n] : nullptr;
}

void PortLoot::Announce(Pickup& p, uint8_t bySlot) {
    p.announced = true;
    m_takenHashes.insert(p.hash);
    PickupTakenPacket out{};
    out.kind = PickupKind::Treasure;
    out.byPlayer = bySlot;
    out.pathHash = p.hash;
    out.x = p.at.X; out.y = p.at.Y; out.z = p.at.Z;
    NetManager::Get().Broadcast(CH_WORLD, out, true);
    if (m_logs < kMaxLogs) {
        ++m_logs;
        Log("PortLoot: " + p.name + " (" + PortGame::LootTypeName(p.type) + ") taken by " +
            (bySlot == 0 ? std::string("us") : "Player " + std::to_string(bySlot + 1)) + ": told the clients (hash " + std::to_string(p.hash) + ")");
    }
}

void PortLoot::ClientTook(Pickup& p) {
    p.asked = true;
    p.askedMs = EngineBridge::NowMs();
    p.noAnswerLogged = false;
    PickupRequestPacket out{};
    out.kind = PickupKind::Treasure;
    out.pathHash = p.hash;
    out.x = p.at.X; out.y = p.at.Y; out.z = p.at.Z;
    NetManager::Get().SendToHost(CH_WORLD, out, true);
    if (m_logs < kMaxLogs) {
        ++m_logs;
        Log("PortLoot: we took " + p.name + " (" + PortGame::LootTypeName(p.type) + ") here: asking the host to take it for the party (hash " +
            std::to_string(p.hash) + "; what our own game gave stays until the host's next save is loaded)");
    }
}

void PortLoot::Poll(double now) {
    if (now < m_nextPollMs) return;
    m_nextPollMs = now + kPollEveryMs;
    EngineBridge& eb = EngineBridge::Get();
    NetManager& net = NetManager::Get();
    for (Pickup& p : m_pickups) {
        if (!eb.IsLiveAt(p.module, p.gobjIndex)) continue;
        PortGame::LootInfo li;
        if (!PortGame::ReadLoot(p.module, li)) continue;
        const int before = p.lastPercent;
        p.lastPercent = li.percent;
        if (before <= 0 || li.percent > 0) continue;
        // It just emptied here.
        // v0.21.371 (me1-qa E4286-2, 004286: 0.5 s after a goto the host's five containers of rooms just unloaded read empty and went out as
        // its takes; the clients' stayed empty, the host's came back full): not a take while its level isn't shown; looked at again next poll
        const std::string path = eb.FullPath(li.owner, 12);
        const std::string level = path.substr(0, path.find('.'));
        const int st = eb.StreamingLevelState(level);
        if (st == 0 || st == 1) {
            p.lastPercent = before;
            if (!p.levelLogged && m_logs < kMaxLogs) {
                ++m_logs;
                p.levelLogged = true;
                Log("PortLoot: " + p.name + " (" + PortGame::LootTypeName(p.type) + ") reads empty with its level " + level +
                    (st == 0 ? " not loaded" : " not shown") + ": not a take (hash " + std::to_string(p.hash) + ")");
            }
            continue;
        }
#if ME_GAME == 1
        if (net.IsHost() && !p.announced) {
            APawn* me = eb.PlayerPawn();
            const float d = me ? Dist(eb.Location(me), p.at) : -1.0f;
            if (me && d > kReach) {
                if (m_logs < kMaxLogs) {
                    ++m_logs;
                    Log("PortLoot: " + p.name + " (" + PortGame::LootTypeName(p.type) + ") reads empty here with our " + eb.NameWithNumber(me) + " " +
                        std::to_string(static_cast<int>(d)) + " units away: not a take of ours, the clients aren't told (hash " + std::to_string(p.hash) + ")");
                }
                continue;
            }
        }
#endif
        if (net.IsHost()) {
            if (!p.announced) Announce(p, 0);
        } else if (!p.hostSaidTaken && !p.asked) {
            // ME1 v0.21.186 (me1-qa 002233: 0.8 s after a probe move of 26248 units, which streamed levels in, two containers read empty
            // here with no Use and the client asked for both; the host refused both by reach, at 15135 and 13848 units): a take needs our
            // own pawn within the host's reach, kReach, as HandleRequest checks; farther, the emptying is the level's, not ours
            APawn* me = eb.PlayerPawn();
            const float d = me ? Dist(eb.Location(me), p.at) : -1.0f;
            if (me && d > kReach) {
                if (m_logs < kMaxLogs) {
                    ++m_logs;
                    Log("PortLoot: " + p.name + " (" + PortGame::LootTypeName(p.type) + ") reads empty here with our " + eb.NameWithNumber(me) + " " +
                        std::to_string(static_cast<int>(d)) + " units away: not a take of ours (a level streaming?), nothing asked (hash " + std::to_string(p.hash) + ")");
                }
                continue;
            }
            ClientTook(p);
        }
    }
    if (net.IsHost() && now >= m_nextResendMs) {   // late loaders: the pickups taken in this world so far
        m_nextResendMs = now + kResendEveryMs;
        if (net.ConnectedClientCount() > 0)
            for (const Pickup& p : m_pickups) {
                if (!p.announced) continue;
                PickupTakenPacket out{};
                out.kind = PickupKind::Treasure;
                out.byPlayer = kSlotNone;
                out.pathHash = p.hash;
                out.x = p.at.X; out.y = p.at.Y; out.z = p.at.Z;
                net.Broadcast(CH_WORLD, out, true);
            }
    }
}

void PortLoot::HandleRequest(uint8_t slot, const PickupRequestPacket& req) {
    NetManager& net = NetManager::Get();
    if (!net.IsHost() || slot == 0 || slot >= kMaxPlayers || req.kind != PickupKind::Treasure) return;
    EngineBridge& eb = EngineBridge::Get();
    const FVector at{req.x, req.y, req.z};
    Pickup* p = Find(req.pathHash, at);
    const std::string who = "Player " + std::to_string(slot + 1);
    if (!p || !eb.IsLiveAt(p->module, p->gobjIndex)) {
        if (m_logs++ < kMaxLogs) Log("PortLoot: " + who + " took a pickup we don't have (hash " + std::to_string(req.pathHash) + " at " + Pos(at) + "): refused");
        return;
    }
    PortGame::LootInfo li;
    if (!PortGame::ReadLoot(p->module, li) || li.percent <= 0) {
        // Already gone here: tell that player (its copy is empty anyway).
        PickupTakenPacket out{};
        out.kind = PickupKind::Treasure;
        out.byPlayer = kSlotNone;
        out.pathHash = p->hash;
        out.x = p->at.X; out.y = p->at.Y; out.z = p->at.Z;
        net.SendToSlot(slot, CH_WORLD, out, true);
        if (m_logs++ < kMaxLogs) Log("PortLoot: " + who + " took " + p->name + ", which was already taken here");
        return;
    }
    // Reach: the squadmate that player controls, if we can see it (a puppet of the client's transform).
    PortSquad& sq = PortSquad::Get();
    APawn* mate = sq.ClaimOf(slot) ? sq.FindCompanion(sq.ClaimOf(slot)) : nullptr;
    std::string reach = "no squadmate of theirs seen here: no reach check";
    if (mate) {
        const float d = Dist(eb.Location(mate), p->at);
        if (d > kReach) {
            if (m_logs++ < kMaxLogs)
                Log("PortLoot: " + who + " took " + p->name + " but its " + eb.NameWithNumber(mate) + " is " + std::to_string(static_cast<int>(d)) +
                    " units away here: refused");
            return;
        }
        reach = "its " + eb.NameWithNumber(mate) + " " + std::to_string(static_cast<int>(d)) + " units away";
    }
    APawn* shepard = eb.PlayerPawn();
    const int before = li.percent;
    const bool called = PortGame::TakeLoot(p->module, shepard);
    PortGame::LootInfo after;
    PortGame::ReadLoot(p->module, after);
    p->lastPercent = after.percent;
    if (m_logs++ < kMaxLogs)
        Log("PortLoot: " + who + " took " + p->name + " (" + PortGame::LootTypeName(p->type) + ", " + std::to_string(before) + "%; " + reach +
            "): OnUsed " + (called ? "ran" : "NOT found") + ", " + (after.percent <= 0 ? "the party has it" : "the game gave nothing (full?)"));
    if (after.percent <= 0) Announce(*p, slot);
}

void PortLoot::HandleTaken(const PickupTakenPacket& msg) {
    NetManager& net = NetManager::Get();
    if (!net.IsClient() || msg.kind != PickupKind::Treasure) return;
    m_takenHashes.insert(msg.pathHash);
    Pickup* p = Find(msg.pathHash, FVector{msg.x, msg.y, msg.z});
    if (!p) return;   // not loaded here yet: the next scan marks it from m_takenHashes
    if (p->hostSaidTaken) return;
    p->hostSaidTaken = true;
    PortGame::LootInfo li;
    const bool had = PortGame::ReadLoot(p->module, li) && li.percent > 0;
    if (had) PortGame::HideLoot(p->module);
    p->lastPercent = 0;
    if (m_logs++ < kMaxLogs) {
        const std::string by = msg.byPlayer == kSlotNone ? std::string("earlier") : msg.byPlayer == 0 ? std::string("by the host") :
                               "by Player " + std::to_string(msg.byPlayer + 1);
        Log("PortLoot: the host says " + p->name + " (" + PortGame::LootTypeName(p->type) + ") was taken " + by + ": " +
            (had ? "emptied ours" : p->asked ? "ours was ours to take (asked)" : "ours was empty"));
    }
}

// v0.21.50 (ME2 automation, salvage rows E3/F6): StateNet compares each pickup's taken state between screens
// ("loot.<actor>.<hash>", a = 1 once it is empty). A client's take the host refused (out of reach, unknown) or a host's take
// whose PickupTaken never arrived stays different and logs a DIVERGE after 5 s.
// v0.21.52 (me2-qa 002043): v0.21.50 reported only the pickups within 6000 units of each screen's own player, so a pickup near
// one player and far from the other was reported on one screen only and never compared. Now both screens report the same set:
// every pickup, and in a world with more than kMaxLootReports the ones nearest the host's Shepard (as each screen sees it).
void PortLoot::ReportStateNet(double now) {
    constexpr double kEveryMs = 2000.0;
    constexpr size_t kMaxLootReports = 200;
    if (now < m_nextReportMs) return;
    m_nextReportMs = now + kEveryMs;
    if (PortStateNet::SceneHere()) return;
    EngineBridge& eb = EngineBridge::Get();
    std::vector<const Pickup*> list;
    list.reserve(m_pickups.size());
    for (const Pickup& p : m_pickups)
        if (p.lastPercent >= 0 && eb.IsLiveAt(p.module, p.gobjIndex)) list.push_back(&p);
    if (list.size() > kMaxLootReports) {
        APawn* host = PortSquad::Get().PawnForSlot(0);
        if (!host || !eb.IsLiveObject(host)) return;
        const FVector at = eb.Location(host);
        std::partial_sort(list.begin(), list.begin() + kMaxLootReports, list.end(),
                          [&](const Pickup* a, const Pickup* b) { return Dist(a->at, at) < Dist(b->at, at); });
        list.resize(kMaxLootReports);
    }
    char hex[16];
    for (const Pickup* p : list) {
        snprintf(hex, sizeof(hex), "%08x", p->hash);
        StateNet::Report("loot." + p->name + "." + hex, StateNet::Field::Loot, p->lastPercent <= 0 ? 1 : 0);
    }
}

void PortLoot::Tick() {
    EngineBridge& eb = EngineBridge::Get();
    if (eb.WorldEpoch() != m_epoch) { m_epoch = eb.WorldEpoch(); ResetWorld(); }
    if (!PortGame::LootClassName()) {
        if (!m_loggedNoLoot && NetManager::Get().IsActive()) {
            m_loggedNoLoot = true;
            Log("PortLoot: this game's loot (BioContainer's loot screen) is not routed through the host yet; each player loots in their own game");
        }
        return;
    }
    if (!NetManager::Get().IsActive() || !eb.InGame() || !eb.WorldSettled()) return;
    const double now = EngineBridge::NowMs();
    if (now >= m_nextScanMs) { m_nextScanMs = now + kScanEveryMs; Scan(); }
    Poll(now);
    ReportStateNet(now);
    // v0.20.23 (ME1 QA's take on E21-4): the host refuses a request silently when the pickup is too far from our squadmate
    // there or unknown to it; say so here, so a test knows to read the host's log.
    if (NetManager::Get().IsClient()) {
        static int s_noAnswerLogs = 0;
        for (Pickup& p : m_pickups) {
            if (!p.asked || p.hostSaidTaken || p.noAnswerLogged || now - p.askedMs < 5000.0) continue;
            p.noAnswerLogged = true;
            if (s_noAnswerLogs++ < 20)
                Log("PortLoot: asked the host for " + p.name + " (hash " + std::to_string(p.hash) + ") 5 s ago, no answer (refused? the host's log says why)");
        }
    }
}

void PortLoot::Probe(const std::string& args) {
    EngineBridge& eb = EngineBridge::Get();
    std::istringstream in(args);
    std::string cmd;
    in >> cmd;
    if (!PortGame::LootClassName()) { Log("PortLoot: cooptest loot: this game has no pickups routed through the host (ME1)"); return; }
    if (cmd.empty() || cmd == "list") {
        std::string all;
        in >> all;
        Scan();
        APawn* me = eb.PlayerPawn();
        const FVector here = me ? eb.Location(me) : FVector{};
        int shown = 0;
        for (size_t i = 0; i < m_pickups.size(); ++i) {
            Pickup& p = m_pickups[i];
            PortGame::LootInfo li;
            const bool ok = eb.IsLiveAt(p.module, p.gobjIndex) && PortGame::ReadLoot(p.module, li);
            if (all != "all" && (!ok || li.percent <= 0)) continue;
            if (shown++ >= 40) break;
            char line[320];
            snprintf(line, sizeof(line), "PortLoot: %zu: %s %s %d%% %s, %.0f units from us, hash %u%s%s%s", i, p.name.c_str(), PortGame::LootTypeName(p.type),
                     ok ? li.percent : -1, ok && li.targetable ? "targetable" : "not targetable", Dist(here, p.at), p.hash,
                     p.announced ? ", announced" : "", p.hostSaidTaken ? ", the host says taken" : "", p.asked ? ", asked" : "");
            Log(line);
        }
        Log("PortLoot: " + std::to_string(m_pickups.size()) + " pickups in this world, " + std::to_string(shown) + " listed" +
            (all == "all" ? "" : " (holding something; `cooptest loot list all` for every one)"));
        return;
    }
    // v0.19.146 (ME2 QA 001077): a pickup by its list number or by its name (`cooptest loot ask StaticMeshActor_562`); a name is
    // stable across runs, a list number depends on what this world loaded first
    std::string which;
    in >> which;
    int n = -1;
    if (!which.empty() && std::all_of(which.begin(), which.end(), [](char c) { return c >= '0' && c <= '9'; })) n = std::atoi(which.c_str());
    else
        for (size_t i = 0; i < m_pickups.size(); ++i)
            if (m_pickups[i].name == which) { n = static_cast<int>(i); break; }
    Pickup* p = ByListNumber(n);
    if (!p || !eb.IsLiveAt(p->module, p->gobjIndex)) { Log("PortLoot: cooptest loot " + cmd + ": no pickup " + which + " (see `cooptest loot list`)"); return; }
    NetManager& net = NetManager::Get();
    if (cmd == "take") {          // host: a request from Player 2
        if (!net.IsHost()) { Log("PortLoot: cooptest loot take: host only (sim host 1)"); return; }
        PickupRequestPacket r{};
        r.kind = PickupKind::Treasure;
        r.pathHash = p->hash;
        r.x = p->at.X; r.y = p->at.Y; r.z = p->at.Z;
        Log("PortLoot: cooptest loot take " + std::to_string(n) + ": as Player 2's request for " + p->name);
        HandleRequest(1, r);
    } else if (cmd == "ask" || cmd == "taken") {   // our own Use of it (OnUsed here); the poll does the rest
        const bool ok = PortGame::TakeLoot(p->module, eb.PlayerPawn());
        Log("PortLoot: cooptest loot " + cmd + " " + std::to_string(n) + ": OnUsed on " + p->name + (ok ? " ran" : " NOT found") +
            "; the next poll reports it");
    } else if (cmd == "hide") {   // client: the host's PickupTaken
        PickupTakenPacket t{};
        t.kind = PickupKind::Treasure;
        t.byPlayer = 0;
        t.pathHash = p->hash;
        t.x = p->at.X; t.y = p->at.Y; t.z = p->at.Z;
        if (!net.IsClient()) { Log("PortLoot: cooptest loot hide: client only (sim client 1)"); return; }
        HandleTaken(t);
    } else {
        Log("PortLoot: cooptest loot [list [all] | take <n|name> | ask <n|name> | hide <n|name> | taken <n|name>]");
    }
}

} // namespace ME3Coop
