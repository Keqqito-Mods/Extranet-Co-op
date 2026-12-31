// SquadStoryBorrow (v0.13.0, stage 9 §1): the host's story borrows a squadmate a player controls.
//
// User report (2026-10-16, Mars): the client controlled Kaidan; a scene needed Kaidan and the game waited
// until the client switched squadmates. While a player controls a squadmate, the host's copy has its AI off
// (requester 64) and follows the client's transforms, and on the client the PlayerController possesses it,
// so a Kismet latent action that walks it to a mark (SeqAct_AIMoveToActor, SFXSeqAct_AIGoHere, MoveToNode,
// HenchmanUseInteractionPoint, ...) never finishes. Releasing the claim fixed it.
//
// Host: every 250 ms each claimed squadmate is checked for a story use, in this order:
//   * hidden by the story (bHidden: scene swaps, Anderson's hides in the prologue);
//   * a latent Kismet action targeting the pawn or its controller (Actor.LatentActions: the engine adds a
//     latent action to every actor it works on and removes it when done);
//   * a running Kismet op (Sequence.ActiveSequenceOps of the sequences KismetSync knows) with the pawn or
//     its controller in a variable link (matinees, conversations, SFX latent actions);
//   * the host in a cutscene or conversation (WorldSync::LocalCinematic) for 1.5 s.
// A use seen for 0.5 s lends the squadmate: AI back on, the client's transforms ignored, StoryBorrow
// {slot, active=1} to everyone and the pawn's transforms broadcast under that player's slot. When nothing
// needs it for 2 s and the host is back in normal play (game mode 0, no cutscene), it is given back. The
// class names seen are logged once per world, so the list of what counts can be trimmed from data.
// Client: releases possession (its copy goes back to its own AI so its own Kismet copy can finish too),
// watches the host like in a special section, shows a banner, keeps its copy within 800 units of the host's
// copy, and on return puts it where the host's copy is before taking control again.
//
// v0.15.0 (first 3-player session: control was lost whenever a companion spoke; two lends ran 273 s and
// 360 s): voice lines (BioSeqAct_FaceOnlyVO) and banter (StartConversation outside a conversation, ambient
// conversations) never lend; the player keeps control and the line plays on the pawn. A matinee counts only
// while it plays (not paused, not looping) with the pawn as one of its group actors. A lend outside a cutscene
// or conversation ends after 60 s (then no new lend for 30 s, except in a cutscene). v0.15.0-v0.18.6 also had a
// "Take my squadmate back" button (StoryTakeBack); the user removed it in v0.18.7 (control comes back by itself). A claim of
// a squadmate the story is using is granted and lent at once ("yours once the scene is over").
//
// Game thread only (SquadManager::Tick and packet handlers).

#include <algorithm>
#include <cctype>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <vector>

#include "Core/Log.hpp"
#include "Network/NetManager.hpp"
#include "Util/Validation.hpp"
#include "GameState.hpp"
#include "CutsceneWatch.hpp"
#include "GameState.hpp"
#include "KismetSync.hpp"
#include "SquadManager.hpp"
#include "WorldSync.hpp"

