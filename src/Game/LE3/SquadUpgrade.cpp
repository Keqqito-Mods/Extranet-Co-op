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

uint8_t* SquadUpgrade::RecordOf(SquadmateID id) {
    const SquadmateInfo* info = GetSquadmateInfo(id);
    return info && info->tags[0] ? SquadLoadout::Get().EngineRecord(info->tags[0]) : nullptr;
}

int SquadUpgrade::DefaultRankCost(int cur) {
    EngineBridge& eb = EngineBridge::Get();
    if (!m_powerCdo || !eb.IsLiveObject(m_powerCdo)) {
        UClass* cls = eb.FindClass("SFXPowerCustomAction");
        m_powerCdo = cls ? eb.FindDefaultObject(cls) : nullptr;
    }
    if (!m_powerCdo) return -1;
    auto& costs = Field<TArray<int32_t>>(m_powerCdo, PowerAction_RankCosts);
    return costs.Data && cur >= 0 && cur < costs.Count ? costs.Data[cur] : -1;
}

static uint8_t* RecordPower(uint8_t* rec, const std::string& power) {
    EngineBridge& eb = EngineBridge::Get();
    auto& pows = Field<TArray<uint8_t>>(rec, HenchmanRecord_Powers);
    const std::string want = ShortPowerName(power);
    for (int i = 0; pows.Data && i < std::min(pows.Count, 32); ++i) {
        uint8_t* p = pows.Data + static_cast<size_t>(i) * PowerRecord_Stride;
        if (_stricmp(ShortPowerName(eb.FNameToString(Field<FNameRaw>(p, PowerRecord_Name))).c_str(), want.c_str()) == 0) return p;
    }
    return nullptr;
}

bool SquadUpgrade::RecordRankUp(uint8_t* rec, const std::string& power, int evo, std::string& why) {
    if (!rec) { why = "no squadmate pawn or record here"; return false; }
    uint8_t* p = RecordPower(rec, power);
    if (!p) { why = "no such power in the squadmate's record"; return false; }
    float& rank = Field<float>(p, PowerRecord_Rank);
    const int cur = static_cast<int>(rank);
    if (cur >= 6) { why = "already rank 6"; return false; }
    const int cost = DefaultRankCost(cur);
    if (cost < 0) { why = "no rank costs loaded here"; return false; }
    int32_t& points = Field<int32_t>(rec, HenchmanRecord_TalentPoints);
    if (points < cost) { why = "needs " + std::to_string(cost) + " points, has " + std::to_string(points); return false; }
    const int next = cur + 1;
    if (next >= 4 && (evo < 1 || evo > 2)) { why = "rank " + std::to_string(next) + " needs an evolution choice (A or B)"; return false; }
    rank = static_cast<float>(next);
    points -= cost;
    if (next >= 4) {   // SFXPowerCustomActionBase.EvolvePower: EvolvedChoices[choice] = (evolutions so far) + 1
        int32_t* ev = reinterpret_cast<int32_t*>(p);
        int taken = 0;
        for (int i = 0; i < 6; ++i) if (ev[i] > 0) ++taken;
        ev[(next - 4) * 2 + evo - 1] = taken + 1;
    }
    // v0.21.132 (me3-qa 003539: the mission's Garrus came back at rank 1): SFXSaveGame.LoadPawnPowers (SFXGame.txt #48385)
    // finds the index in SFXEngine.HenchmanRecords but takes the powers from the save object's own HenchmanRecords at that
    // index (LoadHenchman, #48370, reads points and level from the engine's). So the same rank goes into the current save's
    // record too.
    EngineBridge& eb = EngineBridge::Get();
    const std::string tag = eb.FNameToString(Field<FNameRaw>(rec, HenchmanRecord_Tag));
    int idx = -1;
    SquadLoadout::Get().EngineRecord(tag, &idx);
    UObject* save = eb.CurrentSaveGame();
    uint8_t* mirror = nullptr;
    if (save && idx >= 0) {
        auto& recs = Field<TArray<uint8_t>>(save, SaveGame_HenchmanRecords);
        if (recs.Data && idx < recs.Count && recs.Count <= 32) mirror = recs.Data + static_cast<size_t>(idx) * HenchmanRecord_Stride;
    }
    uint8_t* p2 = mirror ? RecordPower(mirror, power) : nullptr;
    const std::string mtag = mirror ? eb.FNameToString(Field<FNameRaw>(mirror, HenchmanRecord_Tag)) : std::string();
    if (p2) {
        memcpy(p2, p, 6 * sizeof(int32_t));
        Field<float>(p2, PowerRecord_Rank) = rank;
        Field<int32_t>(mirror, HenchmanRecord_TalentPoints) = points;
    }
    Log("SquadUpgrade: " + tag + " " + power + " rank " + std::to_string(next) + " in the engine's record; the current save's record " +
        (p2 ? std::string("(index ") + std::to_string(idx) + (_stricmp(mtag.c_str(), tag.c_str()) == 0 ? "" : ", tag " + mtag) + ") too"
            : !save ? std::string("missing (no current save)") : "has no such power at index " + std::to_string(idx) + " (the mission may load the old rank)"));
    return true;
}

