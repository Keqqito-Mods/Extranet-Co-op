#include "SquadUpgrade.hpp"

#include <algorithm>
#include <cstdio>
#include <cstring>
#include <sstream>

#include "Core/Log.hpp"
#include "Network/NetManager.hpp"
#include "Util/Validation.hpp"
#include "GameState.hpp"
#include "SquadManager.hpp"
#include "SquadLoadout.hpp"

namespace ME3Coop {

using namespace Sdk;

SquadUpgrade& SquadUpgrade::Get() {
    static SquadUpgrade instance;
    return instance;
}

void SquadUpgrade::Initialize() {
    NetManager& net = NetManager::Get();
    net.RegisterHandler(PacketType::SquadUpgradeRequest, [this](uint8_t slot, const uint8_t* d, size_t) {
        SquadUpgradeRequestPacket p; memcpy(&p, d, sizeof(p));
        if (NetManager::Get().IsHost()) HandleRequest(slot, p);
    });
    net.RegisterHandler(PacketType::SquadUpgradeResult, [this](uint8_t, const uint8_t* d, size_t) {
        SquadUpgradeResultPacket p; memcpy(&p, d, sizeof(p));
        if (NetManager::Get().IsClient()) HandleResult(p);
    });
    net.RegisterHandler(PacketType::SquadRankRequest, [this](uint8_t slot, const uint8_t* d, size_t) {
        SquadRankRequestPacket p; memcpy(&p, d, sizeof(p));
        if (NetManager::Get().IsHost()) HandleRankRequest(slot, p);
    });
    net.RegisterHandler(PacketType::SquadRankResult, [this](uint8_t, const uint8_t* d, size_t) {
        SquadRankResultPacket p; memcpy(&p, d, sizeof(p));
        if (NetManager::Get().IsClient()) HandleRankResult(p);
    });
}

// Static functions run on any object of their class; the class default object is always there.
UObject* SquadUpgrade::LevelUpSystemDefault() {
    EngineBridge& eb = EngineBridge::Get();
    if (m_cdo && !eb.IsPendingKill(m_cdo)) return m_cdo;
    TArray<UObject*>* objs = eb.GObjects();
    for (int32_t i = 0; objs && i < objs->Count; ++i) {
        UObject* o = objs->Data[i];
        if (o && strcmp(eb.Name(o), "Default__BioLevelUpSystem") == 0) { m_cdo = o; break; }
    }
    return m_cdo;
}

bool SquadUpgrade::AutoLevel(APawn* pawn, int& before, int& after, std::string& why) {
    EngineBridge& eb = EngineBridge::Get();
    if (!pawn || eb.IsPendingKill(pawn) || !eb.IsA(pawn, "BioPawn") || !Field<UObject*>(pawn, BioPawn_PowerManager)) {
        why = "no squadmate pawn here";
        return false;
    }
    before = Field<int32_t>(pawn, BioPawn_TalentPoints);
    after = before;
    if (before <= 0) { why = "no unspent points"; return false; }
    UObject* cdo = LevelUpSystemDefault();
    if (!cdo) { why = "BioLevelUpSystem not found"; return false; }
    Parms::UsedBy p{ pawn };                       // AutoLevelUpPowers(BioPawn Pawn): one object parameter
    if (!eb.Call(cdo, "AutoLevelUpPowers", "BioLevelUpSystem", &p)) { why = "AutoLevelUpPowers not found"; return false; }
    after = Field<int32_t>(pawn, BioPawn_TalentPoints);
    if (after >= before) { why = "the game spent nothing (all ranks taken or locked)"; return false; }
    return true;
}

void SquadUpgrade::RequestAutoLevel() {
    if (!NetManager::Get().IsClient() || !NetManager::Get().IsHandshaken()) return;
    APawn* me = SquadManager::Get().PossessedPawn();
    if (!me) { m_status = "Control your squadmate in a mission first."; return; }
    SquadUpgradeRequestPacket p{};
    p.kind = 1;
    NetManager::Get().SendToHost(CH_LOBBY, p, true);
    m_status = "Asked the host to spend your squadmate's points...";
    Log("SquadUpgrade: asked the host to auto-level our squadmate");
}

void SquadUpgrade::HandleRequest(uint8_t slot, const SquadUpgradeRequestPacket& p) {
    if (slot == 0 || slot >= kMaxPlayers || p.kind != 1) return;
    SquadManager& sm = SquadManager::Get();
    SquadUpgradeResultPacket r{};
    r.kind = p.kind;
    std::string why;
    APawn* comp = sm.FindCompanion(sm.ClaimOf(slot));
    r.ok = AutoLevel(comp, r.pointsBefore, r.pointsAfter, why) ? 1 : 0;
    CopyToField(r.reason, why);
    NetManager::Get().SendToSlot(slot, CH_LOBBY, r, true);
    Log("SquadUpgrade: " + sm.PlayerName(slot) + " auto-level: " +
        (r.ok ? "spent " + std::to_string(r.pointsBefore - r.pointsAfter) + " points" : "refused (" + why + ")"));
}

void SquadUpgrade::HandleResult(const SquadUpgradeResultPacket& p) {
    if (!p.ok) {
        m_status = "Host refused: " + SafeString(p.reason);
        Log("SquadUpgrade: " + m_status);
        return;
    }
    // Same function on our copy so both games show the same ranks until the next save load.
    int before = 0, after = 0;
    std::string why;
    const bool ok = AutoLevel(SquadManager::Get().PossessedPawn(), before, after, why);
    m_status = "Spent " + std::to_string(p.pointsBefore - p.pointsAfter) + " points" +
               (ok && after == p.pointsAfter ? "." : " (our copy: " + (ok ? std::to_string(after) + " left" : why) + "; it matches after the next save load).");
    Log("SquadUpgrade: host spent our squadmate's points; " + m_status);
}

// v0.10.1 (Cowork fix 1): "ConcussiveShot", "SFXPower_ConcussiveShot" and
// "SFXPowerCustomAction_ConcussiveShot" all name the same power (PowerName is the short one).
static std::string ShortPowerName(const std::string& power) {
    std::string s = power;
    for (const char* prefix : { "SFXPowerCustomAction_", "SFXPower_" }) {
        const size_t n = strlen(prefix);
        if (s.size() > n && _strnicmp(s.c_str(), prefix, n) == 0) { s = s.substr(n); break; }
    }
    return s;
}

UObject* SquadUpgrade::FindPower(APawn* pawn, const std::string& power) {
    EngineBridge& eb = EngineBridge::Get();
    UObject* pm = pawn ? Field<UObject*>(pawn, BioPawn_PowerManager) : nullptr;
    if (!pm) return nullptr;
    const std::string want = ShortPowerName(power);
    auto& list = Field<TArray<UObject*>>(pm, PowerManager_Powers);
    for (int i = 0; list.Data && i < std::min(list.Count, 32); ++i)
        if (list.Data[i] && _stricmp(eb.FNameToString(Field<FNameRaw>(list.Data[i], PowerAction_PowerName)).c_str(), want.c_str()) == 0) return list.Data[i];
    return nullptr;
}

// SFXPowerLevelUpHelper.IncreaseRank (rank < 6, unlocked, TalentPoints >= RankCosts[rank]; Rank += 1;
// OnPowerRankIncreased; TalentPoints -= cost) and, from the evolve rank (4), EvolvePower((rank - 4) * 2 +
// evo - 1) + OnPowerRankIncreased, as SFXGUI_SquadRecord.PurchasePowerRank. The helper itself is an
// object the squad screen creates with `new`, which we can't, so its checks are rebuilt here.
bool SquadUpgrade::RankUp(APawn* pawn, const std::string& power, int evo, std::string& why) {
    EngineBridge& eb = EngineBridge::Get();
    if (!pawn || eb.IsPendingKill(pawn) || !eb.IsA(pawn, "BioPawn")) { why = "no squadmate pawn here"; return false; }
    UObject* pw = FindPower(pawn, power);
    if (!pw) { why = "no such power"; return false; }
    UObject* pm = Field<UObject*>(pawn, BioPawn_PowerManager);
    const int evolveRank = pm ? std::max(1, Field<int32_t>(pm, PowerManager_EvolveRank)) : 4;
    float& rank = Field<float>(pw, PowerAction_Rank);
    const int cur = static_cast<int>(rank);
    if (cur >= 6) { why = "already rank 6"; return false; }
    auto& costs = Field<TArray<int32_t>>(pw, PowerAction_RankCosts);
    if (!costs.Data || cur >= costs.Count) { why = "no cost for the next rank (passive or locked power)"; return false; }
    const int cost = costs.Data[cur];
    int32_t& points = Field<int32_t>(pawn, BioPawn_TalentPoints);
    if (points < cost) { why = "needs " + std::to_string(cost) + " points, has " + std::to_string(points); return false; }
    if (cur == 0 && eb.IsA(pawn, "SFXPawn_PlayerParty")) {   // IsUnlocked: PowerUnlockRequirements vs CharacterLevel
        auto& reqs = Field<TArray<uint8_t>>(pawn, PlayerParty_PowerUnlockRequirements);
        const int level = Field<int32_t>(pawn, PlayerParty_CharacterLevel);
        for (int i = 0; reqs.Data && i < std::min(reqs.Count, 64); ++i) {
            const uint8_t* r = reqs.Data + static_cast<size_t>(i) * PowerUnlock_Stride;
            if (*reinterpret_cast<UObject* const*>(r + 8) != eb.ClassOf(pw)) continue;
            const int need = *reinterpret_cast<const int32_t*>(r + 0x14);
            if (level < need) { why = "unlocks at squad level " + std::to_string(need); return false; }
        }
    }
    const int next = cur + 1;
    if (next >= evolveRank && (evo < 1 || evo > 2)) { why = "rank " + std::to_string(next) + " needs an evolution choice (A or B)"; return false; }
    rank = static_cast<float>(next);
    points -= cost;
    eb.Call(pw, "OnPowerRankIncreased", "SFXPowerCustomActionBase", nullptr);
    if (next >= evolveRank) {
        Parms::EvolvePower e{ static_cast<uint8_t>((next - evolveRank) * 2 + evo - 1), {} };
        eb.Call(pw, "EvolvePower", "SFXPowerCustomActionBase", &e);
        eb.Call(pw, "OnPowerRankIncreased", "SFXPowerCustomActionBase", nullptr);
    }
    return true;
}

void SquadUpgrade::RequestRank(const std::string& power, int evo) {
    if (!NetManager::Get().IsClient() || !NetManager::Get().IsHandshaken()) return;
    if (!SquadManager::Get().PossessedPawn()) { m_status = "Control your squadmate in a mission first."; return; }
    SquadRankRequestPacket p{};
    p.evo = static_cast<uint8_t>(evo);
    CopyToField(p.power, power);
    NetManager::Get().SendToHost(CH_LOBBY, p, true);
    m_status = "Asked the host for a rank of " + power + (evo ? (evo == 1 ? " (A)" : " (B)") : std::string()) + "...";
    Log("SquadUpgrade: asked the host for a rank of " + power + " (evolution " + std::to_string(evo) + ")");
}

void SquadUpgrade::HandleRankRequest(uint8_t slot, const SquadRankRequestPacket& p) {
    if (slot == 0 || slot >= kMaxPlayers) return;
    SquadManager& sm = SquadManager::Get();
    SquadRankResultPacket r{};
    memcpy(r.power, p.power, sizeof(r.power));
    r.power[sizeof(r.power) - 1] = 0;
    r.evo = p.evo;
    std::string why;
    APawn* comp = sm.FindCompanion(sm.ClaimOf(slot));
    r.ok = RankUp(comp, SafeString(p.power), p.evo, why) ? 1 : 0;
    r.pointsAfter = comp ? Field<int32_t>(comp, BioPawn_TalentPoints) : 0;
    CopyToField(r.reason, why);
    NetManager::Get().SendToSlot(slot, CH_LOBBY, r, true);
    Log("SquadUpgrade: " + sm.PlayerName(slot) + " rank of " + SafeString(p.power) + (p.evo ? " (evolution " + std::to_string(p.evo) + ")" : std::string()) +
        ": " + (r.ok ? "bought (" + std::to_string(r.pointsAfter) + " points left)" : "refused (" + why + ")"));
}

void SquadUpgrade::HandleRankResult(const SquadRankResultPacket& p) {
    const std::string power = SafeString(p.power);
    if (!p.ok) { m_status = "Host refused " + power + ": " + SafeString(p.reason); Log("SquadUpgrade: " + m_status); return; }
    std::string why;
    const bool ok = RankUp(SquadManager::Get().PossessedPawn(), power, p.evo, why);   // same rank on our copy
    m_status = power + " ranked up" + (ok ? "." : " on the host (our copy: " + why + "; it matches after the next save load).");
    Log("SquadUpgrade: host bought a rank of " + power + "; " + m_status);
}

void SquadUpgrade::Fill(std::vector<SquadPowerRow>& powers, int& points, std::string& status) {
    EngineBridge& eb = EngineBridge::Get();
    powers.clear();
    points = -1;
    status = m_status;
    APawn* me = SquadManager::Get().PossessedPawn();
    if (!me || !eb.IsA(me, "BioPawn")) return;
    points = Field<int32_t>(me, BioPawn_TalentPoints);
    UObject* pm = Field<UObject*>(me, BioPawn_PowerManager);
    if (!pm) return;
    auto& list = Field<TArray<UObject*>>(pm, PowerManager_Powers);
    for (int i = 0; list.Data && i < std::min(list.Count, 16); ++i) {
        UObject* pw = list.Data[i];
        if (!pw) continue;
        SquadPowerRow r;
        r.power = eb.FNameToString(Field<FNameRaw>(pw, PowerAction_PowerName));
        r.label = r.power.rfind("SFXPower_", 0) == 0 ? r.power.substr(9) : r.power;
        r.passive = r.power.find("Passive") != std::string::npos;
        r.rank = static_cast<int>(Field<float>(pw, PowerAction_Rank));
        auto& costs = Field<TArray<int32_t>>(pw, PowerAction_RankCosts);
        if (r.rank < 6 && costs.Data && r.rank < costs.Count) r.nextCost = costs.Data[r.rank];
        powers.push_back(r);
    }
}

} // namespace ME3Coop