namespace ME3Coop {

using namespace Sdk;

namespace {
constexpr double kCheckMs = 250.0;
// v0.21.184 (E4216-1): the lend's reason when its squadmate went with its level (the client reads it)
constexpr const char* kLendGone = "its squadmate left this world";
constexpr double kLendGoneMs = 3000.0;
constexpr double kConvSettleMs = 1000.0;        // v0.21.185 (E4222-1): the next scene can start this long after a talk's end
constexpr double kLendAfterMs = 500.0;          // a use must last this long (one-frame ops don't count)
constexpr double kLendCinematicAfterMs = 1500.0;
// nothing needs it and normal play for this long. v0.21.207 (the user, 27 Dec: "the borrows still tend to hold the character for a second
// or two"): 2 s until then; of 195 returns in QA's logs 180 had control within 0.5 s of the give-back, so this wait was the delay
constexpr double kReturnAfterMs = 1000.0;
constexpr double kRelentReturnMs = 5000.0;      // v0.21.207: lent again within 15 s of the last return by a scene (10 s until then)
constexpr double kCtrlWaitMs = 15000.0;         // v0.21.207: the longest we protect a squadmate given back whose player isn't seen playing it
constexpr float kClientDriftUnits = 800.0f;     // client: correct its own copy beyond this
constexpr double kLendCapMs = 60000.0;          // v0.15.0: longest lend outside a cutscene or conversation
constexpr double kRepairCapMs = 600000.0;       // v0.21.268 (E647-1): the rooftop's repair of the guns lasts as long as its waves
constexpr double kQuietAfterReturnMs = 30000.0; // v0.15.0: after the cap or a take-back, no new lend (but cutscenes)
constexpr float kStillUnits = 30.0f;            // v0.18.15 (L3): a matinee "moving it" that hasn't moved it this far ...
constexpr double kStillMs = 3000.0;             // ... for this long no longer holds it
constexpr double kPointForceMs = 20000.0;       // v0.18.15 (L3): an interaction point held this long is completed by the host
constexpr double kWatchSectionQuietMs = 12000.0; // v0.18.15: a watched section ends when its ops have been quiet this long
                                                 // (the decontamination sweep loops every ~8.5 s until the exit door is used)

// v0.15.0: ops that use a pawn without moving it. Their line plays on the pawn the player controls.
const char* NoLendWhy(const char* cls) {
    static const struct { const char* part; const char* why; } kNoLend[] = {
        { "FaceOnlyVO", "a voice line" }, { "AmbientConv", "ambient conversation" }, { "StartConversation", "banter" },
        { "PlayVO", "a voice line" }, { "Bark", "a voice line" }, { "LookAt", "a look-at" }, { "Gesture", "a gesture" },
    };
    for (const auto& k : kNoLend) if (strstr(cls, k.part)) return k.why;
    return nullptr;
}

// v0.18.6 (WORKLIST_2026-10-21 T4.3): the last key time of a group's movement tracks (-1: none).
float MoveTrackEnd(UObject* group) { return CutsceneWatch::GroupMoveEnd(group); }

// v0.18.6 (T4.4/T4.5, s24 the tram ride at 17:54:48 and s22 the cable cars): a matinee that moves a vehicle (a non-pawn
// InterpActor of its own, or the mover the pawn stands on) carries the pawn: the player keeps control and rides it.
std::string RideOf(UObject* interp, UObject* pawn) {
    EngineBridge& eb = EngineBridge::Get();
    if (UObject* base = Field<UObject*>(pawn, Actor_Base))
        if (eb.IsLiveObject(base) && eb.IsA(base, "InterpActor")) return eb.NameWithNumber(base);
    auto& groups = Field<TArray<UObject*>>(interp, Interp_GroupInst);
    const FVector at = eb.Location(static_cast<AActor*>(pawn));
    for (int i = 0; groups.Data && i < std::min(groups.Count, 64); ++i) {
        UObject* gi = groups.Data[i];
        if (!gi || !IsValidReadPtr(gi, InterpGroupInst_GroupActor + 8)) continue;
        UObject* a = Field<UObject*>(gi, InterpGroupInst_GroupActor);
        UObject* g = Field<UObject*>(gi, InterpGroupInst_Group);
        if (!a || !g || a == pawn || !eb.IsLiveObject(a) || !eb.IsA(a, "InterpActor") || MoveTrackEnd(g) < 0.0f) continue;
        if ((eb.Location(static_cast<AActor*>(a)) - at).Size() < 1000.0f) return eb.NameWithNumber(a);
    }
    return {};
}

// v0.15.0: a matinee holds a pawn only while it plays it: playing, not paused, not looping (ambient loops),
// with the pawn (or its controller) as a group actor. "" = it doesn't.
std::string MatineeUse(UObject* interp, const std::vector<UObject*>& objs, std::string* ignored = nullptr) {
    EngineBridge& eb = EngineBridge::Get();
    if (!IsValidReadPtr(interp, Interp_Flags + 4)) return {};
    const uint32_t f = Field<uint32_t>(interp, Interp_Flags);
    auto& groups = Field<TArray<UObject*>>(interp, Interp_GroupInst);
    // v0.18.28 (WORKLIST_2026-10-27 A2): a loop that holds the pawn says so (the anim-state line's "played by" names it, and
    // SquadManager::LoopHoldTick makes it let go of a player's squadmate)
    if ((f & Interp_bIsPlaying) && (f & Interp_bLooping) && !(f & Interp_bPaused) && ignored) {
        for (int i = 0; groups.Data && i < std::min(groups.Count, 64); ++i) {
            UObject* gi = groups.Data[i];
            if (!gi || !IsValidReadPtr(gi, InterpGroupInst_GroupActor + 8)) continue;
            UObject* actor = Field<UObject*>(gi, InterpGroupInst_GroupActor);
            if (!actor || std::find(objs.begin(), objs.end(), actor) == objs.end()) continue;
            *ignored = "SeqAct_Interp " + eb.NameWithNumber(interp) + " (looping: never a lend; it lets go of a player's squadmate)";
            break;
        }
    }
    if (!(f & Interp_bIsPlaying) || (f & (Interp_bPaused | Interp_bLooping))) return {};
    for (int i = 0; groups.Data && i < std::min(groups.Count, 64); ++i) {
        UObject* gi = groups.Data[i];
        if (!gi || !IsValidReadPtr(gi, InterpGroupInst_GroupActor + 8)) continue;
        UObject* actor = Field<UObject*>(gi, InterpGroupInst_GroupActor);
        if (!actor || std::find(objs.begin(), objs.end(), actor) == objs.end()) continue;
        std::string group;
        UObject* g = Field<UObject*>(gi, InterpGroupInst_Group);
        if (g) group = eb.FNameToString(Field<FNameRaw>(g, InterpGroup_GroupName));
        // v0.18.4 (WORKLIST_2026-10-20d S2.4, the tram banter at 21:16:23 lent both squadmates): a matinee needs the pawn
        // only when it moves it (a movement track in its group) or plays a cinematic camera (a director group); banter
        // that only animates a face or the body while the squadmate walks keeps it with its player.
        bool moves = false;
        auto& tracks = Field<TArray<UObject*>>(g ? g : gi, InterpGroup_InterpTracks);
        for (int t = 0; g && tracks.Data && t < std::min(tracks.Count, 32) && !moves; ++t)
            moves = tracks.Data[t] && eb.IsA(tracks.Data[t], "InterpTrackMove");
        bool camera = false;
        for (int k = 0; !moves && groups.Data && k < std::min(groups.Count, 64) && !camera; ++k) {
            UObject* gk = groups.Data[k];
            UObject* grp = (gk && IsValidReadPtr(gk, InterpGroupInst_Group + 8)) ? Field<UObject*>(gk, InterpGroupInst_Group) : nullptr;
            camera = grp && eb.IsA(grp, "InterpGroupDirector");
        }
        if (!moves && !camera) continue;
        // v0.18.15 (WORKLIST_2026-10-25 L3, SeqAct_Interp_274 "with a cinematic camera" lent 108 s while the host played): a
        // director group counts only while the host really looks through a camera actor
        if (camera) {
            AActor* view = eb.GetViewTarget();
            if (!view || !eb.IsA(view, "CameraActor")) {
                if (ignored) *ignored = "SeqAct_Interp " + eb.NameWithNumber(interp) + " (group " + group + ": its cinematic camera isn't the host's view)";
                continue;
            }
        }
        if (!camera) {
            // v0.18.6 (T4.3, the turret scene's 187 s "moving it" lend): the pawn is the matinee's only while its own
            // movement keys run, not until the whole matinee ends.
            const float trackEnd = MoveTrackEnd(g);
            const float pos = Field<float>(interp, Interp_Position);
            if (trackEnd >= 0.0f && pos > trackEnd + 0.25f) {
                UObject* data = Field<UObject*>(interp, Interp_InterpData);
                char why[200];
                snprintf(why, sizeof(why), "SeqAct_Interp %s (group %s: its moves end at %.1f s of the matinee's %.1f s)",
                         eb.NameWithNumber(interp).c_str(), group.c_str(), trackEnd, data ? Field<float>(data, InterpData_InterpLength) : -1.0f);
                if (ignored) *ignored = why;
                continue;
            }
            const std::string ride = RideOf(interp, objs[0]);
            if (!ride.empty()) {
                if (ignored) *ignored = "SeqAct_Interp " + eb.NameWithNumber(interp) + " (group " + group + ": a ride on " + ride + ")";
                continue;
            }
        }
        return "SeqAct_Interp " + eb.NameWithNumber(interp) + (group.empty() ? "" : " (group " + group + ")") + (camera ? " with a cinematic camera" : " moving it");
    }
    return {};
}
}

static std::string SquadName(SquadmateID id) {
    const SquadmateInfo* info = GetSquadmateInfo(id);
    if (!info) return "Your squadmate";
    std::string n = info->name;
    const size_t sp = n.find(' ');
    return sp == std::string::npos ? n : n.substr(0, sp);    // "Kaidan", "Garrus", "EDI"
}

// "" = nothing needs the pawn. detailed = list every latent action (storywatch) instead of the first.
// v0.15.0: ops that don't move the pawn (voice lines, banter, idle matinees) don't count; with `ignored`,
// what was skipped is listed there.
std::string SquadManager::StoryUseOf(APawn* pawn, bool withCinematic, bool* cinematicOnly, bool detailed, std::string* ignored) {
    EngineBridge& eb = EngineBridge::Get();
    if (cinematicOnly) *cinematicOnly = false;
    if (!pawn) return {};
    std::string out;
    auto add = [&](const std::string& s) { out += (out.empty() ? "" : "; ") + s; };
    auto skip = [&](const std::string& s) { if (ignored && ignored->find(s) == std::string::npos) *ignored += (ignored->empty() ? "" : "; ") + s; };
    if (Field<uint32_t>(pawn, Actor_Flags25C) & Actor_bHidden) {
        add("hidden by the story");
        if (!detailed) return out;
    }
    std::vector<UObject*> objs{ pawn };
    if (AController* c = eb.ControllerOf(pawn)) objs.push_back(c);
    // Why an op counts ("" = it doesn't; why it doesn't goes to `ignored`).
    auto opUse = [&](UObject* op) -> std::string {
        const char* cls = eb.Name(eb.ClassOf(op));
        if (const char* why = NoLendWhy(cls)) { skip(std::string(cls) + " (" + why + ")"); return {}; }
        // v0.21.184 (me3-qa 004216, and the arena logs since 004117): an event only names the pawn, it does nothing with it; the arena's
        // SeqEvent_TakeDamage on the squadmate counted as the story using it while it was being shot
        if (eb.IsA(op, "SequenceEvent")) { skip(std::string(cls) + " (an event)"); return {}; }
        if (eb.IsA(op, "SeqAct_Interp")) {
            std::string why;
            std::string m = MatineeUse(op, objs, &why);
            if (m.empty()) skip(why.empty() ? "SeqAct_Interp " + eb.NameWithNumber(op) + " (not playing this pawn)" : why);
            return m;
        }
        // v0.18.15 (L3, "SFXSeqAct_HenchmanUseInteractionPoint; lent 60 s"): a point the squadmate is done with holds nothing
        if (eb.IsA(op, "SFXSeqAct_HenchmanUseInteractionPoint") && (Field<uint32_t>(op, HenchUseIP_Flags) & HenchUseIP_bDone)) {
            skip(std::string(cls) + " (done)");
            return {};
        }
        return cls;
    };
    for (UObject* o : objs) {
        auto& la = Field<TArray<UObject*>>(o, Actor_LatentActions);
        for (int i = 0; la.Data && i < la.Count && i < 16; ++i) {
            UObject* act = la.Data[i];
            if (!act || eb.IsPendingKill(act)) continue;
            const std::string use = opUse(act);
            if (use.empty()) continue;
            add("Kismet: " + use + (o == pawn ? "" : " (controller)"));
            if (!detailed) return out;
        }
    }
    std::string opWhy;
    // v0.21.178 (E4117-2, me3-qa 004117: Liara lent for 60 s in the arena): an enemy's move order had her as its Destination and Look At.
    // A move order uses only the pawns on its first link, Target; one that moves this pawn is also in its latent actions, seen above
    auto onlyMovesOthers = [&](UObject* op) {
        if (!eb.IsA(op, "SeqAct_AIMoveToActor")) return false;
        UClass* objVar = eb.FindClass("SeqVar_Object");
        auto& links = Field<TArray<uint8_t>>(op, SeqOp_VariableLinks);
        if (!objVar || !links.Data || links.Count <= 0) return false;
        auto& vars = Field<TArray<UObject*>>(links.Data, SeqVarLink_LinkedVariables);
        for (int i = 0; vars.Data && i < std::min(vars.Count, 32); ++i) {
            UObject* var = vars.Data[i];
            if (var && eb.IsA(var, objVar) && std::find(objs.begin(), objs.end(), Field<UObject*>(var, SeqVarObject_ObjValue)) != objs.end()) return false;
        }
        return true;
    };
    if (KismetSync::Get().FindActiveOpUsing(objs, [&](UObject* op) {
            if (onlyMovesOthers(op)) { skip("SeqAct_AIMoveToActor (it moves someone else)"); return false; }
            opWhy = opUse(op);
            return !opWhy.empty();
        })) {
        add("Kismet: " + opWhy);
        if (!detailed) return out;
    }
    if (withCinematic && out.empty() && WorldSync::Get().LocalCinematic()) {
        if (cinematicOnly) *cinematicOnly = true;
        add("cutscene or conversation");
    }
    return out;
}

// v0.15.0: the host is in a scene a squadmate must not leave (cutscene, conversation, special game mode).
static bool HostInScene() {
    if (WorldSync::Get().LocalCinematic()) return true;
    const int mode = EngineBridge::Get().CurrentGameMode();
    return mode != 0 && !(mode == 1 && SquadManager::Get().HostFootGun());   // v0.21.254: Menae's gun is a fight, not a scene
}

// v0.21.254: beside the host's gun an interaction point no longer holds a player's squadmate (Menae: Liara, sent to one by the talk before
// it, stayed lent through the whole gun). The game's own StopInteraction ends it, so the point's Stopped output still runs.
bool SquadManager::FreeFromPoint(uint8_t slot, APawn* p, double now) {
    EngineBridge& eb = EngineBridge::Get();
    if (slot >= kMaxPlayers || !p) return false;
    if (m_footFreeTries[slot] < 3 && now - m_footFreeMs[slot] >= 1000.0) {
        m_footFreeMs[slot] = now;
        ++m_footFreeTries[slot];
        AController* c = eb.ControllerOf(p);
        const bool ok = c && eb.IsLiveObject(c) && eb.IsA(c, "SFXAI_Henchman") && eb.Call(c, "StopInteraction", "SFXAI_Henchman", nullptr);
        Log("SquadManager: the story still holds " + eb.NameWithNumber(p) + " at an interaction point beside the host's gun: StopInteraction " +
            (ok ? "called" : "FAILED") + " (try " + std::to_string(m_footFreeTries[slot]) + ")");
    }
    return true;
}

void SquadManager::ResetLends(bool tellClients) {
    for (uint8_t s = 1; s < kMaxPlayers; ++s) {
        if (m_lend[s].active && tellClients && NetManager::Get().IsSlotReady(s)) SetLend(s, false, "new area");
        m_lend[s] = Lend{};
    }
}

// v0.18.4 (S2.5): a lend for a latent Kismet action on the pawn (interaction points, move-tos), not a matinee or a scene
bool SquadManager::LendIsKismetAction(const std::string& reason) {
    return reason.rfind("Kismet: ", 0) == 0 && reason.find("SeqAct_Interp") == std::string::npos;
}

void SquadManager::SetLend(uint8_t slot, bool on, const std::string& reason) {
    if (slot == 0 || slot >= kMaxPlayers) return;
    Lend& l = m_lend[slot];
    const double now = EngineBridge::NowMs();
    const std::string name = SquadName(m_claims[slot]);
    if (on) {
        l.active = true;
        l.reason = reason;
        l.sinceMs = now;
        l.clearSinceMs = 0;
        // v0.18.4 (WORKLIST_2026-10-20d S2.5, 21:10-21:12: SFXSeqAct_HenchmanUseInteractionPoint lent, returned and lent
        // again every few seconds): a Kismet action (an interaction point, a move) gets 8 s of quiet before it goes back,
        // and a lend that comes back within 15 s of the last one 10 s.
        l.returnAfterMs = LendIsKismetAction(reason) ? 8000.0 : kReturnAfterMs;
        if (now - m_lendReturnedMs[slot] < 15000.0) l.returnAfterMs = std::max(l.returnAfterMs, LendIsKismetAction(reason) ? 10000.0 : kRelentReturnMs);
        m_ctrlWaitMs[slot] = 0;   // v0.21.207
        l.capAtMs = now + kLendCapMs;                                           // v0.18.6 (D-a): the safety net
        l.predEndMs = l.predMadeMs = l.predFirstEndMs = 0;
        l.predWhich.clear();
        l.timeKnownSent = false;
        l.convResRef = WorldSync::Get().LocalConversationResRef();   // v0.18.18 (N2)
        if (APawn* p = FindCompanion(m_claims[slot])) SetPuppetAI(p, false);   // its AI does what the story asks
        m_remote[slot].Reset();                                                 // the client's transforms stop counting
        m_remoteRecvMs[slot] = 0;
        Log("SquadManager: story borrows Player " + std::to_string(slot + 1) + "'s " + name + " (" + reason + ")");
    } else {
        Log("SquadManager: " + name + " returned to Player " + std::to_string(slot + 1) + " (" + reason + ", lent " +
            std::to_string(static_cast<int>((now - l.sinceMs) / 1000.0)) + " s)" +
            (l.clearSinceMs > 0 ? ", " + std::to_string(static_cast<int>(now - l.clearSinceMs)) + " ms after the story let go of it" : std::string()));
        // v0.21.207: protected until its player plays it (LentGuardTick)
        const bool comesBack = reason != kLendGone && reason != "new area" && reason != "claim released";
        m_ctrlWaitMs[slot] = comesBack ? now : 0;
        m_ctrlWaitFor[slot] = m_claims[slot];
        // v0.18.6 (D-a): how good the timer was
        if (l.predFirstEndMs > 0) {
            char line[240];
            snprintf(line, sizeof(line), "SquadManager: lend timer for %s: first predicted %.1f s (at %.1f s into the lend, %s), last %.1f s, real %.1f s",
                     name.c_str(), (l.predFirstEndMs - l.sinceMs) / 1000.0, (l.predMadeMs - l.sinceMs) / 1000.0, l.predWhich.c_str(),
                     (l.predEndMs - l.sinceMs) / 1000.0, (now - l.sinceMs) / 1000.0);
            Log(line);
        } else {
            Log("SquadManager: lend timer for " + name + ": no prediction (" + l.reason + "), real " + std::to_string(static_cast<int>((now - l.sinceMs) / 1000.0)) + " s");
        }
        if (reason == "the scene is over" || reason == "its conversation ended") m_lendReturnedMs[slot] = now;
        if (APawn* comp = FindCompanion(m_claims[slot])) ScheduleAnimCheck(comp, "after the story gave it back to Player " + std::to_string(slot + 1));   // 22c M2
        l = Lend{};
    }
    StoryBorrowPacket p{};
    p.slot = slot;
    p.active = on ? 1 : 0;
    p.squadmate = m_claims[slot];
    CopyToField(p.reason, reason);
    NetManager::Get().Broadcast(CH_LOBBY, p, true);
    m_rosterDirty = true;
}

// v0.18.8 (WORKLIST_2026-10-22b R3, D-a/e5): BioD_ProMar_410SealedLabs keeps every SFXSeqAct_HenchmanUseInteractionPoint
// inside SEQ_TELEPORT_HENCH_TO_PLAYER, on SFXNav_InteractionHenchCrouch nodes: "bring the squad here" so nobody stays
// outside the sealed area. The op waits for the squadmate's AI to walk there (SFXAI_Henchman.UseInteractionPoint, then
// ReachedInteractionCallback / StoppedInteractionCallback(true)). For a squadmate a player controls the host puts its
// copy on the point and calls both callbacks itself; a 1 s lend then puts the player's squadmate there too. Points that
// show something (an omni-tool at a console, ...) outside a teleport sequence keep the normal lend.
bool SquadManager::CompleteBringHere(APawn* pawn, std::string& what, bool anyPoint) {
    EngineBridge& eb = EngineBridge::Get();
    std::vector<UObject*> objs{ pawn };
    if (AController* c = eb.ControllerOf(pawn)) objs.push_back(c);
    for (UObject* o : objs) {
        auto& la = Field<TArray<UObject*>>(o, Actor_LatentActions);
        for (int i = 0; la.Data && i < la.Count && i < 16; ++i) {
            UObject* op = la.Data[i];
            if (!op || !eb.IsLiveObject(op) || eb.IsPendingKill(op) || !eb.IsA(op, "SFXSeqAct_HenchmanUseInteractionPoint")) continue;
            if (Field<uint32_t>(op, HenchUseIP_Flags) & HenchUseIP_bDone) continue;
            UObject* parent = Field<UObject*>(op, SeqObj_ParentSequence);
            std::string seq = parent ? eb.Name(parent) : "";
            for (char& ch : seq) ch = static_cast<char>(tolower(static_cast<unsigned char>(ch)));
            AActor* point = Field<AActor*>(op, HenchUseIP_InteractionPoint);
            const bool live = point && eb.IsLiveObject(point) && !eb.IsPendingKill(point);
            const std::string cls = live ? eb.Name(eb.ClassOf(point)) : "";
            const bool posing = cls == "SFXNav_InteractionHenchCrouch" || cls == "SFXNav_InteractionHenchStandIdle";
            if (!live || (!anyPoint && seq.find("teleport") == std::string::npos && !posing)) return false;   // a point the scene shows
            const FVector at = eb.Location(point);
            bool moved = false;
            for (float dz : { 0.0f, 40.0f, 90.0f }) {
                Parms::SetLocation loc{ { at.X, at.Y, at.Z + dz }, 0, 0 };
                eb.Call(pawn, "SetLocation", "Actor", &loc);
                if ((moved = loc.ReturnValue != 0)) break;
            }
            eb.Call(op, "ReachedInteractionCallback", "SFXSeqAct_HenchmanUseInteractionPoint", nullptr);
            uint32_t success = 1u;
            eb.Call(op, "StoppedInteractionCallback", "SFXSeqAct_HenchmanUseInteractionPoint", &success);
            const bool done = (Field<uint32_t>(op, HenchUseIP_Flags) & HenchUseIP_bDone) != 0;
            what = eb.NameWithNumber(op) + " (" + (parent ? eb.Name(parent) : std::string("?")) + ") at " + eb.NameWithNumber(point) +
                   (moved ? "" : " (the spot refused our copy)") + (done ? "" : "; the op isn't done");
            return done;
        }
    }
    return false;
}

// v0.21.83 (15 Dec people session, report SESSION_REPORT_2026-12-15 ME3 #2: Eden Prime's vista look-at lent both claimed squadmates
// 34-38 s): BioD_Cat001_100Landing SEQ_Vista_POI.Henchmen_interation sends the squad to SFXNav_InteractionHenchOmniTool ("Liara uses
// omni-tool") and SFXNav_InteractionListening ("Second henchman listens") points; their Stopped outputs reach only SeqAct_Gate_1/_2 ->
// SeqAct_SetBool_0. The host's copy of a player's squadmate has its AI off, so the op never ends, and the 20 s completion found no
// point among the pawn's latent actions (the op is in its sequence's ActiveSequenceOps only). A point op whose outputs lead only to
// gates, bools, logs, delays or other point ops (three links deep, 24 ops at most) is flavour: the host finishes it at once (its
// Reached and Stopped callbacks, as the AI would), and the squadmate stays with its player.
bool SquadManager::FinishAmbientPoint(APawn* pawn, std::string& what) {
    EngineBridge& eb = EngineBridge::Get();
    if (!pawn) return false;
    std::vector<UObject*> objs{ pawn };
    if (AController* c = eb.ControllerOf(pawn)) objs.push_back(c);
    auto open = [&](UObject* op) {
        return op && eb.IsLiveObject(op) && !eb.IsPendingKill(op) && eb.IsA(op, "SFXSeqAct_HenchmanUseInteractionPoint") &&
               !(Field<uint32_t>(op, HenchUseIP_Flags) & HenchUseIP_bDone);
    };
    UObject* op = nullptr;
    for (UObject* o : objs) {
        auto& la = Field<TArray<UObject*>>(o, Actor_LatentActions);
        for (int i = 0; la.Data && i < la.Count && i < 16 && !op; ++i) if (open(la.Data[i])) op = la.Data[i];
    }
    if (!op) op = KismetSync::Get().FindActiveOpUsing(objs, [&](UObject* o) { return open(o); });
    if (!op) return false;
    std::vector<UObject*> frontier{ op }, seen{ op };
    std::string blocker;
    for (int depth = 0; depth < 3 && !frontier.empty() && blocker.empty(); ++depth) {
        std::vector<UObject*> next;
        for (UObject* from : frontier) {
            auto& outs = Field<TArray<uint8_t>>(from, SeqOp_OutputLinks);
            for (int l = 0; outs.Data && l < std::min(outs.Count, 8) && blocker.empty(); ++l) {
                auto& targets = Field<TArray<uint8_t>>(outs.Data + static_cast<size_t>(l) * SeqOutputLink_Stride, SeqOutputLink_Links);
                for (int k = 0; targets.Data && k < std::min(targets.Count, 16) && blocker.empty(); ++k) {
                    UObject* to = Field<UObject*>(targets.Data + static_cast<size_t>(k) * SeqOutputInputLink_Stride, SeqOutputInputLink_LinkedOp);
                    if (!to || std::find(seen.begin(), seen.end(), to) != seen.end()) continue;
                    if (!eb.IsLiveObject(to) || seen.size() >= 24) { blocker = "(too many ops)"; break; }
                    seen.push_back(to);
                    const bool flavour = eb.IsA(to, "SeqAct_Gate") || eb.IsA(to, "SeqAct_SetBool") || eb.IsA(to, "SeqAct_Log") ||
                                         eb.IsA(to, "SeqAct_Delay") || eb.IsA(to, "SFXSeqAct_HenchmanUseInteractionPoint");
                    if (!flavour) blocker = eb.NameWithNumber(to) + " (" + eb.Name(eb.ClassOf(to)) + ")";
                    else next.push_back(to);
                }
            }
        }
        frontier.swap(next);
    }
    if (!blocker.empty() || !frontier.empty()) {
        if (m_storyClassesLogged.insert("ambient point: " + eb.NameWithNumber(op)).second)
            Log("SquadManager: interaction point " + eb.NameWithNumber(op) + " leads to " + (blocker.empty() ? std::string("ops past three links") : blocker) +
                "; the story may wait on it (a normal lend)");
        return false;
    }
    AActor* point = Field<AActor*>(op, HenchUseIP_InteractionPoint);
    const bool live = point && eb.IsLiveObject(point) && !eb.IsPendingKill(point);
    UObject* parent = Field<UObject*>(op, SeqObj_ParentSequence);
    eb.Call(op, "ReachedInteractionCallback", "SFXSeqAct_HenchmanUseInteractionPoint", nullptr);
    uint32_t success = 1u;
    eb.Call(op, "StoppedInteractionCallback", "SFXSeqAct_HenchmanUseInteractionPoint", &success);
    const bool done = (Field<uint32_t>(op, HenchUseIP_Flags) & HenchUseIP_bDone) != 0;
    what = eb.NameWithNumber(op) + " (" + (parent ? eb.Name(parent) : std::string("?")) + ") at " +
           (live ? eb.NameWithNumber(point) + " (" + eb.Name(eb.ClassOf(point)) + ")" : std::string("no point")) +
           ", leading only to gates/bools" + (done ? "" : "; the op isn't done");
    return done;
}

void SquadManager::NoteWatchedSection(const char* what, UObject* op) {
    if (!NetManager::Get().IsHost()) return;
    const double now = EngineBridge::NowMs();
    EngineBridge& eb = EngineBridge::Get();
    if (m_watchSectionUntilMs <= 0) {
        // v0.18.89 (6 Nov session, problem 8: Player 2 lost its squadmate two rooms before the decontamination scene): the section
        // started on the room's SFXSeqEvt_LevelIsLive, i.e. when its level loaded, and its sweep loop runs from then on; then it
        // started again on the exit door. It starts now only on the player walking in (a touch event of that sequence), once a world.
        const char* cls = eb.Name(eb.ClassOf(op));
        const bool entry = cls && strstr(cls, "Touch") && strstr(cls, "SeqEvt") != nullptr;
        if (!entry || m_watchSectionDoneEpoch == eb.WorldEpoch()) {
            if (!m_watchSectionSkipLogged) {
                m_watchSectionSkipLogged = true;
                Log(std::string("SquadManager: ") + what + ": " + (cls ? cls : "?") + " (" + eb.FullPath(op, 8) + ") doesn't start it" +
                    (m_watchSectionDoneEpoch == eb.WorldEpoch() ? " (it is over in this world)" : " (only a player walking in does)"));
            }
            return;
        }
        m_watchSectionSkipLogged = false;
        m_watchSection = what;
        m_watchSectionStarted = false;
        Log(std::string("SquadManager: ") + what + " starts (" + EngineBridge::Get().FullPath(op, 8) + "); co-op players watch until it is over");
    }
    m_watchSectionUntilMs = now + kWatchSectionQuietMs;
}

void SquadManager::HostStoryBorrowTick(double now) {
    EngineBridge& eb = EngineBridge::Get();
    if (eb.WorldEpoch() != m_lendEpoch) {
        m_lendEpoch = eb.WorldEpoch();
        ResetLends(true);
        m_storyClassesLogged.clear();
        m_watchSectionUntilMs = 0;
    }
    if (m_watchSectionUntilMs > 0 && now >= m_watchSectionUntilMs) {
        m_watchSectionUntilMs = 0;
        m_watchSectionDoneEpoch = eb.WorldEpoch();   // v0.18.89
        m_watchSectionSkipLogged = false;
        Log("SquadManager: " + m_watchSection + " is over (its Kismet has been quiet " + std::to_string(static_cast<int>(kWatchSectionQuietMs / 1000)) +
            " s); the squadmates go back to their players");
    }
    const bool enabled = GameState::Get().Settings().storyBorrow.load();
    for (uint8_t s = 1; s < kMaxPlayers; ++s) {
        Lend& l = m_lend[s];
        if (m_claims[s] == SquadmateID::None || !NetManager::Get().IsSlotReady(s)) {
            if (l.active && NetManager::Get().IsSlotReady(s)) SetLend(s, false, "claim released");
            l = Lend{};
            continue;
        }
        if (l.active && l.forcedUntilMs > 0) {                   // probe `lend`
            if (now >= l.forcedUntilMs) SetLend(s, false, "probe time is up");
            continue;
        }
        if (!enabled) {
            if (l.active) SetLend(s, false, "setting turned off");
            l.candidate.clear();
            continue;
        }
    }
    if (!enabled || now < m_lendNextCheckMs) return;
    m_lendNextCheckMs = now + kCheckMs;
    // v0.21.184 (E4216-1, me3-qa 004216: 'Your squadmate is needed by the story' through 3 min in the arena's lobby): a lend still open
    // when the squadmate went with its level was never looked at again, since no squadmate is a pawn there. The client's own level is gone too.
    if (!PawnSection()) {
        for (uint8_t s = 1; s < kMaxPlayers; ++s) {
            Lend& l = m_lend[s];
            if (!l.active || l.forcedUntilMs > 0) continue;
            if (!eb.WorldSettled() || HostInScene() || FindCompanion(m_claims[s])) { l.goneSinceMs = 0; continue; }
            if (l.goneSinceMs <= 0) l.goneSinceMs = now;
            else if (now - l.goneSinceMs >= kLendGoneMs) SetLend(s, false, kLendGone);
        }
        return;
    }
    for (Lend& l : m_lend) l.goneSinceMs = 0;
    if (!eb.WorldSettled()) return;   // v0.18.15 (L6.4): non-combat sections too
    for (uint8_t s = 1; s < kMaxPlayers; ++s) {
        Lend& l = m_lend[s];
        if (m_claims[s] == SquadmateID::None || !NetManager::Get().IsSlotReady(s) || l.forcedUntilMs > 0) continue;
        APawn* p = FindCompanion(m_claims[s]);
        bool cineOnly = false;
        std::string ignored;
        std::string use = p ? StoryUseOf(p, true, &cineOnly, false, &ignored) : std::string();
        // v0.18.15 (the user, 25 Oct): in a watched section the squadmate is the story's from start to end; on its first tick
        // the squad is brought in (the room's own "bring the squad here" points)
        const bool section = p && m_watchSectionUntilMs > now;
        if (section) {
            if (!m_watchSectionStarted) {
                std::string what;
                if (CompleteBringHere(p, what, true)) Log("SquadManager: " + m_watchSection + ": Player " + std::to_string(s + 1) + "'s squadmate brought in (" + what + ")");
            }
            use = m_watchSection + " (co-op players watch)";
            cineOnly = false;
        }
        if (p && !section && m_footGun && use.find("HenchmanUseInteractionPoint") != std::string::npos && !WorldSync::Get().LocalCinematic() &&
            _stricmp(eb.MapName().c_str(), "Biop_CerJcb") != 0 &&   // v0.21.264: there it is the repair of the guns
            FreeFromPoint(s, p, now)) {          // v0.21.254
            use.clear();
            if (l.active) { SetLend(s, false, "the host is on the gun"); continue; }
        }
        if (!use.empty() && !cineOnly) {
            const std::string cls = use.rfind("Kismet: ", 0) == 0 ? use.substr(8) : use;
            if (m_storyClassesLogged.insert(cls).second)
                Log("SquadManager: story use seen on " + eb.NameWithNumber(p) + ": " + use + (l.active ? " (already lent)" : ""));
        }
        const bool inScene = HostInScene();
        // v0.18.18 (WORKLIST_2026-10-25c N2: "not lending ... Player 2 keeps control" was logged four times while Kaidan stayed
        // lent): the skipped ops are said as what they are; "keeps control" only when nothing else holds the squadmate
        if (!ignored.empty() && m_storyClassesLogged.size() < 200 && m_storyClassesLogged.insert("ignored: " + ignored).second)
            Log("SquadManager: not lending " + eb.NameWithNumber(p) + " for " + ignored +
                (!use.empty() ? "; another use holds it (" + use + ")"
                 : l.active ? (inScene ? std::string("; it stays lent while the host's scene runs") : std::string("; it goes back once the story is quiet"))
                 : "; Player " + std::to_string(s + 1) + " keeps control"));
        if (!l.active && p) CutsceneWatch::Get().UnbindRides(p);   // v0.18.6 (T4.4): the client's transforms carry it on the ride
        if (l.active) {
            // v0.18.18 (WORKLIST_2026-10-25c N2, 000308-000311: a lend from the airlock talk held 989 s through the Liara intro and
            // the next talk, its timer from the first scene's 5 s): a lend made in a conversation is decided again when that
            // conversation ends. If the host is out of scenes and no story op uses the squadmate, it goes back at once; if the
            // next scene follows (its matinee uses the squadmate, or the host is still in a cutscene or the next conversation,
            // which would lend it again 1.5 s later), the lend goes on as a new one: its safety net and prediction start over.
            {
                const int32_t conv = WorldSync::Get().LocalConversationResRef();
                if (conv == l.convResRef) l.convEndedMs = 0;   // v0.21.185: the same talk goes on
                if (l.convResRef != 0 && conv != l.convResRef && p && !section) {
                    const int32_t ended = l.convResRef;
                    bool opCine = false;
                    const std::string still = StoryUseOf(p, false, &opCine);   // ops only, not "the host is in a scene"
                    const bool quiet = still.empty() && conv == 0 && !WorldSync::Get().LocalCinematic();
                    // v0.21.185 (E4222-1, me3-qa 004222: Brooks's talk ended, the next cutscene began within 0.4 s; Liara went back and was
                    // lent again 1.8 s later): asked again until it has stayed quiet for kConvSettleMs
                    if (quiet && l.convEndedMs <= 0) l.convEndedMs = now;
                    if (quiet && now - l.convEndedMs < kConvSettleMs) continue;
                    if (quiet) l.clearSinceMs = l.convEndedMs;   // v0.21.207: for the log
                    l.convEndedMs = 0;
                    l.convResRef = conv;
                    if (quiet) {
                        Log("SquadManager: conversation " + std::to_string(ended) + " ended and no story op uses " + eb.NameWithNumber(p) +
                            "; Player " + std::to_string(s + 1) + " gets it back");
                        SetLend(s, false, "its conversation ended");
                        continue;
                    }
                    const std::string why = !still.empty() ? still : conv != 0 ? "the next conversation" : "a cutscene";
                    Log("SquadManager: conversation " + std::to_string(ended) + " ended; the story still has Player " + std::to_string(s + 1) +
                        "'s squadmate (" + why + "): the lend goes on as a new scene");
                    l.reason = still.empty() ? "cutscene or conversation" : still;
                    l.capAtMs = now + kLendCapMs;
                    l.predEndMs = l.predFirstEndMs = l.predMadeMs = 0;
                    l.predWhich.clear();
                    l.timeKnownSent = false;
                    l.lastRem = -1.0; l.stalled = false; l.stallWhich.clear();
                } else if (l.convResRef == 0 && conv != 0) {
                    l.convResRef = conv;   // a lend from a cutscene that runs into a conversation ends with that one
                }
            }
            // Never give it back mid-scene: a cutscene, a conversation or a special game mode keeps it lent.
            // v0.15.0: outside one, a lend ends after 60 s even if Kismet still has the pawn.
            // v0.18.0 (P2.6/P5.1, 710Chase 21:15:46: the story started a new matinee on both squadmates every few seconds for
            // 175 s; the cap fired the moment the host left a scene, mid-chase, and the mission failed 20 s later): the 60 s
            // count from the last NEW story use, and a matinee that has the pawn now keeps it lent.
            // v0.18.15 (WORKLIST_2026-10-25 L3: the turret room's "SeqAct_Interp_31 (group AK) moving it" held both squadmates
            // 134 s, "SFXSeqAct_HenchmanUseInteractionPoint" 60 s; every lend ended by the cap): the squadmate goes back as soon
            // as the story stops using it. A matinee "moving it" whose pawn hasn't moved for 3 s no longer holds it; an
            // interaction point that still holds it after 20 s is completed here (the copy put on the point, its callbacks called).
            if (p && !use.empty()) {
                const FVector at = eb.Location(p);
                if (l.stillSinceMs <= 0 || (at - l.stillAt).Size() > kStillUnits) { l.stillAt = at; l.stillSinceMs = now; }
                if (use.find("moving it") != std::string::npos && use.find("cinematic camera") == std::string::npos && now - l.stillSinceMs >= kStillMs) {
                    if (m_storyClassesLogged.insert("still: " + use).second)
                        Log("SquadManager: Player " + std::to_string(s + 1) + "'s squadmate hasn't moved for " + std::to_string(static_cast<int>(kStillMs / 1000)) +
                            " s under " + use + "; that matinee no longer holds it");
                    use.clear();
                }
                if (use.find("HenchmanUseInteractionPoint") != std::string::npos) {
                    if (l.pointSinceMs <= 0) l.pointSinceMs = now;
                    if (!l.pointForced && now - l.pointSinceMs >= kPointForceMs) {
                        l.pointForced = true;
                        std::string what;
                        bool done = CompleteBringHere(p, what, true);
                        if (!done) { what.clear(); done = FinishAmbientPoint(p, what); }   // v0.21.83
                        Log("SquadManager: Player " + std::to_string(s + 1) + "'s squadmate: an interaction point held it " +
                            std::to_string(static_cast<int>(kPointForceMs / 1000)) + " s; completed here: " + (what.empty() ? std::string("no open point found") : what) +
                            (done ? "" : " (not done)"));
                        if (done) use = StoryUseOf(p, true, &cineOnly);
                    }
                } else {
                    l.pointSinceMs = 0;
                }
            }
            if (!use.empty() && use != l.lastUse) { l.lastUse = use; l.freshUseMs = now; }
            // v0.18.6 (WORKLIST_2026-10-21 D-a): the time left, when a matinee tells it: its end, plus the quiet time before
            // the squadmate goes back. Sent with the lend and again when it moves by more than 1.5 s; "unknown" once the
            // matinees are done but something else still holds it (an interaction point, a move).
            {
                std::string which;
                const double rem = p ? CutsceneWatch::Get().LendRemainingMs(p, &which) : -1.0;
                // v0.18.8b (WORKLIST_2026-10-22c S2: the Liara intro's AnimCutscene read the same 63.3 s for a minute, so
                // the predicted end moved 1.5 s with every check and was resent 41 times): a time left that hasn't
                // dropped for 2 s isn't a time; say "unknown" once and send numbers again only when it moves.
                // v0.18.18 (N2: "SeqAct_Interp_1 ... isn't moving" at 18:49:48 stayed the only word for 16 minutes of later
                // scenes): the stall check is per matinee; another one starts it over
                const std::string matinee = which.substr(0, which.find(" ("));
                if (rem >= 0.0 && matinee != l.stallWhich) { l.stallWhich = matinee; l.lastRem = -1.0; l.stalled = false; }
                if (rem >= 0.0) {
                    if (l.lastRem < 0.0 || rem < l.lastRem - 200.0) {
                        if (l.stalled) Log("SquadManager: Player " + std::to_string(s + 1) + "'s squadmate: its scene moves again (" + which + ")");
                        l.lastRem = rem; l.lastRemMs = now; l.stalled = false;
                    } else if (!l.stalled && now - l.lastRemMs >= 2000.0) {
                        l.stalled = true;
                        Log("SquadManager: Player " + std::to_string(s + 1) + "'s squadmate: " + which + " isn't moving (its time left stays " +
                            std::to_string(static_cast<int>(rem / 1000.0)) + " s); time unknown until it does");
                        l.timeKnownSent = false;
                    }
                }
                if (rem >= 0.0 && !l.stalled) {
                    const double end = now + rem + l.returnAfterMs;
                    if (l.predEndMs <= 0 || std::fabs(end - l.predEndMs) > 1500.0) {
                        const bool firstOne = l.predFirstEndMs <= 0;
                        if (firstOne) { l.predFirstEndMs = end; l.predMadeMs = now; }
                        l.predEndMs = end;
                        l.predWhich = which;
                        // the safety net: 60 s past the scene's first prediction (v0.18.18, N2: later ones no longer push it on)
                        if (firstOne) l.capAtMs = std::max(l.capAtMs, end + kLendCapMs);
                        l.timeKnownSent = true;   // v0.18.15 (the user, 25 Oct): logged only, never shown to the player
                        char line[200];
                        snprintf(line, sizeof(line), "SquadManager: Player %d's squadmate comes back in %.1f s (%s, then %.0f s quiet)%s", s + 1,
                                 (end - now) / 1000.0, which.c_str(), l.returnAfterMs / 1000.0, firstOne ? "" : "; the prediction moved");
                        // v0.18.24 (overnight Track 5: 217 of these in the 26 Oct logs): a moved prediction at most every 10 s
                        if (firstOne || now - l.predLogMs >= 10000.0) { l.predLogMs = now; Log(line); }
                    }
                } else if (l.timeKnownSent && l.predEndMs > 0 && now > l.predEndMs + 1000.0 && !use.empty()) {
                    l.timeKnownSent = false;
                    Log("SquadManager: Player " + std::to_string(s + 1) + "'s squadmate: the predicted end passed and the story still uses it (" + use + "); time unknown now");
                }
            }
            // v0.18.22 (WORKLIST_2026-10-27 S12.4: James "lent too long ... 261 s" at 21:02:35, the moment a long talk ended):
            // the host's scene keeps the safety net 10 s ahead, so the end of a long scene gives the squadmate back the normal
            // way ("the scene is over"), as the ports do since v0.19.8 (E1)
            if (inScene) l.capAtMs = std::max(l.capAtMs, now + 10000.0);
            // v0.21.268 (E647-1, 004647: 60 s after the pick the repairing Garrus went back to his player, the level's end came 6 s later)
            if (now - l.sinceMs < kRepairCapMs && use.find("HenchmanUseInteractionPoint") != std::string::npos &&
                _stricmp(eb.MapName().c_str(), "Biop_CerJcb") == 0) l.capAtMs = std::max(l.capAtMs, now + 10000.0);
            // The safety net: 60 s, or 60 s past the predicted end. Never in the middle of the host's scene.
            if (!inScene && !section && now >= l.capAtMs) {
                Log("SquadManager: Player " + std::to_string(s + 1) + "'s squadmate was lent too long (" + (use.empty() ? l.reason : use) + "; lent " +
                    std::to_string(static_cast<int>((now - l.sinceMs) / 1000)) + " s, " + (l.predEndMs > 0 ? "60 s past the predicted end" : "no prediction") +
                    "); giving it back");
                SetLend(s, false, "lent too long; yours again");
                m_lend[s].quietUntilMs = now + kQuietAfterReturnMs;
                continue;
            }
            const bool normalPlay = use.empty() && !inScene;
            if (!normalPlay) {
                // v0.21.207: how short the wait may be: a pause between two uses that a shorter one would have cut
                if (l.clearSinceMs > 0 && now - l.clearSinceMs >= 400.0 && m_lendResumeLogs++ < 60)
                    Log("SquadManager: the story has Player " + std::to_string(s + 1) + "'s squadmate again after " + std::to_string(static_cast<int>(now - l.clearSinceMs)) +
                        " ms without it (" + (use.empty() ? std::string("the host's scene") : use) + ")");
                l.clearSinceMs = 0;
                continue;
            }
            if (l.clearSinceMs == 0) l.clearSinceMs = now;
            // v0.21.162 (003940: Liara came back 10 s into the fight after a 70 s scene, since a talk had ended 10 s before it): the
            // longer wait is against lends that come and go every few seconds, not for one that lasted over 30 s
            const bool longLend = now - l.sinceMs > 30000.0 && !LendIsKismetAction(l.reason);
            if (now - l.clearSinceMs >= (longLend ? std::min(l.returnAfterMs, static_cast<double>(kReturnAfterMs)) : l.returnAfterMs)) SetLend(s, false, "the scene is over");
            continue;
        }
        if (!cineOnly && !section && now < l.quietUntilMs) { l.candidate.clear(); l.candidateSinceMs = 0; continue; }   // v0.15.0
        if (use.empty() || m_hostSpecialMode) { l.candidate.clear(); l.candidateSinceMs = 0; continue; }
        // v0.18.8 (R3): "bring the squad here" is done at once; the 1 s lend only moves the player's squadmate there
        if (use.find("HenchmanUseInteractionPoint") != std::string::npos) {
            std::string what;
            if (FinishAmbientPoint(p, what)) {   // v0.21.83: flavour (Eden Prime's vista): no lend at all
                Log("SquadManager: the story sends Player " + std::to_string(s + 1) + "'s squadmate to a flavour point: finished here, not lent (" + what + ")");
                l.candidate.clear();
                continue;
            }
            what.clear();
            if (CompleteBringHere(p, what)) {
                Log("SquadManager: the story brings Player " + std::to_string(s + 1) + "'s squadmate to a point: done at once (" + what + ")");
                SetLend(s, true, "brought next to the squad by the story");
                m_lend[s].returnAfterMs = 1000.0;
                l.candidate.clear();
                continue;
            }
        }
        if (l.candidate.empty()) { l.candidate = use; l.candidateSinceMs = now; }
        else if (cineOnly != (l.candidate == "cutscene or conversation")) { l.candidate = use; l.candidateSinceMs = now; }
        if (now - l.candidateSinceMs >= (cineOnly ? kLendCinematicAfterMs : kLendAfterMs)) {
            SetLend(s, true, use);
            l.candidate.clear();
        }
    }
    if (m_watchSectionUntilMs > now) m_watchSectionStarted = true;
}

// v0.21.207 (the user, 27 Dec: a borrowed squadmate is protected from damage until its player has control again; me3-qa 004368: Liara's
// shields 1000 to 610 on the host while lent, 004364: down 1.8 s after she came back). Actor.bCanBeDamaged is the game's own gate
// (BioPawn.ModifyDamage, SFXGame.txt #11369; its bIgnoreDamage custom actions use it, and set it TRUE when they end: hence every tick).
void SquadManager::EndLentGuard(uint8_t slot, const char* why) {
    if (slot >= kMaxPlayers) return;
    EngineBridge& eb = EngineBridge::Get();
    LentGuard& g = m_lentGuard[slot];
    if (!g.pawn) return;
    if (g.epoch == eb.WorldEpoch() && eb.IsLiveObject(g.pawn) && !eb.IsPendingKill(g.pawn)) {
        if (g.wasOn) Field<uint32_t>(g.pawn, Actor_Flags260) |= Actor_bCanBeDamaged;
        if (m_lentGuardLogs++ < 60) Log("SquadManager: " + eb.NameWithNumber(g.pawn) + " can be hurt again (" + why + "; protected " +
                                        std::to_string(static_cast<int>(EngineBridge::NowMs() - g.sinceMs)) + " ms)" + (g.wasOn ? "" : "; the game itself had its damage off"));
    }
    g = LentGuard{};
}

// v0.21.209 (E4380-1, 004380: at the stairs the host's matinee had 0.6 s left, so no lend; the client's copy of it was at 16.4 of 20 s and
// moved Liara for 3.6 s more, while she lost 1000 shields and 474 health here): the client's word counts only when a matinee of ours had
// the squadmate in the last 10 s before it began, and for 15 s at most.
bool SquadManager::ClientSceneHolds(uint8_t slot, double now) const {
    if (slot >= kMaxPlayers || m_heldLastMs[slot] <= 0 || now - m_heldLastMs[slot] > 500.0) return false;
    return now - m_heldSinceMs[slot] < kCtrlWaitMs && m_hostSceneMs[slot] > 0 && m_heldSinceMs[slot] - m_hostSceneMs[slot] < 10000.0;
}

void SquadManager::LentGuardTick(double now) {
    EngineBridge& eb = EngineBridge::Get();
    if (now - m_hostSceneCheckMs >= 100.0) {   // v0.21.209
        m_hostSceneCheckMs = now;
        for (uint8_t s = 1; s < kMaxPlayers; ++s) {
            if (m_claims[s] == SquadmateID::None || !NetManager::Get().IsSlotReady(s)) { m_hostSceneMs[s] = m_heldLastMs[s] = 0; continue; }
            APawn* p = FindCompanion(m_claims[s]);
            if (p && CutsceneWatch::Get().PlayingHolding(p)) m_hostSceneMs[s] = now;
        }
    }
    for (uint8_t s = 1; s < kMaxPlayers; ++s) {
        LentGuard& g = m_lentGuard[s];
        const bool waited = m_ctrlWaitMs[s] > 0 && now - m_ctrlWaitMs[s] >= kCtrlWaitMs;
        if (waited || m_ctrlWaitFor[s] != m_claims[s]) m_ctrlWaitMs[s] = 0;
        const bool on = m_claims[s] != SquadmateID::None && NetManager::Get().IsSlotReady(s) &&
                        (m_lend[s].active || m_ctrlWaitMs[s] > 0 || ClientSceneHolds(s, now));   // v0.21.209: or its player's own scene has it
        APawn* want = on ? FindCompanion(m_claims[s]) : nullptr;
        if (g.pawn && (g.pawn != want || g.epoch != eb.WorldEpoch()))
            EndLentGuard(s, waited ? "its player wasn't seen playing it" : on ? "another body" : !NetManager::Get().IsSlotReady(s) ? "its player left" :   // v0.21.208 (004374)
                            m_claims[s] == SquadmateID::None ? "its claim ended" : "its player has it");
        if (!want || !eb.IsLiveObject(want) || eb.IsPendingKill(want)) continue;
        uint32_t& f = Field<uint32_t>(want, Actor_Flags260);
        if (!g.pawn) {
            g.pawn = want;
            g.epoch = eb.WorldEpoch();
            g.sinceMs = now;
            if (m_lentGuardLogs++ < 60) Log("SquadManager: " + eb.NameWithNumber(want) + " takes no damage until Player " + std::to_string(s + 1) + " plays it again" +
                                            (!m_lend[s].active && m_ctrlWaitMs[s] <= 0 ? " (not lent; the scene still plays on its player's screen)" : ""));
        }
        if (f & Actor_bCanBeDamaged) { g.wasOn = true; f &= ~Actor_bCanBeDamaged; }
    }
}

void SquadManager::SendLentTransforms(double now) {
    if (now - m_lendSendMs < 33.0) return;   // ~30 Hz, like our own
    bool any = false;
    for (uint8_t s = 1; s < kMaxPlayers; ++s) any = any || m_lend[s].active;
    if (!any) return;
    m_lendSendMs = now;
    EngineBridge& eb = EngineBridge::Get();
    for (uint8_t s = 1; s < kMaxPlayers; ++s) {
        if (!m_lend[s].active) continue;
        APawn* pawn = FindCompanion(m_claims[s]);
        if (!pawn) continue;
        PawnTransformPacket p{};
        p.playerIndex = s;
        p.sequence = ++m_sendSequence;
        p.senderTimeMs = static_cast<uint32_t>(static_cast<uint64_t>(now));
        const FVector l = eb.Location(pawn), v = eb.Velocity(pawn);
        const FRotator r = eb.Rotation(pawn);
        p.posX = l.X; p.posY = l.Y; p.posZ = l.Z;
        p.velX = v.X; p.velY = v.Y; p.velZ = v.Z;
        p.pitch = r.Pitch; p.yaw = r.Yaw; p.roll = r.Roll;
        p.aimPitch = r.Pitch; p.aimYaw = r.Yaw;
        NetManager::Get().Broadcast(CH_TRANSFORM, p, false);
    }
}

void SquadManager::HandleStoryBorrow(const StoryBorrowPacket& p) {
    NetManager& net = NetManager::Get();
    if (!net.IsClient() || p.slot == 0 || p.slot >= kMaxPlayers) return;
    // The slot's transforms switch sender (client <-> host): different clock and sequence.
    m_remote[p.slot].Reset();
    m_remoteRecvMs[p.slot] = 0;
    const std::string name = SquadName(p.squadmate != SquadmateID::None ? p.squadmate : m_claims[p.slot]);
    const std::string reason = SafeString(p.reason);
    const bool on = p.active != 0;
    if (p.slot != net.MySlot()) {
        Log("SquadManager: the host's story " + std::string(on ? "borrows" : "returned") + " Player " + std::to_string(p.slot + 1) +
            "'s " + name + " (" + reason + ")");
        // v0.18.8b (22c M2): our copy of another player's squadmate after the host gives it back
        const SquadmateID id = p.squadmate != SquadmateID::None ? p.squadmate : m_claims[p.slot];
        if (!on) if (APawn* comp = FindCompanion(id)) ScheduleAnimCheck(comp, "after the host gave it back to Player " + std::to_string(p.slot + 1));
        return;
    }
    if (on == m_clientLent) {
        // v0.15.0: the host's answer to "Take my squadmate back" during a scene (still lent, with why).
        if (on && reason != m_clientLentReason) {
            m_clientLentReason = reason;
            m_possessionStatus = StoryBorrowBanner();   // v0.18.15 (the user): the same words whatever the reason
            Log("SquadManager: the host keeps our " + name + " (" + reason + ")");
        }
        return;
    }
    m_clientLentReason = reason;
    m_clientLent = on;
    const double lentSince = m_clientLentSinceMs;
    m_clientLentSinceMs = on ? EngineBridge::NowMs() : 0;   // v0.18.6 (T4.2)
    if (on) {
        m_returnPending = false;
        m_haveLentPos = false;
        m_snapOnReturn = false;
        Log("SquadManager: the host's story needs our " + name + " (" + reason + "); watching the host");
        if (m_possessed) ReleasePossession(("the story needs " + name).c_str());
        m_possessionStatus = StoryBorrowBanner();
        if (!m_possessionStatus.empty()) GameState::Get().SetStatus(m_possessionStatus);   // v0.18.90: none during a scene
        else {   // v0.21.185 (E4222-1): 'The host gave Liara back; taking control...' stayed up through the scene that lent her again
            std::string shown;
            GameState::Get().StatusSeq(&shown);
            if (shown.find("back; taking control...") != std::string::npos) GameState::Get().SetStatus("");
        }
    } else {
        m_snapOnReturn = m_haveLentPos;
        m_nextPossessAttemptMs = 0;
        m_givenBackMs = EngineBridge::NowMs();   // v0.18.4 (S1.1); v0.18.6 (D-a): our copy of the scene lets go, then we take it
        m_givenBackAtMs = m_givenBackMs;
        m_givenBackLogged = false;
        m_givenBackReleased = false;
        m_returnPending = true;                  // v0.18.6 (D-a): "yours again" once control is back
        EndLendPuppet("given back");
        if (APawn* comp = FindCompanion(m_claims[net.MySlot()])) ScheduleAnimCheck(comp, "after the host gave it back");   // v0.18.6 (T3)
        char line[64];
        snprintf(line, sizeof(line), ", lent %.1f s here", lentSince > 0 ? (m_givenBackMs - lentSince) / 1000.0 : 0.0);
        Log("SquadManager: the host gave " + name + " back (" + reason + line + ")");
        if (reason == kLendGone) {   // v0.21.184: nothing to take now; its last spot is no use for the next one
            m_haveLentPos = m_snapOnReturn = m_returnPending = false;
            m_possessionStatus.clear();
            return;
        }
        if (SquadlessSection()) { m_haveLentPos = m_snapOnReturn = false; return; }   // v0.21.243 (E4565-1): told in the client's tick; its last spot is no use later
        // v0.21.149 (003804): not when nothing can be controlled yet: the special section's own box shows, or the claim is gone
        if (!m_hostSpecialMode && m_squadLostNotice.empty()) GameState::Get().SetStatus("The host gave " + name + " back; taking control...");
    }
}

void SquadManager::ClientLendTick(double now) {
    EngineBridge& eb = EngineBridge::Get();
    if (!m_clientLent) { EndLendPuppet("not lent"); return; }
    // v0.17.0 (P2.7): our own Shepard (the PlayerController's pawn while lent) can't fire.
    APawn* me = eb.PlayerPawn();
    if (me && me != m_noFirePawn) {
        EndLendPuppet(nullptr);   // restores the previous pawn's flag only
        uint32_t& f = Field<uint32_t>(me, Pawn_Flags578);
        m_noFirePawn = me;
        m_noFireWasSet = (f & Pawn_bNoWeaponFiring) != 0;
        f |= Pawn_bNoWeaponFiring;
        Log("SquadManager: lent: " + eb.NameWithNumber(me) + " can't fire until our squadmate comes back");
    }
    if (!m_haveLentPos) return;
    APawn* comp = FindCompanion(m_claims[NetManager::Get().MySlot()]);
    if (!comp || comp == m_possessed) return;
    // v0.17.0 (P2.6): a puppet of the host's copy, every tick (was a teleport once a second past kClientDriftUnits).
    if (comp != m_lentPuppet) {
        m_lentPuppet = comp;
        m_lentPoseNextMs = now + 3000.0;   // v0.18.17 (M5.2)
        m_lentSceneLogged = false;         // v0.21.34
        m_lentPoseLogs = 0;
        eb.SetAIEnabled(comp, false);
        Log("SquadManager: lent: our " + eb.NameWithNumber(comp) + " follows the host's copy (" +
            std::to_string(static_cast<int>((eb.Location(comp) - m_lentPos).Size())) + " units away now)");
    }
    if (now >= m_lentPoseNextMs) { m_lentPoseNextMs = now + 10000.0; LentPoseCheck(comp); }
    const bool drifted = (eb.Location(comp) - m_lentPos).Size() > kClientDriftUnits;
    // v0.21.34 (me3-qa 001948, the arrival lend with v0.21.33's diagnostic): (a) our own copy of a scene drives the copy
    // (PHYS_Interpolating, 7): SetLocation refuses then though it stands on the host's spot (0 units): a scene's move isn't ours to
    // fight, logged once a lend; (b) after the shuttle-in scene the copy stayed based on the shuttle's BlockingVolume_0 15013 units
    // away and SetLocation refused even without collision: a real gap clears the base first.
    if (Field<uint8_t>(comp, Actor_Physics) == 7) {
        if (!m_lentSceneLogged) {
            m_lentSceneLogged = true;
            Log("SquadManager: lent: a scene here drives our " + eb.NameWithNumber(comp) + " (interpolating, " +
                std::to_string(static_cast<int>((eb.Location(comp) - m_lentPos).Size())) + " units from the host's spot); not moved by us meanwhile");
        }
        return;
    }
    if (CutsceneWatch::Get().AheadSceneHolds(comp, now)) return;   // v0.21.170 (E3978-1)
    if (!eb.ApplyPuppetTransform(comp, m_lentPos, FRotator(0, m_lentYaw, 0), drifted ? FVector() : m_lentVel)) {
        if ((eb.Location(comp) - m_lentPos).Size() < 60.0f) return;   // v0.21.34: already there (a false refusal)
        bool unbased = false;
        if (UObject* base = Field<UObject*>(comp, Actor_Base)) {      // v0.21.34 (b)
            Parms::SetBase sb{};
            eb.Call(comp, "SetBase", "Actor", &sb);
            unbased = Field<UObject*>(comp, Actor_Base) == nullptr;
            if (unbased && now - m_lentFixMs > 5000.0) Log("SquadManager: lent: our " + eb.NameWithNumber(comp) + " was based on " + eb.NameWithNumber(base) + "; unbased to follow the host's copy");
        }
        // v0.18.0 (P2.5, P2 20:27:17-42: refused every 5 s and the copy stayed put): the copy only shows where the host's
        // is, so it moves there without collision until the lend ends.
        if (!m_lentNoCollision) {
            Parms::SetCollision sc{ 0, 0, 0 };
            eb.Call(comp, "SetCollision", "Actor", &sc);
            m_lentNoCollision = true;
        }
        Parms::SetLocation loc{ { m_lentPos.X, m_lentPos.Y, m_lentPos.Z }, 0, 0 };
        eb.Call(comp, "SetLocation", "Actor", &loc);
        if (now - m_lentFixMs > 5000.0) {
            m_lentFixMs = now;
            // v0.21.33 (me3-qa 001937/001944: "refused without collision too" every 5 s through the arrival and container-fall
            // lends, our Garrus left at the landing 10304 units away): what holds the copy (physics, base, a matinee)
            bool inMatinee = false;
            const std::string anim = AnimState(comp, &inMatinee);
            UObject* base = Field<UObject*>(comp, Actor_Base);
            char where[200];
            const FVector at = eb.Location(comp);
            snprintf(where, sizeof(where), " (physics %d, base %s, %s, at %.0f,%.0f,%.0f, %.0f units from the host's spot)",
                     static_cast<int>(Field<uint8_t>(comp, Actor_Physics)), base && eb.IsLiveObject(base) ? eb.NameWithNumber(base).c_str() : "none",
                     inMatinee ? "in a matinee" : "no matinee", at.X, at.Y, at.Z, (at - m_lentPos).Size());
            Log("SquadManager: lent: the host's spot for " + eb.NameWithNumber(comp) + " was refused here (geometry?); " +
                (loc.ReturnValue ? "moved there without collision" : "refused without collision too") + where + "; anim " + anim);
        }
    }
}

// v0.18.17 (WORKLIST_2026-10-25b M5.2, 000295/000298: a joiner's lent Liara stood in an A-pose for 5 min beside the host's
// Shepard copy, and no line said why): 3 s into the lend and every 10 s, the pose state of our lent copy is logged (3 times a
// lend); one with no live anim tree (its bind pose, arms out) gets its tree rebuilt from its own template. A matinee's
// leftover anim control is MatineeLeftoverTick's.
void SquadManager::LentPoseCheck(APawn* comp) {
    EngineBridge& eb = EngineBridge::Get();
    if (!comp || !eb.IsLiveObject(comp) || eb.IsPendingKill(comp)) return;
    bool inMatinee = false;
    const std::string st = AnimState(comp, &inMatinee);
    UObject* mesh = Field<UObject*>(comp, Pawn_Mesh);
    if (!mesh || !eb.IsLiveObject(mesh)) return;
    UObject* tmpl = Field<UObject*>(mesh, SkelComp_AnimTreeTemplate);
    if (!Field<UObject*>(mesh, SkelComp_Animations) && tmpl && !inMatinee && !CutsceneWatch::Get().PlayingHolding(comp)) {
        Parms::SetAnimTreeTemplate p{ tmpl };
        const bool called = eb.Call(mesh, "SetAnimTreeTemplate", "SkeletalMeshComponent", &p);
        const bool ok = called && Field<UObject*>(mesh, SkelComp_Animations) != nullptr;
        Log("SquadManager: lent: our " + eb.NameWithNumber(comp) + " had no live anim tree (its bind pose); rebuilt from " + eb.NameWithNumber(tmpl) +
            ": " + (ok ? "OK" : called ? "still none" : "call FAILED") + " (" + st + ")");
        return;
    }
    if (m_lentPoseLogs >= 3) return;
    ++m_lentPoseLogs;
    Log("SquadManager: lent: our " + eb.NameWithNumber(comp) + " here: " + st + (Field<UObject*>(mesh, SkelComp_Animations) ? ", live anim tree" : ", no live anim tree") +
        (m_lentNoCollision ? ", moved without collision" : ""));
}

bool SquadManager::MoveWeaponLights(APawn* from, APawn* to, const char* why) {
    EngineBridge& eb = EngineBridge::Get();
    if (!from || !to || eb.IsPendingKill(from) || eb.IsPendingKill(to)) return false;
    UObject* src = Field<UObject*>(from, Pawn_InvManager);
    UObject* dst = Field<UObject*>(to, Pawn_InvManager);
    if (!src || !dst || !eb.IsA(src, "SFXInventoryManager") || !eb.IsA(dst, "SFXInventoryManager")) return false;
    if (!(Field<uint32_t>(src, InvManager_Flags3A4) & InvManager_bFlashlightAttached)) return false;
    if (Field<uint32_t>(dst, InvManager_Flags3A4) & InvManager_bFlashlightAttached) return false;
    UObject* light = Field<UObject*>(src, InvManager_AttachedFlashlight);
    UObject* ambient = Field<UObject*>(src, InvManager_AttachedAmbientLight);
    eb.Call(src, "RemoveWeaponDynamicLights", "SFXInventoryManager", nullptr);
    Parms::AddWeaponDynamicLights a{ light, ambient, nullptr };
    const bool ok = eb.Call(dst, "AddWeaponDynamicLights", "SFXInventoryManager", &a) &&
                    (Field<uint32_t>(dst, InvManager_Flags3A4) & InvManager_bFlashlightAttached);
    Log("SquadManager: weapon light moved from " + eb.NameWithNumber(from) + " to " + eb.NameWithNumber(to) + " (" + why + "): " + (ok ? "OK" : "FAILED"));
    return ok;
}

// v0.18.8b (WORKLIST_2026-10-22c S3: Kaidan came back inside a wall): a squadmate the lend moved without collision gets
// its collision back where it stands, which may be in geometry here (the host's spot in a level this client didn't have).
// SetLocation with collision on refuses a spot inside geometry, so other spots are tried and the log names the one taken.
// v0.21.208 (E4373-1, 004373: in the crawl tunnel under the Normandy's CIC every spot in the tunnel was refused and the first one
// accepted lay 200 units beside it and 80 up, outside the level: Liara fell out of the world): first where it stands and the host's
// last spot, a little higher, then the same crouched; any other spot needs a floor close below and a free line from the host's.
void SquadManager::PutOnSolidGround(APawn* pawn) {
    EngineBridge& eb = EngineBridge::Get();
    if (!pawn || !eb.IsLiveObject(pawn) || eb.IsPendingKill(pawn)) return;
    const FVector here = eb.Location(pawn);
    const FVector lent = m_haveLentPos ? m_lentPos : here;
    auto height = [&]() {
        UObject* cyl = Field<UObject*>(pawn, Pawn_CylinderComponent);
        const float h = cyl && eb.IsLiveObject(cyl) ? Field<float>(cyl, Cylinder_CollisionHeight) : 0.0f;
        return std::isfinite(h) && h > 10.0f && h < 300.0f ? h : 90.0f;
    };
    auto tryAt = [&](const FVector& at) {
        Parms::SetLocation loc{ { at.X, at.Y, at.Z }, 0, 0 };
        eb.Call(pawn, "SetLocation", "Actor", &loc);
        return loc.ReturnValue != 0;
    };
    // a box, not a line: a line's floor doesn't always hold a body (003704). World only.
    auto hits = [&](const FVector& from, const FVector& to, float half, FVector* at) {
        Parms::ActorTrace t{};
        t.TraceStart = { from.X, from.Y, from.Z };
        t.TraceEnd = { to.X, to.Y, to.Z };
        t.bTraceActors = 0;
        t.Extent = { half, half, half };
        if (!eb.Call(pawn, "Trace", "Actor", &t) || !t.ReturnValue) return false;
        if (at) *at = FVector(t.HitLocation.X, t.HitLocation.Y, t.HitLocation.Z);
        return true;
    };
    auto floorBelow = [&](const FVector& s) {
        FVector at;
        return hits(s, FVector(s.X, s.Y, s.Z - height() - 120.0f), 20.0f, &at) && at.Z < s.Z - 1.0f;   // a hit at the start is a spot inside something
    };
    auto freeLine = [&](const FVector& s) { return !hits(lent, s, 10.0f, nullptr); };
    int refused = 0, noFloor = 0, walled = 0;
    auto done = [&](const char* how) {
        const FVector at = eb.Location(pawn);
        char line[320];
        snprintf(line, sizeof(line), "SquadManager: %s was in geometry after the lend; put back on solid ground at (%.0f, %.0f, %.0f), %s; it stood at "
                 "(%.0f, %.0f, %.0f), the host's at (%.0f, %.0f, %.0f) (spots refused %d, without a floor %d, behind a wall %d)",
                 eb.NameWithNumber(pawn).c_str(), at.X, at.Y, at.Z, how, here.X, here.Y, here.Z, lent.X, lent.Y, lent.Z, refused, noFloor, walled);
        Log(line);
    };
    if (tryAt(here)) return;   // where it stands is free
    const float lifts[] = { 0.0f, 2.0f, 5.0f, 10.0f, 20.0f, 35.0f, 50.0f };
    // the spot itself, a little higher; the host's needs a floor here too (its level may be missing)
    auto nearSpot = [&](const FVector& at, bool needFloor) {
        if (needFloor && !floorBelow(FVector(at.X, at.Y, at.Z + 5.0f))) { ++noFloor; return false; }
        for (float up : lifts) {
            if (tryAt(FVector(at.X, at.Y, at.Z + up))) return true;
            ++refused;
        }
        return false;
    };
    if (nearSpot(here, false)) { done("where it stood"); return; }
    if (m_haveLentPos && nearSpot(lent, true)) { done("at the host's spot"); return; }
    // crouched (as PuppetCrouch does it): the tunnel's own height. The game stands it up again where there is room.
    if (eb.IsA(pawn, "BioPawn") && !eb.IsDownOrDead(pawn) && !(Field<uint32_t>(pawn, Pawn_Flags574) & Pawn_bIsCrouched)) {
        const float tall = height();
        Parms::BoolParm down{ 1u }, up{ 0u };
        eb.Call(pawn, "ShouldCrouch", "Pawn", &down);
        eb.Call(pawn, "SetCrouchStateInstantly", "BioPawn", &down);
        if (Field<uint32_t>(pawn, Pawn_Flags574) & Pawn_bIsCrouched) {
            const float lower = std::max(0.0f, tall - height());   // a crouched body's middle is this much lower on the same floor
            const char* how = nullptr;
            if (nearSpot(FVector(here.X, here.Y, here.Z - lower), false)) how = "where it stood, crouched";
            else if (m_haveLentPos && nearSpot(FVector(lent.X, lent.Y, lent.Z - lower), true)) how = "at the host's spot, crouched";
            eb.Call(pawn, "ShouldCrouch", "Pawn", &up);
            if (how) { done(how); return; }
            eb.Call(pawn, "SetCrouchStateInstantly", "BioPawn", &up);
        } else {
            eb.Call(pawn, "ShouldCrouch", "Pawn", &up);
        }
    }
    auto checked = [&](const FVector& s, bool line) {
        if (!floorBelow(s)) { ++noFloor; return false; }
        if (line && !freeLine(s)) { ++walled; return false; }
        if (tryAt(s)) return true;
        ++refused;
        return false;
    };
    const float ring[][3] = { {120, 0, 50}, {-120, 0, 50}, {0, 120, 50}, {0, -120, 50}, {200, 200, 80}, {-200, -200, 80} };
    for (auto& r : ring) if (checked(FVector(here.X + r[0], here.Y + r[1], here.Z + r[2]), true)) { done("beside it"); return; }
    if (m_haveLentPos)
        for (auto& r : ring) if (checked(FVector(lent.X + r[0], lent.Y + r[1], lent.Z + r[2]), true)) { done("beside the host's spot"); return; }
    // the nearest path nodes within 1500 units
    std::vector<std::pair<float, FVector>> navs;
    UClass* nav = eb.FindClass("NavigationPoint");
    TArray<UObject*>* objs = eb.GObjects();
    for (int i = 0; nav && objs && objs->Data && i < objs->Count; ++i) {
        UObject* o = objs->Data[i];
        if (!o || !eb.IsA(o, nav) || eb.IsPendingKill(o)) continue;
        const FVector l = eb.Location(static_cast<AActor*>(o));
        const float d = (l - here).Size();
        if (d < 1500.0f) navs.emplace_back(d, FVector(l.X, l.Y, l.Z + 50.0f));
    }
    std::sort(navs.begin(), navs.end(), [](const auto& a, const auto& b) { return a.first < b.first; });
    if (navs.size() > 8) navs.resize(8);
    for (const auto& n : navs) if (checked(n.second, true)) { done("at a path node in sight"); return; }
    // the host's body stands there, so there is room for a player: without world collision for the move, as PuppetMoveRefused does it
    if (m_haveLentPos && floorBelow(FVector(lent.X, lent.Y, lent.Z + 5.0f))) {
        uint32_t& flags = Field<uint32_t>(pawn, Actor_Flags260);
        const uint32_t world = flags & Actor_bCollideWorld;
        flags &= ~Actor_bCollideWorld;
        const bool ok = tryAt(lent);
        flags = (flags & ~Actor_bCollideWorld) | world;
        if (ok) { done("at the host's spot, world collision off for the move"); return; }
        ++refused;
    }
    for (const auto& n : navs) if (checked(n.second, false)) { done("at a path node out of sight"); return; }
    char line[260];
    snprintf(line, sizeof(line), "SquadManager: %s may be in geometry after the lend at (%.0f, %.0f, %.0f): no free spot with a floor nearby; left there "
             "(spots refused %d, without a floor %d, behind a wall %d; %d path nodes)",
             eb.NameWithNumber(pawn).c_str(), here.X, here.Y, here.Z, refused, noFloor, walled, static_cast<int>(navs.size()));
    Log(line);
}

void SquadManager::EndLendPuppet(const char* why) {
    EngineBridge& eb = EngineBridge::Get();
    if (m_noFirePawn) {
        if (!eb.IsPendingKill(m_noFirePawn) && !m_noFireWasSet) Field<uint32_t>(m_noFirePawn, Pawn_Flags578) &= ~Pawn_bNoWeaponFiring;
        m_noFirePawn = nullptr;
    }
    if (!why) return;
    if (m_lentPuppet) {
        if (m_lentNoCollision && !eb.IsPendingKill(m_lentPuppet)) {   // v0.18.0 (P2.5)
            Parms::SetCollision sc{ 1, 1, 0 };
            eb.Call(m_lentPuppet, "SetCollision", "Actor", &sc);
            PutOnSolidGround(m_lentPuppet);                              // v0.18.8b (22c S3)
        }
        m_lentNoCollision = false;
        // back to its AI unless we possess it again (UpdatePossession switches the AI off itself)
        if (m_lentPuppet != m_possessed && !eb.IsPendingKill(m_lentPuppet)) eb.SetAIEnabled(m_lentPuppet, true);
        Log(std::string("SquadManager: lent puppet ended (") + why + ")");
        m_lentPuppet = nullptr;
    }
}

// v0.15.0 (3-player session fix 1): "Take my squadmate back" (host). Since v0.18.7 no ME3 client sends it (the user
// removed the button, 2026-10-22); kept for `inject takeback` and the packet the ME1/ME2 ports still use.
void SquadManager::HandleTakeBack(uint8_t slot) {
    if (!NetManager::Get().IsHost() || slot == 0 || slot >= kMaxPlayers) return;
    Lend& l = m_lend[slot];
    if (!l.active) { Log("SquadManager: Player " + std::to_string(slot + 1) + " asked for its squadmate back; it isn't lent"); return; }
    // v0.18.4 (S2.5, "release button did not work"): a Kismet action that walks the squadmate to a spot can't be ended
    // early without stalling the story; the client hides the button then, and the host says why.
    const bool kismet = LendIsKismetAction(l.reason);
    if (HostInScene() || kismet) {
        const char* why = kismet ? "the story needs it at a spot; it comes back when that's done" : "not during a cutscene or conversation";
        Log("SquadManager: Player " + std::to_string(slot + 1) + " asked for its squadmate back (" + l.reason + "); still lent: " + why);
        StoryBorrowPacket p{};
        p.slot = slot;
        p.active = 1;
        p.squadmate = m_claims[slot];
        CopyToField(p.reason, why);
        NetManager::Get().SendToSlot(slot, CH_LOBBY, p, true);
        return;
    }
    SetLend(slot, false, "taken back by its player");
    m_lend[slot].quietUntilMs = EngineBridge::NowMs() + kQuietAfterReturnMs;
}

// v0.15.0 (3-player session fix 4): a claim of a squadmate the story is using right now is granted and lent
// at once, so the player sees why it can't control it yet instead of a claim that seems to do nothing.
void SquadManager::LendIfInUse(uint8_t slot) {
    APawn* p = FindCompanion(m_claims[slot]);
    if (!p || m_lend[slot].active || m_lend[slot].forcedUntilMs > 0 || !GameState::Get().Settings().storyBorrow.load() ||
        !PawnSection())
        return;
    bool cineOnly = false;
    const std::string use = StoryUseOf(p, true, &cineOnly);
    if (use.empty()) return;
    SetLend(slot, true, use + "; yours after the scene");
}

// v0.18.15 (the user, 25 Oct 01:34: "the timer is not reliable enough and just confuses players"; it was off by minutes
// all evening): no countdown, no reason; the host's prediction stays in its log only (protocol 441 drops StoryBorrowTime).
std::string SquadManager::StoryBorrowBanner() const {
    if (!m_clientLent || !NetManager::Get().IsClient()) return {};
    // v0.18.90 (user decision 7 Nov ~10:10: "I'd only want players to see that when they are expecting control and don't have
    // it"): not while our screen shows a cutscene or conversation, ours or the host's mirrored camera; the lend is unchanged
    if (WorldSync::Get().LocalCinematic() || WorldSync::Get().HostInCinematic()) return {};
    if (CutsceneWatch::Get().OwnSceneStillPlays()) return {};   // v0.21.199 (004277: over the last 1.5 s of our own fall scene)
    return "Your squadmate is needed by the story. You get control back when the scene ends.";
}

// Probe `lend <slot> [seconds] [reason]` / `lend off` (host or sim host): lend a squadmate for a while
// without a scene, to check the host side (AI on, transforms out) and, with a real client, its side.
void SquadManager::ProbeLend(const std::string& args) {
    NetManager& net = NetManager::Get();
    if (!net.IsHost()) { Log("SquadManager: lend: host only (use `sim host 1` on one PC)"); return; }
    if (args == "off" || args.empty()) {
        for (uint8_t s = 1; s < kMaxPlayers; ++s) if (m_lend[s].active) SetLend(s, false, "probe off");
        if (args.empty()) Log("SquadManager: lend <slot> [seconds] [reason] | lend off | lend skip <slot> [seconds 30]");
        return;
    }
    // v0.21.210 (me3-qa 004391: a lend at Cit004's stairs hangs on some tenths of a second): no new lend of this player's squadmate by a story
    // op for a while (cutscenes and conversations still lend it), as after a take-back
    if (args.rfind("skip", 0) == 0) {
        int sl = 0;
        double hold = 30.0;
        const int n = sscanf(args.c_str() + 4, "%d %lf", &sl, &hold);
        if (n < 1 || sl < 1 || sl >= kMaxPlayers || !(hold >= 1.0 && hold <= 600.0)) { Log("SquadManager: lend skip <slot 1|2> [seconds 1-600]"); return; }
        if (m_lend[sl].active) { Log("SquadManager: lend skip: FAILED, Player " + std::to_string(sl + 1) + "'s squadmate is lent now"); return; }
        m_lend[sl].quietUntilMs = EngineBridge::NowMs() + hold * 1000.0;
        Log("SquadManager: lend skip: OK, no story op lends Player " + std::to_string(sl + 1) + "'s squadmate for " + std::to_string(static_cast<int>(hold)) + " s");
        return;
    }
    char* end = nullptr;
    const long slot = std::strtol(args.c_str(), &end, 10);
    if (slot < 1 || slot >= kMaxPlayers) { Log("SquadManager: lend: slot 1 or 2"); return; }
    double secs = 15.0;
    std::string rest = end ? std::string(end) : std::string();
    while (!rest.empty() && rest[0] == ' ') rest.erase(0, 1);
    if (!rest.empty() && isdigit(static_cast<unsigned char>(rest[0]))) {
        secs = std::max(1.0, std::min(strtod(rest.c_str(), &end), 600.0));
        rest = end ? std::string(end) : std::string();
        while (!rest.empty() && rest[0] == ' ') rest.erase(0, 1);
    }
    const uint8_t s = static_cast<uint8_t>(slot);
    if (m_claims[s] == SquadmateID::None) Log("SquadManager: lend: Player " + std::to_string(s + 1) + " has no claim (lending anyway)");
    SetLend(s, true, rest.empty() ? "probe" : rest);
    m_lend[s].forcedUntilMs = EngineBridge::NowMs() + secs * 1000.0;
}

// Probe `storywatch [seconds|off]`: for every henchman, log what the story does with it (hidden, latent
// actions on the pawn and its controller, running Kismet ops that name it), on change. Works without a
// session, so a single-player run shows which scenes would borrow a player's squadmate.
void SquadManager::ProbeStoryWatch(const std::string& args) {
    if (args == "off") {
        m_storyWatchUntilMs = 0;
        KismetSync::Get().SetScanWithoutSession(false);
        Log("SquadManager: storywatch off");
        return;
    }
    const double secs = args.empty() ? 600.0 : std::max(10.0, std::min(atof(args.c_str()), 7200.0));
    m_storyWatchUntilMs = EngineBridge::NowMs() + secs * 1000.0;
    m_storyWatchLast.clear();
    KismetSync::Get().SetScanWithoutSession(true);
    Log("SquadManager: storywatch on for " + std::to_string(static_cast<int>(secs)) + " s (logs what the story does with each henchman)");
}

void SquadManager::StoryWatchTick(double now) {
    if (m_storyWatchUntilMs <= 0) return;
    if (now >= m_storyWatchUntilMs) {
        m_storyWatchUntilMs = 0;
        KismetSync::Get().SetScanWithoutSession(false);
        Log("SquadManager: storywatch done");
        return;
    }
    if (now < m_storyWatchNextMs) return;
    m_storyWatchNextMs = now + 500.0;
    EngineBridge& eb = EngineBridge::Get();
    UClass* hench = eb.FindClass("SFXPawn_Henchman");
    if (!hench || !eb.InGame()) return;
    std::unordered_map<APawn*, std::string> seen;
    for (APawn* p : eb.CollectPawns()) {
        if (!eb.IsA(p, hench)) continue;
        std::string use = StoryUseOf(p, false, nullptr, true);
        if (use.empty()) use = "free";
        if (WorldSync::Get().LocalCinematic()) use += " [cutscene/conversation]";
        auto old = m_storyWatchLast.find(p);
        if (old == m_storyWatchLast.end() || old->second != use)
            Log("SquadManager: storywatch " + eb.NameWithNumber(p) + " (tag " + eb.FNameToString(eb.TagOf(p)) + "): " + use);
        seen.emplace(p, use);
    }
    m_storyWatchLast.swap(seen);
}

} // namespace ME3Coop
