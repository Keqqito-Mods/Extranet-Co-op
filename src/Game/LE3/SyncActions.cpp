#include "SyncActions.hpp"

#include <cmath>
#include <cstdio>
#include <cstring>

#include "Core/Log.hpp"
#include "Network/NetManager.hpp"
#include "Util/Validation.hpp"
#include "CombatSync.hpp"
#include "GameState.hpp"
#include "Gamepad.hpp"
#include "LootSync.hpp"
#include "SquadManager.hpp"

namespace ME3Coop {

using namespace Sdk;

static constexpr double kMeleeDropMs = 1500.0;      // client: our melee's damage is the host's
static constexpr double kGrabSendMs = 100.0;
static constexpr double kGrabTimeoutMs = 3000.0;    // client: no SyncGrab for this long = released
static constexpr int kSquadMelee = 133;              // C2: CustomActionClasses[133] on every squadmate archetype
static constexpr int kSquadMelee2 = 134;
static constexpr float kSquadMeleeReach = 300.0f;    // C2: a victim this close, in front of us

SyncActions& SyncActions::Get() {
    static SyncActions instance;
    return instance;
}

void SyncActions::Initialize() {
    NetManager& net = NetManager::Get();
    net.RegisterHandler(PacketType::MeleeAction, [this](uint8_t slot, const uint8_t* d, size_t) {
        MeleeActionPacket p; memcpy(&p, d, sizeof(p));
        if (NetManager::Get().IsHost()) HandleMelee(slot, p);
    });
    net.RegisterHandler(PacketType::SyncGrab, [this](uint8_t, const uint8_t* d, size_t) {
        SyncGrabPacket p; memcpy(&p, d, sizeof(p));
        if (NetManager::Get().IsClient()) HandleGrab(p);
    });
}

void SyncActions::OnSessionEnded() {
    if (m_clientGrabbed) SetClientGrabbed(false, "");
    for (auto& g : m_hostGrab) g = HostGrab{};
}

bool SyncActions::IsMeleeAction(int a) {
    return a == 58 || a == 62 || (a >= 64 && a <= 71) || a == 73 || a == 75 || a == 78 ||
           a == kSquadMelee || a == kSquadMelee2;   // C2: a squadmate's own melee (CA_AI_Melee, AI_Melee2)
}

UObject* SyncActions::CurrentAction(APawn* pawn) {
    EngineBridge& eb = EngineBridge::Get();
    if (!pawn || eb.IsPendingKill(pawn) || !eb.IsA(pawn, "BioPawn")) return nullptr;
    Parms::GetCurrentCustomAction p{};
    if (!eb.Call(pawn, "GetCurrentCustomAction", "BioPawn", &p) || !p.ReturnValue) return nullptr;
    return static_cast<UObject*>(p.pAction);
}

void SyncActions::Tick() {
    EngineBridge& eb = EngineBridge::Get();
    NetManager& net = NetManager::Get();
    if (eb.WorldEpoch() != m_epoch) {
        m_epoch = eb.WorldEpoch();
        for (auto& g : m_hostGrab) g = HostGrab{};
        m_meleeWatchPawn = nullptr;
        if (m_clientGrabbed) SetClientGrabbed(false, "");
    }
    const double now = EngineBridge::NowMs();
    if (m_syncWatch) {
        int i = 0;
        for (APawn* p : eb.CollectPawns()) {
            if (i >= kMaxPlayers + 8) break;
            if (!eb.IsA(p, "BioPawn") || !SquadManager::Get().IsPartyPawn(p)) continue;
            const int a = Field<int32_t>(p, BioPawn_CurrentCustomAction);
            if (a != m_watchLast[i]) {
                UObject* act = CurrentAction(p);
                APawn* partner = Field<APawn*>(p, BioPawn_SyncPawn);
                Log("SyncActions: syncwatch " + eb.NameWithNumber(p) + " custom action " + std::to_string(a) + " (" +
                    (act ? eb.Name(eb.ClassOf(act)) : "none") + ")" + (partner ? " partner " + eb.NameWithNumber(partner) : std::string()));
                m_watchLast[i] = a;
            }
            ++i;
        }
    }
    if (!net.IsActive() || !eb.InMission() || !GameState::Get().Settings().syncMelee.load()) return;
    if (net.IsHost()) { if (net.ConnectedClientCount() > 0) HostGrabWatch(now); }
    else { ClientMeleePress(now); ClientMeleeWatch(); ClientGrabTick(now); }
}

// C2 (WORKLIST_2026-10-22b, RUNT 000205): the game's TryMelee starts Shepard's actions (58-78), which a squadmate doesn't
// have, so F did nothing for a client. On the melee key's press our squadmate starts its own melee, 133, at the nearest
// enemy in front of it (as its AI's DoMeleeAttack does); ClientMeleeWatch then sends it to the host.
void SyncActions::ClientMeleePress(double now) {
    EngineBridge& eb = EngineBridge::Get();
    const uint32_t key = LootSync::Get().GameMeleeKey() ? LootSync::Get().GameMeleeKey() : static_cast<uint32_t>('F');
    const bool down = Gamepad::KeyDown(key) || Gamepad::Get().Down(0x2000);   // B: Console_Melee
    const bool pressed = down && !m_meleeKeyWasDown;
    m_meleeKeyWasDown = down;
    if (!pressed || now - m_meleePressMs < 500.0) return;
    APawn* me = SquadManager::Get().PossessedPawn();
    if (!me || !eb.IsA(me, "SFXPawn_Henchman") || eb.IsDownOrDead(me)) return;   // Shepard melees through the game itself
    if (eb.CurrentGameMode() != 0) return;                                     // wheels, menus, conversations
    m_meleePressMs = now;
    auto& classes = Field<TArray<UObject*>>(me, BioPawn_CustomActionClasses);
    if (!classes.Data || kSquadMelee >= classes.Count || !classes.Data[kSquadMelee]) {
        Log("SyncActions: melee key: " + eb.NameWithNumber(me) + " has no custom action 133; no melee");
        return;
    }
    if (Field<int32_t>(me, BioPawn_CurrentCustomAction)) return;              // already busy (a cast, a melee)
    const FVector at = eb.Location(me);
    const float yawRad = static_cast<float>(eb.Rotation(me).Yaw) * 3.14159265f / 32768.0f;
    APawn* victim = nullptr;
    float best = kSquadMeleeReach;
    for (APawn* p : eb.CollectPawns()) {
        if (p == me || SquadManager::Get().IsPartyPawn(p) || eb.IsDownOrDead(p) || !CombatSync::Get().NetIdOf(p)) continue;
        const FVector d = eb.Location(p) - at;
        const float dist = d.Size();
        if (dist >= best) continue;
        const float facing = dist > 1.0f ? (d.X * std::cos(yawRad) + d.Y * std::sin(yawRad)) / dist : 1.0f;
        if (facing < 0.3f) continue;                                           // in front (within about 70 degrees)
        best = dist;
        victim = p;
    }
    Parms::StartCustomAction s{};
    s.NewAction = kSquadMelee;
    s.Sync = victim;
    const bool called = eb.Call(me, "StartCustomAction", "BioPawn", &s);
    Log("SyncActions: melee key: " + eb.NameWithNumber(me) + " melee 133" + (victim ? " at " + eb.NameWithNumber(victim) : std::string(" (nobody in reach)")) +
        ": " + (!called ? "StartCustomAction not found" : s.ReturnValue ? "started" : "refused by the game"));
}

// --- Melee ------------------------------------------------------------------------------------
void SyncActions::ClientMeleeWatch() {
    EngineBridge& eb = EngineBridge::Get();
    APawn* me = SquadManager::Get().PossessedPawn();
    if (!me || !eb.IsA(me, "BioPawn")) { m_meleeWatchPawn = nullptr; return; }
    const int a = Field<int32_t>(me, BioPawn_CurrentCustomAction);
    if (me != m_meleeWatchPawn) { m_meleeWatchPawn = me; m_lastAction = a; return; }
    if (a == m_lastAction) return;
    m_lastAction = a;
    if (!IsMeleeAction(a)) return;
    APawn* victim = Field<APawn*>(me, BioPawn_SyncPawn);
    MeleeActionPacket p{};
    p.action = static_cast<uint8_t>(a);
    FVector at = eb.Location(me);
    if (victim && !eb.IsPendingKill(victim) && victim != me && !SquadManager::Get().IsPartyPawn(victim)) {
        p.victimNetID = CombatSync::Get().NetIdOf(victim);
        at = eb.Location(victim);
    }
    NetManager::Get().SendToHost(CH_COMBAT, p, true);
    CombatSync::Get().DropReportsNear(p.victimNetID, at, kMeleeDropMs);
    Log("SyncActions: we melee (custom action " + std::to_string(a) + (victim ? ", on " + eb.NameWithNumber(victim) : std::string()) +
        "); the host plays it");
}

void SyncActions::HandleMelee(uint8_t slot, const MeleeActionPacket& p) {
    EngineBridge& eb = EngineBridge::Get();
    SquadManager& sm = SquadManager::Get();
    if (slot == 0 || slot >= kMaxPlayers) return;
    const std::string who = sm.PlayerName(slot) + " melee " + std::to_string(p.action);
    // C2: say why instead of dropping it silently (000205: 133 and 134 left no line)
    if (!IsMeleeAction(p.action)) { Log("SyncActions: " + who + ": refused (not a melee action)"); return; }
    APawn* comp = sm.FindCompanion(sm.ClaimOf(slot));
    if (!comp) { Log("SyncActions: " + who + ": refused (no squadmate pawn for that player here)"); return; }
    if (eb.IsDownOrDead(comp)) { Log("SyncActions: " + who + ": refused (the squadmate is down)"); return; }
    // v0.8.1 (Cowork: "refused" with no reason): say which check failed.
    auto& classes = Field<TArray<UObject*>>(comp, BioPawn_CustomActionClasses);
    const bool known = classes.Data && p.action < classes.Count && classes.Data[p.action] != nullptr;
    const int busy = Field<int32_t>(comp, BioPawn_CurrentCustomAction);
    APawn* victim = CombatSync::Get().PawnByNetId(p.victimNetID);
    if (!known) { Log("SyncActions: " + who + " on " + eb.NameWithNumber(comp) + ": refused (this pawn has no custom action " + std::to_string(p.action) + ")"); return; }
    Parms::StartCustomAction s{};
    s.NewAction = p.action;
    s.Sync = victim;
    const bool called = eb.Call(comp, "StartCustomAction", "BioPawn", &s);
    std::string why;
    if (!called) why = "StartCustomAction not found";
    else if (!s.ReturnValue) why = std::string("StartCustomAction returned false") + (busy ? " (busy with action " + std::to_string(busy) + ")" : "") +
                                   (p.victimNetID && !victim ? " (victim id " + std::to_string(p.victimNetID) + " not found here)" : "") +
                                   (!p.victimNetID ? " (no victim)" : "");
    Log("SyncActions: " + who + " on " + eb.NameWithNumber(comp) + (victim ? " against " + eb.NameWithNumber(victim) : std::string()) + ": " +
        (why.empty() ? "started" : "refused (" + why + ")"));
}

// --- Sync kills ---------------------------------------------------------------------------------
// Host: a player's squadmate in an SFXCustomAction_SyncPawnPartner_* action with a non-party partner
// is being grabbed. While it lasts its copy is ours (not moved by the player's transforms).
void SyncActions::HostGrabWatch(double now) {
    EngineBridge& eb = EngineBridge::Get();
    SquadManager& sm = SquadManager::Get();
    for (uint8_t s = 1; s < kMaxPlayers; ++s) {
        HostGrab& g = m_hostGrab[s];
        APawn* comp = (sm.ClaimOf(s) != SquadmateID::None && NetManager::Get().IsSlotReady(s)) ? sm.FindCompanion(sm.ClaimOf(s)) : nullptr;
        bool grabbed = false;
        APawn* enemy = nullptr;
        if (comp) {
            UObject* act = CurrentAction(comp);
            enemy = Field<APawn*>(comp, BioPawn_SyncPawn);
            grabbed = act && eb.IsA(act, "SFXCustomAction_SyncPawnPartner_Base") && enemy && !eb.IsPendingKill(enemy) && !sm.IsPartyPawn(enemy);
        }
        if (!grabbed && !g.active) continue;
        if (grabbed && (!g.active || now >= g.nextSendMs)) {
            if (!g.active) Log("SyncActions: " + eb.NameWithNumber(enemy) + " grabbed " + sm.PlayerName(s) + "'s " + eb.NameWithNumber(comp));
            g.active = true;
            g.pawn = comp;
            g.enemy = enemy;
            g.nextSendMs = now + kGrabSendMs;
            SyncGrabPacket p{};
            p.slot = s;
            p.active = 1;
            p.enemyNetID = CombatSync::Get().NetIdOf(enemy);
            const FVector l = eb.Location(comp);
            p.x = l.X; p.y = l.Y; p.z = l.Z;
            p.yaw = eb.Rotation(comp).Yaw;
            CopyToField(p.enemyClass, eb.Name(eb.ClassOf(enemy)));
            NetManager::Get().SendToSlot(s, CH_COMBAT, p, false);
        } else if (!grabbed && g.active) {
            g = HostGrab{};
            SyncGrabPacket p{};
            p.slot = s;
            p.active = 0;
            NetManager::Get().SendToSlot(s, CH_COMBAT, p, true);
            Log("SyncActions: " + sm.PlayerName(s) + "'s squadmate was released");
        }
    }
}

void SyncActions::SetClientGrabbed(bool on, const std::string& by) {
    EngineBridge& eb = EngineBridge::Get();
    m_clientGrabbed = on;
    m_clientGrabber = by;
    SquadManager::Get().SetGrabbed(on);
    eb.SetInputLocked(on || SquadManager::Get().ShouldLockInput());
    Log(on ? "SyncActions: our squadmate is grabbed by " + by + "; control returns when it lets go"
           : std::string("SyncActions: released; control is back"));
}

void SyncActions::HandleGrab(const SyncGrabPacket& p) {
    if (p.slot != NetManager::Get().MySlot()) return;
    EngineBridge& eb = EngineBridge::Get();
    if (!p.active) { if (m_clientGrabbed) SetClientGrabbed(false, ""); return; }
    m_lastGrabMsgMs = EngineBridge::NowMs();
    std::string by = SafeString(p.enemyClass);
    if (by.rfind("SFXPawn_", 0) == 0) by = by.substr(8);
    if (!m_clientGrabbed) SetClientGrabbed(true, by.empty() ? "an enemy" : by);
    APawn* me = SquadManager::Get().PossessedPawn();
    if (me && std::isfinite(p.x) && std::isfinite(p.y) && std::isfinite(p.z))
        eb.ApplyPuppetTransform(me, FVector(p.x, p.y, p.z), FRotator(0, p.yaw, 0), FVector());
}

void SyncActions::ClientGrabTick(double now) {
    if (m_clientGrabbed && now - m_lastGrabMsgMs > kGrabTimeoutMs) {
        Log("SyncActions: no grab update from the host for 3 s");
        SetClientGrabbed(false, "");
    }
}

void SyncActions::ProbeSyncWatch() {
    m_syncWatch = !m_syncWatch;
    for (int& v : m_watchLast) v = -1;
    Log(std::string("SyncActions: syncwatch ") + (m_syncWatch ? "on (custom action changes of Shepard and squadmates)" : "off"));
}

} // namespace ME3Coop
