// SquadRevive: the host's Shepard goes down instead of dying while co-op players are connected,
// and a co-op player revives him (v0.4.9, reworked in v0.5.0 after stage 3 run 10).
//
// Run 10 findings:
//   * Space did nothing. The client never logged a revive request: the v0.4.9 ProcessEvent hook on
//     SFXGameModeDefault.Used never fires (exec input functions don't go through ProcessEvent).
//     v0.5.0 polls the key itself while the client is in reach.
//   * The user wants the revive done the way Shepard revives squadmates in single player: Unity,
//     the medi-gel "power" on the power wheel, from any range. While the host is down the client's
//     own squadmate gets Unity on its wheel (SFXPowerManager.AddPower with the class of the Unity
//     power the client's copy of Shepard already has); casting it sends a medi-gel revive request.
//   * The host's grey screen goes; the overlay draws a small HUD indicator instead (LobbyUI).
//   * Shepard stood in place while down. He now ragdolls (BioPawn.InitRagdoll, the call the game's
//     own Downed state makes) on the host and on every client, and stands up (TermRagdoll) when revived.
//
// Everything here runs on the game thread (SquadManager::Tick).

#include <windows.h>

#include <algorithm>
#include <cmath>
#include <cstdio>
#include <cstring>

#include "Core/Log.hpp"
#include "Network/NetManager.hpp"
#include "Util/Validation.hpp"
#include "GameState.hpp"
#include "SquadManager.hpp"
#include "Gamepad.hpp"
#include "CombatSync.hpp"
#include "CutsceneWatch.hpp"
#include "BodyProbe.hpp"
#include "SoloMode.hpp"

