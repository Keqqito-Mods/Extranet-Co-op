#include "ExtraPowers.hpp"

#include <algorithm>
#include <cstdio>
#include <cstring>
#include <sstream>

#include "Core/Log.hpp"
#include "Network/NetManager.hpp"
#include "Util/Validation.hpp"
#include "GameState.hpp"
#include "SquadManager.hpp"
#include "SquadMenu.hpp"
#include "SquadUpgrade.hpp"
#include "WorldSync.hpp"

namespace ME3Coop {

using namespace Sdk;

namespace {
// S6's pool: squadmates' and Shepard's castable class powers and the bonus powers that are plain power classes in
// SFXGameContent (E:\ME LE 3 DUMP SFXPower_*.txt). Passives, Cloak (Shepard's infiltrator camera and HUD), Unity and
// the multiplayer / enemy-only classes are left out; a class whose package doesn't load here is shown as unavailable.
const ExtraPowers::PoolEntry kPool[] = {
    { "SFXGameContent.SFXPowerCustomAction_Warp", "Warp" },
    { "SFXGameContent.SFXPowerCustomAction_Throw", "Throw" },
    { "SFXGameContent.SFXPowerCustomAction_Pull", "Pull" },
    { "SFXGameContent.SFXPowerCustomAction_LiftGrenade", "Lift Grenade" },
    { "SFXGameContent.SFXPowerCustomAction_Singularity", "Singularity" },
    { "SFXGameContent.SFXPowerCustomAction_Stasis", "Stasis" },
    { "SFXGameContent.SFXPowerCustomAction_Reave", "Reave" },
    { "SFXGameContent.SFXPowerCustomAction_Shockwave", "Shockwave" },
    { "SFXGameContent.SFXPowerCustomAction_BioticCharge", "Biotic Charge" },
    { "SFXGameContent.SFXPowerCustomAction_Slam", "Slam" },
    { "SFXGameContent.SFXPowerCustomAction_Barrier", "Barrier" },
    { "SFXGameContent.SFXPowerCustomAction_DarkChannel", "Dark Channel" },
    { "SFXGameContent.SFXPowerCustomAction_Overload", "Overload" },
    { "SFXGameContent.SFXPowerCustomAction_Incinerate", "Incinerate" },
    { "SFXGameContent.SFXPowerCustomAction_CryoBlast", "Cryo Blast" },
    { "SFXGameContent.SFXPowerCustomAction_AIHacking", "AI Hacking" },
    { "SFXGameContent.SFXPowerCustomAction_CombatDrone", "Combat Drone" },
    { "SFXGameContent.SFXPowerCustomAction_Decoy", "Decoy" },
    { "SFXGameContent.SFXPowerCustomAction_EnergyDrain", "Energy Drain" },
    { "SFXGameContent.SFXPowerCustomAction_SentryTurret", "Sentry Turret" },
    { "SFXGameContent.SFXPowerCustomAction_TechArmor", "Tech Armor" },
    { "SFXGameContent.SFXPowerCustomAction_ProximityMine", "Proximity Mine" },
    { "SFXGameContent.SFXPowerCustomAction_ConcussiveShot", "Concussive Shot" },
    { "SFXGameContent.SFXPowerCustomAction_Carnage", "Carnage" },
    { "SFXGameContent.SFXPowerCustomAction_Marksman", "Marksman" },
    { "SFXGameContent.SFXPowerCustomAction_AdrenalineRush", "Adrenaline Rush" },
    { "SFXGameContent.SFXPowerCustomAction_FragGrenade", "Frag Grenade" },
    { "SFXGameContent.SFXPowerCustomAction_InfernoGrenade", "Inferno Grenade" },
    { "SFXGameContent.SFXPowerCustomAction_StickyGrenade", "Sticky Grenade" },
    { "SFXGameContent.SFXPowerCustomAction_ArmorPiercingAmmo", "Armor-Piercing Ammo" },
    { "SFXGameContent.SFXPowerCustomAction_CryoAmmo", "Cryo Ammo" },
    { "SFXGameContent.SFXPowerCustomAction_DisruptorAmmo", "Disruptor Ammo" },
    { "SFXGameContent.SFXPowerCustomAction_IncendiaryAmmo", "Incendiary Ammo" },
    { "SFXGameContent.SFXPowerCustomAction_WarpAmmo", "Warp Ammo" },
    { "SFXGameContent.SFXPowerCustomAction_Fortification", "Fortification" },
};

struct FStr {   // an FString the game reads (ProcessEvent copies the parms; the caller keeps them)
    std::wstring w;
    FStringRaw raw{};
    explicit FStr(const std::string& s) : w(s.begin(), s.end()) {
        w.push_back(L'\0');
        raw = { w.data(), static_cast<int32_t>(w.size()), static_cast<int32_t>(w.size()) };
    }
};
std::string Lower(std::string s) {
    for (char& c : s) c = static_cast<char>(tolower(static_cast<unsigned char>(c)));
    return s;
}
std::string Tlk(int32_t ref) {
    std::string s;
    if (ref > 0) WorldSync::Get().ResolveTlk(ref, s);
    return s;
}
// the pool text without the {Token%b} placeholders the menu can't fill from a class default
std::string StripTokens(const std::string& s) {
    std::string out;
    int depth = 0;
    for (char c : s) {
        if (c == '{') { ++depth; continue; }
        if (c == '}') { if (depth) --depth; continue; }
        if (!depth) out.push_back(c == '\n' || c == '\r' ? ' ' : c);
    }
    return out;
}
int RanksCost(UObject* power, int rank) {   // what ranks 1..rank cost (the instance's RankCosts, by current rank)
    auto& costs = Field<TArray<int32_t>>(power, PowerAction_RankCosts);
    int sum = 0;
    for (int r = 0; r < rank; ++r) sum += (costs.Data && r < costs.Count) ? costs.Data[r] : r + 1;
    return sum;
}
}

ExtraPowers& ExtraPowers::Get() {
    static ExtraPowers instance;
    return instance;
}

void ExtraPowers::Initialize() {
    NetManager& net = NetManager::Get();
    net.RegisterHandler(PacketType::LearnPowerRequest, [this](uint8_t slot, const uint8_t* d, size_t) {
        LearnPowerRequestPacket p; memcpy(&p, d, sizeof(p));
        if (NetManager::Get().IsHost()) HandleRequest(slot, p);
    });
    net.RegisterHandler(PacketType::LearnPowerResult, [this](uint8_t, const uint8_t* d, size_t) {
        LearnPowerResultPacket p; memcpy(&p, d, sizeof(p));
        if (NetManager::Get().IsClient()) HandleResult(p);
    });
    for (const PoolEntry& e : kPool) { PoolText t; t.path = e.path; t.name = e.label; m_pool.push_back(t); }
}

void ExtraPowers::OnSessionEnded() {
    m_haveRules = false;
    m_allowed = false;
    m_status.clear();
}

int ExtraPowers::MaxExtra() const {
    return std::max(0, std::min(GameState::Get().Settings().extraPowerMax.load(), 3));
}

void ExtraPowers::Tick() {
    EngineBridge& eb = EngineBridge::Get();
    if (eb.WorldEpoch() != m_epoch) { m_epoch = eb.WorldEpoch(); m_persisted.clear(); m_firstSeen.clear(); m_settledSinceMs = 0; }
    const double now = EngineBridge::NowMs();
    if (eb.InGame() && eb.WorldSettled() && m_settledSinceMs <= 0) m_settledSinceMs = now;
    if (eb.InGame() && eb.WorldSettled() && now - m_persistMs > 2000.0) { m_persistMs = now; PersistTick(); }
    if (NetManager::Get().IsHost()) { SendRules(now); SendSync(now); }
}

// v0.18.13 (WORKLIST_2026-10-24 J5, 000259: the host learned Warp for Kaidan and hosted from Save_0005, made before it; the
// client joined and claimed Kaidan with no Warp and 3 points, while the host's Kaidan kept Warp and 2). The host's world is
// the truth: every 10 s each party squadmate's extra powers go to every client, which adds what its copy lacks (after a
// load too) and takes the host's talent points. Other players' squadmates get them as well: casts replay by power name.
void ExtraPowers::SendSync(double now) {
    EngineBridge& eb = EngineBridge::Get();
    NetManager& net = NetManager::Get();
    if (net.ConnectedClientCount() == 0 || now - m_syncMs < 10000.0 || !eb.InGame() || !eb.WorldSettled()) return;
    m_syncMs = now;
    SquadManager& sm = SquadManager::Get();
    for (APawn* pawn : eb.CollectPawns()) {
        if (!eb.IsA(pawn, "SFXPawn_Henchman") || !sm.IsPartyPawn(pawn)) continue;
        const SquadmateID id = sm.IdentifySquadmate(pawn);
        if (id == SquadmateID::None) continue;
        int listed = 0;
        for (UObject* pw : ExtrasOf(pawn)) {
            const std::string path = ResolvePath(eb.Name(eb.ClassOf(pw)));   // the pool's path ("" for a class outside it)
            if (path.empty()) continue;
            LearnPowerResultPacket p{};
            p.action = kLearnSync;
            p.ok = 1;
            p.squadmate = id;
            p.allowed = GameState::Get().Settings().extraPowers.load() ? 1 : 0;
            p.maxExtra = static_cast<uint8_t>(MaxExtra());
            p.points = static_cast<int16_t>(std::max(-1, std::min(Field<int32_t>(pawn, BioPawn_TalentPoints), 999)));
            CopyToField(p.powerClass, path);
            net.Broadcast(CH_LOBBY, p, true);
            ++listed;
        }
        // v0.18.16 (protocol 442): the end of this squadmate's list; a client removes what wasn't in it
        LearnPowerResultPacket e{};
        e.action = kLearnSyncEnd;
        e.ok = 1;
        e.squadmate = id;
        e.allowed = GameState::Get().Settings().extraPowers.load() ? 1 : 0;
        e.maxExtra = static_cast<uint8_t>(listed);
        e.points = static_cast<int16_t>(std::max(-1, std::min(Field<int32_t>(pawn, BioPawn_TalentPoints), 999)));
        net.Broadcast(CH_LOBBY, e, true);
    }
}

// v0.18.16 (WORKLIST_2026-10-25 "After the bug fixes" 3): the host's list for a squadmate is complete; extras our copy has
// that the host's doesn't are removed here (the points follow the host's count)
void ExtraPowers::HandleSyncEnd(const LearnPowerResultPacket& p) {
    EngineBridge& eb = EngineBridge::Get();
    const double now = EngineBridge::NowMs();
    std::vector<std::string> listed;
    listed.swap(m_syncListed[static_cast<uint8_t>(p.squadmate)]);
    if (!eb.InGame() || !eb.WorldSettled() || m_settledSinceMs <= 0 || now - m_settledSinceMs < 5000.0) return;
    if (listed.size() != p.maxExtra) return;          // a list cut short (a load in between): wait for the next one
    APawn* pawn = SquadManager::Get().FindCompanion(p.squadmate);
    if (!pawn || !eb.IsLiveObject(pawn)) return;
    bool removed = false;
    for (UObject* pw : ExtrasOf(pawn)) {
        const std::string path = ResolvePath(eb.Name(eb.ClassOf(pw)));
        if (path.empty() || std::find(listed.begin(), listed.end(), Lower(path)) != listed.end()) continue;
        std::string why;
        const bool ok = Unlearn(pawn, path, why, nullptr);
        removed = removed || ok;
        if (m_syncLogs < 30) {
            ++m_syncLogs;
            Log("ExtraPowers: the host's " + eb.NameWithNumber(pawn) + " no longer has " + LabelOf(path) + ": " + (ok ? "removed here too" : "FAILED (" + why + ")"));
        }
    }
    if (removed && p.points >= 0) Field<int32_t>(pawn, BioPawn_TalentPoints) = p.points;   // the host's count, not our refund
}

void ExtraPowers::HandleSync(const LearnPowerResultPacket& p) {
    EngineBridge& eb = EngineBridge::Get();
    const double now = EngineBridge::NowMs();
    // as the re-add after a load (v0.18.11 F1): only in a settled world, a few seconds in
    if (!eb.InGame() || !eb.WorldSettled() || m_settledSinceMs <= 0 || now - m_settledSinceMs < 5000.0) return;
    APawn* pawn = SquadManager::Get().FindCompanion(p.squadmate);
    const std::string path = SafeString(p.powerClass);
    {                                                  // v0.18.16: what the host listed, for kLearnSyncEnd
        auto& seen = m_syncListed[static_cast<uint8_t>(p.squadmate)];
        if (!path.empty() && seen.size() < 16) seen.push_back(Lower(path));
    }
    if (!pawn || !eb.IsLiveObject(pawn) || path.empty()) return;
    if (UObject* pm = Field<UObject*>(pawn, BioPawn_PowerManager); !pm || !eb.IsLiveObject(pm)) return;
    const size_t dot = path.rfind('.');
    if (PowerOfClass(pawn, dot == std::string::npos ? path : path.substr(dot + 1))) {   // has it: only the points
        if (p.points >= 0 && pawn == SquadManager::Get().PossessedPawn()) Field<int32_t>(pawn, BioPawn_TalentPoints) = p.points;
        return;
    }
    std::string why;
    const bool ok = Learn(pawn, path, false, why);
    if (p.points >= 0) Field<int32_t>(pawn, BioPawn_TalentPoints) = p.points;   // the host's count
    if (m_syncLogs < 30) {
        ++m_syncLogs;
        Log("ExtraPowers: the host's " + eb.NameWithNumber(pawn) + " has " + LabelOf(path) + " and our copy didn't: " +
            (ok ? "added (" + why + "); points " + std::to_string(p.points) : "FAILED (" + why + ")"));
    }
}

// ---------------------------------------------------------------------------------------------------------------
// Persistence
// ---------------------------------------------------------------------------------------------------------------
UClass* ExtraPowers::LoadPowerClass(const std::string& path) {
    EngineBridge& eb = EngineBridge::Get();
    if (path.empty()) return nullptr;
    const size_t dot = path.rfind('.');
    if (UClass* c = eb.FindClass(dot == std::string::npos ? path.c_str() : path.c_str() + dot + 1)) return c;
    UObject* engine = eb.SfxEngine();
    if (!engine) return nullptr;
    FStr name(path);
    Parms::GetSeekFreeObject g{ name.raw, eb.FindClass("Class"), nullptr };
    eb.Call(engine, "GetSeekFreeObject", "SFXEngine", &g);
    UObject* cls = static_cast<UObject*>(g.ReturnValue);
    if (!cls || !eb.IsLiveObject(cls)) return nullptr;
    UObject* cdo = eb.FindDefaultObject(static_cast<UClass*>(cls));
    return cdo && eb.IsA(cdo, "SFXPowerCustomActionBase") ? static_cast<UClass*>(cls) : nullptr;
}

namespace {
std::string ShortClass(const std::string& path) {   // "SFXGameContent.SFXPowerCustomAction_Warp" -> "sfxpowercustomaction_warp"
    const size_t dot = path.rfind('.');
    return Lower(dot == std::string::npos ? path : path.substr(dot + 1));
}
}

UObject* ExtraPowers::PowerOfClass(APawn* pawn, const std::string& className) {
    EngineBridge& eb = EngineBridge::Get();
    UObject* pm = pawn ? Field<UObject*>(pawn, BioPawn_PowerManager) : nullptr;
    const std::string want = ShortClass(className);
    if (!pm || want.empty()) return nullptr;
    auto& list = Field<TArray<UObject*>>(pm, PowerManager_Powers);
    for (int i = 0; list.Data && i < std::min(list.Count, 48); ++i)
        if (list.Data[i] && eb.IsLiveObject(list.Data[i]) && Lower(eb.Name(eb.ClassOf(list.Data[i]))) == want) return list.Data[i];
    return nullptr;
}

UObject* ExtraPowers::PowerOfClass(APawn* pawn, UObject* powerClass) {
    return powerClass ? PowerOfClass(pawn, std::string(EngineBridge::Get().Name(powerClass))) : nullptr;
}

bool ExtraPowers::IsOwnPower(APawn* pawn, const std::string& className) {
    EngineBridge& eb = EngineBridge::Get();
    UObject* arch = Field<UObject*>(pawn, Object_ObjectArchetype);
    if (!arch || !eb.IsLiveObject(arch) || !eb.IsA(arch, "BioPawn")) arch = eb.FindDefaultObject(eb.ClassOf(pawn));
    if (!arch) return true;   // can't tell: treat it as its own (never removed by "remove all", never refunded)
    const std::string want = ShortClass(className);
    auto& classes = Field<TArray<UObject*>>(arch, BioPawn_PowerCustomActionClasses);
    for (int i = 0; classes.Data && i < std::min(classes.Count, 256); ++i)
        if (classes.Data[i] && eb.IsLiveObject(classes.Data[i]) && Lower(eb.Name(classes.Data[i])) == want) return true;
    return false;
}

bool ExtraPowers::IsOwnPower(APawn* pawn, UObject* powerClass) {
    return !powerClass || IsOwnPower(pawn, std::string(EngineBridge::Get().Name(powerClass)));
}

void ExtraPowers::PersistLog(const std::string& line) {
    if (m_persistLogs++ < 60) Log("ExtraPowers: " + line);
}

std::vector<UObject*> ExtraPowers::ExtrasOf(APawn* pawn) {
    EngineBridge& eb = EngineBridge::Get();
    std::vector<UObject*> out;
    UObject* pm = pawn ? Field<UObject*>(pawn, BioPawn_PowerManager) : nullptr;
    if (!pm) return out;
    auto& list = Field<TArray<UObject*>>(pm, PowerManager_Powers);
    for (int i = 0; list.Data && i < std::min(list.Count, 48); ++i) {
        UObject* pw = list.Data[i];
        if (pw && eb.IsLiveObject(pw) && !IsOwnPower(pawn, eb.ClassOf(pw))) out.push_back(pw);
    }
    return out;
}

void ExtraPowers::PersistTick() {
    EngineBridge& eb = EngineBridge::Get();
    UObject* save = eb.CurrentSaveGame();
    if (!save) return;
    auto& recs = Field<TArray<uint8_t>>(save, SaveGame_HenchmanRecords);
    if (!recs.Data || recs.Count <= 0 || recs.Count > 32) return;
    const double now = EngineBridge::NowMs();
    for (APawn* pawn : eb.CollectPawns()) {
        UObject* pm = Field<UObject*>(pawn, BioPawn_PowerManager);
        if (!eb.IsA(pawn, "SFXPawn_Henchman") || m_persisted.count(pawn) || !pm || !eb.IsLiveObject(pm)) continue;
        // v0.18.11 (WORKLIST_2026-10-23b F1: AddPower on a henchman that had just shown up after a reload crashed the
        // game, twice): wait until LoadCharacterClassData has run (the manager's MyPawn is the pawn, its Powers list is
        // filled), then 3 s more for the pawn to settle; give up on it after 60 s.
        const double first = m_firstSeen.emplace(pawn, now).first->second;
        const bool ready = Field<UObject*>(pm, PowerManager_MyPawn) == pawn && Field<TArray<UObject*>>(pm, PowerManager_Powers).Count > 0;
        if (!ready || now - first < 3000.0) {
            if (now - first > 60000.0) {
                m_persisted.insert(pawn);
                Log("ExtraPowers: " + eb.NameWithNumber(pawn) + "'s powers never got set up (power manager " + (ready ? "ready" : "not ready") +
                    " after 60 s); its saved extra powers are left out in this world");
            }
            continue;
        }
        m_persisted.insert(pawn);
        const std::string tag = Lower(eb.FNameToString(eb.TagOf(pawn)));
        for (int i = 0; i < recs.Count; ++i) {
            const uint8_t* r = recs.Data + static_cast<size_t>(i) * HenchmanRecord_Stride;
            if (Lower(eb.FNameToString(Field<FNameRaw>(r, HenchmanRecord_Tag))) != tag) continue;
            ReAddFromRecord(pawn, r);
            break;
        }
    }
}

// The records of one henchman: a class the pawn lacks comes back as SFXPowerManager.LoadPowers would set it.
// v0.18.12 (WORKLIST_2026-10-23c G1: on every in-game reload the squadmates' own powers were taken for unplaceable extras
// and their ranks refunded, "has no slot (id 0, 43/43 slots)"; EngineBridge's class index held the classes of the world
// before the reload, so the class compare failed and the class default read id 0): classes compare by name, a power of
// the squadmate's own kit is never an extra, and points come back only when the game really dropped an extra for good
// (its class doesn't load here, or another power holds its slot); every other case leaves it out without a refund.
void ExtraPowers::ReAddFromRecord(APawn* pawn, const uint8_t* rec) {
    EngineBridge& eb = EngineBridge::Get();
    UObject* pm = Field<UObject*>(pawn, BioPawn_PowerManager);
    const auto& pw = *reinterpret_cast<const TArrayRaw*>(rec + HenchmanRecord_Powers);
    const std::string who = eb.NameWithNumber(pawn);
    for (int i = 0; pw.Data && i < std::min(pw.Count, 24); ++i) {
        const uint8_t* e = static_cast<const uint8_t*>(pw.Data) + static_cast<size_t>(i) * PowerRecord_Stride;
        const std::string path = eb.FNameToString(*reinterpret_cast<const FNameRaw*>(e + PowerRecord_ClassName));
        const std::string name = eb.FNameToString(*reinterpret_cast<const FNameRaw*>(e + PowerRecord_Name));
        const int rank = static_cast<int>(*reinterpret_cast<const float*>(e + PowerRecord_Rank));
        const int32_t wheel = *reinterpret_cast<const int32_t*>(e + PowerRecord_Rank + 4);
        const int32_t* evo = reinterpret_cast<const int32_t*>(e);   // EvolvedChoices[6] at 0
        if (path.empty() || Lower(path) == "none") continue;
        if (PowerOfClass(pawn, path) || IsOwnPower(pawn, path)) continue;   // the game loaded it, or one of its own powers
        bool inPool = false;                             // only learnable powers come back (never Unity or a stray class)
        for (const PoolEntry& pe : kPool) inPool |= Lower(pe.path) == Lower(path);
        if (!inPool) {
            PersistLog("the saved " + name + " (" + path + ") of " + who + " left out (not a learnable power)");
            continue;
        }
        const std::string what = "the saved " + name + " (" + path + ", rank " + std::to_string(rank) + ") of " + who;
        UClass* cls = LoadPowerClass(path);
        std::string slotUser;                            // AddPower would replace the power that holds the same id
        int32_t id = 0;
        if (cls) {
            UObject* cdo = eb.FindDefaultObject(cls);
            id = cdo ? Field<int32_t>(cdo, PowerAction_PowerCustomActionID) : 0;
            auto& acts = Field<TArray<UObject*>>(pawn, BioPawn_PowerCustomActions);
            auto& classes = Field<TArray<UObject*>>(pawn, BioPawn_PowerCustomActionClasses);
            // v0.18.11 (F1): the id must sit inside both of the pawn's power arrays, as it does mid-game when Learn works.
            // v0.18.12 (G1): no readable id or no room is not a loss: left out, no points back (the save keeps it until saved again)
            if (id <= 0 || !acts.Data || !classes.Data || id >= acts.Count || id >= classes.Count) {
                PersistLog(what + " left out for now, NO points back: no slot to put it in (id " + std::to_string(id) + ", " +
                           std::to_string(acts.Count) + "/" + std::to_string(classes.Count) + " slots" + (cdo ? "" : ", no class default") + ")");
                continue;
            }
            if (acts.Data[id]) {
                if (Lower(eb.Name(eb.ClassOf(acts.Data[id]))) == ShortClass(path)) continue;   // it has it after all
                slotUser = eb.Name(eb.ClassOf(acts.Data[id]));
            }
        }
        if (!cls || !slotUser.empty()) {             // the game dropped it for good: its points come back
            int32_t& points = Field<int32_t>(pawn, BioPawn_TalentPoints);
            const int refund = rank * (rank + 1) / 2;
            points += refund;
            PersistLog(what + (!cls ? std::string(" doesn't load here (DLC?)") : " shares its slot (id " + std::to_string(id) + ") with " + slotUser) +
                       ": " + std::to_string(refund) + " points back (" + std::to_string(points) + " now)");
            continue;
        }
        PersistLog("re-adding " + name + " (id " + std::to_string(id) + ", rank " + std::to_string(rank) + ") to " + who + " from the save...");
        Parms::AddPower a{ cls, nullptr, {} };
        eb.Call(pm, "AddPower", "SFXPowerManager", &a);
        UObject* power = static_cast<UObject*>(a.ReturnValue);
        if (!power || !eb.IsLiveObject(power)) {
            PersistLog("re-adding " + name + " to " + who + " FAILED (AddPower refused: its power id is taken?)");
            continue;
        }
        uint8_t none[16] = {};
        eb.Call(power, "ResetPower", "SFXPowerCustomActionBase", none);
        Field<float>(power, PowerAction_Rank) = static_cast<float>(rank);
        Field<int32_t>(power, PowerAction_WheelDisplayIndex) = wheel;
        for (int choice = 1; choice <= 3; ++choice)
            for (int k = 0; k < 6; ++k)
                if (evo[k] == choice) {
                    Parms::EvolvePower ev{ static_cast<uint8_t>(k), {} };
                    eb.Call(power, "EvolvePower", "SFXPowerCustomActionBase", &ev);
                    break;
                }
        eb.Call(power, "OnPowersLoaded", "SFXPowerCustomActionBase", none);
        PersistLog("re-added " + name + " rank " + std::to_string(rank) + " for " + who + " from the save");   // v0.18.12 (G5.2): a line of its own
    }
}

// ---------------------------------------------------------------------------------------------------------------
// Learning and removing
// ---------------------------------------------------------------------------------------------------------------
std::string ExtraPowers::LabelOf(const std::string& path) const {   // the game's name once the menu loaded it, else ours
    for (const PoolText& t : m_pool) if (Lower(t.path) == Lower(path)) return t.name;
    const size_t us = path.rfind('_');
    return us == std::string::npos ? path : path.substr(us + 1);
}

std::string ExtraPowers::ResolvePath(const std::string& nameOrPath) {
    const std::string l = Lower(nameOrPath);
    for (const PoolEntry& e : kPool) {
        const std::string p = Lower(e.path);
        const std::string cls = p.substr(p.rfind('.') + 1);                    // sfxpowercustomaction_warp
        const std::string bare = cls.substr(strlen("sfxpowercustomaction_"));  // warp
        if (l == p || l == cls || l == bare || l == "sfxpower_" + bare || Lower(e.label) == l) return e.path;
    }
    return nameOrPath.find('.') != std::string::npos ? nameOrPath : std::string();
}

bool ExtraPowers::Learn(APawn* pawn, const std::string& path, bool check, std::string& why) {
    EngineBridge& eb = EngineBridge::Get();
    UObject* pm = pawn ? Field<UObject*>(pawn, BioPawn_PowerManager) : nullptr;
    if (!pm || !eb.IsA(pawn, "SFXPawn_Henchman")) { why = "no squadmate here"; return false; }
    bool inPool = false;
    for (const PoolEntry& e : kPool) inPool |= Lower(e.path) == Lower(path);
    if (!inPool) { why = "not a power squadmates can learn"; return false; }
    UClass* cls = LoadPowerClass(path);
    if (!cls) { why = "that power doesn't load in this game (DLC?)"; return false; }
    if (PowerOfClass(pawn, cls)) { why = "it already has that power"; return false; }
    UObject* cdo = eb.FindDefaultObject(cls);
    const int32_t id = cdo ? Field<int32_t>(cdo, PowerAction_PowerCustomActionID) : 0;
    if (check) {
        if ((int)ExtrasOf(pawn).size() >= MaxExtra()) { why = "it already has " + std::to_string(MaxExtra()) + " extra powers (the host's limit)"; return false; }
        auto& acts = Field<TArray<UObject*>>(pawn, BioPawn_PowerCustomActions);
        if (id <= 0) { why = "that power has no id"; return false; }
        if (acts.Data && id < acts.Count && acts.Data[id]) { why = "one of its powers uses the same slot (" + std::string(eb.Name(eb.ClassOf(acts.Data[id]))) + ")"; return false; }
        auto& costs = Field<TArray<int32_t>>(cdo, PowerAction_RankCosts);
        const int cost = costs.Data && costs.Count > 0 ? costs.Data[0] : 1;
        const int points = Field<int32_t>(pawn, BioPawn_TalentPoints);
        if (points < cost) { why = "needs " + std::to_string(cost) + " talent points, has " + std::to_string(points); return false; }
    }
    Parms::AddPower a{ cls, nullptr, {} };
    eb.Call(pm, "AddPower", "SFXPowerManager", &a);
    UObject* power = static_cast<UObject*>(a.ReturnValue);
    if (!power || !eb.IsLiveObject(power)) { why = "the game refused to add it (AddPower)"; return false; }
    std::string rw;
    if (!SquadUpgrade::Get().RankUp(pawn, eb.Name(cls), 0, rw)) {
        Parms::RemovePower r{ cls, 0u };
        eb.Call(pm, "RemovePower", "SFXPowerManager", &r);
        why = "rank 1: " + rw;
        return false;
    }
    why = "learned " + LabelOf(path) + " at rank 1";   // v0.18.11 (F5.1): short enough for the packet's reason, by its name
    if (NetManager::Get().IsHost()) m_syncMs = 0;       // v0.18.16: the clients hear it at once
    return true;
}

bool ExtraPowers::Unlearn(APawn* pawn, const std::string& path, std::string& why, int* refunded) {
    EngineBridge& eb = EngineBridge::Get();
    UObject* pm = pawn ? Field<UObject*>(pawn, BioPawn_PowerManager) : nullptr;
    if (!pm) { why = "no squadmate here"; return false; }
    UClass* cls = LoadPowerClass(path);
    UObject* power = cls ? PowerOfClass(pawn, cls) : nullptr;
    if (!power) { why = "it doesn't have that power"; return false; }
    if (IsOwnPower(pawn, cls)) { why = "that is one of its own powers"; return false; }
    const int refund = RanksCost(power, static_cast<int>(Field<float>(power, PowerAction_Rank)));
    Parms::RemovePower r{ cls, 0u };
    if (!eb.Call(pm, "RemovePower", "SFXPowerManager", &r) || !r.ReturnValue) { why = "the game refused to remove it"; return false; }
    Field<int32_t>(pawn, BioPawn_TalentPoints) += refund;
    if (refunded) *refunded = refund;
    why = "removed " + LabelOf(path) + ", " + std::to_string(refund) + " points back";
    if (NetManager::Get().IsHost()) m_syncMs = 0;       // v0.18.16: every client removes it at once (kLearnSyncEnd)
    return true;
}

int ExtraPowers::UnlearnAll(APawn* pawn, std::string& why) {
    EngineBridge& eb = EngineBridge::Get();
    int n = 0, points = 0;
    for (UObject* pw : ExtrasOf(pawn)) {
        std::string w;
        int refund = 0;
        if (Unlearn(pawn, eb.FullPath(eb.ClassOf(pw)), w, &refund)) { ++n; points += refund; }
    }
    why = "removed " + std::to_string(n) + " extra powers, " + std::to_string(points) + " points back";
    return n;
}

// v0.18.11 (F5.1): a client reports the host's rules (the last kLearnRules), not its own setting
std::string ExtraPowers::RulesText() const {
    if (NetManager::Get().IsClient())
        return m_haveRules ? std::string(m_allowed ? "allowed" : "off") + " by the host, max " + std::to_string(m_max) : std::string("not heard from the host yet");
    return std::string(GameState::Get().Settings().extraPowers.load() ? "allowed" : "off") + ", max " + std::to_string(MaxExtra());
}

void ExtraPowers::SendRules(double now) {
    NetManager& net = NetManager::Get();
    if (net.ConnectedClientCount() == 0 || now - m_rulesMs < 5000.0) return;
    m_rulesMs = now;
    LearnPowerResultPacket p{};
    p.action = kLearnRules;
    p.ok = 1;
    p.allowed = GameState::Get().Settings().extraPowers.load() ? 1 : 0;
    p.maxExtra = static_cast<uint8_t>(MaxExtra());
    net.Broadcast(CH_LOBBY, p, true);
}

void ExtraPowers::HandleRequest(uint8_t slot, const LearnPowerRequestPacket& p) {
    EngineBridge& eb = EngineBridge::Get();
    SquadManager& sm = SquadManager::Get();
    LearnPowerResultPacket r{};
    r.action = p.action;
    r.allowed = GameState::Get().Settings().extraPowers.load() ? 1 : 0;
    r.maxExtra = static_cast<uint8_t>(MaxExtra());
    const SquadmateID claim = sm.ClaimOf(slot);
    r.squadmate = claim;
    const std::string path = ResolvePath(SafeString(p.powerClass));
    CopyToField(r.powerClass, path);
    APawn* pawn = claim != SquadmateID::None ? sm.FindCompanion(claim) : nullptr;
    std::string why;
    bool ok = false;
    if (claim == SquadmateID::None) why = "you have no squadmate";
    else if (!pawn) why = "your squadmate isn't in this area";
    else if (p.action == kLearnPower && !r.allowed) why = "the host hasn't allowed extra powers";
    else if (p.action == kLearnPower) ok = Learn(pawn, path, true, why);
    else if (p.action == kLearnRemove) ok = Unlearn(pawn, path, why, nullptr);
    else if (p.action == kLearnRemoveAll) ok = UnlearnAll(pawn, why) > 0;
    else why = "unknown request";
    r.ok = ok ? 1 : 0;
    r.points = static_cast<int16_t>(pawn ? std::max(-1, std::min(Field<int32_t>(pawn, BioPawn_TalentPoints), 999)) : -1);
    CopyToField(r.reason, why);
    NetManager::Get().SendToSlot(slot, CH_LOBBY, r, true);
    Log("ExtraPowers: Player " + std::to_string(slot + 1) + " asked to " + (p.action == kLearnPower ? "learn " : p.action == kLearnRemove ? "remove " : "remove all extras") +
        path + (pawn ? " for " + eb.NameWithNumber(pawn) : std::string()) + ": " + (ok ? "done (" : "refused (") + why + ")");
}

void ExtraPowers::HandleResult(const LearnPowerResultPacket& p) {
    EngineBridge& eb = EngineBridge::Get();
    m_haveRules = true;
    m_allowed = p.allowed != 0;
    // v0.18.17 (WORKLIST_2026-10-25b M9.1: "rules: off by the host, max 0" after the host's unlearn): the end of a squadmate's
    // list carries its count in maxExtra, not the rule
    if (p.action != kLearnSyncEnd) m_max = p.maxExtra;
    if (p.action == kLearnRules) return;
    if (p.action == kLearnSync) { HandleSync(p); return; }   // v0.18.13 (J5)
    if (p.action == kLearnSyncEnd) { HandleSyncEnd(p); return; }   // v0.18.16
    const std::string path = SafeString(p.powerClass), reason = SafeString(p.reason);
    if (!p.ok) { m_status = "The host refused: " + reason + "."; Log("ExtraPowers: the host refused " + path + ": " + reason); return; }
    APawn* pawn = SquadManager::Get().PossessedPawn();
    if (!pawn) pawn = SquadManager::Get().FindCompanion(p.squadmate);
    std::string why = "no copy of our squadmate here";
    bool ok = false;
    if (pawn) {
        if (p.action == kLearnPower) ok = Learn(pawn, path, false, why);
        else if (p.action == kLearnRemove) ok = Unlearn(pawn, path, why, nullptr);
        else if (p.action == kLearnRemoveAll) ok = UnlearnAll(pawn, why) >= 0;
        if (p.points >= 0) Field<int32_t>(pawn, BioPawn_TalentPoints) = p.points;   // the host's count
    }
    m_status = "The host: " + reason + "." + (ok ? std::string() : " Here: " + why + ".");
    Log("ExtraPowers: the host " + reason + "; on our copy " + (pawn ? eb.NameWithNumber(pawn) : std::string("(none)")) + ": " + (ok ? "done" : "FAILED (" + why + ")"));
}

void ExtraPowers::Request(uint8_t action, const std::string& powerClass) {
    EngineBridge::Get().QueueGameThreadTask([this, action, powerClass]() {
        NetManager& net = NetManager::Get();
        if (!net.IsClient() || !net.IsHandshaken()) { m_status = "Only a co-op player in a session can do that."; return; }
        LearnPowerRequestPacket p{};
        p.action = action;
        CopyToField(p.powerClass, powerClass);
        net.SendToHost(CH_LOBBY, p, true);
        m_status = action == kLearnPower ? "Asked the host to learn it..." : "Asked the host to remove it...";
    });
}

// ---------------------------------------------------------------------------------------------------------------
// The squad menu
// ---------------------------------------------------------------------------------------------------------------
void ExtraPowers::FillView(APawn* pawn, SquadMenuView& v) {
    EngineBridge& eb = EngineBridge::Get();
    const bool host = NetManager::Get().IsHost() || !NetManager::Get().IsActive();
    v.learnAllowed = host ? GameState::Get().Settings().extraPowers.load() : (m_haveRules && m_allowed);
    v.learnMax = host ? MaxExtra() : m_max;
    v.learnStatus = m_status;
    if (!pawn || !eb.IsLiveObject(pawn) || !Field<UObject*>(pawn, BioPawn_PowerManager)) return;
    // mark the extra ones among the powers the menu already lists
    std::vector<UObject*> extras = ExtrasOf(pawn);
    v.extraCount = static_cast<int>(extras.size());
    for (UObject* pw : extras) {
        const std::string name = eb.FNameToString(Field<FNameRaw>(pw, PowerAction_PowerName));
        for (MenuPower& mp : v.powers) if (mp.power == name) { mp.extra = true; mp.classPath = eb.FullPath(eb.ClassOf(pw)); }
    }
    // the pool's text: two classes a refresh (the first look loads their packages)
    for (int n = 0; n < 2 && m_poolNext < m_pool.size(); ++n, ++m_poolNext) {
        PoolText& t = m_pool[m_poolNext];
        t.tried = true;
        UClass* cls = LoadPowerClass(t.path);
        UObject* cdo = cls ? eb.FindDefaultObject(cls) : nullptr;
        if (!cdo) continue;
        t.loaded = true;
        const std::string name = Tlk(Field<int32_t>(cdo, PowerAction_DisplayName));
        if (!name.empty()) t.name = name;
        t.desc = StripTokens(Tlk(Field<int32_t>(cdo, PowerAction_Description)));
        auto& costs = Field<TArray<int32_t>>(cdo, PowerAction_RankCosts);
        t.cost = costs.Data && costs.Count > 0 ? costs.Data[0] : 1;
        t.id = Field<int32_t>(cdo, PowerAction_PowerCustomActionID);
        t.icon = Field<int32_t>(cdo, PowerAction_Icon);   // v0.18.16
    }
    auto& acts = Field<TArray<UObject*>>(pawn, BioPawn_PowerCustomActions);
    for (const PoolText& t : m_pool) {
        MenuLearn l;
        l.path = t.path; l.name = t.name; l.desc = t.desc; l.cost = t.cost; l.icon = t.icon;
        if (!t.tried) l.why = "loading...";
        else if (!t.loaded) l.why = "not in this game (DLC?)";
        else if (acts.Data && t.id > 0 && t.id < acts.Count && acts.Data[t.id])
            l.why = eb.ClassOf(acts.Data[t.id]) && Lower(eb.FullPath(eb.ClassOf(acts.Data[t.id]))) == Lower(t.path) ? "has it" : "uses the same slot as one of its powers";
        if (l.why == "has it") continue;
        v.learnable.push_back(std::move(l));
    }
}

// ---------------------------------------------------------------------------------------------------------------
// Probes: extrapowers [tag] | learn <tag> <power> | unlearn <tag> <power|all>
// ---------------------------------------------------------------------------------------------------------------
void ExtraPowers::Probe(const std::string& cmd, const std::string& args) {
    EngineBridge& eb = EngineBridge::Get();
    std::istringstream in(args);
    std::string tag, power;
    in >> tag >> power;
    APawn* pawn = nullptr;
    for (APawn* p : eb.CollectPawns())
        if (eb.IsA(p, "SFXPawn_Henchman") && (tag.empty() || Lower(eb.FNameToString(eb.TagOf(p))) == Lower(tag) ||
                                              Lower(eb.FNameToString(eb.TagOf(p))) == "hench_" + Lower(tag))) { pawn = p; break; }
    if (!pawn) { Log("ExtraPowers: " + cmd + ": no henchman '" + tag + "' here"); return; }
    std::string why;
    if (cmd == "learn") {
        const bool ok = Learn(pawn, ResolvePath(power), true, why);
        Log("ExtraPowers: learn " + power + " for " + eb.NameWithNumber(pawn) + ": " + (ok ? "OK, " : "refused, ") + why +
            "; points now " + std::to_string(Field<int32_t>(pawn, BioPawn_TalentPoints)));
        return;
    }
    if (cmd == "unlearn") {
        const bool ok = Lower(power) == "all" ? UnlearnAll(pawn, why) > 0 : Unlearn(pawn, ResolvePath(power), why, nullptr);
        Log("ExtraPowers: unlearn " + power + " for " + eb.NameWithNumber(pawn) + ": " + (ok ? "OK, " : "refused, ") + why +
            "; points now " + std::to_string(Field<int32_t>(pawn, BioPawn_TalentPoints)));
        return;
    }
    std::string list;
    for (UObject* pw : ExtrasOf(pawn))
        list += " " + eb.FNameToString(Field<FNameRaw>(pw, PowerAction_PowerName)) + "@" + std::to_string(static_cast<int>(Field<float>(pw, PowerAction_Rank)));
    Log("ExtraPowers: " + eb.NameWithNumber(pawn) + " extras:" + (list.empty() ? std::string(" none") : list) + "; points " +
        std::to_string(Field<int32_t>(pawn, BioPawn_TalentPoints)) + "; rules: " + RulesText() + (m_persisted.count(pawn) ? "; its save records were checked in this world" : "; its save records not checked yet"));
}

} // namespace ME3Coop
