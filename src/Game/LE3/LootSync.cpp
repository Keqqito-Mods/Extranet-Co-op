#include "ClassScan.hpp"
#include "LootSync.hpp"

#include <algorithm>
#include <cmath>
#include <cstdio>
#include <cstring>

#include "Core/Log.hpp"
#include "Network/NetManager.hpp"
#include "Util/KeyNames.hpp"
#include "Util/Validation.hpp"
#include "GameState.hpp"
#include "Gamepad.hpp"
#include "PadCombos.hpp"
#include "SquadManager.hpp"

namespace ME3Coop {

using namespace Sdk;

static constexpr float kUseReach = 220.0f;          // client: pickups this close to our squadmate count as "used"
static constexpr float kHostReach = 450.0f;         // host: the client's squadmate must be this close to it
static constexpr float kMatchDistance = 200.0f;     // spawned pickups: same kind within this distance
static constexpr double kHostScanMs = 5000.0;
static constexpr float kNearReach = 400.0f;        // v0.10.2: Shepard this close to a spawned pickup could have taken it
static constexpr double kNearWindowMs = 12000.0;   // ... within this long before it is announced (two scans)
static constexpr double kClientScanMs = 10000.0;

LootSync& LootSync::Get() {
    static LootSync instance;
    return instance;
}

void LootSync::Initialize() {
    NetManager& net = NetManager::Get();
    net.RegisterHandler(PacketType::PickupRequest, [this](uint8_t slot, const uint8_t* d, size_t) {
        PickupRequestPacket p; memcpy(&p, d, sizeof(p));
        if (NetManager::Get().IsHost()) HandleRequest(slot, p);
    });
    net.RegisterHandler(PacketType::PickupTaken, [this](uint8_t, const uint8_t* d, size_t) {
        PickupTakenPacket p; memcpy(&p, d, sizeof(p));
        if (NetManager::Get().IsClient()) HandleTaken(p);
    });
    net.RegisterHandler(PacketType::PickupStore, [this](uint8_t, const uint8_t* d, size_t) {   // v0.18.4 (S5)
        PickupStorePacket p; memcpy(&p, d, sizeof(p));
        if (NetManager::Get().IsClient()) HandleStore(p);
    });
}

void LootSync::OnSessionEnded() {
    m_pickups.clear();
    m_nextScanMs = 0;
    m_storesBaseline = false;
    m_hostGuids.clear();
    m_hostVars.clear();
}

// v0.18.1 (X16, Save_0003: the 230Lockers gauntlets are SFXArmorNode pickups, not factories or Kismet awards).
// v0.18.4: every SFXModule_SavedUse (armor, weapon and weapon mod nodes).
bool LootSync::SavedUseUsed(UObject* module) {
    Parms::BoolReturn r{};
    EngineBridge::Get().Call(module, "HasBeenUsed", "SFXModule_SavedUse", &r);
    return r.ReturnValue != 0;
}

// v0.18.4 (S5, "name what it is"): the item class a weapon / mod node or factory holds, e.g. "Shotgun Raider".
std::string LootSync::ItemName(const Pickup& p) {
    EngineBridge& eb = EngineBridge::Get();
    UObject* cls = nullptr;
    if (p.kind == PickupKind::Node && p.module && eb.IsLiveObject(p.module)) cls = Field<UObject*>(p.module, NodeModule_ItemClass);
    else if (p.kind == PickupKind::Factory && p.actor && eb.IsLiveObject(p.actor) &&
             (eb.IsA(p.actor, "SFXWeaponFactory") || eb.IsA(p.actor, "SFXWeaponModFactory")))
        cls = Field<UObject*>(p.actor, ItemFactory_ItemClass);
    if (!cls || !eb.IsLiveObject(cls)) return {};
    // v0.21.20 (ME3 demo 30 Nov, item 4: "Picked up the Heavy Flamethrower Player"): the game's own name first
    // (SFXWeapon.GetPrettyName / SFXWeaponMod.GetModName on the class default, as the squad menu reads them)
    if (UObject* cdo = eb.FindDefaultObject(static_cast<UClass*>(cls))) {
        std::string pretty;
        if (eb.IsA(cdo, "SFXWeapon")) {
            Parms::WeaponPrettyName pn{ 1, {}, {} };
            if (eb.Call(cdo, "GetPrettyName", "SFXWeapon", &pn)) pretty = EngineBridge::FStringToUtf8(pn.ReturnValue);
        } else if (eb.IsA(cdo, "SFXWeaponMod")) {
            Parms::ModName mn{ 1, 0u, {}, {} };
            if (eb.Call(cdo, "GetModName", "SFXWeaponMod", &mn)) pretty = EngineBridge::FStringToUtf8(mn.ReturnValue);
        }
        while (!pretty.empty() && (pretty.back() == ' ' || pretty.back() == '\n')) pretty.pop_back();
        if (!pretty.empty()) return pretty;
    }
    std::string n = eb.Name(cls);
    for (const char* prefix : { "SFXWeaponMod_", "SFXWeapon_" })
        if (n.rfind(prefix, 0) == 0) { n = n.substr(strlen(prefix)); break; }
    for (const char* suffix : { "_Player", "_MP", "_NPC" })   // a class's variant, not part of the name
        if (n.size() > strlen(suffix) && n.compare(n.size() - strlen(suffix), strlen(suffix), suffix) == 0) { n.resize(n.size() - strlen(suffix)); break; }
    std::replace(n.begin(), n.end(), '_', ' ');
    return n;
}

const char* LootSync::Describe(const Pickup& p) {
    if (p.kind == PickupKind::Armor) return "armor piece";
    if (p.kind == PickupKind::Node) return p.module && EngineBridge::Get().IsA(p.module, "SFXWeaponModUseModule") ? "weapon mod" : "weapon";
    if (p.kind == PickupKind::DroppedWeapon) return "weapon";
    if (p.kind == PickupKind::Factory) {        // v0.8.1 (Cowork): name what it holds
        EngineBridge& eb = EngineBridge::Get();
        if (!p.actor) return "pickup";
        if (eb.IsA(p.actor, "SFXWeaponModFactory")) return "weapon mod";      // v0.17.0
        if (eb.IsA(p.actor, "SFXWeaponFactory")) return "weapon";
        return strstr(eb.Name(eb.ClassOf(p.actor)), "Armor") ? "armor" : "pickup";
    }
    if (!p.module) return "treasure";
    switch (Field<uint8_t>(p.module, TreasureModule_TreasureType)) {
    case 0: return "ammo";
    case 1: return "medi-gel";
    case 2: return "credits";
    case 3: return "grenades";
    default: return "treasure";
    }
}

// One GObjects pass: treasure modules (outer = their actor), dropped weapons and pickup factories.
// Merges with what we knew: a spawned pickup that vanished was taken (the host announces it).
void LootSync::Scan() {
    EngineBridge& eb = EngineBridge::Get();
    UClass* treasure = eb.FindClass("SFXTreasureUseModule");
    UClass* dropped = eb.FindClass("SFXDroppedPickup");
    UClass* factory = eb.FindClass("SFXPickupFactory");
    UClass* armor = eb.FindClass("SFXArmorUseModule");   // v0.18.1
    UClass* weaponNode = eb.FindClass("SFXWeaponUseModule");     // v0.18.4 (S5): weapon and mod nodes had no route
    UClass* modNode = eb.FindClass("SFXWeaponModUseModule");
    TArray<UObject*>* objs = eb.GObjects();
    // v0.10.2 (Cowork F5): the old world's actors stay in GObjects until garbage collection; only this
    // world's count (they vanished a few seconds into the new world and were announced as taken).
    UObject* world = eb.WorldInfo();
    if (!world) return;
    if (!objs) return;
    std::vector<Pickup> found;
    ClassScan scan;   // v0.21.189 (me3-qa 004235: 75 to 84 ms in one frame, every 5 s): the class first, once per class
    auto wanted = [&](const UObject* x) -> uint8_t {
        for (const UClass* c : { treasure, dropped, factory, armor, weaponNode, modNode }) if (c && eb.IsA(x, c)) return 1;
        return 0;
    };
    for (int32_t i = 0; i < objs->Count; ++i) {
        UObject* o = objs->Data[i];
        if (!o || !scan.Of(o, wanted) || eb.IsPendingKill(o) || strncmp(eb.Name(o), "Default__", 9) == 0) continue;
        Pickup p;
        if (treasure && eb.IsA(o, treasure)) {
            UObject* outer = Field<UObject*>(o, Object_Outer);
            if (!outer || !eb.IsA(outer, "Actor") || eb.IsPendingKill(outer) || Field<UObject*>(outer, Actor_WorldInfo) != world) continue;
            p.actor = outer;
            p.module = o;
            p.kind = PickupKind::Treasure;
            p.lastResource = Field<int32_t>(o, TreasureModule_ResourcePercent);
            p.taken = p.lastResource <= 0;
        } else if (armor && eb.IsA(o, armor)) {
            UObject* outer = Field<UObject*>(o, Object_Outer);
            if (!outer || !eb.IsA(outer, "Actor") || eb.IsPendingKill(outer) || Field<UObject*>(outer, Actor_WorldInfo) != world) continue;
            p.actor = outer;
            p.module = o;
            p.kind = PickupKind::Armor;
            p.taken = SavedUseUsed(o);
            p.lastResource = p.taken ? 0 : 100;
        } else if ((weaponNode && eb.IsA(o, weaponNode)) || (modNode && eb.IsA(o, modNode))) {
            UObject* outer = Field<UObject*>(o, Object_Outer);
            if (!outer || !eb.IsA(outer, "Actor") || eb.IsPendingKill(outer) || Field<UObject*>(outer, Actor_WorldInfo) != world) continue;
            p.actor = outer;
            p.module = o;
            p.kind = PickupKind::Node;
            p.taken = SavedUseUsed(o);
            p.lastResource = p.taken ? 0 : 100;
        } else if (dropped && eb.IsA(o, dropped)) {
            if (Field<UObject*>(o, Actor_WorldInfo) != world) continue;   // v0.10.2: not a leftover of the last world
            p.actor = o;
            p.kind = PickupKind::DroppedWeapon;
        } else if (factory && eb.IsA(o, factory)) {
            if (Field<UObject*>(o, Actor_WorldInfo) != world) continue;
            p.actor = o;
            p.kind = PickupKind::Factory;
        } else {
            continue;
        }
        p.pathHash = Fnv1a32(eb.FullPath(p.actor).c_str());
        p.at = eb.Location(p.actor);
        p.name = eb.NameWithNumber(p.actor);
        // Keep what we already knew about it (taken flags from PickupTaken, the last resource value).
        for (const Pickup& old : m_pickups)
            if (old.actor == p.actor && old.module == p.module) { p.taken = p.taken || old.taken; if (old.lastResource > 0 && p.kind != PickupKind::Armor && p.kind != PickupKind::Node) p.lastResource = old.lastResource; p.nearShepardMs = old.nearShepardMs; p.nearSlot = old.nearSlot; p.nearDist = old.nearDist; break; }
        found.push_back(p);
    }
    // Spawned pickups that disappeared were picked up (host: tell the clients). v0.10.1: only when they
    // are still gone one scan later in the same world. v0.10.2 (Cowork F5): and only when the host's
    // Shepard was within reach of it shortly before (only an SFXPawn_Player can take one; clients go
    // through PickupRequest), since a false "taken" disables the nearest real pickup on the clients.
    const bool teardown = found.empty() && m_pickups.size() >= 3;   // everything gone at once: the world is unloading
    if (teardown && !m_vanished.empty()) Log("LootSync: every pickup vanished at once (world unloading?); nothing announced");
    if (teardown) m_vanished.clear();
    if (NetManager::Get().IsHost() && !teardown) {
        const double now = EngineBridge::NowMs();
        for (Pickup& old : m_vanished) {
            const bool back = std::any_of(found.begin(), found.end(), [&](const Pickup& n) { return n.pathHash == old.pathHash; });
            if (back) continue;
            if (old.nearShepardMs > 0 && now - old.nearShepardMs < kNearWindowMs) Announce(old, old.nearSlot, false);   // gone: don't read the actor
            else if (m_quietVanishLogs++ < 8)
                Log("LootSync: " + std::string(old.kind == PickupKind::DroppedWeapon ? "weapon" : "pickup") + " " + old.name +
                    " vanished with no player near it; not announced");
        }
        m_vanished.clear();
        for (const Pickup& old : m_pickups) {
            if (old.taken || old.kind == PickupKind::Treasure || old.kind == PickupKind::Armor || old.kind == PickupKind::Node) continue;   // they stay in the world
            const bool still = std::any_of(found.begin(), found.end(), [&](const Pickup& n) { return n.actor == old.actor; });
            if (!still) m_vanished.push_back(old);
        }
    }
    m_pickups.swap(found);
}

LootSync::Pickup* LootSync::Find(uint8_t kind, uint32_t pathHash, const FVector& at, float maxDist) {
    for (Pickup& p : m_pickups) if (p.kind == kind && p.pathHash == pathHash) return &p;
    Pickup* best = nullptr;
    float bestD = maxDist;
    for (Pickup& p : m_pickups) {
        if (p.kind != kind || p.taken) continue;
        const float d = (p.at - at).Size();
        if (d < bestD) { bestD = d; best = &p; }
    }
    return best;
}

LootSync::Pickup* LootSync::FindNear(const FVector& at, float maxDist, std::string* whyNot) {
    Pickup* best = nullptr;
    float bestD = maxDist;
    bool sawAmmo = false;
    for (Pickup& p : m_pickups) {
        if (p.taken) continue;
        const float d = (p.at - at).Size();
        if (d >= bestD) continue;
        if (p.kind == PickupKind::Treasure && p.module && Field<uint8_t>(p.module, TreasureModule_TreasureType) == 0) { sawAmmo = true; continue; }
        bestD = d;
        best = &p;
    }
    if (!best && whyNot) *whyNot = sawAmmo ? "only ammo here (it refills Shepard's weapons, not yours)" : "no pickup in reach";
    return best;
}

void LootSync::Tick() {
    EngineBridge& eb = EngineBridge::Get();
    NetManager& net = NetManager::Get();
    if (eb.WorldEpoch() != m_epoch) { m_epoch = eb.WorldEpoch(); m_pickups.clear(); m_ammoUsed.clear(); m_vanished.clear(); m_quietVanishLogs = 0; m_nextScanMs = 0; m_nextNearMs = 0; m_nextKeyReadMs = 0; m_heavyHeld.clear(); }
    if (EngineBridge::NowMs() >= m_nextKeyReadMs) { m_nextKeyReadMs = EngineBridge::NowMs() + 5000.0; RefreshGameActionKey(); }
    if (!net.IsActive() || !eb.WorldSettled() || !GameState::Get().Settings().sharedLoot.load()) return;
    const double now = EngineBridge::NowMs();
    if (net.IsHost() && net.ConnectedClientCount() > 0) StoresTick(now);   // v0.18.4 (S5): hubs too (their lockers and nodes)
    if (!eb.InMission()) return;
    if (net.IsHost()) { if (net.ConnectedClientCount() > 0) HostWatchTick(now); HeavyFactoryTick(now); }
    else ClientUseTick(now);
}

// v0.21.4 (A2): SFXWeaponFactory.Used sets LastWeaponPickedUp for Shepard, and DelayRespawn (SFXGame.txt #47995) holds the respawn
// while that heavy weapon has ammo; our PickedUpBy for a squadmate leaves it empty, so the pickup came back (Player 2 took it again
// at 21:57:21). The squadmate's copy here gets the weapon a moment later (SquadManager, when its player holds it): named then. Its
// copy never runs out here (shots are replayed as effects); it is removed when its player puts it down, and the factory respawns.
void LootSync::HeavyFactoryTick(double now) {
    EngineBridge& eb = EngineBridge::Get();
    for (auto it = m_heavyHeld.begin(); it != m_heavyHeld.end();) {
        UObject* f = it->factory;
        APawn* p = it->pawn;
        if (!f || !p || !eb.IsLiveObject(f) || !eb.IsLiveObject(p) || eb.IsPendingKill(f) || now - it->sinceMs > 60000.0) {
            Log("LootSync: the heavy weapon factory's respawn hold was not set (the factory or the squadmate is gone, or 60 s passed)");
            it = m_heavyHeld.erase(it);
            continue;
        }
        UObject* w = Field<UObject*>(p, Pawn_Weapon);
        if (!w || !eb.IsLiveObject(w) || eb.IsPendingKill(w) || eb.ClassOf(w) != Field<UClass*>(f, WeaponFactory_WeaponClass)) { ++it; continue; }
        Field<UObject*>(f, WeaponFactory_LastWeaponPickedUp) = w;
        Log("LootSync: " + eb.NameWithNumber(f) + " holds its respawn while " + eb.NameWithNumber(p) + " carries " + eb.NameWithNumber(w) +
            " (LastWeaponPickedUp, as for Shepard)");
        it = m_heavyHeld.erase(it);
    }
}

// v0.10.2: five times a second, mark the spawned pickups the host's Shepard is next to (cached positions
// only; no GObjects pass). v0.11.0: every player's character counts (two-PC: the client's weapon and mod
// pickups, used through its forwarded use event, "vanished with Shepard nowhere near"), and the nearest
// player is the one credited.
void LootSync::NearShepardTick(double now) {
    if (now < m_nextNearMs) return;
    m_nextNearMs = now + 200.0;
    EngineBridge& eb = EngineBridge::Get();
    for (uint8_t slot = 0; slot < kMaxPlayers; ++slot) {
        APawn* pawn = SquadManager::Get().PawnForSlot(slot);
        if (!pawn || eb.IsPendingKill(pawn)) continue;
        const FVector at = eb.Location(pawn);
        for (Pickup& p : m_pickups) {
            if (p.kind == PickupKind::Treasure || p.kind == PickupKind::Armor || p.kind == PickupKind::Node || p.taken) continue;
            const float d = (p.at - at).Size();
            if (d >= kNearReach) continue;
            if (p.nearShepardMs < now || d < p.nearDist) { p.nearSlot = slot; p.nearDist = d; }
            p.nearShepardMs = now;
        }
    }
}

// Host: rescan every few seconds; treasure whose resource dropped to 0 was taken by us.
void LootSync::HostWatchTick(double now) {
    NearShepardTick(now);
    if (now < m_nextScanMs) return;
    m_nextScanMs = now + kHostScanMs;
    std::vector<std::pair<UObject*, int>> prev;
    for (const Pickup& p : m_pickups) prev.emplace_back(p.module, p.lastResource);
    Scan();
    for (Pickup& p : m_pickups) {
        if ((p.kind != PickupKind::Treasure && p.kind != PickupKind::Armor && p.kind != PickupKind::Node) || !p.module) continue;
        if (p.kind == PickupKind::Armor || p.kind == PickupKind::Node) {   // v0.18.1: the host took an armor piece itself (v0.18.4: or a node)
            int wasArmor = -1;
            for (auto& [m, r] : prev) if (m == p.module) { wasArmor = r; break; }
            if (wasArmor > 0 && p.lastResource == 0) Announce(p, 0);
            continue;
        }
        // v0.21.193 (Q4251-1, me3-qa 004251): Scan sets taken from the empty resource, so a taken check here kept the host's own
        // credits, medi-gel and grenades from ever being told. A client's pickup has lastResource 0 already (HandleRequest).
        const int res = Field<int32_t>(p.module, TreasureModule_ResourcePercent);
        int was = p.lastResource;
        for (auto& [m, r] : prev) if (m == p.module) { was = r; break; }
        p.lastResource = res;
        const bool ammo = Field<uint8_t>(p.module, TreasureModule_TreasureType) == 0;   // each player refills at a crate on their own
        if (was > 0 && res <= 0 && !ammo) Announce(p, 0);
    }
}

void LootSync::Announce(Pickup& p, uint8_t bySlot, bool alive) {
    p.taken = true;
    PickupTakenPacket t{};
    t.kind = p.kind;
    t.byPlayer = bySlot;
    t.pathHash = p.pathHash;
    t.x = p.at.X; t.y = p.at.Y; t.z = p.at.Z;
    NetManager::Get().Broadcast(CH_WORLD, t, true);
    // v0.10.2 (Cowork): kind and name in the line; a vanished actor is never read (its name was cached).
    std::string item = alive ? ItemName(p) : std::string();
    const std::string what = alive ? std::string(Describe(p)) + " " + EngineBridge::Get().NameWithNumber(p.actor) + (item.empty() ? "" : " (" + item + ")")
                                   : std::string(p.kind == PickupKind::DroppedWeapon ? "spawned weapon " : "spawned pickup ") + p.name;
    m_lastTaker = bySlot;                      // v0.18.4 (S5): credited in the stores that change with it
    m_lastTakeMs = EngineBridge::NowMs();
    Log("LootSync: " + what + " taken by " +
        SquadManager::Get().PlayerName(bySlot) + "; told the clients");
}

// v0.11.1 (user request: the action key was rebound to Shift, the mod still listened to Space). The game
// keeps its live bindings per game mode (SFXGameModeManager.GameModes[i].Bindings, FKeyBind {Command, Name,
// Ctrl/Shift/Alt}); the action key is whichever key's command is "PC_Action" (BioInput default: SpaceBar).
// The Default mode is read first, then the others; gamepad names are skipped.
uint32_t LootSync::UseKey() {
    const CoopSettings& c = GameState::Get().Settings();
    const uint32_t k = c.keyUse.load();
    return k == kKeyFollowGame ? c.gameActionKey.load() : k;
}

static bool SameText(const std::string& a, const char* b) {
    size_t i = 0;
    for (; i < a.size() && b[i]; ++i) if (std::tolower(static_cast<unsigned char>(a[i])) != std::tolower(static_cast<unsigned char>(b[i]))) return false;
    return i == a.size() && !b[i];
}

namespace {
struct LiveBinding { int mode; std::string name, command; uint32_t flags; };

// v0.11.1 hotfix (automated run K1: the first build crashed both games ~15 s after start, at the title):
// every read below is checked first. An FKeyBind array is 0x1C or 0x20 bytes per entry (the SDK says 0x1C;
// 8-byte alignment would make it 0x20); the stride is the one whose first entries all look like key binds.
bool PlausibleFString(const uint8_t* at) {
    FStringRaw s{};
    std::memcpy(&s, at, sizeof(s));
    if (s.Count <= 0 || s.Count > 512 || s.Max < s.Count) return false;
    return s.Data && IsValidReadPtr(s.Data, static_cast<size_t>(s.Count) * sizeof(wchar_t));
}
bool PlausibleKeyBind(const uint8_t* e) {
    FNameRaw n{};
    std::memcpy(&n, e + KeyBind_Name, sizeof(n));
    return PlausibleFString(e + KeyBind_Command) && (n.Index >> 29) < 8 && n.Number >= 0 && n.Number < 100000;
}
size_t KeyBindStride(const TArrayRaw& b) {
    for (size_t stride : { KeyBind_Stride, KeyBind_PackedStride }) {
        if (!IsValidReadPtr(b.Data, stride * static_cast<size_t>(b.Count))) continue;
        bool ok = true;
        const int check = b.Count < 16 ? b.Count : 16;
        for (int j = 0; j < check && ok; ++j) ok = PlausibleKeyBind(static_cast<const uint8_t*>(b.Data) + stride * static_cast<size_t>(j));
        if (ok) return stride;
    }
    return 0;
}

// Every binding of the live game modes (mode -1 = all, else that EGameModes index). Game thread.
std::vector<LiveBinding> ReadLiveBindings(int onlyMode, std::string* problem) {
    std::vector<LiveBinding> out;
    EngineBridge& eb = EngineBridge::Get();
    UObject* pc = eb.PC();
    if (!pc || !eb.IsA(pc, "BioPlayerController")) { if (problem) *problem = "no BioPlayerController yet"; return out; }
    UObject* mgr = Field<UObject*>(pc, BioPC_GameModeManager2);
    if (!mgr || !IsValidReadPtr(mgr, GameModeManager_CurrentMode + 1)) { if (problem) *problem = "no game mode manager yet"; return out; }
    TArrayRaw modes{};
    std::memcpy(&modes, reinterpret_cast<const uint8_t*>(mgr) + GameModeManager_GameModes, sizeof(modes));
    if (!modes.Data || modes.Count <= 0 || modes.Count > 64 || modes.Max < modes.Count ||
        !IsValidReadPtr(modes.Data, sizeof(void*) * static_cast<size_t>(modes.Count))) {
        if (problem) *problem = "game modes not readable (count " + std::to_string(modes.Count) + ")";
        return out;
    }
    for (int m = 0; m < modes.Count; ++m) {
        if (onlyMode >= 0 && m != onlyMode) continue;
        UObject* mode = static_cast<UObject**>(modes.Data)[m];
        if (!mode || !IsValidReadPtr(mode, GameModeBase_Bindings + sizeof(TArrayRaw)) || !eb.IsA(mode, "SFXGameModeBase")) continue;
        TArrayRaw b{};
        std::memcpy(&b, reinterpret_cast<const uint8_t*>(mode) + GameModeBase_Bindings, sizeof(b));
        if (!b.Data || b.Count <= 0 || b.Count > 1024 || b.Max < b.Count) continue;
        const size_t stride = KeyBindStride(b);
        if (!stride) { if (problem) *problem = "mode " + std::to_string(m) + " bindings don't look like FKeyBinds"; continue; }
        for (int j = 0; j < b.Count; ++j) {
            const uint8_t* e = static_cast<const uint8_t*>(b.Data) + stride * static_cast<size_t>(j);
            if (!PlausibleKeyBind(e)) continue;
            FStringRaw cmd{};
            FNameRaw name{};
            uint32_t flags = 0;
            std::memcpy(&cmd, e + KeyBind_Command, sizeof(cmd));
            std::memcpy(&name, e + KeyBind_Name, sizeof(name));
            std::memcpy(&flags, e + KeyBind_Flags, sizeof(flags));
            LiveBinding lb;
            lb.mode = m;
            lb.command = EngineBridge::FStringToUtf8(cmd);
            lb.name = eb.FNameToString(name);
            lb.flags = flags;
            out.push_back(lb);
        }
        if (problem && problem->empty() && stride != KeyBind_Stride) *problem = "stride 0x1C";   // logged once by the caller
    }
    return out;
}
} // namespace

void LootSync::RefreshGameActionKey() {
    std::string problem;
    std::vector<LiveBinding> all = ReadLiveBindings(0, &problem);       // Default (exploration/combat) mode first
    std::vector<LiveBinding> rest;
    bool found = false;
    // C2 (WORKLIST_2026-10-22b): the melee key too (PC_Melee, F by default), for a client's squadmate melee
    for (const LiveBinding& lb : all) {
        std::string cmd = lb.command;
        while (!cmd.empty() && cmd.back() == ' ') cmd.pop_back();
        while (!cmd.empty() && cmd.front() == ' ') cmd.erase(cmd.begin());
        uint8_t vk = 0;
        if (!SameText(cmd, "PC_Melee") || !Ue3KeyToVk(lb.name, vk)) continue;
        if (m_gameMeleeKey != vk) Log("LootSync: the game's melee key (PC_Melee) is " + lb.name);
        m_gameMeleeKey = vk;
        break;
    }
    for (int pass = 0; pass < 2 && !found; ++pass) {
        if (pass == 1) { rest = ReadLiveBindings(-1, &problem); all.swap(rest); }
        for (const LiveBinding& lb : all) {
            std::string cmd = lb.command;
            while (!cmd.empty() && cmd.back() == ' ') cmd.pop_back();
            while (!cmd.empty() && cmd.front() == ' ') cmd.erase(cmd.begin());
            if (!SameText(cmd, "PC_Action")) continue;
            uint8_t vk = 0;
            if (!Ue3KeyToVk(lb.name, vk)) continue;                     // gamepad or unknown key
            uint32_t key = vk;
            if (lb.flags & KeyBind_bControl) key |= kKeyCtrl;
            if (lb.flags & KeyBind_bShift) key |= kKeyShift;
            if (lb.flags & KeyBind_bAlt) key |= kKeyAlt;
            found = true;
            CoopSettings& c = GameState::Get().Settings();
            if (c.gameActionKey.exchange(key) != key || m_gameActionName != lb.name) {
                m_gameActionName = lb.name;
                Log("LootSync: the game's action key (PC_Action) is " + lb.name + " (game mode " + std::to_string(lb.mode) + "); Use " +
                    (c.keyUse.load() == kKeyFollowGame ? "follows it" : "is set to " + KeyName(c.keyUse.load()) + " in ME3LECoop.ini"));
            }
            break;
        }
    }
    if (problem != m_keyProblem) {                          // each new problem once (they change only with the world)
        m_keyProblem = problem;
        if (!problem.empty()) Log("LootSync: reading the game's key bindings: " + problem + (found ? "" : "; Use stays on " + KeyName(UseKey())));
    }
}

void LootSync::ProbeKeyBinds(const std::string& filter) {
    const bool everyMode = SameText(filter, "all");
    std::string problem;
    const std::vector<LiveBinding> all = ReadLiveBindings(everyMode ? -1 : 0, &problem);
    int shown = 0;
    for (const LiveBinding& lb : all) {
        if (!everyMode && !filter.empty()) {
            std::string hay = lb.name + " " + lb.command, f = filter;
            for (char& ch : hay) ch = static_cast<char>(std::tolower(static_cast<unsigned char>(ch)));
            for (char& ch : f) ch = static_cast<char>(std::tolower(static_cast<unsigned char>(ch)));
            if (hay.find(f) == std::string::npos) continue;
        }
        Log("LootSync: keybind mode " + std::to_string(lb.mode) + ": " + lb.name + (lb.flags & KeyBind_bControl ? " +Ctrl" : "") +
            (lb.flags & KeyBind_bShift ? " +Shift" : "") + (lb.flags & KeyBind_bAlt ? " +Alt" : "") + " -> " + lb.command);
        ++shown;
    }
    const CoopSettings& c = GameState::Get().Settings();
    Log("LootSync: keybinds: " + std::to_string(shown) + " of " + std::to_string(all.size()) + " shown; action key " +
        (m_gameActionName.empty() ? std::string("not found yet") : m_gameActionName) + ", Use in effect " + KeyName(UseKey()) +
        (c.keyUse.load() == kKeyFollowGame ? " (Game)" : " (ini)") + (problem.empty() ? "" : "; note: " + problem));
}

// Client: the Use key next to a pickup asks the host to take it for the party (our own game refuses it
// because our pawn isn't Shepard).
void LootSync::ClientUseTick(double now) {
    SquadManager& sm = SquadManager::Get();
    APawn* me = sm.PossessedPawn();
    if (!me) { m_useWasDown = false; return; }
    if (now >= m_nextScanMs) { m_nextScanMs = now + kClientScanMs; Scan(); }
    auto& c = GameState::Get().Settings();
    const bool down = Gamepad::KeyDown(UseKey()) || PadCombo::Single(c.padUse.load());
    const bool pressed = down && !m_useWasDown;
    m_useWasDown = down;
    if (!pressed || now - m_lastRequestMs < 500.0) return;
    const int mode = EngineBridge::Get().CurrentGameMode();
    if (mode == 3 || mode == 4 || mode == 5 || (mode >= 7 && mode <= 11)) return;
    EngineBridge& eb = EngineBridge::Get();
    std::string why;
    // v0.18.6 (WORKLIST_2026-10-21 T5, d10: the 16:46:12 press on the 230 lockers' SFXArmorNode_0 went nowhere: the game
    // offered it as the action target from farther than our 220 units): the game's own selected target comes first.
    Pickup* p = nullptr;
    UObject* sel = eb.PC() ? Field<UObject*>(eb.PC(), BioPC_PlayerSelection) : nullptr;
    UObject* target = sel && eb.IsLiveObject(sel) ? Field<UObject*>(sel, PlayerSelection_CurrentTarget) : nullptr;
    if (target && eb.IsLiveObject(target)) {
        for (Pickup& c : m_pickups) if (!c.taken && c.actor == target) { p = &c; break; }
        if (!p && (eb.IsA(target, "SFXArmorNode") || eb.IsA(target, "SFXWeaponFactory") || eb.IsA(target, "SFXWeaponModFactory") ||
                   eb.IsA(target, "SFXTreasureNode"))) {
            Scan();                                    // a pickup our last scan missed (its level streamed in since)
            m_nextScanMs = now + kClientScanMs;
            for (Pickup& c : m_pickups) if (!c.taken && c.actor == target) { p = &c; break; }
            if (!p) Log("LootSync: Use: the game's target " + eb.NameWithNumber(target) + " (" + eb.Name(eb.ClassOf(target)) + ") isn't a pickup we know");
        }
    }
    if (!p) p = FindNear(eb.Location(me), kUseReach, &why);
    if (!p) {
        if (why.rfind("only ammo", 0) == 0) { m_lastRequestMs = now; RefillOwnAmmo(me); return; }   // v0.13.0 (stage 9 §7)
        if (why != "no pickup in reach") Log("LootSync: Use: " + why);
        return;
    }
    m_lastRequestMs = now;
    PickupRequestPacket r{};
    r.kind = p->kind;
    r.pathHash = p->pathHash;
    r.x = p->at.X; r.y = p->at.Y; r.z = p->at.Z;
    NetManager::Get().SendToHost(CH_WORLD, r, true);
    Log("LootSync: asked the host to take " + std::string(Describe(*p)) + " " + eb.NameWithNumber(p->actor) + " for the party");
    GameState::Get().SetStatus(std::string("Picking up ") + Describe(*p) + "...");
}

// v0.13.0 (stage 9 §7, session 1: nobody could pick up ammo in co-op). An AI squadmate never runs dry
// (SFXWeapon.DoReload refills when the holder isn't human-controlled), but the squadmate a client controls
// does, and ammo crates only refill an SFXPawn_Player. Use at a crate refills our own squadmate's weapons in
// our game (each crate once per mission for us); the crate stays for Shepard in the host's game.
void LootSync::RefillOwnAmmo(APawn* me) {
    EngineBridge& eb = EngineBridge::Get();
    Pickup* crate = nullptr;
    float best = kUseReach;
    for (Pickup& p : m_pickups) {
        if (p.kind != PickupKind::Treasure || !p.module || Field<uint8_t>(p.module, TreasureModule_TreasureType) != 0) continue;
        const float d = (p.at - eb.Location(me)).Size();
        if (d < best) { best = d; crate = &p; }
    }
    if (!crate) return;
    if (std::find(m_ammoUsed.begin(), m_ammoUsed.end(), crate->pathHash) != m_ammoUsed.end()) {
        GameState::Get().SetStatus("You already took ammo from this crate.");
        return;
    }
    UObject* mgr = Field<UObject*>(me, Pawn_InvManager);
    int weapons = 0, added = 0;
    for (UObject* inv = mgr ? Field<UObject*>(mgr, InvManager_InventoryChain) : nullptr; inv && weapons < 16; inv = Field<UObject*>(inv, Inventory_Next)) {
        if (!eb.IsA(inv, "SFXWeapon") || eb.IsA(inv, "SFXHeavyWeapon")) continue;
        ++weapons;
        Parms::WeaponGetInt mag{};
        Parms::WeaponGetMaxSpare spare{ 0u, 0 };
        eb.Call(inv, "GetMagazineSize", "SFXWeapon", &mag);
        eb.Call(inv, "GetMaxSpareAmmo", "SFXWeapon", &spare);
        Parms::WeaponAddAmmo a{ std::max(0, mag.ReturnValue + spare.ReturnValue), 0 };
        if (a.Amount > 0 && eb.Call(inv, "AddAmmo", "SFXWeapon", &a)) added += a.Amount;
    }
    m_ammoUsed.push_back(crate->pathHash);
    Log("LootSync: refilled our " + eb.NameWithNumber(me) + "'s " + std::to_string(weapons) + " weapons from " +
        eb.NameWithNumber(crate->actor) + " (up to " + std::to_string(added) + " rounds; the crate stays for Shepard)");
    GameState::Get().SetStatus(weapons ? "Ammo refilled." : "No weapons to refill.");
}

// v0.13.0 probe `ammo` (J8b): our character's weapons (spare / max), whether it can pick up inventory,
// and the thermal clips (SFXDroppedAmmo) near it.
void LootSync::ProbeAmmo() {
    EngineBridge& eb = EngineBridge::Get();
    APawn* me = SquadManager::Get().PossessedPawn();
    if (!me) me = eb.PlayerPawn();
    if (!me) { Log("LootSync: ammo: no pawn"); return; }
    UObject* mgr = Field<UObject*>(me, Pawn_InvManager);
    std::string line = "LootSync: ammo: " + eb.NameWithNumber(me) + (Field<uint32_t>(me, Pawn_Flags578) & Pawn_bCanPickupInventory ? " can" : " can NOT") +
                       " pick up inventory;";
    int n = 0;
    for (UObject* inv = mgr ? Field<UObject*>(mgr, InvManager_InventoryChain) : nullptr; inv && n < 16; inv = Field<UObject*>(inv, Inventory_Next)) {
        if (!eb.IsA(inv, "SFXWeapon")) continue;
        ++n;
        Parms::WeaponGetInt cur{};
        Parms::WeaponGetMaxSpare spare{ 0u, 0 };
        eb.Call(inv, "GetCurrentSpareAmmo", "SFXWeapon", &cur);
        eb.Call(inv, "GetMaxSpareAmmo", "SFXWeapon", &spare);
        line += " " + std::string(eb.Name(eb.ClassOf(inv))) + " " + std::to_string(cur.ReturnValue) + "/" + std::to_string(spare.ReturnValue);
    }
    Log(line);
    UClass* clip = eb.FindClass("SFXDroppedAmmo");
    TArray<UObject*>* objs = eb.GObjects();
    int clips = 0;
    for (int32_t i = 0; clip && objs && i < objs->Count && clips < 12; ++i) {
        UObject* o = objs->Data[i];
        if (!o || !eb.IsA(o, clip) || eb.IsPendingKill(o) || strncmp(eb.Name(o), "Default__", 9) == 0) continue;
        if (Field<UObject*>(o, Actor_WorldInfo) != eb.WorldInfo()) continue;
        ++clips;
        char l[160];
        snprintf(l, sizeof(l), "LootSync: ammo:   %s %.0f units away", eb.NameWithNumber(o).c_str(), (eb.Location(o) - eb.Location(me)).Size());
        Log(l);
    }
    if (!clips) Log("LootSync: ammo:   no thermal clips (SFXDroppedAmmo) in this world");
}

void LootSync::HandleRequest(uint8_t slot, const PickupRequestPacket& in) {
    EngineBridge& eb = EngineBridge::Get();
    SquadManager& sm = SquadManager::Get();
    if (slot == 0 || slot >= kMaxPlayers) return;
    const FVector at(in.x, in.y, in.z);
    if (!std::isfinite(at.X) || !std::isfinite(at.Y) || !std::isfinite(at.Z)) return;
    Pickup* p = Find(in.kind, in.pathHash, at, kMatchDistance);
    if (!p) { Scan(); p = Find(in.kind, in.pathHash, at, kMatchDistance); }
    const std::string who = sm.PlayerName(slot);
    if (!p) { Log("LootSync: " + who + " asked for a pickup we don't have"); return; }
    if (p->taken) { Log("LootSync: " + who + " asked for " + Describe(*p) + " already taken"); Announce(*p, 0); return; }
    APawn* comp = sm.FindCompanion(sm.ClaimOf(slot));
    APawn* shep = eb.PlayerPawn();
    if (!comp || !shep || (eb.Location(comp) - p->at).Size() > kHostReach) {
        Log("LootSync: " + who + "'s squadmate is not next to " + Describe(*p) + " here; refused");
        return;
    }
    bool took = false;
    // v0.18.4 (S5): what the pickup changed in the stores (logged: the 9:38 "shredder mod not received" note), and the
    // weapon choice box it opens on the host (the 8:49 "pop-up to clear on the host") closed again.
    std::unordered_map<std::string, int32_t> varsBefore;
    ReadPlayerVariables(varsBefore);
    const std::vector<UObject*> boxesBefore = MessageBoxes();
    if (p->kind == PickupKind::Treasure && p->module) {
        if (Field<uint8_t>(p->module, TreasureModule_TreasureType) == 0) { Log("LootSync: " + who + " asked for ammo; refused (Shepard's ammo)"); return; }
        Parms::UsedBy u{ shep };
        eb.Call(p->module, "OnUsed", "SFXTreasureUseModule", &u);
        took = Field<int32_t>(p->module, TreasureModule_ResourcePercent) <= 0;
        p->lastResource = Field<int32_t>(p->module, TreasureModule_ResourcePercent);
        if (!took) Log("LootSync: " + std::string(Describe(*p)) + " not taken (full already?)");
    } else if (p->kind == PickupKind::Armor && p->module) {
        // v0.18.1: SFXArmorUseModule.OnUsed needs a pawn with the player's controller: the host's Shepard. It sets the
        // armor's plot bool (PlotSync sends it), shows the unlock notice here and disables the node.
        Parms::UsedBy u{ shep };
        eb.Call(p->module, "OnUsed", "SFXArmorUseModule", &u);
        took = SavedUseUsed(p->module);
        if (took) p->lastResource = 0;              // the host's own watch must not announce it again
        Log("LootSync: " + who + " used " + Describe(*p) + " " + eb.NameWithNumber(p->actor) + ": " + (took ? "taken for the squad" : "not taken"));
    } else if (p->kind == PickupKind::Node && p->module) {
        // v0.18.4 (S5): a weapon or weapon mod node: the module's own OnUsed with the host's Shepard (HasTreasure,
        // AwardItem, Upgrade, the GUID into UseModuleList, the node disabled), as when the host walks up to it.
        Parms::UsedBy u{ shep };
        eb.Call(p->module, "OnUsed", "SFXModule_SavedUse", &u);
        took = SavedUseUsed(p->module);
        if (took) p->lastResource = 0;
        Log("LootSync: " + who + " used " + Describe(*p) + " " + eb.NameWithNumber(p->actor) + " (" + ItemName(*p) + "): " +
            (took ? "taken for the squad" : "not taken (already awarded?)"));
    } else if (p->kind == PickupKind::DroppedWeapon) {
        Parms::UsedBy u{ shep };
        took = eb.Call(p->actor, "Used", "SFXDroppedPickup", &u);
    } else if (eb.IsA(p->actor, "SFXWeaponFactory") && SquadManager::IsHeavyWeaponClass(Field<UClass*>(p->actor, WeaponFactory_WeaponClass))) {
        // v0.18.110 (user decision D1, 10 Nov: "Give it to the picker"; 9 Nov 21:34 the KroGru flamethrower went to the host's
        // Shepard): the factory's own PickedUpBy with the picker's squadmate (SavedUse marked used, its Kismet
        // SeqEvent_PickupStatusChange) and SetPickupHidden (untargetable); no Used, which would give Shepard the weapon. The
        // picker's game gives its own squadmate the weapon; every screen's copy of that squadmate gets it when it is held.
        UClass* wc = Field<UClass*>(p->actor, WeaponFactory_WeaponClass);
        Parms::UsedBy pb{ comp };
        const bool picked = eb.Call(p->actor, "PickedUpBy", "SFXPickupFactory", &pb);
        eb.Call(p->actor, "SetPickupHidden", "SFXPickupFactory", nullptr);
        took = picked;
        if (picked) m_heavyHeld.push_back({ p->actor, comp, EngineBridge::NowMs() });   // v0.21.4 (A2)
        Log("LootSync: " + who + " picked up the heavy weapon " + eb.Name(wc) + " (" + eb.NameWithNumber(p->actor) + ") for " + eb.NameWithNumber(comp) +
            ": PickedUpBy " + (picked ? "ok" : "FAILED") + "; Shepard doesn't get it");
    } else {
        // v0.17.0 (P4.1/P4.2, two-PC 22:28 armor and 22:42 weapon mods: "used a pickup factory ...; not handled yet"):
        // every pickup factory (weapon, weapon mod, armor) is used by the host's Shepard, as when the host walks up to it;
        // its Used checks SFXPawn_Player, awards the item to the squad and disables itself.
        Parms::NameReturn before{};
        eb.Call(p->actor, "GetStateName", "Object", &before);
        Parms::UsedBy u{ shep };
        const bool called = eb.Call(p->actor, "Used", "SFXPickupFactory", &u);
        Parms::NameReturn after{};
        eb.Call(p->actor, "GetStateName", "Object", &after);
        // v0.18.4: not "Disabled -> Disabled" (21:14:52: a factory already used counted as taken again)
        took = called && eb.FNameToString(before.ReturnValue) != "Disabled" &&
               (eb.FNameToString(after.ReturnValue) == "Disabled" || !eb.FNameEquals(before.ReturnValue, after.ReturnValue));
        Log("LootSync: " + who + " used " + Describe(*p) + " " + eb.NameWithNumber(p->actor) + " (" + eb.Name(eb.ClassOf(p->actor)) + "): Used called " +
            std::to_string(called) + ", state " + eb.FNameToString(before.ReturnValue) + " -> " + eb.FNameToString(after.ReturnValue) +
            (took ? "; taken for the squad" : "; not taken"));
    }
    CloseHostPickupBoxes(boxesBefore);
    std::unordered_map<std::string, int32_t> varsAfter;
    ReadPlayerVariables(varsAfter);
    std::string landed;
    for (const auto& [k, v] : varsAfter) {
        auto it = varsBefore.find(k);
        if (it == varsBefore.end() || it->second != v)
            landed += (landed.empty() ? "" : ", ") + k + " " + (it == varsBefore.end() ? std::string("new") : std::to_string(it->second)) + " -> " + std::to_string(v);
    }
    Log("LootSync: " + who + "'s pickup changed " + (landed.empty() ? std::string("no player variable") : landed));
    if (took) Announce(*p, slot);
}

// v0.18.4 (S5): the weapon node opens a weapon choice box (BioSFHandler_MessageBox.ShowWeaponChoiceDialogForClass),
// the factory queues one ('WeaponPickupUI'). A client's pickup must not leave the host a box to clear: new boxes close
// through their own CloseWeaponChoice, and the queued one is removed for 2 s (it can be shown a frame later).
std::vector<UObject*> LootSync::MessageBoxes() {
    EngineBridge& eb = EngineBridge::Get();
    std::vector<UObject*> out;
    UClass* cls = eb.FindClass("BioSFHandler_MessageBox");
    TArray<UObject*>* objs = eb.GObjects();
    ClassScan scan(cls);   // v0.21.193 (me3-qa 004251: 41 to 49 ms in the host's frame at each pickup by a client)
    for (int32_t i = 0; cls && objs && i < objs->Count; ++i) {
        UObject* o = objs->Data[i];
        if (o && scan.Is(o) && !eb.IsPendingKill(o) && strncmp(eb.Name(o), "Default__", 9) != 0) out.push_back(o);
    }
    return out;
}

void LootSync::CloseHostPickupBoxes(const std::vector<UObject*>& before) {
    EngineBridge& eb = EngineBridge::Get();
    int closed = 0;
    for (UObject* box : MessageBoxes()) {
        if (std::find(before.begin(), before.end(), box) != before.end()) continue;
        if (eb.Call(box, "CloseWeaponChoice", "BioSFHandler_MessageBox", nullptr)) ++closed;
    }
    m_closeBoxUntilMs = EngineBridge::NowMs() + 2000.0;
    if (closed) Log("LootSync: closed " + std::to_string(closed) + " weapon choice box(es) the client's pickup opened here");
}

void LootSync::HandleTaken(const PickupTakenPacket& in) {
    EngineBridge& eb = EngineBridge::Get();
    if (m_pickups.empty()) Scan();
    Pickup* p = Find(in.kind, in.pathHash, FVector(in.x, in.y, in.z), kMatchDistance);
    if (!p || p->taken) return;
    p->taken = true;
    if (p->kind == PickupKind::Treasure && p->module) {
        Field<int32_t>(p->module, TreasureModule_ResourcePercent) = 0;
        Parms::SetTargetable t{ 0u, 1u };
        eb.Call(p->module, "SetTargetable", "SFXTreasureUseModule", &t);
    } else if ((p->kind == PickupKind::Armor || p->kind == PickupKind::Node) && p->module) {
        DisableHere(*p);                            // v0.18.1 armor; v0.18.4 weapon / mod nodes
    } else if (p->kind == PickupKind::DroppedWeapon) {
        Parms::ActorDestroy d{};
        eb.Call(p->actor, "Destroy", "Actor", &d);
    } else if (p->kind == PickupKind::Factory && !eb.IsPendingKill(p->actor)) {
        eb.Call(p->actor, "SetPickupHidden", "PickupFactory", nullptr);   // v0.17.0: gone here too
    }
    const std::string who = in.byPlayer == NetManager::Get().MySlot() ? std::string("you") : SquadManager::Get().PlayerName(in.byPlayer);
    const std::string item = ItemName(*p);
    const std::string what = item.empty() ? std::string(Describe(*p)) : "the " + item;
    Log("LootSync: " + std::string(Describe(*p)) + " " + eb.NameWithNumber(p->actor) + (item.empty() ? "" : " (" + item + ")") + " taken by " + who);
    // v0.18.110 (user decision D1): our own heavy-weapon pickup goes to the squadmate we play
    if (p->kind == PickupKind::Factory && in.byPlayer != 0 && eb.IsA(p->actor, "SFXWeaponFactory")) {
        UClass* wc = Field<UClass*>(p->actor, WeaponFactory_WeaponClass);
        if (SquadManager::IsHeavyWeaponClass(wc)) {
            if (in.byPlayer == NetManager::Get().MySlot()) {
                APawn* me = SquadManager::Get().PossessedPawn();
                const bool given = me && SquadManager::Get().GiveHeavyWeapon(me, wc, "you picked it up");
                GameState::Get().SetStatus(given ? "Picked up " + what + "; your squadmate carries it." : "Picked up " + what + ", but you control no squadmate to carry it.");
            } else {
                GameState::Get().SetStatus(who + " picked up " + what + ".");
            }
            return;
        }
    }
    if (in.byPlayer == NetManager::Get().MySlot()) GameState::Get().SetStatus("Picked up " + what + " for the squad.");
    else if (in.byPlayer != 0 && p->kind != PickupKind::Treasure) GameState::Get().SetStatus(who + " picked up " + what + " for the squad.");   // v0.18.4 (S5)
}

// v0.18.4 (S5): a used node, here: the kind's own disable (untargetable, mesh hidden), and the GUID into our
// UseModuleList through SFXModule_SavedUse.Used itself (called on that class: the subclasses' OnUsed would award).
void LootSync::DisableHere(Pickup& p) {
    EngineBridge& eb = EngineBridge::Get();
    if (!p.module || !eb.IsLiveObject(p.module) || eb.IsPendingKill(p.module)) return;
    if (eb.IsA(p.module, "SFXArmorUseModule")) eb.Call(p.module, "DisableArmorUseModule", "SFXArmorUseModule", nullptr);
    else if (eb.IsA(p.module, "SFXWeaponModUseModule")) eb.Call(p.module, "DisableWeaponModUseModule", "SFXWeaponModUseModule", nullptr);
    else if (eb.IsA(p.module, "SFXWeaponUseModule")) eb.Call(p.module, "DisableWeaponUseModule", "SFXWeaponUseModule", nullptr);
    if (!SavedUseUsed(p.module)) {
        Parms::UsedBy u{ nullptr };
        if (UFunction* used = eb.FindFunction("Used", "SFXModule_SavedUse")) eb.Call(p.module, used, &u);
    }
    p.taken = true;
}

void LootSync::ReadUsedGuids(std::vector<Guid>& out) {
    out.clear();
    UObject* engine = EngineBridge::Get().SfxEngine();
    if (!engine) return;
    auto& list = Field<TArray<uint8_t>>(engine, SFXEngine_UseModuleList);
    if (!list.Data || list.Count <= 0 || list.Count > 100000 || !IsValidReadPtr(list.Data, static_cast<size_t>(list.Count) * 16)) return;
    out.resize(static_cast<size_t>(list.Count));
    memcpy(out.data(), list.Data, static_cast<size_t>(list.Count) * 16);
}

// Confirmed entries only (GetPlayerVariable agrees), as SquadLoadout::RefreshOwned reads them.
void LootSync::ReadPlayerVariables(std::unordered_map<std::string, int32_t>& out) {
    out.clear();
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
        Parms::GetPlayerVariable g{ key, 0 };
        if (!eb.Call(engine, "GetPlayerVariable", "SFXEngine", &g) || g.ReturnValue != value) continue;
        const std::string name = eb.FNameToString(key);
        if (!name.empty() && name != "None") out[name] = value;
    }
}