namespace ME3Coop {

using namespace Sdk;

static constexpr float kDownedHealth = 1.5f;         // min-1-health Shepard at or below this = down
static constexpr float kRevivedHealthFraction = 0.5f;
static const char* kUnityClass = "SFXPowerCustomAction_Unity";

// ---------------------------------------------------------------------------
// Shared helpers
// ---------------------------------------------------------------------------

void SquadManager::SetRagdoll(APawn*& slot, APawn* pawn, bool on, const char* who) {
    EngineBridge& eb = EngineBridge::Get();
    if (on) {
        if (slot == pawn || !pawn) return;
        // v0.21.60 (me3-qa 002393: the host's Shepard stood up again after ~1 s while still down): without this flag the
        // ragdoll doesn't enter the game's InRagdoll state, whose timer stands him up.
        Field<uint32_t>(pawn, Pawn_Flags578) &= ~Pawn_bEnableRagdollRecovery;
        Parms::BoolReturn r{};
        const bool called = eb.Call(pawn, "InitRagdoll", "BioPawn", &r);
        slot = pawn;   // even if refused: don't retry every frame
        m_reRagdollAtMs = EngineBridge::NowMs() + 1000.0;
        Log(std::string("SquadManager: ") + who + " falls (InitRagdoll " + (called && r.ReturnValue ? "ok" : "refused") + ")");
        return;
    }
    if (!slot) return;
    APawn* p = slot;
    slot = nullptr;
    if (std::find(m_pawns.begin(), m_pawns.end(), p) == m_pawns.end()) return;   // gone with its world
    std::string how;
    eb.EndRagdoll(p, &how);                      // v0.7.1: TermRagdoll alone was refused (Cowork)
    Field<uint32_t>(p, Pawn_Flags578) |= Pawn_bEnableRagdollRecovery;   // v0.21.60: BioPawn's default (SFXGame Default__BioPawn)
    Log(std::string("SquadManager: ") + who + " gets up (" + how + ")");
    // The host's transforms were skipped while he lay down: snap the copy back to them now.
    TransformSample s;
    if (p != m_ragdollShepard && NetManager::Get().IsClient() && !m_remote[0].Empty() && m_remote[0].Sample(EngineBridge::NowMs(), s))
        eb.ApplyPuppetTransform(p, FVector(s.pos[0], s.pos[1], s.pos[2]), FRotator(0, s.yaw, 0), FVector(s.vel[0], s.vel[1], s.vel[2]));
}

// v0.11.0 (two-PC: on the client Shepard got up at once while still down), v0.21.60 for the host's own Shepard too: a ragdoll
// the game had already started when he went down (a knockdown) still has its own recovery running. Lay him down again.
void SquadManager::KeepRagdollDown(APawn* shep, const char* who, double now) {
    if (now < m_reRagdollAtMs || Field<uint8_t>(shep, Actor_Physics) == Physics_RigidBody) return;
    m_reRagdollAtMs = now + 1000.0;
    Field<uint32_t>(shep, Pawn_Flags578) &= ~Pawn_bEnableRagdollRecovery;
    Parms::BoolReturn r{};
    EngineBridge::Get().Call(shep, "InitRagdoll", "BioPawn", &r);
    if (m_reRagdollLogs++ < 3) Log(std::string("SquadManager: ") + who + " got up while still down; down again (InitRagdoll " +
                                   (r.ReturnValue ? "ok" : "refused") + ")");
}

void SquadManager::ResetReviveWorldPointers() {
    m_ragdollShepard = nullptr;
    m_ragdollPuppet = nullptr;
    m_puppetFellMs = -1.0e9;
    m_puppetNoRagdoll = false;
    m_hurtShepardCopy = nullptr;
    m_hurtCopies.clear();                        // v0.9.0
    m_unityPawn = nullptr;
    m_unityPower = nullptr;
    m_unityAddedByUs = false;
    m_min1Pawn = nullptr;
    m_killedPawn = nullptr;                      // v0.21.62: the new Shepard can sit at the dead one's address
    m_reviverDistance = -1.0f;
    if (m_hostDowned) {          // the world reloaded under us (e.g. everyone down): nothing left to restore
        m_hostDowned = false;
        EngineBridge::Get().SetInputLocked(false);
    }
}

void SquadManager::EndReviveSession() {
    EngineBridge& eb = EngineBridge::Get();
    EndHostDowned("session ended");
    if (m_min1Pawn) {
        if (std::find(m_pawns.begin(), m_pawns.end(), m_min1Pawn) != m_pawns.end()) eb.SetMin1Health(m_min1Pawn, false);
        m_min1Pawn = nullptr;
    }
    SetRagdoll(m_ragdollPuppet, nullptr, false, "Shepard's puppet");
    UpdateShepardCopyHealth(nullptr, false);
    for (APawn* p : m_hurtCopies)                // v0.9.0: give the held copies their health back
        if (std::find(m_pawns.begin(), m_pawns.end(), p) != m_pawns.end()) { eb.SetMin1Health(p, false); eb.SetHealth(p, std::max(1.0f, eb.GetMaxHealth(p))); }
    m_hurtCopies.clear();
    DropMedigel("session ended");
    m_hostVitals = PlayerVitalsEntry{};
    m_reviverDistance = -1.0f;
}

// ---------------------------------------------------------------------------
// Host
// ---------------------------------------------------------------------------

void SquadManager::HostDownedTick(double now) {
    EngineBridge& eb = EngineBridge::Get();
    APawn* shep = HostShepardBody();             // v0.21.89: the gun's Driver while the host mans a mounted gun
    const bool armed = GameState::Get().Settings().hostRevive.load() && NetManager::Get().ConnectedClientCount() > 0 &&
                       eb.InMission() && shep && shep != m_killedPawn &&
                       !strstr(eb.Name(eb.ClassOf(shep)), "NonCombat");   // v0.21.224: Earth's opening is a mission without a fight
    if (m_min1Pawn && (m_min1Pawn != shep || !armed)) {
        if (std::find(m_pawns.begin(), m_pawns.end(), m_min1Pawn) != m_pawns.end()) eb.SetMin1Health(m_min1Pawn, false);
        m_min1Pawn = nullptr;
    }
    // v0.8.1: one second after a kill, say whether it took (the S1.7 failure was silent).
    if (m_killCheckAtMs > 0 && now >= m_killCheckAtMs) {
        m_killCheckAtMs = 0;
        APawn* k = m_killedPawn;
        if (k && std::find(m_pawns.begin(), m_pawns.end(), k) != m_pawns.end()) {
            char line[160];
            snprintf(line, sizeof(line), "SquadManager: 1 s after the kill: health %.1f, dead %s", eb.GetHealth(k), eb.IsDead(k) ? "yes" : "NO (still alive)");
            Log(line);
        } else {
            Log("SquadManager: 1 s after the kill: Shepard's pawn is gone (death/reload flow)");
        }
    }
    // v0.21.108 (me3-qa 003298/003302, Kill_Laser's KillPawn on Tuchanka's road): the game's own mission-failed screen came up
    // while Shepard was down for the co-op revive; the bleed-out kept running under it (it 'killed' him 60 s in) and our input
    // lock stayed on. The game has decided: the down ends where he lies (no stand-up) and no new down starts until the world
    // changes (a reload resets m_killedPawn).
    if (NetManager::Get().IsHost() && CutsceneWatch::Get().MissionFailedShown()) {
        if (m_hostDowned) {
            m_killedPawn = shep;
            EndHostDowned("the game's mission-failed screen came up; the game's own Resume or Load follows", /*standUp=*/false);
        }
        m_reviverDistance = -1.0f;
        return;
    }
    if (!armed) {
        if (m_hostDowned) EndHostDowned("co-op revive off (no players / left the mission)");
        m_reviverDistance = -1.0f;
        return;
    }
    if (!m_min1Pawn) {
        eb.SetMin1Health(shep, true);
        m_min1Pawn = shep;
        Log("SquadManager: Shepard goes down instead of dying while players are connected (" + eb.NameWithNumber(shep) + ")");
    } else if (!(Field<uint32_t>(shep, BioPawn_FlagsE1C) & BioPawn_bMin1Health)) {
        // v0.21.129 (me3-qa 003524: "testgod off" cleared it, and the next hit killed him for real: the game's mission failed
        // 3 s after the down): anything else that clears Shepard's min-1 health while we hold it, we set it again
        eb.SetMin1Health(shep, true);
        Log("SquadManager: Shepard's min-1 health was cleared by something else; set again (" + eb.NameWithNumber(shep) + ")");
    }
    if (now - m_lastHealthCheckMs < 100.0) return;
    m_lastHealthCheckMs = now;
    const float h = eb.GetHealth(shep);
    if (!m_hostDowned) {
        if (h < 0.0f || (h > kDownedHealth && !m_forceDown)) return;
        // v0.21.134 (me3-qa 003559): under probe testgod a burst reached the 1-health floor before testgod's 250 ms refill,
        // so Shepard went down and bled out mid-recipe; testgod means no down (downhost still forces one)
        if (!m_forceDown && (BodyProbe::Get().TestGodOn() || SoloMode::Get().On())) {
            const float maxH = eb.GetMaxHealth(shep);
            if (maxH > 0.0f) eb.SetHealth(shep, maxH);
            static int s_testGodLogs = 0;
            if (s_testGodLogs++ < 10) Log("SquadManager: Shepard reached the 1-health floor under probe testgod or the solo test mode; refilled, not downed");
            return;
        }
        if (m_forceDown) { m_forceDown = false; eb.SetHealth(shep, 1.0f); Log("SquadManager: downhost probe: Shepard forced down"); }
        m_hostDowned = true;
        m_allDownSinceMs = 0;
        m_downedSinceMs = now;
        m_stayDownChecked = false;
        eb.SetInputLocked(true);
        if (GameState::Get().Settings().downedRagdoll.load()) SetRagdoll(m_ragdollShepard, shep, true, "Shepard");
        const int bleed = GameState::Get().Settings().bleedOutSeconds.load();
        Log("SquadManager: Shepard is down; waiting for a co-op player to revive him" +
            (bleed > 0 ? " (bleed-out in " + std::to_string(bleed) + " s)" : std::string(" (no bleed-out timer)")));
        GameState::Get().SetStatus("You are down. A co-op player can revive you with medi-gel (Unity).");
        return;
    }
    if (h > kDownedHealth) eb.SetHealth(shep, 1.0f);   // stay down until revived (no regen)
    if (m_ragdollShepard == shep) {
        if (!m_stayDownChecked && now - m_downedSinceMs >= 8000.0) {   // the game's own recovery takes ~4 s
            m_stayDownChecked = true;
            COOP_EXPECT_MSG(Field<uint8_t>(shep, Actor_Physics) == Physics_RigidBody, "V2160-1",
                            "our downed Shepard isn't a ragdoll 8 s into the down");
        }
        KeepRagdollDown(shep, "Shepard", now);
    }

    // v0.6.0 bleed-out: nobody revived him in time; same ending as everyone down.
    const int bleed = GameState::Get().Settings().bleedOutSeconds.load();
    if (bleed > 0 && now - m_downedSinceMs >= bleed * 1000.0) {
        Log("SquadManager: bleed-out timer ran out (" + std::to_string(bleed) + " s); Shepard dies");
        KillDownedShepard(shep, "bled out");
        return;
    }

    // Nearest co-op player still up (HUD), and whether anyone is.
    bool anyUp = false;
    float nearest = -1.0f;
    // v0.21.145 (me3-qa 003770: Shepard went down 3 s after the only co-op player connected and died 4 s later, "everyone is
    // down", before that player's world had loaded): a connected player with no squadmate here (still loading, or none claimed
    // yet) isn't down, as in ME1/ME2 (PortRevive::AnyHelperUp). At most for the bleed-out time, 60 s when that is off.
    const double joinWaitMs = (bleed > 0 ? bleed : 60) * 1000.0;
    for (uint8_t s = 1; s < kMaxPlayers; ++s) {
        if (!NetManager::Get().IsSlotReady(s)) continue;
        APawn* comp = m_claims[s] == SquadmateID::None ? nullptr : FindCompanion(m_claims[s]);
        if (!comp) {
            if (now - m_downedSinceMs >= joinWaitMs) continue;
            anyUp = true;
            if (m_joinWaitLoggedMs != m_downedSinceMs) {
                m_joinWaitLoggedMs = m_downedSinceMs;
                Log("SquadManager: Player " + std::to_string(s + 1) + " has no squadmate here yet (loading in, or none claimed); Shepard waits for them (up to " +
                    std::to_string(static_cast<int>(joinWaitMs / 1000.0)) + " s after going down)");
            }
            continue;
        }
        if (eb.IsDownOrDead(comp)) continue;
        anyUp = true;
        const float d = (eb.Location(comp) - eb.Location(shep)).Size();
        if (nearest < 0.0f || d < nearest) nearest = d;
    }
    m_reviverDistance = nearest;
    // v0.21.275 (D35): a player who gets up by itself before the bleed-out ends can still help
    if (!anyUp && SomebodyUpBefore(bleed > 0 ? m_downedSinceMs + bleed * 1000.0 : 0.0)) anyUp = true;
    // Everyone down: Shepard dies for real (the game reloads; clients follow the reload).
    if (anyUp) { m_allDownSinceMs = 0; return; }
    if (m_allDownSinceMs == 0) { m_allDownSinceMs = now; return; }
    if (now - m_allDownSinceMs < 3000.0) return;
    Log("SquadManager: everyone is down; Shepard dies");
    KillDownedShepard(shep, "everyone down");
}

// Min-1 off and lethal damage through TakeDamage: the game's own death and reload follow, and clients
// follow the reload.
// v0.8.1 (Cowork S1.7: Shepard stood up alive after the bleed-out). BioPawn.Died only kills for good when
// the damage type is bImmediateDeath (none is by default), the pawn is already in state 'Downed', or it
// has no death reaction; otherwise it sends the pawn to 'Downed' and returns. v0.8.0 first stood him up
// (EndHostDowned -> ForceEndRagdoll -> state Auto) and then hit him with plain SFXDamageType, which the
// player's damage gating can also cap. Now: SFXDamageType_Suicide (ignores shields and damage gating),
// a second hit once the game has him in 'Downed' (that one is permanent), and no stand-up afterwards.
void SquadManager::KillDownedShepard(APawn* shep, const char* why) {
    EngineBridge& eb = EngineBridge::Get();
    auto state = [&](const char* when) {
        char line[200];
        snprintf(line, sizeof(line), "SquadManager: kill (%s) %s: health %.1f, min-1 %s, dead %s", why, when, eb.GetHealth(shep),
                 (Field<uint32_t>(shep, BioPawn_FlagsE1C) & BioPawn_bMin1Health) ? "on" : "off", eb.IsDead(shep) ? "yes" : "no");
        Log(line);
    };
    m_killedPawn = shep;                       // HostDownedTick won't arm min-1 on this pawn again
    eb.SetMin1Health(shep, false);
    m_min1Pawn = nullptr;
    state("before");
    for (int hit = 0; hit < 3 && !eb.IsDead(shep); ++hit) {
        eb.ApplyDamage(shep, 1.0e6f, nullptr, "SFXDamageType_Suicide");
        state(hit == 0 ? "after the hit" : "after another hit");
    }
    // v0.21.114 (me3-qa 003337, Tuchanka's boss arena: three hits left him at 1 health and he stood up at 100, a free revive):
    // the game's damage gate was shut (BioPawn.ModifyDamage: god mode, plot protection, bCanBeDamaged off, a neutral zone).
    // Say which, open it for the hit, then BioPawn.Died directly (the first sends him to 'Downed', the second is permanent).
    if (!eb.IsDead(shep)) {
        UObject* ctrl = Field<UObject*>(shep, Pawn_Controller);
        if (ctrl && !(eb.IsLiveObject(ctrl) && eb.IsA(ctrl, "Controller"))) ctrl = nullptr;
        UObject* vol = Field<UObject*>(shep, Actor_PhysicsVolume);
        if (vol && !(eb.IsLiveObject(vol) && eb.IsA(vol, "PhysicsVolume"))) vol = nullptr;
        uint32_t& pf = Field<uint32_t>(shep, BioPawn_FlagsE1C);
        uint32_t& af = Field<uint32_t>(shep, Actor_Flags260);
        const bool god = ctrl && (Field<uint32_t>(ctrl, Controller_Flags47C) & Controller_bGodMode);
        const bool plot = (pf & BioPawn_bPlotProtected) != 0;
        const bool noDmg = !(af & Actor_bCanBeDamaged);
        const bool neutral = vol && (Field<uint32_t>(vol, PhysicsVolume_Flags300) & PhysicsVolume_bNeutralZone);
        Log(std::string("SquadManager: kill (") + why + "): the hits did nothing; the game's damage gate: god mode " + (god ? "on" : "off") +
            ", plot protected " + (plot ? "yes" : "no") + ", can be damaged " + (noDmg ? "no" : "yes") + ", neutral zone " +
            (neutral ? "yes (" + eb.NameWithNumber(vol) + ")" : std::string("no")));
        if (god) Field<uint32_t>(ctrl, Controller_Flags47C) &= ~Controller_bGodMode;
        if (plot) pf &= ~BioPawn_bPlotProtected;
        if (noDmg) af |= Actor_bCanBeDamaged;
        if (god || plot || noDmg) {
            eb.ApplyDamage(shep, 1.0e6f, nullptr, "SFXDamageType_Suicide");
            state("after the hit with the gate open");
        }
        for (int i = 0; i < 2 && !eb.IsDead(shep); ++i) {
            struct { Parms::Died d; uint8_t locals[0x20]; } buf{};   // Died's locals follow (as BodyProbe's downcopy)
            buf.d.DamageType = eb.FindClass("SFXDamageType_Suicide");
            if (!buf.d.DamageType) buf.d.DamageType = eb.FindClass("SFXDamageType");
            const FVector at = eb.Location(shep);
            buf.d.HitLocation = { at.X, at.Y, at.Z };
            eb.SetHealth(shep, 0.0f);
            const bool ok = eb.Call(shep, "Died", "BioPawn", &buf);
            state(!ok ? "BioPawn.Died NOT called" : i == 0 ? "after BioPawn.Died" : "after BioPawn.Died again");
        }
        if (!eb.IsDead(shep)) {   // still alive: the gate as it was, and a living pawn not at 0 health
            if (god) Field<uint32_t>(ctrl, Controller_Flags47C) |= Controller_bGodMode;
            if (plot) pf |= BioPawn_bPlotProtected;
            if (noDmg) af &= ~Actor_bCanBeDamaged;
            if (eb.GetHealth(shep) < 1.0f) eb.SetHealth(shep, 1.0f);
            Log(std::string("SquadManager: kill (") + why + "): Shepard is still alive; the gate is as it was");
        }
    }
    EndHostDowned(why, /*standUp=*/false);      // he stays where he fell; the game's death flow takes over
    m_killCheckAtMs = EngineBridge::NowMs() + 1000.0;
}

float SquadManager::BleedOutSeconds() const {
    if (NetManager::Get().IsHost()) {
        const int bleed = GameState::Get().Settings().bleedOutSeconds.load();
        if (!m_hostDowned || bleed <= 0) return -1.0f;
        return std::max(0.0f, static_cast<float>(bleed - (EngineBridge::NowMs() - m_downedSinceMs) / 1000.0));
    }
    return (m_hostVitals.downed && m_bleedOutTenths > 0) ? m_bleedOutTenths / 10.0f : -1.0f;
}

void SquadManager::EndHostDowned(const std::string& why, bool standUp) {
    if (!m_hostDowned) return;
    m_hostDowned = false;
    m_allDownSinceMs = 0;
    m_reviverDistance = -1.0f;
    if (standUp) SetRagdoll(m_ragdollShepard, nullptr, false, "Shepard");
    else m_ragdollShepard = nullptr;           // dead: ending the ragdoll would send him back to state Auto
    EngineBridge::Get().SetInputLocked(false);
    Log("SquadManager: Shepard is no longer down (" + why + ")");
}

void SquadManager::HandleReviveRequest(uint8_t slot, const ReviveRequestPacket& p) {
    if (!NetManager::Get().IsHost() || slot == 0 || slot >= kMaxPlayers) return;
    if (p.targetSlot != 0 && p.targetSlot != kReviveEveryone) return;
    EngineBridge& eb = EngineBridge::Get();
    const std::string who = "Player " + std::to_string(slot + 1);
    // v0.8.1 (user decision 2026-10-15): medi-gel (Unity) only, as the base game intends.
    if (p.method != 1) { Log("SquadManager: " + who + " asked for an in-person revive; refused (medi-gel only)"); return; }
    // v0.9.0 (stage 5.1): Unity revives everyone who is down, as in the base game: Shepard and every
    // downed squadmate (players' and AI). v0.8.1: never spend medi-gel when nobody is down.
    std::vector<APawn*> downed = DownedSquadmates();
    if (!m_hostDowned && downed.empty()) { Log("SquadManager: " + who + " used medi-gel, but nobody is down; refused"); return; }
    APawn* shep = eb.PlayerPawn();
    APawn* comp = FindCompanion(m_claims[slot]);
    if (!shep || !comp || eb.IsDownOrDead(comp)) { Log("SquadManager: " + who + " tried a medi-gel revive: their squadmate isn't up"); return; }
    // v0.6.0 shared pool: a medi-gel revive spends the host's medi-gel (Unity in single player does).
    const int before = eb.GetMedigel(shep);
    if (before == 0) {
        Log("SquadManager: " + who + " tried a medi-gel revive, but the squad has no medi-gel");
        PowerCastResultPacket r{};
        r.playerIndex = slot;
        r.success = 0;
        CopyToField(r.powerName, "Unity");
        CopyToField(r.reason, "The squad has no medi-gel left.");
        NetManager::Get().SendToSlot(slot, CH_COMBAT, r, true);
        return;
    }
    if (before > 0) {
        // As Unity does: the medi-gel upgrade (plot bool) sometimes keeps the medi-gel.
        const bool superMedigel = eb.GetPlotBool(Plot_SuperMedigel) == 1;
        const bool spend = !superMedigel || (static_cast<float>(std::rand()) / RAND_MAX) > SuperMedigelChance;
        if (spend) eb.AdjustMedigel(shep, -1);
        Log("SquadManager: " + who + " used medi-gel (host medi-gel " + std::to_string(before) + " -> " +
            std::to_string(eb.GetMedigel(shep)) + (spend ? "" : ", kept by the medi-gel upgrade") + ")");
    } else {
        Log("SquadManager: " + who + " used medi-gel (host medi-gel count unavailable; not spent)");
    }
    for (APawn* h : downed) {                   // SFXPowerCustomAction_Unity.OnImpact: Resurrect(1.0, false)
        Parms::Resurrect rr{ 1.0f, 0, 0 };
        eb.Call(h, "Resurrect", "SFXPawn_Henchman", &rr);
        Log("SquadManager: " + who + "'s medi-gel revives " + eb.NameWithNumber(h) + (rr.ReturnValue ? "" : " (Resurrect refused)"));
    }
    if (m_hostDowned) {
        const float maxH = eb.GetMaxHealth(shep);
        eb.SetHealth(shep, maxH > 0.0f ? maxH * kRevivedHealthFraction : 100.0f);
        EndHostDowned(who + " used medi-gel");
        GameState::Get().SetStatus(who + " revived you with medi-gel.");
    }
    BroadcastVitals();                          // everyone sees who is up again right away
}

// Host: squadmates (players' and AI) lying down / dead and waiting for Unity.
std::vector<APawn*> SquadManager::DownedSquadmates() {
    EngineBridge& eb = EngineBridge::Get();
    std::vector<APawn*> out;
    for (APawn* p : m_pawns)
        if (p && p != eb.PlayerPawn() && eb.IsA(p, "SFXPawn_Henchman") && IdentifySquadmate(p) != SquadmateID::None && eb.IsDownOrDead(p))
            out.push_back(p);
    return out;
}

// ---------------------------------------------------------------------------
// Client
// ---------------------------------------------------------------------------

void SquadManager::NoteShepardCopyFell() { m_puppetFellMs = EngineBridge::NowMs(); }

void SquadManager::ClientReviveTick(double now) {
    APawn* shep = PawnForSlot(0);
    const bool hostDown = m_hostVitals.downed != 0;
    // v0.8.1 (user decision 2026-10-15): no in-person revive; Unity (medi-gel) is the only way.
    // v0.8.1: one medi-gel request per down episode; reset once the host is up again.
    if (HostShepardDead() || (!hostDown && !OtherPlayerDown())) { m_reviveSentThisDown = false; m_reviveRetryAtMs = 0; }
    else if (m_reviveSentThisDown && m_reviveRetryAtMs > 0 && now >= m_reviveRetryAtMs) {
        m_reviveRetryAtMs = 0;                       // still down 5 s later: one retry
        Log("SquadManager: someone is still down 5 s after our medi-gel; asking once more");
        m_reviveSentThisDown = false;
        SendReviveRequest(1, "Unity (retry)");
        m_reviveRetryAtMs = 0;                       // only one retry
    }

    // Downed pose of the host's Shepard on this machine.
    // v0.21.246 (E4574-1): below the world a ragdoll falls on without end (z -256573 in 24 s, then the game froze); without it the
    // host's transforms hold the copy, their last one too once they stop
    const bool fell = now - m_puppetFellMs < 2000.0;
    if (hostDown && fell && !m_puppetNoRagdoll) {
        m_puppetNoRagdoll = true;
        Log("SquadManager: our copy of the host's Shepard fell out of the world while he is down: no ragdoll, held at the host's place");
    } else if (!hostDown && !fell) m_puppetNoRagdoll = false;
    const bool wantRagdoll = hostDown && shep && shep != m_possessed && !m_puppetNoRagdoll && GameState::Get().Settings().downedRagdoll.load();
    if (wantRagdoll && m_ragdollPuppet != shep) {
        SetRagdoll(m_ragdollPuppet, nullptr, false, "Shepard's puppet");
        SetRagdoll(m_ragdollPuppet, shep, true, "Shepard's puppet");
    } else if (!wantRagdoll && m_ragdollPuppet) {
        SetRagdoll(m_ragdollPuppet, nullptr, false, "Shepard's puppet");
        // Snap back to the host's position right away (we skipped his transforms while he lay down).
    } else if (wantRagdoll && m_ragdollPuppet == shep) {
        KeepRagdollDown(shep, "Shepard's puppet", now);
    }

    UpdateShepardCopyHealth(shep, hostDown && shep && shep != m_possessed);
    UpdateDownedCopies();                        // v0.9.0 (5.1): other players' downed squadmates
    UpdateMedigel(now);
}

void SquadManager::UpdateShepardCopyHealth(APawn* shep, bool hostDown) {
    EngineBridge& eb = EngineBridge::Get();
    if (hostDown && GameState::Get().Settings().medigelRevive.load()) {
        if (m_hurtShepardCopy != shep) {
            eb.SetMin1Health(shep, true);
            m_hurtShepardCopy = shep;
            Log("SquadManager: our copy of Shepard held at 1 HP while he is down (Unity needs someone hurt)");
        }
        if (eb.GetHealth(shep) > 1.5f) eb.SetHealth(shep, 1.0f);
        return;
    }
    if (!m_hurtShepardCopy) return;
    APawn* p = m_hurtShepardCopy;
    m_hurtShepardCopy = nullptr;
    if (std::find(m_pawns.begin(), m_pawns.end(), p) == m_pawns.end()) return;   // gone with its world
    eb.SetMin1Health(p, false);
    const float maxH = eb.GetMaxHealth(p);
    const float h = m_hostVitals.health > 1.0f ? m_hostVitals.health : (maxH > 0.0f ? maxH * kRevivedHealthFraction : 100.0f);
    eb.SetHealth(p, h);
    Log("SquadManager: our copy of Shepard back to " + std::to_string(static_cast<int>(h)) + " HP");
}

void SquadManager::SendReviveRequest(uint8_t method, const char* why) {
    NetManager& net = NetManager::Get();
    // v0.8.1 (Cowork R4: a Unity cast sent "Unity cast" and 1.35 s later "Unity finished"): one request
    // per down episode, latched until the host's vitals say he is up; one retry after 5 s if still down.
    if (m_reviveSentThisDown) { Log(std::string("SquadManager: revive request (") + why + ") skipped: already sent for this down"); return; }
    m_reviveSentThisDown = true;
    m_reviveRetryAtMs = EngineBridge::NowMs() + 5000.0;
    m_lastReviveSentMs = EngineBridge::NowMs();
    ReviveRequestPacket p{};
    p.playerIndex = net.MySlot();
    p.method = method;
    p.targetSlot = kReviveEveryone;              // v0.9.0: Unity revives everyone who is down
    net.SendToHost(CH_COMBAT, p, true);
    Log(std::string("SquadManager: asked the host to revive Shepard (") + why + ")");
    GameState::Get().SetStatus("Medi-gel used: reviving Shepard...");
}

// The Unity power class: from the Unity power our copy of Shepard has (the class is loaded with it),
// else from the class index.
UClass* SquadManager::FindUnityClass() {
    EngineBridge& eb = EngineBridge::Get();
    for (APawn* p : { PawnForSlot(0), m_originalShepard }) {
        if (!p) continue;
        UObject* mgr = Field<UObject*>(p, BioPawn_PowerManager);
        if (!mgr) continue;
        auto& powers = Field<TArray<UObject*>>(mgr, PowerManager_Powers);
        for (int i = 0; powers.Data && i < powers.Count && i < 32; ++i) {
            UObject* power = powers.Data[i];
            if (!power) continue;
            const char* cls = eb.Name(eb.ClassOf(power));
            if (cls && strcmp(cls, kUnityClass) == 0) return eb.ClassOf(power);
        }
    }
    return eb.FindClass(kUnityClass);
}

// v0.8.0: the power index a pawn is casting right now (BioPawn.StartPowerCustomAction runs custom action
// 132 with CurrentPowerCustomAction = the power's PowerCustomActionID), 0 if none.
static int RunningPowerOf(APawn* pawn) {
    if (!pawn) return 0;
    return Field<int>(pawn, BioPawn_CurrentCustomAction) == BioPawn_CustomActionPower ? Field<int>(pawn, BioPawn_CurrentPowerCustomAction) : 0;
}

static UObject* FindPowerOfClass(APawn* pawn, UClass* cls) {
    if (!pawn || !cls) return nullptr;
    EngineBridge& eb = EngineBridge::Get();
    UObject* mgr = Field<UObject*>(pawn, BioPawn_PowerManager);
    if (!mgr) return nullptr;
    auto& powers = Field<TArray<UObject*>>(mgr, PowerManager_Powers);
    for (int i = 0; powers.Data && i < powers.Count && i < 32; ++i)
        if (powers.Data[i] && eb.ClassOf(powers.Data[i]) == cls) return powers.Data[i];
    return nullptr;
}

// v0.21.248 (E173-1): the pawn is still in a Unity cast that is no new request. Taking the power away during it leaves the pawn in the
// cast for good (RemovePower empties PowerCustomActions, CustomActionEnded finds nothing to stop). 5 s at most, then it is ended here.
bool SquadManager::UnityOldCastRuns(APawn* pawn, UObject* power, double now) {
    EngineBridge& eb = EngineBridge::Get();
    const int id = Field<int>(power, PowerAction_PowerCustomActionID);
    if (id == 0 || RunningPowerOf(pawn) != id) { m_unityOldCastMs = 0; return false; }
    if (m_unityOldCastMs <= 0) m_unityOldCastMs = now;
    if (now - m_unityOldCastMs < 5000.0) return true;
    m_unityOldCastMs = 0;
    Parms::NoParms np{};
    const bool called = eb.Call(pawn, "EndCustomAction", "BioPawn", &np);
    Log("SquadManager: " + eb.NameWithNumber(pawn) + "'s Unity cast still ran after 5 s: ended here (" +
        (!called ? "EndCustomAction FAILED" : "custom action now " + std::to_string(Field<int>(pawn, BioPawn_CurrentCustomAction))) + ")");
    return false;
}

void SquadManager::UpdateMedigel(double now) {
    EngineBridge& eb = EngineBridge::Get();
    // v0.9.0 (5.1): Unity also revives other players' downed squadmates (medi-gel only, as the base game).
    if (HostShepardDead()) { DropMedigel("the host's Shepard died", true); return; }   // v0.21.61: the host refuses every revive now
    const bool someoneDown = m_hostVitals.downed || OtherPlayerDown();
    const bool want = someoneDown && m_possessed && !m_myVitals.downed && GameState::Get().Settings().medigelRevive.load();
    if (!want) { DropMedigel(someoneDown ? "can't revive now" : "nobody is down", true); return; }
    if (m_unityPawn && m_unityPawn != m_possessed) DropMedigel("pawn changed");
    // v0.18.4 (WORKLIST_2026-10-20d S1.1): a cached power object can be freed with its pawn's power list
    if (m_unityPower && !eb.IsLiveObject(m_unityPower)) DropMedigel("the Unity power is gone");
    if (!IsLivePawn(m_possessed)) return;

    if (!m_unityPower) {
        if (now < m_unityRetryMs) return;
        m_unityRetryMs = now + 3000.0;
        UClass* cls = FindUnityClass();
        if (!cls) { Log("SquadManager: medi-gel revive unavailable (no Unity power class loaded)"); return; }
        UObject* power = FindPowerOfClass(m_possessed, cls);
        bool added = false;
        if (!power) {
            UObject* mgr = Field<UObject*>(m_possessed, BioPawn_PowerManager);
            if (!mgr) { Log("SquadManager: medi-gel revive unavailable (our squadmate has no power manager)"); return; }
            Parms::PowerByClass a{};
            a.PowerClass = cls;
            eb.Call(mgr, "AddPower", "SFXPowerManager", &a);
            power = a.ReturnValue ? static_cast<UObject*>(a.ReturnValue) : FindPowerOfClass(m_possessed, cls);
            added = power != nullptr;
        }
        if (!power) { Log("SquadManager: couldn't give Unity to " + eb.NameWithNumber(m_possessed)); return; }
        // Usable straight away: rank 1 or more, enabled, not cooling down.
        float& rank = Field<float>(power, PowerAction_Rank);
        if (rank < 1.0f) rank = 1.0f;
        Field<uint32_t>(power, PowerAction_bEnabledFlags) |= 1u;
        Field<float>(power, PowerAction_CurrentCooldownTime) = 0.0f;
        m_unityPawn = m_possessed;
        m_unityPower = power;
        m_unityAddedByUs = added;
        m_unityLastCooldown = 0.0f;
        m_unityLastFinished = Field<float>(power, CustomAction_LastFinishedTime);
        m_unityLastAction = RunningPowerOf(m_possessed);
        m_unityOldCastMs = m_unityLastAction != 0 && m_unityLastAction == Field<int>(power, PowerAction_PowerCustomActionID) ? now : 0;   // v0.21.248
        Log("SquadManager: Unity (medi-gel) is on " + eb.NameWithNumber(m_possessed) + "'s power wheel" +
            (added ? " (added)" : " (it already had it)") + ", action id " + std::to_string(Field<int>(power, PowerAction_PowerCustomActionID)));
        GameState::Get().SetStatus(m_hostVitals.downed ? "Shepard is down! Use Unity (medi-gel) from your power wheel to revive him."
                                                       : "A squadmate is down! Use Unity (medi-gel) from your power wheel.");
        return;
    }

    // v0.21.248 (E173-1): someone went down again during the last cast: its end is no new cast; afterwards Unity is ready as when given
    if (m_unityOldCastMs > 0) {
        if (UnityOldCastRuns(m_possessed, m_unityPower, now)) return;
        Field<float>(m_unityPower, PowerAction_CurrentCooldownTime) = 0.0f;
        m_unityLastCooldown = 0.0f;
        m_unityLastFinished = Field<float>(m_unityPower, CustomAction_LastFinishedTime);
        m_unityLastAction = RunningPowerOf(m_possessed);
        Log("SquadManager: the last Unity cast is over and someone is down again: Unity is ready");
        return;
    }

    // Cast detection: the cooldown starts, the custom action finishes, or the pawn runs it.
    const float cd = Field<float>(m_unityPower, PowerAction_CurrentCooldownTime);
    const float fin = Field<float>(m_unityPower, CustomAction_LastFinishedTime);
    const int act = RunningPowerOf(m_possessed);   // v0.8.0: powers run as action 132 + CurrentPowerCustomAction
    const int unityId = Field<int>(m_unityPower, PowerAction_PowerCustomActionID);
    const char* signal = nullptr;
    if (cd > 0.0f && m_unityLastCooldown <= 0.0f) signal = "Unity cooldown started";
    else if (fin != m_unityLastFinished && fin > 0.0f) signal = "Unity finished";
    else if (unityId != 0 && act == unityId && m_unityLastAction != unityId) signal = "Unity cast";
    m_unityLastCooldown = cd;
    m_unityLastFinished = fin;
    m_unityLastAction = act;
    if (signal) SendReviveRequest(1, signal);
}

// v0.6.0: our pawns carry the host's medi-gel count, so Unity on our wheel is greyed out when the squad
// has none, and whatever a cast takes from our copy is replaced by the host's next count.
void SquadManager::MirrorMedigel() {
    if (m_hostMedigel < 0) return;
    EngineBridge& eb = EngineBridge::Get();
    for (APawn* p : { m_possessed, m_originalShepard }) {
        if (!p || std::find(m_pawns.begin(), m_pawns.end(), p) == m_pawns.end()) continue;
        const int mine = eb.GetMedigel(p);
        if (mine < 0 || mine == m_hostMedigel) continue;
        eb.AdjustMedigel(p, m_hostMedigel - mine);
        LogDebug("SquadManager: medi-gel on " + eb.NameWithNumber(p) + " " + std::to_string(mine) + " -> " +
                 std::to_string(m_hostMedigel) + " (host)");
    }
}

void SquadManager::DropMedigel(const char* why, bool letCastEnd) {
    if (!m_unityPower && !m_unityPawn) return;
    EngineBridge& eb = EngineBridge::Get();
    APawn* pawn = m_unityPawn;
    UObject* power = m_unityPower;
    const bool remove = m_unityAddedByUs;
    if (remove && pawn && power && IsLivePawn(pawn) && eb.IsLiveObject(power) &&
        std::find(m_pawns.begin(), m_pawns.end(), pawn) != m_pawns.end()) {   // v0.21.248 (E173-1)
        if (letCastEnd) { if (UnityOldCastRuns(pawn, power, EngineBridge::NowMs())) return; }
        else if (Field<int>(power, PowerAction_PowerCustomActionID) != 0 && RunningPowerOf(pawn) == Field<int>(power, PowerAction_PowerCustomActionID)) {
            Parms::NoParms np{};
            eb.Call(pawn, "EndCustomAction", "BioPawn", &np);
        }
    }
    m_unityOldCastMs = 0;
    m_unityPawn = nullptr;
    m_unityPower = nullptr;
    m_unityAddedByUs = false;
    m_unityRetryMs = 0;
    if (!remove || !pawn || !power || !eb.IsLiveObject(power) || !IsLivePawn(pawn)) return;   // v0.18.4 (S1.1): freed ones
    if (std::find(m_pawns.begin(), m_pawns.end(), pawn) == m_pawns.end()) return;   // gone with its world
    UObject* mgr = Field<UObject*>(pawn, BioPawn_PowerManager);
    if (!mgr) return;
    Parms::RemovePower r{};
    r.PowerClass = eb.ClassOf(power);
    eb.Call(mgr, "RemovePower", "SFXPowerManager", &r);
    Log(std::string("SquadManager: Unity removed from ") + eb.NameWithNumber(pawn) + " (" + why + ")");
}

// ---------------------------------------------------------------------------
// Probe (single player, no session): BodyProbe commands "unity <op> [tag]".
//   op 0: list the target's powers (class, name, rank, enabled, cooldown, last finished)
//   op 1: give the target Unity (class taken from Shepard's Unity)
//   op 2: remove Unity from the target
//   op 3: ragdoll the target (InitRagdoll)        op 4: stand it up (TermRagdoll)
//   op 5: set bIsDowned on the target             op 6: clear bIsDowned
// ---------------------------------------------------------------------------
std::string SquadManager::ProbeUnity(APawn* target, int op) {
    EngineBridge& eb = EngineBridge::Get();
    if (!target) return "no target pawn";
    const std::string name = eb.NameWithNumber(target);
    UObject* mgr = Field<UObject*>(target, BioPawn_PowerManager);
    UClass* cls = nullptr;
    if (APawn* shep = eb.PlayerPawn()) {
        UObject* smgr = Field<UObject*>(shep, BioPawn_PowerManager);
        if (smgr) {
            auto& powers = Field<TArray<UObject*>>(smgr, PowerManager_Powers);
            for (int i = 0; powers.Data && i < powers.Count && i < 32; ++i) {
                const char* c = powers.Data[i] ? eb.Name(eb.ClassOf(powers.Data[i])) : nullptr;
                if (c && strcmp(c, kUnityClass) == 0) cls = eb.ClassOf(powers.Data[i]);
            }
        }
    }
    if (!cls) cls = eb.FindClass(kUnityClass);
    switch (op) {
    case 0: {
        if (!mgr) return name + ": no power manager";
        auto& powers = Field<TArray<UObject*>>(mgr, PowerManager_Powers);
        std::string out = name + " powers:";
        for (int i = 0; powers.Data && i < powers.Count && i < 32; ++i) {
            UObject* p = powers.Data[i];
            if (!p) continue;
            char line[256];
            snprintf(line, sizeof(line), "\n  %s name=%s id=%d rank=%.1f enabled=%u cd=%.2f fin=%.2f", eb.Name(eb.ClassOf(p)),
                     eb.FNameToString(Field<FNameRaw>(p, PowerAction_PowerName)).c_str(), Field<int>(p, PowerAction_PowerCustomActionID),
                     Field<float>(p, PowerAction_Rank), Field<uint32_t>(p, PowerAction_bEnabledFlags) & 1u,
                     Field<float>(p, PowerAction_CurrentCooldownTime), Field<float>(p, CustomAction_LastFinishedTime));
            out += line;
        }
        char tail[96];
        snprintf(tail, sizeof(tail), "\n  CurrentCustomAction=%d flagsE20=0x%X", Field<int>(target, BioPawn_CurrentCustomAction),
                 Field<uint32_t>(target, BioPawn_FlagsE20));
        return out + tail;
    }
    case 1: {
        if (!mgr || !cls) return "no power manager or no Unity class";
        Parms::PowerByClass a{};
        a.PowerClass = cls;
        const bool called = eb.Call(mgr, "AddPower", "SFXPowerManager", &a);
        UObject* p = static_cast<UObject*>(a.ReturnValue);
        if (p) { if (Field<float>(p, PowerAction_Rank) < 1.0f) Field<float>(p, PowerAction_Rank) = 1.0f; Field<uint32_t>(p, PowerAction_bEnabledFlags) |= 1u; }
        return name + ": AddPower(Unity) " + (called ? "called" : "refused") + (p ? ", power " + eb.NameWithNumber(p) : ", no power returned");
    }
    case 2: {
        if (!mgr || !cls) return "no power manager or no Unity class";
        Parms::RemovePower r{};
        r.PowerClass = cls;
        eb.Call(mgr, "RemovePower", "SFXPowerManager", &r);
        return name + ": RemovePower(Unity) -> " + std::to_string(r.ReturnValue);
    }
    case 3: case 4: {
        Parms::BoolReturn r{};
        const bool called = eb.Call(target, op == 3 ? "InitRagdoll" : "TermRagdoll", "BioPawn", &r);
        return name + (op == 3 ? ": InitRagdoll " : ": TermRagdoll ") + (called ? std::to_string(r.ReturnValue) : "refused");
    }
    case 5: Field<uint32_t>(target, BioPawn_FlagsE20) |= BioPawn_bIsDowned; return name + ": bIsDowned set";
    case 6: Field<uint32_t>(target, BioPawn_FlagsE20) &= ~BioPawn_bIsDowned; return name + ": bIsDowned cleared";
    default: return "unknown op";
    }
}

// Probe: log every change of the target's Unity power state and current custom action.
void SquadManager::ProbeUnityWatch(APawn* target) {
    static APawn* lastTarget = nullptr;
    static float lastCd = -1, lastFin = -1;
    static int lastAct = -1;
    if (!target) return;
    EngineBridge& eb = EngineBridge::Get();
    UObject* power = nullptr;
    UObject* mgr = Field<UObject*>(target, BioPawn_PowerManager);
    if (mgr) {
        auto& powers = Field<TArray<UObject*>>(mgr, PowerManager_Powers);
        for (int i = 0; powers.Data && i < powers.Count && i < 32; ++i) {
            const char* c = powers.Data[i] ? eb.Name(eb.ClassOf(powers.Data[i])) : nullptr;
            if (c && strcmp(c, kUnityClass) == 0) power = powers.Data[i];
        }
    }
    const float cd = power ? Field<float>(power, PowerAction_CurrentCooldownTime) : -2.0f;
    const float fin = power ? Field<float>(power, CustomAction_LastFinishedTime) : -2.0f;
    const int act = Field<int>(target, BioPawn_CurrentCustomAction);
    const bool cdEdge = (cd > 0.0f) != (lastCd > 0.0f);
    if (target != lastTarget || cdEdge || fin != lastFin || act != lastAct) {
        char line[200];
        snprintf(line, sizeof(line), "BodyProbe: unitywatch %s: unity=%s cd=%.2f fin=%.2f action=%d flagsE20=0x%X",
                 eb.NameWithNumber(target).c_str(), power ? "yes" : "no", cd, fin, act, Field<uint32_t>(target, BioPawn_FlagsE20));
        Log(line);
    }
    lastTarget = target; lastCd = cd; lastFin = fin; lastAct = act;
}

} // namespace ME3Coop