namespace ME3Coop {

void SquadUpgrade::ProbeAutoLevel(APawn* pawn) {
    int before = 0, after = 0;
    std::string why;
    const bool ok = AutoLevel(pawn, before, after, why);
    Log("SquadUpgrade: autolevel " + (pawn ? EngineBridge::Get().NameWithNumber(pawn) : std::string("(none)")) + ": " +
        (ok ? "points " + std::to_string(before) + " -> " + std::to_string(after) : "nothing done (" + why + ", points " + std::to_string(before) + ")"));
}

} // namespace ME3Coop

namespace ME3Coop {

void SquadUpgrade::ProbeRankUp(const std::string& args) {
    std::istringstream in(args);
    std::string tag, power;
    int evo = 0;
    in >> tag >> power >> evo;
    EngineBridge& eb = EngineBridge::Get();
    APawn* p = nullptr;
    for (APawn* c : eb.CollectPawns())
        if (eb.FNameToString(eb.TagOf(c)) == tag || eb.NameWithNumber(c) == tag) { p = c; break; }
    if (!p && (tag.empty() || tag == "player")) p = eb.PlayerPawn();
    std::string why;
    const int before = p ? Field<int32_t>(p, BioPawn_TalentPoints) : 0;
    const bool ok = RankUp(p, power, evo, why);
    Log("SquadUpgrade: rankup " + tag + " " + power + " evo " + std::to_string(evo) + ": " +
        (ok ? "bought (points " + std::to_string(before) + " -> " + std::to_string(Field<int32_t>(p, BioPawn_TalentPoints)) + ")" : "refused (" + why + ")"));
}

} // namespace ME3Coop