// Host, once a second while clients are connected: what was added to UseModuleList and which player variables changed.
void LootSync::StoresTick(double now) {
    EngineBridge& eb = EngineBridge::Get();
    if (now < m_nextStoresMs) {
        if (now < m_closeBoxUntilMs && eb.PC()) {                    // the factory's queued box (shown a frame later)
            Parms::ObjectReturn gi{};
            FNameRaw box{};
            if (eb.Call(eb.PC(), "GetSFXUIController", "BioPlayerController", &gi) && gi.ReturnValue && eb.FindName("WeaponPickupUI", box)) {
                Parms::RemoveNamedMessageBox r{ box, eb.PC() };
                eb.Call(static_cast<UObject*>(gi.ReturnValue), "RemoveNamedMessageBox", "SFXGUIInteraction", &r);
            }
        }
        return;
    }
    m_nextStoresMs = now + 1000.0;
    std::vector<Guid> guids;
    std::unordered_map<std::string, int32_t> vars;
    ReadUsedGuids(guids);
    ReadPlayerVariables(vars);
    if (!m_storesBaseline || m_storesEpoch != eb.WorldEpoch()) {   // a load: the clients get our save anyway
        m_storesBaseline = true;
        m_storesEpoch = eb.WorldEpoch();
        m_hostGuids.swap(guids);
        m_hostVars.swap(vars);
        return;
    }
    const uint8_t by = now - m_lastTakeMs < 5000.0 ? m_lastTaker : kSlotNone;
    int sent = 0;
    for (const Guid& g : guids) {
        if (std::find(m_hostGuids.begin(), m_hostGuids.end(), g) != m_hostGuids.end() || sent >= 32) continue;
        PickupStorePacket p{};
        p.kind = PickupStoreKind::UsedGuid;
        p.byPlayer = by;
        memcpy(p.guid, g.data(), sizeof(p.guid));
        NetManager::Get().Broadcast(CH_WORLD, p, true);
        ++sent;
        if (m_storeLogs++ < 40) {
            char line[160];
            snprintf(line, sizeof(line), "LootSync: host: used pickup %08X-%08X-%08X-%08X sent to the clients", g[0], g[1], g[2], g[3]);
            Log(line);
        }
    }
    for (const auto& [k, v] : vars) {
        auto it = m_hostVars.find(k);
        if ((it != m_hostVars.end() && it->second == v) || k.size() >= sizeof(PickupStorePacket::name) || sent >= 64) continue;
        // v0.18.8b (WORKLIST_2026-10-22c C2): "PlayerSFXPowerCustomAction_TechArmor" counts the host's power use, not a pickup
        if (k.find("PowerCustomAction") != std::string::npos) continue;
        PickupStorePacket p{};
        p.kind = PickupStoreKind::PlayerVariable;
        p.byPlayer = by;
        p.value = v;
        CopyToField(p.name, k);
        NetManager::Get().Broadcast(CH_WORLD, p, true);
        ++sent;
        if (m_storeLogs++ < 40) Log("LootSync: host: player variable " + k + " = " + std::to_string(v) + " sent to the clients");
    }
    m_hostGuids.swap(guids);
    m_hostVars.swap(vars);
}