namespace ME3Coop {

// v0.7.1 probes (Cowork's single-PC run could not get the host down or reach Unity).
void SquadManager::ProbeDownHost() {
    EngineBridge& eb = EngineBridge::Get();
    std::string why;
    if (!NetManager::Get().IsHost()) why = "not the host (sim host 1 first)";
    else if (NetManager::Get().ConnectedClientCount() == 0) why = "no (simulated) client";
    else if (!eb.InMission()) why = "not in a mission";
    else if (!GameState::Get().Settings().hostRevive.load()) why = "the co-op revive setting is off";
    else if (m_hostDowned) why = "Shepard is already down";
    if (!why.empty()) { Log("SquadManager: downhost: " + why); return; }
    m_forceDown = true;
    Log("SquadManager: downhost: Shepard goes down on the next health check (inject claim from=1 squad=<name> keeps a player 'up')");
}

void SquadManager::ProbeCastUnity() {
    EngineBridge& eb = EngineBridge::Get();
    if (!m_possessed || !m_unityPower || eb.IsPendingKill(m_unityPower)) {
        Log("SquadManager: castunity: Unity is not on our squadmate's wheel (the host must be down, inject vitals slot=0 downed=1)");
        return;
    }
    CombatSync::Get().CastOwnPower(Field<FNameRaw>(m_unityPower, PowerAction_PowerName), "Unity", "castunity");
}

} // namespace ME3Coop

