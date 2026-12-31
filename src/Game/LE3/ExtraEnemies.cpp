#include "ExtraEnemies.hpp"

#include <algorithm>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>

#include "Core/Log.hpp"
#include "Network/NetManager.hpp"
#include "Util/Validation.hpp"
#include "CombatSync.hpp"
#include "GameState.hpp"
#include "SquadManager.hpp"

namespace ME3Coop {

using namespace Sdk;

static constexpr int kMaxExtrasPerWorld = 40;

ExtraEnemies& ExtraEnemies::Get() {
    static ExtraEnemies instance;
    return instance;
}

void ExtraEnemies::Initialize() {
    NetManager::Get().RegisterHandler(PacketType::ExtraEnemy, [this](uint8_t, const uint8_t* d, size_t) {
        ExtraEnemyPacket p; memcpy(&p, d, sizeof(p));
        if (NetManager::Get().IsClient()) m_pending.push_back(p);
    });
}

int ExtraEnemies::PlayersIn() const {
    NetManager& net = NetManager::Get();
    return net.IsActive() ? 1 + net.ConnectedClientCount() : 1;
}

void ExtraEnemies::OnFactoryPawn(APawn* pawn) {
    if (!NetManager::Get().IsHost() || GameState::Get().Settings().extraEnemyPct.load() <= 0) return;
    m_queue.push_back(pawn);
}

// Same archetype, next to `origin`, with its AI and in `squad`. Tries three spots (collision respected).
APawn* ExtraEnemies::SpawnCopy(UObject* archetype, UClass* cls, const FVector& origin, int32_t yaw, UObject* squad, std::string* how) {
    EngineBridge& eb = EngineBridge::Get();
    APawn* spawner = eb.PlayerPawn();
    if (!archetype || !cls || !spawner) { if (how) *how = "no archetype/class"; return nullptr; }
    const double y = yaw * (6.283185307179586 / 65536.0);
    const float offsets[3][2] = { { 0.0f, 140.0f }, { 0.0f, -140.0f }, { -160.0f, 0.0f } };   // right, left, behind
    APawn* pawn = nullptr;
    std::string tried;
    // v0.8.1 (Cowork: "returned None at all three spots"): log the spots, and try a fourth time at the
    // first spot with bNoCollisionFail set (shows whether blocked spots or the spawn itself is the problem).
    for (int i = 0; i < 4 && !pawn; ++i) {
        const auto& o = offsets[i < 3 ? i : 0];
        const float fx = static_cast<float>(std::cos(y)), fy = static_cast<float>(std::sin(y));
        const FVector at(origin.X + fx * o[0] - fy * o[1], origin.Y + fy * o[0] + fx * o[1], origin.Z + (i == 3 ? 40.0f : 0.0f));
        Parms::ActorSpawn p{};
        p.SpawnClass = cls;
        p.SpawnLocation = { at.X, at.Y, at.Z };
        p.SpawnRotation = { 0, yaw, 0 };
        p.ActorTemplate = archetype;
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
    if (m_noSquad && NetManager::Get().IsClient()) squad = nullptr;   // v0.21.275, probe
    bool joined = false;
    if (squad && !eb.IsPendingKill(squad)) {
        Parms::SquadAddMember m{ pawn, 1u, -1 };
        joined = eb.Call(squad, "AddMember", "BioBaseSquad", &m) && m.ReturnValue >= 0;
    }
    if (how) *how = std::string("controller ") + (c ? eb.Name(eb.ClassOf(c)) : "NONE") + ", squad " + (squad ? (joined ? "joined" : "AddMember refused") : "none");
    return pawn;
}

UObject* ExtraEnemies::FindArchetype(const std::string& path) {
    EngineBridge& eb = EngineBridge::Get();
    const size_t dot = path.find_last_of('.');
    const std::string name = dot == std::string::npos ? path : path.substr(dot + 1);
    TArray<UObject*>* objs = eb.GObjects();
    for (int32_t i = 0; objs && i < objs->Count; ++i) {
        UObject* o = objs->Data[i];
        if (!o || eb.NameWithNumber(o) != name || eb.IsPendingKill(o)) continue;
        if (eb.FullPath(o, 16) == path) return o;
    }
    return nullptr;
}

void ExtraEnemies::Tick() {
    EngineBridge& eb = EngineBridge::Get();
    NetManager& net = NetManager::Get();
    if (eb.WorldEpoch() != m_epoch) { m_epoch = eb.WorldEpoch(); m_queue.clear(); m_pending.clear(); m_spawnedThisWorld = 0; }
    auto& c = GameState::Get().Settings();

    if (net.IsClient()) {
        if (!m_pending.empty() && eb.InMission() && eb.WorldSettled()) {
            std::vector<ExtraEnemyPacket> todo;
            todo.swap(m_pending);
            for (const auto& p : todo) HandleExtra(p);
        }
        return;
    }
    if (m_queue.empty()) return;
    std::vector<APawn*> queue;
    queue.swap(m_queue);
    const int pct = std::min(100, c.extraEnemyPct.load());
    if (!net.IsHost() || pct <= 0 || PlayersIn() < c.extraEnemyMinPlayers.load() || !eb.InMission()) return;
    SquadManager& sm = SquadManager::Get();
    for (APawn* src : queue) {
        if (m_spawnedThisWorld >= kMaxExtrasPerWorld) break;
        if (!sm.IsLivePawn(src) || eb.IsDownOrDead(src) || sm.IsPartyPawn(src)) continue;
        m_rng = m_rng * 1664525u + 1013904223u;
        if (static_cast<int>((m_rng >> 8) % 100) >= pct) continue;
        UObject* arch = Field<UObject*>(src, Object_ObjectArchetype);
        if (!arch || strncmp(eb.Name(arch), "Default__", 9) == 0) continue;
        std::string how;
        APawn* extra = SpawnCopy(arch, eb.ClassOf(src), eb.Location(src), eb.Rotation(src).Yaw, Field<UObject*>(src, BioPawn_Squad), &how);
        if (!extra) { Log("ExtraEnemies: no extra for " + eb.NameWithNumber(src) + ": " + how); continue; }
        ++m_spawnedThisWorld;
        ExtraEnemyPacket p{};
        p.netID = CombatSync::Get().NetIdOf(extra);
        const FVector l = eb.Location(extra);
        p.x = l.X; p.y = l.Y; p.z = l.Z;
        p.yaw = eb.Rotation(extra).Yaw;
        CopyToField(p.archetype, eb.FullPath(arch, 16));
        net.Broadcast(CH_COMBAT, p, true);
        Log("ExtraEnemies: added " + eb.NameWithNumber(extra) + " beside " + eb.NameWithNumber(src) + " (" + how + "; id " +
            std::to_string(p.netID) + ", " + std::to_string(m_spawnedThisWorld) + " this map)");
    }
}

// Client: a stand-in for the host's extra under the host's id (its AI is turned off once matched).
void ExtraEnemies::HandleExtra(const ExtraEnemyPacket& p) {
    EngineBridge& eb = EngineBridge::Get();
    const std::string path = SafeString(p.archetype);
    if (!std::isfinite(p.x) || !std::isfinite(p.y) || !std::isfinite(p.z) || path.empty()) return;
    if (CombatSync::Get().PawnByNetId(p.netID)) return;          // already have it
    UObject* arch = FindArchetype(path);
    if (!arch) { Log("ExtraEnemies: host extra " + std::to_string(p.netID) + ": archetype " + path + " not loaded here"); return; }
    std::string how;
    APawn* standIn = SpawnCopy(arch, eb.ClassOf(arch), FVector(p.x, p.y, p.z), p.yaw, nullptr, &how);
    if (!standIn) { Log("ExtraEnemies: host extra " + std::to_string(p.netID) + ": " + how); return; }
    CombatSync::Get().AdoptNetId(standIn, p.netID);
    Log("ExtraEnemies: stand-in " + eb.NameWithNumber(standIn) + " for host extra " + std::to_string(p.netID) + " (" + how + ")");
}

APawn* ExtraEnemies::SpawnStandIn(const std::string& archetypePath, const FVector& at, int32_t yaw, std::string* how, UObject* squad) {
    UObject* arch = FindArchetype(archetypePath);
    if (!arch) { if (how) *how = "archetype " + archetypePath + " not loaded here"; return nullptr; }
    return SpawnCopy(arch, EngineBridge::Get().ClassOf(arch), at, yaw, squad, how);
}

void ExtraEnemies::ProbeStandInSquad(const std::string& args) {
    m_noSquad = args == "off";
    Log(std::string("ExtraEnemies: standinsquad: stand-ins made from now on ") + (m_noSquad ? "join no squad" : "join their squad as usual"));
}

void ExtraEnemies::ProbeSpawn(const std::string& args) {
    EngineBridge& eb = EngineBridge::Get();
    APawn* src = args.empty() ? nullptr : CombatSync::Get().PawnByNetId(static_cast<uint32_t>(std::strtoul(args.c_str(), nullptr, 10)));
    if (!src) {                                               // nearest live hostile
        // v0.8.1 (Cowork: the default pick was a parked, empty Atlas far off-map): only pawns with an AI
        // controller, visible, not an Atlas/vehicle and not inside one.
        APawn* me = eb.PlayerPawn();
        float best = 1e9f;
        for (APawn* p : eb.CollectPawns()) {
            if (!me || p == me || SquadManager::Get().IsPartyPawn(p) || eb.IsDownOrDead(p) || !eb.IsA(p, "BioPawn")) continue;
            AController* c = eb.ControllerOf(p);
            if (!c || !eb.IsA(c, "SFXAI_Core") || eb.IsA(p, "SFXPawn_Atlas") || eb.IsA(p, "Vehicle") || Field<UObject*>(p, Pawn_DrivenVehicle)) continue;
            if (Field<uint32_t>(p, Actor_Flags25C) & Actor_bHidden) continue;
            const float d = (eb.Location(p) - eb.Location(me)).Size();
            if (d < best) { best = d; src = p; }
        }
    }
    if (!src) { Log("ExtraEnemies: extraenemy: no enemy to copy"); return; }
    UObject* arch = Field<UObject*>(src, Object_ObjectArchetype);
    std::string how;
    APawn* extra = SpawnCopy(arch, eb.ClassOf(src), eb.Location(src), eb.Rotation(src).Yaw, Field<UObject*>(src, BioPawn_Squad), &how);
    Log("ExtraEnemies: extraenemy: copy of " + eb.NameWithNumber(src) + " (archetype " + (arch ? eb.FullPath(arch, 16) : std::string("none")) +
        "): " + (extra ? eb.NameWithNumber(extra) + ", " : std::string("FAILED, ")) + how);
}

} // namespace ME3Coop
