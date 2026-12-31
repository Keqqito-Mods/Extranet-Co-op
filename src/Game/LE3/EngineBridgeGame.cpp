// v0.16.0 (ME1/ME2 port, step 2): ME3's half of EngineBridge, the game layer's engine adapter. The ProcessEvent
// detour (what ME3 intercepts), health/shields/AI/damage on BioPawn and the SFX modules, difficulty, plot and
// medi-gel, saves and the main menu. Moved here unchanged from EngineBridge.cpp (v0.15.1); the generic UE3 part
// stays in src/Game/Common/EngineBridge.cpp.
#include "EngineBridge.hpp"

#include <unordered_map>
#include <unordered_set>

#include <algorithm>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>

#include "Core/Log.hpp"
#include "EngineHook.hpp"
#include "GameState.hpp"
#include "CombatSync.hpp"
#include "CoopHud.hpp"
#include "CoopRegen.hpp"
#include "CutsceneWatch.hpp"
#include "KismetSync.hpp"
#include "GalaxyHelm.hpp"
#include "OpNet.hpp"
#include "MissionIntro.hpp"
#include "PowerPets.hpp"
#include "SaveSync.hpp"
#include "ShieldLayers.hpp"
#include "SquadManager.hpp"
#include "StoreSync.hpp"
#include "WorldSync.hpp"
#include "Network/NetManager.hpp"