// The variable by its existing FName (the node's DisabilityCheck made it here already, or the save had it); the
// cheat manager's SetPlayerVariable(string) when the name doesn't exist here yet (it makes the FName).
bool LootSync::SetPlayerVariableHere(const std::string& name, int32_t value, std::string& how) {
    EngineBridge& eb = EngineBridge::Get();
    UObject* engine = eb.SfxEngine();
    if (!engine) { how = "no SFXEngine"; return false; }
    FNameRaw key{};
    int old = 0;
    const bool exists = eb.FindPlayerVariable(name, &key, &old);
    if (exists || eb.FindName(name.c_str(), key)) {
        if (exists && old == value) { how = "already " + std::to_string(value); return true; }
        Parms::SetPlayerVariable s{ key, value };
        how = "set";
        return eb.Call(engine, "SetPlayerVariable", "SFXEngine", &s);
    }
    UObject* cheats = eb.PC() ? Field<UObject*>(eb.PC(), PC_CheatManager) : nullptr;
    if (cheats && eb.IsLiveObject(cheats) && eb.IsA(cheats, "BioCheatManagerNonNative")) {
        std::vector<wchar_t> w(name.begin(), name.end());
        w.push_back(L'\0');
        Parms::CheatSetPlayerVariable s{ { w.data(), static_cast<int32_t>(w.size()), static_cast<int32_t>(w.size()) }, value };
        how = "set (new name, through the cheat manager)";
        return eb.Call(cheats, "SetPlayerVariable", "BioCheatManagerNonNative", &s);
    }
    how = "its name doesn't exist here yet (it comes with the next save)";
    return false;
}

