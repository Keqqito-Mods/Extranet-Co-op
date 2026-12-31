#include "PortRanks.hpp"
#include "PortPad.hpp"

#include <algorithm>
#include <cctype>
#include <cstdlib>
#include <sstream>
#include <cstring>
#include <unordered_map>

#include "Core/GameInfo.hpp"
#include "Core/Log.hpp"
#include "Network/NetManager.hpp"
#include "Util/Validation.hpp"
#include "GameState.hpp"
#include "PortSquad.hpp"
#include "PortBorrow.hpp"
#include "SdkLayout.hpp"

namespace ME3Coop {

// v0.20.49: what the menu shows of an item string: ME1's "<key>|<shown>", or a class path's last part
// v0.19.146: then the game's own weapon name where the game registered one (ME2 SFXWeapon.GetPrettyName), else the class name without
// its "SFXWeapon_" / "SFXHeavyWeapon_" prefix (ME2 QA 001075). Game thread (GameWeaponName calls the game).
static std::string GameWeaponName(const std::string& w);
static std::string MenuShown(const std::string& w) {
    const size_t bar = w.find('|');
    if (bar != std::string::npos) return w.substr(bar + 1);
    const std::string game = GameWeaponName(w);
    if (!game.empty()) return game;
    std::string s = w.substr(w.find('.') + 1);
    for (const char* prefix : { "SFXHeavyWeapon_", "SFXWeapon_" })
        if (s.rfind(prefix, 0) == 0) return s.substr(strlen(prefix));
    return s;
}

// name -> {the game's name ("" = unknown), when to ask again}; a class not loaded here is asked again after 30 s
struct ShownEntry { std::string name; double retryMs = 0; };
static std::unordered_map<std::string, ShownEntry>& ShownCache() { static std::unordered_map<std::string, ShownEntry> s; return s; }
static std::string GameWeaponName(const std::string& w) {
    const PortGame::SquadMenuSupport* sup = PortGame::GetSquadMenuSupport();
    if (!sup || !sup->weaponShown || w.empty() || w.find('|') != std::string::npos) return {};
    auto& cache = ShownCache();
    const double now = EngineBridge::NowMs();
    auto it = cache.find(w);
    if (it != cache.end() && (!it->second.name.empty() || now < it->second.retryMs)) return it->second.name;
    if (cache.size() > 256) cache.clear();
    ShownEntry& e = cache[w];
    e.name = sup->weaponShown(w);
    e.retryMs = now + 30000.0;
    if (!e.name.empty()) Log("PortRanks: the menu names " + w + " \"" + e.name + "\"");
    return e.name;
}


namespace PortGame {
static const PointsAccess*& PointsSlot() { static const PointsAccess* s = nullptr; return s; }
const PointsAccess* GetPointsAccess() { return PointsSlot(); }
void RegisterPointsAccess(const PointsAccess* access) { PointsSlot() = access; }
static const SquadMenuSupport*& MenuSlot() { static const SquadMenuSupport* s = nullptr; return s; }   // v0.19.71
const SquadMenuSupport* GetSquadMenuSupport() { return MenuSlot(); }
void RegisterSquadMenuSupport(const SquadMenuSupport* support) { MenuSlot() = support; }
}

PortRanks& PortRanks::Get() {
    static PortRanks instance;
    return instance;
}

constexpr int kLentPoints = 20;   // v0.19.18: more than any one rank costs (ME2: 4 at most)

// ME2: "SFXPower_Overload" -> "Overload". ME1 (v0.20.0): talents are "<talent ID>:<name>" -> the name.
static std::string Label(const std::string& power) {
    if (power.rfind("SFXPower_", 0) == 0) return power.substr(9);
    size_t digits = 0;
    while (digits < power.size() && isdigit(static_cast<unsigned char>(power[digits]))) ++digits;
    return digits > 0 && digits < power.size() && power[digits] == ':' ? power.substr(digits + 1) : power;
}

// v0.21.22 (ME2 QA 001528: the status line read "JacobPassive ranked up"): the menu's own name for the power (its row's), else Label
static std::string Shown(const std::vector<PortGame::RankRow>& rows, const std::string& power) {
    for (const auto& r : rows)
        if (r.power == power && !r.name.empty()) return r.name;
    return Label(power);
}

static void SendGearState(uint8_t slot, APawn* pawn, uint8_t result, const std::string& reason);   // v0.19.72

// v0.21.15 (ME2 protocol 514; ME2 QA 001478: the client's menu read 0 points after the host had gained 10): SquadRankResult with
// ok = kRankPointsOnly and no power is only the host's count of the player's squadmate's unspent points; its copy takes it.
// The host sends it with every loadout state the open menu asks for (at once, then every 5 s). ME1 sends it from its own
// protocol bump on (me1-code turns kSendsPoints on then); every port's client reads it. ME1 sends it from v0.21.39 (protocol 513).
constexpr uint8_t kRankPointsOnly = 2;
constexpr bool kSendsPoints = GameInfo::kGameId == 2 || GameInfo::kGameId == 1;
static void SendPointsState(uint8_t slot, APawn* pawn) {
    const PortGame::PointsAccess* pa = PortGame::GetPointsAccess();
    if (!kSendsPoints || !pawn || !pa) return;
    const int pts = pa->get(pawn);
    if (pts < 0) return;
    SquadRankResultPacket r{};
    r.ok = kRankPointsOnly;
    r.pointsAfter = pts;
    NetManager::Get().SendToSlot(slot, CH_LOBBY, r, true);
}

void PortRanks::Initialize() {
    NetManager& net = NetManager::Get();
    // Host: a player buys a rank for the squadmate it controls; slot from the connection, the pawn from its claim.
    net.RegisterHandler(PacketType::SquadRankRequest, [](uint8_t slot, const uint8_t* d, size_t) {
        NetManager& n = NetManager::Get();
        if (!n.IsHost() || slot == 0 || slot >= kMaxPlayers) return;
        SquadRankRequestPacket p; memcpy(&p, d, sizeof(p));
        const std::string power = SafeString(p.power);
        SquadRankResultPacket r{};
        r.evo = p.evo;
        CopyToField(r.power, power);
        APawn* pawn = PortSquad::Get().FindCompanion(PortSquad::Get().ClaimOf(slot));
        std::string why = pawn ? PortGame::BuyRank(pawn, power, p.evo, r.pointsAfter) : std::string("no squadmate of yours here");
        r.ok = why.empty() ? 1 : 0;
        CopyToField(r.reason, why);
        Log("PortRanks: Player " + std::to_string(slot + 1) + " buys " + power + (p.evo ? " (evolution " + std::to_string(p.evo) + ")" : "") +
            ": " + (why.empty() ? "done, " + std::to_string(r.pointsAfter) + " points left" : "refused: " + why));
        n.SendToSlot(slot, CH_LOBBY, r, true);
    });
    // Client: the host's answer; an OK is bought on our copy too.
    net.RegisterHandler(PacketType::SquadRankResult, [this](uint8_t, const uint8_t* d, size_t) {
        if (!NetManager::Get().IsClient()) return;
        SquadRankResultPacket r; memcpy(&r, d, sizeof(r));
        if (r.ok == kRankPointsOnly) {   // v0.21.15: the host's count only (a buy still waiting stays waiting)
            const PortGame::PointsAccess* pa = PortGame::GetPointsAccess();
            APawn* pawn = PortSquad::Get().PossessedPawn();
            const int before = pa && pawn ? pa->get(pawn) : -1;
            if (before >= 0 && r.pointsAfter >= 0 && before != r.pointsAfter) {
                pa->set(pawn, r.pointsAfter);
                Log("PortRanks: our copy had " + std::to_string(before) + " unspent points; set to the host's " + std::to_string(r.pointsAfter));
                m_refreshMs = 0;
            }
            return;
        }
        m_waiting = false;
        const std::string power = SafeString(r.power);
        if (!r.ok) {
            m_status = Shown(m_rows, power) + ": the host refused (" + SafeString(r.reason) + ")";
            Log("PortRanks: " + m_status);
            return;
        }
        int ours = -1, before = -1;
        std::string local = "no squadmate of ours";
        if (APawn* pawn = PortSquad::Get().PossessedPawn()) {
            // v0.19.18 (ME2 WORKLIST_2026-10-27b item 1, relay 000403: our copy had 0 points and stayed a rank behind): lend
            // our copy enough points for this rank, buy it, then take the host's count, bought or not bought back to ours
            const PortGame::PointsAccess* pa = r.pointsAfter >= 0 ? PortGame::GetPointsAccess() : nullptr;
            if (pa) before = pa->get(pawn);
            if (before >= 0) {
                pa->set(pawn, before + kLentPoints);
                // v0.20.6 (ME1 Cowork, E25-5: the buy's read-back said `points 25 -> 24` on a copy that had 5)
                Log("PortRanks: our copy had " + std::to_string(before) + " points; lent " + std::to_string(kLentPoints) +
                    " for the host's buy (the points read back next count them), then set to the host's " + std::to_string(r.pointsAfter));
            }
            local = PortGame::BuyRank(pawn, power, r.evo, ours);
            if (before >= 0) { pa->set(pawn, local.empty() ? r.pointsAfter : before); ours = pa->get(pawn); }
        }
        m_status = Shown(m_rows, power) + " ranked up (" + std::to_string(r.pointsAfter) + " points left)" +
                   (local.empty() ? std::string() : "; our copy: " + local);
        Log("PortRanks: the host ranked up " + power + "; " + std::to_string(r.pointsAfter) + " points left there, " +
            (local.empty() ? std::to_string(ours) + " here" + (before >= 0 ? " (our copy had " + std::to_string(before) + ")" : std::string())
                           : "not here: " + local));
        m_refreshMs = 0;
    });
    // v0.19.71 (the squad menu's Outfits; ME3's OutfitRequest/Result, protocol 436): host: a player puts an outfit on the
    // squadmate it controls (the game's SquadMenuSupport checks the unlock and sets it on our copy).
    net.RegisterHandler(PacketType::OutfitRequest, [](uint8_t slot, const uint8_t* d, size_t) {
        NetManager& n = NetManager::Get();
        if (!n.IsHost() || slot == 0 || slot >= kMaxPlayers) return;
        OutfitRequestPacket p; memcpy(&p, d, sizeof(p));
        OutfitResultPacket r{};
        const uint8_t claim = PortSquad::Get().ClaimOf(slot);
        r.squadmate = static_cast<SquadmateID>(claim);
        r.appearanceId = p.appearanceId;
        APawn* pawn = PortSquad::Get().FindCompanion(claim);
        const PortGame::SquadMenuSupport* sup = PortGame::GetSquadMenuSupport();
        std::string why = !pawn ? std::string("no squadmate of yours here") : !sup || !sup->setOutfit ? std::string("no outfits in this game's menu")
                                : sup->setOutfit(pawn, p.appearanceId);
        r.result = why.empty() ? kMenuResultOk : kMenuResultRefused;
        CopyToField(r.reason, why);
        Log("PortRanks: Player " + std::to_string(slot + 1) + " puts outfit " + std::to_string(p.appearanceId) + " on " +
            (pawn ? EngineBridge::Get().NameWithNumber(pawn) : std::string("(none)")) + ": " + (why.empty() ? "done" : "refused: " + why));
        n.SendToSlot(slot, CH_LOBBY, r, true);
        // v0.19.110 (the user's 6 Nov decision: an outfit change shown at once): our copy now, and every other player's
        if (why.empty() && sup && sup->liveOutfit && pawn) {
            const std::string live = sup->liveOutfit(pawn, p.appearanceId);
            Log("PortRanks: outfit " + std::to_string(p.appearanceId) + " on our copy now: " + (live.empty() ? "started" : live));
            OutfitResultPacket shown = r;
            shown.result = kMenuResultShown;
            for (uint8_t s = 1; s < kMaxPlayers; ++s)
                if (s != slot && n.IsSlotReady(s)) n.SendToSlot(s, CH_LOBBY, shown, true);
        }
    });
    net.RegisterHandler(PacketType::OutfitResult, [this](uint8_t, const uint8_t* d, size_t) {
        if (!NetManager::Get().IsClient()) return;
        OutfitResultPacket r; memcpy(&r, d, sizeof(r));
        const PortGame::SquadMenuSupport* sup = PortGame::GetSquadMenuSupport();
        if (r.result == kMenuResultShown) {   // v0.19.110: another player's new outfit, on our copy of its squadmate
            APawn* pawn = PortSquad::Get().FindCompanion(static_cast<uint8_t>(r.squadmate));
            const std::string live = !pawn ? std::string("no such squadmate here") : !sup || !sup->liveOutfit ? std::string("not in this game")
                                           : sup->liveOutfit(pawn, r.appearanceId);
            Log("PortRanks: another player's outfit " + std::to_string(r.appearanceId) + " on our copy: " + (live.empty() ? "started" : live));
            return;
        }
        if (r.result != kMenuResultOk) m_status = "Outfit: the host refused (" + SafeString(r.reason) + ")";
        else if (sup && sup->liveOutfit) {   // v0.19.110: on the squadmate we play, now
            APawn* pawn = PortSquad::Get().FindCompanion(static_cast<uint8_t>(r.squadmate));
            const std::string live = pawn ? sup->liveOutfit(pawn, r.appearanceId) : std::string("no squadmate here");
            m_status = live.empty() ? std::string("Outfit set.") : "Outfit set (" + live + "; it shows from the next area).";
        }
        else m_status = std::string("Outfit set") + (sup && sup->outfitNote ? std::string(": ") + sup->outfitNote : std::string("."));
        Log("PortRanks: outfit " + std::to_string(r.appearanceId) + ": " + m_status);
        m_refreshMs = 0;
    });
    // v0.20.49 (ME1's Mods; ME3's WeaponModRequest/Result, protocol 436): host: a player changes an upgrade slot of an item its
    // squadmate has (the game's SquadMenuSupport::setMod checks and applies it on our copy); the client does the same on an OK.
    net.RegisterHandler(PacketType::WeaponModRequest, [](uint8_t slot, const uint8_t* d, size_t) {
        NetManager& n = NetManager::Get();
        if (!n.IsHost() || slot == 0 || slot >= kMaxPlayers) return;
        WeaponModRequestPacket p; memcpy(&p, d, sizeof(p));
        WeaponModResultPacket r{};
        const uint8_t claim = PortSquad::Get().ClaimOf(slot);
        r.squadmate = static_cast<SquadmateID>(claim);
        r.group = p.group;
        memcpy(r.weapon, p.weapon, sizeof(r.weapon));
        memcpy(r.mod, p.mod, sizeof(r.mod));
        APawn* pawn = PortSquad::Get().FindCompanion(claim);
        const PortGame::SquadMenuSupport* sup = PortGame::GetSquadMenuSupport();
        const std::string item = SafeString(p.weapon), xmod = SafeString(p.mod[1]);
        const int modSlot = atoi(SafeString(p.mod[0]).c_str());
        std::string why = !pawn ? std::string("no squadmate of yours here") : p.group >= kLoadoutGroups ? std::string("no such group")
                        : !sup || !sup->setMod ? std::string("no upgrades in this game's menu") : sup->setMod(pawn, p.group, item, modSlot, xmod);
        r.result = why.empty() ? kMenuResultOk : kMenuResultRefused;
        CopyToField(r.reason, why);
        Log("PortRanks: Player " + std::to_string(slot + 1) + " puts mod '" + xmod + "' in slot " + std::to_string(modSlot) + " of " + item + " of " +
            (pawn ? EngineBridge::Get().NameWithNumber(pawn) : std::string("(none)")) + ": " + (why.empty() ? "done" : "refused: " + why));
        n.SendToSlot(slot, CH_LOBBY, r, true);
    });
    net.RegisterHandler(PacketType::WeaponModResult, [this](uint8_t, const uint8_t* d, size_t) {
        if (!NetManager::Get().IsClient()) return;
        WeaponModResultPacket r; memcpy(&r, d, sizeof(r));
        const std::string item = SafeString(r.weapon), xmod = SafeString(r.mod[1]);
        const int modSlot = atoi(SafeString(r.mod[0]).c_str());
        if (static_cast<uint8_t>(r.squadmate) != PortSquad::Get().ClaimOf(NetManager::Get().MySlot())) {
            Log("PortRanks: mod answer for squadmate " + std::to_string(static_cast<int>(r.squadmate)) + ", ours is another now: not applied here");
            return;
        }
        if (r.result != kMenuResultOk) {
            m_status = "Upgrade: the host refused (" + SafeString(r.reason) + ")";
        } else {
            // the host's copy has it: our copy too, so both games carry the same (ours may lack the item: logged, not refused back)
            std::string local = "no squadmate of ours";
            const PortGame::SquadMenuSupport* sup = PortGame::GetSquadMenuSupport();
            if (APawn* pawn = PortSquad::Get().PossessedPawn()) local = sup && sup->setMod ? sup->setMod(pawn, r.group, item, modSlot, xmod) : "not supported";
            m_status = (xmod.empty() ? "Upgrade taken out of " + MenuShown(item) : MenuShown(xmod) + " is in " + MenuShown(item)) +
                       (local.empty() ? std::string(".") : "; our copy: " + local);
        }
        Log("PortRanks: mod '" + xmod + "' in slot " + std::to_string(modSlot) + " of " + item + ": " + m_status);
        m_refreshMs = 0;
    });
    // v0.19.72: Gear (ME3's LoadoutRequest/LoadoutState)
    net.RegisterHandler(PacketType::LoadoutRequest, [](uint8_t slot, const uint8_t* d, size_t) {
        NetManager& n = NetManager::Get();
        if (!n.IsHost() || slot == 0 || slot >= kMaxPlayers) return;
        LoadoutRequestPacket p; memcpy(&p, d, sizeof(p));
        APawn* pawn = PortSquad::Get().FindCompanion(PortSquad::Get().ClaimOf(slot));
        if (p.group == kLoadoutJustState) { SendGearState(slot, pawn, LoadoutResult::Info, ""); SendPointsState(slot, pawn); return; }
        const std::string weapon = SafeString(p.weapon);
        const PortGame::SquadMenuSupport* sup = PortGame::GetSquadMenuSupport();
        std::string why = !pawn ? std::string("no squadmate of yours here") : p.group >= kLoadoutGroups ? std::string("no such weapon group")
                        : !sup || !sup->setGear ? std::string("no loadouts in this game's menu") : sup->setGear(pawn, p.group, weapon);
        Log("PortRanks: Player " + std::to_string(slot + 1) + " puts " + weapon + " in loadout group " + std::to_string(p.group) + " of " +
            (pawn ? EngineBridge::Get().NameWithNumber(pawn) : std::string("(none)")) + ": " + (why.empty() ? "done" : "refused: " + why));
        SendGearState(slot, pawn, why.empty() ? LoadoutResult::Changed : LoadoutResult::Refused, why);
    });
    net.RegisterHandler(PacketType::LoadoutState, [this](uint8_t, const uint8_t* d, size_t) {
        if (!NetManager::Get().IsClient()) return;
        LoadoutStatePacket st; memcpy(&st, d, sizeof(st));
        m_gear.clear();
        for (uint8_t g = 0; g < kLoadoutGroups; ++g) {
            if (!(st.allowedMask & (1u << g))) continue;
            GearGroup gg;
            gg.group = g;
            gg.current = SafeString(st.current[g]);
            for (uint8_t i = 0; i < st.optionCount && i < kMaxLoadoutOptions; ++i)
                if (st.options[i].group == g) gg.options.push_back(SafeString(st.options[i].weapon));
            m_gear.push_back(std::move(gg));
        }
        if (st.result == LoadoutResult::Refused) {
            m_status = "Gear: the host refused (" + SafeString(st.reason) + ")";
            Log("PortRanks: " + m_status);
        } else if (st.result == LoadoutResult::Changed && m_gearPendingGroup != 0xFF) {
            // the host's copy has it: our copy too (its record and its weapon), so both games carry the same
            std::string local = "no squadmate of ours";
            const PortGame::SquadMenuSupport* sup = PortGame::GetSquadMenuSupport();
            if (APawn* pawn = PortSquad::Get().PossessedPawn()) local = sup && sup->setGear ? sup->setGear(pawn, m_gearPendingGroup, m_gearPendingWeapon) : "not supported";
            std::string shortName = MenuShown(m_gearPendingWeapon);
            // v0.20.50 (ME1 QA's 000747): a bare ME1 key (a probe's) takes its name from the state the host just sent
            if (m_gearPendingWeapon.find('|') == std::string::npos)
                for (const GearGroup& g : m_gear)
                    if (g.current.rfind(m_gearPendingWeapon + "|", 0) == 0) shortName = MenuShown(g.current.substr(0, g.current.find(" + ")));
            m_status = shortName + " is in your squadmate's loadout" + (local.empty() ? std::string(".") : "; our copy: " + local);
            Log("PortRanks: the host put " + m_gearPendingWeapon + " in group " + std::to_string(m_gearPendingGroup) + "; " + (local.empty() ? "our copy too" : "not on our copy: " + local));
        }
        if (st.result != LoadoutResult::Info) { m_gearPendingGroup = 0xFF; m_gearPendingWeapon.clear(); m_refreshMs = 0; }
    });
}

// v0.19.72 (the squad menu's Gear: ME3's loadout protocol 426, LoadoutRequest/LoadoutState). Host: a player's request for its
// squadmate's loadout (just the state, or a weapon for a group); the game's SquadMenuSupport checks and applies it on our copy.
static void SendGearState(uint8_t slot, APawn* pawn, uint8_t result, const std::string& reason) {
    NetManager& n = NetManager::Get();
    LoadoutStatePacket st{};
    st.squadmate = static_cast<SquadmateID>(PortSquad::Get().ClaimOf(slot));
    st.result = result;
    CopyToField(st.reason, reason);
    const PortGame::SquadMenuSupport* sup = PortGame::GetSquadMenuSupport();
    std::string current[kLoadoutGroups];
    std::vector<std::pair<uint8_t, std::string>> options;
    if (pawn && sup && sup->gearState && sup->gearState(pawn, st.allowedMask, current, options)) {
        for (int g = 0; g < kLoadoutGroups; ++g) CopyToField(st.current[g], current[g]);
        for (const auto& o : options) {
            if (st.optionCount >= kMaxLoadoutOptions) break;
            st.options[st.optionCount].group = o.first;
            CopyToField(st.options[st.optionCount].weapon, o.second);
            ++st.optionCount;
        }
    }
    n.SendToSlot(slot, CH_LOBBY, st, true);
}

void PortRanks::AskGearState() {
    LoadoutRequestPacket p{};
    p.group = kLoadoutJustState;
    NetManager::Get().SendToHost(CH_LOBBY, p, true);
    m_gearAskMs = EngineBridge::NowMs();
}

// v0.19.111 (me2-qa's P110-1, 000899: the change back was refused while the host's talk had our Jacob, with no log line): a
// squad menu request we can't send says why, in the status and the log
static std::string NoSquadmateReason() {
    if (PortBorrow::Get().MineLent()) return "Your squadmate is in the host's scene; try again when it ends.";
    return "You don't control a squadmate here.";
}

void PortRanks::RequestGear(uint8_t group, const std::string& weapon) {
    NetManager& net = NetManager::Get();
    if (!net.IsClient() || !PortSquad::Get().PossessedPawn()) {
        m_status = NoSquadmateReason();
        Log("PortRanks: gear request not sent: " + m_status);
        return;
    }
    LoadoutRequestPacket p{};
    p.group = group;
    CopyToField(p.weapon, weapon);
    net.SendToHost(CH_LOBBY, p, true);
    m_gearPendingGroup = group;
    m_gearPendingWeapon = weapon;
    m_status = "Asked the host for " + MenuShown(weapon) + "...";
    Log("PortRanks: asked the host to put " + weapon + " in loadout group " + std::to_string(group) + " of our squadmate");
}

// v0.20.49 (ME1's Mods, on ME3's WeaponModRequest: group, weapon = the item, mod[0] = the slot number, mod[1] = the mod)
void PortRanks::RequestMod(uint8_t group, const std::string& item, int slot, const std::string& xmod) {
    NetManager& net = NetManager::Get();
    if (!net.IsClient() || !PortSquad::Get().PossessedPawn()) {
        m_status = NoSquadmateReason();
        Log("PortRanks: mod request not sent: " + m_status);
        return;
    }
    WeaponModRequestPacket p{};
    p.group = group;
    CopyToField(p.weapon, item);
    CopyToField(p.mod[0], std::to_string(slot));
    CopyToField(p.mod[1], xmod);
    net.SendToHost(CH_LOBBY, p, true);
    m_status = xmod.empty() ? "Asked the host to take the upgrade out of " + MenuShown(item) + "..."
                            : "Asked the host to put " + MenuShown(xmod) + " in " + MenuShown(item) + "...";
    Log("PortRanks: asked the host for mod '" + xmod + "' in slot " + std::to_string(slot) + " of " + item + " (group " + std::to_string(group) + ")");
}

void PortRanks::RequestOutfit(int id) {
    NetManager& net = NetManager::Get();
    if (!net.IsClient() || !PortSquad::Get().PossessedPawn()) {
        m_status = NoSquadmateReason();
        Log("PortRanks: outfit request not sent: " + m_status);
        return;
    }
    OutfitRequestPacket p{};
    p.appearanceId = id;
    net.SendToHost(CH_LOBBY, p, true);
    m_status = "Asked the host for outfit " + std::to_string(id) + "...";
    Log("PortRanks: asked the host to put outfit " + std::to_string(id) + " on our squadmate");
}

void PortRanks::OnSessionEnded() {
    m_rows.clear();
    m_points = -1;
    m_status.clear();
    m_waiting = false;
    m_weapons.clear();
    m_weapon.clear();
    m_squadName.clear();
    m_outfits.clear();
    m_outfit = -1;
}

void PortRanks::Tick() {
    NetManager& net = NetManager::Get();
    static double s_backSinceMs = 0;   // the pad's Back (below); a hold doesn't outlive the connection
    static bool s_backSpoiled = false;
    if (!net.IsClient() || !net.IsHandshaken()) s_backSinceMs = 0;
    if (!net.IsClient() || !net.IsHandshaken()) { if (m_points >= 0 || !m_squadName.empty()) { m_rows.clear(); m_points = -1; m_weapons.clear(); m_weapon.clear(); m_squadName.clear(); m_outfits.clear(); m_outfit = -1; m_gear.clear(); } return; }
    const double now = EngineBridge::NowMs();
    // v0.19.72: the host's loadout state for our squadmate while the squad menu is open (every 5 s; at once when it opens)
    if (GameState::Get().squadMenuOpen.load() && PortSquad::Get().PossessedPawn() && (m_gearAskMs <= 0 || now - m_gearAskMs > 5000.0)) AskGearState();
    if (!GameState::Get().squadMenuOpen.load()) m_gearAskMs = 0;
    // D9 (user decision 7 Nov, as ME3 v0.18.84): Back held 0.7 s with no other button opens and closes the co-op squad menu on a client, as K
    // does, when it is let go; a hold that takes another button at any point (a vote, the host's prompt) doesn't count
    if (Gamepad::Get().Down(PortPad::kBack)) {
        if (s_backSinceMs <= 0) { s_backSinceMs = now; s_backSpoiled = false; }
        if (!PortPad::OnlyBack()) s_backSpoiled = true;
    } else if (s_backSinceMs > 0) {
        const double held = now - s_backSinceMs;
        s_backSinceMs = 0;
        if (!s_backSpoiled && held >= PortPad::kSquadMenuHoldMs) {
            const bool open = !GameState::Get().squadMenuOpen.load();
            GameState::Get().squadMenuOpen.store(open);
            Log("PortRanks: Back held " + std::to_string(static_cast<int>(held)) + " ms alone and let go: the squad menu " + (open ? "opens" : "closes"));
        }
    }
    // v0.21.15 (001493: the first open 0.2 s after a re-claim said "no squadmate"): a new possessed pawn refreshes at once
    static APawn* s_lastPawn = nullptr;
    if (PortSquad::Get().PossessedPawn() != s_lastPawn) { s_lastPawn = PortSquad::Get().PossessedPawn(); m_refreshMs = 0; }
    if (now - m_refreshMs < 2000.0) return;
    m_refreshMs = now;
    APawn* pawn = PortSquad::Get().PossessedPawn();
    if (!pawn || !PortGame::RankRows(pawn, m_rows, m_points)) { m_rows.clear(); m_points = -1; }
    // v0.19.14 (the squad menu): our squadmate's name and weapons (ME2: weapon classes tell them apart; ME1's don't).
    m_weapons.clear();
    m_weapon.clear();
    m_squadName.clear();
    if (pawn) {
        const PortGame::SquadInfo* info = PortGame::Info(PortSquad::Get().Identify(pawn));
        m_squadName = info ? info->name : EngineBridge::Get().NameWithNumber(pawn);
        if (GameInfo::kGameId == 2) {
            ListWeapons(pawn, m_weapons);
            m_weapon = EngineBridge::Get().WeaponClassName(pawn);
        }
        // v0.19.71: the game's outfits for this squadmate (none if it registered no SquadMenuSupport)
        m_outfits.clear();
        m_outfit = -1;
        if (const PortGame::SquadMenuSupport* sup = PortGame::GetSquadMenuSupport())
            if (sup->outfitRows && !sup->outfitRows(pawn, m_outfits, m_outfit)) { m_outfits.clear(); m_outfit = -1; }
        // v0.20.49 (ME1): the upgrade slots of what it carries, from our copy
        m_mods.clear();
        if (const PortGame::SquadMenuSupport* sup = PortGame::GetSquadMenuSupport())
            if (sup->modRows && !sup->modRows(pawn, m_mods)) m_mods.clear();
        // v0.21.139 (ME1 J5): the pictures of what the Gear and Mods screens list, while the menu is open (ME1: cached per item key)
        m_pictures.clear();
        if (const PortGame::SquadMenuSupport* sup = PortGame::GetSquadMenuSupport(); sup && sup->itemPictures && GameState::Get().squadMenuOpen.load()) {
            auto add = [&](const std::string& item) {
                if (item.empty() || m_pictures.size() >= 400) return;
                for (const auto& e : m_pictures) if (e.first == item) return;
                const std::string pics = sup->itemPictures(pawn, item);
                if (!pics.empty()) m_pictures.emplace_back(item, pics);
            };
            for (const GearGroup& g : m_gear) { add(g.current); for (const std::string& w : g.options) add(w); }
            for (const PortGame::ModRow& m : m_mods) { add(m.item); add(m.current); for (const std::string& o : m.options) add(o); }
        }
    }
}

static std::string WeaponLabel(const std::string& cls) { return MenuShown(cls); }   // v0.19.146: the game's name where known

void PortRanks::ListWeapons(APawn* pawn, std::vector<std::string>& out) {
    out.clear();
    EngineBridge& eb = EngineBridge::Get();
    if (!pawn || !eb.IsLiveObject(pawn) || eb.IsPendingKill(pawn)) return;
    UObject* inv = Field<UObject*>(pawn, Sdk::Pawn_InvManager);
    if (!inv || eb.IsPendingKill(inv)) return;
    UObject* item = Field<UObject*>(inv, Sdk::InvManager_InventoryChain);
    for (int guard = 0; item && guard < 32; ++guard, item = Field<UObject*>(item, Sdk::Inventory_Next)) {
        if (eb.IsPendingKill(item) || !eb.IsA(item, "Weapon")) continue;
        const std::string cls = eb.Name(eb.ClassOf(item));
        if (std::find(out.begin(), out.end(), cls) == out.end()) out.push_back(cls);
    }
}

// Client: our squadmate takes another weapon from its own inventory, as the game's weapon wheel does; PortSquad::WeaponTick
// sends it to the host within 250 ms, and the host's copy switches to it if its own inventory has it (else it logs once).
void PortRanks::UseWeapon(const std::string& weaponClass) {
    NetManager& net = NetManager::Get();
    APawn* pawn = net.IsClient() ? PortSquad::Get().PossessedPawn() : nullptr;
    if (!pawn) { m_status = "You don't control a squadmate here."; Log("PortRanks: weapon " + weaponClass + ": " + m_status); return; }
    if (GameInfo::kGameId != 2) { m_status = "Weapons aren't in the ME1 squad menu yet."; return; }
    const bool ok = EngineBridge::Get().EquipWeaponByClass(pawn, weaponClass);
    m_status = ok ? "Switching to " + WeaponLabel(weaponClass) + "; the host's copy follows."
                  : "Your squadmate has no " + WeaponLabel(weaponClass) + ".";
    Log("PortRanks: squad menu weapon " + weaponClass + " for " + EngineBridge::Get().NameWithNumber(pawn) + ": " +
        (ok ? "switching (the host's copy follows through CompanionWeapon)" : "not in its inventory"));
    m_refreshMs = 0;
}

// Host: its squad's points, ranks and weapons for the overlay (on a button: the level-up helper is the level's own, the
// one the game's squad screen uses, so it is never polled).
void PortRanks::RefreshHostView(const char* why) {
    m_hostView.clear();
    EngineBridge& eb = EngineBridge::Get();
    APawn* shep = eb.PlayerPawn();
    for (APawn* m : PortGame::SquadMembers()) {
        if (!m || m == shep || !eb.IsLiveObject(m) || eb.IsPendingKill(m)) continue;
        HostRow row;
        const uint8_t id = PortSquad::Get().Identify(m);
        const PortGame::SquadInfo* info = PortGame::Info(id);
        row.name = info ? info->name : eb.NameWithNumber(m);
        for (uint8_t s = 1; s < kMaxPlayers && id; ++s) if (PortSquad::Get().ClaimOf(s) == id) row.claimedBy = s;
        if (!PortGame::RankRows(m, row.rows, row.points)) { row.rows.clear(); row.points = -1; }
        if (GameInfo::kGameId == 2) { ListWeapons(m, row.weapons); row.weapon = eb.WeaponClassName(m); }
        m_hostView.push_back(std::move(row));
        if (m_hostView.size() >= 6) break;
    }
    m_hostViewWhen = std::string(why) + ", " + std::to_string(m_hostView.size()) + " squadmates";
    std::string line = "PortRanks: squad menu (host, " + std::string(why) + "):";
    for (const HostRow& r : m_hostView) {
        line += " [" + r.name + (r.claimedBy != 0xFF ? " (Player " + std::to_string(r.claimedBy + 1) + ")" : "") + ": " +
                (r.points >= 0 ? std::to_string(r.points) + " points" : std::string("no ranks here")) + ", holds " +
                (r.weapon.empty() ? std::string("-") : WeaponLabel(r.weapon)) + " of " + std::to_string(r.weapons.size());
        for (const auto& p : r.rows) line += "; " + Label(p.power) + " " + std::to_string(p.rank);
        line += "]";
    }
    Log(m_hostView.empty() ? "PortRanks: squad menu (host): no squadmates with Shepard here" : line);
}

// cooptest squadmenu [show | refresh | rank <power> [evo] | use <weapon class>]
void PortRanks::Probe(const std::string& args) {
    std::string a = args;
    while (!a.empty() && a.front() == ' ') a.erase(0, 1);
    const size_t sp = a.find(' ');
    const std::string what = a.substr(0, sp);
    std::string rest = sp == std::string::npos ? std::string() : a.substr(sp + 1);
    NetManager& net = NetManager::Get();
    // v0.19.70: the squad menu window (open/close, or a tab: abilities, gear), as a person's K and clicks do
    if (what == "open" || what == "close" || what == "abilities" || what == "gear" || what == "outfits" || what == "mods") {
        GameState& gs = GameState::Get();
        if (what == "close") gs.squadMenuOpen.store(false);
        else if (!net.IsClient()) { Log("PortRanks: squadmenu " + what + ": a co-op player's window (its K opens it only on clients); not opened here"); return; }
        else {
            if (what == "abilities") gs.squadMenuTabRequest.store(1);
            if (what == "gear") gs.squadMenuTabRequest.store(0);
            if (what == "outfits") gs.squadMenuTabRequest.store(2);
            if (what == "mods") {
                const PortGame::SquadMenuSupport* sup = PortGame::GetSquadMenuSupport();
                if (!sup || !sup->modRows) { Log("PortRanks: squadmenu mods: no Mods tab in this game"); return; }
                gs.squadMenuTabRequest.store(3);
            }
            gs.squadMenuOpen.store(true);
        }
        Log(std::string("PortRanks: squadmenu ") + what + ": the window is " + (gs.squadMenuOpen.load() ? "open" : "closed"));
        return;
    }
    if (what == "loadout") {   // v0.19.72: client: the host's loadout state for our squadmate; "<group> <weapon>" asks for a change
        std::string rows;
        for (const auto& g : m_gear) {
            rows += " [group " + std::to_string(g.group) + ": " + (g.current.empty() ? std::string("none") : g.current) + "; may take";
            for (const auto& o : g.options) rows += " " + o;
            rows += "]";
        }
        Log("PortRanks: squadmenu loadout (as the host last sent it):" + (rows.empty() ? std::string(" nothing yet (it is asked for while the menu is open)") : rows));
        if (net.IsClient()) AskGearState();
        std::istringstream in(rest);
        int group = -1;
        std::string weapon;
        if (in >> group >> weapon && group >= 0 && group < kLoadoutGroups) RequestGear(static_cast<uint8_t>(group), weapon);
        return;
    }
    if (what == "mod") {   // v0.20.49 (ME1): client: our squadmate's upgrade slots; "<row n> <option n|none>" asks for a change
        std::string rows;
        for (size_t i = 0; i < m_mods.size(); ++i) {
            const PortGame::ModRow& m = m_mods[i];
            rows += " [" + std::to_string(i) + ": group " + std::to_string(m.group) + " " + m.item + " slot " + std::to_string(m.slot) + " " + m.slotLabel +
                    " = " + (m.current.empty() ? std::string("empty") : m.current) + "; options";
            for (size_t k = 0; k < m.options.size(); ++k) rows += " " + std::to_string(k) + "=" + m.options[k];
            rows += "]";
        }
        Log("PortRanks: squadmenu mod: our squadmate's upgrade slots:" + (rows.empty() ? std::string(" none") : rows));
        std::istringstream in(rest);
        int row = -1;
        std::string opt;
        if (in >> row >> opt && row >= 0 && row < static_cast<int>(m_mods.size())) {
            const PortGame::ModRow& m = m_mods[row];
            const int k = opt == "none" ? -1 : atoi(opt.c_str());
            if (k >= static_cast<int>(m.options.size())) { Log("PortRanks: squadmenu mod: row " + std::to_string(row) + " has no option " + opt); return; }
            RequestMod(m.group, m.item, m.slot, k < 0 ? std::string() : m.options[k]);
        }
        return;
    }
    if (what == "outfit") {   // v0.19.71: client: ask the host for outfit <id>; log the rows
        std::string rows;
        for (const auto& o : m_outfits) rows += " [" + std::to_string(o.id) + " " + o.label + (o.unlocked ? "" : " locked") + (o.id == m_outfit ? " worn" : "") + "]";
        Log("PortRanks: squadmenu outfit: our squadmate's outfits:" + (rows.empty() ? std::string(" none") : rows));
        if (!rest.empty()) RequestOutfit(atoi(rest.c_str()));
        return;
    }
    if (what == "refresh") {
        if (net.IsClient()) { m_refreshMs = 0; Tick(); }
        else RefreshHostView("probe");
    } else if (what == "rank") {
        const size_t s2 = rest.find(' ');
        const std::string power = rest.substr(0, s2);
        const int evo = s2 == std::string::npos ? 0 : atoi(rest.c_str() + s2 + 1);
        if (!net.IsClient()) { Log("PortRanks: cooptest squadmenu rank: a client's button (sim client 1; the host side: inject squadrank)"); return; }
        RequestRank(power, evo);
        return;
    } else if (what == "use") {
        UseWeapon(rest);
        return;
    } else if (!what.empty() && what != "show") {
        Log("PortRanks: cooptest squadmenu [show | refresh | rank <SFXPower_...> [1|2] | use <weapon class>]");
        return;
    }
    if (net.IsClient()) {
        std::string line = "PortRanks: squad menu (client): " + (m_squadName.empty() ? std::string("no squadmate of ours") : m_squadName) +
                           ", " + std::to_string(m_points) + " points, " + std::to_string(m_rows.size()) + " powers";
        for (const auto& r : m_rows)
            line += " [" + Label(r.power) + " " + std::to_string(r.rank) + (r.locked ? " locked" : "") + (r.nextCost > 0 ? " next " + std::to_string(r.nextCost) : "") + "]";
        line += "; weapons:";
        for (const auto& w : m_weapons) line += " " + WeaponLabel(w) + (w == m_weapon ? " (held)" : "");
        if (m_weapons.empty()) line += GameInfo::kGameId == 2 ? " none" : " not in ME1's menu";
        Log(line + (m_status.empty() ? "" : "; last: " + m_status));
    } else {
        RefreshHostView("probe show");
    }
}

void PortRanks::RequestRank(const std::string& power, int evo) {
    NetManager& net = NetManager::Get();
    if (!net.IsClient() || !net.IsHandshaken() || power.empty()) return;
    SquadRankRequestPacket p{};
    p.evo = static_cast<uint8_t>(evo == 1 || evo == 2 ? evo : 0);
    CopyToField(p.power, power);
    net.SendToHost(CH_LOBBY, p, true);
    m_waiting = true;
    m_status = "Asked the host for " + Label(power) + (p.evo ? (p.evo == 1 ? " (evolution A)" : " (evolution B)") : "") + "...";
    Log("PortRanks: asked the host for a rank of " + power + (p.evo ? " (evolution " + std::to_string(p.evo) + ")" : ""));
}

// v0.21.13 (B3): the game's own text of a power for the squad menu (where the game supplies it)
static void CopyRankText(const PortGame::RankRow& r, SquadPowerRow& row) {
    row.name = r.name;
    row.desc = r.desc;
    row.evolved = r.evolved;
    for (const PortGame::RankCell& c : r.cells) row.cells.push_back({ c.name, c.desc, c.rank, c.evo });
}

void PortRanks::FillSnapshot(GameSnapshot& s) const {
    s.mySquadPowers.clear();
    s.myTalentPoints = m_points;
    s.squadUpgradeStatus = m_status;
    // v0.19.14 (the squad menu): client: our squadmate's weapons as one loadout group (current = the one it holds).
    s.loadoutGroups.clear();
    s.loadoutSquad = m_squadName;
    s.loadoutStatus = m_hostViewWhen;
    s.squadGear.clear();   // v0.19.72
    for (const GearGroup& g : m_gear) { LoadoutGroupRow r; r.group = g.group; r.current = g.current; r.options = g.options; s.squadGear.push_back(std::move(r)); }
    s.weaponShown.clear();   // v0.19.146: the game's own names of the weapons above and below (ME2)
    if (const PortGame::SquadMenuSupport* sup = PortGame::GetSquadMenuSupport(); sup && sup->weaponShown) {
        auto add = [&s](const std::string& w) {
            if (w.empty()) return;
            for (const auto& e : s.weaponShown) if (e.first == w) return;
            const std::string shown = GameWeaponName(w);
            if (!shown.empty()) s.weaponShown.emplace_back(w, shown);
        };
        for (const GearGroup& g : m_gear) { add(g.current); for (const std::string& w : g.options) add(w); }
        for (const std::string& w : m_weapons) add(w);
    }
    s.itemPictures = m_pictures;   // v0.21.139 (ME1 J5)
    s.squadMods.clear();      // v0.20.49
    for (const PortGame::ModRow& m : m_mods) { SquadModRow r; r.group = m.group; r.item = m.item; r.slot = m.slot; r.slotLabel = m.slotLabel; r.current = m.current; r.options = m.options; s.squadMods.push_back(std::move(r)); }
    s.squadOutfits.clear();   // v0.19.71
    for (const PortGame::OutfitRow& o : m_outfits) s.squadOutfits.push_back({ o.id, o.label, o.unlocked, o.id == m_outfit });
    if (!m_weapons.empty()) {
        LoadoutGroupRow g;
        g.current = m_weapon;
        g.options = m_weapons;
        s.loadoutGroups.push_back(std::move(g));
    }
    // Host: its squad view as rows; a row with no power is a squadmate's header ("Garrus (Player 2): 3 points, ...").
    if (!NetManager::Get().IsClient()) {
        for (const HostRow& h : m_hostView) {
            SquadPowerRow head;
            head.label = h.name + (h.claimedBy != 0xFF ? " (Player " + std::to_string(h.claimedBy + 1) + ")" : std::string(" (AI)")) + ": " +
                         (h.points >= 0 ? std::to_string(h.points) + " unspent points" : std::string("ranks not in this game's menu")) +
                         (h.weapon.empty() ? std::string() : ", holds " + WeaponLabel(h.weapon));
            head.rank = h.points;
            s.mySquadPowers.push_back(head);
            for (const PortGame::RankRow& r : h.rows) {
                SquadPowerRow row;
                row.power = r.power;
                row.label = Label(r.power);
                row.rank = r.rank;
                row.nextCost = r.nextCost;
                row.locked = r.locked;
                row.passive = r.passive;
                row.picture = r.picture;
                CopyRankText(r, row);
                s.mySquadPowers.push_back(row);
            }
        }
        return;
    }
    if (m_points < 0) return;
    for (const PortGame::RankRow& r : m_rows) {
        SquadPowerRow row;
        row.power = r.power;
        row.label = Label(r.power);
        row.rank = r.rank;
        row.nextCost = r.nextCost;
        row.locked = r.locked;
        row.passive = r.passive;
        row.picture = r.picture;
        CopyRankText(r, row);   // v0.21.13
        s.mySquadPowers.push_back(row);
    }
}

void PortRanks::ProbeInfo() {
    APawn* pawn = NetManager::Get().IsClient() ? PortSquad::Get().PossessedPawn() : nullptr;
    if (!pawn) {   // host / no session: Player 2's squadmate, else the first squad member
        pawn = PortSquad::Get().FindCompanion(PortSquad::Get().ClaimOf(1));
        if (!pawn) for (APawn* m : PortGame::SquadMembers()) if (m != EngineBridge::Get().PlayerPawn()) { pawn = m; break; }
    }
    std::vector<PortGame::RankRow> rows;
    int points = -1;
    if (!pawn || !PortGame::RankRows(pawn, rows, points)) { Log("PortRanks: no ranks to show here (no squadmate, or not supported in this game)"); return; }
    std::string line = "PortRanks: " + EngineBridge::Get().NameWithNumber(pawn) + " has " + std::to_string(points) + " points:";
    for (const auto& r : rows)
        line += " [" + Label(r.power) + " " + std::to_string(r.rank) + (r.locked ? " locked" : "") + (r.nextCost > 0 ? " next " + std::to_string(r.nextCost) : "") + "]";
    Log(line + (m_status.empty() ? "" : "; last: " + m_status));
}

} // namespace ME3Coop
