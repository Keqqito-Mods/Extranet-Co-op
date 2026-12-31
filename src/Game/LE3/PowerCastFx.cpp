#include "PowerCastFx.hpp"

#include <algorithm>
#include <cmath>
#include <cstdio>
#include <sstream>

#include "Core/Log.hpp"
#include "Network/NetManager.hpp"
#include "Util/Validation.hpp"
#include "CombatSync.hpp"
#include "GameState.hpp"
#include "SquadManager.hpp"
#include "SquadUpgrade.hpp"

namespace ME3Coop {

using namespace Sdk;

namespace {
constexpr int kWatchLogCap = 300;
constexpr double kCastCheckMs = 6000.0;     // a cast is over well within this (release ~0.5-1.5 s, end anim after)
constexpr double kImpactCheckMs = 3000.0;
const char* kPowerTypes[] = { "instant", "projectile", "melee", "buff" };   // EPowerType (SFXGame_classes.h)
constexpr uint8_t kPowerTypeProjectile = 1;
constexpr int kCastLogCap = 40;              // sent / played lines, then every 25th
constexpr double kReleaseWaitMs = 5000.0;    // a replay that never releases ends after this
constexpr double kForceReleaseMs = 1500.0;   // v0.18.15 (L8.1): a replay not released by then is released by us
constexpr double kLingerMs = 3000.0;         // after the release: the projectile's flight and the detonation
constexpr bool kLeaveCoverFirst = false;   // v0.18.88: casts from cover play in cover (the restart leaves cover)
constexpr double kFieldLingerMs = 7000.0;    // Singularity / a Stasis bubble: about the field's life
constexpr double kCrustMaxMs = 3000.0;       // a projectile's target crust: when it arrives, at the latest after this

bool IsHench(APawn* pawn) { return pawn && EngineBridge::Get().IsA(pawn, "SFXPawn_Henchman"); }
uint8_t PowerTypeOf(APawn* pawn, UObject* power) {
    return Field<uint8_t>(power, IsHench(pawn) ? PowerAction_HenchmanPowerType : PowerAction_PowerType);
}
std::string PowerNameOf(UObject* power) {
    return power ? EngineBridge::Get().FNameToString(Field<FNameRaw>(power, PowerAction_PowerName)) : std::string();
}
// a power whose field or bubble keeps working after the release, and only for an authority caster (000134)
bool HasField(UObject* power) {
    EngineBridge& eb = EngineBridge::Get();
    return eb.IsA(power, "SFXPowerCustomAction_Singularity") || eb.IsA(power, "SFXPowerCustomAction_Stasis");
}
bool CountLog(int& n) { return ++n <= kCastLogCap || n % 25 == 0; }

int GrenadesOf(UObject* power) {
    EngineBridge& eb = EngineBridge::Get();
    if (!power || !eb.IsA(power, "SFXPowerCustomAction_GrenadeBase")) return -1;
    Parms::GrenadeCount g{};
    return eb.Call(power, "GetGrenadeCount", "SFXPowerCustomAction_GrenadeBase", &g) ? g.ReturnValue : -1;
}

std::string Vec(const FVector& v) {
    char b[64];
    snprintf(b, sizeof(b), "%.0f,%.0f,%.0f", v.X, v.Y, v.Z);
    return b;
}
std::string Num(float f) {
    char b[32];
    snprintf(b, sizeof(b), "%.1f", f);
    return b;
}
}

static const char* BuffEffectClassOf(EngineBridge& eb, UObject* power);   // below (T7.2); the cast watch uses it (22c C2)

PowerCastFx& PowerCastFx::Get() {
    static PowerCastFx instance;
    return instance;
}

void PowerCastFx::Initialize() {
    NetManager::Get().RegisterHandler(PacketType::PowerCastFx, [this](uint8_t, const uint8_t* d, size_t) {
        PowerCastFxPacket p; memcpy(&p, d, sizeof(p));
        if (NetManager::Get().IsClient()) HandleCast(p);
    });
}

void PowerCastFx::Tick() {
    EngineBridge& eb = EngineBridge::Get();
    if (eb.WorldEpoch() != m_epoch) {
        m_epoch = eb.WorldEpoch();
        m_seen.clear();
        m_triggers.clear();
        m_replays.clear();   // those pawns belong to the old world: nothing to put back
        m_deferred.clear();  // v0.18.85
        m_buffs.clear();     // v0.18.6 (T7.2)
        m_detonateMs.clear();
        m_glows.clear();     // v0.18.10 (B1): the old world's client effects went with it
        m_hiddenGlows.clear();
        if (m_check.active) EndCheck("the world changed");
    }
    const double now = EngineBridge::NowMs();
    NetManager& net = NetManager::Get();
    if (net.IsHost()) { HostTick(); HostBuffTick(now); HostPowerWatch(now); }
    else if (!net.IsClient()) HostPowerWatch(now);   // v0.21.38: single player too (the per-world power line only)
    if (!m_deferred.empty()) DeferredTick(now);   // v0.18.85
    if (!m_replays.empty()) ReplayTick(now);
    GlowTick();
    if (m_watchUntilMs > 0) WatchTick(now);
    if (m_check.active) CheckTick(now);
}

void PowerCastFx::OnSessionEnded() {
    EndAllReplays("the session ended");
    StopAllGlows("the session ended");
    m_triggers.clear();
}

// ---------------------------------------------------------------------------------------------------------------
// Host: a party pawn's ReplicatedCustomActionInfo.TriggerCounter moved with custom action 132 = a power cast started
// (or was interrupted). BioCustomAction.Replicate fills it only for a ROLE_Authority caster, which every host pawn is.
// ---------------------------------------------------------------------------------------------------------------
void PowerCastFx::HostTick() {
    EngineBridge& eb = EngineBridge::Get();
    NetManager& net = NetManager::Get();
    // v0.18.15 (WORKLIST_2026-10-25 L8.2; docs/research/ME3_DUMP_FINDINGS_2026-10-25.md §6: the host's Warp was never sent):
    // the counters were cleared whenever sending was off (the world settling, no client), and the first cast after that
    // only set the baseline. They are cleared with the world only (Tick); while sending is off they keep following.
    const bool sending = net.ConnectedClientCount() > 0 && eb.InMission() && eb.WorldSettled() && GameState::Get().Settings().powerSync.load();
    SquadManager& sm = SquadManager::Get();
    if (!sending) {
        if (!eb.InGame()) return;
        for (APawn* pawn : eb.CollectPawns()) {
            if (!eb.IsA(pawn, "BioPawn") || !sm.IsPartyPawn(pawn)) continue;
            const int32_t trigger = *reinterpret_cast<const int32_t*>(reinterpret_cast<const uint8_t*>(pawn) + BioPawn_ReplicatedCustomActionInfo + RCA_TriggerCounter);
            auto it = m_triggers.find(pawn);
            if (it != m_triggers.end() && it->second != trigger && pawn == eb.PlayerPawn() && net.ConnectedClientCount() > 0 && m_skipLogs++ < 30)
                Log("PowerCastFx: our " + eb.NameWithNumber(pawn) + " started an action while casts aren't sent (" +
                    (!eb.InMission() ? "not in a mission" : !eb.WorldSettled() ? "the world is settling" : "power sync off") + ")");
            m_triggers[pawn] = trigger;
        }
        return;
    }
    for (APawn* pawn : eb.CollectPawns()) {
        if (!eb.IsA(pawn, "BioPawn") || !sm.IsPartyPawn(pawn)) continue;
        const uint8_t* rca = reinterpret_cast<const uint8_t*>(pawn) + BioPawn_ReplicatedCustomActionInfo;
        const int32_t trigger = *reinterpret_cast<const int32_t*>(rca + RCA_TriggerCounter);
        auto it = m_triggers.find(pawn);
        if (it == m_triggers.end()) { m_triggers.emplace(pawn, trigger); continue; }   // first sight: baseline
        if (it->second == trigger) continue;
        it->second = trigger;
        // v0.18.15 (WORKLIST_2026-10-25 L8.2: the host's Warp at 00:00 was never sent, no line at all): a skipped action of
        // the host's own Shepard is logged with why (the first 30), to see what such a cast looks like here
        const int32_t action = *reinterpret_cast<const int32_t*>(rca + RCA_CustomActionType);
        const int32_t idx = *reinterpret_cast<const int32_t*>(rca + RCA_PowerCustomActionType);
        auto& list = Field<TArray<UObject*>>(pawn, BioPawn_PowerCustomActions);
        UObject* power = (action == BioPawn_CustomActionPower && list.Data && idx > 0 && idx < list.Count && idx < 256) ? list.Data[idx] : nullptr;
        if (!power || !eb.IsA(power, "SFXPowerCustomAction")) {
            if (pawn == eb.PlayerPawn() && m_skipLogs++ < 30)
                Log("PowerCastFx: our " + eb.NameWithNumber(pawn) + " started custom action " + std::to_string(action) + " (power id " + std::to_string(idx) +
                    ", " + std::to_string(list.Data ? list.Count : 0) + " instanced): not sent (" +
                    (action != BioPawn_CustomActionPower ? "not a power cast" : !power ? "no power object at that id" : std::string("not an SFXPowerCustomAction: ") + eb.Name(eb.ClassOf(power))) + ")");
            continue;
        }
        PowerCastFxPacket p{};
        const SquadmateID id = sm.IdentifySquadmate(pawn);
        p.caster = pawn == eb.PlayerPawn() ? 0 : static_cast<uint8_t>(id);
        if (pawn != eb.PlayerPawn() && id == SquadmateID::None) continue;
        p.cmd = rca[RCA_Cmd] == 2 ? kCastFxInterrupt : kCastFxStart;   // EReplicatedCustomActionCmd: Start 0, Override 1, Interrupt 2
        p.powerID = static_cast<uint8_t>(idx);
        if (PowerTypeOf(pawn, power) == kPowerTypeProjectile) p.flags |= kCastFxProjectile;
        if (eb.IsA(power, "SFXPowerCustomAction_GrenadeBase")) p.flags |= kCastFxGrenade;
        const FVector aim = Field<FVector>(power, PowerAction_LocationToAimAt);
        p.aimX = aim.X; p.aimY = aim.Y; p.aimZ = aim.Z;
        AActor* target = Field<AActor*>(power, PowerAction_TargetToAimAt);
        if (target && eb.IsLiveObject(target) && eb.IsA(target, "BioPawn")) p.targetNetID = CombatSync::Get().NetIdOf(static_cast<APawn*>(target));
        const std::string name = PowerNameOf(power);
        CopyToField(p.powerName, name);
        // the player whose own squadmate cast played it already (the host's copy is re-casting it)
        uint8_t except = kSlotNone;
        for (uint8_t s = 1; s < kMaxPlayers; ++s)
            if (p.caster != 0 && sm.ClaimOf(s) == id) except = s;
        net.Broadcast(CH_COMBAT, p, true, except);
        ++m_sent;
        if (BuffEffectClassOf(eb, power) && m_buffChecks.size() < 8) m_buffChecks.push_back(BuffCheck{ pawn, name, EngineBridge::NowMs() + 1500.0 });   // 22c C2
        // v0.18.10 (B1): Tech Armor cast while its armour is on detonates it (SFXPowerCustomAction_TechArmor.OnImpact)
        if (eb.IsA(power, "SFXPowerCustomAction_TechArmor") && m_buffs[pawn] == name) m_detonateMs[pawn] = EngineBridge::NowMs();
        if (CountLog(m_sentLogs))
            Log("PowerCastFx: sent " + eb.NameWithNumber(pawn) + " " + (p.cmd == kCastFxInterrupt ? "interrupts " : "casts ") + name + " #" +
                std::to_string(idx) + " at " + Vec(aim) + (target ? " (" + eb.NameWithNumber(target) + ", id " + std::to_string(p.targetNetID) + ")" : std::string()) +
                ((p.flags & kCastFxProjectile) ? ", projectile" : "") + ((p.flags & kCastFxGrenade) ? ", grenade" : "") +
                (except != kSlotNone ? " (not to Player " + std::to_string(except + 1) + ", its own squadmate)" : std::string()) +
                " [" + std::to_string(m_sent) + " sent]");
    }
}

// v0.21.20 (ME3 demo 30 Nov, item 5): Shepard's powers as the game judges them (SFXPowerManager's list: enabled flag, own
// cooldown, CanUsePower with no target), the shared and forced cooldowns and the current custom action
std::string PowerCastFx::HostPowerState(APawn* me, int* usable, bool ask) const {
    EngineBridge& eb = EngineBridge::Get();
    int ok = 0;
    std::string line;
    UObject* pm = Field<UObject*>(me, BioPawn_PowerManager);
    if (!pm || !eb.IsLiveObject(pm)) { if (usable) *usable = -1; return "no power manager"; }
    Parms::GetSharedCooldown sc{};
    Parms::IsInForcedCooldown fc{};
    const bool okS = ask && eb.Call(pm, "GetSharedCooldown", "SFXPowerManager", &sc);
    const bool okF = ask && eb.Call(pm, "IsInForcedCooldown", "SFXPowerManager", &fc);
    char head[240];
    // v0.21.38 (user 8 Dec, Ryzenberg: every power NO with enabled yes / cooldown 0.0): SFXPowerCustomAction.CanUsePower
    // (E:\ME LE 3 DUMP\SFXGame.txt #41330) also refuses for Rank < 1, any cooldown > 0 in a standalone world, and takes the AI
    // branch when m_oPawn isn't a player or henchman pawn: so rank, the exact cooldown, m_oPawn and the roles are logged too
    snprintf(head, sizeof(head), "custom action %d, game mode %d, shared cooldown %s, forced cooldown %s, talent points %d, role %u/%u, power manager %s;",
             Field<int32_t>(me, BioPawn_CurrentCustomAction), eb.CurrentGameMode(), okS ? std::to_string(sc.ReturnValue).c_str() : "?",
             okF ? (fc.ReturnValue ? "YES" : "no") : "?", Field<int32_t>(me, BioPawn_TalentPoints),
             static_cast<unsigned>(Field<uint8_t>(me, Actor_Role)), static_cast<unsigned>(Field<uint8_t>(me, Actor_RemoteRole)), eb.NameWithNumber(pm).c_str());
    line = head;
    auto& powers = Field<TArray<UObject*>>(pm, PowerManager_Powers);
    int n = 0;
    for (int i = 0; powers.Data && i < std::min(powers.Count, 32); ++i) {
        UObject* pw = powers.Data[i];
        if (!pw || !eb.IsLiveObject(pw) || !eb.IsA(pw, "SFXPowerCustomAction")) continue;
        const uint32_t fl = Field<uint32_t>(pw, PowerAction_bEnabledFlags);
        Parms::CanUsePower cu{ nullptr, 0u };
        const bool okC = ask && eb.Call(pw, "CanUsePower", "SFXPowerCustomAction", &cu);
        if (okC && cu.ReturnValue) ++ok;
        UObject* owner = Field<UObject*>(pw, CustomAction_Pawn);
        const std::string ownerText = owner == me ? std::string("ours") : owner ? (eb.IsLiveObject(owner) ? eb.NameWithNumber(owner) : std::string("dead object")) : std::string("None");
        char buf[300];
        snprintf(buf, sizeof(buf), " [%s (%s): rank %.2f, enabled %s, cooldown %.3f, pawn %s, CanUsePower %s]", PowerNameOf(pw).c_str(), eb.Name(eb.ClassOf(pw)),
                 Field<float>(pw, PowerAction_Rank), (fl & 1u) ? "yes" : "NO", Field<float>(pw, PowerAction_CurrentCooldownTime), ownerText.c_str(),
                 okC ? (cu.ReturnValue ? "yes" : "NO") : "?");
        line += buf;
        if (++n >= 12) break;
    }
    if (!n) line += " no powers in the power manager";
    if (usable) *usable = n ? ok : -1;
    return line;
}

void PowerCastFx::HostPowerWatch(double now) {
    EngineBridge& eb = EngineBridge::Get();
    // v0.21.38: once per world, the first time the hosting player is in game mode 0 in a mission, with or without clients
    // (so a log shows whether the powers were already refused before anyone joined)
    if (m_powerLoadLogs < 40 && m_powerLoadEpoch != eb.WorldEpoch() && eb.InMission() && eb.WorldSettled() && eb.CurrentGameMode() == 0) {
        APawn* me = eb.PlayerPawn();
        if (me && eb.IsLiveObject(me) && eb.IsA(me, "BioPawn") && !eb.IsDownOrDead(me)) {
            m_powerLoadEpoch = eb.WorldEpoch();
            ++m_powerLoadLogs;
            const std::string state = HostPowerState(me, nullptr, false);   // v0.21.286 (E466-2): only read; asking the game this soon crashed
            Log("PowerCastFx: the host's powers in " + eb.MapName() + " (not asked whether usable, " +
                std::to_string(NetManager::Get().ConnectedClientCount()) + " client(s)): " + eb.NameWithNumber(me) + ": " + state);
        }
    }
    if (m_powerLogs >= 20) return;
    // v0.21.286 (E466-2, RUNT2 000466: a host's crash as its load settled, inside our CanUsePower): nothing is asked in a world's first 15 s
    if (!eb.InMission() || !eb.WorldSettled()) m_powerSettledMs = 0;
    else if (m_powerSettledMs <= 0 || m_powerSettledEpoch != eb.WorldEpoch()) { m_powerSettledEpoch = eb.WorldEpoch(); m_powerSettledMs = now; }
    if (NetManager::Get().ConnectedClientCount() == 0 || m_powerSettledMs <= 0 || now - m_powerSettledMs < 15000.0) { m_powerNoneSinceMs = 0; m_wheelCheckAtMs = 0; m_lastMode = -1; return; }
    APawn* me = eb.PlayerPawn();
    if (!me || !eb.IsLiveObject(me) || !eb.IsA(me, "BioPawn") || eb.IsDownOrDead(me)) { m_powerNoneSinceMs = 0; return; }
    const int32_t trigger = Field<int32_t>(reinterpret_cast<const uint8_t*>(me) + BioPawn_ReplicatedCustomActionInfo, RCA_TriggerCounter);
    // the power wheel closed: a cast should start within 1.5 s (a press that only looked is fine: logged anyway).
    // v0.21.38: the PC wheel is GameMode_Command (5), the pad's GameMode_PowerWheel (3) (SFXGame.txt #8543 EGameModes); this
    // check watched only 3, so it never fired for the PC wheel
    const int mode = eb.CurrentGameMode();
    const bool wasWheel = m_lastMode == 3 || m_lastMode == 5, isWheel = mode == 3 || mode == 5;
    // v0.21.47 (me3-qa 002076: "the host's power wheel closed and no action started" 1.8 s after its Throw went out): the cast can
    // start while the wheel is still up, so the count to beat is the one at the wheel's opening (the closing one if we missed it)
    if (!wasWheel && isWheel) { m_wheelTrigger = trigger; m_wheelOpenSeen = true; }
    if (wasWheel && !isWheel) { m_wheelCheckAtMs = now + 1500.0; if (!m_wheelOpenSeen) m_wheelTrigger = trigger; m_wheelOpenSeen = false; }
    m_lastMode = mode;
    if (m_wheelCheckAtMs > 0 && now >= m_wheelCheckAtMs) {
        m_wheelCheckAtMs = 0;
        if (trigger == m_wheelTrigger) {
            ++m_powerLogs;
            Log("PowerCastFx: the host's power wheel closed and no action started on " + eb.NameWithNumber(me) + " within 1.5 s: " + HostPowerState(me, nullptr));
        }
    }
    if (now < m_powerNextMs) return;
    m_powerNextMs = now + 2000.0;
    if (mode != 0) { m_powerNoneSinceMs = 0; return; }   // a scene, a screen, a wheel: the game refuses powers there anyway
    int usable = 0;
    const std::string state = HostPowerState(me, &usable);
    if (usable != 0) {
        if (m_powerNoneLogged && usable > 0) { ++m_powerLogs; Log("PowerCastFx: the host's powers are usable again (" + std::to_string(usable) + ")"); }
        m_powerNoneSinceMs = 0;
        m_powerNoneLogged = false;
        return;
    }
    if (m_powerNoneSinceMs <= 0) { m_powerNoneSinceMs = now; return; }
    if (now - m_powerNoneSinceMs < 20000.0 || m_powerNoneLogged) return;
    m_powerNoneLogged = true;
    ++m_powerLogs;
    Log("PowerCastFx: every power of the host's " + eb.NameWithNumber(me) + " refused for 20 s outside scenes and screens: " + state);
}

// ---------------------------------------------------------------------------------------------------------------
// Client: play a host cast on our copy of the caster, as a simulated proxy.
// ---------------------------------------------------------------------------------------------------------------
void PowerCastFx::HandleCast(const PowerCastFxPacket& p) {
    EngineBridge& eb = EngineBridge::Get();
    if (!GameState::Get().Settings().powerCastFx.load()) return;
    SquadManager& sm = SquadManager::Get();
    const std::string name = SafeString(p.powerName);
    // H3.1 (WORKLIST_2026-10-22b): the "unplayed Throw" of 000189 came while this client was reloading the host's
    // QuickSave (16:42:54-16:43:06); say so instead of dropping it silently.
    if (!eb.InGame() || !eb.WorldSettled()) {
        if (CountLog(m_playedLogs)) Log("PowerCastFx: host cast " + name + " not played: our world is still loading");
        return;
    }
    APawn* pawn = nullptr;
    if (p.caster == 0) pawn = sm.PawnForSlot(0);
    else if (GetSquadmateInfo(static_cast<SquadmateID>(p.caster))) pawn = sm.FindCompanion(static_cast<SquadmateID>(p.caster));
    if (!pawn || !eb.IsA(pawn, "BioPawn") || eb.IsPendingKill(pawn)) {
        if (CountLog(m_playedLogs)) Log("PowerCastFx: host cast " + name + " by caster " + std::to_string(p.caster) + " not played (no copy of it here)");
        return;
    }
    // v0.18.13 (J2): our own squadmate's buff too (HandleBuff draws it only where our game draws no shell)
    if ((p.cmd == kCastFxBuffOn || p.cmd == kCastFxBuffOff) && pawn != eb.PlayerPawn()) { HandleBuff(pawn, p, name); return; }   // v0.18.6 (T7.2)
    if (pawn == sm.PossessedPawn() || pawn == eb.PlayerPawn()) return;   // ours: we played our own cast
    if (p.cmd == kCastFxInterrupt) {
        if (Field<int32_t>(pawn, BioPawn_CurrentCustomAction) == BioPawn_CustomActionPower) {
            Parms::GetCurrentCustomAction g{};
            if (eb.Call(pawn, "GetCurrentCustomAction", "BioPawn", &g) && g.ReturnValue && g.pAction && PowerNameOf(static_cast<UObject*>(g.pAction)) == name)
            {
                uint32_t none[2] = { 0u, 0u };
                eb.Call(static_cast<UObject*>(g.pAction), "InterruptThisCustomAction", "BioCustomAction", none);
            }
        }
        return;
    }
    // the copy's own power of that name (the index can differ between machines)
    UObject* power = SquadUpgrade::Get().FindPower(pawn, name);
    if (!power || !eb.IsA(power, "SFXPowerCustomAction")) {
        if (CountLog(m_playedLogs)) Log("PowerCastFx: host cast " + name + " not played: " + eb.NameWithNumber(pawn) + " has no such power here");
        return;
    }
    // v0.18.85 (QA 000905): out of cover first, then the cast (DeferredTick); started in the same tick it never ran.
    // v0.18.88 (QA 000911: four Throws, the two from cover failed and both open ones played; out of cover and standing, the cast
    // still ended inside its start): a copy in cover casts in cover, the game's way (SFXPowerCustomAction.StartCustomAction leans
    // it out, ChangeCoverAction, and waits for the lean). v0.18.15 had taken it out of cover because it "never leaned", but then
    // PuppetFx reset its cover action every tick; that waits while a cast replays (v0.18.84). The leave-cover path stays as the
    // restart when the cast ends at once.
    const bool castInCover = Field<UObject*>(pawn, BioPawn_CurrentLink) != nullptr;
    if (kLeaveCoverFirst && !m_noDefer && castInCover) {
        for (size_t i = 0; i < m_deferred.size(); ++i) if (m_deferred[i].pawn == pawn) { m_deferred.erase(m_deferred.begin() + i); break; }
        eb.Call(pawn, "LeaveCover", "BioPawn", nullptr);
        // v0.18.87 (QA 000909: out of cover in 0 ms, the cast still ended at once with custom action 0): LeaveCover only asks to
        // stand (ShouldCrouch(FALSE)); StartCastAnimations ends the action when its body stance won't play, and a copy still
        // crouched from cover has none for a standing cast. It stands at once, and the cast waits until it has
        Parms::BoolParm up{ 0u };
        eb.Call(pawn, "SetCrouchStateInstantly", "BioPawn", &up);
        m_deferred.push_back(Deferred{ p, pawn, EngineBridge::NowMs(), eb.WorldEpoch() });
        if (CountLog(m_playedLogs)) Log("PowerCastFx: " + name + " on " + eb.NameWithNumber(pawn) + ": in cover; it leaves cover first, the cast follows");
        return;
    }
    const int idx = Field<int32_t>(power, PowerAction_PowerCustomActionID);
    // one replay per pawn: a new cast takes over (its role stays a simulated proxy; the original role is kept)
    uint8_t oldRole = Field<uint8_t>(pawn, Actor_Role);
    for (size_t i = 0; i < m_replays.size(); ++i)
        if (m_replays[i].pawn == pawn) { oldRole = m_replays[i].oldRole; m_replays.erase(m_replays.begin() + i); break; }
    Replay r;
    r.pawn = pawn; r.power = power; r.oldRole = oldRole;
    r.cooldown = Field<float>(power, PowerAction_CurrentCooldownTime);
    if (eb.IsA(power, "SFXPowerCustomAction_GrenadeBase")) {
        Parms::GrenadeCount g{};
        if (eb.Call(power, "GetGrenadeCount", "SFXPowerCustomAction_GrenadeBase", &g)) r.grenades = g.ReturnValue;
    }
    r.projectile = (p.flags & kCastFxProjectile) != 0 && PowerTypeOf(pawn, power) == kPowerTypeProjectile;
    r.targetNetID = p.targetNetID;
    r.startMs = EngineBridge::NowMs();
    r.name = name;
    Field<uint8_t>(pawn, Actor_Role) = kRoleSimulatedProxy;
    // v0.18.15 (L8.1; docs/research/ME3_DUMP_FINDINGS_2026-10-25.md §6): SFXPowerCustomAction.StartCustomAction waits for a
    // lean-out when the caster is in cover (LeanOutToCast, true by default), which a copy never makes: it casts standing
    // (PuppetFx puts it back in cover after)
    if (castInCover && CountLog(m_playedLogs))
        Log("PowerCastFx: " + name + " on " + eb.NameWithNumber(pawn) + ": in cover (type " + std::to_string(Field<uint8_t>(pawn, BioPawn_CoverType)) +
            ", action " + std::to_string(Field<uint8_t>(pawn, BioPawn_CoverAction)) + "); cast in cover (the game's lean-out)");
    // Target None: no OnCastAt (a Kismet event of the client's own) on the target; the location aims the cast.
    Parms::StartPowerCustomAction s{ idx, nullptr, { p.aimX, p.aimY, p.aimZ }, 1u, 0u };
    eb.Call(pawn, "StartPowerCustomAction", "BioPawn", &s);
    ++m_played;
    if (!s.ReturnValue) {
        Field<uint8_t>(pawn, Actor_Role) = oldRole;
        if (CountLog(m_playedLogs)) Log("PowerCastFx: host cast " + name + " on " + eb.NameWithNumber(pawn) + " refused by the game (busy?)");
        return;
    }
    r.idx = idx; r.aim[0] = p.aimX; r.aim[1] = p.aimY; r.aim[2] = p.aimZ;   // v0.18.86
    r.fromCover = castInCover || m_noDefer;
    m_replays.push_back(r);
    // v0.18.15 (L8.4): whose cast it is (a co-op player's squadmate cast comes through the host too)
    std::string whose = "the host's";
    if (p.caster != 0)
        for (uint8_t s = 1; s < kMaxPlayers; ++s)
            if (sm.ClaimOf(s) == static_cast<SquadmateID>(p.caster)) whose = "Player " + std::to_string(s + 1) + "'s";
    if (whose == "the host's" && p.caster != 0) whose = "the host's squadmate's";
    if (CountLog(m_playedLogs))
        Log("PowerCastFx: playing " + whose + " " + name + " on " + eb.NameWithNumber(pawn) + (r.projectile ? " (with its projectile)" : "") +
            (p.targetNetID ? ", target id " + std::to_string(p.targetNetID) : std::string()) + " [" + std::to_string(m_played) + " played]");
}

// ---------------------------------------------------------------------------------------------------------------
// v0.18.6 (WORKLIST_2026-10-21 T7.2): buff powers. Their armour is a game effect on the caster (SFXGameEffect_PowerArmor
// for Tech Armor, SFXGameEffect_DefensiveArmor for Barrier / Fortification) whose client effect is the glow; the game's
// own multiplayer path (ClientDoPowerSubsequentImpact with impact count -1) puts it on a copy. The host polls each party
// pawn twice a second and sends on / off when it changes (and every 5 s while on, for late joiners).
// ---------------------------------------------------------------------------------------------------------------
static UObject* EffectManagerOf(EngineBridge& eb, APawn* pawn) {
    auto& mods = Field<TArray<UObject*>>(pawn, Actor_Modules);
    for (int i = 0; mods.Data && i < std::min(mods.Count, 32); ++i)
        if (mods.Data[i] && eb.IsLiveObject(mods.Data[i]) && eb.IsA(mods.Data[i], "SFXModule_GameEffectManager")) return mods.Data[i];
    return nullptr;
}

// v0.18.13 (WORKLIST_2026-10-24 J2): by the class names up the chain, not IsA by a looked-up class pointer: no co-op
// player's Barrier was ever recognised, and every seek-free power package carries its own copy of these classes
static bool ClassChainNamed(EngineBridge& eb, const UObject* obj, const char* className) {
    if (!obj || !eb.IsLiveObject(obj)) return false;
    int depth = 0;
    for (const UClass* c = eb.ClassOf(obj); eb.IsLiveClass(c) && depth < 64; c = Field<UClass*>(c, Field_SuperField), ++depth)
        if (strcmp(eb.Name(c), className) == 0) return true;
    return false;
}

static const char* BuffEffectClassOf(EngineBridge& eb, UObject* power) {
    if (ClassChainNamed(eb, power, "SFXPowerCustomAction_TechArmor")) return "SFXGameEffect_PowerArmor";
    if (ClassChainNamed(eb, power, "SFXPowerCustomAction_DefensiveShield")) return "SFXGameEffect_DefensiveArmor";
    return nullptr;
}

// v0.18.13 (J2, 000252/000257: after a co-op player's Barrier the host's Kaidan had [SFXGameEffect_DamageTakenBonus,
// ..._PowerCooldownBonus] and no glow on any screen): DefensiveShield.ApplyArmor makes its armour with
// CreateEffect(SFXGameEffect_DefensiveArmor, the power's Name, ...) and draws the shell only if that cast to
// SFXGameEffect_DefensiveArmor works; on a henchman the effect came out as its parent class, SFXGameEffect_DamageTakenBonus,
// so nothing drew it. The armour is recognised by the power that made it (the effect's category is the power's Name)
// with a damage-taken class; the cooldown bonus has the same category but is a PowerBonus.
static bool IsArmourOfPower(EngineBridge& eb, UObject* effect, UObject* power) {
    if (!effect || !power || !eb.IsLiveObject(effect)) return false;
    const FNameRaw cat = Field<FNameRaw>(effect, GameEffect_Category);
    const FNameRaw pn = Field<FNameRaw>(power, Object_Name);
    if (cat.Index != pn.Index || cat.Number != pn.Number) return false;
    return ClassChainNamed(eb, effect, "SFXGameEffect_DamageTakenBonus") || ClassChainNamed(eb, effect, "SFXGameEffect_PowerArmor");
}

// the game draws the shell itself: an armour effect of the classes whose TurnVFXOn does it
static bool GameDrawsShell(EngineBridge& eb, UObject* mgr) {
    if (!mgr || !eb.IsLiveObject(mgr)) return false;
    auto& effects = Field<TArray<UObject*>>(mgr, GameEffectManager_GameEffects);
    for (int k = 0; effects.Data && k < std::min(effects.Count, 64); ++k)
        if (ClassChainNamed(eb, effects.Data[k], "SFXGameEffect_DefensiveArmor") || ClassChainNamed(eb, effects.Data[k], "SFXGameEffect_PowerArmor"))
            return true;
    return false;
}

// v0.18.8b (WORKLIST_2026-10-22c C2: the host's Tech Armor cast went out, but no "armour is on" ever followed): the
// effect by class or, failing that, by a class name containing the effect's name (a subclass the IsA by name misses)
static bool IsBuffEffect(EngineBridge& eb, UObject* effect, const char* effCls) {
    if (!effect || !eb.IsLiveObject(effect)) return false;
    if (eb.IsA(effect, effCls)) return true;
    for (const UClass* c = eb.ClassOf(effect); eb.IsLiveClass(c); c = Field<UClass*>(c, Field_SuperField))
        if (strstr(eb.Name(c), effCls + 13)) return true;   // past "SFXGameEffect"
    return false;
}

// The armour is "on" when the power's own saved state says so (ApplyTechArmor / ApplyArmor set 1, the detonation /
// RemoveArmor 0) or an effect of the armour class is on the caster.
// v0.18.11 (WORKLIST_2026-10-23b F2): v0.18.10 also took any effect of the power's category, because 000216 (castsim, which
// never switches the armour on) showed none; a real cast does make SFXGameEffect_PowerArmor (000235), and the category
// alone also matches the power's cooldown bonus (an SFXGameEffect_PowerBonus), so that fallback is gone.
static bool BuffIsOn(EngineBridge& eb, UObject* power, UObject* mgr, const char* effCls) {
    Parms::GetSaveGamePowerState st{};
    if (eb.Call(power, "GetSaveGamePowerState", "SFXPowerCustomAction", &st) && st.ReturnValue > 0) return true;
    auto& effects = Field<TArray<UObject*>>(mgr, GameEffectManager_GameEffects);
    for (int k = 0; effects.Data && k < std::min(effects.Count, 64); ++k)
        if (IsBuffEffect(eb, effects.Data[k], effCls) || IsArmourOfPower(eb, effects.Data[k], power)) return true;   // v0.18.13 (J2)
    return false;
}

// v0.18.8b (22c C2): 1.5 s after a buff cast was sent, what the caster's game effects are and whether ours saw the armour
void PowerCastFx::BuffCheckTick(double now) {
    if (m_buffChecks.empty()) return;
    EngineBridge& eb = EngineBridge::Get();
    std::vector<BuffCheck> keep;
    for (const BuffCheck& c : m_buffChecks) {
        if (now < c.atMs) { keep.push_back(c); continue; }
        if (!c.pawn || !eb.IsLiveObject(c.pawn)) continue;
        UObject* mgr = EffectManagerOf(eb, c.pawn);
        std::string list;
        if (mgr) {
            auto& effects = Field<TArray<UObject*>>(mgr, GameEffectManager_GameEffects);
            // v0.18.13 (J2): each effect with its category (a buff's armour has the power's Name)
            for (int k = 0; effects.Data && k < std::min(effects.Count, 32); ++k)
                if (effects.Data[k] && eb.IsLiveObject(effects.Data[k]))
                    list += (list.empty() ? "" : ", ") + std::string(eb.Name(eb.ClassOf(effects.Data[k]))) + "(" +
                            eb.FNameToString(Field<FNameRaw>(effects.Data[k], GameEffect_Category)) + ")";
        }
        // v0.18.13 (J2): the buff powers this pawn has, as the watch sees them: saved state (1 = ApplyArmor ran) and armour
        std::string buffs;
        UObject* pm = Field<UObject*>(c.pawn, BioPawn_PowerManager);
        if (pm && eb.IsLiveObject(pm)) {
            auto& powers = Field<TArray<UObject*>>(pm, PowerManager_Powers);
            for (int i = 0; powers.Data && i < std::min(powers.Count, 64); ++i) {
                UObject* pw = powers.Data[i];
                const char* effCls = pw && eb.IsLiveObject(pw) ? BuffEffectClassOf(eb, pw) : nullptr;
                if (!effCls) continue;
                Parms::GetSaveGamePowerState st{};
                const bool got = eb.Call(pw, "GetSaveGamePowerState", "SFXPowerCustomAction", &st);
                buffs += (buffs.empty() ? "" : ", ") + eb.NameWithNumber(pw) + " state " + (got ? std::to_string(st.ReturnValue) : std::string("?")) +
                         (mgr && BuffIsOn(eb, pw, mgr, effCls) ? " on" : " off");
            }
        }
        auto it = m_buffs.find(c.pawn);
        Log("PowerCastFx: after " + eb.NameWithNumber(c.pawn) + "'s " + c.power + ": " + (mgr ? "game effects [" + (list.empty() ? std::string("none") : list) + "]"
                                                                                               : std::string("no SFXModule_GameEffectManager in its modules")) +
            "; buff powers [" + (buffs.empty() ? std::string("none recognised") : buffs) + "]" +
            (mgr ? std::string("; the game draws a shell: ") + (GameDrawsShell(eb, mgr) ? "yes" : "no") : std::string()) +
            "; armour seen: " + (it != m_buffs.end() && !it->second.empty() ? it->second : std::string("no")) +
            (InMissionForBuffs() ? "" : " (not in a mission: the buff watch is off)"));
    }
    m_buffChecks.swap(keep);
}

bool PowerCastFx::InMissionForBuffs() { return EngineBridge::Get().InMission(); }

// v0.21.167 (E3964-1, me3-qa 003964: the host's own Tech Armor shell, drawn by us, showed in the container-fall scene; the client's,
// drawn by its game, did not): the game takes that shell off in cutscenes and conversations (SFXGameEffect_PowerArmor.OnUpdate:
// GameModeManager2.IsActive(8) or (7)), so ours goes too and comes back after. Tech Armor only.
static bool SceneHidesGlow(const std::string& power) {
    if (power != "TechArmor") return false;
    const int mode = EngineBridge::Get().CurrentGameMode();
    return mode == 7 || mode == 8;
}

void PowerCastFx::HostBuffTick(double now) {
    BuffCheckTick(now);
    EngineBridge& eb = EngineBridge::Get();
    NetManager& net = NetManager::Get();
    if (now < m_nextBuffMs || net.ConnectedClientCount() == 0 || !eb.InMission() || !eb.WorldSettled()) return;
    m_nextBuffMs = now + 500.0;
    const bool resend = now - m_buffResendMs > 5000.0;
    if (resend) m_buffResendMs = now;
    SquadManager& sm = SquadManager::Get();
    for (APawn* pawn : eb.CollectPawns()) {
        if (!eb.IsA(pawn, "BioPawn") || !sm.IsPartyPawn(pawn)) continue;
        const SquadmateID id = sm.IdentifySquadmate(pawn);
        if (pawn != eb.PlayerPawn() && id == SquadmateID::None) continue;
        UObject* mgr = EffectManagerOf(eb, pawn);
        if (!mgr) continue;
        std::string on;                                   // the buff power whose armour is on now
        UObject* onPower = nullptr;
        // v0.18.11 (WORKLIST_2026-10-23b F2): the power manager's list, not PowerCustomActions: that one is indexed by
        // power id, and the old 32-entry cap never reached Tech Armor (id 38), so a real cast was never seen
        UObject* pm = Field<UObject*>(pawn, BioPawn_PowerManager);
        if (!pm || !eb.IsLiveObject(pm)) continue;
        auto& powers = Field<TArray<UObject*>>(pm, PowerManager_Powers);
        for (int i = 0; powers.Data && i < std::min(powers.Count, 64) && on.empty(); ++i) {
            UObject* pw = powers.Data[i];
            const char* effCls = pw && eb.IsLiveObject(pw) ? BuffEffectClassOf(eb, pw) : nullptr;
            if (effCls && BuffIsOn(eb, pw, mgr, effCls)) { on = PowerNameOf(pw); onPower = pw; }
        }
        std::string& was = m_buffs[pawn];
        if (on == was && !(resend && !on.empty())) continue;
        const bool changed = on != was;
        PowerCastFxPacket p{};
        p.caster = pawn == eb.PlayerPawn() ? 0 : static_cast<uint8_t>(id);
        p.cmd = on.empty() ? kCastFxBuffOff : kCastFxBuffOn;
        CopyToField(p.powerName, on.empty() ? was : on);
        auto det = m_detonateMs.find(pawn);               // B1: off within 2 s of a Tech Armor cast = a detonation
        if (on.empty() && det != m_detonateMs.end() && now - det->second < 2000.0) p.flags |= kCastFxDetonate;
        if (on.empty() && det != m_detonateMs.end()) m_detonateMs.erase(det);
        // v0.18.13 (J2): to every client, its own player too: a squadmate's Barrier makes an armour no game draws (see
        // IsArmourOfPower), and each screen skips its shell where its game draws one itself (GameDrawsShell)
        net.Broadcast(CH_COMBAT, p, true, kSlotNone);
        // the host's own screen: the same shell where the game draws none
        std::string here;
        auto glow = m_glows.find(pawn);
        if (on.empty()) m_hiddenGlows.erase(pawn);        // v0.21.167: the armour ended while its shell was off
        if (!on.empty() && !GameDrawsShell(eb, mgr) && (glow == m_glows.end() || glow->second.power != on) && SceneHidesGlow(on))
            m_hiddenGlows[pawn] = HiddenGlow{ onPower, on };   // v0.21.167: GlowTick shows it after the scene
        else if (!on.empty() && !GameDrawsShell(eb, mgr) && (glow == m_glows.end() || glow->second.power != on)) {
            if (glow != m_glows.end()) StopGlow(pawn, "another buff");
            here = ShowGlow(pawn, onPower, on) ? "; drawn here" : "; drawing it here FAILED";
        }
        else if (on.empty() && m_glows.count(pawn)) { StopGlow(pawn, (p.flags & kCastFxDetonate) ? "detonated" : "the armour ended"); here = "; ours here off"; }
        if (changed && CountLog(m_buffLogs))
            Log("PowerCastFx: " + eb.NameWithNumber(pawn) + "'s " + SafeString(p.powerName) + " armour is " +
                (on.empty() ? ((p.flags & kCastFxDetonate) ? "off (detonated)" : "off") : "on") + "; told the clients" + here);
        was = on;
    }
}

// v0.18.10 (WORKLIST_2026-10-23 B1): the shell is drawn as the armour effect draws it (SFXGameEffect_PowerArmor.TurnVFXOn /
// SFXGameEffect_DefensiveArmor.TurnVFXOn: RvrClientEffectManager.StartOnTarget(template, CETarget{Instigator = the pawn},
// the pawn)), with the template read from our copy's own power. No game effect is made on the copy: the game's -1 path
// (ApplyTechArmor) adds bonuses to it and makes no armour when the power's DamageReduction is 0, and its end would
// detonate (Tech Armor's OnShieldDestroyed hurts what is near). A detonation plays only the burst.
static UObject* BuffClientEffects() {
    EngineBridge& eb = EngineBridge::Get();
    UObject* cdo = eb.FindDefaultObject(eb.FindClass("RvrClientEffectManager"));
    Parms::GetClientEffectManager g{};
    return cdo && eb.Call(cdo, "GetClientEffectManager", "RvrClientEffectManager", &g) ? static_cast<UObject*>(g.ReturnValue) : nullptr;
}

static UObject* ObjectProp(EngineBridge& eb, UObject* obj, const char* prop) {
    if (!obj) return nullptr;
    const int32_t off = eb.PropertyOffset(eb.ClassOf(obj), prop);
    UObject* v = off > 0 ? Field<UObject*>(obj, static_cast<size_t>(off)) : nullptr;
    return v && eb.IsLiveObject(v) ? v : nullptr;
}

static UObject* ShellTemplateOf(EngineBridge& eb, APawn* pawn, UObject* power) {
    if (ClassChainNamed(eb, power, "SFXPowerCustomAction_TechArmor"))
        return ObjectProp(eb, power, (Field<uint32_t>(pawn, Pawn_Flags578) & Pawn_bIsFemale) ? "CE_ShieldFemaleTemplate" : "CE_ShieldMaleTemplate");
    return ObjectProp(eb, power, "CE_ArmorCrustTemplate");   // Barrier / Fortification (DefensiveShield)
}

void PowerCastFx::StopGlow(APawn* pawn, const char* why) {
    auto it = m_glows.find(pawn);
    if (it == m_glows.end()) return;
    Glow g = it->second;
    m_glows.erase(it);
    EngineBridge& eb = EngineBridge::Get();
    UObject* mgr = BuffClientEffects();
    bool ok = false;
    if (mgr && eb.IsLiveObject(g.templ)) {
        Parms::ClientEffectStop s{};
        s.pEffect = g.templ;
        memcpy(s.Id, g.guid, sizeof(s.Id));
        s.bAllowCooldown = 1u;
        s.pOwner = eb.IsLiveObject(pawn) ? pawn : nullptr;
        ok = eb.Call(mgr, "Stop", "RvrClientEffectManager", &s);
    }
    if (CountLog(m_playedLogs))
        Log("PowerCastFx: " + g.power + " glow off on " + (eb.IsLiveObject(pawn) ? eb.NameWithNumber(pawn) : std::string("a gone pawn")) + " (" + why + ")" +
            (ok ? "" : ": Stop FAILED"));
}

void PowerCastFx::StopAllGlows(const char* why) {
    m_hiddenGlows.clear();
    while (!m_glows.empty()) StopGlow(m_glows.begin()->first, why);
}

// pawns that went down or away lose their glow (the host's "off" may come later or never)
void PowerCastFx::GlowTick() {
    EngineBridge& eb = EngineBridge::Get();
    // v0.21.31 (me3-qa 001934, V2120-3 reproduced: the client's container-fall scene hid its copy of the host's Shepard, and the
    // Tech Armor shell stood there empty): that shell was the client game's OWN armour effect (from its save) on the copy, which
    // v0.21.20's hiding of the shells we draw never touched. On another player's body that is hidden (never our own pawn), the
    // game's armour effect comes off, quietly (no detonation). The host decides that body's armour: its resend (every 5 s)
    // draws our own shell again once the body shows (HandleBuff; GameDrawsShell is false then).
    if (EngineBridge::NowMs() >= m_copyArmourCheckMs) {
        m_copyArmourCheckMs = EngineBridge::NowMs() + 250.0;
        NetManager& net = NetManager::Get();
        SquadManager& sm = SquadManager::Get();
        for (uint8_t s = 0; net.IsActive() && s < kMaxPlayers; ++s) {
            if (s == net.MySlot()) continue;
            APawn* body = sm.PawnForSlot(s);
            if (!body || body == sm.PossessedPawn() || body == eb.PlayerPawn() || !eb.IsLiveObject(body) || eb.IsPendingKill(body)) continue;
            if (!(Field<uint32_t>(body, Actor_Flags25C) & Actor_bHidden)) continue;
            UObject* mgr = EffectManagerOf(eb, body);
            if (!GameDrawsShell(eb, mgr)) continue;
            int removed = 0;
            for (const char* c : { "SFXGameEffect_PowerArmor", "SFXGameEffect_DefensiveArmor" }) {
                UClass* cls = eb.FindClass(c);
                if (!cls) continue;
                Parms::ObjectParm r{ cls };
                if (eb.Call(mgr, "RemoveEffectsByType", "SFXModule_GameEffectManager", &r)) ++removed;
            }
            Log("PowerCastFx: " + eb.NameWithNumber(body) + " (Player " + std::to_string(s + 1) + "'s body here) is hidden with our game's own armour shell on;"
                " the effect removed quietly (" + std::to_string(removed) + " class(es)); the host's armour state draws it again when shown");
            // v0.21.46 (automation item 5): the v0.21.31 fix holds: a hidden body cleaned at the last check (250 ms ago) has no
            // shell of our game's own again (a locked effect list may refuse one removal)
            const double nowMs = EngineBridge::NowMs();
            COOP_EXPECT_MSG(nowMs - m_shellCleanedMs[s] > 1000.0, "V2120-3", eb.NameWithNumber(body) + " (Player " + std::to_string(s + 1) +
                            "'s body here) still has our game's own armour shell after the last check removed it (" + std::to_string(removed) + " class(es) now)");
            m_shellCleanedMs[s] = nowMs;
        }
    }
    if (m_glows.empty() && m_hiddenGlows.empty()) return;
    auto hidden = [&](APawn* pawn) { return (Field<uint32_t>(pawn, Actor_Flags25C) & Actor_bHidden) != 0; };
    std::vector<APawn*> gone, hide;
    for (auto& [pawn, g] : m_glows) {
        if (!eb.IsLiveObject(pawn) || eb.IsPendingKill(pawn) || eb.IsDownOrDead(pawn)) gone.push_back(pawn);
        else if (hidden(pawn) || SceneHidesGlow(g.power)) hide.push_back(pawn);
    }
    for (APawn* pawn : gone) StopGlow(pawn, "the pawn is down or gone");
    // v0.21.20 (ME3 demo 30 Nov, item 3): the shell is a client effect of its own; hiding the pawn (a scene, WorldSync's
    // hidden Shepard) leaves it in the air. Off while hidden, back when shown (unless the armour ended meanwhile).
    for (APawn* pawn : hide) {
        auto it = m_glows.find(pawn);
        UObject* power = SquadUpgrade::Get().FindPower(pawn, it->second.power);
        if (power) m_hiddenGlows[pawn] = HiddenGlow{ power, it->second.power };
        StopGlow(pawn, hidden(pawn) ? "the pawn is hidden" : "a scene or conversation runs");
    }
    std::vector<APawn*> back;
    for (auto& [pawn, h] : m_hiddenGlows)
        if (!eb.IsLiveObject(pawn) || eb.IsPendingKill(pawn) || eb.IsDownOrDead(pawn) || !(hidden(pawn) || SceneHidesGlow(h.name))) back.push_back(pawn);
    for (APawn* pawn : back) {
        const HiddenGlow h = m_hiddenGlows[pawn];
        m_hiddenGlows.erase(pawn);
        if (!eb.IsLiveObject(pawn) || eb.IsPendingKill(pawn) || eb.IsDownOrDead(pawn) || !eb.IsLiveObject(h.power)) continue;
        if (!m_glows.count(pawn)) ShowGlow(pawn, h.power, h.name);
    }
}

// v0.18.10 (B1), split out in v0.18.13 (J2: the host draws it too, where its game draws no shell)
bool PowerCastFx::ShowGlow(APawn* pawn, UObject* power, const std::string& name) {
    EngineBridge& eb = EngineBridge::Get();
    UObject* templ = ShellTemplateOf(eb, pawn, power);
    UObject* mgr = BuffClientEffects();
    Parms::ClientEffectStartOnTarget s{};
    s.pEffect = templ;
    s.oTarget.Instigator = pawn;
    s.pOwner = pawn;
    const bool ok = templ && mgr && eb.Call(mgr, "StartOnTarget", "RvrClientEffectManager", &s);
    if (ok) {
        Glow g;
        g.templ = templ;
        memcpy(g.guid, s.ReturnValue, sizeof(g.guid));
        g.power = name;
        m_glows[pawn] = g;
    }
    if (CountLog(m_playedLogs))
        Log("PowerCastFx: the host's " + name + " armour on for " + eb.NameWithNumber(pawn) + ": " +
            (ok ? "glow shown (" + std::string(eb.Name(templ)) + ")"
                : !templ ? std::string("FAILED (no shell template on our copy's power)") : std::string("FAILED (StartOnTarget)")));
    return ok;
}

void PowerCastFx::HandleBuff(APawn* pawn, const PowerCastFxPacket& p, const std::string& name) {
    EngineBridge& eb = EngineBridge::Get();
    UObject* power = SquadUpgrade::Get().FindPower(pawn, name);
    const char* effCls = power ? BuffEffectClassOf(eb, power) : nullptr;
    if (!power || !effCls) {
        if (CountLog(m_playedLogs)) Log("PowerCastFx: the host's " + name + " armour on " + eb.NameWithNumber(pawn) + " not shown (no such buff power here)");
        return;
    }
    const bool ours = pawn == SquadManager::Get().PossessedPawn();
    if (p.cmd == kCastFxBuffOn) {
        auto it = m_glows.find(pawn);
        if (it != m_glows.end() && it->second.power == name) return;   // already showing (the host resends every 5 s)
        if (it != m_glows.end()) StopGlow(pawn, "another buff");
        if (eb.IsDownOrDead(pawn)) return;
        if (GameDrawsShell(eb, EffectManagerOf(eb, pawn))) {           // v0.18.13 (J2): our game's own armour shows it
            if (ours && CountLog(m_playedLogs)) Log("PowerCastFx: our " + name + " armour: our game draws its shell");
            return;
        }
        if ((Field<uint32_t>(pawn, Actor_Flags25C) & Actor_bHidden) || SceneHidesGlow(name)) {   // v0.21.20 (item 3): shown once the pawn is
            m_hiddenGlows[pawn] = HiddenGlow{ power, name };
            return;
        }
        ShowGlow(pawn, power, name);
        return;
    }
    m_hiddenGlows.erase(pawn);                  // v0.21.20: the armour ended while its pawn was hidden
    const bool had = m_glows.count(pawn) != 0;
    const bool detonated = (p.flags & kCastFxDetonate) != 0;
    StopGlow(pawn, detonated ? "detonated" : "the host's armour ended");
    if (ours) return;   // v0.18.13 (J2): our own squadmate's armour is our game's; the rest is for copies
    // an armour effect left by the v0.18.6-v0.18.9 path, removed without the power's own removal (its blast would hit our copies)
    if (UObject* mgr = EffectManagerOf(eb, pawn)) {
        if (UClass* cls = eb.FindClass(effCls)) {
            Parms::ObjectParm r{ cls };
            eb.Call(mgr, "RemoveEffectsByType", "SFXModule_GameEffectManager", &r);
        }
    }
    bool burst = false;
    if (detonated && eb.IsA(power, "SFXPowerCustomAction_TechArmor")) {
        // the burst only (SFXGameEffect_PowerArmor.OnShieldDestroyed's PlayAtLocation); the host applies the blast's damage
        UObject* templ = ObjectProp(eb, eb.FindDefaultObject(eb.FindClass("SFXGameEffect_PowerArmor")), "CE_ShieldDeathTemplate");
        UObject* mgr = BuffClientEffects();
        if (templ && mgr) {
            const FVector at = eb.Location(pawn);
            Parms::ClientEffectPlayAtLocation pl{ templ, { at.X, at.Y, at.Z }, { 0.0f, 0.0f, 1.0f }, { 0.0f, 0.0f, 0.0f }, pawn };
            burst = eb.Call(mgr, "PlayAtLocation", "RvrClientEffectManager", &pl);
        }
    }
    if (CountLog(m_playedLogs) && (had || detonated))
        Log("PowerCastFx: the host's " + name + " armour off for " + eb.NameWithNumber(pawn) + (detonated ? (burst ? ": burst played" : ": burst FAILED") : std::string()));
}

void PowerCastFx::DeferredTick(double now) {
    EngineBridge& eb = EngineBridge::Get();
    for (size_t i = 0; i < m_deferred.size();) {
        Deferred& d = m_deferred[i];
        if (d.epoch != eb.WorldEpoch() || !eb.IsLiveObject(d.pawn) || eb.IsPendingKill(d.pawn)) { m_deferred.erase(m_deferred.begin() + i); continue; }
        const bool linked = Field<UObject*>(d.pawn, BioPawn_CurrentLink) != nullptr;
        const int32_t ca = Field<int32_t>(d.pawn, BioPawn_CurrentCustomAction);
        const bool crouched = (Field<uint32_t>(d.pawn, Pawn_Flags574) & Pawn_bIsCrouched) != 0;
        const double waited = now - d.sinceMs;
        if ((linked || ca != 0 || crouched) && waited < 800.0) { ++i; continue; }
        const Deferred go = d;
        m_deferred.erase(m_deferred.begin() + i);
        if (CountLog(m_playedLogs)) {
            char b[200];
            snprintf(b, sizeof(b), "PowerCastFx: %s out of cover after %.0f ms (%s, custom action %d, %s); casting now", eb.NameWithNumber(go.pawn).c_str(), waited,
                     linked ? "STILL LINKED" : "no cover link", ca, crouched ? "STILL CROUCHED" : "standing");
            Log(b);
        }
        m_noDefer = true;
        HandleCast(go.p);
        m_noDefer = false;
    }
}

bool PowerCastFx::CastingOn(const APawn* pawn) const {
    const double now = EngineBridge::NowMs();
    for (const Deferred& d : m_deferred) if (d.pawn == pawn) return true;
    for (const Replay& r : m_replays)
        if (r.pawn == pawn && (!r.released || now - r.startMs < 1500.0) && now - r.startMs < 2500.0) return true;
    return false;
}

void PowerCastFx::ReplayTick(double now) {
    EngineBridge& eb = EngineBridge::Get();
    for (size_t i = 0; i < m_replays.size();) {
        Replay& r = m_replays[i];
        if (!eb.IsLiveObject(r.pawn) || eb.IsPendingKill(r.pawn) || !eb.IsLiveObject(r.power)) { m_replays.erase(m_replays.begin() + i); continue; }
        if (!r.released && now - r.startMs < 1500.0) {   // v0.18.86: trace the cast's first 1.5 s
            const int ca = Field<int32_t>(r.pawn, BioPawn_CurrentCustomAction);
            const int cover = Field<uint8_t>(r.pawn, BioPawn_CoverType) * 16 + Field<uint8_t>(r.pawn, BioPawn_CoverAction);
            if ((ca != r.lastCa || cover != r.lastCover) && r.traces < 8 && CountLog(m_playedLogs)) {
                ++r.traces;
                char b[220];
                snprintf(b, sizeof(b), "PowerCastFx: %s on %s at +%.0f ms: custom action %d, cover type %d action %d, physics %d, %s%s", r.name.c_str(),
                         eb.NameWithNumber(r.pawn).c_str(), now - r.startMs, ca, cover / 16, cover % 16, Field<uint8_t>(r.pawn, Actor_Physics),
                         (Field<uint32_t>(r.pawn, Pawn_Flags574) & Pawn_bIsCrouched) ? "crouched" : "standing", r.fromCover ? " (cast from cover)" : "");
                Log(b);
            }
            r.lastCa = ca; r.lastCover = cover;
            const bool gone = ca != BioPawn_CustomActionPower && !(Field<uint32_t>(r.power, PowerAction_Flags7B8) & PowerAction_bPowerReleased);
            if (gone && !r.retried && now - r.startMs > 150.0 && now - r.startMs < 300.0) {
                r.retried = true;
                if (Field<UObject*>(r.pawn, BioPawn_CurrentLink)) eb.Call(r.pawn, "LeaveCover", "BioPawn", nullptr);
                Parms::BoolParm up{ 0u };
                eb.Call(r.pawn, "SetCrouchStateInstantly", "BioPawn", &up);   // v0.18.87
                Parms::StartPowerCustomAction s{ r.idx, nullptr, { r.aim[0], r.aim[1], r.aim[2] }, 1u, 0u };
                const bool ok = eb.Call(r.pawn, "StartPowerCustomAction", "BioPawn", &s) && s.ReturnValue;
                if (CountLog(m_playedLogs)) Log("PowerCastFx: " + r.name + " on " + eb.NameWithNumber(r.pawn) + " ended with nothing released; started again: " +
                                                (ok ? "OK" : "REFUSED"));
            }
        }
        if (!r.released) {
            // v0.18.15 (WORKLIST_2026-10-25 L8.1: in the session the host's Throw started on both clients' Shepard copies and
            // "never released"; on 23 Oct with two copies it did): a copy whose cast doesn't reach its release (a cast from
            // cover waits for a lean-out a puppet never makes) is released by us after 1.5 s, so the host's projectile flies
            if (!r.forced && now - r.startMs > kForceReleaseMs && !(Field<uint32_t>(r.power, PowerAction_Flags7B8) & PowerAction_bPowerReleased)) {
                r.forced = true;
                Field<uint32_t>(r.power, PowerAction_Flags7B8) |= PowerAction_bPowerReleased;
                if (CountLog(m_playedLogs))
                    Log("PowerCastFx: " + r.name + " on " + eb.NameWithNumber(r.pawn) + " didn't release by itself in 1.5 s (" +
                        (eb.IsA(r.pawn, "BioPawn") && Field<UObject*>(r.pawn, BioPawn_CurrentLink) ? "in cover" : "not in cover") + ", custom action " +
                        std::to_string(Field<int32_t>(r.pawn, BioPawn_CurrentCustomAction)) + "); released here");
            }
            if (Field<uint32_t>(r.power, PowerAction_Flags7B8) & PowerAction_bPowerReleased) {
                r.released = true;
                // the copy's cooldown and grenades aren't the caster's: put them back
                Field<float>(r.power, PowerAction_CurrentCooldownTime) = r.cooldown;
                if (r.grenades >= 0) {
                    Parms::GrenadeCount g{};
                    if (eb.Call(r.power, "GetGrenadeCount", "SFXPowerCustomAction_GrenadeBase", &g) && g.ReturnValue != r.grenades) {
                        Parms::AdjustGrenadeCount a{ r.grenades - g.ReturnValue };
                        eb.Call(r.power, "AdjustGrenadeCount", "SFXPowerCustomAction_GrenadeBase", &a);
                    }
                }
                if (r.projectile) {
                    // the real projectile, with the caster at authority for this one call only: its explosion calls
                    // OnPowerDetonated, whose impacts need an authority caster (it is a simulated proxy again)
                    Field<uint8_t>(r.pawn, Actor_Role) = kRoleAuthority;
                    Parms::ReleaseProjectilePower rp{};
                    eb.Call(r.power, "ReleaseProjectilePower", "SFXPowerCustomAction", &rp);
                    Field<uint8_t>(r.pawn, Actor_Role) = kRoleSimulatedProxy;
                    r.projectileObj = static_cast<UObject*>(rp.ReturnValue);
                    r.crustAtMs = now + kCrustMaxMs;
                } else {
                    r.crustAtMs = now;   // instant powers land at the release
                }
                r.endMs = now + (HasField(r.power) ? kFieldLingerMs : kLingerMs);
            } else if (now - r.startMs > kReleaseWaitMs) {
                EndReplay(i, "it never released");
                continue;
            }
        }
        if (r.released && !r.crustPlayed && r.targetNetID) {
            APawn* target = CombatSync::Get().PawnByNetId(r.targetNetID);
            bool arrived = now >= r.crustAtMs;
            if (!arrived && target && r.projectileObj && eb.IsLiveObject(r.projectileObj))
                arrived = (eb.Location(static_cast<AActor*>(r.projectileObj)) - eb.Location(target)).Size() < 250.0f;
            if (arrived) {
                r.crustPlayed = true;
                if (target && eb.IsLiveObject(target) && !eb.IsPendingKill(target)) {
                    const FVector at = eb.Location(target);
                    Parms::PlayImpactEffects fx{ target, { at.X, at.Y, at.Z }, { 0.0f, 0.0f, 1.0f }, nullptr };
                    eb.Call(r.power, "PlayImpactEffects", "SFXPowerCustomAction", &fx);
                }
            }
        }
        if (r.released && now >= r.endMs) { EndReplay(i, "done"); continue; }
        ++i;
    }
}

// Put a copy back: a lingering field off first (it would work for an authority caster), then its role.
void PowerCastFx::EndReplay(size_t i, const char* why) {
    EngineBridge& eb = EngineBridge::Get();
    Replay r = m_replays[i];
    m_replays.erase(m_replays.begin() + i);
    if (!SquadManager::Get().IsLivePawn(r.pawn) || !eb.IsLiveObject(r.pawn) || eb.IsPendingKill(r.pawn)) return;   // v0.21.181: not another object at its address
    if (eb.IsLiveObject(r.power) && eb.IsA(r.power, "SFXPowerCustomActionBase")) {
        uint32_t noReplication[2] = { 0u, 0u };   // TurnOffSingularity(optional bDoReplication) / StopStasisBubble(bReplicate)
        if (eb.IsA(r.power, "SFXPowerCustomAction_Singularity")) eb.Call(r.power, "TurnOffSingularity", "SFXPowerCustomAction_Singularity", noReplication);
        if (eb.IsA(r.power, "SFXPowerCustomAction_Stasis")) eb.Call(r.power, "StopStasisBubble", "SFXPowerCustomAction_Stasis", noReplication);
        if (!r.released) Field<float>(r.power, PowerAction_CurrentCooldownTime) = r.cooldown;
        // v0.18.15 (L8.1): a cast we released ourselves is still running on the copy (its pose); it ends here
        if (r.forced && Field<int32_t>(r.pawn, BioPawn_CurrentCustomAction) == BioPawn_CustomActionPower) {
            Parms::GetCurrentCustomAction g{};
            if (eb.Call(r.pawn, "GetCurrentCustomAction", "BioPawn", &g) && g.ReturnValue && g.pAction && static_cast<UObject*>(g.pAction) == r.power) {
                uint32_t none[2] = { 0u, 0u };
                eb.Call(r.power, "InterruptThisCustomAction", "BioCustomAction", none);
            }
        }
    }
    Field<uint8_t>(r.pawn, Actor_Role) = r.oldRole;
    if (std::string(why) != "done" && CountLog(m_playedLogs))
        Log("PowerCastFx: " + r.name + " on " + eb.NameWithNumber(r.pawn) + " ended (" + why + ")");
}

void PowerCastFx::EndAllReplays(const char* why) {
    while (!m_replays.empty()) EndReplay(m_replays.size() - 1, why);
}

// "<class> '<PowerName>' (type, projectile)" of a power object.
std::string PowerCastFx::Describe(APawn* pawn, UObject* power) const {
    EngineBridge& eb = EngineBridge::Get();
    if (!power) return "no power object";
    const bool hench = pawn && eb.IsA(pawn, "SFXPawn_Henchman");
    const uint8_t type = Field<uint8_t>(power, hench ? PowerAction_HenchmanPowerType : PowerAction_PowerType);
    UObject* proj = Field<UObject*>(power, PowerAction_ProjectileClass);
    return std::string(eb.Name(eb.ClassOf(power))) + " '" + eb.FNameToString(Field<FNameRaw>(power, PowerAction_PowerName)) + "' (" +
           (type < 4 ? kPowerTypes[type] : "type " + std::to_string(type)) + (proj ? std::string(", projectile ") + eb.Name(proj) : std::string()) + ")";
}

// ---------------------------------------------------------------------------------------------------------------
// powerwatch: probe 1 (does single player fill ReplicatedCustomActionInfo?) and the host's raw material for sends.
// ---------------------------------------------------------------------------------------------------------------
void PowerCastFx::ProbeWatch(const std::string& args) {
    std::istringstream in(args);
    double secs = 60;
    std::string mode;
    in >> secs >> mode;
    if (secs <= 0) { m_watchUntilMs = 0; Log("PowerCastFx: powerwatch off"); return; }
    m_watchUntilMs = EngineBridge::NowMs() + std::min(secs, 600.0) * 1000.0;
    m_watchAll = mode == "all";
    m_watchLogs = 0;
    m_seen.clear();
    Log("PowerCastFx: powerwatch for " + std::to_string(static_cast<int>(secs)) + " s on " + (m_watchAll ? "every pawn" : "Shepard and the squad"));
    // what each party member can cast (names for castsim / impactfx)
    EngineBridge& eb = EngineBridge::Get();
    for (APawn* p : eb.CollectPawns()) {
        if (!eb.IsA(p, "BioPawn") || (!eb.IsA(p, "SFXPawn_Player") && eb.FNameToString(eb.TagOf(p)).rfind("hench_", 0) != 0)) continue;
        UObject* pm = Field<UObject*>(p, BioPawn_PowerManager);
        if (!pm) continue;
        std::string list;
        auto& powers = Field<TArray<UObject*>>(pm, PowerManager_Powers);
        for (int i = 0; powers.Data && i < std::min(powers.Count, 32); ++i) {
            UObject* pw = powers.Data[i];
            if (!pw || !eb.IsA(pw, "SFXPowerCustomAction")) continue;
            list += " " + eb.FNameToString(Field<FNameRaw>(pw, PowerAction_PowerName)) + "#" + std::to_string(Field<int32_t>(pw, PowerAction_PowerCustomActionID)) +
                    "(r" + std::to_string(static_cast<int>(Field<float>(pw, PowerAction_Rank))) + ")";
        }
        Log("PowerCastFx: " + eb.NameWithNumber(p) + " [" + eb.FNameToString(eb.TagOf(p)) + "] role " + std::to_string(Field<uint8_t>(p, Actor_Role)) + " powers:" + list);
    }
}

void PowerCastFx::WatchTick(double now) {
    if (now > m_watchUntilMs) { m_watchUntilMs = 0; Log("PowerCastFx: powerwatch ended (" + std::to_string(m_watchLogs) + " lines)"); return; }
    EngineBridge& eb = EngineBridge::Get();
    APawn* player = eb.PlayerPawn();
    for (APawn* p : eb.CollectPawns()) {
        if (!eb.IsA(p, "BioPawn")) continue;
        if (!m_watchAll && p != player && eb.FNameToString(eb.TagOf(p)).rfind("hench_", 0) != 0) continue;
        const int action = Field<int32_t>(p, BioPawn_CurrentCustomAction);
        const int power = action == BioPawn_CustomActionPower ? Field<int32_t>(p, BioPawn_CurrentPowerCustomAction) : 0;
        const int trigger = Field<int32_t>(p, BioPawn_ReplicatedCustomActionInfo + RCA_TriggerCounter);
        UObject* cur = nullptr;
        if (power) {
            Parms::GetCurrentCustomAction g{};
            if (eb.Call(p, "GetCurrentCustomAction", "BioPawn", &g) && g.ReturnValue) cur = static_cast<UObject*>(g.pAction);
        }
        const bool released = cur && (Field<uint32_t>(cur, PowerAction_Flags7B8) & PowerAction_bPowerReleased) != 0;
        Seen& s = m_seen[p];
        const bool first = s.action < 0;
        const bool changed = !first && (s.power != power || s.trigger != trigger || (power && released && !s.released));
        const bool startOrRelease = changed && (power || s.trigger != trigger);
        s.action = action; s.power = power; s.trigger = trigger; s.released = released;
        if (!startOrRelease || m_watchLogs >= kWatchLogCap) continue;
        ++m_watchLogs;
        const uint8_t* rca = reinterpret_cast<const uint8_t*>(p) + BioPawn_ReplicatedCustomActionInfo;
        std::string line = "PowerCastFx: " + eb.NameWithNumber(p) + " (role " + std::to_string(Field<uint8_t>(p, Actor_Role)) + ")";
        if (power) {
            AActor* tgt = cur ? Field<AActor*>(cur, PowerAction_TargetToAimAt) : nullptr;
            line += (released ? " RELEASED " : " casts ") + Describe(p, cur) + " #" + std::to_string(power) +
                    " aim " + (cur ? Vec(Field<FVector>(cur, PowerAction_LocationToAimAt)) : std::string("?")) +
                    " target " + (tgt ? eb.NameWithNumber(tgt) : std::string("None")) +
                    (cur ? " at " + Num(Field<float>(cur, PowerAction_TimeSinceStart)) + " s (release " + Num(Field<float>(cur, PowerAction_ReleaseTime)) + ")" : std::string());
        } else {
            line += " custom action " + std::to_string(action);
        }
        line += "; replicated info: trigger " + std::to_string(trigger) + " cmd " + std::to_string(rca[RCA_Cmd]) + " action " +
                std::to_string(*reinterpret_cast<const int32_t*>(rca + RCA_CustomActionType)) + " power " +
                std::to_string(*reinterpret_cast<const int32_t*>(rca + RCA_PowerCustomActionType));
        Log(line);
    }
}

// ---------------------------------------------------------------------------------------------------------------
// castsim / impactfx: probes 2-4
// ---------------------------------------------------------------------------------------------------------------
void PowerCastFx::ProbeCast(APawn* caster, const std::string& powerName, const std::string& mode, APawn* aim) {
    const bool simulated = mode != "real";
    EngineBridge& eb = EngineBridge::Get();
    if (m_check.active) EndCheck("a new probe");
    if (!caster || !eb.IsA(caster, "BioPawn")) { Log("PowerCastFx: castsim: no such pawn"); return; }
    UObject* power = SquadUpgrade::Get().FindPower(caster, powerName);
    if (!power) { Log("PowerCastFx: castsim: " + eb.NameWithNumber(caster) + " has no " + powerName); return; }
    const int idx = Field<int32_t>(power, PowerAction_PowerCustomActionID);
    FVector at;
    if (aim) {
        at = eb.Location(aim);
    } else {
        const FVector from = eb.Location(caster);
        const double yaw = eb.Rotation(caster).Yaw * (6.283185307179586 / 65536.0);
        at = FVector(from.X + static_cast<float>(std::cos(yaw) * 800.0), from.Y + static_cast<float>(std::sin(yaw) * 800.0), from.Z);
    }
    Check& c = m_check;
    c = Check{};
    c.active = true; c.simulated = simulated; c.projectile = mode == "proj"; c.caster = caster; c.other = aim; c.power = power;
    c.grenades = GrenadesOf(power);
    c.oldRole = Field<uint8_t>(caster, Actor_Role);
    c.casterHealth = eb.GetHealth(caster); c.casterShields = eb.GetShields(caster);
    if (aim) { c.otherHealth = eb.GetHealth(aim); c.otherShields = eb.GetShields(aim); }
    c.cooldown = Field<float>(power, PowerAction_CurrentCooldownTime);
    c.startMs = EngineBridge::NowMs();
    c.untilMs = c.startMs + kCastCheckMs;
    c.epoch = eb.WorldEpoch();
    c.label = "castsim " + eb.NameWithNumber(caster) + " " + Describe(caster, power) +
              (!simulated ? " for real" : c.projectile ? " as a simulated proxy + projectile" : " as a simulated proxy");
    if (simulated) Field<uint8_t>(caster, Actor_Role) = kRoleSimulatedProxy;
    // Target None: no OnCastAt (Kismet) on the aim pawn; the location aims it.
    Parms::StartPowerCustomAction s{ idx, nullptr, { at.X, at.Y, at.Z }, 1u, 0u };
    eb.Call(caster, "StartPowerCustomAction", "BioPawn", &s);
    Log("PowerCastFx: " + c.label + " #" + std::to_string(idx) + " at " + Vec(at) + (aim ? " (" + eb.NameWithNumber(aim) + ")" : std::string()) +
        ": " + (s.ReturnValue ? "started" : "REFUSED") + "; role " + std::to_string(c.oldRole) + " -> " + std::to_string(Field<uint8_t>(caster, Actor_Role)) +
        ", custom action now " + std::to_string(Field<int32_t>(caster, BioPawn_CurrentCustomAction)) + ", cooldown " + Num(c.cooldown));
    if (!s.ReturnValue) EndCheck("refused");
}

void PowerCastFx::ProbeImpact(APawn* caster, const std::string& powerName, APawn* target, int reaction) {
    EngineBridge& eb = EngineBridge::Get();
    if (m_check.active) EndCheck("a new probe");
    if (!caster || !target) { Log("PowerCastFx: impactfx: need a caster and a target pawn"); return; }
    UObject* power = SquadUpgrade::Get().FindPower(caster, powerName);
    if (!power) { Log("PowerCastFx: impactfx: " + eb.NameWithNumber(caster) + " has no " + powerName); return; }
    Check& c = m_check;
    c = Check{};
    c.active = true; c.impact = true; c.caster = caster; c.other = target; c.power = power;
    c.oldRole = Field<uint8_t>(caster, Actor_Role);
    c.otherHealth = eb.GetHealth(target); c.otherShields = eb.GetShields(target);
    c.startMs = EngineBridge::NowMs();
    c.untilMs = c.startMs + kImpactCheckMs;
    c.epoch = eb.WorldEpoch();
    c.label = "impactfx " + Describe(caster, power) + " on " + eb.NameWithNumber(target);
    const FVector at = eb.Location(target);
    Parms::PlayImpactEffects fx{ target, { at.X, at.Y, at.Z }, { 0.0f, 0.0f, 1.0f }, nullptr };
    const bool crust = eb.Call(power, "PlayImpactEffects", "SFXPowerCustomAction", &fx);
    Parms::ClientPlayAnimatedReaction r{};
    r.CustomActionType = reaction > 0 ? reaction : kCustomActionReactionStagger;
    r.HitLocation = { at.X, at.Y, at.Z };
    r.HitNormal = { 0.0f, 0.0f, 1.0f };
    const bool react = eb.Call(target, "ClientPlayAnimatedReaction", "BioPawn", &r);
    Log("PowerCastFx: " + c.label + ": impact crust " + (crust ? "played" : "FAILED") + ", reaction " + std::to_string(r.CustomActionType) + " " +
        (react ? "called" : "FAILED") + " (custom action now " + std::to_string(Field<int32_t>(target, BioPawn_CurrentCustomAction)) + "); health " +
        Num(c.otherHealth) + "/" + Num(c.otherShields));
}

void PowerCastFx::CheckTick(double now) {
    Check& c = m_check;
    EngineBridge& eb = EngineBridge::Get();
    if (!eb.IsLiveObject(c.caster) || eb.IsPendingKill(c.caster)) { EndCheck("the caster is gone"); return; }
    if (!c.impact && !c.releasedSeen && (Field<uint32_t>(c.power, PowerAction_Flags7B8) & PowerAction_bPowerReleased)) {
        c.releasedSeen = true;
        c.untilMs = std::min(c.untilMs, now + 2500.0);   // judge damage right after the release (squad AI fights on)
        std::string extra;
        const bool hench = eb.IsA(c.caster, "SFXPawn_Henchman");
        if (c.projectile && Field<uint8_t>(c.power, hench ? PowerAction_HenchmanPowerType : PowerAction_PowerType) != 1) {
            extra += "; not a projectile power: no projectile";
        } else if (c.projectile) {
            // the real projectile, spawned with the caster at authority for this one call only: its explosion calls
            // OnPowerDetonated, whose impacts need the caster's role to be ROLE_Authority (it is a simulated proxy again)
            Field<uint8_t>(c.caster, Actor_Role) = kRoleAuthority;
            Parms::ReleaseProjectilePower r{};
            const bool ok = eb.Call(c.power, "ReleaseProjectilePower", "SFXPowerCustomAction", &r);
            Field<uint8_t>(c.caster, Actor_Role) = kRoleSimulatedProxy;
            UObject* proj = static_cast<UObject*>(r.ReturnValue);
            extra += std::string("; projectile ") + (!ok ? "call FAILED" : proj ? eb.NameWithNumber(proj) : "None");
        }
        if (c.simulated) {
            Field<float>(c.power, PowerAction_CurrentCooldownTime) = c.cooldown;   // a copy's cooldown isn't the caster's
            const int left = GrenadesOf(c.power);
            if (c.grenades >= 0 && left >= 0 && left != c.grenades) {
                Parms::AdjustGrenadeCount a{ c.grenades - left };
                eb.Call(c.power, "AdjustGrenadeCount", "SFXPowerCustomAction_GrenadeBase", &a);
                extra += "; grenades " + std::to_string(c.grenades) + " -> " + std::to_string(left) + " -> " + std::to_string(GrenadesOf(c.power));
            }
        }
        Log("PowerCastFx: " + c.label + ": released after " + Num(static_cast<float>((now - c.startMs) / 1000.0)) + " s (role " +
            std::to_string(Field<uint8_t>(c.caster, Actor_Role)) + ")" + extra);
    }
    if (now >= c.untilMs) EndCheck("checked");
}

void PowerCastFx::EndCheck(const char* why) {
    Check& c = m_check;
    if (!c.active) return;
    c.active = false;
    EngineBridge& eb = EngineBridge::Get();
    const bool alive = eb.WorldEpoch() == c.epoch && eb.IsLiveObject(c.caster) && !eb.IsPendingKill(c.caster);
    if (!alive) { Log(std::string("PowerCastFx: ") + c.label + ": ended (" + why + ")"); return; }
    if (c.simulated) Field<uint8_t>(c.caster, Actor_Role) = c.oldRole;
    std::string line = "PowerCastFx: " + c.label + " after " + Num(static_cast<float>((EngineBridge::NowMs() - c.startMs) / 1000.0)) + " s (" + why + "): ";
    if (!c.impact) {
        line += "caster health " + Num(c.casterHealth) + " -> " + Num(eb.GetHealth(c.caster)) + ", shields " + Num(c.casterShields) + " -> " +
                Num(eb.GetShields(c.caster)) + ", cooldown " + Num(c.cooldown) + " -> " + Num(Field<float>(c.power, PowerAction_CurrentCooldownTime)) +
                ", released " + (c.releasedSeen ? "yes" : "NO") + (c.grenades >= 0 ? ", grenades " + std::to_string(c.grenades) + " -> " + std::to_string(GrenadesOf(c.power)) : std::string()) + ", custom action now " + std::to_string(Field<int32_t>(c.caster, BioPawn_CurrentCustomAction)) +
                ", role back to " + std::to_string(Field<uint8_t>(c.caster, Actor_Role));
    }
    if (c.other && eb.IsLiveObject(c.other) && !eb.IsPendingKill(c.other)) {
        if (!c.impact) line += "; ";
        line += eb.NameWithNumber(c.other) + " health " + Num(c.otherHealth) + " -> " + Num(eb.GetHealth(c.other)) + ", shields " + Num(c.otherShields) +
                " -> " + Num(eb.GetShields(c.other)) + ", custom action now " + std::to_string(Field<int32_t>(c.other, BioPawn_CurrentCustomAction));
    }
    Log(line);
}

} // namespace ME3Coop