namespace ME3Coop {

using namespace Sdk;

// ===========================================================================
// ProcessEvent detour (what ME3 watches)
// ===========================================================================
struct EngineBridge::HookState {
    std::atomic<uint32_t> startFireName{ 0xFFFFFFFFu };
    std::atomic<uint32_t> stopFireName{ 0xFFFFFFFFu };
    std::atomic<uint32_t> updateCameraName{ 0xFFFFFFFFu };
    // v0.4.5: the conversation wheel's input events (BioSFHandler_Conversation.SelectEntry /
    // SelectInterrupt, called from the GFx movie through ProcessEvent).
    std::atomic<UFunction*> selectEntryFn{ nullptr };
    std::atomic<UFunction*> selectInterruptFn{ nullptr };
    std::atomic<UFunction*> updateConvOptionsFn{ nullptr };   // v0.6.0: post-call, hide the client's wheel
    std::atomic<uint32_t> exBuyName{ 0xFFFFFFFFu };   // v0.14.0: SFXGUI_Store.ExBuy (client purchases go through the host)
    // v0.6.0: BioPlayerController.HenchmanOrder* events (UsePower, AttackTarget, Follow, HoldPosition),
    // fired by the native squad-command and power-wheel code. First parm is the ordered Pawn.
    std::atomic<uint32_t> henchOrderNames[4] = { { 0xFFFFFFFFu }, { 0xFFFFFFFFu }, { 0xFFFFFFFFu }, { 0xFFFFFFFFu } };
    std::atomic<UFunction*> fsmaTakeDamageFn{ nullptr };   // v0.17.0 (P4.5): FracturedStaticMeshActor.TakeDamage
    std::atomic<uint32_t> takeDamageName{ 0xFFFFFFFFu };     // v0.17.0: any TakeDamage (diagnostic for "glass" actors)
    std::atomic<uint32_t> activatedName{ 0xFFFFFFFFu };      // v0.18.0 (P2.2): SequenceOp.Activated (Kismet op inputs)
    std::atomic<uint32_t> onTeleportName{ 0xFFFFFFFFu };     // v0.18.92 (census C4): Actor.OnTeleport (SeqAct_Teleport's handler)
    std::atomic<uint32_t> onPossessName{ 0xFFFFFFFFu };      // v0.21.256: Controller.OnPossess (SeqAct_Possess's handler)
    std::atomic<UFunction*> elevatorGoFn{ nullptr };          // v0.18.0 (P4.4): SFXGUI_Elevator.ExGo
    std::atomic<UFunction*> galaxyInputFn{ nullptr };         // v0.18.129: BioSFHandler_GalaxyMap.HandleInputEvent (the pad)
    std::atomic<UFunction*> pcGalaxyInputFn{ nullptr };       // v0.18.129: BioSFHandler_PCGalaxyMap.HandleInputEvent (mouse)
    std::atomic<UFunction*> reaperCaughtFn{ nullptr };        // v0.21.2: SFXSystem.ReaperCaughtPlayer (a timer's call: the chase's game over)
    std::atomic<UFunction*> selectGalaxyItemFn{ nullptr };    // v0.21.4 (G1): BioSFHandler_GalaxyMap.SelectGalaxyItem (an orbit's landing)
    // v0.18.2 (P8, functrace run 000066/000067): the squad screen's confirm box answer (a delegate, so ProcessEvent) and
    // the outfit choice Flash sends with a pick.
    std::atomic<UFunction*> finalizePartyFn{ nullptr };       // SFXGUI_TeamSelect.FinalizeParty(bAPressed, nContext)
    std::atomic<UFunction*> selectAppearanceFn{ nullptr };    // SFXGUI_TeamSelect.ExSelectAppearance(HenchId, AppearanceId)
    std::atomic<UFunction*> hudTargetFn{ nullptr };           // v0.18.6 (T7.5): SFXSFHandler_HUD.UpdateTargetStatusDisplay
    std::atomic<UFunction*> hudResistFn{ nullptr };           // v0.18.11 (F4): SFXSFHandler_HUD.UpdateResistanceDisplay (the native's own calls)
    std::atomic<UFunction*> regenFullFn{ nullptr };           // v0.18.6 (D-b): SFXModule_DamageParty.RegenFullHealth (a timer)
    std::atomic<UFunction*> dotDamageFn{ nullptr };           // v0.18.10 (B6): SFXGameEffect_DamageOverTime.DoDamage (a timer)
    std::atomic<UFunction*> loadFromCbFn{ nullptr };          // v0.18.21 (S4): SFXEngine.LoadSaveFromCallback (the Load menu's delegate)
    // v0.21.62 (R2412-1): SFXGame.SpawnPlayerForResume, an event only SFXEngine.FastResumeGame's native calls, and the world epoch
    // it last ran in (0 = none waiting)
    std::atomic<UFunction*> resumeSpawnFn{ nullptr };
    std::atomic<uint64_t> resumedInEpoch{ 0 };
    std::atomic<UFunction*> turretSpawnFn{ nullptr };         // v0.18.38 (L2): SFXPowerCustomAction_SentryTurret.DelayedSpawn (a timer)
    // v0.18.47 (000578, W46-1): BioPawn.Tick, and the pawn whose Tick is dropped (SquadManager::FireBlockTick)
    std::atomic<UFunction*> bioPawnTickFn{ nullptr };
    std::atomic<UObject*> noFireInputPawn{ nullptr };
    std::atomic<UObject*> noFireDownPawn{ nullptr };   // v0.21.165 (E3955-1)
    std::atomic<uint32_t> fellOutName{ 0xFFFFFFFFu };        // v0.21.171 (E3981-1): Actor.FellOutOfWorld / OutsideWorldBounds
    std::atomic<uint32_t> outOfBoundsName{ 0xFFFFFFFFu };
    std::atomic<uint32_t> triggerTouchName{ 0xFFFFFFFFu };   // v0.21.173 (E4059-1): BioTriggerStream.Touch / UnTouch
    std::atomic<uint32_t> triggerUntouchName{ 0xFFFFFFFFu };
    std::atomic<UObject*> observedPC{ nullptr };
    std::atomic<UObject*> observedCamera{ nullptr };
};
static EngineBridge::HookState g_hook;

// v0.21.236 (E4538-1): the weapons on a pawn's body: "<weapon actor> on <bone>[ (hidden)], ..."
std::string WeaponsOnBody(UObject* pawn) {
    EngineBridge& eb = EngineBridge::Get();
    UObject* mesh = pawn && eb.IsLiveObject(pawn) && eb.IsA(pawn, "Pawn") ? Field<UObject*>(pawn, Pawn_Mesh) : nullptr;
    if (!mesh || !eb.IsLiveObject(mesh)) return "no body";
    auto& at = Field<TArray<uint8_t>>(mesh, SkelComp_Attachments);
    std::string s;
    for (int i = 0; at.Data && i < std::min(at.Count, 64); ++i) {
        const uint8_t* a = at.Data + static_cast<size_t>(i) * Attachment_Stride;
        UObject* c = *reinterpret_cast<UObject* const*>(a);
        if (!c || !eb.IsLiveObject(c) || !eb.IsA(c, "SkeletalMeshComponent")) continue;
        UObject* owner = Field<UObject*>(c, Object_Outer);
        if (!owner || !eb.IsLiveObject(owner) || !eb.IsA(owner, "SFXWeapon")) continue;
        s += (s.empty() ? "" : ", ") + eb.NameWithNumber(owner) + " on " + eb.FNameToString(*reinterpret_cast<const FNameRaw*>(a + Attachment_BoneName)) +
             ((Field<uint32_t>(c, PrimComp_HiddenFlags) & PrimComp_bHidden) ? " (hidden)" : "");
    }
    return s.empty() ? "no weapon" : s;
}

// v0.21.237 (E4542-1, me3-qa 004542, a client crash at exe+0xAD7DF3): the lines playing now (BioWorldInfo.m_aCurrentFaceOnlyVOs). One whose
// level was unloaded while it played leaves an empty entry, and the next ambient talk's IsAmbientOKToStart reads through it.
static void PruneFaceOnlyVOs() {
    EngineBridge& eb = EngineBridge::Get();
    UObject* wi = eb.WorldInfo();
    if (!eb.IsOnGameThread() || !wi || !eb.IsLiveObject(wi) || !eb.IsA(wi, "BioWorldInfo")) return;
    auto& vos = Field<TArray<UObject*>>(wi, BioWorldInfo_CurrentFaceOnlyVOs);
    if (!vos.Data || vos.Count <= 0 || vos.Count > 256) return;
    int kept = 0;
    const int had = vos.Count;
    for (int i = 0; i < had; ++i) {
        UObject* o = vos.Data[i];
        if (!o || !eb.IsLiveObject(o) || eb.IsPendingKill(o)) continue;
        vos.Data[kept++] = o;
    }
    if (kept == had) return;
    vos.Count = kept;
    static int s_logs = 0;
    if (s_logs++ < 40)
        Log("EngineBridge: " + std::to_string(had - kept) + " of " + std::to_string(had) + " playing line(s) went with their level; taken off the game's list (it crashes on them)");
}

// v0.21.236 (E4538-1): what a scene's prop track (BioEvtSysTrackProp) gives Shepard's hand and takes from it. All three are events the
// engine's native code calls; after the call.
static std::atomic<UFunction*> g_propFn[3];
static void NoteSceneProp(int which, const void* parms) {
    EngineBridge& eb = EngineBridge::Get();
    if (!parms || !eb.IsOnGameThread()) return;
    UObject* actor = nullptr;
    std::string what;
    if (which == 2) {
        const auto* p = static_cast<const Parms::PropUnequipWeapon*>(parms);
        actor = static_cast<UObject*>(p->pActor);
        what = "takes away a weapon (spawned for it: " + std::to_string(p->nSpawned) + ")";
        UObject* w = static_cast<UObject*>(p->pWeaponIn);        // v0.21.238: which one (004543: not the one that stayed)
        what += !w ? ": none" : !eb.IsLiveObject(w) ? ": a dead object" : ": " + eb.NameWithNumber(w) + (eb.IsPendingKill(w) ? " (destroyed)" : " (alive)");
    } else {
        const auto* p = static_cast<const Parms::PropWeaponForInst*>(parms);
        UObject* store = static_cast<UObject*>(p->pStore);
        UObject* cls = static_cast<UObject*>(p->cWeapon);
        if (!store || !eb.IsLiveObject(store)) return;
        actor = eb.IsA(store, "BioEvtSysTrackPropInst") ? Field<UObject*>(store, ActorTrackInst_Actor) : store;
        what = std::string(which == 0 ? "gives " : "takes away ") + (cls && eb.IsLiveObject(cls) ? std::string(eb.Name(cls)) : "(the held one)") +
               " (" + eb.NameWithNumber(store) + ")";
    }
    if (!actor || !eb.IsLiveObject(actor) || !eb.IsA(actor, "SFXPawn_Player")) return;
    static int s_logs = 0;
    if (s_logs++ >= 200) return;
    Log("EngineBridge: a scene's prop track " + what + ", " + eb.NameWithNumber(actor) + "; on the body now: " + WeaponsOnBody(actor));
}

// v0.21.236 (E4538-2): the clone's armour is made blue when the local player's has red stripes. On a client the local player is the
// squadmate it plays: the op runs with our copy of the host's Shepard as the controller's pawn, put back right after the call.
static bool TintCloneAsShepard(UObject* op, UFunction* function, void* parms, void* result) {
    EngineBridge& eb = EngineBridge::Get();
    if (!eb.IsOnGameThread() || !NetManager::Get().IsClient() || strcmp(eb.Name(eb.ClassOf(op)), "SFXSeqAct_TintCloneArmor") != 0) return false;
    UObject* pc = g_hook.observedPC.load();
    APawn* shep = SquadManager::Get().HostShepardPuppet();
    if (!pc || !eb.IsLiveObject(pc)) return false;
    UObject* mine = Field<UObject*>(pc, Controller_Pawn);
    const bool swap = shep && shep != mine && eb.IsLiveObject(shep) && !eb.IsPendingKill(shep) && eb.IsA(shep, "SFXPawn_Player");
    static int s_logs = 0;
    if (s_logs++ < 20)
        Log("EngineBridge: " + eb.FullPath(op, 10) + " picks the clone's armour colours; the player here is " + (mine ? eb.NameWithNumber(mine) : std::string("None")) +
            (swap ? " -> the host's Shepard " + eb.NameWithNumber(shep) : std::string(", left as it is")));
    if (!swap) return false;
    Field<UObject*>(pc, Controller_Pawn) = shep;
    EngineHook::g_origProcessEvent(op, function, parms, result);
    Field<UObject*>(pc, Controller_Pawn) = mine;
    return true;
}

// v0.21.171 (E3981-1, me3-qa 003981: CRITICAL MISSION FAILURE on the client in the clone's end scene, 0.7 s after the lend put it into
// its Shepard): SFXPawn_Player.FellOutOfWorld and OutsideWorldBounds run KillAndFreeze, which calls Died whatever the minimum-health and
// no-damage flags say, and the player squad's Died is the game over. The dump had that body Dying by SFXDamageType_Suicide with a zero
// hit location, KillAndFreeze's own values. On a client that body is the host's Shepard: the host's transforms place it, only the host's
// game decides its death. Both events are native-called, so they pass here. True = refused.
static bool RefuseShepardFallDeath(UObject* pawn, bool fell) {
    EngineBridge& eb = EngineBridge::Get();
    if (!eb.IsOnGameThread() || !NetManager::Get().IsClient() || !eb.IsA(pawn, "SFXPawn_Player")) return false;
    Field<FVector>(pawn, Actor_Velocity) = FVector{ 0.0f, 0.0f, 0.0f };   // no speed gained while it waits for its place
    SquadManager::Get().NoteShepardCopyFell();   // v0.21.246 (E4574-1): a ragdoll keeps its own speed
    static double s_lastMs = -1.0e9;
    static int s_logs = 0, s_more = 0;
    const double now = EngineBridge::NowMs();
    if (s_logs >= 60 || now - s_lastMs < (s_more > 0 && s_logs > 3 ? 30000.0 : 2000.0)) { ++s_more; return true; }   // v0.21.250: 30 s
    s_lastMs = now;
    ++s_logs;
    const FVector at = Field<FVector>(pawn, Actor_Location);
    UObject* base = Field<UObject*>(pawn, Actor_Base);
    char where[96];
    snprintf(where, sizeof(where), "(%.0f, %.0f, %.0f), physics %d", at.X, at.Y, at.Z, static_cast<int>(Field<uint8_t>(pawn, Actor_Physics)));
    Log("EngineBridge: our copy of the host's Shepard " + eb.NameWithNumber(pawn) + (fell ? " fell out of the world at " : " is outside the world's bounds at ") +
        where + ", base " + (base ? eb.NameWithNumber(base) : std::string("none")) + (pawn == eb.PlayerPawn() ? ", we are in it" : ", we aren't in it") +
        ": the game's death for that is refused here (the host's game decides)" + (s_more ? "; " + std::to_string(s_more) + " more since the last line" : std::string()));
    s_more = 0;
    return true;
}

// v0.21.173 (E4059-1, me3-qa 004059, 003674, 003343: the client lost 75 s of the thresher maw's scene on Tuchanka): that scene's matinee
// (BioD_Kro002_910Maw Fight_pt2.SeqAct_Interp_8) holds Shepard at (0, 0, 0), outside the arena's BioTriggerStream_26/_22, the only ones
// that keep the scene's own level. 10 to 27 s in, the client's levels changed to the boss road's, 910Maw and its matinee went with them.
// UnTouch (SFXGame.txt #21515) is native-called, so it passes here, and runs the native DoUntouch. A place a scene gives the host's
// Shepard copy isn't a player's walk: what it leaves meanwhile streams nothing out (ME2's rule, v0.21.216; there a trigger left stays its
// tier's current one until another is touched). The levels follow the host as before. True = refused.
static bool KeepLevelsInScene(UObject* trigger, UObject* other, bool leaves) {
    EngineBridge& eb = EngineBridge::Get();
    if (!other || !eb.IsOnGameThread() || !NetManager::Get().IsClient() || !eb.InMission()) return false;
    if (!eb.IsA(trigger, "BioTriggerStream")) return false;
    // v0.21.206 (E4353-1: a level of Grunt's mission left the client's game with nobody named): our own squadmate's touches, log only
    if (other == static_cast<UObject*>(SquadManager::Get().PossessedPawn())) {
        static uint64_t s_ownEpoch = 0;
        static int s_ownLogs = 0;
        if (s_ownEpoch != eb.WorldEpoch()) { s_ownEpoch = eb.WorldEpoch(); s_ownLogs = 0; }
        if (s_ownLogs++ < 60) {
            const FVector at = Field<FVector>(other, Actor_Location);
            char where[64];
            snprintf(where, sizeof(where), "(%.0f, %.0f, %.0f)", at.X, at.Y, at.Z);
            Log("EngineBridge: our " + eb.NameWithNumber(other) + (leaves ? " left " : " entered ") + eb.FullPath(trigger, 12) + " at " + where);
        }
        return false;
    }
    if (!eb.IsA(other, "SFXPawn_Player")) return false;
    // this game's own state: WorldSync::LocalCinematic is set on the host only. Modes: 7 conversation, 8 cutscene, 10 movie
    const int mode = eb.CurrentGameMode();
    UObject* pc = eb.PC();
    const bool scene = mode == 7 || mode == 8 || mode == 10 || (pc && (Field<uint32_t>(pc, PC_Flags77C) & PC_bCinematicMode));
    // v0.21.226 (E4477-1, me3-qa 004482, also 004477 and 004478): a scene may park the host's Shepard at the world's origin (Earth's walk from
    // 16.6 s on; E4469-3's 'was falling' there is the same). BioD_ProEar.BioTriggerStream_0 reaches over it: the copy that follows entered it, the
    // client's levels changed to a much later part's and the scene's own level went. Nobody walks at the origin: that entry streams nothing.
    static uint64_t s_parkEpoch = 0;
    static std::vector<UObject*> s_parked;             // triggers whose entry was refused: their leave is no leave either; compared only
    if (s_parkEpoch != eb.WorldEpoch()) { s_parkEpoch = eb.WorldEpoch(); s_parked.clear(); }
    const FVector spot = Field<FVector>(other, Actor_Location);
    const auto parkedIn = std::find(s_parked.begin(), s_parked.end(), trigger);
    bool parked = false;
    if (leaves) {
        parked = parkedIn != s_parked.end();
        if (parked) s_parked.erase(parkedIn);
    } else if (std::fabs(spot.X) < 1.0f && std::fabs(spot.Y) < 1.0f && std::fabs(spot.Z) < 1.0f && (scene || WorldSync::Get().HostInCinematic())) {
        parked = true;
        if (parkedIn == s_parked.end()) s_parked.push_back(trigger);
    } else if (parkedIn != s_parked.end()) s_parked.erase(parkedIn);
    const bool refuse = parked || (leaves && scene);
    static uint64_t s_epoch = 0;
    static int s_logs = 0;
    if (s_epoch != eb.WorldEpoch()) { s_epoch = eb.WorldEpoch(); s_logs = 0; }
    if (s_logs < 60) {
        ++s_logs;
        const FVector at = Field<FVector>(other, Actor_Location);
        char where[64];
        snprintf(where, sizeof(where), "(%.0f, %.0f, %.0f)", at.X, at.Y, at.Z);
        Log("EngineBridge: our copy of the host's Shepard " + eb.NameWithNumber(other) + (leaves ? " left " : " entered ") + eb.FullPath(trigger, 12) + " at " + where +
            (other == eb.PlayerPawn() ? ", we are in it" : ", we aren't in it") + (scene ? ", a scene plays here" : ", no scene here") + " (game mode " + std::to_string(mode) + ")" +
            (parked ? ": a scene's parking spot, streams nothing" : refuse ? ": its levels stay" : ": let through"));
    }
    return refuse;
}

namespace EngineHook {
void GameDetour(UObject* object, UFunction* function, void* parms, void* result) {
    if (function && object) {
        // v0.18.47 (000578, W46-1): BioPawn.Tick only runs HandleWeaponFiring, which fires the pawn's weapon while its
        // Controller's bFire is set; the host's Shepard copy here still names our PC after we possess our squadmate
        if ((object == g_hook.noFireInputPawn.load(std::memory_order_relaxed) || object == g_hook.noFireDownPawn.load(std::memory_order_relaxed)) &&
            function == g_hook.bioPawnTickFn.load(std::memory_order_relaxed)) return;
        const FNameRaw fname = Field<FNameRaw>(function, Object_Name);
        const bool tick = IsPlayerTick(function, fname);
        if (tick) {
            float dt = parms ? *reinterpret_cast<float*>(parms) : 0.016f;
            EngineBridge::Get().OnPlayerTick(object, dt);
        } else if (object == g_hook.observedPC.load(std::memory_order_relaxed) && fname.Number == 0 &&
                   (fname.Index == g_hook.startFireName.load(std::memory_order_relaxed) ||
                    fname.Index == g_hook.stopFireName.load(std::memory_order_relaxed))) {
            EngineBridge::Get().OnProcessEventObserved(object, function, parms);
        } else if (parms && object == g_hook.observedPC.load(std::memory_order_relaxed) && fname.Number == 0 &&
                   (fname.Index == g_hook.henchOrderNames[0].load(std::memory_order_relaxed) ||
                    fname.Index == g_hook.henchOrderNames[1].load(std::memory_order_relaxed) ||
                    fname.Index == g_hook.henchOrderNames[2].load(std::memory_order_relaxed) ||
                    fname.Index == g_hook.henchOrderNames[3].load(std::memory_order_relaxed))) {
            if (!EngineBridge::Get().OnHenchmanOrder(function, parms)) return;   // swallowed (void event)
        } else if (parms && (function == g_hook.selectEntryFn.load(std::memory_order_relaxed) ||
                             function == g_hook.selectInterruptFn.load(std::memory_order_relaxed))) {
            const bool interrupt = function == g_hook.selectInterruptFn.load(std::memory_order_relaxed);
            if (!EngineBridge::Get().OnConversationInput(object, interrupt, parms)) return;   // swallowed
        } else if (parms && fname.Number == 0 && fname.Index == g_hook.exBuyName.load(std::memory_order_relaxed)) {
            if (!EngineBridge::Get().OnStoreBuy(object, parms)) return;   // v0.14.0: a client buys through the host
        } else if (fname.Number == 0 && fname.Index == g_hook.activatedName.load(std::memory_order_relaxed)) {
            const bool runIt = EngineBridge::Get().OnSeqOpActivated(object);   // v0.18.0: the input's impulse is still set
            OpNet::Note(object, !runIt);                                    // v0.18.94 (census #4): counted, skipped or not
            if (!runIt) return;
            if (TintCloneAsShepard(object, function, parms, result)) return;   // v0.21.236 (E4538-2)
        } else if (fname.Number == 0 && (fname.Index == g_hook.fellOutName.load(std::memory_order_relaxed) ||
                                         fname.Index == g_hook.outOfBoundsName.load(std::memory_order_relaxed))) {
            if (RefuseShepardFallDeath(object, fname.Index == g_hook.fellOutName.load(std::memory_order_relaxed))) return;   // v0.21.171
        } else if (parms && fname.Number == 0 && (fname.Index == g_hook.triggerTouchName.load(std::memory_order_relaxed) ||
                                                  fname.Index == g_hook.triggerUntouchName.load(std::memory_order_relaxed))) {
            if (KeepLevelsInScene(object, *static_cast<UObject**>(parms),
                                  fname.Index == g_hook.triggerUntouchName.load(std::memory_order_relaxed))) return;   // v0.21.173
        } else if (parms && fname.Number == 0 && fname.Index == g_hook.onTeleportName.load(std::memory_order_relaxed)) {
            if (EngineBridge::Get().IsOnGameThread() && !KismetSync::Get().OnTeleportHandler(object, parms)) return;   // v0.18.92 (C4)
        } else if (parms && fname.Number == 0 && fname.Index == g_hook.onPossessName.load(std::memory_order_relaxed)) {
            if (EngineBridge::Get().IsOnGameThread() && SquadManager::Get().SkipOwnGun(object, *static_cast<UObject**>(parms))) return;   // v0.21.256
        } else if (parms && (function == g_hook.galaxyInputFn.load(std::memory_order_relaxed) ||
                             function == g_hook.pcGalaxyInputFn.load(std::memory_order_relaxed))) {
            if (EngineBridge::Get().IsOnGameThread() && !GalaxyHelm::Get().OnMapInput(object, parms)) return;   // v0.18.129: a pilot's landing asks the host
        } else if (function == g_hook.reaperCaughtFn.load(std::memory_order_relaxed)) {
            if (EngineBridge::Get().IsOnGameThread() && !GalaxyHelm::Get().OnReaperCaught(object)) return;      // v0.21.2: no game over for a client pilot
        } else if (function == g_hook.selectGalaxyItemFn.load(std::memory_order_relaxed)) {
            if (EngineBridge::Get().IsOnGameThread() && !GalaxyHelm::Get().OnSelectGalaxyItem(object)) return;  // v0.21.4 (G1): an orbit's landing asks the host
        } else if (parms && function == g_hook.elevatorGoFn.load(std::memory_order_relaxed)) {
            EngineBridge::Get().OnElevatorGo(object, parms);              // v0.18.0 (P4.4)
        } else if (parms && (function == g_hook.finalizePartyFn.load(std::memory_order_relaxed) ||
                             function == g_hook.selectAppearanceFn.load(std::memory_order_relaxed))) {
            const bool finalize = function == g_hook.finalizePartyFn.load(std::memory_order_relaxed);
            if (!EngineBridge::Get().OnTeamSelectCall(object, finalize, parms)) return;   // v0.18.2 (P8): held or refused
        } else if (parms && function == g_hook.hudTargetFn.load(std::memory_order_relaxed)) {
            if (!CombatSync::Get().OnHudTarget(parms)) return;            // v0.18.6 (T7.5): the host's numbers; v0.18.10 (B2): our own target
        } else if (parms && function == g_hook.hudResistFn.load(std::memory_order_relaxed)) {
            CombatSync::Get().OnHudResistances(object, parms);                 // v0.18.11 (F4): the bars get the host's numbers too
        } else if (function == g_hook.regenFullFn.load(std::memory_order_relaxed)) {
            if (!CoopRegen::Get().OnRegenFullHealth(object)) return;       // v0.18.6 (D-b): a player's squadmate refills gradually
        } else if (parms && function == g_hook.loadFromCbFn.load(std::memory_order_relaxed)) {
            const auto* a = static_cast<const Parms::LoadSaveFromCallback*>(parms);   // v0.18.21 (S4): a load starts now
            if (a->Flags & Parms::SaveCommandArgs_bSuccess)
                SaveSync::Get().OnLoadStarting(EngineBridge::FStringToUtf8(a->Descriptor.Career), a->Descriptor.Type, a->Descriptor.Index);
        } else if (function == g_hook.resumeSpawnFn.load(std::memory_order_relaxed)) {
            if (EngineBridge::Get().IsOnGameThread()) g_hook.resumedInEpoch.store(EngineBridge::Get().WorldEpoch());   // v0.21.62
        } else if (function == g_hook.turretSpawnFn.load(std::memory_order_relaxed)) {
            PowerPets::Get().OnTurretDelayedSpawn(object);                // v0.18.38 (L2)
        } else if (function == g_hook.dotDamageFn.load(std::memory_order_relaxed)) {
            SquadManager::Get().OnHostPawnHit(Field<UObject*>(object, GameEffect_Owner), Field<UObject*>(object, DamageOverTime_DamageType), "damage over time");   // v0.18.10 (B6)
        }
        ObserveForProbes(object, function);
        g_origProcessEvent(object, function, parms, result);
        if (tick) { PruneFaceOnlyVOs(); EngineBridge::Get().OnAfterPlayerTick(); return; }   // v0.18.6 (T1.1): travel outside every script call
        // Post-call: after Camera.UpdateCamera has produced this frame's POV, a client
        // mirroring the host's cinematic camera overrides it (writing earlier is undone
        // by the engine's own camera update).
        if (object == g_hook.observedCamera.load(std::memory_order_relaxed) &&
            fname.Index == g_hook.updateCameraName.load(std::memory_order_relaxed) && fname.Number == 0) {
            EngineBridge::Get().OnCameraUpdated();
        } else if (function == g_hook.updateConvOptionsFn.load(std::memory_order_relaxed)) {
            EngineBridge::Get().OnConversationOptionsUpdated(object);   // the wheel was just filled
        } else if (parms && function == g_hook.fsmaTakeDamageFn.load(std::memory_order_relaxed)) {
            EngineBridge::Get().OnFractureDamaged(object, parms);       // v0.17.0 (P4.5)
        } else if (fname.Number == 0 && fname.Index == g_hook.takeDamageName.load(std::memory_order_relaxed)) {
            EngineBridge::Get().OnGlassDamaged(object, function);       // v0.17.0: logs "glass" actors of other classes
            if (parms) SquadManager::Get().OnHostPawnHit(object, static_cast<UObject*>(static_cast<Parms::TakeDamage*>(parms)->DamageType), "TakeDamage");   // v0.18.10 (B6)
        } else if (function == g_hook.turretSpawnFn.load(std::memory_order_relaxed)) {
            PowerPets::Get().AfterTurretDelayedSpawn(object);             // v0.18.38 (L2)
        } else if (fname.Number == 0 && fname.Index == g_hook.activatedName.load(std::memory_order_relaxed)) {
            if (EngineBridge::Get().IsOnGameThread()) KismetSync::Get().OnResultOpActivated(object);   // v0.18.92 (C2): host, the outputs it fired
        } else if (parms) {
            for (int i = 0; i < 3; ++i) if (function == g_propFn[i].load(std::memory_order_relaxed)) { NoteSceneProp(i, parms); break; }   // v0.21.236
        }
        return;
    }
    g_origProcessEvent(object, function, parms, result);
}
void WatchTurretSpawn(UFunction* fn) { if (fn) g_hook.turretSpawnFn.store(fn); }   // v0.18.38 (L2)
void BlockFireInput(UObject* pawn) { g_hook.noFireInputPawn.store(g_hook.bioPawnTickFn.load() ? pawn : nullptr); }   // v0.18.47
void BlockFireInputDown(UObject* pawn) { g_hook.noFireDownPawn.store(g_hook.bioPawnTickFn.load() ? pawn : nullptr); }   // v0.21.165
} // namespace EngineHook

// Game thread, start of every tick (RefreshContext): the controller and camera the detour compares against, and
// the FName indices / functions it watches (resolved once).
void EngineBridge::RefreshGameHooks() {
    g_hook.observedPC.store(m_pc);
    // v0.21.62 (R2412-1, the failure screen's Resume left the clients behind): BioPlayerController.ResumeGame goes through
    // SFXEngine.FastResumeGame, which puts the last save back inside the running world: new pawns and levels, but the same
    // WorldInfo, GRI, clock and map, so RefreshContext saw no new world. It is one for the mod (every pawn pointer is stale, and
    // SaveSync has to send the clients along). If the epoch has moved since the event, RefreshContext saw the new world itself.
    if (!g_hook.resumeSpawnFn.load()) g_hook.resumeSpawnFn.store(FindFunction("SpawnPlayerForResume", "SFXGame"));
    if (const uint64_t in = g_hook.resumedInEpoch.exchange(0); in != 0 && in == m_worldEpoch) {
        ++m_worldEpoch;
        m_lastMapQueryMs = 0.0;
        m_mapName = "None";
        m_inMission = false;
        m_worldStartMs = NowMs();
        m_settlePawn = nullptr;
        m_settled = false;
        Log("EngineBridge: new world (the game resumed its last save inside this one; epoch " + std::to_string(m_worldEpoch) + ")");
    }
    if (g_hook.startFireName.load() == 0xFFFFFFFFu) {
        if (UFunction* f = FindFunction("StartFire", "PlayerController")) g_hook.startFireName.store(Field<FNameRaw>(f, Object_Name).Index);
        if (UFunction* f = FindFunction("StopFire", "PlayerController")) g_hook.stopFireName.store(Field<FNameRaw>(f, Object_Name).Index);
        if (UFunction* f = FindFunction("UpdateCamera", "Camera")) g_hook.updateCameraName.store(Field<FNameRaw>(f, Object_Name).Index);
    }
    if (!g_hook.fsmaTakeDamageFn.load()) {   // v0.17.0 (P4.5)
        g_hook.fsmaTakeDamageFn.store(FindFunction("TakeDamage", "FracturedStaticMeshActor"));
        if (UFunction* f = FindFunction("TakeDamage", "Actor")) g_hook.takeDamageName.store(Field<FNameRaw>(f, Object_Name).Index);
    }
    if (!g_hook.elevatorGoFn.load()) g_hook.elevatorGoFn.store(FindFunction("ExGo", "SFXGUI_Elevator"));   // v0.18.0 (P4.4)
    if (!g_hook.galaxyInputFn.load()) g_hook.galaxyInputFn.store(FindFunction("HandleInputEvent", "BioSFHandler_GalaxyMap"));       // v0.18.129
    if (!g_hook.pcGalaxyInputFn.load()) g_hook.pcGalaxyInputFn.store(FindFunction("HandleInputEvent", "BioSFHandler_PCGalaxyMap"));   // v0.18.129
    if (!g_hook.reaperCaughtFn.load()) g_hook.reaperCaughtFn.store(FindFunction("ReaperCaughtPlayer", "SFXSystem"));   // v0.21.2
    if (!g_hook.selectGalaxyItemFn.load()) g_hook.selectGalaxyItemFn.store(FindFunction("SelectGalaxyItem", "BioSFHandler_GalaxyMap"));   // v0.21.4
    if (!g_hook.hudTargetFn.load()) g_hook.hudTargetFn.store(FindFunction("UpdateTargetStatusDisplay", "SFXSFHandler_HUD"));   // v0.18.6 (T7.5)
    if (!g_hook.hudResistFn.load()) g_hook.hudResistFn.store(FindFunction("UpdateResistanceDisplay", "SFXSFHandler_HUD"));     // v0.18.11 (F4)
    if (!g_hook.bioPawnTickFn.load()) g_hook.bioPawnTickFn.store(FindFunction("Tick", "BioPawn"));                            // v0.18.47 (W46-1)
    if (!g_hook.regenFullFn.load()) g_hook.regenFullFn.store(FindFunction("RegenFullHealth", "SFXModule_DamageParty"));         // v0.18.6 (D-b)
    if (!g_hook.dotDamageFn.load()) g_hook.dotDamageFn.store(FindFunction("DoDamage", "SFXGameEffect_DamageOverTime"));         // v0.18.10 (B6)
    if (!g_hook.loadFromCbFn.load()) g_hook.loadFromCbFn.store(FindFunction("LoadSaveFromCallback", "SFXEngine"));              // v0.18.21 (S4)
    if (!g_hook.finalizePartyFn.load()) {                                                                   // v0.18.2 (P8)
        g_hook.finalizePartyFn.store(FindFunction("FinalizeParty", "SFXGUI_TeamSelect"));
        g_hook.selectAppearanceFn.store(FindFunction("ExSelectAppearance", "SFXGUI_TeamSelect"));
    }
    if (!g_propFn[0].load()) {   // v0.21.236 (E4538-1)
        g_propFn[1].store(FindFunction("PropUnequipWeaponForInst", "BioEvtSysTrackProp"));
        g_propFn[2].store(FindFunction("PropUnequipWeapon", "BioEvtSysTrackProp"));
        g_propFn[0].store(FindFunction("PropEquipWeapon", "BioEvtSysTrackProp"));
    }
    if (g_hook.activatedName.load() == 0xFFFFFFFFu)   // v0.18.0 (P2.2)
        if (UFunction* f = FindFunction("Activated", "SequenceOp")) {
            g_hook.activatedName.store(Field<FNameRaw>(f, Object_Name).Index);
            Log("EngineBridge: watching SequenceOp.Activated (which input a Kismet op ran on)");   // v0.18.0 (X5)
        }
    if (g_hook.fellOutName.load() == 0xFFFFFFFFu) {   // v0.21.171 (E3981-1)
        UFunction* fell = FindFunction("FellOutOfWorld", "Actor");
        UFunction* out = FindFunction("OutsideWorldBounds", "Actor");
        if (fell && out) {
            g_hook.outOfBoundsName.store(Field<FNameRaw>(out, Object_Name).Index);
            g_hook.fellOutName.store(Field<FNameRaw>(fell, Object_Name).Index);
            Log("EngineBridge: watching FellOutOfWorld and OutsideWorldBounds (a client's Shepard body doesn't die of them)");
        }
    }
    if (g_hook.triggerUntouchName.load() == 0xFFFFFFFFu) {   // v0.21.173 (E4059-1)
        UFunction* in = FindFunction("Touch", "BioTriggerStream");
        UFunction* left = FindFunction("UnTouch", "BioTriggerStream");
        if (in && left) {
            g_hook.triggerTouchName.store(Field<FNameRaw>(in, Object_Name).Index);
            g_hook.triggerUntouchName.store(Field<FNameRaw>(left, Object_Name).Index);
            Log("EngineBridge: watching BioTriggerStream Touch and UnTouch (a scene's places for a client's Shepard copy stream nothing out)");
        }
    }
    if (g_hook.onTeleportName.load() == 0xFFFFFFFFu)  // v0.18.92 (census C4)
        if (UFunction* f = FindFunction("OnTeleport", "Actor")) g_hook.onTeleportName.store(Field<FNameRaw>(f, Object_Name).Index);
    if (g_hook.onPossessName.load() == 0xFFFFFFFFu)   // v0.21.256
        if (UFunction* f = FindFunction("OnPossess", "Controller")) g_hook.onPossessName.store(Field<FNameRaw>(f, Object_Name).Index);
    if (g_hook.exBuyName.load() == 0xFFFFFFFFu)   // v0.14.0 (SFXGUI_Store is in SFXGame: resolvable once the index is built)
        if (UFunction* f = FindFunction("ExBuy", "SFXGUI_Store")) g_hook.exBuyName.store(Field<FNameRaw>(f, Object_Name).Index);
    if (g_hook.henchOrderNames[0].load() == 0xFFFFFFFFu) {
        static const char* kOrders[4] = { "HenchmanOrderUsePower", "HenchmanOrderAttackTarget", "HenchmanOrderFollow", "HenchmanOrderHoldPosition" };
        for (int i = 0; i < 4; ++i)
            if (UFunction* f = FindFunction(kOrders[i], "BioPlayerController")) g_hook.henchOrderNames[i].store(Field<FNameRaw>(f, Object_Name).Index);
    }
    if (!g_hook.selectEntryFn.load()) {
        g_hook.selectEntryFn.store(FindFunction("SelectEntry", "BioSFHandler_Conversation"));
        g_hook.selectInterruptFn.store(FindFunction("SelectInterrupt", "BioSFHandler_Conversation"));
        g_hook.updateConvOptionsFn.store(FindFunction("UpdateConversationOptions", "BioSFHandler_Conversation"));
        if (g_hook.selectEntryFn.load()) Log("EngineBridge: watching the conversation wheel (SelectEntry/SelectInterrupt)");
    }
    g_hook.observedCamera.store(m_pc ? Field<UObject*>(m_pc, PC_PlayerCamera) : nullptr);
}

void EngineBridge::OnFractureDamaged(UObject* actor, void* parms) {
    if (!IsOnGameThread() || m_inTick || !actor) return;
    const FVector hit = *reinterpret_cast<const FVector*>(static_cast<uint8_t*>(parms) + Parms::FsmaTakeDamage_HitLocation);
    const FVector mom = *reinterpret_cast<const FVector*>(static_cast<uint8_t*>(parms) + Parms::FsmaTakeDamage_Momentum);
    UObject* instigator = *reinterpret_cast<UObject* const*>(static_cast<uint8_t*>(parms) + Parms::FsmaTakeDamage_EventInstigator);
    WorldSync::Get().HostFractureHit(actor, hit, mom);
    WorldSync::Get().ClientFractureHit(actor, hit, mom, instigator);   // v0.18.73 (O3): our own shot, client -> host
}

// v0.18.0 (P4.4, a third player had to ride to another deck before the one it wanted worked): what the elevator screen
// believed. Every ExGo in a session, on any machine.
void EngineBridge::OnElevatorGo(UObject* gui, void* parms) {
    if (!IsOnGameThread() || !gui || !NetManager::Get().IsActive()) return;
    const int32_t request = *static_cast<const int32_t*>(parms);
    const int32_t here = Field<int32_t>(gui, ElevatorGUI_DefaultDestination);
    std::string list;
    if (UObject* data = Field<UObject*>(gui, ElevatorGUI_ElevatorData)) {
        auto& dests = Field<TArray<uint8_t>>(data, ElevatorData_Destinations);
        for (int i = 0; dests.Data && i < std::min(dests.Count, 16); ++i) {
            const uint8_t* d = dests.Data + static_cast<size_t>(i) * ElevatorDest_Stride;
            const int32_t id = *reinterpret_cast<const int32_t*>(d + ElevatorDest_DestId);
            const int32_t plot = *reinterpret_cast<const int32_t*>(d + ElevatorDest_PlotUnlockID);
            list += (list.empty() ? "" : ", ") + std::to_string(i) + "=id " + std::to_string(id) + (id == here ? " (here)" : "") +
                    (plot ? " plot " + std::to_string(plot) + (GetPlotBool(plot) == 1 ? " on" : " OFF") : "");
        }
    }
    Log("EngineBridge: elevator: asked for destination " + std::to_string(request) + "; the screen's current deck is id " + std::to_string(here) +
        " [" + list + "]; our Shepard at Z " + std::to_string(static_cast<int>(PlayerPawn() ? Location(PlayerPawn()).Z : 0.0f)));
}

int32_t EngineBridge::PropertyOffset(UClass* cls, const char* name) {
    static int32_t s_field = -1;      // where a UProperty keeps its Offset (calibrated once)
    static bool s_tried = false;
    UClass* propClass = FindClass("Property");
    auto find = [&](UClass* c, const char* n) -> UObject* {
        for (int depth = 0; IsLiveClass(c) && depth < 32; ++depth, c = Field<UClass*>(c, Field_SuperField)) {   // v0.21.276 (E4681-1)
            UObject* f = Field<UObject*>(c, Struct_Children);
            for (int k = 0; f && k < 4096; ++k, f = Field<UObject*>(f, Field_Next))
                if (propClass && IsA(f, propClass) && strcmp(Name(f), n) == 0) return f;
        }
        return nullptr;
    };
    if (!s_tried) {
        s_tried = true;
        UObject* tag = find(FindClass("Actor"), "Tag");
        UObject* ctrl = find(FindClass("Pawn"), "Controller");
        for (int32_t o = 0x70; tag && ctrl && o < 0xC0; o += 4)
            if (Field<int32_t>(tag, o) == static_cast<int32_t>(Actor_Tag) && Field<int32_t>(ctrl, o) == static_cast<int32_t>(Pawn_Controller)) { s_field = o; break; }
        char hex[16];
        snprintf(hex, sizeof(hex), "0x%X", static_cast<unsigned>(s_field));
        Log(s_field >= 0 ? "EngineBridge: property offsets found at UProperty+" + std::string(hex) + " (checked on Actor.Tag and Pawn.Controller)"
                         : std::string("EngineBridge: property offsets NOT found: lookups by name are off"));
    }
    UObject* p = (s_field >= 0 && cls) ? find(cls, name) : nullptr;
    return p ? Field<int32_t>(p, s_field) : -1;
}

bool EngineBridge::OnSeqOpActivated(UObject* op) {
    if (!IsOnGameThread() || m_inTick || !op) return true;
    if (m_pc && !IsLiveObject(m_pc)) {           // v0.21.279: a load freed the last tick's controller; the next tick sets the new one
        m_pc = nullptr;
        static int s_gone = 0;
        if (s_gone++ < 20) Log("EngineBridge: a Kismet op runs while the PlayerController of the last tick is gone (a load): none until the next tick");
    }
    CutsceneWatch::Get().SettleSceneShepard();   // v0.21.159: the step before this one has written by now
    // v0.21.155 (E3886-1, 003893): by the names along the op's own class chain, not IsA(op, name): FindClass's index is up to 5 s old, and
    // an op class that streams in with its level (SFXGameContentLiveKismet) isn't in it yet when the level's first chain runs.
    auto isOp = [this, op](const char* name) {
        const UClass* c = ClassOf(op);
        for (int depth = 0; IsLiveClass(c) && depth < 64; ++depth, c = Field<UClass*>(c, Field_SuperField)) if (strcmp(Name(c), name) == 0) return true;
        return false;
    };
    // v0.18.10 (WORKLIST_2026-10-23 B3): on every PC the other players' bodies follow the level's flashlight
    if (NetManager::Get().IsActive() && isOp("SFXSeqAct_AttachWeaponFlashlight")) {
        auto& in0 = Field<TArray<uint8_t>>(op, SeqOp_InputLinks);
        SquadManager::Get().OnLevelFlashlight(op, in0.Data && in0.Count > 0 && (Field<uint32_t>(in0.Data, SeqInputLink_Flags) & SeqInputLink_bHasImpulse));
    }
    // v0.18.4 (WORKLIST_2026-10-20d S3.5, the cafeteria flashlight: none for clients, then stuck on): the level's
    // SFXSeqAct_AttachWeaponFlashlight lights (player), which on a client is its hidden Shepard; the squadmate it plays
    // gets the light instead.
    if (NetManager::Get().IsClient() && isOp("SFXSeqAct_AttachWeaponFlashlight")) {
        APawn* mine = SquadManager::Get().PossessedPawn();
        const int32_t off = PropertyOffset(ClassOf(op), "TargetPawn");
        UObject* target = off > 0 ? Field<UObject*>(op, static_cast<size_t>(off)) : nullptr;
        // v0.18.6 (WORKLIST_2026-10-21 T8.2, d3: still no flashlight for clients, and no retarget line in Player 2's log):
        // every run is logged with what it lights, whose weapon and the input (on/off).
        const int32_t lightOff = PropertyOffset(ClassOf(op), "Flashlight");
        UObject* light = lightOff > 0 ? Field<UObject*>(op, static_cast<size_t>(lightOff)) : nullptr;
        auto& ins = Field<TArray<uint8_t>>(op, SeqOp_InputLinks);
        const bool on = ins.Data && ins.Count > 0 && (Field<uint32_t>(ins.Data, SeqInputLink_Flags) & SeqInputLink_bHasImpulse);
        std::string what;
        if (mine && target && target != mine && IsA(target, "SFXPawn_Player")) {
            Field<UObject*>(op, static_cast<size_t>(off)) = mine;
            what = "goes on our " + NameWithNumber(mine) + " instead of " + NameWithNumber(target);
        } else if (off <= 0) {
            what = "TargetPawn not found by name; left as it is";
        } else {
            what = "target " + (target ? NameWithNumber(target) + " (" + Name(ClassOf(target)) + ")" : std::string("None")) +
                   (mine && target == mine ? ", our squadmate already" : mine ? ", not ours (" + NameWithNumber(mine) + ")" : ", we control no squadmate");
        }
        static int s_logs = 0;
        if (s_logs++ < 20) {
            APawn* to = mine && off > 0 && Field<UObject*>(op, static_cast<size_t>(off)) == mine ? mine : nullptr;
            UObject* weapon = to ? Field<UObject*>(to, Pawn_Weapon) : nullptr;
            Log("EngineBridge: the level's flashlight " + FullPath(op, 10) + " (" + (on ? "on" : "off") + ", light " +
                (light ? NameWithNumber(light) : std::string("None")) + "): " + what + (to ? "; its weapon " + (weapon ? NameWithNumber(weapon) : std::string("none")) : std::string()));
        }
    }
    // v0.21.154 (E3886-1, me3-qa 003886: Cit004's clone wore Liara's head on the client): SFXSeqAct_CopyActorHeadAndSkinTone puts the
    // head of SourceActor on its targets (the clone, Shepard's stand-ins in dreams and the archives). Its Source is the local player
    // (SeqVar_Player), on a client the squadmate it plays: there our copy of the host's Shepard is the source.
    if (NetManager::Get().IsClient() && isOp("SFXSeqAct_CopyActorHeadAndSkinTone")) {
        std::vector<UObject*> objs;
        bool player = false;
        CutsceneWatch::LinkObjects(op, "Source", objs, player);
        APawn* mine = SquadManager::Get().PossessedPawn();
        APawn* shep = SquadManager::Get().HostShepardPuppet();
        const int32_t off = PropertyOffset(ClassOf(op), "SourceActor");
        UObject* source = off > 0 ? Field<UObject*>(op, static_cast<size_t>(off)) : nullptr;
        const bool shepOk = shep && shep != mine && IsLiveObject(shep) && !IsPendingKill(shep) && IsA(shep, "SFXPawn_Player");
        const bool swap = player && off > 0 && mine && source == mine && shepOk;
        if (swap) Field<UObject*>(op, static_cast<size_t>(off)) = shep;
        static int s_logs = 0;
        if (s_logs++ < 20) {
            UObject* ctrl = shepOk ? Field<UObject*>(shep, Pawn_Controller) : nullptr;
            Log("EngineBridge: " + FullPath(op, 10) + " copies a head; source " + (source ? NameWithNumber(source) : std::string("None")) +
                (swap ? " -> the host's Shepard " + NameWithNumber(shep) + " (controller " + (ctrl ? NameWithNumber(ctrl) : std::string("None")) + ")"
                      : std::string(player ? " (the player)" : " (not the player)") + ", left as it is" + (shepOk ? "" : "; no copy of the host's Shepard here")));
        }
    }
    // v0.21.159 (E3910-2): a cutscene's Shepard variable gets the host's Shepard, not the squadmate we play
    if (NetManager::Get().IsClient() && InMission() && isOp("BioSeqAct_SetActive")) CutsceneWatch::Get().NoteSetActive(op);   // v0.21.162
    if (NetManager::Get().IsClient() && InMission() && isOp("SeqAct_SetObject")) CutsceneWatch::Get().GiveSceneShepard(op);
    // v0.18.4 (WORKLIST_2026-10-20d S1.2, both clients crashed in the Eva chase at 21:42:12): in a mission the levels
    // follow the host. A client's own BioSeqAct_SetStreamingState (a chain the client ran, or one the mod started for
    // the host) unloaded 700Eva/710Chase under the client's feet while the host kept them, and the game crashed 2-5 s
    // later. Its Activated (SetState + RetouchTriggers) is skipped on clients in a settled mission; the op's outputs
    // still fire. Hubs and loads keep it (there each game streams on its own).
    if (NetManager::Get().IsClient() && InMission() && WorldSettled() && GameState::Get().Settings().streamingSync.load() &&
        isOp("BioSeqAct_SetStreamingState")) {
        // v0.21.157 (E3910-1/-2, me3-qa 003910: Cit004's end scene without Shepard and the clone): SFXSeqAct_SetMultipleStreamingStates has
        // bManualHandleOutputs, its script gives output 0 the impulse itself. Skipped, our chain ended there; CutsceneWatch then started
        // the scene at its last ops, without the steps before them (the clone set active, Shepard put into the scene's variable).
        const bool manual = isOp("SFXSeqAct_SetMultipleStreamingStates");
        if (manual && WorldSync::Get().HoldStreamStateOp(op)) return false;   // v0.21.240 (E4544-1): its next ops start when the host's states are here
        if (manual) {
            auto& outs = Field<TArray<uint8_t>>(op, SeqOp_OutputLinks);
            if (outs.Data && outs.Count > 0) Field<uint32_t>(outs.Data, SeqOutputLink_Flags) |= SeqOutputLink_bHasImpulse;
        }
        static int s_logs = 0;
        if (s_logs++ < 30) Log("EngineBridge: skipped our own streaming state change " + FullPath(op, 10) + " (in a mission the levels follow the host" + (manual ? "; its output fired)" : ")"));
        return false;
    }
    // v0.18.97 (QA 000939's op net, census triage d: the client's AutoSave.pcsav was written in the Liara intro while "saving is off"):
    // SFXSeqAct_SaveGame asks its own CanSave (console sign-in, mounted gun, Atlas), never BioPlayerController.CanSave, so the
    // bKismetNoSave that SaveSync sets on a client doesn't stop it. A client in a session never saves: its script (BeginSave ->
    // SaveGameEx) is skipped; the latent op's Update still fires Out, then Finished, so the chain goes on.
    if (NetManager::Get().IsClient() && (NetManager::Get().IsHandshaken() || NetManager::Get().IsSimulated()) && isOp("SFXSeqAct_SaveGame")) {
        static int s_logs = 0;
        if (s_logs++ < 20) Log("EngineBridge: skipped our own " + FullPath(op, 10) + " (a client in a session never saves; the host's save comes to us)");
        return false;
    }
    // v0.21.177 (E4099-1, me3-qa 004099/004106): the arena's level opens the squad record on every screen at a match's start; on a client it
    // stayed open for the whole match. The host spends the squad's points there; a client has the squad menu. The op ends as if closed.
    if (NetManager::Get().IsClient() && (NetManager::Get().IsHandshaken() || NetManager::Get().IsSimulated()) &&
        isOp("SFXSeqAct_ShowCharacterRecordGUI") && FullPath(op, 10).rfind("BioD_CitSim", 0) == 0 &&
        Call(op, "onScreenClosed", "SFXSeqAct_ShowCharacterRecordGUI", nullptr)) {
        static int s_logs = 0;
        if (s_logs++ < 20) Log("EngineBridge: skipped our own " + FullPath(op, 10) + " (the arena's squad record is the host's; our chain goes on)");
        return false;
    }
    // v0.21.226 (E4481-1, me3-qa 004481: Earth's rooftops told a watching client to climb the ladder and to aim and fire): the level's control
    // prompts are for a player who plays a squadmate. By the claim: one lent to a scene gets its prompts. Our chain goes on (Out fires by itself).
    if (NetManager::Get().IsClient() && (NetManager::Get().IsHandshaken() || NetManager::Get().IsSimulated()) && InMission() && isOp("BioSeqAct_ShowHint") &&
        !SquadManager::Get().IsPossessing() && SquadManager::Get().ClaimOf(NetManager::Get().MySlot()) == SquadmateID::None) {
        static int s_logs = 0;
        if (s_logs++ < 30) Log("EngineBridge: skipped our own " + FullPath(op, 10) + " (a control prompt; we play no squadmate and only watch)");
        return false;
    }
    // v0.21.183 (me3-qa 004192: the client stood in an empty arena for 8 minutes while the host had the game's "Challenge Failed: Try
    // Again or Accept the Loss" box open): that box is the loader level's only ShowMessage op (dump BioD_CitSim_Loader #5439). A timed
    // line, not a "..." wait: a wait would stay up until the map changes, and a second try stays on this map.
    if (NetManager::Get().IsHost() && NetManager::Get().IsActive() && isOp("BioSeqAct_ShowMessage") &&
        FullPath(op, 10) == "BioD_CitSim_Loader.TheWorld.PersistentLevel.Main_Sequence.BioSeqAct_ShowMessage_0") {
        Log("EngineBridge: the arena's 'Challenge Failed' box opens here; told the clients");
        CoopHud::Get().SendChat("[co-op] The match is lost. The host chooses: try again or accept the loss.", false);
    }
    // v0.18.92 (docs/LE3/WORKLIST_2026-11-07_census.md C1): a client reports every health/shield drop on a host enemy's copy
    // as its own damage, so a Kismet damage or health op run here too went to the host on top of the host's own (one extra
    // dose per client). In a mission health is the host's: these script ops are skipped here, their outputs still fire.
    // (SeqAct_ModifyHealth is native; BioSeqAct_KillPawn is refused by a copy's 1-HP floor and kills unmirrored NPCs here.)
    if (NetManager::Get().IsClient() && InMission()) {
        static const char* kHostHealth[] = { "BioSeqAct_CauseDamage", "BioSeqAct_AOECauseDamage", "SFXSeqAct_SetPawnHealth",
                                             "SFXSeqAct_SetPawnShields", "SFXSeqAct_SetActorHealth" };
        for (const char* k : kHostHealth) {
            if (!isOp(k)) continue;
            static int s_logs = 0;
            if (s_logs++ < 30) Log("EngineBridge: skipped our own " + FullPath(op, 10) + " (" + k + "; in a mission health is the host's)");
            return false;
        }
        if (isOp("SeqAct_ModifyHealth")) {
            static int s_logs = 0;
            if (s_logs++ < 10) Log("EngineBridge: our own " + FullPath(op, 10) + " runs (SeqAct_ModifyHealth is native; its damage may be reported to the host)");
        }
    }
    // v0.18.15 (L6.4; docs/research/ME3_DUMP_FINDINGS_2026-10-25.md §8): SFXSeqAct_ToggleCombatPawn destroys the player's and
    // the squad's pawns and spawns new ones (Hench_SetupSquad_NoFade); the squadmate we play is handed back first
    // v0.21.178 (E4117-1/-3): never in the arena: it made our own Shepard a combat pawn, and only the host's chain swaps it back
    if (NetManager::Get().IsClient() && (NetManager::Get().IsHandshaken() || NetManager::Get().IsSimulated()) &&
        isOp("SFXSeqAct_ToggleCombatPawn") && FullPath(op, 10).rfind("BioD_CitSim", 0) == 0) {
        Log("EngineBridge: skipped our own " + FullPath(op, 10) + " (the arena's pawns follow the host)");
        return false;
    }
    if (NetManager::Get().IsClient() && isOp("SFXSeqAct_ToggleCombatPawn")) SquadManager::Get().OnPawnSwap(FullPath(op, 8));
    // v0.18.21 (WORKLIST_2026-10-27 S2, a mission-fail screen on the clients in the Eva chase): a client's own Kismet never
    // ends the game; the host's game decides (its game over reaches the clients through its reload)
    if (NetManager::Get().IsClient() && isOp("BioSeqAct_EndGame")) {
        static std::unordered_set<UObject*> s_logged;   // once per op (Cowork 000379: 8 lines in 0.8 s while the game kept asking)
        if (s_logged.size() < 64 && s_logged.insert(op).second)
            Log("EngineBridge: our game wanted a game over (" + FullPath(op, 10) + "); the host's game goes on");
        return false;
    }
    // v0.21.273 (F2-17): the level puts "the player" into cover: here that is the squadmate we play, wherever it stands. The host's Shepard goes
    // there on the host, our copy follows. The script gives its outputs the impulse itself, so ours gets 'Success'
    if (NetManager::Get().IsClient() && InMission() && SquadManager::Get().IsPossessing() && isOp("SFXSeqAct_ForcePlayerIntoCover")) {
        auto& outs = Field<TArray<uint8_t>>(op, SeqOp_OutputLinks);
        if (outs.Data && outs.Count > 0) Field<uint32_t>(outs.Data, SeqOutputLink_Flags) |= SeqOutputLink_bHasImpulse;
        static int s_logs = 0;
        if (s_logs++ < 30) Log("EngineBridge: skipped our own " + FullPath(op, 10) + " (it puts Shepard into cover, not our squadmate; its output fired)");
        return false;
    }
    // v0.18.8b (WORKLIST_2026-10-22c S1): an attach op that kept taking the squadmate we control is skipped here
    if (NetManager::Get().IsClient() && CutsceneWatch::Get().BlocksAttach(op)) {
        static int s_logs = 0;
        CutsceneWatch::DisableInputs(op);   // v0.18.15 (L1): the native attach runs without the script event
        if (s_logs++ < 10) Log("EngineBridge: skipped our own " + FullPath(op, 10) + " (it kept taking the squadmate we control)");
        return false;
    }
    // v0.21.103 (me3-qa 003258/003263, Tuchanka's wormsign radio stopped after its first node here): our own
    // BioSeqAct_InterruptAmbientConversation whose chain starts a conversation op the host's start already began here (in the
    // last 10 s) would end that conversation; its script is skipped, its output still fires (the start then meets the running
    // conversation, as on the host's screen where the interrupt runs first).
    if (NetManager::Get().IsClient() && InMission() && isOp("BioSeqAct_InterruptAmbientConversation")) {
        if (UObject* talk = CutsceneWatch::Get().HostTalkStartedFrom(op, NowMs(), 10000.0)) {
            static int s_logs = 0;
            if (s_logs++ < 30)
                Log("EngineBridge: skipped our own " + FullPath(op, 10) + " (its chain starts " + FullPath(talk, 10) +
                    ", which the host's start already began here; it would end that conversation)");
            return false;
        }
    }
    // v0.18.99 (QA 000949): a mirrored event of ours that runs past the host's count is logged (diagnostic)
    if (NetManager::Get().IsClient() && isOp("SequenceEvent")) KismetSync::Get().OnEventActivated(op);
    // v0.18.92 (C2): in a mission our checks and random picks take the host's outputs (false = the script skipped)
    if (!KismetSync::Get().OnResultOpActivating(op)) return false;
    CutsceneWatch::Get().OnOpActivated(op);
    return true;
}

void EngineBridge::OnGlassDamaged(UObject* actor, UFunction* function) {
    if (!IsOnGameThread() || !actor || function == g_hook.fsmaTakeDamageFn.load(std::memory_order_relaxed)) return;
    static std::unordered_set<UObject*> s_seen;
    if (s_seen.size() > 64 || s_seen.count(actor)) return;
    std::string n = NameWithNumber(actor);
    for (auto& ch : n) ch = static_cast<char>(tolower(static_cast<unsigned char>(ch)));
    if (n.find("glass") == std::string::npos) return;
    s_seen.insert(actor);
    Log("EngineBridge: " + NameWithNumber(actor) + " (" + Name(ClassOf(actor)) + ") took damage: not a fractured mesh, so it isn't mirrored yet");
}

// A combat mission: a BioP_/BioD_ map that is not a hub, and Shepard is not the non-combat (hub) pawn.
bool EngineBridge::DetectInMission() {
    bool combatMap = IsCombatMissionMap(m_mapName);
    APawn* pawn = PlayerPawn();
    const char* pawnClass = pawn ? Name(ClassOf(pawn)) : "";
    // v0.21.224 (E4472-1, me3-qa 004472): Earth's opening (the walk, the elevator, the trial, the attack) has a NonCombat Shepard up to
    // BioD_ProEar_140Invasion's SFXSeqAct_ToggleCombatPawn. It is no hub: its scenes, talks and levels are the host's from the start.
    if (combatMap && pawn && _stricmp(m_mapName.c_str(), "BioP_ProEar") == 0) return true;
    // v0.21.242 (E4563-1, me3-qa 004563): London's forward base too, between 410LandingPad's switch to that pawn and the fight's back
    if (combatMap && pawn && _stricmp(m_mapName.c_str(), "BioP_End001") == 0) return true;
    bool nonCombatPawn = strstr(pawnClass, "NonCombat") != nullptr;
    return combatMap && !nonCombatPawn;
}

// Case-insensitive name compares.
static std::string LowerAscii(std::string s) {
    for (auto& c : s) c = static_cast<char>(tolower(static_cast<unsigned char>(c)));
    return s;
}

// ===========================================================================
// Hook observers, pawns, health, difficulty, plot, saves (unchanged from v0.15.1)
// ===========================================================================
void EngineBridge::OnProcessEventObserved(UObject* object, UFunction* function, void* parms) {
    if (!IsOnGameThread() || m_inTick) return;
    const FNameRaw n = Field<FNameRaw>(function, Object_Name);
    const bool start = n.Index == g_hook.startFireName.load();
    CombatSync::Get().OnLocalFireInput(start, parms ? *reinterpret_cast<uint8_t*>(parms) : 0);
}

bool EngineBridge::OnConversationInput(UObject* handler, bool interrupt, void* parms) {
    if (!IsOnGameThread() || m_inTick) return true;
    return WorldSync::Get().OnLocalConversationInput(handler, interrupt, parms);
}

// Host: a player-claimed squadmate takes orders only from its player. The order events fire from
// native code (Q/E/follow keys, power wheel) through ProcessEvent; our own casts for a client run
// inside our tick and pass. With the companion's AI disabled GiveHenchmanOrder already drops most
// orders (IsEnabled), but not during CombatSync's brief re-enable for a client power.
bool EngineBridge::OnHenchmanOrder(UFunction* function, void* parms) {
    if (!IsOnGameThread() || m_inTick) return true;
    APawn* ordered = *reinterpret_cast<APawn**>(parms);
    return !SquadManager::Get().BlockHostOrder(ordered, Name(function));
}

bool EngineBridge::OnStoreBuy(UObject* store, void* parms) {
    if (!IsOnGameThread() || m_inTick || !IsA(store, "SFXGUI_Store")) return true;
    return StoreSync::Get().OnStoreBuy(store, *reinterpret_cast<int32_t*>(parms));
}

// v0.18.2 (P8): our own calls (MissionIntro's release, inside our tick) pass; the screen's own go to MissionIntro.
bool EngineBridge::OnTeamSelectCall(UObject* gui, bool finalize, void* parms) {
    if (!IsOnGameThread() || m_inTick || !IsA(gui, "SFXGUI_TeamSelect")) return true;
    return finalize ? MissionIntro::Get().OnFinalizeParty(gui, *reinterpret_cast<Parms::FinalizeParty*>(parms))
                    : MissionIntro::Get().OnSelectAppearance(gui, *reinterpret_cast<const Parms::ExSelectAppearance*>(parms));
}

void EngineBridge::OnConversationOptionsUpdated(UObject* handler) {
    if (!IsOnGameThread() || !handler) return;
    WorldSync::Get().OnConversationOptionsUpdated(handler);
}

void EngineBridge::OnCameraUpdated() {
    if (!IsOnGameThread() || m_inTick) return;
    WorldSync::Get().OnCameraUpdated();
}

// Cowork 2026-10-15: TermRagdoll alone was refused on a downed puppet. The game's own way out is the
// InRagdoll/Downed state's ForceEndRagdoll: GotoState('Auto'), whose EndState runs TermRagdoll. A state
// function's outer is the state, so it is indexed as "InRagdoll.ForceEndRagdoll".
bool EngineBridge::EndRagdoll(APawn* pawn, std::string* how) {
    if (!pawn || IsPendingKill(pawn) || !IsA(pawn, "BioPawn")) return false;
    auto stillRagdoll = [&] { return Field<uint8_t>(pawn, Actor_Physics) == Physics_RigidBody; };
    std::string steps;
    Parms::BoolReturn r{};
    const bool called = Call(pawn, "TermRagdoll", "BioPawn", &r);
    steps = std::string("TermRagdoll ") + (called && r.ReturnValue ? "ok" : "refused");
    if (stillRagdoll()) {
        UFunction* f = FindFunction("ForceEndRagdoll", "InRagdoll");
        if (!f) f = FindFunction("ForceEndRagdoll", "Downed");
        const bool forced = f && Call(pawn, f, nullptr);
        steps += std::string(", ForceEndRagdoll ") + (forced ? "called" : "not found");
    }
    const bool up = !stillRagdoll();
    steps += up ? ", up" : ", STILL a ragdoll";
    if (how) *how = steps;
    return up;
}

bool EngineBridge::TriggerVocalization(uint8_t id, APawn* instigator, APawn* recipient) {
    if (!m_worldInfo || !instigator || IsPendingKill(instigator) || !IsA(instigator, "BioPawn")) return false;
    UObject* gri = Field<UObject*>(m_worldInfo, WorldInfo_GRI);
    if (!gri || !IsA(gri, "SFXGRI")) return false;
    Parms::TriggerVocalization p{};
    p.VocalizationID = id;
    p.instigatedBy = instigator;
    p.Recipient = recipient;
    p.Delay = 0.0f;
    p.fChanceToPlayModifier = 1.0f;
    p.bReplicated = 0;
    return Call(gri, "TriggerVocalizationEvent", "SFXGRI", &p);
}

// v0.21.269 (me2-code, ME2 v0.21.325): does a copy turn by itself between our turns? v0.21.270 (E654-1, 004654: up to 31.8 degrees, half of all
// turns of a copy standing still): its AI, though off, turns it to its focal point every tick; that is taken away. puppetmode 256 leaves it
struct TurnTrack {
    double yawMs = 0, fromMs = 0, most = 0, sum = 0;
    int32_t yaw = 0;
    int applies = 0, turns = 0, flips = 0, lastSign = 0;
    int taken = 0;                                 // focal points taken away in these 5 s
};
static void MeasureOwnTurn(EngineBridge& eb, APawn* pawn, int32_t yaw, const FVector& vel, bool clearFocal) {
    static std::unordered_map<APawn*, TurnTrack> s_tracks;
    static uint64_t s_epoch = 0;
    static int s_turnLogs = 0, s_focalLogs = 0;
    if (s_epoch != eb.WorldEpoch() || s_tracks.size() > 256) { if (s_epoch != eb.WorldEpoch()) s_turnLogs = s_focalLogs = 0; s_epoch = eb.WorldEpoch(); s_tracks.clear(); }
    TurnTrack& t = s_tracks[pawn];
    const double now = EngineBridge::NowMs();
    if (t.yawMs > 0 && now - t.yawMs < 250.0) {
        const double own = static_cast<double>(static_cast<int16_t>((eb.Rotation(pawn).Yaw - t.yaw) & 0xFFFF)) * 360.0 / 65536.0;
        ++t.applies;
        t.most = std::max(t.most, std::fabs(own));
        t.sum += std::fabs(own);
        if (std::fabs(own) > 1.0) {
            ++t.turns;
            const int sign = own > 0 ? 1 : -1;
            if (t.lastSign && sign != t.lastSign) ++t.flips;
            t.lastSign = sign;
        }
    }
    t.yaw = yaw;
    t.yawMs = now;
    if (t.fromMs <= 0) t.fromMs = now;
    const bool report = now - t.fromMs >= 5000.0;
    if (!report && !clearFocal) return;
    AController* ai = eb.ControllerOf(pawn);
    if (ai && (!eb.IsLiveObject(ai) || !eb.IsA(ai, "SFXAI_NativeBase"))) ai = nullptr;
    if (report) {
        if (t.turns > 0 && s_turnLogs++ < 300) {
            const FVector fp = ai ? Field<FVector>(ai, Controller_FocalPosition) : FVector(0, 0, 0);
            char b[320];
            snprintf(b, sizeof b, " turned by itself between our turns: %d of %d times over 1 degree in 5 s, most %.1f, %.1f on average, %d changes of side; "
                     "speed %.0f, physics %u, AI %s, focal point (%.0f, %.0f, %.0f)%s%s, taken away %d times%s", t.turns, t.applies, t.most, t.applies ? t.sum / t.applies : 0.0,
                     t.flips, vel.Size2D(), static_cast<unsigned>(Field<uint8_t>(pawn, Actor_Physics)), ai ? "yes" : "none", fp.X, fp.Y, fp.Z,
                     ai && Field<void*>(ai, Controller_FocalBase) ? ", a base" : "", ai && Field<void*>(ai, Controller_Focus) ? ", a focus" : "",
                     t.taken, clearFocal ? "" : "; puppetmode 256: left");
            Log("Puppet: " + eb.NameWithNumber(pawn) + b);
        }
        t.fromMs = now; t.most = t.sum = 0; t.applies = t.turns = t.flips = t.lastSign = t.taken = 0;
    }
    if (!clearFocal || !ai || !eb.IsA(pawn, "SFXPawn_Henchman")) return;   // enemies never turned by themselves (004655)
    FVector& point = Field<FVector>(ai, Controller_FocalPosition);
    void*& base = Field<void*>(ai, Controller_FocalBase);
    void*& focus = Field<void*>(ai, Controller_Focus);
    if (point.X == 0.0f && point.Y == 0.0f && point.Z == 0.0f && !base && !focus) return;
    ++t.taken;
    if (s_focalLogs++ < 40) {
        char b[160];
        snprintf(b, sizeof b, "'s AI is off but had a focal point (%.0f, %.0f, %.0f)%s%s: taken away", point.X, point.Y, point.Z, base ? ", a base" : "", focus ? ", a focus" : "");
        Log("Puppet: " + eb.NameWithNumber(pawn) + b);
    }
    point = FVector(0, 0, 0); base = nullptr; focus = nullptr;
}

// v0.21.271 (E655-1; RUNT 004655, 004656): the pawn our own PlayerController holds, while the host places it (an enemy holds our squadmate; our
// Shepard in the host's talk): PlayerMoveCombat (SFXGame.txt #14861) asks for the view's yaw every tick, which a locked pawn ignores
static APawn* s_facingPawn = nullptr;
static uint64_t s_facingEpoch = 0;
static double s_facingMs = 0;
static int s_facingLogs = 0;

static void LetFacingGo(EngineBridge& eb) {
    APawn* p = s_facingPawn;
    s_facingPawn = nullptr;
    if (!p || s_facingEpoch != eb.WorldEpoch() || !eb.IsLiveObject(p) || !eb.IsA(p, "Pawn")) return;
    // not LockDesiredRotation(false): it also puts the class's RotationRate back (RVA 0x65eeb0)
    Field<uint32_t>(p, Pawn_Flags578) &= ~(Pawn_bLockDesiredRotation | Pawn_bDesiredRotationSet);
    if (s_facingLogs++ < 60) Log("Puppet: our own " + eb.NameWithNumber(p) + " turns with us again");
}

static void HoldFacing(EngineBridge& eb, APawn* pawn) {
    if (s_facingPawn != pawn || s_facingEpoch != eb.WorldEpoch()) {
        LetFacingGo(eb);
        if (Field<uint32_t>(pawn, Pawn_Flags578) & Pawn_bLockDesiredRotation) return;   // the game's own lock: not ours to end
        s_facingPawn = pawn;
        s_facingEpoch = eb.WorldEpoch();
        if (s_facingLogs++ < 60) Log("Puppet: the host places our own " + eb.NameWithNumber(pawn) + ": it faces as on the host, not where we look");
    }
    s_facingMs = EngineBridge::NowMs();
    Field<uint32_t>(pawn, Pawn_Flags578) |= Pawn_bLockDesiredRotation;
}

void PuppetFacingTick() {
    if (s_facingPawn && EngineBridge::NowMs() - s_facingMs > 400.0) LetFacingGo(EngineBridge::Get());
}

bool EngineBridge::ApplyPuppetTransform(APawn* pawn, const FVector& pos, const FRotator& rot, const FVector& vel) {
    if (!pawn) return false;
    if (NetManager::Get().IsClient() && pawn == PlayerPawn() && IsA(pawn, "BioPawn")) HoldFacing(*this, pawn);   // v0.21.271
    if (IsA(pawn, "Pawn")) MeasureOwnTurn(*this, pawn, rot.Yaw, vel, (m_puppetMode & 256) == 0);   // v0.21.270: on unless the probe says no
    if (m_puppetMode & 1) Field<uint8_t>(pawn, Actor_Physics) = 1;   // PHYS_Walking
    Parms::SetLocation loc{ { pos.X, pos.Y, pos.Z }, 0, 0 };
    if (m_puppetMode & 4) {
        const FVector cur = Location(pawn);
        Parms::ActorMove mv{ { pos.X - cur.X, pos.Y - cur.Y, pos.Z - cur.Z }, 0 };
        Call(pawn, "Move", "Actor", &mv);
        loc.ReturnValue = mv.ReturnValue;
    } else {
        Call(pawn, "SetLocation", "Actor", &loc);
    }
    Parms::SetRotation r{ { rot.Pitch, rot.Yaw, rot.Roll }, 0 };
    Call(pawn, "SetRotation", "Actor", &r);
    // v0.18.76 (user's low-priority list 6 Nov: "a little jittery on fast turns, the body takes a few ms to catch up", o3): the
    // pawn's rotation physics turns it toward DesiredRotation at its RotationRate every tick, so a puppet we set by Rotation alone
    // was pulled back toward the old heading on a fast turn; the desired rotation follows ours now
    if (IsA(pawn, "Pawn")) Field<FRotator>(pawn, Pawn_DesiredRotation) = FRotator(rot.Pitch, rot.Yaw, rot.Roll);

    Field<FVector>(pawn, Actor_Velocity) = vel;
    if (!(m_puppetMode & 2)) Field<FVector>(pawn, Actor_Acceleration) = vel;
    if (IsA(pawn, "BioPawn")) {
        const float speed = vel.Size2D();
        uint32_t& walkFlags = Field<uint32_t>(pawn, Pawn_Flags574);
        if (speed > 15.0f) {
            if (speed < 280.0f) walkFlags |= Pawn_bIsWalking; else walkFlags &= ~Pawn_bIsWalking;
            Field<float>(pawn, BioPawn_fMoveMag) = std::min(1.0f, speed / 250.0f);
            Field<float>(pawn, BioPawn_AnimMoveSpeedSnapshot) = speed;
        } else {
            Field<float>(pawn, BioPawn_fMoveMag) = 0.0f;
            Field<float>(pawn, BioPawn_AnimMoveSpeedSnapshot) = 0.0f;
        }
    }
    Field<uint32_t>(pawn, Actor_Flags264) &= ~Actor_bJustTeleported;
    return loc.ReturnValue != 0;
}

bool EngineBridge::SetAIEnabled(APawn* pawn, bool enabled) {
    AController* ctrl = ControllerOf(pawn);
    if (!ctrl || !IsA(ctrl, "SFXAI_NativeBase")) return false;
    Parms::EnableAI p{ enabled ? 1u : 0u, AIRequester_Coop, 0 };
    return Call(ctrl, "EnableAI", "SFXAI_NativeBase", &p);
}

float EngineBridge::GetHealth(APawn* p) {
    Parms::FloatReturn r{ -1.0f };
    return Call(p, "GetCurrentHealth", "BioPawn", &r) ? r.ReturnValue : -1.0f;
}

float EngineBridge::GetMaxHealth(APawn* p) {
    Parms::FloatReturn r{ -1.0f };
    return Call(p, "GetMaxHealth", "BioPawn", &r) ? r.ReturnValue : -1.0f;
}

float EngineBridge::GetShields(APawn* p) {
    Parms::FloatReturn r{ -1.0f };
    return Call(p, "GetCurrentShields", "BioPawn", &r) ? r.ReturnValue : -1.0f;
}

float EngineBridge::GetMaxShields(APawn* p) {
    Parms::FloatReturn r{ -1.0f };
    return Call(p, "GetMaxShields", "BioPawn", &r) ? r.ReturnValue : -1.0f;
}

bool EngineBridge::SetHealth(APawn* p, float value) {
    if (!p) return false;
    auto& modules = Field<TArray<UObject*>>(p, Actor_Modules);
    if (!modules.Data || modules.Count <= 0 || modules.Count > 64) return false;
    for (int i = 0; i < modules.Count; ++i) {
        UObject* m = modules.Data[i];
        if (m && IsA(m, "SFXModule_DamageNativeBase")) {
            Parms::SetCurrentHealth s{ value, 1 };
            return Call(m, "SetCurrentHealth", "SFXModule_DamageNativeBase", &s);
        }
    }
    return false;
}

static UObject* DifficultyHandlerOf(EngineBridge& eb);   // defined with the difficulty helpers below

bool EngineBridge::SetMaxHealth(APawn* p, float value) {
    if (!p || value <= 0.0f) return false;
    auto& modules = Field<TArray<UObject*>>(p, Actor_Modules);
    if (!modules.Data || modules.Count <= 0 || modules.Count > 64) return false;
    for (int i = 0; i < modules.Count; ++i) {
        UObject* m = modules.Data[i];
        if (m && IsA(m, "SFXModule_DamageNativeBase")) {
            Parms::InitializeMaxHealth s{ value };
            return Call(m, "InitializeMaxHealth", "SFXModule_DamageNativeBase", &s);
        }
    }
    return false;
}

bool EngineBridge::GetAIDamageScale(float& out) {
    UObject* dh = DifficultyHandlerOf(*this);
    if (!dh) return false;
    out = Field<float>(dh, DifficultyHandler_OutAIDamageScale);
    return true;
}

bool EngineBridge::SetAIDamageScale(float v) {
    UObject* dh = DifficultyHandlerOf(*this);
    if (!dh || !(v >= -1.0f) || v > 100.0f) return false;   // bonus; the damage factor 1 + v stays >= 0
    Field<float>(dh, DifficultyHandler_OutAIDamageScale) = v;
    return true;
}

// v0.21.172 (E4009-1, ME2's gunship in 004009): BioPawn.GetCurrentShields adds up every SFXShield_Base a pawn holds, GetShields gives the
// first only. The total was written into the first one, so with two of them every write added the others' points again. ME3 loadouts
// never list two, but a Cerberus shield generator (SFXPlaceable_Generator.UpdateShieldedPawns) gives a pawn whose own shield isn't an
// SFXShield_Energy (a Phantom's barrier) an SFXShield_TempEnergy on top, by its script one on each pass. `value` is the total: a drop is
// taken from them in the inventory's order, as SFXInventoryManager.ProcessDamage passes a hit on; a rise fills each to its maximum in the
// same order, and what no maximum holds goes to the first (a copy's own maximum can be below the host's).
bool EngineBridge::SetShields(APawn* p, float value) {
    const std::vector<UObject*> layers = ShieldLayers(*this, p);
    if (layers.size() > 1) {
        float total = 0.0f;
        std::vector<float> before, now;
        for (UObject* s : layers) { before.push_back(std::max(0.0f, Field<float>(s, Shield_CurrentShields))); total += before.back(); }
        now = before;
        float left = std::max(0.0f, value) - total;   // below 0: to take off; above 0: to add
        for (size_t i = 0; i < layers.size(); ++i) {
            if (left < 0.0f) { const float d = std::min(now[i], -left); now[i] -= d; left += d; }
            else if (left > 0.0f) { const float d = std::clamp(Field<float>(layers[i], Shield_MaxShieldsValue) - now[i], 0.0f, left); now[i] += d; left -= d; }
        }
        if (left > 0.0f) now[0] += left;
        bool ok = true;
        for (size_t i = 0; i < layers.size(); ++i) {
            if (now[i] == before[i]) continue;
            Parms::SetCurrentShields s{ now[i] };
            ok = Call(layers[i], "SetCurrentShields", "SFXShield_Base", &s) && ok;
        }
        static int s_logs = 0;
        static double s_lastMs = -1.0e9;
        const double t = NowMs();
        if (s_logs < 60 && t - s_lastMs > 1000.0) {
            ++s_logs;
            s_lastMs = t;
            char head[96];
            snprintf(head, sizeof(head), " holds %d shields, set together, total %.0f -> %.0f:", static_cast<int>(layers.size()), total, value);
            Log("EngineBridge: " + NameWithNumber(p) + head + ShieldLayersText(*this, layers));
        }
        return ok;
    }
    Parms::PtrReturn r{ nullptr };
    if (!Call(p, "GetShields", "BioPawn", &r) || !r.ReturnValue) return false;
    Parms::SetCurrentShields s{ value };
    return Call(static_cast<UObject*>(r.ReturnValue), "SetCurrentShields", "SFXShield_Base", &s);
}

bool EngineBridge::IsDead(const APawn* p) const {
    return p && (Field<uint32_t>(p, BioPawn_FlagsE20) & BioPawn_bIsDead) != 0;
}

// v0.4.7. Stage 3 run 7: a downed squadmate never showed as down (bIsDead stayed clear while it
// lay on the ground). Henchmen go down through the native Pawn.IsDead (health 0) and are brought
// back with Resurrect; MP uses bIsDowned.
bool EngineBridge::IsDownOrDead(APawn* p) {
    if (!p) return false;
    // v0.21.89: the BioPawn flags only on a BioPawn (the host's PlayerPawn can be a mounted gun, me3-qa 003134)
    if (IsA(p, "BioPawn") && (Field<uint32_t>(p, BioPawn_FlagsE20) & (BioPawn_bIsDead | BioPawn_bIsDowned))) return true;
    Parms::BoolReturn r{ 0 };
    if (Call(p, "IsDead", "Pawn", &r) && r.ReturnValue) return true;
    const float h = GetHealth(p);
    return h >= 0.0f && h <= 0.0f + 0.01f && GetMaxHealth(p) > 0.0f;
}

int EngineBridge::CurrentGameMode() {
    if (!m_pc || !IsA(m_pc, "BioPlayerController")) return -1;
    UObject* mgr = Field<UObject*>(m_pc, BioPC_GameModeManager2);
    return mgr ? Field<uint8_t>(mgr, GameModeManager_CurrentMode) : -1;
}

void EngineBridge::SetMin1Health(APawn* p, bool enabled) {
    if (!p || !IsA(p, "BioPawn")) return;   // v0.21.244 (E4568-1): a mounted gun is a smaller object, the flag lies past its end
    uint32_t& f = Field<uint32_t>(p, BioPawn_FlagsE1C);
    if (enabled) f |= BioPawn_bMin1Health; else f &= ~BioPawn_bMin1Health;
}

bool EngineBridge::ApplyDamage(APawn* victim, float amount, APawn* instigatorPawn, const char* damageType) {
    if (!victim || amount <= 0.0f) return false;
    Parms::TakeDamage d{};
    d.DamageAmount = amount;
    d.EventInstigator = instigatorPawn ? ControllerOf(instigatorPawn) : nullptr;
    FVector loc = Location(victim);
    d.HitLocation = { loc.X, loc.Y, loc.Z };
    d.DamageType = FindClass(damageType ? damageType : "SFXDamageType");
    if (!d.DamageType) d.DamageType = FindClass("SFXDamageType");
    d.DamageCauser = instigatorPawn;
    return Call(victim, "TakeDamage", "BioPawn", &d);
}

bool EngineBridge::IsCombatMissionMap(const std::string& mapName) {
    if (mapName.empty() || mapName == "None") return false;
    std::string lower = mapName;
    std::transform(lower.begin(), lower.end(), lower.begin(), ::tolower);
    if (!(lower.rfind("biop_", 0) == 0 || lower.rfind("biod_", 0) == 0)) return false;
    // v0.21.141 (me3-qa 003693): BioP_SPNov is out of this list. It is a combat map (its Main_Sequence runs
    // SFXSeqAct_ForceCombatOn, BioP_SPNov.txt; 13+ Cerberus in 003687), so the enemy sync was off there.
    static const char* nonCombat[] = { "biop_nor", "biod_nor", "biop_cithub", "biod_cithub", "biop_citprs", "biop_citapt", "biod_citapt",
                                       "biop_char", "biop_entry", "entrymenu", "biop_start" };
    for (const char* n : nonCombat) if (lower.rfind(n, 0) == 0) return false;
    return true;
}

static UObject* DifficultyHandlerOf(EngineBridge& eb) {
    UObject* wi = eb.WorldInfo();
    UObject* gri = wi ? Field<UObject*>(wi, WorldInfo_GRI) : nullptr;
    if (!gri || !eb.IsA(gri, "SFXGRI")) return nullptr;
    UObject* dh = Field<UObject*>(gri, SFXGRI_DifficultyHandler);
    return (dh && eb.IsA(dh, "SFXDifficultyHandler")) ? dh : nullptr;
}

int EngineBridge::GetPlotBool(int index) {
    if (!m_worldInfo || !IsA(m_worldInfo, "BioWorldInfo")) return -1;
    Parms::ObjectReturn g{};
    if (!Call(m_worldInfo, "GetGlobalVariables", "BioWorldInfo", &g) || !g.ReturnValue) return -1;
    Parms::PlotGetBool b{};
    b.nIndex = index;
    if (!Call(static_cast<UObject*>(g.ReturnValue), "GetBool", "BioGlobalVariableTable", &b)) return -1;
    return b.ReturnValue ? 1 : 0;
}

int EngineBridge::GetMedigel(APawn* pawn) {
    if (!pawn || !IsA(pawn, "BioPawn")) return -1;
    Parms::GetInventoryResource p{};
    p.eResourceType = InvResource_MediGel;
    p.ReturnValue = -1;
    return Call(pawn, "GetInventoryResource", "BioPawn", &p) ? p.ReturnValue : -1;
}

bool EngineBridge::AdjustMedigel(APawn* pawn, int delta) {
    if (!pawn || delta == 0 || !IsA(pawn, "BioPawn")) return false;
    Parms::AdjustInventoryResource p{};
    p.eResourceType = InvResource_MediGel;
    p.nAmt = delta;
    p.bNotifyTicker = 0;
    return Call(pawn, "AdjustInventoryResource", "BioPawn", &p);
}

int EngineBridge::GetDifficulty() {
    UObject* dh = DifficultyHandlerOf(*this);
    return dh ? Field<uint8_t>(dh, DifficultyHandler_CurrentDifficulty) : -1;
}

bool EngineBridge::SetDifficulty(int level) {
    if (level < 0 || level > 4) return false;
    UObject* dh = DifficultyHandlerOf(*this);
    if (!dh) return false;
    Field<uint8_t>(dh, DifficultyHandler_CurrentDifficulty) = static_cast<uint8_t>(level);
    Field<uint32_t>(dh, DifficultyHandler_Flags0FC) |= DifficultyHandler_bNeedsUpdate;
    Parms::NoParms p{};
    return Call(dh, "Update", "SFXDifficultyHandler", &p);
}

const char* EngineBridge::DifficultyName(int level) {
    static const char* kNames[] = { "Narrative", "Casual", "Normal", "Hardcore", "Insanity" };
    return (level >= 0 && level <= 4) ? kNames[level] : "unknown";
}

void EngineBridge::ReturnToMainMenu(const std::string& why, bool force) {
    if (!force && !GameState::Get().Settings().menuOnSessionEnd.load()) return;   // v0.11.0: loads force it
    if (!m_pc || !m_worldInfo || m_mapName == "None") return;
    std::string lower = m_mapName;
    std::transform(lower.begin(), lower.end(), lower.begin(), ::tolower);
    if (lower == "entrymenu") return;                       // already there
    SetInputLocked(false);
    Log("EngineBridge: returning to the main menu (" + why + ")");
    GameState::Get().SetStatus(why + " Returning to the main menu...");
    // v0.18.6 (WORKLIST_2026-10-21 T1.1, Player 2 froze at 16:56:39 on `open EntryMenu` sent from our tick while a
    // matinee played; the stall dump's game thread waited inside the engine tick's travel): the trip runs after this
    // frame's PlayerTick, through the pause menu's own route (SFXGUIInteraction.HackReloadMainMenu); the console's
    // `open EntryMenu` only when that route isn't there.
    if (m_menuTravelQueued) return;
    m_menuTravelQueued = true;
    QueueAfterTick([this]() {
        m_menuTravelQueued = false;
        if (!m_pc || LowerAscii(m_mapName) == "entrymenu") return;
        Parms::ObjectReturn gi{};
        UObject* gui = IsA(m_pc, "BioPlayerController") && Call(m_pc, "GetSFXUIController", "BioPlayerController", &gi) ? static_cast<UObject*>(gi.ReturnValue) : nullptr;
        Parms::NoParms none{};
        if (gui && Call(gui, "HackReloadMainMenu", "SFXGUIInteraction", &none)) { Log("EngineBridge: main menu through SFXGUIInteraction.HackReloadMainMenu (the pause menu's route)"); return; }
        Log("EngineBridge: the pause menu's route isn't there (" + std::string(gui ? "HackReloadMainMenu failed" : "no SFXGUIInteraction") + "); console 'open EntryMenu'");
        if (!ExecuteConsoleCommand(L"open EntryMenu")) Log("EngineBridge: 'open EntryMenu' could not be issued");
    });
}

UObject* EngineBridge::SfxEngine() {
    static UObject* s_engine = nullptr;
    if (!s_engine || IsPendingKill(s_engine)) {
        s_engine = nullptr;
        UClass* engineClass = FindClass("SFXEngine");
        TArray<UObject*>* objs = GObjects();
        if (!engineClass || !objs) return nullptr;
        for (int32_t i = 0; i < objs->Count; ++i) {
            UObject* o = objs->Data[i];
            if (o && ClassOf(o) == engineClass && strncmp(Name(o), "Default__", 9) != 0) { s_engine = o; break; }
        }
    }
    return s_engine;
}

UObject* EngineBridge::CurrentSaveGame() {
    UObject* engine = SfxEngine();
    return engine ? Field<UObject*>(engine, SFXEngine_CurrentSaveGame) : nullptr;
}

bool EngineBridge::CanSave(std::string* reason) {
    if (!m_pc || !IsA(m_pc, "BioPlayerController")) { if (reason) *reason = "no BioPlayerController"; return false; }
    Parms::CanSave p{};
    if (!Call(m_pc, "CanSave", "BioPlayerController", &p)) { if (reason) *reason = "CanSave not found"; return false; }
    if (reason) *reason = FStringToUtf8(p.Reason);
    if (!p.ReturnValue && reason && reason->empty()) {
        // v0.18.14 (WORKLIST_2026-10-24b K3.1): the game's reason can be empty (a Kismet no-save whose KismetNoSaveReason
        // strref has no text); name the check that refused, in CanSave's own order where we can read it
        APawn* pawn = PlayerPawn();
        if (Field<uint32_t>(m_pc, BioPC_Flags_DA0) & BioPC_bKismetNoSave)
            *reason = "the level's Kismet turned saving off (BioSeqAct_ToggleSave; reason strref " +
                      std::to_string(Field<int32_t>(m_pc, BioPC_KismetNoSaveReason)) + ")";
        else if (pawn && !IsA(pawn, "SFXPawn_Player")) *reason = "not controlling Shepard (" + NameWithNumber(pawn) + ")";
        else if (pawn && IsDead(pawn)) *reason = "Shepard is dead";
        else *reason = "no reason text: combat, a save-blocking enemy spawner, the game mode (" + std::to_string(CurrentGameMode()) +
                       ") or a blocking action";
    }
    return p.ReturnValue != 0;
}

bool EngineBridge::QuickSave() {
    if (!m_pc || !IsA(m_pc, "BioPlayerController")) return false;
    Parms::NoParms p{};
    Log("EngineBridge: BioPlayerController.QuickSave");
    return Call(m_pc, "QuickSave", "BioPlayerController", &p);
}

// Save file name -> SFXSaveDescriptor: Save_0012 = manual #12, AutoSave/QuickSave/ChapterSave = their type.
static bool DescribeSaveFile(const std::string& file, uint8_t& type, int32_t& index, std::wstring& stem) {
    std::string base = file;
    const size_t dot = base.find_last_of('.');
    if (dot != std::string::npos) base = base.substr(0, dot);
    stem.assign(base.begin(), base.end());
    std::string lower = base;
    std::transform(lower.begin(), lower.end(), lower.begin(), ::tolower);
    index = 0;
    if (lower.rfind("save_", 0) == 0) {
        type = SaveGameType_Manual;
        index = std::atoi(lower.c_str() + 5);
        return index > 0;
    }
    if (lower == "autosave") { type = SaveGameType_Auto; return true; }
    if (lower == "quicksave") { type = SaveGameType_Quick; return true; }
    if (lower == "chaptersave") { type = SaveGameType_Chapter; return true; }
    return false;
}

bool EngineBridge::LoadSaveFile(const std::string& career, const std::string& file) {
    UObject* engine = SfxEngine();
    if (!engine) {
        Log("EngineBridge: LoadSaveFile: no SFXEngine");
        return false;
    }
    uint8_t type = 0; int32_t index = 0; std::wstring stem;
    if (!DescribeSaveFile(file, type, index, stem)) {
        Log("EngineBridge: LoadSaveFile: can't describe '" + file + "'");
        return false;
    }
    // What the Load menu does (SFXSFHandler_Load.Callback_ConfirmLoadGame in the LEX dump):
    // Engine.QueueSaveGameCommand(SaveGame_Load, descriptor, callback); the callback calls
    // Engine.LoadSaveFromCallback(Args) -> SetCurrentSaveGame + LoadSaveGame. We pass
    // LoadSaveFromCallback itself as the delegate, as BioPlayerController.QuickLoad does.
    UFunction* cb = FindFunction("LoadSaveFromCallback", "SFXEngine");
    if (!cb) { Log("EngineBridge: LoadSaveFile: SFXEngine.LoadSaveFromCallback not found"); return false; }
    std::vector<wchar_t> careerBuf(career.begin(), career.end()); careerBuf.push_back(L'\0');
    std::vector<wchar_t> nameBuf(stem.begin(), stem.end()); nameBuf.push_back(L'\0');
    Parms::QueueSaveGameCommand q{};
    q.Action = 1;                                   // ESFXSaveGameAction.SaveGame_Load
    q.SaveDescriptor.Career = { careerBuf.data(), static_cast<int32_t>(careerBuf.size()), static_cast<int32_t>(careerBuf.size()) };
    q.SaveDescriptor.SaveName = { nameBuf.data(), static_cast<int32_t>(nameBuf.size()), static_cast<int32_t>(nameBuf.size()) };
    q.SaveDescriptor.Index = index;
    q.SaveDescriptor.Type = type;
    Parms::ScriptDelegate d{ engine, Field<FNameRaw>(cb, Object_Name) };
    static_assert(sizeof(d) == sizeof(q.Callback), "delegate size");
    memcpy(&q.Callback, &d, sizeof(d));
    Log("EngineBridge: loading " + career + "/" + file + " (type " + std::to_string(type) + ", index " +
        std::to_string(index) + ") via SFXEngine.QueueSaveGameCommand(Load) -> LoadSaveFromCallback");
    SetInputLocked(false);
    return Call(engine, "QueueSaveGameCommand", "SFXEngine", &q);
}

bool EngineBridge::FindPlayerVariable(const std::string& name, FNameRaw* key, int* value) {
    UObject* engine = SfxEngine();
    if (!engine || name.empty()) return false;
    auto& elems = Field<TArray<uint8_t>>(engine, SFXEngine_PlayerVariables);
    if (!elems.Data || elems.Count <= 0 || elems.Count > 8192 ||
        !IsValidReadPtr(elems.Data, static_cast<size_t>(elems.Count) * PlayerVarElement_Stride)) return false;
    const std::string want = LowerAscii(name);
    for (int i = 0; i < elems.Count; ++i) {
        const uint8_t* e = elems.Data + static_cast<size_t>(i) * PlayerVarElement_Stride;
        const FNameRaw k = *reinterpret_cast<const FNameRaw*>(e);
        if ((k.Index >> 29) >= 8 || k.Number < 0 || k.Number > 100000) continue;
        if (LowerAscii(FNameToString(k)) != want) continue;
        Parms::GetPlayerVariable g{ k, 0 };
        if (!Call(engine, "GetPlayerVariable", "SFXEngine", &g)) continue;
        if (g.ReturnValue != *reinterpret_cast<const int32_t*>(e + PlayerVarElement_Value)) continue;   // a free slot's leftovers
        if (key) *key = k;
        if (value) *value = g.ReturnValue;
        return true;
    }
    return false;
}

// v0.15.1 (Cowork: a loadsave sent at "press any key" was called but nothing loaded): the title screen is EntryMenu
// with a live SFXGUI_SplashScreen; the main menu has none. A load queued there is ignored by the game.
bool EngineBridge::AtTitleScreen() {
    if (LowerAscii(m_mapName) != "entrymenu") return false;
    UClass* cls = FindClass("SFXGUI_SplashScreen");
    TArray<UObject*>* objs = GObjects();
    for (int32_t i = 0; cls && objs && i < objs->Count; ++i) {
        UObject* o = objs->Data[i];
        if (o && ClassOf(o) == cls && !IsPendingKill(o) && strncmp(Name(o), "Default__", 9) != 0) return true;
    }
    return false;
}

std::string EngineBridge::CurrentSaveFilename() {
    UObject* save = CurrentSaveGame();
    if (!save) return {};
    return FStringToUtf8(Field<FStringRaw>(save, SaveGame_Filename));
}

} // namespace ME3Coop