void SquadUpgrade::RecordEvolved(uint8_t* rec, const std::string& power, int evolved[6]) {
    for (int i = 0; i < 6; ++i) evolved[i] = 0;
    uint8_t* p = rec ? RecordPower(rec, power) : nullptr;
    if (!p) return;
    const int32_t* ev = reinterpret_cast<const int32_t*>(p);
    for (int c = 0; c < 6; ++c) if (ev[c] > 0) evolved[3 + c / 2] = c % 2 + 1;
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
    if (!SquadManager::Get().PossessedPawn() && !RecordOf(SquadManager::Get().ClaimOf(NetManager::Get().MySlot()))) {
        m_status = "Control your squadmate in a mission first.";
        Log("SquadUpgrade: rank of " + power + " not asked: no squadmate pawn or record here");   // v0.21.131
        return;
    }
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
    uint8_t* rec = nullptr;
    if (comp && !EngineBridge::Get().IsPendingKill(comp) && EngineBridge::Get().IsA(comp, "BioPawn")) {
        r.ok = RankUp(comp, SafeString(p.power), p.evo, why) ? 1 : 0;
        r.pointsAfter = Field<int32_t>(comp, BioPawn_TalentPoints);
    } else {                                   // v0.21.131: no pawn here (the launch's squad selection): its record
        rec = RecordOf(sm.ClaimOf(slot));
        r.ok = RecordRankUp(rec, SafeString(p.power), p.evo, why) ? 1 : 0;
        r.pointsAfter = rec ? Field<int32_t>(rec, HenchmanRecord_TalentPoints) : 0;
    }
    CopyToField(r.reason, why);
    NetManager::Get().SendToSlot(slot, CH_LOBBY, r, true);
    Log("SquadUpgrade: " + sm.PlayerName(slot) + " rank of " + SafeString(p.power) + (p.evo ? " (evolution " + std::to_string(p.evo) + ")" : std::string()) +
        ": " + (r.ok ? "bought (" + std::to_string(r.pointsAfter) + " points left)" : "refused (" + why + ")") + (rec ? " [its save record]" : ""));
}

void SquadUpgrade::HandleRankResult(const SquadRankResultPacket& p) {
    const std::string power = SafeString(p.power);
    if (!p.ok) { m_status = "Host refused " + power + ": " + SafeString(p.reason); Log("SquadUpgrade: " + m_status); return; }
    std::string why;
    APawn* mine = SquadManager::Get().PossessedPawn();
    const bool ok = mine ? RankUp(mine, power, p.evo, why)   // same rank on our copy
                         : RecordRankUp(RecordOf(SquadManager::Get().ClaimOf(NetManager::Get().MySlot())), power, p.evo, why);   // v0.21.131
    m_status = power + " ranked up" + (ok ? "." : " on the host (our copy: " + why + "; it matches after the next save load).");
    Log("SquadUpgrade: host bought a rank of " + power + "; " + m_status);
}

void SquadUpgrade::Fill(std::vector<SquadPowerRow>& powers, int& points, std::string& status) {
    EngineBridge& eb = EngineBridge::Get();
    powers.clear();
    points = -1;
    status = m_status;
    APawn* me = SquadManager::Get().PossessedPawn();
    if (!me || !eb.IsA(me, "BioPawn")) {
        // v0.21.131: no pawn (the launch's squad selection): the squadmate's save record
        uint8_t* rec = NetManager::Get().IsClient() ? RecordOf(SquadManager::Get().ClaimOf(NetManager::Get().MySlot())) : nullptr;
        if (!rec) return;
        points = Field<int32_t>(rec, HenchmanRecord_TalentPoints);
        auto& pows = Field<TArray<uint8_t>>(rec, HenchmanRecord_Powers);
        for (int i = 0; pows.Data && i < std::min(pows.Count, 16); ++i) {
            const uint8_t* pr = pows.Data + static_cast<size_t>(i) * PowerRecord_Stride;
            SquadPowerRow r;
            r.power = eb.FNameToString(Field<FNameRaw>(pr, PowerRecord_Name));
            if (r.power.empty() || r.power == "None") continue;
            r.label = ShortPowerName(r.power);
            r.passive = r.power.find("Passive") != std::string::npos;
            r.rank = static_cast<int>(Field<float>(pr, PowerRecord_Rank));
            if (r.rank < 6) r.nextCost = DefaultRankCost(r.rank);
            int ev[6];
            RecordEvolved(rec, r.power, ev);
            for (int k = 0; k < 6; ++k) if (ev[k]) r.evolved = ev[k];
            powers.push_back(r);
        }
        return;
    }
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