namespace ME3Coop {

// v0.10.0 groundwork for loadouts (not built): what the save's henchman record says and what the live
// pawn carries, so the next run can show which one the game writes back when it saves.
void SquadUpgrade::ProbeLoadout(const std::string& tag) {
    SquadLoadout::Get().ProbeRecords(tag);       // v0.13.0: the live engine records, allowed groups, owned weapons
    EngineBridge& eb = EngineBridge::Get();
    if (UObject* save = eb.CurrentSaveGame()) {
        auto& recs = Field<TArray<uint8_t>>(save, SaveGame_HenchmanRecords);
        for (int i = 0; recs.Data && i < std::min(recs.Count, 16); ++i) {
            const uint8_t* r = recs.Data + static_cast<size_t>(i) * HenchmanRecord_Stride;
            const std::string t = eb.FNameToString(*reinterpret_cast<const FNameRaw*>(r + HenchmanRecord_Tag));
            if (!tag.empty() && t.find(tag) == std::string::npos && tag.find(t) == std::string::npos) continue;
            std::string weapons;
            for (int w = 0; w < 6; ++w) {
                const std::string n = eb.FNameToString(*reinterpret_cast<const FNameRaw*>(r + HenchmanRecord_LoadoutWeapons + w * 8));
                weapons += (w ? ", " : "") + (n.empty() || n == "None" ? std::string("-") : n);
            }
            Log("SquadUpgrade: loadout record " + t + ": level " + std::to_string(*reinterpret_cast<const int32_t*>(r + HenchmanRecord_CharacterLevel)) +
                ", points " + std::to_string(*reinterpret_cast<const int32_t*>(r + HenchmanRecord_TalentPoints)) + ", weapons [" + weapons + "]");
        }
    }
    for (APawn* p : eb.CollectPawns()) {
        if (!tag.empty() && eb.FNameToString(eb.TagOf(p)).find(tag) == std::string::npos) continue;
        if (!eb.IsA(p, "SFXPawn_Henchman")) continue;
        UObject* inv = Field<UObject*>(p, Pawn_InvManager);
        std::string carried;
        UObject* item = inv ? Field<UObject*>(inv, InvManager_InventoryChain) : nullptr;
        for (int g = 0; item && g < 32; ++g, item = Field<UObject*>(item, Inventory_Next))
            carried += (carried.empty() ? "" : ", ") + std::string(eb.Name(eb.ClassOf(item)));
        Log("SquadUpgrade: loadout live " + eb.NameWithNumber(p) + ": holding " + eb.WeaponClassName(p) + "; inventory [" + carried + "]");
    }
}

} // namespace ME3Coop
