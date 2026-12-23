#include "SquadLoadout.hpp"

#include <algorithm>
#include <cctype>
#include <cstdio>
#include <cstring>

#include "Core/Log.hpp"
#include "Network/NetManager.hpp"
#include "Util/Validation.hpp"
#include "SquadManager.hpp"

namespace ME3Coop {

using namespace Sdk;

namespace {
const char* kGroupNames[kLoadoutGroups] = { "Assault rifle", "Shotgun", "Sniper rifle", "SMG", "Pistol", "Heavy weapon" };

std::string LowerStr(std::string s) {
    for (auto& c : s) c = static_cast<char>(tolower(static_cast<unsigned char>(c)));
    return s;
}
std::string AfterDot(const std::string& s) {
    const size_t dot = s.rfind('.');
    return dot == std::string::npos ? s : s.substr(dot + 1);
}
bool IsNoneName(const std::string& s) { return s.empty() || LowerStr(s) == "none"; }
} // namespace

SquadLoadout& SquadLoadout::Get() {
    static SquadLoadout instance;
    return instance;
}

void SquadLoadout::Initialize() {
    NetManager& net = NetManager::Get();
    net.RegisterHandler(PacketType::LoadoutRequest, [this](uint8_t slot, const uint8_t* d, size_t) {
        LoadoutRequestPacket p; memcpy(&p, d, sizeof(p));
        if (NetManager::Get().IsHost()) HandleRequest(slot, p);
    });
    net.RegisterHandler(PacketType::LoadoutState, [this](uint8_t, const uint8_t* d, size_t) {
        LoadoutStatePacket p; memcpy(&p, d, sizeof(p));
        if (NetManager::Get().IsClient()) HandleState(p);
    });
}

void SquadLoadout::OnSessionEnded() {
    m_haveState = false;
    m_state = LoadoutStatePacket{};
    m_status.clear();
    m_askedFor = SquadmateID::None;
    m_askedEpoch = 0;
}

std::string SquadLoadout::ShortWeaponName(const std::string& loadoutName) {
    std::string s = AfterDot(loadoutName);
    if (LowerStr(s.substr(0, 10)) == "sfxweapon_") s = s.substr(10);
    std::replace(s.begin(), s.end(), '_', ' ');
    return s;
}

// Static functions run on any object of their class; the class default object is always loaded.
UObject* SquadLoadout::LoadoutDefault() {
    EngineBridge& eb = EngineBridge::Get();
    if (m_cdo && !eb.IsPendingKill(m_cdo)) return m_cdo;
    m_cdo = nullptr;
    TArray<UObject*>* objs = eb.GObjects();
    for (int32_t i = 0; objs && i < objs->Count; ++i) {
        UObject* o = objs->Data[i];
        if (o && strcmp(eb.Name(o), "Default__SFXPlayerSquadLoadoutData") == 0) { m_cdo = o; break; }
    }
    return m_cdo;
}

uint8_t* SquadLoadout::EngineRecord(const std::string& tag, int* index) {
    EngineBridge& eb = EngineBridge::Get();
    UObject* engine = eb.SfxEngine();
    if (!engine) return nullptr;
    auto& recs = Field<TArray<uint8_t>>(engine, SFXEngine_HenchmanRecords);
    const std::string want = LowerStr(tag);
    for (int i = 0; recs.Data && i < std::min(recs.Count, 32); ++i) {
        uint8_t* r = recs.Data + static_cast<size_t>(i) * HenchmanRecord_Stride;
        if (LowerStr(eb.FNameToString(Field<FNameRaw>(r, HenchmanRecord_Tag))) != want) continue;
        if (index) *index = i;
        return r;
    }
    return nullptr;
}

bool SquadLoadout::GroupAllowed(const FNameRaw& tag, int group) {
    UObject* cdo = LoadoutDefault();
    if (!cdo || group < 0 || group >= kLoadoutGroups) return false;
    Parms::CanHenchmanUseWeaponGroup p{ tag, static_cast<uint8_t>(group), {}, 0 };
    return EngineBridge::Get().Call(cdo, "CanHenchmanUseWeaponGroup", "SFXPlayerSquadLoadoutData", &p) && p.ReturnValue != 0;
}

std::vector<FNameRaw> SquadLoadout::GroupWeapons(int group) {
    std::vector<FNameRaw> out;
    UObject* cdo = LoadoutDefault();
    if (!cdo || group < 0 || group >= kLoadoutGroups) return out;
    auto& list = Field<TArray<uint8_t>>(cdo, LoadoutData_WeaponGroups + static_cast<size_t>(group) * LoadoutData_GroupStride);
    for (int i = 0; list.Data && i < std::min(list.Count, 64); ++i)
        out.push_back(Field<FNameRaw>(list.Data + static_cast<size_t>(i) * LoadoutWeaponInfo_Stride, LoadoutWeaponInfo_ClassName));
    return out;
}

bool SquadLoadout::FindInGroup(int group, const std::string& name, FNameRaw& out) {
    EngineBridge& eb = EngineBridge::Get();
    const std::string want = LowerStr(name);
    for (const FNameRaw& n : GroupWeapons(group)) {
        const std::string s = LowerStr(eb.FNameToString(n));
        // Full loadout name, class name, the label the probe prints ("SniperRifle_Mantis"), or its last word
        // ("Mantis"; v0.14.0, Cowork W1b).
        const std::string label = LowerStr(ShortWeaponName(eb.FNameToString(n))), wantLabel = LowerStr(ShortWeaponName(name));
        const bool lastWord = wantLabel.find(' ') == std::string::npos && label.size() > wantLabel.size() &&
                              label.compare(label.size() - wantLabel.size() - 1, std::string::npos, " " + wantLabel) == 0;
        if (s == want || AfterDot(s) == AfterDot(want) || label == wantLabel || lastWord) { out = n; return true; }
    }
    return false;
}

// SFXEngine.PlayerVariables (TMap<FName,int>): each element read is confirmed with the game's own
// GetPlayerVariable, so a wrong guess about the map's layout only ever hides weapons.
void SquadLoadout::RefreshOwned(bool force) {
    const double now = EngineBridge::NowMs();
    if (!force && now - m_ownedMs < 10000.0) return;
    m_ownedMs = now;
    m_owned.clear();
    m_ownedRead = m_ownedConfirmed = 0;
    EngineBridge& eb = EngineBridge::Get();
    UObject* engine = eb.SfxEngine();
    if (!engine) return;
    auto& elems = Field<TArray<uint8_t>>(engine, SFXEngine_PlayerVariables);
    if (!elems.Data || elems.Count <= 0 || elems.Count > 8192 ||
        !IsValidReadPtr(elems.Data, static_cast<size_t>(elems.Count) * PlayerVarElement_Stride)) return;
    for (int i = 0; i < elems.Count; ++i) {
        const uint8_t* e = elems.Data + static_cast<size_t>(i) * PlayerVarElement_Stride;
        const FNameRaw key = *reinterpret_cast<const FNameRaw*>(e);
        if ((key.Index >> 29) >= 8 || key.Number < 0 || key.Number > 100000) continue;
        const int32_t value = *reinterpret_cast<const int32_t*>(e + PlayerVarElement_Value);
        const std::string name = eb.FNameToString(key);
        if (name.empty() || name == "None") continue;
        ++m_ownedRead;
        Parms::GetPlayerVariable g{ key, 0 };
        if (!eb.Call(engine, "GetPlayerVariable", "SFXEngine", &g) || g.ReturnValue != value) continue;
        ++m_ownedConfirmed;
        m_owned[LowerStr(name)] = value;
    }
}

bool SquadLoadout::Owned(const std::string& loadoutName, int group) {
    EngineBridge& eb = EngineBridge::Get();
    const std::vector<FNameRaw> list = GroupWeapons(group);
    if (!list.empty() && LowerStr(eb.FNameToString(list[0])) == LowerStr(loadoutName)) return true;   // the game's fallback
    RefreshOwned();
    // v0.14.0 (Cowork W1a: Garrus's Black Widow didn't count as owned): SFXWeapon.Upgrade keys a weapon by its
    // full path (Name(PathName(WeaponClass))); the squad screen's test uses the class name. Either counts.
    for (const std::string& k : { LowerStr(loadoutName), LowerStr(AfterDot(loadoutName)) }) {
        auto it = m_owned.find(k);
        if (it != m_owned.end() && it->second > 0) return true;
    }
    return false;
}

UClass* SquadLoadout::WeaponClass(const FNameRaw& name) {
    UObject* cdo = LoadoutDefault();
    if (!cdo) return nullptr;
    Parms::FindWeaponClass p{ name, nullptr };
    if (!EngineBridge::Get().Call(cdo, "FindWeaponClass", "SFXPlayerSquadLoadoutData", &p)) return nullptr;
    return static_cast<UClass*>(p.ReturnValue);
}

bool SquadLoadout::Apply(APawn* pawn, const std::string& tag, int group, const FNameRaw& weapon, std::string& why) {
    EngineBridge& eb = EngineBridge::Get();
    uint8_t* rec = EngineRecord(tag);
    if (!rec) { why = "no loadout record for " + tag + " in this game"; return false; }
    const FNameRaw recTag = Field<FNameRaw>(rec, HenchmanRecord_Tag);
    if (!GroupAllowed(recTag, group)) { why = std::string("this squadmate can't use a ") + kGroupNames[group]; return false; }
    // CreateWeapons puts the group's default into the record when the class can't be found here.
    if (!WeaponClass(weapon)) { why = "that weapon isn't loaded in this area; pick it on the Normandy"; return false; }
    FNameRaw& slot = Field<FNameRaw>(rec, HenchmanRecord_LoadoutWeapons + static_cast<size_t>(group) * sizeof(FNameRaw));
    slot = weapon;
    if (pawn && !eb.IsPendingKill(pawn) && eb.IsA(pawn, "SFXPawn_Henchman")) {
        Parms::CreateWeapons cw{ nullptr, 0u };
        if (!eb.Call(pawn, "CreateWeapons", "SFXPawn_Henchman", &cw)) { why = "CreateWeapons not found"; return false; }
        rec = EngineRecord(tag);
        if (!rec || !eb.FNameEquals(Field<FNameRaw>(rec, HenchmanRecord_LoadoutWeapons + static_cast<size_t>(group) * sizeof(FNameRaw)), weapon)) {
            why = "the game put the default weapon back";
            return false;
        }
    }
    return true;
}

void SquadLoadout::SendState(uint8_t slot, uint8_t result, const std::string& reason) {
    EngineBridge& eb = EngineBridge::Get();
    LoadoutStatePacket p{};
    p.squadmate = SquadManager::Get().ClaimOf(slot);
    p.result = result;
    CopyToField(p.reason, reason);
    const SquadmateInfo* info = GetSquadmateInfo(p.squadmate);
    uint8_t* rec = info ? EngineRecord(info->tags[0]) : nullptr;
    if (rec) {
        const FNameRaw recTag = Field<FNameRaw>(rec, HenchmanRecord_Tag);
        int truncated = 0;
        for (int g = 0; g < kLoadoutGroups; ++g) {
            if (!GroupAllowed(recTag, g)) continue;
            p.allowedMask |= static_cast<uint8_t>(1u << g);
            const std::string cur = eb.FNameToString(Field<FNameRaw>(rec, HenchmanRecord_LoadoutWeapons + static_cast<size_t>(g) * sizeof(FNameRaw)));
            if (!IsNoneName(cur)) CopyToField(p.current[g], cur);
            for (const FNameRaw& w : GroupWeapons(g)) {
                const std::string name = eb.FNameToString(w);
                if (IsNoneName(name) || !Owned(name, g)) continue;
                if (p.optionCount >= kMaxLoadoutOptions) { ++truncated; continue; }
                LoadoutOptionWire& o = p.options[p.optionCount++];
                o.group = static_cast<uint8_t>(g);
                CopyToField(o.weapon, name);
            }
        }
        if (truncated) Log("SquadLoadout: " + std::to_string(truncated) + " owned weapons didn't fit the list for Player " + std::to_string(slot + 1));
    } else if (info && result == LoadoutResult::Info) {
        CopyToField(p.reason, std::string("no loadout record for ") + info->name + " in the host's game");
    }
    NetManager::Get().SendToSlot(slot, CH_LOBBY, p, true);
}

void SquadLoadout::HandleRequest(uint8_t slot, const LoadoutRequestPacket& in) {
    if (slot == 0 || slot >= kMaxPlayers) return;
    SquadManager& sm = SquadManager::Get();
    const SquadmateID claim = sm.ClaimOf(slot);
    const SquadmateInfo* info = GetSquadmateInfo(claim);
    const std::string who = sm.PlayerName(slot);
    if (!info) { SendState(slot, LoadoutResult::Refused, "claim a squadmate first"); return; }
    if (in.group == kLoadoutJustState) { SendState(slot, LoadoutResult::Info, ""); return; }
    const std::string name = SafeString(in.weapon);
    std::string why;
    FNameRaw weapon{};
    if (in.group >= kLoadoutGroups) why = "unknown weapon group";
    else if (!FindInGroup(in.group, name, weapon)) why = std::string("no ") + kGroupNames[in.group] + " called " + ShortWeaponName(name);
    else if (!Owned(EngineBridge::Get().FNameToString(weapon), in.group)) why = "Shepard doesn't have that weapon yet";
    else if (sm.HostSpecialSection() != "") why = "not during a special section";
    const bool ok = why.empty() && Apply(sm.FindCompanion(claim), info->tags[0], in.group, weapon, why);
    Log("SquadLoadout: " + who + " asked for " + ShortWeaponName(name) + " for " + info->name + ": " + (ok ? "done" : "refused (" + why + ")"));
    SendState(slot, ok ? LoadoutResult::Changed : LoadoutResult::Refused, ok ? ShortWeaponName(name) : why);
}

void SquadLoadout::HandleState(const LoadoutStatePacket& in) {
    EngineBridge& eb = EngineBridge::Get();
    m_state = in;
    m_haveState = true;
    const std::string reason = SafeString(in.reason);
    if (in.result == LoadoutResult::Changed) m_status = "Weapon changed: " + reason + ".";
    else if (in.result == LoadoutResult::Refused) m_status = "Refused: " + reason + ".";
    else m_status = reason;
    // Mirror the host's loadout into our own records and copy, so the weapon we hold is the one the host's
    // copy gets (CompanionWeapon).
    const SquadmateInfo* info = GetSquadmateInfo(in.squadmate);
    uint8_t* rec = info ? EngineRecord(info->tags[0]) : nullptr;
    if (!rec) return;
    int changed = 0;
    for (int g = 0; g < kLoadoutGroups; ++g) {
        if (!(in.allowedMask & (1u << g))) continue;
        const std::string want = SafeString(in.current[g]);
        FNameRaw name{};
        if (IsNoneName(want) || !FindInGroup(g, want, name)) continue;
        FNameRaw& slot = Field<FNameRaw>(rec, HenchmanRecord_LoadoutWeapons + static_cast<size_t>(g) * sizeof(FNameRaw));
        if (eb.FNameEquals(slot, name)) continue;
        if (!WeaponClass(name)) { Log("SquadLoadout: " + ShortWeaponName(want) + " isn't loaded here; kept our record"); continue; }
        slot = name;
        ++changed;
    }
    if (!changed) return;
    SquadManager& sm = SquadManager::Get();
    APawn* pawn = sm.PossessedPawn();
    if (!pawn) pawn = sm.FindCompanion(in.squadmate);
    if (pawn && eb.IsA(pawn, "SFXPawn_Henchman")) {
        Parms::CreateWeapons cw{ nullptr, 0u };
        eb.Call(pawn, "CreateWeapons", "SFXPawn_Henchman", &cw);
    }
    Log("SquadLoadout: took the host's loadout for " + std::string(info->name) + " (" + std::to_string(changed) + " groups changed" +
        (pawn ? ", " + eb.NameWithNumber(pawn) + " re-armed)" : ", applied when it next appears)"));
}

void SquadLoadout::Tick() {
    NetManager& net = NetManager::Get();
    if (!net.IsClient() || !net.IsHandshaken()) return;
    EngineBridge& eb = EngineBridge::Get();
    const SquadmateID mine = SquadManager::Get().ClaimOf(net.MySlot());
    if (mine == SquadmateID::None) {
        if (m_haveState) { m_haveState = false; m_status.clear(); }
        m_askedFor = SquadmateID::None;
        return;
    }
    const double now = EngineBridge::NowMs();
    if ((mine != m_askedFor || eb.WorldEpoch() != m_askedEpoch) && eb.WorldSettled() && now - m_askedMs > 2000.0) {
        m_askedFor = mine;
        m_askedEpoch = eb.WorldEpoch();
        RequestState();
    }
}

void SquadLoadout::RequestState() {
    NetManager& net = NetManager::Get();
    if (!net.IsClient() || !net.IsHandshaken()) return;
    m_askedMs = EngineBridge::NowMs();
    LoadoutRequestPacket p{};
    net.SendToHost(CH_LOBBY, p, true);
}

void SquadLoadout::RequestWeapon(int group, const std::string& weapon) {
    NetManager& net = NetManager::Get();
    if (!net.IsClient() || !net.IsHandshaken() || group < 0 || group >= kLoadoutGroups) return;
    LoadoutRequestPacket p{};
    p.group = static_cast<uint8_t>(group);
    CopyToField(p.weapon, weapon);
    net.SendToHost(CH_LOBBY, p, true);
    m_status = "Asking the host for " + ShortWeaponName(weapon) + "...";
    Log("SquadLoadout: asked the host for " + weapon + " (group " + std::to_string(group) + ")");   // v0.21.130
}

void SquadLoadout::Fill(std::vector<LoadoutGroupRow>& rows, std::string& squad, std::string& status) const {
    rows.clear();
    squad.clear();
    status = m_status;
    if (!m_haveState || m_state.squadmate != SquadManager::Get().ClaimOf(NetManager::Get().MySlot())) return;
    if (const SquadmateInfo* info = GetSquadmateInfo(m_state.squadmate)) squad = info->name;
    for (int g = 0; g < kLoadoutGroups; ++g) {
        if (!(m_state.allowedMask & (1u << g))) continue;
        LoadoutGroupRow r;
        r.group = g;
        r.current = SafeString(m_state.current[g]);
        for (uint8_t i = 0; i < m_state.optionCount && i < kMaxLoadoutOptions; ++i)
            if (m_state.options[i].group == g) r.options.push_back(SafeString(m_state.options[i].weapon));
        rows.push_back(std::move(r));
    }
}

// Probe `loadout [tag]`: the live engine records (what the squad screen edits and the next save writes),
// the groups each squadmate may use and the weapons Shepard owns per group.
void SquadLoadout::ProbeRecords(const std::string& tag) {
    EngineBridge& eb = EngineBridge::Get();
    UObject* engine = eb.SfxEngine();
    if (!engine) { Log("SquadLoadout: no SFXEngine"); return; }
    RefreshOwned(true);
    Log("SquadLoadout: player variables read " + std::to_string(m_ownedRead) + ", confirmed by GetPlayerVariable " +
        std::to_string(m_ownedConfirmed) + (LoadoutDefault() ? "" : "; Default__SFXPlayerSquadLoadoutData NOT found"));
    auto& recs = Field<TArray<uint8_t>>(engine, SFXEngine_HenchmanRecords);
    for (int i = 0; recs.Data && i < std::min(recs.Count, 32); ++i) {
        uint8_t* r = recs.Data + static_cast<size_t>(i) * HenchmanRecord_Stride;
        const FNameRaw recTag = Field<FNameRaw>(r, HenchmanRecord_Tag);
        const std::string t = eb.FNameToString(recTag);
        if (!tag.empty() && LowerStr(t).find(LowerStr(tag)) == std::string::npos) continue;
        std::string line = "SquadLoadout: engine record " + t + ":";
        for (int g = 0; g < kLoadoutGroups; ++g) {
            const bool allowed = GroupAllowed(recTag, g);
            const std::string cur = eb.FNameToString(Field<FNameRaw>(r, HenchmanRecord_LoadoutWeapons + static_cast<size_t>(g) * sizeof(FNameRaw)));
            if (!allowed && IsNoneName(cur)) continue;
            line += std::string(" [") + kGroupNames[g] + (allowed ? "" : " (not allowed)") + ": " + (IsNoneName(cur) ? "-" : ShortWeaponName(cur));
            if (allowed) {
                std::string owned;
                int n = 0;
                for (const FNameRaw& w : GroupWeapons(g)) {
                    const std::string name = eb.FNameToString(w);
                    if (IsNoneName(name) || !Owned(name, g)) continue;
                    owned += (n++ ? ", " : "") + ShortWeaponName(name);
                }
                line += "; owned " + std::to_string(n) + (n ? ": " + owned : "");
            }
            line += "]";
        }
        Log(line);
    }
}

} // namespace ME3Coop
