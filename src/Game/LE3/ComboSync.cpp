#include "ComboSync.hpp"

#include <cmath>
#include <cstdio>
#include <cstring>

#include "Core/Log.hpp"
#include "Network/NetManager.hpp"
#include "Util/Validation.hpp"
#include "CombatSync.hpp"
#include "GameState.hpp"
#include "SquadManager.hpp"

namespace ME3Coop {

using namespace Sdk;

static constexpr double kDropReportsMs = 2500.0;    // client: our copies' damage near a replayed combo

ComboSync& ComboSync::Get() {
    static ComboSync instance;
    return instance;
}

void ComboSync::Initialize() {
    NetManager::Get().RegisterHandler(PacketType::PowerComboFx, [this](uint8_t, const uint8_t* d, size_t) {
        PowerComboFxPacket p; memcpy(&p, d, sizeof(p));
        if (NetManager::Get().IsClient()) HandleCombo(p);
    });
}

void ComboSync::Tick() {
    EngineBridge& eb = EngineBridge::Get();
    if (eb.WorldEpoch() != m_epoch) { m_epoch = eb.WorldEpoch(); m_counters.clear(); m_logs = 0; }
    NetManager& net = NetManager::Get();
    // v0.8.1 (Cowork: a client-side replay, then sim host, counted as a host combo): counters are only
    // baselined while hosting with clients; anything else drops them, so a new session starts clean.
    if (!net.IsHost() || net.ConnectedClientCount() == 0 || !eb.InMission() || !GameState::Get().Settings().powerSync.load()) { m_counters.clear(); return; }
    HostTick();
}

uint8_t ComboSync::WhoOf(APawn* pawn, uint32_t* enemyId) {
    EngineBridge& eb = EngineBridge::Get();
    if (enemyId) *enemyId = 0;
    if (!pawn) return kComboWhoEnemy;
    if (pawn == eb.PlayerPawn()) return 0;
    const SquadmateID id = SquadManager::Get().IdentifySquadmate(pawn);
    if (id != SquadmateID::None) return static_cast<uint8_t>(id);
    if (enemyId) *enemyId = CombatSync::Get().NetIdOf(pawn);
    return kComboWhoEnemy;
}

APawn* ComboSync::PawnOfWho(uint8_t who, uint32_t enemyId) {
    SquadManager& sm = SquadManager::Get();
    if (who == 0) return sm.PawnForSlot(0);                                   // our copy of the host's Shepard
    if (who == kComboWhoEnemy) return CombatSync::Get().PawnByNetId(enemyId);
    if (!GetSquadmateInfo(static_cast<SquadmateID>(who))) return nullptr;
    return sm.FindCompanion(static_cast<SquadmateID>(who));
}

// Host: a party pawn's ReplicatedPowerComboInfo.TriggerCounter moved = it detonated a combo.
void ComboSync::HostTick() {
    EngineBridge& eb = EngineBridge::Get();
    SquadManager& sm = SquadManager::Get();
    for (APawn* pawn : eb.CollectPawns()) {
        if (!eb.IsA(pawn, "BioPawn") || !sm.IsPartyPawn(pawn)) continue;
        const uint8_t* info = reinterpret_cast<const uint8_t*>(pawn) + BioPawn_ReplicatedPowerCombo;
        const uint8_t counter = info[PowerCombo_TriggerCounter];
        auto it = m_counters.find(pawn);
        if (it == m_counters.end()) { m_counters.emplace(pawn, counter); continue; }   // first sight: baseline
        if (it->second == counter) continue;
        it->second = counter;
        UObject* effectClass = *reinterpret_cast<UObject* const*>(info + PowerCombo_EffectClass);
        APawn* target = *reinterpret_cast<APawn* const*>(info + PowerCombo_TargetPawn);
        APawn* source = *reinterpret_cast<APawn* const*>(info + PowerCombo_SourceInstigator);
        if (!effectClass || !target) continue;
        // v0.8.1: power IDs are PowerCustomActionIDs (100 and up); 0/0 is a stale or replayed struct, not a combo.
        if (info[PowerCombo_DetonatorPowerID] == 0 && info[PowerCombo_SourcePowerID] == 0) continue;
        PowerComboFxPacket p{};
        p.detonator = WhoOf(pawn, nullptr);
        p.source = WhoOf(source, &p.sourceNetID);
        p.detonatorPowerID = info[PowerCombo_DetonatorPowerID];
        p.sourcePowerID = info[PowerCombo_SourcePowerID];
        p.targetNetID = CombatSync::Get().NetIdOf(target);
        const FVector hit = *reinterpret_cast<const FVector*>(info + PowerCombo_HitLocation);
        p.hitX = hit.X; p.hitY = hit.Y; p.hitZ = hit.Z;
        CopyToField(p.effectClass, eb.Name(effectClass));
        // The player whose squadmate detonated saw the combo in its own game already.
        uint8_t except = kSlotNone;
        for (uint8_t s = 1; s < kMaxPlayers; ++s)
            if (p.detonator != 0 && p.detonator != kComboWhoEnemy && sm.ClaimOf(s) == static_cast<SquadmateID>(p.detonator)) except = s;
        NetManager::Get().Broadcast(CH_COMBAT, p, true, except);
        if (m_logs < 20) {
            ++m_logs;
            Log("ComboSync: " + eb.NameWithNumber(pawn) + " detonated " + SafeString(p.effectClass) + " on " + eb.NameWithNumber(target) +
                " (primed by " + (source ? eb.NameWithNumber(source) : std::string("?")) + "; det power " + std::to_string(p.detonatorPowerID) +
                ", src power " + std::to_string(p.sourcePowerID) + ", target id " + std::to_string(p.targetNetID) + "); sent" +
                (except != kSlotNone ? " (not to Player " + std::to_string(except + 1) + ", it detonated)" : std::string()));
        }
    }
}

// Client: replay the host's combo the way ME3 multiplayer does.
void ComboSync::HandleCombo(const PowerComboFxPacket& p) {
    EngineBridge& eb = EngineBridge::Get();
    if (!GameState::Get().Settings().powerSync.load() || !eb.InMission() || !eb.WorldSettled()) return;
    const std::string cls = SafeString(p.effectClass);
    APawn* detonator = PawnOfWho(p.detonator, 0);
    APawn* target = CombatSync::Get().PawnByNetId(p.targetNetID);
    APawn* source = PawnOfWho(p.source, p.sourceNetID);
    UClass* effectClass = cls.empty() ? nullptr : eb.FindClass(cls.c_str());
    const FVector hit(p.hitX, p.hitY, p.hitZ);
    std::string missing;
    if (!detonator || !eb.IsA(detonator, "BioPawn")) missing += " detonator";
    if (!target) missing += " target";
    if (!effectClass) missing += " effect class " + cls;
    if (!std::isfinite(hit.X) || !std::isfinite(hit.Y) || !std::isfinite(hit.Z)) missing += " hit location";
    if (!missing.empty()) {
        if (m_logs < 20) { ++m_logs; Log("ComboSync: host combo " + cls + " not replayed here (missing" + missing + ")"); }
        return;
    }
    if (detonator == SquadManager::Get().PossessedPawn()) return;   // ours: it happened here already
    CombatSync::Get().DropReportsNear(p.targetNetID, hit, kDropReportsMs);
    uint8_t* info = reinterpret_cast<uint8_t*>(detonator) + BioPawn_ReplicatedPowerCombo;
    *reinterpret_cast<UObject**>(info + PowerCombo_EffectClass) = effectClass;
    *reinterpret_cast<FVector*>(info + PowerCombo_HitLocation) = hit;
    *reinterpret_cast<APawn**>(info + PowerCombo_TargetPawn) = target;
    *reinterpret_cast<APawn**>(info + PowerCombo_SourceInstigator) = source;
    info[PowerCombo_DetonatorPowerID] = p.detonatorPowerID;
    info[PowerCombo_SourcePowerID] = p.sourcePowerID;
    info[PowerCombo_TriggerCounter] = static_cast<uint8_t>(info[PowerCombo_TriggerCounter] + 1);
    const bool ok = eb.Call(detonator, "PowerComboInfoUpdated", "BioPawn", nullptr);
    if (m_logs < 20) {
        ++m_logs;
        Log("ComboSync: host combo " + cls + " by " + eb.NameWithNumber(detonator) + " on " + eb.NameWithNumber(target) +
            (ok ? ": replayed" : ": PowerComboInfoUpdated FAILED"));
    }
}

} // namespace ME3Coop