namespace ME3Coop {

// v0.9.0 (5.1): another player (not the host, not us) is down according to the host's vitals.
bool SquadManager::OtherPlayerDown() const {
    const uint8_t me = NetManager::Get().MySlot();
    for (uint8_t s = 1; s < kMaxPlayers; ++s)
        if (s != me && m_haveVitals[s] && m_allVitals[s].downed) return true;
    return false;
}

// Unity only casts when someone in our local squad is hurt (ShouldUsePower). Our copies of other
// players' squadmates are puppets at full health, so hold a downed player's copy at 1 HP, as we do for
// the downed host's Shepard copy, and give it back when they are up.
void SquadManager::UpdateDownedCopies() {
    EngineBridge& eb = EngineBridge::Get();
    const uint8_t me = NetManager::Get().MySlot();
    std::vector<APawn*> want;
    if (GameState::Get().Settings().medigelRevive.load()) {
        for (uint8_t s = 1; s < kMaxPlayers; ++s) {
            if (s == me || !m_haveVitals[s] || !m_allVitals[s].downed || m_claims[s] == SquadmateID::None) continue;
            if (APawn* p = FindCompanion(m_claims[s])) want.push_back(p);
        }
    }
    for (APawn* p : want) {
        if (std::find(m_hurtCopies.begin(), m_hurtCopies.end(), p) == m_hurtCopies.end()) {
            eb.SetMin1Health(p, true);
            m_hurtCopies.push_back(p);
            Log("SquadManager: our copy of " + eb.NameWithNumber(p) + " held at 1 HP while that player is down (Unity needs someone hurt)");
        }
        if (eb.GetHealth(p) > 1.5f) eb.SetHealth(p, 1.0f);
    }
    for (auto it = m_hurtCopies.begin(); it != m_hurtCopies.end();) {
        APawn* p = *it;
        if (std::find(want.begin(), want.end(), p) != want.end()) { ++it; continue; }
        it = m_hurtCopies.erase(it);
        if (std::find(m_pawns.begin(), m_pawns.end(), p) == m_pawns.end()) continue;   // gone with its world
        eb.SetMin1Health(p, false);
        const float maxH = eb.GetMaxHealth(p);
        eb.SetHealth(p, maxH > 0.0f ? maxH : 100.0f);
        Log("SquadManager: our copy of " + eb.NameWithNumber(p) + " back to full health (that player is up)");
    }
}

} // namespace ME3Coop
