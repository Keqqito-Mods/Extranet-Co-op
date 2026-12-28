#pragma once
// v0.19.0: what the ME1/ME2 ProcessEvent detours (src/Game/LE1|LE2/EngineBridgeGame.cpp) ask the port modules on the
// hot path. Plain atomics compared against the function's FName index: no string work per call.

#include <atomic>
#include <cstdint>

#include "EngineBridge.hpp"
#include "OpNet.hpp"

namespace ME3Coop {
namespace PortHooks {

// Client in a session: its own conversation-wheel picks are swallowed; the host's pick is queued instead (PortTalk).
// A pick takes SFXGameModeConversation.SelectResponse (keys, RESEARCH_LE2 E2 / RESEARCH_LE1 E2) or reaches the wheel's
// handler as BioSFHandler_(PC)Conversation.HandleEvent with command 2 (select and skip) or 4 (select).
extern std::atomic<bool> g_blockWheel;
extern std::atomic<uint32_t> g_selectResponseName;   // FName index of "SelectResponse" (0xFFFFFFFF until resolved)
extern std::atomic<uint32_t> g_handleEventName;      // FName index of "HandleEvent"
extern std::atomic<const void*> g_convHandlerClass;  // BioSFHandler_Conversation
extern std::atomic<const void*> g_pcConvHandlerClass;// BioSFHandler_PCConversation (ME2's wheel)
extern std::atomic<uint32_t> g_swallowedPicks;
// v0.20.57 (ME1 review O4): after BioSFHandler_Conversation.Update (the wheel's per-frame event) a client whose picks are
// blocked hides a wheel the game just filled (PortTalk). Resolved by ME1 only; ME2's stays unresolved.
extern std::atomic<uint32_t> g_sfUpdateName;         // FName index of "Update"
void OnConvHandlerUpdated(UObject* handler);         // PortTalk (game thread)
// v0.19.1 (WORKLIST_2026-10-20 R1.2): SequenceOp.Activated, seen before it runs (the input's impulse is still set).
extern std::atomic<uint32_t> g_activatedName;        // FName index of "Activated"
void OnSeqOpActivated(UObject* op);                  // PortScenes (game thread: ProcessEvent runs there)
// v0.19.118 (census N2): a client's own Kismet acting on "the player" (a SeqVar_Player) while it plays a squadmate acts on
// that squadmate: SeqAct_Teleport, ToggleInput, Possess, SetPhysics, SetVelocity, ChangeCollision reach their handler
// (Actor/Controller.On<Action>) through ProcessEvent on our PC or pawn. g_guardPC/g_guardPawn are set only while a client
// plays a squadmate (PortScenes, every tick), else null; GuardPlayerOp says whether to skip the call.
extern std::atomic<const void*> g_guardPC;
extern std::atomic<const void*> g_guardPawn;
constexpr int kGuardNames = 6;
extern std::atomic<uint32_t> g_guardNames[kGuardNames];
bool GuardPlayerOp(UObject* object, const void* parms);   // PortScenes (game thread): true = skip it
// v0.19.118 (census N4): a client in a mission skips its own Kismet damage ops (BioSeqAct_CauseDamage / AOECauseDamage,
// both script Activated): the host's run is the real one, and a drop ours made on an enemy copy went to the host as a damage
// report, counting it twice. Class pointers set by PortScenes while that holds, else null.
// v0.19.118 (census N7): and SFXSeqAct_SaveGame (ME2) anywhere in a session: saves are the host's (its latent Update still fires the outputs).
// census N5 (ME2): and SFXSeqAct_ExplodingPlaceable (an exploding object's blast damage) in missions, as the damage ops.
constexpr int kSkipOpClasses = 6;   // v0.21.153: ME2's BioSeqAct_KillPawn; v0.21.276: its SFXSeqAct_ForcePlayerIntoCover
extern std::atomic<const void*> g_skipOpClass[kSkipOpClasses];
// v0.21.169 (ME2, me2-qa 003402-003408): a client's own plot transitions inside a level's SEQ_DEBUG_* sequence (a directly opened map's
// default plot set-up, BioP_EndGm1's SEQ_DEBUG_SetDefaultVariables) are skipped: the host ran them and its plot reaches us (PortPlot)
extern std::atomic<const void*> g_debugTransitionClass;
bool IsDebugSequenceOp(UObject* op);                 // PortScenes: the op's sequence is named SEQ_DEBUG_*
void OnSkippedOp(UObject* op);                       // PortScenes: the log line
// v0.19.121 (census C for the ports): random picks follow the host in missions (PortOpResult). Before Activated, a client's copy
// may take the host's outputs (false = its script is skipped); after Activated the host sends the outputs it fired.
bool OpResultActivating(UObject* op);
void OpResultActivated(UObject* op);
// v0.19.11 (overnight Track 3 item 8, ME3's WorldSync::OnCameraUpdated): after Camera.UpdateCamera has made this frame's
// POV on our camera, a client mirroring the host's cutscene camera writes the host's (earlier writes are undone by the
// engine's own update). g_observedCamera is set only while mirroring (PortWorld, every tick), else null.
extern std::atomic<uint32_t> g_updateCameraName;     // FName index of "UpdateCamera"
extern std::atomic<const void*> g_observedCamera;
void OnCameraUpdated();                              // PortWorld
// v0.19.13 (Cowork's WORKLIST_0400 Q3: the mirrored camera showed in the log, not on screen): the view the renderer uses is
// PlayerController.GetPlayerViewPoint's out parameters (out_Location 0x0, out_Rotation 0x0C in both games' SDKs); while
// mirroring, PortWorld writes the host's camera into them after the call. g_observedController = our PC, else null.
extern std::atomic<uint32_t> g_viewPointName;        // FName index of "GetPlayerViewPoint"
extern std::atomic<const void*> g_observedController;
void OnViewPoint(void* parms);                       // PortWorld
// v0.19.13 (overnight Track 3 item 4): the squad selection screen (BioSFHandler_PartySelection; ME1's PC screen is its
// subclass BioSFHandler_PCPartySelection). The confirm box's answer FinalizeParty (bAPressed first in both games) may be
// turned into the game's Cancel by PortIntro (the host's hold); HandleEvent (the screen's Flash commands) is logged.
extern std::atomic<uint32_t> g_finalizePartyName;    // FName index of "FinalizeParty"
extern std::atomic<const void*> g_partySelectClass;
extern std::atomic<const void*> g_pcPartySelectClass;
void OnFinalizeParty(UObject* handler, void* parms); // PortIntro
void OnPartyHandleEvent(UObject* handler, uint8_t command);
// v0.19.16 (Track 3 item 5): BioPawn.OnPowerCast(SFXPower) (the host sends its party's casts) and, while a client plays a
// fake cast, the power script's OnImpact / EffectUnapply events of those scripts are swallowed (no damage, no effect; the
// game's fake-cast flag should already skip them). Names stay unresolved where the game registered no CastSupport (ME1).
extern std::atomic<uint32_t> g_powerCastName;        // FName index of "OnPowerCast"
extern std::atomic<uint32_t> g_onImpactName;         // "OnImpact"
extern std::atomic<uint32_t> g_effectUnapplyName;    // "EffectUnapply"
extern std::atomic<int> g_fakeScripts;               // how many scripts PortCastFx holds now (0: skip the lookup)
void OnPowerCast(UObject* pawn, void* parms);        // PortCastFx (game thread)
bool SwallowFakeImpact(UObject* script, bool unapply, const void* parms);   // PortCastFx: true = one of ours (counted)
// v0.20.23 (ME1, 000599): the game's hit event (PortGame::ReactSupport::hitEvent, ME1 BioPawn.TakeDamage), seen before and
// after it runs while a host has clients in a mission (g_reactArmed): PortReact sends the hit reaction it started.
extern std::atomic<uint32_t> g_hitEventName;
extern std::atomic<bool> g_reactArmed;
void OnHitBefore(UObject* object);                   // PortReact (game thread)
void OnHitAfter(UObject* object, const void* parms);
inline bool IsPartyScreen(UObject* object) {
    const void* cls = Field<const void*>(object, Sdk::Object_Class);
    return cls && (cls == g_partySelectClass.load(std::memory_order_relaxed) || cls == g_pcPartySelectClass.load(std::memory_order_relaxed));
}

// v0.19.157 (ME2 QA 001191: with the planets' map names empty, a client pilot's Land does nothing and fires nothing): the galaxy
// map's input handler (ME2 BioSFHandler_PCGalaxyMap.HandleInputEvent(BioGuiEvents nEvent, float), SFXGame.txt #120835) passes
// ProcessEvent; while a client holds the helm, each event is shown to the game (PortGame::GalaxySupport::input, via PortHelm),
// never swallowed. Resolved by ME2's detour only; ME1's stays unresolved.
extern std::atomic<uint32_t> g_inputEventName;          // FName index of "HandleInputEvent"
extern std::atomic<const void*> g_galaxyHandlerClass;   // BioSFHandler_PCGalaxyMap
extern std::atomic<bool> g_galaxyInputArmed;            // set by the game while we are a client pilot
void OnGalaxyInput(UObject* handler, uint8_t nEvent);   // PortHelm.cpp (game thread)

// After the call ran (the detour calls this after g_origProcessEvent).
inline void After(UObject* object, const Sdk::FNameRaw& fname, void* parms) {
    if (fname.Number == 0 && fname.Index == g_activatedName.load(std::memory_order_relaxed)) OpResultActivated(object);   // v0.19.121
    if (fname.Number == 0 && fname.Index == g_hitEventName.load(std::memory_order_relaxed) && g_reactArmed.load(std::memory_order_relaxed))
        OnHitAfter(object, parms);   // v0.20.23
    if (fname.Number == 0 && fname.Index == g_sfUpdateName.load(std::memory_order_relaxed) && g_blockWheel.load(std::memory_order_relaxed) &&
        Field<const void*>(object, Sdk::Object_Class) == g_convHandlerClass.load(std::memory_order_relaxed))
        OnConvHandlerUpdated(object);   // v0.20.57
    if (parms && object == g_observedController.load(std::memory_order_relaxed) && fname.Number == 0 &&
        fname.Index == g_viewPointName.load(std::memory_order_relaxed))
        OnViewPoint(parms);
    if (object == g_observedCamera.load(std::memory_order_relaxed) && fname.Number == 0 &&
        fname.Index == g_updateCameraName.load(std::memory_order_relaxed))
        OnCameraUpdated();
}

// False: swallow the call (don't run it).
inline bool Allow(UObject* object, const Sdk::FNameRaw& fname, const void* parms) {
    if (fname.Number != 0) return true;
    if (fname.Index == g_hitEventName.load(std::memory_order_relaxed) && g_reactArmed.load(std::memory_order_relaxed))
        OnHitBefore(object);         // v0.20.23: falls through (never swallowed)
    if (fname.Index == g_activatedName.load(std::memory_order_relaxed)) {
        OnSeqOpActivated(object);
        const void* cls = Field<const void*>(object, Sdk::Object_Class);
        bool skip = false;
        for (int i = 0; i < kSkipOpClasses && !skip; ++i)
            skip = cls && cls == g_skipOpClass[i].load(std::memory_order_relaxed);
        if (!skip && cls && cls == g_debugTransitionClass.load(std::memory_order_relaxed)) skip = IsDebugSequenceOp(object);   // v0.21.169
        const bool hostPick = !skip && !OpResultActivating(object);   // v0.19.121: the host's outputs set, its script skipped
        OpNet::Note(object, skip || hostPick);   // v0.19.119 (census #4, both ports): counted here, skipped or not
        if (skip) { OnSkippedOp(object); return false; }
        return !hostPick;
    }
    if (object && (object == g_guardPC.load(std::memory_order_relaxed) || object == g_guardPawn.load(std::memory_order_relaxed))) {
        for (int i = 0; i < kGuardNames; ++i)
            if (fname.Index == g_guardNames[i].load(std::memory_order_relaxed)) return !(parms && GuardPlayerOp(object, parms));
    }
    if (fname.Index == g_finalizePartyName.load(std::memory_order_relaxed)) {   // v0.19.13
        if (parms && IsPartyScreen(object)) OnFinalizeParty(object, const_cast<void*>(parms));
        return true;
    }
    if (fname.Index == g_handleEventName.load(std::memory_order_relaxed) && parms && IsPartyScreen(object))
        OnPartyHandleEvent(object, *static_cast<const uint8_t*>(parms));   // falls through: never a wheel handler
    if (fname.Index == g_inputEventName.load(std::memory_order_relaxed) && parms && g_galaxyInputArmed.load(std::memory_order_relaxed) &&
        Field<const void*>(object, Sdk::Object_Class) == g_galaxyHandlerClass.load(std::memory_order_relaxed))
        OnGalaxyInput(object, *static_cast<const uint8_t*>(parms));   // v0.19.157: falls through (never swallowed)
    if (fname.Index == g_powerCastName.load(std::memory_order_relaxed)) {   // v0.19.16
        if (parms) OnPowerCast(object, const_cast<void*>(parms));
        return true;
    }
    if (g_fakeScripts.load(std::memory_order_relaxed) > 0) {
        if (fname.Index == g_onImpactName.load(std::memory_order_relaxed) && SwallowFakeImpact(object, false, parms)) return false;
        if (fname.Index == g_effectUnapplyName.load(std::memory_order_relaxed) && SwallowFakeImpact(object, true, parms)) return false;
    }
    if (!g_blockWheel.load(std::memory_order_relaxed)) return true;
    if (fname.Index == g_selectResponseName.load(std::memory_order_relaxed)) {
        g_swallowedPicks.fetch_add(1, std::memory_order_relaxed);
        return false;
    }
    if (fname.Index == g_handleEventName.load(std::memory_order_relaxed) && parms) {
        const void* cls = Field<const void*>(object, Sdk::Object_Class);
        if (cls && (cls == g_convHandlerClass.load(std::memory_order_relaxed) || cls == g_pcConvHandlerClass.load(std::memory_order_relaxed))) {
            const uint8_t cmd = *static_cast<const uint8_t*>(parms);
            if (cmd == 2 || cmd == 4) { g_swallowedPicks.fetch_add(1, std::memory_order_relaxed); return false; }
        }
    }
    return true;
}

} // namespace PortHooks
} // namespace ME3Coop