void LootSync::HandleStore(const PickupStorePacket& in) {
    EngineBridge& eb = EngineBridge::Get();
    if (!GameState::Get().Settings().sharedLoot.load() || !eb.WorldSettled()) return;
    if (in.kind == PickupStoreKind::PlayerVariable) {
        const std::string name = SafeString(in.name);
        if (name.empty()) return;
        std::string how;
        const bool ok = SetPlayerVariableHere(name, in.value, how);
        if (m_storeLogs++ < 40) Log("LootSync: host player variable " + name + " = " + std::to_string(in.value) + ": " + (ok ? how : "NOT set: " + how));
        return;
    }
    if (in.kind != PickupStoreKind::UsedGuid) return;
    const Guid g{ in.guid[0], in.guid[1], in.guid[2], in.guid[3] };
    if (!g[0] || !g[1] || !g[2] || !g[3]) return;               // SavedUse.Used skips GUIDs with a zero part too
    std::vector<Guid> have;
    ReadUsedGuids(have);
    if (std::find(have.begin(), have.end(), g) != have.end()) return;
    if (m_pickups.empty()) Scan();
    for (Pickup& p : m_pickups) {
        if (!p.module || p.kind == PickupKind::Treasure || !eb.IsLiveObject(p.module)) continue;
        if (memcmp(reinterpret_cast<const uint8_t*>(p.module) + SavedUse_UseModuleGUID, g.data(), 16) != 0) continue;
        DisableHere(p);
        Log("LootSync: the host's used " + std::string(Describe(p)) + " " + eb.NameWithNumber(p.actor) + " is used here too");
        return;
    }
    // Not in our world (another streaming level). H2.4 (WORKLIST_2026-10-22b): the list's array is allocated to size
    // (Count == Max, "full" on Cat001), so it grows only through the engine's allocator: SFXModule_SavedUse.Used does
    // `UseModuleList.AddItem(UseModuleGUID)`, so a module (one of this world's, else the class default) is given the
    // host's GUID for that one call and gets its own back right after.
    UObject* carrier = nullptr;
    for (Pickup& p : m_pickups)
        if (p.module && eb.IsLiveObject(p.module) && !eb.IsPendingKill(p.module) && eb.IsA(p.module, "SFXModule_SavedUse")) { carrier = p.module; break; }
    if (!carrier) carrier = eb.FindDefaultObject(eb.FindClass("SFXModule_SavedUse"));
    UFunction* used = eb.FindFunction("Used", "SFXModule_SavedUse");
    const size_t before = have.size();
    if (carrier && used) {
        uint8_t own[16];
        uint8_t* field = reinterpret_cast<uint8_t*>(carrier) + SavedUse_UseModuleGUID;
        memcpy(own, field, 16);
        memcpy(field, g.data(), 16);
        Parms::UsedBy u{ nullptr };
        eb.Call(carrier, used, &u);
        memcpy(field, own, 16);
    }
    ReadUsedGuids(have);
    const bool added = std::find(have.begin(), have.end(), g) != have.end();
    if (m_storeLogs++ < 40)
        Log(added ? "LootSync: the host's used pickup (not in our world) added to our used list (" + std::to_string(before) + " -> " +
                        std::to_string(have.size()) + ")"
                  : std::string("LootSync: the host's used pickup isn't in our world and couldn't be added to our used list (") +
                        (carrier ? "SavedUse.Used didn't add it" : "no SavedUse module to call") + "); it comes with the next save");
}

void LootSync::ProbeList() {
    Scan();
    EngineBridge& eb = EngineBridge::Get();
    APawn* me = SquadManager::Get().PossessedPawn();
    if (!me) me = eb.PlayerPawn();
    Log("LootSync: " + std::to_string(m_pickups.size()) + " pickups in this world");
    int shown = 0;
    for (const Pickup& p : m_pickups) {
        if (shown++ >= 40) { Log("LootSync:   ..."); break; }
        char line[200];
        snprintf(line, sizeof(line), "LootSync:   %s %s%s, %.0f units away, hash %u", Describe(p), eb.NameWithNumber(p.actor).c_str(),
                 p.taken ? " (taken)" : "", me ? (p.at - eb.Location(me)).Size() : -1.0f, p.pathHash);
        Log(line);
    }
}

} // namespace ME3Coop
